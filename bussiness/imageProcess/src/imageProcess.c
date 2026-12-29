/**
 * @file imageProcess.c
 * @brief 协调逐帧 OSD、抓图供帧和 JPEG 工作线程。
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

#define SNAPSHOT_DIR "/tmp/snapshots"
#define SNAPSHOT_TIMEOUT_SEC 2

typedef enum {
    SNAPSHOT_WAITING,
    SNAPSHOT_COPYING,
    SNAPSHOT_READY,
    SNAPSHOT_ENCODING,
    SNAPSHOT_DONE
} SnapshotState;

typedef struct {
    uint64_t id;
    SnapshotState state;
    int detached;
    struct timespec deadline;
    MediaResult status;
    ImageSnapshotResult result;
    uint8_t pixels[];
} SnapshotJob;

typedef struct {
    ImageOsdConfig desired;
    uint64_t desired_version;
    uint64_t next_version;
    ImageOsdStatus active;
#ifdef IMAGE_PROCESS_RGA
    ImageOsdPatch patch;
    ImageRga *rga;
#endif
    SnapshotJob *job;
} ImageStream;

struct ImageProcess {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t jpeg_worker;
    uint64_t next_job;
    int stopping;
    int stream_count;
    ImageStream streams[];
};

/**
 * @brief 校验连续 NV12 布局和有效访问范围。
 * @param[in] frame 输入帧。
 * @return 布局可访问时返回 1。
 */
int image_nv12_valid(const ImageNv12 *frame)
{
    size_t rows = 0;

    if (!frame || (!frame->data && frame->fd < 0) ||
        frame->width <= 0 || frame->height <= 0 ||
        frame->width > 8192 || frame->height > 8192 ||
        ((frame->width | frame->height) & 1) ||
        frame->stride < frame->width || frame->storage_height < frame->height)
        return 0;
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
    struct dma_buf_sync sync = {0};
    int result = 0;

    sync.flags = (write_access ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ) |
                 (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END);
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
    int row = 0;
    const uint8_t *src_uv = src->data + (size_t)src->stride * src->storage_height;
    uint8_t *dst_uv = dst + (size_t)stride * storage_height;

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
    struct timespec now = {0};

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
    int fd = -1;
    FILE *file = NULL;
    size_t written = 0;
    int close_result = 0;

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
    ImageNv12 src = {0};
    struct timespec start = {0};
    struct timespec done = {0};
    uint8_t *jpeg = NULL;
    size_t jpeg_size = 0;
    char temporary[IMAGE_SNAPSHOT_PATH_SIZE + 12] = {0};
    MediaResult status = MEDIA_ERR_TIMEOUT;

    src.data = job->pixels;
    src.fd = -1;
    src.width = job->result.width;
    src.height = job->result.height;
    src.stride = src.width;
    src.storage_height = src.height;
    src.size = (size_t)src.width * src.height * 3 / 2;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (!deadline_passed(&job->deadline))
        status = image_jpeg_encode(&src, &jpeg, &jpeg_size);
    clock_gettime(CLOCK_MONOTONIC, &done);
    if (status == MEDIA_OK && !deadline_passed(&job->deadline))
        status = stage_jpeg(job->result.path, jpeg, jpeg_size, temporary);
    free(jpeg);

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
        stream->job = NULL;
        free(job);
    }
    else
    {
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
    ImageProcess *image = argument;
    ImageStream *stream = NULL;
    SnapshotJob *job = NULL;
    SnapshotJob *candidate = NULL;
    int i = 0;

    pthread_mutex_lock(&image->lock);
    while (!image->stopping)
    {
        stream = NULL;
        job = NULL;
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
    ImageProcess *image = NULL;
    pthread_condattr_t attr = {0};
    int result = 0;
    int i = 0;
    const char *stage = "allocate";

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
    stage = "monotonic_cond";
    result = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (result == 0)
        result = pthread_cond_init(&image->changed, &attr);
    pthread_condattr_destroy(&attr);
    if (result != 0)
        goto destroy_mutex;
    image->stream_count = stream_count;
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
    int i = 0;

    if (!image)
        return;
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
    ImageStream *target = NULL;
    ImageOsdConfig candidate = {0};
    MediaResult result = MEDIA_OK;
    const char *end = NULL;
    size_t i = 0;

    if (!image)
        return MEDIA_ERR_NOT_READY;
    if (!update || !version || stream < 0 || stream >= image->stream_count || !fields ||
        (fields & ~((IMAGE_OSD_TEXT << 1) - 1U)))
        return MEDIA_ERR_INVALID_PARAM;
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
    ImageStream *target = NULL;

    if (!image)
        return MEDIA_ERR_NOT_READY;
    if (!status || stream < 0 || stream >= image->stream_count)
        return MEDIA_ERR_INVALID_PARAM;
    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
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
    ImageFramePlan plan = {0};
    ImageStream *target = NULL;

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
    ImageStream *target = &image->streams[stream];
    MediaResult result = MEDIA_OK;
    const char *stage = "layout";

    image_osd_render(&target->patch, plan);
    result = image_rga_overlay(&target->rga, src, width, height, output_stride, output_storage_height,
                               &target->patch, out, &stage);
    if (result != MEDIA_OK)
    {
        pthread_mutex_lock(&image->lock);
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
    ImageStream *target = &image->streams[stream];

    pthread_mutex_lock(&image->lock);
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
 * @param[in] src 已完成 OSD 处理的可读帧，或者关闭 OSD 时的输入帧。
 * @param[in] frame_id 采集帧编号。
 */
void image_process_offer_snapshot(ImageProcess *image, int stream, const ImageFramePlan *plan,
                                  const ImageNv12 *src, uint64_t frame_id)
{
    ImageStream *target = NULL;
    SnapshotJob *job = NULL;
    MediaResult copy_result = MEDIA_OK;

    if (!image || !plan->snapshot_id)
        return;
    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    job = target->job;
    if (image->stopping || !job || job->id != plan->snapshot_id ||
        job->state != SNAPSHOT_WAITING)
    {
        pthread_mutex_unlock(&image->lock);
        return;
    }
    if (!image_nv12_valid(src) || !src->data || job->result.width != src->width ||
        job->result.height != src->height)
    {
        LOG_ERROR("snapshot has no usable NV12 stream=%d request=%" PRIu64 " frame=%" PRIu64,
                  stream, job->id, frame_id);
        job->status = MEDIA_ERR;
        job->state = SNAPSHOT_DONE;
        pthread_cond_broadcast(&image->changed);
        pthread_mutex_unlock(&image->lock);
        return;
    }
    job->state = SNAPSHOT_COPYING;
    pthread_mutex_unlock(&image->lock);

    /* 请求取消会交还调用线程，但复制中的缓冲仍由编码 worker 保持。 */
#ifdef IMAGE_PROCESS_RGA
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
        target->job = NULL;
        free(job);
    }
    else
    {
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
    struct timespec now = {0};
    struct stat info = {0};
    const char *part = path;
    size_t length = 0;
    int written = 0;

    if (path && *path)
    {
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
 * @param[in,out] image 图像处理模块。
 * @param[in] stream 码流索引。
 * @param[in] stream_name 码流名。
 * @param[in] path 输出路径，空值使用默认目录。
 * @param[in] width 抓图宽度。
 * @param[in] height 抓图高度。
 * @param[out] result 成功时返回文件与帧信息。
 * @return 抓图结果。
 */
MediaResult image_process_snapshot(ImageProcess *image, int stream, const char *stream_name,
                                  const char *path, int width, int height, ImageSnapshotResult *result)
{
    ImageStream *target = NULL;
    SnapshotJob *job = NULL;
    MediaResult status = MEDIA_OK;
    int wait_result = 0;

    if (!image)
        return MEDIA_ERR_NOT_READY;
    if (!result || !stream_name || stream < 0 || stream >= image->stream_count ||
        width <= 0 || height <= 0 || width > 8192 || height > 8192 || ((width | height) & 1))
        return MEDIA_ERR_INVALID_PARAM;
    job = calloc(1, sizeof(*job) + (size_t)width * height * 3 / 2);
    if (!job)
    {
        LOG_ERROR("snapshot buffer allocation failed stream=%d size=%dx%d", stream, width, height);
        return MEDIA_ERR_NO_MEMORY;
    }
    job->result.width = width;
    job->result.height = height;
    clock_gettime(CLOCK_MONOTONIC, &job->deadline);
    job->deadline.tv_sec += SNAPSHOT_TIMEOUT_SEC;
    pthread_mutex_lock(&image->lock);
    job->id = ++image->next_job;
    pthread_mutex_unlock(&image->lock);
    status = prepare_path(path, stream_name, job->id, job->result.path);
    if (status != MEDIA_OK)
    {
        free(job);
        return status;
    }

    pthread_mutex_lock(&image->lock);
    target = &image->streams[stream];
    if (image->stopping || target->job)
    {
        status = image->stopping ? MEDIA_ERR_STOPPED : MEDIA_ERR_BUSY;
        pthread_mutex_unlock(&image->lock);
        free(job);
        return status;
    }
    target->job = job;
    while (!image->stopping && job->state != SNAPSHOT_DONE && !wait_result)
        wait_result = pthread_cond_timedwait(&image->changed, &image->lock, &job->deadline);

    if (job->state == SNAPSHOT_DONE)
    {
        status = job->status;
        *result = job->result;
    }
    else
        status = image->stopping ? MEDIA_ERR_STOPPED :
                 (wait_result == ETIMEDOUT ? MEDIA_ERR_TIMEOUT : MEDIA_ERR);

    /* 超时或停机时只解除等待。正在执行复制或编码的线程负责最后释放。 */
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
