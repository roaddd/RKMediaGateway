/**
 * @file record.c
 * @brief 将音视频编码包排队、交错并写成可独立播放的录像文件。
 * @details 编码线程只入队，录像线程独占文件、封装缓存和存储恢复。
 */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "record.h"
#include "fmp4Muxer.h"
#include "recordStorage.h"
#include "recordLog.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RECORD_INTERLEAVE_US 120000U  /* 仅有一轨有包时的固定等待预算，120 ms，单位微秒。 */
#define RECORD_VIDEO_GAP_US 2000000U  /* 视频时间戳正向跳变达到此量级时重新切片。 */
#define RECORD_AAC_FRAME_TICKS 1024U  /* 48 kHz 音轨上的单帧 AAC-LC 时长。 */

typedef struct {
    MediaPacket packet;     /* 队列持有的数据引用，出队时转移给写线程。 */
    uint64_t arrival;       /* 入队的单调时钟时间，单位微秒。 */
    int discontinuity;      /* 此视频包之前发生过队列丢包。 */
} QueueItem;

typedef struct {
    QueueItem items[FMP4_MAX_SAMPLES]; /* 预分配的环形队列。 */
    size_t head;                       /* 下一条待消费记录的索引。 */
    size_t size;                       /* 在队记录数。 */
    int gap;                          /* 将视频断点传递给下一条成功入队记录。 */
    uint64_t rejected;                 /* 仅统计队列限额触发的丢包。 */
} PacketQueue;

typedef enum {
    RECORD_WORK_EXIT,           /* 退出写线程。 */
    RECORD_WORK_PACKET,         /* 消费一个音视频包。 */
    RECORD_WORK_FINISH_SEGMENT  /* 暂停录像并发布当前文件。 */
} RecordWork;

struct RecordModule {
    RecordConfig config;       /* 创建时复制的配置，运行期间只读。 */
    pthread_t thread;          /* 独占录像文件和封装缓存的线程。 */
    pthread_mutex_t lock;      /* 保护队列、统计及停止标志。 */
    pthread_cond_t ready;      /* 通知有新包或收到停止请求。 */
    PacketQueue queues[2];    /* 按 MediaFrameType 分流的音视频队列。 */
    RecordStats stats;        /* 供外部查询的统计快照。 */
    int stopping;             /* 非零时停止接受新包并排空队列。 */

    int pause_pending;        /* 停止请求未收尾时拒绝新包，快速恢复也必须先收完旧文件。 */

    /* 以下字段只由录像线程访问。 */
    RecordStorage storage;     /* 当前卷的目录描述符、容量及回收统计。 */
    FILE *file;                /* 当前临时录像文件，NULL 表示等待开片。 */
    uint64_t retry_at;        /* 下次允许探测存储的单调时钟时间，单位微秒。 */
    uint64_t origin;           /* 当前文件的解码时间原点，单位微秒。 */
    uint64_t file_bytes;      /* 当前文件中已计账的初始化段和 fragment 字节数。 */
    uint32_t sequence;        /* 当前文件的下一个 fragment 序号。 */
    int file_has_fragment;    /* 文件已有可发布的完整 fragment。 */
    int broken;               /* 已发生写入故障，保留临时文件供恢复。 */
    Fmp4AvcConfig avc;        /* 最近从输入流中解析出的 SPS/PPS。 */
    Fmp4AvcConfig file_avc;   /* 当前文件初始化段使用的 SPS/PPS 快照。 */
    MediaHevcConfig hevc;     /* 当前 HEVC 输入参数集；与 AVC 缓存按视频编码择一使用。 */
    MediaHevcConfig file_hevc; /* 当前 hvcC 所用配置；变化后从下一个 IDR 开始新文件。 */
    Fmp4Track video;         /* 当前 GOP 的视频样本，持有 AVCC 副本。 */
    Fmp4Track audio;         /* 当前 GOP 对应的 AAC 样本，借用下方引用。 */
    uint64_t gop_start_pts;   /* 当前 GOP 首个视频包的 DTS，单位微秒。 */
    uint64_t video_last_tick; /* 上一视频样本相对于文件原点的 90 kHz 时刻。 */
    uint64_t video_last_pts;  /* 上一视频包的原始 DTS，单位微秒。 */
    uint32_t video_last_duration; /* 最近一次有效帧间隔，单位为 90 kHz tick。 */
    uint64_t audio_ticks[FMP4_MAX_SAMPLES]; /* AAC 样本在 48 kHz 时间基准下的时刻。 */
    MediaBuffer *audio_refs[FMP4_MAX_SAMPLES]; /* 与音频样本对应的缓冲区引用。 */
    size_t fragment_bytes;    /* 待封装样本的负载字节数。 */
    uint64_t audio_without_gop; /* 缺少活动视频 GOP 时跳过的 AAC 包数，用于日志限频。 */
    uint64_t late_audio;        /* 起始时间早于当前 GOP 的 AAC 包数，用于日志限频。 */
};

/** @brief 读取单调时钟，失败时记录日志并返回 0。 */
static uint64_t now_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    {
        RECORD_LOG_ERRNO("read monotonic clock", "recording");
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/** @brief pthread 接口直接返回错误号，不能通过 errno 读取原因。 */
static void log_pthread_error(int error, const char *operation, const char *stream)
{
    if (error)
        LOG_ERROR("record: %s failed for %s (pthread error=%d, %s)", operation, stream, error, strerror(error));
}

/**
 * @brief 从音视频队列取一个编码包，或通知写线程在排空后收片、退出。
 * @details 每轨保持入队顺序。两轨同时有包时，按队首的解码时间选择先处理的轨道。
 * 仅有一轨就绪时允许短暂等待，给较早时间戳但稍晚入队的另一轨数据一次参与比较的机会。
 * @param rec 录像实例。
 * @param[out] item 仅在返回 RECORD_WORK_PACKET 时填充，调用方处理完毕后释放其包引用。
 * @retval RECORD_WORK_PACKET 已取得一个编码包。
 * @retval RECORD_WORK_FINISH_SEGMENT 已排空暂停前接收的包，写线程可以收片。
 * @retval RECORD_WORK_EXIT 已排空退出前接收的包，或空队列等待失败。
 */
static RecordWork take_packet(RecordModule *rec, QueueItem *item)
{
    RecordWork result = RECORD_WORK_EXIT;
    pthread_mutex_lock(&rec->lock);
    for (;;)
    {
        PacketQueue *v = &rec->queues[MEDIA_FRAME_TYPE_VIDEO];
        PacketQueue *a = &rec->queues[MEDIA_FRAME_TYPE_AUDIO];
        /*
         * DTS 表示解码时间，只比较两轨队首即可保留各自的 FIFO 顺序。
         * DTS 相同时先取视频，以便该包是 IDR 时先建立新 GOP，
         * 同一时间戳的 AAC 包随后归入这个 GOP。
         */
        PacketQueue *selected = v->size ? v : a;
        if (v->size && a->size && a->items[a->head].packet.dts_us < v->items[v->head].packet.dts_us)
            selected = a;
        if (!selected->size)
        {
            /* 两轨都已排空时才能收片。退出优先于暂停。 */
            if (rec->stopping)
                break;
            if (rec->pause_pending)
            {
                result = RECORD_WORK_FINISH_SEGMENT;
                break;
            }
            /* 等待期间释放队列锁，醒来后重新检查队列和控制状态。 */
            int error = pthread_cond_wait(&rec->ready, &rec->lock);
            if (error)
            {
                /* 队列已空，条件变量失效时停止接收，避免在写线程空转。 */
                rec->stopping = 1;
                pthread_mutex_unlock(&rec->lock);
                log_pthread_error(error, "wait for packet", rec->config.stream);
                return RECORD_WORK_EXIT;
            }
            continue;
        }
        QueueItem *head = &selected->items[selected->head];
        /*
         * DTS 用于比较音视频在录像时间轴上的先后。arrival 则记录本机单调时钟，
         * 用于计算这个队首已经等了多久。截止点固定为入队时刻加 120 ms，
         * 例如已入队 90 ms 的包只剩 30 ms 的等待时间。
         *
         * 假设视频队首先收到 DTS 为 1000 ms 的新 IDR，音频队列此时为空。
         * 如果 DTS 为 990 ms 的 AAC 在 35 ms 后入队，它仍可参与队首比较。
         * 先消费该 AAC 可以将它存进旧 GOP，再处理 IDR 并提交旧 GOP。
         * 纯视频、暂停收片或退出排空时直接消费已有包。
         */
        uint64_t deadline = head->arrival + RECORD_INTERLEAVE_US;
        if (!rec->stopping && !rec->pause_pending && head->arrival &&
            rec->config.audio_group && (!v->size || !a->size))
        {
            uint64_t now = now_us();
            if (now && now < deadline)
            {
                struct timespec wait = {(time_t)(deadline / 1000000), (long)(deadline % 1000000) * 1000};
                int error = pthread_cond_timedwait(&rec->ready, &rec->lock, &wait);
                /*
                 * 条件等待会释放锁，另一轨可以入队并通过 ready 唤醒写线程。
                 * 唤醒后重新加锁，continue 会重算 selected 和 head。
                 * 这里不推进任何队首。即使较早的 AAC 先出队，剩下的 IDR
                 * 仍使用自己的原始 arrival，最多等到原截止点。
                 */
                if (!error || error == ETIMEDOUT)
                    continue;
                log_pthread_error(error, "wait for the other track", rec->config.stream);
                /* 交错等待失败仍可消费当前队首。 */
            }
        }
        /*
         * 将队列持有的包引用转移给写线程，旧槽位清零后可以复用。
         * 在锁内推进这一轨的队首，同时归还两轨共用的队列字节额度。
         */
        *item = *head;
        memset(head, 0, sizeof(*head));
        selected->head = (selected->head + 1) % FMP4_MAX_SAMPLES;
        --selected->size;
        rec->stats.queue_bytes -= item->packet.buffer->size;
        result = RECORD_WORK_PACKET;
        break;
    }
    pthread_mutex_unlock(&rec->lock);
    return result;
}

/** @brief 释放当前 GOP 的 AVCC 副本和 AAC 引用，保留文件和参数集。 */
static void clear_fragment(RecordModule *rec)
{
    for (size_t i = 0; i < rec->video.count; ++i)
        free((void *)rec->video.samples[i].data);
    for (size_t i = 0; i < rec->audio.count; ++i)
        media_buffer_release(rec->audio_refs[i]);
    rec->video.count = 0;
    rec->audio.count = 0;
    rec->fragment_bytes = 0;
}

/**
 * @brief 将写线程私有的存储统计发布给监控接口。
 * @param rec 录像实例。
 * @param committed 本次需要计入的正常发布文件数。
 */
static void publish_stats(RecordModule *rec, int committed)
{
    pthread_mutex_lock(&rec->lock);
    rec->stats.deleted = rec->storage.deleted;
    rec->stats.recovered = rec->storage.recovered;
    rec->stats.stored_bytes = rec->storage.bytes;
    rec->stats.recording = !!rec->file;
    rec->stats.segments += committed;
    pthread_mutex_unlock(&rec->lock);
}

/** @brief 在写线程验证并打开录像卷，恢复遗留片段后发布统计。 */
static int start_storage(RecordModule *rec)
{
    if (record_storage_start(&rec->storage) != 0)
        return -1;
    publish_stats(rec, 0);
    return 0;
}

/** @brief 关闭文件。只有完整且未发生写错误的文件才正常发布。 */
static int close_segment(RecordModule *rec)
{
    if (!rec->file)
        return 0;
    int publish = rec->file_has_fragment && !rec->broken;
    int result = record_storage_close(&rec->storage, rec->file, publish);
    rec->file = NULL;
    publish_stats(rec, publish && !result);
    return result;
}

/**
 * @brief 丢弃当前组片数据，关闭文件和卷，记录错误并安排后续重试。
 * @param rec 录像实例。调用前由失败的存储操作设置 errno。
 */
static void storage_error(RecordModule *rec)
{
    /* 清理过程中也会调用文件接口，先保存触发本次恢复的 errno。 */
    int error = errno ? errno : EIO;
    clear_fragment(rec);
    close_segment(rec);
    record_storage_stop(&rec->storage);
    uint64_t now = now_us();
    rec->retry_at = now ? now + (uint64_t)rec->config.retry_interval_ms * 1000 : 0;
    pthread_mutex_lock(&rec->lock);
    ++rec->stats.write_errors;
    rec->stats.last_error = error;
    pthread_mutex_unlock(&rec->lock);
    LOG_WARN("record: storage unavailable for %s, retry interval %u ms (errno=%d, %s)",
             rec->config.directory, rec->config.retry_interval_ms, error, strerror(error));
}

/**
 * @brief 为新 IDR 打开独立 MP4 并写入当前编码参数。
 * @param rec 录像实例，由写线程调用。
 * @param origin 首个视频样本的原始 DTS，单位微秒。
 * @return 0 表示文件已初始化，-1 表示由调用方进入存储错误处理。
 */
static int open_segment(RecordModule *rec, uint64_t origin)
{
    if (record_storage_reserve(&rec->storage, 4096) != 0)
        return -1;
    rec->file = record_storage_open(&rec->storage, rec->config.stream);
    if (!rec->file)
        return -1;
    rec->file_has_fragment = 0;
    rec->broken = 0;
    rec->origin = origin;
    rec->sequence = 1;
    /* 记录已写入 moov 的参数集快照，对比后续访问单元可发现需要重开文件的变更。 */
    int hevc = rec->config.video_codec == MEDIA_CODEC_H265;
    if (hevc)
        rec->file_hevc = rec->hevc;
    else
        rec->file_avc = rec->avc;
    rec->video_last_duration = 90000 / rec->config.fps;
    int result = fmp4_write_init(rec->file, rec->config.width, rec->config.height,
                                 !!rec->config.audio_group, hevc ? NULL : &rec->file_avc,
                                 hevc ? &rec->file_hevc : NULL);
    if (result)
        RECORD_LOG_ERRNO("initialize MP4 recording", rec->storage.current);
    else if ((result = fflush(rec->file)) != 0)
        RECORD_LOG_ERRNO("flush MP4 init segment", rec->storage.current);
    if (!result && rec->config.sync_fragments && (result = fsync(rec->storage.day_fd)) != 0)
        RECORD_LOG_ERRNO("sync directory after creating recording", rec->storage.current);
    if (result)
    {
        rec->broken = 1;
        return -1;
    }
    off_t size = ftello(rec->file);
    if (size < 0)
    {
        RECORD_LOG_ERRNO("get MP4 init segment size", rec->storage.current);
        return -1;
    }
    rec->file_bytes = (uint64_t)size;
    rec->storage.bytes += rec->file_bytes;
    pthread_mutex_lock(&rec->lock);
    rec->stats.last_error = 0;
    pthread_mutex_unlock(&rec->lock);
    publish_stats(rec, 0);
    return 0;
}

/**
 * @brief 检查配额并提交一组 moof/mdat，成功后更新文件大小和片段计数。
 * @param rec 已打开活动文件的录像实例。
 * @param video 本组视频轨，允许样本数为零。
 * @param audio 本组音频轨，允许样本数为零。
 * @return 0 表示已提交，-1 表示空间检查、写入、刷新或同步失败。
 */
static int commit_fragment(RecordModule *rec, const Fmp4Track *video, const Fmp4Track *audio)
{
    uint64_t size = fmp4_fragment_size(video, audio);
    if (!size)
        return -1;
    if (record_storage_reserve(&rec->storage, size) != 0)
        return -1;
    /* 进入写入阶段后，任何失败都可能留下部分 box，交由恢复扫描处理。 */
    int result = fmp4_write_fragment(rec->file, rec->sequence, video, audio);
    if (result)
        RECORD_LOG_ERRNO("write MP4 fragment to recording", rec->storage.current);
    else if ((result = fflush(rec->file)) != 0)
        RECORD_LOG_ERRNO("flush MP4 fragment", rec->storage.current);
    if (!result && rec->config.sync_fragments && (result = fdatasync(fileno(rec->file))) != 0)
        RECORD_LOG_ERRNO("sync MP4 fragment", rec->storage.current);
    if (result)
    {
        rec->broken = 1;
        return -1;
    }
    ++rec->sequence;
    rec->file_has_fragment = 1;
    rec->file_bytes += size;
    rec->storage.bytes += size;
    pthread_mutex_lock(&rec->lock);
    ++rec->stats.fragments;
    pthread_mutex_unlock(&rec->lock);
    publish_stats(rec, 0);
    return 0;
}

/**
 * @brief 从指定位置收集一段连续 AAC，供一次分片提交。
 * @param rec 持有当前 GOP 音频缓存的录像实例。
 * @param first_sample 本段起始样本索引。
 * @param[out] run 本段样本描述。没有剩余样本时 count 为 0。
 * @return 下一段的起始索引，或音频样本总数。
 */
static size_t collect_audio_run(const RecordModule *rec, size_t first_sample, Fmp4Track *run)
{
    if (first_sample >= rec->audio.count)
    {
        run->count = 0;
        return rec->audio.count;
    }

    size_t next_sample = first_sample + 1;
    while (next_sample < rec->audio.count)
    {
        /* 相邻帧正常间隔为一帧时长，允许换算到音轨时间基准时产生 1 tick 的误差。 */
        uint64_t interval = rec->audio_ticks[next_sample] - rec->audio_ticks[next_sample - 1];
        if (interval < RECORD_AAC_FRAME_TICKS - 1 || interval > RECORD_AAC_FRAME_TICKS + 1)
            break;
        ++next_sample;
    }

    /* 以本段的实际首帧时间写入 tfdt。样本描述引用原 AAC 缓冲区。 */
    run->decode_time = rec->audio_ticks[first_sample];
    run->count = next_sample - first_sample;
    memcpy(run->samples, &rec->audio.samples[first_sample], run->count * sizeof(run->samples[0]));
    return next_sample;
}

/**
 * @brief 将当前 GOP 和各段连续 AAC 写入活动文件，使用独立 tfdt 表示音频缺口。
 * @details 视频 GOP 为空时直接返回，不生成分片。下图每行是一组 moof + mdat，
 * 按行从上到下追加到同一个 MP4。图中省略了每个 moof 的 mfhd。
 *
 * @verbatim
 * (a) Video only
 * +--------------------------------+--------------------------------+
 * | moof: video traf               | mdat: Video GOP                |
 * +--------------------------------+--------------------------------+
 *
 * (b) Video + continuous AAC
 * +--------------------------------+--------------------------------+
 * | moof: video traf, audio traf   | mdat: Video GOP, AAC run #1    |
 * +--------------------------------+--------------------------------+
 *
 * (c) Video + AAC with a gap
 * +--------------------------------+--------------------------------+
 * | moof: video traf, audio traf   | mdat: Video GOP, AAC run #1    |
 * +--------------------------------+--------------------------------+
 * | moof: audio traf               | mdat: AAC run #2               |
 * +--------------------------------+--------------------------------+
 * @endverbatim
 *
 * 情况 (c) 例如音频队列丢了一帧 AAC，相邻 AAC 的起始时刻就可能相差
 * 2048 tick，视频仍可连续。视频丢包产生的 discontinuity 由 add_video()
 * 处理，先提交已有 GOP 并收片，再从具备参数集的 IDR 开始。
 *
 * mdat 只存样本字节。本实现的每段音频由一组 tfdt 和 trun 描述，
 * 播放器从 tfdt 起按每帧 1024 tick 推算后续样本的时间。
 * 把缺口后的 AAC 追加到第一段 mdat 并沿用原 trun，就会把它提前到缺口处。
 * 因此为剩余 AAC 另写 moof + mdat，用实际首帧时间设置新的 tfdt，保留缺口。
 * 所有分片提交成功后清空两轨缓存。
 * @param rec 持有待提交样本的录像实例。
 * @return 0 表示已提交或没有待写 GOP，-1 表示提交失败且仍需调用方清理缓存。
 */
static int flush_gop(RecordModule *rec)
{
    if (!rec->video.count)
        return 0;

    /* 没有可用的下一帧时，尾帧沿用最近的有效间隔。 */
    rec->video.samples[rec->video.count - 1].duration = rec->video_last_duration;

    /* 第一片始终提交整个视频 GOP，存在 AAC 时同时提交首段连续音频。 */
    Fmp4Track audio_run = {0};
    size_t next_audio_sample = collect_audio_run(rec, 0, &audio_run);
    if (commit_fragment(rec, &rec->video, &audio_run) != 0)
        return -1;

    /* 后续分片只写音频，每段以自己的首帧时间保留缺口。 */
    const Fmp4Track empty_video_track = {0};
    while (next_audio_sample < rec->audio.count)
    {
        next_audio_sample = collect_audio_run(rec, next_audio_sample, &audio_run);
        if (commit_fragment(rec, &empty_video_track, &audio_run) != 0)
            return -1;
    }
    /* 释放已提交样本的引用，下一 GOP 从空缓存开始。 */
    clear_fragment(rec);
    return 0;
}

/**
 * @brief 缓存归属于当前 GOP 的 raw AAC 样本。
 * @details 当前 GOP 由写线程上一次接收的视频起始样本确定。只要下一 IDR 尚未处理，
 * 较早 DTS 的 AAC 先被取出时就会追加到当前缓存，随后与当前视频一同提交。
 * @param rec 录像实例。
 * @param packet 借用的音频编码包，缓存成功时增加其缓冲区引用。
 */
static void add_audio(RecordModule *rec, const MediaPacket *packet)
{
    /* 首个 IDR 尚未建立视频 GOP，或存储故障使文件关闭时，AAC 没有可归入的缓存。 */
    if (!rec->file || !rec->video.count)
    {
        uint64_t skipped = ++rec->audio_without_gop;
        /* 等待 IDR 或存储恢复期间可能连续收到 AAC，只在首包和计数翻倍时打印。 */
        if ((skipped & (skipped - 1)) == 0)
            LOG_ERROR("record: dropped AAC for %s without an active video GOP "
                      "(file_open=%d, video_samples=%zu, pts_us=%" PRIu64 ", skipped=%" PRIu64 ")",
                      rec->config.stream, !!rec->file, rec->video.count, packet->pts_us, skipped);
        return;
    }
    /*
     * 新 IDR 提交旧 GOP 并成为下一组首帧后，gop_start_pts 会移到新边界。
     * 起始 PTS 更早的 AAC 可能迟于上一组的提交，也可能采集于首次开片之前。
     * 两种情况都无法归入当前 GOP。
     */
    if (packet->pts_us < rec->gop_start_pts)
    {
        uint64_t skipped = ++rec->late_audio;
        if ((skipped & (skipped - 1)) == 0)
            LOG_ERROR("record: dropped late AAC for %s (pts_us=%" PRIu64 ", gop_start_us=%" PRIu64
                      ", skipped=%" PRIu64 ")",
                      rec->config.stream, packet->pts_us, rec->gop_start_pts, skipped);
        return;
    }
    size_t index = rec->audio.count;
    /* 按文件时间原点将微秒换算为 48 kHz tick，四舍五入到最近的采样点。 */
    uint64_t tick = ((packet->pts_us - rec->origin) * 48 + 500) / 1000;
    const char *reason = NULL;
    if (index == FMP4_MAX_SAMPLES || packet->buffer->size > rec->config.queue_max_bytes - rec->fragment_bytes)
        reason = "fragment limit reached";
    else if (index && tick <= rec->audio_ticks[index - 1])
        reason = "AAC timestamp did not advance";
    if (reason)
    {
        pthread_mutex_lock(&rec->lock);
        uint64_t dropped = ++rec->stats.dropped_audio;
        pthread_mutex_unlock(&rec->lock);
        if ((dropped & (dropped - 1)) == 0)
            LOG_ERROR("record: dropped AAC for %s (%s, pts_us=%" PRIu64 ", total audio drops=%" PRIu64 ")",
                      rec->config.stream, reason, packet->pts_us, dropped);
        return;
    }
    /*
     * 按原时间戳把完整 AAC 包加入当前音轨缓存，flush_gop() 会据此写入音频起始时间。
     * 当前输入包在本次处理末尾会释放，封装缓存需持有独立引用。
     */
    media_buffer_retain(packet->buffer);
    rec->audio_refs[index] = packet->buffer;
    rec->audio_ticks[index] = tick;
    rec->audio.samples[index] =
        (Fmp4Sample){packet->buffer->data, (uint32_t)packet->buffer->size, RECORD_AAC_FRAME_TICKS, 1};
    ++rec->audio.count;
    rec->fragment_bytes += packet->buffer->size;
}

/**
 * @brief 将 HEVC 访问单元转换成 hvc1 样本。
 * @param rec 持有参数集缓存的录像实例。
 * @param buffer 借用的 Annex-B 缓冲。
 * @param[out] sample 成功后由录像线程负责释放。
 * @param[out] size 样本字节数，无视频编码片时为零。
 * @param[out] idr 样本是否包含 IDR。
 * @return 成功为 0，长度、内存或格式错误为 -1。
 */
static int record_hevc_sample(RecordModule *rec, const MediaBuffer *buffer,
                              uint8_t **sample, uint32_t *size, int *idr)
{
    /* 三字节 Annex-B 起始码换为四字节长度时，每个 NAL 最多增长一字节。 */
    if (buffer->size > UINT32_MAX / 2) {
        LOG_ERROR("record: HEVC sample too large stream=%s bytes=%zu", rec->config.stream, buffer->size);
        return -1;
    }
    size_t capacity = buffer->size + buffer->size / 5;
    uint8_t *output = malloc(capacity);
    if (!output) {
        RECORD_LOG_ERRNO("allocate HEVC sample buffer", rec->config.stream);
        return -1;
    }
    size_t length = 0;
    int changed;
    if (media_hevc_make_sample(buffer->data, buffer->size, &rec->hevc, output, capacity,
                               &length, idr, &changed) != 0) {
        free(output);
        return -1;
    }
    *sample = output;
    *size = (uint32_t)length;
    return 0;
}

/**
 * @brief 处理视频访问单元，必要时提交 GOP 或重开文件。
 * @param rec 写线程独占文件和封装缓存的录像实例。
 * @param item 借用的队列项，含 Annex-B 包和丢包造成的连续性断点。
 * @return 正常处理或跳过当前包返回 0；存储失败返回 -1 以触发复查。
 */
static int add_video(RecordModule *rec, const QueueItem *item)
{
    /*
     * 录像卷未打开时，由后续视频包推动复查。正常情况下在 retry_at 前跳过该包，
     * 到期后尝试重新打开录像目录并恢复可用的临时录像。存储就绪后继续检查当前包能否开片。
     */
    if (rec->storage.root_fd < 0)
    {
        uint64_t now = rec->retry_at ? now_us() : 0;
        if (now && now < rec->retry_at)
            return 0;
        if (start_storage(rec) != 0)
            return -1;
    }
    const MediaPacket *packet = &item->packet;
    /* 这里用的是原始 DTS，单位微秒，后续用它确定 GOP 边界、文件时长和样本时长。 */
    uint64_t pts = packet->dts_us;
    uint32_t size;
    uint8_t *avcc;
    int idr;
    /* AVC/HEVC 分别缓存参数集，归一化后的样本均使用四字节长度前缀写到 mdat。 */
    int hevc = rec->config.video_codec == MEDIA_CODEC_H265;
    int parsed = hevc ? record_hevc_sample(rec, packet->buffer, &avcc, &size, &idr) :
                 fmp4_avc_sample(packet->buffer->data, packet->buffer->size, &rec->avc, &avcc, &size, &idr);
    if (parsed != 0)
    {
        /* 当前包无法入缓存。先尽可能提交之前的连续样本，再关闭文件并等待下一个可用 IDR。 */
        if (flush_gop(rec) != 0)
            return -1;
        return close_segment(rec);
    }
    /*
     * 文件初始化时已冻结解码配置，参数集任何变化都需要重新开片。
     * 入队丢包可能打断参考帧链，DTS 停滞、倒退或向前跳变超过 2 秒也视为断点。
     */
    int changed = rec->file && (hevc ? memcmp(&rec->hevc, &rec->file_hevc, sizeof(rec->hevc)) :
                                      memcmp(&rec->avc, &rec->file_avc, sizeof(rec->avc))) != 0;
    int reset = item->discontinuity || changed ||
                (rec->file && rec->video.count &&
                 (pts <= rec->video_last_pts || pts - rec->video_last_pts > RECORD_VIDEO_GAP_US));
    if (rec->file && size && rec->video.count && !reset)
    {
        /*
         * 用文件时间原点将当前 DTS 从微秒换算到 90 kHz 时间基准。
         * 当前 tick 与上一帧 tick 的差值用于回填上一帧的时长，例如 40 ms 对应 3600 tick。
         * 即使微秒值递增，取整后也可能落在同一 tick，此时按断点处理，避免产生零时长样本。
         */
        uint64_t tick = ((pts - rec->origin) * 9 + 50) / 100;
        if (tick <= rec->video_last_tick)
            reset = 1;
        else
        {
            rec->video_last_duration = (uint32_t)(tick - rec->video_last_tick);
            rec->video.samples[rec->video.count - 1].duration = rec->video_last_duration;
        }
    }
    /*
     * 此时 rec->video 和 rec->audio 仍保存旧 GOP 的样本，新 IDR 尚未加入。
     * 先写出旧 GOP，大小阈值使用写出后的文件字节数判断。连续性断点直接收片，
     * 正常 IDR 边界仅在达到文件时长或已启用的大小阈值时收片。
     * 当前文件继续使用时，新 IDR 只开启下一组 GOP 缓存。
     */
    if (rec->file && (reset || idr))
    {
        if (flush_gop(rec) != 0)
            goto fail;
        if ((reset || (pts - rec->origin >= (uint64_t)rec->config.segment_seconds * 1000000) ||
             (rec->config.segment_max_bytes && rec->file_bytes >= rec->config.segment_max_bytes)) &&
            close_segment(rec) != 0)
            goto fail;
    }
    /*
     * size 为零时只保留解析得到的参数集。没有活动文件时，
     * 等同时具备 IDR 和完整解码参数集再写初始化段，保证从首帧独立解码。
     */
    int ready = hevc ? media_hevc_config_ready(&rec->hevc) : rec->avc.sps_size && rec->avc.pps_size;
    if (!size || (!rec->file && (!idr || !ready)))
    {
        free(avcc);
        return 0;
    }
    if (!rec->file && open_segment(rec, pts) != 0)
        goto fail;
    /*
     * 封装缓存受视频样本槽位以及音视频负载合计字节数限制。
     * 这里用 fragment_bytes 单独计账。当前包放不下时先丢弃它，
     * 再尝试保存已缓存的连续部分并收片，后续从新 IDR 恢复。
     */
    if (rec->video.count == FMP4_MAX_SAMPLES || size > rec->config.queue_max_bytes - rec->fragment_bytes)
    {
        LOG_ERROR("record: video fragment limit reached for %s "
                  "(buffered samples=%zu, buffered bytes=%zu, incoming bytes=%" PRIu32 ", limit=%zu bytes)",
                  rec->config.stream, rec->video.count, rec->fragment_bytes, size, rec->config.queue_max_bytes);
        free(avcc);
        pthread_mutex_lock(&rec->lock);
        ++rec->stats.dropped_video;
        pthread_mutex_unlock(&rec->lock);
        if (flush_gop(rec) != 0)
            return -1;
        return close_segment(rec);
    }
    rec->video_last_pts = pts;
    rec->video_last_tick = ((pts - rec->origin) * 9 + 50) / 100;
    if (!rec->video.count)
    {
        /*
         * decode_time 是 MP4 fragment 的起点，用文件内 90 kHz tick 表示。
         * gop_start_pts 则保留原始微秒时间，供 add_audio() 判断迟到的 AAC 能否加入此 GOP。
         */
        rec->video.decode_time = rec->video_last_tick;
        rec->gop_start_pts = pts;
    }
    /*
     * 将当前 AVCC 样本的指针和元数据放入 GOP 的下一个槽位，再增加样本计数。
     * flush_gop() 提交时，封装器直接用该指针写 mdat，并用 size、duration、idr
     * 生成 trun 的样本表。先用最近的帧间隔暂填 duration，再由连续帧用实测 DTS 差回填。
     * AVCC 样本内存由 GOP 持有，提交或丢弃该 GOP 时统一释放。
     */
    rec->video.samples[rec->video.count++] = (Fmp4Sample){avcc, size, rec->video_last_duration, idr};
    rec->fragment_bytes += size;
    return 0;
fail:
    {
        /* 当前 AVCC 尚未移交给 GOP 缓存，释放后保留 errno 供调用方记录并重试。 */
        int error = errno;
        free(avcc);
        errno = error;
    }
    return -1;
}

/** @brief 排空队列后提交尾部 GOP、发布文件并释放录像卷。仅由写线程调用。 */
static void finish_recording(RecordModule *rec)
{
    if (rec->file && (flush_gop(rec) != 0 || close_segment(rec) != 0))
        storage_error(rec);
    clear_fragment(rec);
    record_storage_stop(&rec->storage);
}

/**
 * @brief 录像线程入口，负责打开存储、写入、失败恢复与停止收片。
 * @param opaque 创建线程时传入的 RecordModule 实例。
 * @return 退出时返回 NULL。
 */
static void *record_worker(void *opaque)
{
    RecordModule *rec = opaque;
    if (!rec)
    {
        LOG_ERROR("record: cannot start worker without a recorder instance");
        return NULL;
    }

    QueueItem item;
    RecordWork action;
    if (start_storage(rec) != 0)
        storage_error(rec);
    /* 写线程消费队列，暂停时先收片，退出时统一释放存储资源。 */
    while ((action = take_packet(rec, &item)) != RECORD_WORK_EXIT)
    {
        if (action == RECORD_WORK_FINISH_SEGMENT)
        {
            finish_recording(rec);
            rec->retry_at = 0;
            /* 在旧文件关闭后放行新包，恢复时由下一次 IDR 开新文件。 */
            pthread_mutex_lock(&rec->lock);
            rec->queues[MEDIA_FRAME_TYPE_VIDEO].gap = 0;
            rec->pause_pending = 0;
            pthread_mutex_unlock(&rec->lock);
            continue;
        }
        if (item.packet.frame_type == MEDIA_FRAME_TYPE_VIDEO)
        {
            if (add_video(rec, &item) != 0)
                storage_error(rec);
        }
        else
            add_audio(rec, &item.packet);
        media_packet_reset(&item.packet);
    }
    finish_recording(rec);
    return NULL;
}

RecordModule *record_create(const RecordConfig *config)
{
    if (!config)
    {
        LOG_ERROR("record: missing recorder configuration");
        return NULL;
    }
    if (config->video_codec != MEDIA_CODEC_NONE && config->video_codec != MEDIA_CODEC_H264 &&
        config->video_codec != MEDIA_CODEC_H265)
    {
        LOG_ERROR("record: unsupported video codec %d", config->video_codec);
        return NULL;
    }
    if (!config->directory || config->directory[0] != '/' || !config->stream || !config->stream[0])
    {
        LOG_ERROR("record: expected an absolute directory and a stream name (directory=%s, stream=%s)",
                  config->directory ? config->directory : "(unset)", config->stream ? config->stream : "(unset)");
        return NULL;
    }
    if (!config->width || config->width > UINT16_MAX ||
        !config->height || config->height > UINT16_MAX || !config->fps || config->fps > 90000 ||
        !config->queue_max_bytes || config->queue_max_bytes > 67108864 || !config->segment_seconds)
    {
        LOG_ERROR("record: invalid limits for %s (size=%ux%u, fps=%u, queue=%zu bytes, segment=%u s)",
                  config->stream, config->width, config->height, config->fps,
                  config->queue_max_bytes, config->segment_seconds);
        return NULL;
    }
    if (config->stream[strspn(config->stream, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")])
    {
        LOG_ERROR("record: invalid characters in stream name '%s'", config->stream);
        return NULL;
    }
    if (config->mount_point && config->mount_point[0])
    {
        size_t length = strlen(config->mount_point);
        if (strncmp(config->directory, config->mount_point, length) != 0 ||
            config->directory[length] != '/')
        {
            LOG_ERROR("record: directory %s must be below mount point %s", config->directory, config->mount_point);
            return NULL;
        }
    }
    RecordModule *rec = calloc(1, sizeof(*rec));
    if (!rec)
    {
        RECORD_LOG_ERRNO("allocate recorder", config->stream);
        return NULL;
    }
    rec->config = *config;
    if (rec->config.video_codec == MEDIA_CODEC_NONE)
        rec->config.video_codec = MEDIA_CODEC_H264;
    rec->stats.desired_recording = 1;
    rec->storage.directory = config->directory;
    rec->storage.mount_point = config->mount_point;
    rec->storage.quota = config->max_total_bytes;
    rec->storage.reserve = config->min_free_bytes;
    rec->storage.root_fd = -1;
    rec->storage.day_fd = -1;
    pthread_condattr_t attr;
    const char *operation = "initialize queue mutex";
    int result = pthread_mutex_init(&rec->lock, NULL);
    if (result)
        goto fail;
    operation = "initialize queue condition attributes";
    result = pthread_condattr_init(&attr);
    if (result)
        goto fail_lock;
    /* 条件变量与入队时间使用同一时钟，交错等待不受日期校时影响。 */
    operation = "set queue condition clock";
    result = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!result)
    {
        operation = "initialize queue condition variable";
        result = pthread_cond_init(&rec->ready, &attr);
    }
    log_pthread_error(pthread_condattr_destroy(&attr), "destroy queue condition attributes", config->stream);
    if (result)
        goto fail_lock;
    operation = "start recording worker";
    result = pthread_create(&rec->thread, NULL, record_worker, rec);
    if (!result)
        return rec;
    log_pthread_error(pthread_cond_destroy(&rec->ready), "destroy queue condition variable", config->stream);
fail_lock:
    log_pthread_error(pthread_mutex_destroy(&rec->lock), "destroy queue mutex", config->stream);
fail:
    log_pthread_error(result, operation, config->stream);
    free(rec);
    return NULL;
}

void record_destroy(RecordModule *rec)
{
    if (!rec)
        return;
    pthread_mutex_lock(&rec->lock);
    rec->stopping = 1;
    int error = pthread_cond_signal(&rec->ready);
    pthread_mutex_unlock(&rec->lock);
    log_pthread_error(error, "wake worker for shutdown", rec->config.stream);
    error = pthread_join(rec->thread, NULL);
    if (error)
    {
        /* 写线程是否退出尚不明确，保留其可能仍在使用的资源。 */
        log_pthread_error(error, "join recording worker", rec->config.stream);
        return;
    }
    log_pthread_error(pthread_cond_destroy(&rec->ready), "destroy queue condition variable", rec->config.stream);
    log_pthread_error(pthread_mutex_destroy(&rec->lock), "destroy queue mutex", rec->config.stream);
    free(rec);
}

int record_set_override(RecordModule *rec, RecordOverrideMode mode)
{
    if (!rec)
    {
        LOG_ERROR("record: cannot set override mode %d without a recorder instance", mode);
        return -1;
    }
    if (mode != RECORD_OVERRIDE_AUTO && mode != RECORD_OVERRIDE_ON && mode != RECORD_OVERRIDE_OFF)
    {
        LOG_ERROR("record: invalid override mode %d for %s", mode, rec->config.stream);
        return -1;
    }

    int error = 0;
    pthread_mutex_lock(&rec->lock);
    if (rec->stopping)
    {
        pthread_mutex_unlock(&rec->lock);
        LOG_ERROR("record: cannot set override mode %d for %s while stopping", mode, rec->config.stream);
        return -1;
    }
    if (rec->stats.override_mode != mode)
    {
        rec->stats.override_mode = mode;
        rec->stats.desired_recording = mode != RECORD_OVERRIDE_OFF;
        if (mode == RECORD_OVERRIDE_OFF)
        {
            rec->pause_pending = 1;
            error = pthread_cond_signal(&rec->ready);
        }
    }
    pthread_mutex_unlock(&rec->lock);
    if (error)
    {
        log_pthread_error(error, "wake worker for recording override", rec->config.stream);
        return -1;
    }
    return 0;
}

/** @brief 调用方持有队列锁时判断录像是否接受新包。 */
static int accepts_packets(const RecordModule *rec)
{
    return rec->stats.desired_recording && !rec->pause_pending && !rec->stopping;
}

/**
 * @brief 尝试将包加入对应轨道队列，视频溢出时标记下一次成功入队的断点。
 * @param rec 已完成订阅检查的录像实例。
 * @param type 目标轨道类型，由对外接口传入视频或音频。
 * @param packet 借用的输入包。
 * @return RecordEnqueueResult 入队、跳过、队列超限或包非法。
 */
static RecordEnqueueResult enqueue(RecordModule *rec, MediaFrameType type, const MediaPacket *packet)
{
    /* 在加锁之前校验负载、轨道类型和编码格式。 */
    const char *track = type == MEDIA_FRAME_TYPE_VIDEO ? "video" : "audio";
    MediaCodecType codec = type == MEDIA_FRAME_TYPE_VIDEO ? rec->config.video_codec : MEDIA_CODEC_AAC;
    if (!packet || !packet->buffer || !packet->buffer->data || !packet->buffer->size)
    {
        LOG_ERROR("record: invalid %s packet for %s (packet or payload is missing or empty)",
                  track, rec->config.stream);
        return RECORD_ENQUEUE_ERR_INVALID_PACKET;
    }
    if (packet->frame_type != type || packet->codec != codec)
    {
        LOG_ERROR("record: invalid %s packet for %s (frame_type=%d expected=%d, codec=%d expected=%d)",
                  track, rec->config.stream, packet->frame_type, type, packet->codec, codec);
        return RECORD_ENQUEUE_ERR_INVALID_PACKET;
    }

    /* 取时钟失败时仍可录像，写线程会跳过该包的交错等待。 */
    uint64_t arrival = now_us();
    /* 接收状态、容量检查和入队计账使用同一把锁，防止两个生产者同时占用剩余空间。 */
    pthread_mutex_lock(&rec->lock);
    PacketQueue *queue = &rec->queues[type];
    if (!accepts_packets(rec))
    {
        pthread_mutex_unlock(&rec->lock);
        return RECORD_ENQUEUE_SKIPPED;
    }

    /* 音视频分别限制队列槽位，并共用一份负载字节额度。 */
    if (queue->size == FMP4_MAX_SAMPLES || packet->buffer->size > rec->config.queue_max_bytes - rec->stats.queue_bytes)
    {
        /* 视频包被丢弃后，下一次成功入队时显式通知写线程参考链已断。 */
        if (type == MEDIA_FRAME_TYPE_VIDEO)
        {
            queue->gap = 1;
            ++rec->stats.dropped_video;
        }
        else
            ++rec->stats.dropped_audio;
        uint64_t rejected = ++queue->rejected;
        size_t queued_samples = queue->size;
        uint64_t queued_bytes = rec->stats.queue_bytes;
        pthread_mutex_unlock(&rec->lock);
        /* 第一次和计数翻倍时在锁外打印，持续过载时仍保留每次丢包的统计。 */
        if ((rejected & (rejected - 1)) == 0)
            LOG_ERROR("record: %s queue limit reached for %s "
                      "(queued samples=%zu/%d, queued bytes=%" PRIu64 "/%zu, incoming bytes=%zu, drops=%" PRIu64 ")",
                      track, rec->config.stream, queued_samples, FMP4_MAX_SAMPLES, queued_bytes,
                      rec->config.queue_max_bytes, packet->buffer->size, rejected);
        return RECORD_ENQUEUE_ERR_QUEUE_FULL;
    }

    /* head 指向队首，向后数 size 个槽即为队尾空位，取模实现回绕。 */
    QueueItem *item = &queue->items[(queue->head + queue->size) % FMP4_MAX_SAMPLES];
    /* 队列复制包的元数据并增加缓冲区引用，音视频负载继续共享。 */
    media_packet_copy_ref(&item->packet, packet);
    /* 单调时钟用于出队时的交错等待，断点只随下一次成功入队的包传递一次。 */
    item->arrival = arrival;
    item->discontinuity = queue->gap;
    queue->gap = 0;
    ++queue->size;
    rec->stats.queue_bytes += packet->buffer->size;
    /* 队列项和字节统计更新后再唤醒录像线程。 */
    int error = pthread_cond_signal(&rec->ready);
    pthread_mutex_unlock(&rec->lock);
    log_pthread_error(error, "wake worker for queued packet", rec->config.stream);
    return RECORD_ENQUEUE_ACCEPTED;
}

RecordEnqueueResult record_enqueue_video(RecordModule *rec, int stream_idx, const MediaPacket *packet)
{
    if (!rec)
    {
        LOG_ERROR("record: cannot enqueue video without a recorder instance (stream index=%d)", stream_idx);
        return RECORD_ENQUEUE_SKIPPED;
    }
    if (stream_idx < 0)
    {
        LOG_ERROR("record: invalid video stream index %d for %s", stream_idx, rec->config.stream);
        return RECORD_ENQUEUE_ERR_INVALID_PACKET;
    }
    if (stream_idx != rec->config.stream_index)
    {
        LOG_ERROR("record: cannot enqueue video for %s (stream index=%d, expected=%d)",
                  rec->config.stream, stream_idx, rec->config.stream_index);
        return RECORD_ENQUEUE_SKIPPED;
    }
    return enqueue(rec, MEDIA_FRAME_TYPE_VIDEO, packet);
}

RecordEnqueueResult record_enqueue_audio(RecordModule *rec, AudioEncoderRuntimeGroupId group, const MediaPacket *packet)
{
    if (!rec)
    {
        LOG_ERROR("record: cannot enqueue audio without a recorder instance (group=%" PRIu64 ")", group);
        return RECORD_ENQUEUE_SKIPPED;
    }
    if (group == AUDIO_ENCODER_INVALID_GROUP_ID)
    {
        LOG_ERROR("record: invalid audio encoder group %" PRIu64 " for %s", group, rec->config.stream);
        return RECORD_ENQUEUE_ERR_INVALID_PACKET;
    }
    if (group != rec->config.audio_group)
    {
        LOG_ERROR("record: cannot enqueue audio for %s (group=%" PRIu64 ", expected=%" PRIu64 ")",
                  rec->config.stream, group, rec->config.audio_group);
        return RECORD_ENQUEUE_SKIPPED;
    }
    return enqueue(rec, MEDIA_FRAME_TYPE_AUDIO, packet);
}

int record_needs_audio_group(RecordModule *rec, AudioEncoderRuntimeGroupId group)
{
    if (!rec)
    {
        LOG_ERROR("record: cannot query audio demand without a recorder instance (group=%" PRIu64 ")", group);
        return 0;
    }
    if (group == AUDIO_ENCODER_INVALID_GROUP_ID)
    {
        LOG_ERROR("record: cannot query audio demand for %s with an invalid encoder group (%" PRIu64 ")",
                  rec->config.stream, group);
        return 0;
    }
    if (group != rec->config.audio_group)
    {
        LOG_ERROR("record: cannot query audio demand for %s (group=%" PRIu64 ", expected=%" PRIu64 ")",
                  rec->config.stream, group, rec->config.audio_group);
        return 0;
    }

    int error = pthread_mutex_lock(&rec->lock);
    if (error)
    {
        log_pthread_error(error, "lock queue for audio demand query", rec->config.stream);
        return 0;
    }
    int needs_audio = accepts_packets(rec);
    error = pthread_mutex_unlock(&rec->lock);
    if (error)
    {
        log_pthread_error(error, "unlock queue after audio demand query", rec->config.stream);
        return 0;
    }
    return needs_audio;
}

void record_get_stats(RecordModule *rec, RecordStats *stats)
{
    if (!stats)
        return;
    if (!rec)
    {
        memset(stats, 0, sizeof(*stats));
        return;
    }
    pthread_mutex_lock(&rec->lock);
    *stats = rec->stats;
    pthread_mutex_unlock(&rec->lock);
}
