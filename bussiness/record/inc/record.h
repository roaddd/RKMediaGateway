/** @file record.h
 *  @brief 连续录像实例的配置、编码包提交和运行统计接口。
 */
#ifndef RKIPCAM_RECORD_H
#define RKIPCAM_RECORD_H

#include "audioEncoder.h"
#include "mediaPacket.h"
/* TODO: 根据拔插实测的恢复时延，评估使用块设备事件提前唤醒存储复查。 */
typedef struct RecordModule RecordModule;

/** @brief 录像的运行期手动覆盖模式。 */
typedef enum {
    RECORD_OVERRIDE_AUTO = 0, /**< 按配置的连续录像策略运行。 */
    RECORD_OVERRIDE_ON,       /**< 请求录像。 */
    RECORD_OVERRIDE_OFF       /**< 排空队列并停止录像。 */
} RecordOverrideMode;

/** @brief 录像输入队列的提交结果。 */
typedef enum {
    RECORD_ENQUEUE_ACCEPTED = 1,           /**< 已入队，队列持有一份数据引用。 */
    RECORD_ENQUEUE_SKIPPED = 0,            /**< 模块未初始化、未订阅该路输入或当前停止接收。 */
    RECORD_ENQUEUE_ERR_QUEUE_FULL = -1,    /**< 轨道队列槽位已满或音视频共用的字节额度不足。 */
    RECORD_ENQUEUE_ERR_INVALID_PACKET = -2 /**< 输入来源标识、负载或音视频编码格式非法。 */
} RecordEnqueueResult;

typedef struct {
    const char *directory;          /**< 录像目录的绝对路径。 */
    const char *mount_point;        /**< 必须存在的挂载点，空值允许普通目录。 */
    const char *stream;             /**< 用于文件命名的码流名称。 */
    int stream_index;               /**< 用于筛选输入包的码流索引。 */
    unsigned width;                 /**< 视频轨宽度，单位像素。 */
    unsigned height;                /**< 视频轨高度，单位像素。 */
    unsigned fps;                   /**< 标称帧率，用于缺少后继帧时估算时长。 */
    AudioEncoderRuntimeGroupId audio_group; /**< AAC 编码组，0 表示纯视频。 */
    uint64_t segment_max_bytes;    /**< 文件轮转字节阈值，0 表示关闭大小触发。 */
    uint64_t max_total_bytes;      /**< 录像占用配额，0 表示不限。 */
    uint64_t min_free_bytes;       /**< 文件系统最小预留可用字节数。 */
    unsigned segment_seconds;     /**< 文件轮转目标时长，单位秒，实际切点对齐 IDR。 */
    unsigned retry_interval_ms;    /**< 存储失败后的最小重试间隔，单位毫秒。 */
    size_t queue_max_bytes;         /**< 入队负载上限，也单独用于封装缓存限额，单位字节。 */
    int sync_fragments;             /**< 非零时每次提交 fragment 后同步文件数据。 */
    MediaCodecType video_codec;     /**< 录像订阅的视频编码；零值保持 H.264 默认行为。 */
} RecordConfig;

typedef struct {
    uint64_t segments;             /**< 正常关闭并发布的文件数。 */
    uint64_t fragments;            /**< 成功提交的 moof/mdat 组数。 */
    uint64_t recovered;            /**< 从临时文件恢复并发布的文件数。 */
    uint64_t deleted;              /**< 循环覆盖删除的文件数。 */
    uint64_t dropped_video;        /**< 录像入队或封装限额触发的视频丢包数。 */
    uint64_t dropped_audio;        /**< 录像入队或组片时计入统计的音频丢包数。 */
    uint64_t write_errors;         /**< 导致存储重试的累计错误次数。 */
    uint64_t queue_bytes;          /**< 队列中持有的负载字节数。 */
    uint64_t stored_bytes;         /**< 最近一次发布的录像目录计账字节数。 */
    int last_error;                /**< 最近存储错误的 errno，新文件打开成功后清零。 */
    int recording;                 /**< 最近发布快照时是否打开了活动文件。 */
    RecordOverrideMode override_mode; /**< 当前请求的手动覆盖模式。 */
    int desired_recording;         /**< 策略是否要求录像，实际写入还需可用存储和 IDR。 */
} RecordStats;

/**
 * @brief 创建连续录像实例并启动写线程，存储探测由该线程执行。
 * @param config 输入配置。字段按值复制，字符串须存活到销毁完成。
 * @return 成功时返回实例，配置无效或初始化失败时返回 NULL。
 */
RecordModule *record_create(const RecordConfig *config);

/**
 * @brief 请求写线程排空队列并关闭活动文件，等待线程退出后释放实例。
 * @param rec 录像实例，允许为 NULL。
 * @note 调用前须停止使用该实例的生产者、控制调用和统计查询。
 */
void record_destroy(RecordModule *rec);

/**
 * @brief 异步更新录像的手动覆盖。只修改运行状态，写线程负责排空、收片和恢复。
 * @param rec 已初始化的录像实例。
 * @param mode 目标覆盖模式。
 * @return 0 已接受，-1 表示参数无效或实例正在销毁。
 */
int record_set_override(RecordModule *rec, RecordOverrideMode mode);

/**
 * @brief 尝试提交一个完整 Annex-B 视频访问单元。
 * @param rec 录像实例，允许为 NULL。
 * @param stream_idx 输入码流索引。
 * @param packet 输入 H.264 包，时间戳单位为微秒。
 * @return RecordEnqueueResult 入队、跳过、队列超限或包非法。
 * @note 调用方应先筛选已启用的实例和已绑定的码流，提交到空实例或其他码流会记录错误。
 * @note 入队成功时模块增加数据引用，调用方仍释放自己的引用。提交过程不等待队列空间或磁盘 I/O。
 */
RecordEnqueueResult record_enqueue_video(RecordModule *rec, int stream_idx, const MediaPacket *packet);

/**
 * @brief 尝试提交一帧 raw AAC-LC。
 * @param rec 录像实例，允许为 NULL。
 * @param group 输入音频编码组的运行时 ID。
 * @param packet 输入音频包，时间戳单位为微秒。
 * @return RecordEnqueueResult 入队、跳过、队列超限或包非法。
 * @note 调用方应先筛选已启用的实例和已绑定的编码组。
 */
RecordEnqueueResult record_enqueue_audio(RecordModule *rec, AudioEncoderRuntimeGroupId group, const MediaPacket *packet);

/**
 * @brief 查询录像当前是否需要指定音频组继续编码。
 * @param rec 录像实例，允许为 NULL。
 * @param group 待查询的音频组运行时 ID。
 * @return 当前需要该组继续编码时返回 1，其他情况返回 0。
 * @note 空实例或非已绑定编码组会记录错误，已绑定编码组在录像暂停时正常返回 0。
 */
int record_needs_audio_group(RecordModule *rec, AudioEncoderRuntimeGroupId group);

/**
 * @brief 获取线程安全的统计快照。
 * @param rec 录像实例，NULL 时输出全零。
 * @param[out] stats 统计结果，NULL 时直接返回。
 */
void record_get_stats(RecordModule *rec, RecordStats *stats);

#endif
