/**
 * @file imageProcess.c
 * @brief 协调逐帧 OSD、抓图供帧和 JPEG 工作线程。
 *
 * 命令线程提交配置或等待抓图结果。视频编码线程在帧边界取得配置，
 * 确认 OSD 生效，并按需复制一帧 NV12。JPEG 线程负责编码和写文件。
 * 共享状态由 ImageProcess.lock 保护，每路 OSD 的位图和 RGA 缓冲由该路
 * 视频编码线程独占。
 */
#include "imageProcessInternal.h"
#include "logger.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef IMAGE_PROCESS_RGA
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#endif

#define SNAPSHOT_DIR "/tmp/snapshots" /**< 未指定文件路径时使用的抓图目录。 */
#define SNAPSHOT_TIMEOUT_SEC 2        /**< 等候供帧、编码和文件发布共用的时限，单位秒。 */

/** @brief 抓图任务的交接状态，由持有模块锁的线程更新。 */
typedef enum {
    SNAPSHOT_WAITING,  /**< 请求已登记，等待目标码流提供一帧。 */
    SNAPSHOT_COPYING,  /**< 视频编码线程正在向任务缓冲复制 NV12。 */
    SNAPSHOT_READY,    /**< NV12 副本就绪，等待 JPEG 线程领取。 */
    SNAPSHOT_ENCODING, /**< JPEG 线程已领取任务，正在编码或写文件。 */
    SNAPSHOT_DONE      /**< 成功或失败结果已写入，等待命令线程取走。 */
} SnapshotState;

/** @brief 单次抓图请求及其独占的帧副本。 */
typedef struct {
    uint64_t id;               /**< 模块内递增的请求编号，用于匹配帧计划和抓图任务。 */
    SnapshotState state;       /**< 当前处理阶段，也用于判断哪个线程正在访问任务。 */
    int detached;              /**< 调用方已停止等待，当前执行线程完成后负责释放任务。 */
    struct timespec deadline;  /**< CLOCK_MONOTONIC 上的绝对截止时间。 */
    MediaResult status;        /**< 供帧、编码或发布阶段得出的抓图结果码。 */
    ImageSnapshotResult result; /**< 输出路径、图像尺寸、源帧编号和编码统计。 */
    uint8_t pixels[];          /**< 与任务一起分配的紧凑 NV12 副本，行步进等于可见宽度。 */
} SnapshotJob;

/** @brief 一路码流的 OSD 配置、硬件资源及抓图任务槽。 */
typedef struct {
    ImageOsdConfig desired;   /**< 下一帧应尝试采用的完整配置，用于合并后续命令。 */
    uint64_t desired_version; /**< desired 对应的版本号，更新失败回退时可回到已有版本。 */
    uint64_t next_version;    /**< 最近分配的版本号，用于继续递增生成新版本。 */
    ImageOsdStatus active;    /**< 已生效的配置及最近记录的后端状态。 */
#ifdef IMAGE_PROCESS_RGA
    ImageOsdPatch patch;      /**< 按本地时间和配置版本缓存的 OSD 字形位图。 */
    ImageRga *rga;            /**< 该路编码线程复用的 RGA 合成资源。 */
#endif
    SnapshotJob *job;         /**< 当前抓图任务。同一路只允许一个在途请求。 */
} ImageStream;

struct ImageProcess {
    pthread_mutex_t lock;   /**< 保护 OSD 配置、抓图状态和停机标志的互斥锁。 */
    pthread_cond_t changed; /**< 任务就绪、完成或停机时唤醒等待线程。 */
    pthread_t jpeg_worker;  /**< 各路码流共用的 JPEG 编码和写文件线程。 */
    uint64_t next_job;       /**< 最近分配的抓图请求编号。 */
    int stopping;           /**< 非零时停止受理请求并退出工作线程。 */
    int stream_count;       /**< streams 中的有效元素数量。 */
    ImageStream streams[];  /**< 实例末尾按码流数量分配的运行状态数组。 */
};

/**
 * @brief 校验连续 NV12 布局和有效访问范围。
 * @param[in] frame 输入帧。
 * @return 布局可访问时返回 1。
 */
int image_nv12_valid(const ImageNv12 *frame)
{
    size_t rows = 0; /* UV 最后一行相对整帧起点的零基行号。 */

    if (!frame || (!frame->data && frame->fd < 0) ||
        frame->width <= 0 || frame->height <= 0 ||
        frame->width > 8192 || frame->height > 8192 ||
        ((frame->width | frame->height) & 1) ||
        frame->stride < frame->width || frame->storage_height < frame->height)
        return 0;
    /* Y 平面可能含对齐填充。用 UV 最后一行的可见像素范围检查缓冲容量。 */
    rows = (size_t)frame->storage_height + (size_t)frame->height / 2 - 1;
    return frame->size >= (size_t)frame->width &&
           rows <= (frame->size - (size_t)frame->width) / (size_t)frame->stride;
}

#ifdef IMAGE_PROCESS_RGA
/**
 * @brief 开始或结束 CPU 对 DMA-BUF 的访问。
 * @param[in] fd DMA-BUF 描述符。
 * @param[in] write_access 写访问时为 1，读访问时为 0。
 * @param[in] start 开始时为 1，结束时为 0。
 * @return 同步结果，成功为 0。
 */
int image_dmabuf_sync(int fd, int write_access, int start)
{
    struct dma_buf_sync sync = {0}; /* 请求内核同步时使用的访问方向和阶段。 */
    int result = 0;                 /* 同步 ioctl 的返回值。 */

    sync.flags = (write_access ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ) |
                 (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END);
    /* 信号中断或暂时不可用时重试同步请求。 */
    do {
        result = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (result != 0 && (errno == EINTR || errno == EAGAIN));
    return result;
}
#endif

/**
 * @brief 按输入与输出步进复制已验证的 NV12 可见像素。
 * @param[out] dst 输出缓冲。
 * @param[in] stride 输出行步进。
 * @param[in] storage_height 输出 UV 平面起点的行数。
 * @param[in] src 已验证且可由 CPU 读取的输入。
 */
void image_nv12_copy(uint8_t *dst, int stride, int storage_height, const ImageNv12 *src)
{
    int row = 0; /* 当前平面的行索引。 */
    const uint8_t *src_uv = src->data + (size_t)src->stride * src->storage_height; /* 源 UV 起点。 */
    uint8_t *dst_uv = dst + (size_t)stride * storage_height;                       /* 目标 UV 起点。 */

    /* 按各自步进定位行，只复制有效像素。UV 为交错色度，一行覆盖两行亮度。 */
    for (row = 0; row < src->height; ++row)
        memcpy(dst + (size_t)row * stride, src->data + (size_t)row * src->stride,
               (size_t)src->width);
    for (row = 0; row < src->height / 2; ++row)
        memcpy(dst_uv + (size_t)row * stride, src_uv + (size_t)row * src->stride,
               (size_t)src->width);
}

/**
 * @brief 判断抓图截止时间是否已到。
 * @param[in] deadline 单调时钟截止时间。
 * @return 到期返回 1。
 */
static int deadline_passed(const struct timespec *deadline)
{
    struct timespec now = {0}; /* 与任务截止时间使用同一单调时钟。 */

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec > deadline->tv_sec ||
           (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec);
}

/**
 * @brief 写出 JPEG 临时文件，供请求仍有效时原子发布。
 * @param[in] path 最终文件路径。
 * @param[in] jpeg JPEG 字节。
 * @param[in] size JPEG 字节数。
 * @param[out] temporary 同目录临时文件路径。
 * @return 写入结果。
 */
static MediaResult stage_jpeg(const char *path, const uint8_t *jpeg, size_t size,
                              char temporary[IMAGE_SNAPSHOT_PATH_SIZE + 12])
{
    int fd = -1;          /* mkstemp 创建的临时文件描述符。 */
    FILE *file = NULL;    /* 接管 fd 的 stdio 写入流。 */
    size_t written = 0;   /* fwrite 接收的实际字节数。 */
    int close_result = 0; /* fclose 的结果，包含刷新 stdio 缓冲时的错误。 */

    /* 临时文件与目标使用同一目录，后续在同一文件系统内发布。 */
    snprintf(temporary, IMAGE_SNAPSHOT_PATH_SIZE + 12, "%s.tmp.XXXXXX", path);
    fd = mkstemp(temporary);
    if (fd < 0)
    {
        LOG_ERROR("snapshot temp create failed path=%s errno=%d", path, errno);
        temporary[0] = '\0';
        return MEDIA_ERR;
    }
    file = fdopen(fd, "wb");
    if (!file)
    {
        LOG_ERROR("snapshot temp fdopen failed path=%s errno=%d", path, errno);
        close(fd);
        return MEDIA_ERR;
    }
    written = fwrite(jpeg, 1, size, file);
    close_result = fclose(file);
    if (written != size || close_result != 0)
        LOG_ERROR("snapshot temp write failed path=%s written=%zu expected=%zu close=%d",
                  path, written, size, close_result);
    return written == size && close_result == 0 ? MEDIA_OK : MEDIA_ERR;
}

/**
 * @brief 编码一份已复制的抓图帧，并在截止时间前发布文件。
 * @param[in,out] image 图像处理模块。
 * @param[in,out] stream 当前任务所属码流。
 * @param[in,out] job 工作线程独占的抓图任务。
 */
static void encode_snapshot(ImageProcess *image, ImageStream *stream, SnapshotJob *job)
{
    ImageNv12 src = {0};                              /* job->pixels 的只读视图。 */
    struct timespec start = {0};                      /* JPEG 编码开始时间。 */
    struct timespec done = {0};                       /* JPEG 编码结束时间，早于文件写入。 */
    uint8_t *jpeg = NULL;                             /* JPEG 编码器返回的独立缓冲，本函数释放。 */
    size_t jpeg_size = 0;                             /* 压缩后的 JPEG 字节数。 */
    char temporary[IMAGE_SNAPSHOT_PATH_SIZE + 12] = {0}; /* 临时路径，空串表示没有文件待清理。 */
    MediaResult status = MEDIA_ERR_TIMEOUT;           /* 本次编码与发布最终返回的结果码。 */

    /* 供帧时已去掉行尾和高度填充，此处按紧凑 NV12 布局访问任务副本。 */
    src.data = job->pixels;
    src.fd = -1;
    src.width = job->result.width;
    src.height = job->result.height;
    src.stride = src.width;
    src.storage_height = src.height;
    src.size = (size_t)src.width * src.height * 3 / 2;
    /* 编码和写临时文件期间不持有模块锁，视频线程仍可取得后续帧计划。 */
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (!deadline_passed(&job->deadline))
        status = image_jpeg_encode(&src, &jpeg, &jpeg_size);
    clock_gettime(CLOCK_MONOTONIC, &done);
    if (status == MEDIA_OK && !deadline_passed(&job->deadline))
        status = stage_jpeg(job->result.path, jpeg, jpeg_size, temporary);
    free(jpeg);

    /* 阻止撤销等待与文件发布同时改变任务结果，锁内再次检查停止和超时。 */
    pthread_mutex_lock(&image->lock);
    if (image->stopping || deadline_passed(&job->deadline))
        status = image->stopping ? MEDIA_ERR_STOPPED : MEDIA_ERR_TIMEOUT;
    /* 使用同目录硬链接原子发布，显式路径已有文件时保留原文件。 */
    if (!job->detached && status == MEDIA_OK && link(temporary, job->result.path) != 0)
    {
        status = errno == EEXIST ? MEDIA_ERR_BUSY : MEDIA_ERR;
        LOG_ERROR("snapshot publish failed request=%" PRIu64 " path=%s errno=%d",
                  job->id, job->result.path, errno);
    }
    if (job->detached)
    {
        /* 调用已经返回，没有线程再取结果。由 JPEG 线程释放任务槽和副本。 */
        stream->job = NULL;
        free(job);
    }
    else
    {
        /* 写完结果再发布 DONE，等待方持锁取走结果并释放任务。 */
        job->result.jpeg_size = jpeg_size;
        job->result.encode_us = (uint64_t)((done.tv_sec - start.tv_sec) * 1000000LL +
                                            (done.tv_nsec - start.tv_nsec) / 1000);
        job->status = status;
        job->state = SNAPSHOT_DONE;
    }
    pthread_cond_broadcast(&image->changed);
    pthread_mutex_unlock(&image->lock);
    if (temporary[0])
        unlink(temporary);
}

/**
 * @brief 处理已完成供帧的请求，按请求 ID 选择最早的任务。
 * @param[in] argument 图像处理模块。
 * @return 线程退出时返回 NULL。
 */
static void *snapshot_worker(void *argument)
{
    ImageProcess *image = argument; /* 当前 JPEG 线程服务的模块实例。 */
    ImageStream *stream = NULL;     /* 选中任务所属的码流。 */
    SnapshotJob *job = NULL;        /* 当前编号最小的就绪任务。 */
    SnapshotJob *candidate = NULL;  /* 遍历时检查的当前码流任务。 */
    int i = 0;                     /* 要检查的码流索引。 */

    pthread_mutex_lock(&image->lock);
    while (!image->stopping)
    {
        stream = NULL;
        job = NULL;
        /* 只在已备好帧的任务中按编号选择，等待供帧的码流不占住 JPEG 线程。 */
        for (i = 0; i < image->stream_count; ++i)
        {
            candidate = image->streams[i].job;
            if (candidate && candidate->state == SNAPSHOT_READY &&
                (!job || candidate->id < job->id))
            {
                stream = &image->streams[i];
                job = candidate;
            }
        }
        if (!job)
        {
            pthread_cond_wait(&image->changed, &image->lock);
            continue;
        }
        /* 先声明任务由本线程使用，再放锁做耗时的 JPEG 编码和文件写入。 */
        job->state = SNAPSHOT_ENCODING;
        pthread_mutex_unlock(&image->lock);
        encode_snapshot(image, stream, job);
        pthread_mutex_lock(&image->lock);
    }
    pthread_mutex_unlock(&image->lock);
    return NULL;
}

/**
 * @brief 初始化默认 OSD 配置和抓图工作线程。
 * @param[in] stream_count 网关的码流数量。
 * @return 成功返回模块，失败返回 NULL。
 */
ImageProcess *image_process_create(int stream_count)
{
    ImageProcess *image = NULL;   /* 待创建的模块实例，连同各路状态一次分配。 */
    pthread_condattr_t attr = {0}; /* 用于将条件变量设为单调时钟的属性。 */
    int result = 0;                /* 当前 pthread 初始化操作的结果。 */
    int i = 0;                     /* 设置默认配置时的码流索引。 */
    const char *stage = "allocate"; /* 日志中标识失败的初始化阶段。 */

    if (stream_count <= 0 || (size_t)stream_count > (SIZE_MAX - sizeof(*image)) / sizeof(ImageStream))
    {
        LOG_ERROR("image process init: invalid stream count=%d", stream_count);
        return NULL;
    }
    image = calloc(1, sizeof(*image) + (size_t)stream_count * sizeof(ImageStream));
    if (!image)
    {
        LOG_ERROR("image process init failed stage=%s", stage);
        return NULL;
    }
    stage = "mutex";
    result = pthread_mutex_init(&image->lock, NULL);
    if (result != 0)
        goto free_image;
    stage = "condattr";
    result = pthread_condattr_init(&attr);
    if (result != 0)
        goto destroy_mutex;
    /* 抓图 TTL 和条件等待使用同一个单调时钟，系统校时不会改变等待时限。 */
    stage = "monotonic_cond";
    result = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (result == 0)
        result = pthread_cond_init(&image->changed, &attr);
    pthread_condattr_destroy(&attr);
    if (result != 0)
        goto destroy_mutex;
    image->stream_count = stream_count;
    /* 版本 1 是默认配置，后续命令从该版本递增，初始画面不叠加 OSD。 */
    for (i = 0; i < image->stream_count; ++i)
    {
        image->streams[i].desired = (ImageOsdConfig){0, 1, 16, 16, 1, 1, {0}};
        image->streams[i].desired_version = 1;
        image->streams[i].next_version = 1;
        image->streams[i].active = (ImageOsdStatus){image->streams[i].desired, 1, 0, 0, "off"};
    }
    stage = "snapshot_worker";
    result = pthread_create(&image->jpeg_worker, NULL, snapshot_worker, image);
    if (result == 0)
        return image;
    /* 按初始化的逆序回收已创建的同步资源。 */
    pthread_cond_destroy(&image->changed);
destroy_mutex:
    pthread_mutex_destroy(&image->lock);
free_image:
    LOG_ERROR("image process init failed stage=%s result=%d", stage, result);
    free(image);
    return NULL;
}

/**
 * @brief 停止接收请求并唤醒等待抓图结果的控制线程。
 * @param[in,out] image 图像处理模块，可以为空。
 */
void image_process_stop(ImageProcess *image)
{
    if (!image)
        return;
    /* 同一条件变量上可能有 JPEG 线程和抓图调用方在等待，停机时唤醒全部等待者。 */
    pthread_mutex_lock(&image->lock);
    image->stopping = 1;
    pthread_cond_broadcast(&image->changed);
    pthread_mutex_unlock(&image->lock);
}

/**
 * @brief 编码线程与控制线程退出后销毁图像处理模块。
 * @param[in,out] image 图像处理模块，可以为空。
 */
void image_process_destroy(ImageProcess *image)
{
    int i = 0; /* 待清理的码流索引。 */

    if (!image)
        return;
    /* 调用方已停止视频和命令线程，等待 JPEG 线程退出后再释放帧缓冲。 */
    image_process_stop(image);
    pthread_join(image->jpeg_worker, NULL);
    for (i = 0; i < image->stream_count; ++i)
    {
        free(image->streams[i].job);
#ifdef IMAGE_PROCESS_RGA
        image_rga_destroy(image->streams[i].rga);
#endif
    }
    pthread_cond_destroy(&image->changed);
    pthread_mutex_destroy(&image->lock);
    free(image);
}

/**
 * @brief 合并并提交一个码流的 OSD 配置更新。
 * @param[in,out] image 图像处理模块。
 * @param[in] stream 码流索引。
 * @param[in] update 命令指定的字段值。
 * @param[in] fields 待更新字段位图。
 * @param[out] version 已提交的配置版本号。
 * @return 配置提交结果。
 */
MediaResult image_process_set_osd(ImageProcess *image, int stream, const ImageOsdConfig *update,
                                 unsigned fields, uint64_t *version)
{
    ImageStream *target = NULL;     /* 需要更新配置的码流状态。 */
    ImageOsdConfig candidate = {0}; /* 旧配置合并本次字段后的待校验副本。 */
    MediaResult result = MEDIA_OK;  /* 配置校验和提交的结果。 */
    const char *end = NULL;         /* 文本缓冲内的结尾空字符位置。 */
    size_t i = 0;                   /* 检查可打印 ASCII 文本时的字节索引。 */

    if (!image) /* todo:增加错误打印，全工程检查 */
        return MEDIA_ERR_NOT_READY;
    if (!update || !version || stream < 0 || stream >= image->stream_count || !fields ||
        (fields & ~((IMAGE_OSD_TEXT << 1) - 1U)))
        return MEDIA_ERR_INVALID_PARAM;
    /* 只检查本次命令提供的文本，先确认文本在固定缓冲区内结束。 */
    if (fields & IMAGE_OSD_TEXT)
    {
        end = memchr(update->text, '\0', sizeof(update->text));
        if (!end)
            return MEDIA_ERR_INVALID_PARAM;
        for (i = 0; i < (size_t)(end - update->text); ++i)
            if (update->text[i] < ' ' || update->text[i] > '~')
                return MEDIA_ERR_INVALID_PARAM;
    }
    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    /* 连续命令基于上一份已提交配置合并，单帧读取时不会看到部分字段。 */
    candidate = target->desired;
    if (fields & IMAGE_OSD_ENABLE) candidate.enable = update->enable;
    if (fields & IMAGE_OSD_TIME) candidate.time_enable = update->time_enable;
    if (fields & IMAGE_OSD_X) candidate.x = update->x;
    if (fields & IMAGE_OSD_Y) candidate.y = update->y;
    if (fields & IMAGE_OSD_SCALE) candidate.scale = update->scale;
    if (fields & IMAGE_OSD_BACKGROUND) candidate.background = update->background;
    if (fields & IMAGE_OSD_TEXT) memcpy(candidate.text, update->text, sizeof(candidate.text));
    if (image->stopping)
        result = MEDIA_ERR_STOPPED;
    else if ((candidate.enable & ~1) || (candidate.time_enable & ~1) ||
             (candidate.background & ~1) || candidate.x < 0 || candidate.x > 8192 ||
             candidate.y < 0 || candidate.y > 8192 || candidate.scale < 1 || candidate.scale > 2)
        result = MEDIA_ERR_INVALID_PARAM;
#ifndef IMAGE_PROCESS_RGA
    else if (candidate.enable)
        result = MEDIA_ERR_UNSUPPORTED;
#endif
    else
    {
        /* 校验通过后一次性发布待采用配置和版本，生效状态由视频线程更新。 */
        target->desired = candidate;
        target->desired_version = ++target->next_version;
        *version = target->desired_version;
    }
    pthread_mutex_unlock(&image->lock);
    return result;
}

/**
 * @brief 获取指定码流的生效配置、待处理版本及实际叠加后端。
 * @param[in] image 图像处理模块。
 * @param[in] stream 码流索引。
 * @param[out] status 状态快照。
 * @return 查询结果。
 */
MediaResult image_process_get_osd(ImageProcess *image, int stream, ImageOsdStatus *status)
{
    ImageStream *target = NULL; /* 被查询的码流状态。 */

    if (!image)
        return MEDIA_ERR_NOT_READY;
    if (!status || stream < 0 || stream >= image->stream_count)
        return MEDIA_ERR_INVALID_PARAM;
    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    /* 持锁复制，保证生效配置、后端状态和待处理版本来自同一个观察点。 */
    *status = target->active;
    status->pending_version = target->desired_version != target->active.applied_version
                              ? target->desired_version : 0;
    pthread_mutex_unlock(&image->lock);
    return MEDIA_OK;
}

/**
 * @brief 在编码线程的帧边界锁定 OSD 版本及本帧的抓图请求。
 * @param[in,out] image 图像处理模块，可以为空。
 * @param[in] stream 有效码流索引。
 * @return 本帧计划。
 */
ImageFramePlan image_process_begin_frame(ImageProcess *image, int stream)
{
    ImageFramePlan plan = {0};  /* 帧开始时一次性取得，后续处理本帧都使用这份快照。 */
    ImageStream *target = NULL; /* 当前视频编码线程对应的码流。 */

    if (!image)
        return plan;
    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    if (!image->stopping)
    {
        /* 抓图和 OSD 都只看帧边界时的状态。较晚提交的请求由下一帧处理。 */
        plan.osd = target->desired;
        plan.osd_version = target->desired_version;
        if (target->job && target->job->state == SNAPSHOT_WAITING)
            plan.snapshot_id = target->job->id;
        /* 关闭 OSD 不依赖 RGA 和 MPP 验证，可在帧边界直接确认版本。 */
        if (!plan.osd.enable && target->active.applied_version != plan.osd_version)
            target->active = (ImageOsdStatus){plan.osd, plan.osd_version, 0, 0, "off"};
    }
    pthread_mutex_unlock(&image->lock);
    return plan;
}

/**
 * @brief 在持有模块锁时记录失败版本，将当前失败配置退回已验证版本。
 * @param[in,out] target 当前码流状态。
 * @param[in] version 失败帧使用的配置版本。
 * @param[in] backend 失败阶段的后端状态。
 */
static void reject_osd_locked(ImageStream *target, uint64_t version, const char *backend)
{
    target->active.backend = backend;
    target->active.failed_version = version;
    /* 失败帧处理期间提交的更新由下一帧尝试，保留它的完整配置。 */
    if (target->desired_version == version)
    {
        target->desired = target->active.config;
        target->desired_version = target->active.applied_version;
    }
}

/**
 * @brief 将 OSD 位图通过 RGA 叠加到独立 NV12 DMA-BUF。
 * @param[in,out] image 图像处理模块。
 * @param[in] stream 有效码流索引。
 * @param[in] plan 本帧采用的配置。
 * @param[in] src 源 NV12 帧。
 * @param[in] width 输出宽度。
 * @param[in] height 输出高度。
 * @param[in] output_stride MPP 要求的输出行步进。
 * @param[in] output_storage_height MPP 要求的输出存储高度。
 * @param[out] out 合成帧。
 * @return 合成结果。
 */
MediaResult image_process_overlay(ImageProcess *image, int stream, const ImageFramePlan *plan,
                                 const ImageNv12 *src, int width, int height, int output_stride,
                                 int output_storage_height, ImageNv12 *out)
{
#ifdef IMAGE_PROCESS_RGA
    ImageStream *target = &image->streams[stream]; /* 当前码流独占的字形缓存和 RGA 资源。 */
    MediaResult result = MEDIA_OK;                /* 本帧 RGA 合成的结果。 */
    const char *stage = "layout";                 /* RGA 实现返回的失败阶段，供日志定位。 */

    /* 使用计划里的配置版本渲染位图，无需为同一秒同一版本重复绘制字形。 */
    image_osd_render(&target->patch, plan);
    /* RGA 完成合成后交出可导入 MPP 的帧视图。硬件处理期间不占共享状态锁。 */
    result = image_rga_overlay(&target->rga, src, width, height, output_stride, output_storage_height,
                               &target->patch, out, &stage);
    if (result != MEDIA_OK)
    {
        pthread_mutex_lock(&image->lock);
        /* 相同版本连续失败时仅在状态首次变化时打印，避免每帧刷日志。 */
        if (strcmp(target->active.backend, "rga_error") != 0 ||
            target->active.failed_version != plan->osd_version)
            LOG_ERROR("OSD RGA failed stage=%s stream=%d version=%" PRIu64
                      " src=%dx%d stride=%d fd=%d dst=%dx%d stride=%d result=%d",
                      stage, stream, plan->osd_version, src->width, src->height,
                      src->stride, src->fd, width, height, output_stride, result);
        reject_osd_locked(target, plan->osd_version, "rga_error");
        pthread_mutex_unlock(&image->lock);
    }
    return result;
#else
    (void)image;
    (void)stream;
    (void)plan;
    (void)src;
    (void)width;
    (void)height;
    (void)output_stride;
    (void)output_storage_height;
    (void)out;
    return MEDIA_ERR_UNSUPPORTED;
#endif
}

/**
 * @brief 在 MPP 消费合成 DMA-BUF 后确认 OSD 的生效版本。
 * @param[in,out] image 图像处理模块。
 * @param[in] stream 有效码流索引。
 * @param[in] plan 本帧使用的版本。
 * @param[in] encode_result 该帧的 MPP 编码返回值，0 表示已取到编码包。
 */
void image_process_finish_osd(ImageProcess *image, int stream, const ImageFramePlan *plan,
                              int encode_result)
{
    ImageStream *target = &image->streams[stream]; /* 需要确认本帧 OSD 生效状态的码流。 */

    pthread_mutex_lock(&image->lock);
    /* 只有 MPP 已使用合成帧产出编码包，才把本帧配置标为生效。 */
    if (encode_result == 0)
    {
        if (target->active.applied_version != plan->osd_version)
            LOG_INFO("OSD applied stream=%d version=%" PRIu64 " backend=rga_dmabuf",
                     stream, plan->osd_version);
        target->active = (ImageOsdStatus){plan->osd, plan->osd_version, 0, target->active.failed_version, "rga"};
    }
    else
        reject_osd_locked(target, plan->osd_version, "mpp_error");
    pthread_mutex_unlock(&image->lock);
}

/**
 * @brief 为正在等待的请求复制该帧，复制完成后唤醒 JPEG 线程。
 * @param[in,out] image 图像处理模块。
 * @param[in] stream 有效码流索引。
 * @param[in] plan 本帧固定的抓图请求编号。
 * @param[in] src OSD 处理后的帧或 OSD 关闭时的编码输入帧，传 NULL 时结束请求并报告供帧失败。
 * @param[in] frame_id 采集帧编号。
 */
void image_process_offer_snapshot(ImageProcess *image, int stream, const ImageFramePlan *plan,
                                  const ImageNv12 *src, uint64_t frame_id)
{
    ImageStream *target = NULL;        /* 当前供帧的码流。 */
    SnapshotJob *job = NULL;           /* 与本帧计划中的 snapshot_id 匹配的请求。 */
    MediaResult copy_result = MEDIA_OK; /* DMA-BUF 读同步与 NV12 复制阶段的结果。 */

    if (!image || !plan->snapshot_id)
        return;
    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    job = target->job;
    /* 帧处理期间旧请求可能已超时并被替换，凭编号确保本帧只交给原请求。 */
    if (image->stopping || !job || job->id != plan->snapshot_id ||
        job->state != SNAPSHOT_WAITING)
    {
        pthread_mutex_unlock(&image->lock);
        return;
    }
    if (!image_nv12_valid(src) || !src->data || job->result.width != src->width ||
        job->result.height != src->height)
    {
        /* 帧不可读或尺寸不匹配时，直接把供帧失败交还给等待方。 */
        LOG_ERROR("snapshot has no usable NV12 stream=%d request=%" PRIu64 " frame=%" PRIu64,
                  stream, job->id, frame_id);
        job->status = MEDIA_ERR;
        job->state = SNAPSHOT_DONE;
        pthread_cond_broadcast(&image->changed);
        pthread_mutex_unlock(&image->lock);
        return;
    }
    /* 声明视频线程正在使用任务，再解锁复制整帧。 */
    job->state = SNAPSHOT_COPYING;
    pthread_mutex_unlock(&image->lock);

    /* 请求取消会交还调用线程，但复制中的缓冲仍由编码 worker 保持。 */
#ifdef IMAGE_PROCESS_RGA
    /* RGA 写过的 DMA-BUF 在 CPU 读前后按需同步缓存。 */
    if (src->sync_cpu_read && image_dmabuf_sync(src->fd, 0, 1) != 0)
        copy_result = MEDIA_ERR;
#endif
    if (copy_result == MEDIA_OK)
    {
        image_nv12_copy(job->pixels, src->width, src->height, src);
#ifdef IMAGE_PROCESS_RGA
        if (src->sync_cpu_read && image_dmabuf_sync(src->fd, 0, 0) != 0)
            copy_result = MEDIA_ERR;
#endif
    }
    if (copy_result != MEDIA_OK)
        LOG_ERROR("snapshot DMA-BUF sync failed stream=%d request=%" PRIu64 " fd=%d",
                  stream, job->id, src->fd);

    pthread_mutex_lock(&image->lock);
    if (job->detached)
    {
        /* 调用方在复制期间已退出，由供帧线程释放任务。 */
        target->job = NULL;
        free(job);
    }
    else
    {
        /* 连同源帧编号和版本一起交接，JPEG 线程从 READY 开始使用独占副本。 */
        job->result.frame_id = frame_id;
        job->result.osd_version = plan->osd_version;
        job->status = copy_result;
        job->state = copy_result == MEDIA_OK ? SNAPSHOT_READY : SNAPSHOT_DONE;
    }
    pthread_cond_broadcast(&image->changed);
    pthread_mutex_unlock(&image->lock);
}

/**
 * @brief 校验显式路径或生成默认抓图文件名。
 * @param[in] path 调用方路径，空值使用默认目录。
 * @param[in] name 码流名。
 * @param[in] id 请求 ID。
 * @param[out] dest 文件路径。
 * @return 路径准备结果。
 */
static MediaResult prepare_path(const char *path, const char *name, uint64_t id,
                                char dest[IMAGE_SNAPSHOT_PATH_SIZE])
{
    struct timespec now = {0}; /* 生成默认文件名所用的墙上时钟时间。 */
    struct stat info = {0};     /* 用于检查默认抓图目录的文件类型。 */
    const char *part = path;    /* 显式路径中正在检查的路径段起点。 */
    size_t length = 0;          /* 当前路径段的字符数。 */
    int written = 0;           /* snprintf 所需的字符数，用于判断路径是否被截断。 */

    if (path && *path)
    {
        /* 逐段检查显式路径，拒绝单独的 '..' 段。 */
        for (; *part; part += length)
        {
            if (*part == '/')
            {
                ++part;
                continue;
            }
            length = strcspn(part, "/");
            if (length == 2 && part[0] == '.' && part[1] == '.')
                return MEDIA_ERR_INVALID_PARAM;
        }
        written = snprintf(dest, IMAGE_SNAPSHOT_PATH_SIZE, "%s", path);
    }
    else
    {
        /* 默认文件名组合码流名、毫秒时间与请求编号，便于区分连续抓图。 */
        if ((mkdir(SNAPSHOT_DIR, 0755) != 0 && errno != EEXIST) ||
            lstat(SNAPSHOT_DIR, &info) != 0 || !S_ISDIR(info.st_mode))
        {
            LOG_ERROR("snapshot default directory unavailable path=%s errno=%d",
                      SNAPSHOT_DIR, errno);
            return MEDIA_ERR;
        }
        clock_gettime(CLOCK_REALTIME, &now);
        written = snprintf(dest, IMAGE_SNAPSHOT_PATH_SIZE,
                           SNAPSHOT_DIR "/snap_%s_%" PRId64 "_%03ld_%" PRIu64 ".jpg",
                           name, (int64_t)now.tv_sec, now.tv_nsec / 1000000, id);
    }
    return written > 0 && written < IMAGE_SNAPSHOT_PATH_SIZE ? MEDIA_OK : MEDIA_ERR_INVALID_PARAM;
}

/**
 * @brief 提交单帧抓图请求并同步等候 JPEG 结果。
 *
 * 由命令线程调用。本函数只分配请求、登记目标码流并等待结果。
 * 视频编码线程提供同一帧的 NV12 副本，JPEG 线程负责编码和文件发布。
 *
 * @param[in,out] image 图像处理模块。
 * @param[in] stream 目标码流索引，从 0 开始。
 * @param[in] stream_name 目标码流名，用于生成默认文件名。
 * @param[in] path 输出文件路径，为 NULL 或空串时使用默认目录和文件名。
 * @param[in] width 目标码流可见宽度，单位像素，须为正偶数。
 * @param[in] height 目标码流可见高度，单位像素，须为正偶数。
 * @param[out] result 成功时返回文件与帧信息。
 * @return MEDIA_OK 表示文件已发布，否则返回对应错误码。
 */
MediaResult image_process_snapshot(ImageProcess *image, int stream, const char *stream_name,
                                  const char *path, int width, int height, ImageSnapshotResult *result)
{
    ImageStream *target = NULL;    /* 目标码流，其 job 字段是该路唯一的在途请求槽。 */
    SnapshotJob *job = NULL;        /* 本次请求及同一块内存尾部的 NV12 副本。 */
    MediaResult status = MEDIA_OK; /* 返回调用方的业务结果码。 */
    int wait_result = 0;           /* 条件等待的返回值，用于区分唤醒、超时和其它错误。 */

    if (!image)
        return MEDIA_ERR_NOT_READY;
    if (!result || !stream_name || stream < 0 || stream >= image->stream_count ||
        width <= 0 || height <= 0 || width > 8192 || height > 8192 || ((width | height) & 1))
        return MEDIA_ERR_INVALID_PARAM;
    /* 先分配任务与整帧副本，让编码线程在命中请求时可以直接填充缓冲。 */
    job = calloc(1, sizeof(*job) + (size_t)width * height * 3 / 2);
    if (!job)
    {
        LOG_ERROR("snapshot buffer allocation failed stream=%d size=%dx%d", stream, width, height);
        return MEDIA_ERR_NO_MEMORY;
    }
    job->result.width = width;
    job->result.height = height;
    /* 建立一次绝对截止时间，供帧、编码和发布都使用这同一个时限。 */
    clock_gettime(CLOCK_MONOTONIC, &job->deadline);
    job->deadline.tv_sec += SNAPSHOT_TIMEOUT_SEC;
    pthread_mutex_lock(&image->lock);
    job->id = ++image->next_job;
    pthread_mutex_unlock(&image->lock);
    /* 在任务对视频线程可见前准备路径，路径检查期间不占模块锁。 */
    status = prepare_path(path, stream_name, job->id, job->result.path);
    if (status != MEDIA_OK)
    {
        free(job);
        return status;
    }

    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    /* 仅当模块运行且目标码流任务槽为空时，登记该路的新请求。 */
    if (image->stopping || target->job)
    {
        status = image->stopping ? MEDIA_ERR_STOPPED : MEDIA_ERR_BUSY;
        pthread_mutex_unlock(&image->lock);
        free(job);
        return status;
    }
    /* calloc 将状态初始化为 SNAPSHOT_WAITING，视频线程在下一次帧边界发现请求。 */
    target->job = job;
    /* 条件等待时释放锁供其它线程推进任务，醒来后重新持锁检查自己的任务状态。 */
    while (!image->stopping && job->state != SNAPSHOT_DONE && !wait_result)
        wait_result = pthread_cond_timedwait(&image->changed, &image->lock, &job->deadline);

    if (job->state == SNAPSHOT_DONE)
    {
        /* 完成结果已由供帧或 JPEG 线程写入，此时调用方接管任务回收。 */
        status = job->status;
        *result = job->result;
    }
    else
        status = image->stopping ? MEDIA_ERR_STOPPED :
                 (wait_result == ETIMEDOUT ? MEDIA_ERR_TIMEOUT : MEDIA_ERR);

    /* 复制或编码期间仍有线程持有任务，只标记调用方已退出，由使用方回收。
     * 其余状态下没有线程在锁外访问任务，可以立即清空任务槽并释放副本。 */
    if (job->state == SNAPSHOT_COPYING || job->state == SNAPSHOT_ENCODING)
        job->detached = 1;
    else
    {
        target->job = NULL;
        free(job);
    }
    pthread_mutex_unlock(&image->lock);
    return status;
}
