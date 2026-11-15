/**
 * @file audioPlayback.h
 * @brief ALSA PCM 音频播放类对外接口。
 */

#ifndef __AUDIO_PLAYBACK_H__
#define __AUDIO_PLAYBACK_H__

#include "commonDef.h"

#include <cstddef>
#include <cstdint>
#include <memory>

#define AUDIO_PLAYBACK_DEFAULT_DEVICE "hw:0,0"
#define AUDIO_PLAYBACK_DEFAULT_SAMPLE_RATE 48000
#define AUDIO_PLAYBACK_DEFAULT_CHANNELS 2
#define AUDIO_PLAYBACK_DEFAULT_PERIOD_FRAMES 960
#define AUDIO_PLAYBACK_DEFAULT_BUFFER_PERIODS 4
#define AUDIO_PLAYBACK_DEFAULT_START_THRESHOLD_PERIODS 2

namespace rkmedia {

/** @brief AudioPlayback 当前支持的 PCM 样本格式。 */
enum AudioPlaybackSampleFormat {
    AUDIO_PLAYBACK_SAMPLE_FORMAT_INVALID = 0, /* 无效格式，传入时将使用默认格式。 */
    AUDIO_PLAYBACK_SAMPLE_FORMAT_S16_LE = 1  /* 16-bit 有符号小端 PCM。 */
};

/** @brief ALSA Playback 初始化配置。 */
struct AudioPlaybackConfig {
    const char *device_name;          /* ALSA PCM 设备名，例如 hw:0,0 或 default。 */
    int sample_rate;                  /* 每秒每声道的采样数，对讲默认为 48000 Hz。 */
    int channels;                     /* 写入 ALSA 硬件的声道数，RK809 数字侧使用双声道。 */
    AudioPlaybackSampleFormat format; /* PCM 样本格式，当前只支持 S16_LE。 */
    int period_frames;                /* 期望的单个 ALSA period 帧数，48000 Hz 下 960 帧为 20 ms。 */
    int buffer_periods;               /* 期望的 ALSA 环形缓冲区 period 数，默认为 4。 */
    int start_threshold_periods;      /* 启动播放前需要积累的 period 数，默认为 2。 */
};

/** @brief AudioPlayback 运行统计。 */
struct AudioPlaybackStats {
    uint64_t written_frames; /* 已成功交付给 ALSA 的 PCM 帧总数。 */
    uint64_t xrun_count;     /* 累计检测并恢复的 Playback underrun 次数。 */
};

/** @brief 与 ALSA 类型解耦的播放状态；未列出的底层状态统一归为 OTHER。 */
enum AudioPlaybackState {
    AUDIO_PLAYBACK_STATE_INVALID = 0, /* 未取得有效状态。 */
    AUDIO_PLAYBACK_STATE_PREPARED,    /* 已准备，尚未达到自动启动阈值。 */
    AUDIO_PLAYBACK_STATE_RUNNING,     /* 硬件正在消费播放数据。 */
    AUDIO_PLAYBACK_STATE_XRUN,        /* 播放欠载，时间连续性已中断。 */
    AUDIO_PLAYBACK_STATE_SUSPENDED,   /* 设备挂起，不能按正常播放时序解释。 */
    AUDIO_PLAYBACK_STATE_DRAINING,    /* 正在排空已提交数据。 */
    AUDIO_PLAYBACK_STATE_OTHER       /* 其他状态，例如 SETUP、PAUSED、DISCONNECTED。 */
};

/** @brief 一次播放状态查询；是观测值，不是硬件逐样本播放时间戳。 */
struct AudioPlaybackTiming {
    uint64_t query_begin_us;       /* 查询开始的 CLOCK_MONOTONIC 时间，单位微秒。 */
    uint64_t query_end_us;         /* 查询结束时间；实际采样时刻位于这一时间区间附近。 */
    AudioPlaybackState state;      /* 查询得到的播放状态。 */
    bool delay_valid;              /* 仅正常 RUNNING 且非负延迟时为 true；不能把无效值当成零延迟。 */
    int64_t delay_frames;          /* 驱动报告的播放延迟，单位 PCM 帧；保留异常负值供诊断。 */
    int64_t delay_us;              /* delay_frames 按实际采样率换算的微秒数，不包含声学传播延迟。 */
    uint64_t available_frames;     /* 同一次状态查询报告的可写空间；不是播放延迟。 */
    uint64_t buffer_frames;        /* 初始化时协商的缓冲区容量，不是当前排队帧数。 */
    uint64_t start_threshold_frames; /* 初始化时采用的自动启动阈值。 */
    uint64_t written_frames;       /* 查询时累计成功交付 ALSA 的帧数，不等于已发声帧数。 */
    uint64_t xrun_count;           /* 查询时累计的播放 XRUN 恢复次数。 */
};

/**
 * @description: ALSA PCM 播放类。
 *
 * 该类将 ALSA 参数协商、部分写入、XRUN/suspend 恢复和资源生命周期
 * 隐藏在私有实现中。构造函数不打开设备，调用者必须通过 init() 获取
 * 可判断的 MediaResult；同一对象重新初始化前必须先调用 deinit()。
 */
class AudioPlayback {
public:
    AudioPlayback();
    ~AudioPlayback();

    /**
     * @description: 打开 ALSA Playback 设备并配置硬件、软件参数。
     * @param config 期望配置，为 NULL 时使用默认值。
     */
    MediaResult init(const AudioPlaybackConfig *config);

    /**
     * @description: 阻塞写入指定数量的交错 PCM 帧，内部补齐部分写入并恢复 XRUN。
     * @param data PCM 数据首地址，格式和声道数必须与初始化配置一致。
     * @param frame_count PCM 帧数，不是样本数或字节数。
     */
    MediaResult write(const void *data, size_t frame_count);

    /** @description: 等待已提交的 PCM 全部播放完毕。 */
    MediaResult drain();

    /**
     * @description: 返回 ALSA 协商后的实际配置。
     * @param config 输出配置，其 device_name 在本对象 deinit() 前有效。
     */
    MediaResult getConfig(AudioPlaybackConfig *config) const;

    /** @description: 获取播放帧数和 XRUN 运行统计快照。 */
    MediaResult getStats(AudioPlaybackStats *stats) const;

    /**
     * @description: 查询播放状态、驱动报告延迟及本机单调时间区间，不恢复或改变播放状态。
     * @param timing 输出快照，不能为 NULL；失败时清零，仅 MEDIA_OK 时快照有效。
     * @return MEDIA_OK 查询成功；否则返回参数、未就绪或底层查询错误。
     * @note 在播放所属线程调用，与 write/drain/init/deinit 串行；不支持跨线程关闭设备。
     *       PREPARED/XRUN 等状态可查询，但 delay_valid 为 false。结果不覆盖外接音箱
     *       内部处理和空气传播延迟，不能直接等同 APM 的完整 path_delay_ms。
     */
    MediaResult getTiming(AudioPlaybackTiming *timing) const;

    /** @description: 立即停止播放并释放 ALSA 资源，尚未播放数据会被丢弃。 */
    MediaResult deinit();

private:
    class Impl;
    std::unique_ptr<Impl> impl_; /* 私有实现，用于隐藏 ALSA 类型和运行状态。 */

    /** @description: 释放初始化过程中已获取的资源并重置状态。 */
    void releaseAfterInitFailure();

    /** @description: 从 Playback underrun 或设备 suspend 状态恢复。 */
    MediaResult recover(int error_code);

    AudioPlayback(const AudioPlayback &) = delete;
    AudioPlayback &operator=(const AudioPlayback &) = delete;
};

} // namespace rkmedia

#endif /* __AUDIO_PLAYBACK_H__ */
