#ifndef __AUDIO_CAPTURE_H__
#define __AUDIO_CAPTURE_H__

#include <stddef.h>
#include <stdint.h>
#include "commonDef.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_CAPTURE_DEFAULT_DEVICE "default"
#define AUDIO_CAPTURE_DEFAULT_SAMPLE_RATE 8000
#define AUDIO_CAPTURE_DEFAULT_CHANNELS 1
#define AUDIO_CAPTURE_DEFAULT_PERIOD_FRAMES 160
#define AUDIO_CAPTURE_DEFAULT_BUFFER_PERIODS 4

typedef enum {
    AUDIO_SAMPLE_FORMAT_S16LE = 1 /* 16-bit little-endian PCM，当前采集和 G711 编码链路的标准输入格式。 */
} AudioSampleFormat;

typedef struct {
    int enabled;                    /* 是否在打开 PCM 前自动配置采集输入路由。 */
    const char *card_name;          /* ALSA 控制卡名称，例如 hw:0；它不是 hw:0,0 形式的 PCM 设备名。 */
    const char *control_name;       /* 枚举型 Mixer 控件名称，例如 Capture MIC Path。 */
    const char *value_name;         /* 需要选中的枚举值，例如 Main Mic。 */
} AudioCaptureMixerConfig;

typedef struct {
    const char *device_name;     /* ALSA PCM 设备名，例如 default 或 hw:0,0。 */
    int sample_rate;             /* 采样率，语音链路通常使用 8000Hz。 */
    int channels;                /* ALSA 硬件采集声道数；可在编码前转换为不同的编码声道数。 */
    AudioSampleFormat format;    /* PCM 样本格式。 */
    int period_frames;           /* 一个 ALSA period 包含的 PCM 帧数；当前模块每次向上层返回一个完整 period。 */
    int buffer_periods;          /* ALSA PCM 环形缓冲区期望包含的 period 数，用于平衡延迟和抗调度抖动能力。 */
    AudioCaptureMixerConfig mixer; /* 可选的采集输入路由；启用时先配置并校验路由，再打开 PCM。 */
    int timestamps_enabled;       /* 0保持原时序策略；1显式启用ALSA状态的MONOTONIC时间戳，不是精确ADC采样戳。 */
} AudioCaptureConfig;

/** @brief 采集状态快照的稳定枚举，不暴露ALSA内部类型。 */
typedef enum {
    AUDIO_CAPTURE_PCM_INVALID = 0,
    AUDIO_CAPTURE_PCM_PREPARED = 1,
    AUDIO_CAPTURE_PCM_RUNNING = 2,
    AUDIO_CAPTURE_PCM_XRUN = 3,
    AUDIO_CAPTURE_PCM_SUSPENDED = 4,
    AUDIO_CAPTURE_PCM_DRAINING = 5,
    AUDIO_CAPTURE_PCM_OTHER = 6
} AudioCapturePcmState;

/** @brief 同一次snd_pcm_status的观测，不改变PCM状态，不负责复位或恢复XRUN。 */
typedef struct {
    uint64_t query_begin_us;     /* CLOCK_MONOTONIC查询起点，非ADC时间。 */
    uint64_t query_end_us;       /* 查询完成时刻，不是采集块首样本时刻。 */
    AudioCapturePcmState state;  /* 当前PCM运行状态。 */
    int delay_valid;             /* 仅RUNNING且delay非负、换算安全时有效。 */
    int64_t delay_frames;        /* 驱动报告的采集延迟，保留异常负值；单位为多声道PCM帧。 */
    int64_t delay_us;            /* 有效delay按实际采样率换算，不是完整AEC路径延迟。 */
    uint64_t available_frames;   /* 同次状态报告的可读帧数。 */
    uint64_t buffer_frames;      /* 硬件最终协商的缓冲容量，不用请求值猜测。 */
    int timestamp_valid;         /* 已显式启用MONOTONIC状态时间戳且返回非零合法值。 */
    uint64_t status_timestamp_us;/* ALSA状态更新时间，不保证为块首样本ADC时间；有效时才可用。 */
    uint64_t xruns;              /* 包装层已恢复XRUN的累计次数，不能推算确切丢失帧数。 */
} AudioCaptureTiming;

typedef struct {
    const uint8_t *data;         /* 指向 AudioCaptureCtx 内部 period_buffer，本帧下次读取前有效。 */
    size_t size;                 /* 本帧 PCM 字节数。 */
    uint64_t frame_id;           /* 采集帧序号。 */
    uint64_t pts_us;             /* 本音频帧起点时间戳，单位微秒。 */
    int sample_rate;             /* 本帧采样率。 */
    int channels;                /* 本帧声道数。 */
    AudioSampleFormat format;    /* 本帧 PCM 格式。 */
    int samples_per_channel;     /* 每个声道的采样数。 */
    uint64_t capture_call_us;    /* 完整采集调用耗时。 */
    uint64_t read_us;            /* ALSA read 阶段耗时。 */
    uint64_t xrun_count;         /* 已恢复的 ALSA underrun/overrun 次数。 */
    uint64_t capture_done_us;    /* 本 period 采集完成的单调时钟时间戳，用于端到端链路排查。 */
    uint64_t capture_interval_us;/* 相邻两个 period 采集完成时刻的间隔；首帧为 0。 */
} AudioCaptureFrame;

typedef struct {
    void *pcm_handle;            /* 私有 ALSA snd_pcm_t*，头文件中隐藏 ALSA 依赖。 */
    AudioCaptureConfig config;   /* 归一化后的实际采集配置。 */
    uint8_t *period_buffer;      /* 用户态复用缓存，与 ALSA 内核/驱动中的 PCM 环形缓冲区不是同一个 buffer。 */
    size_t period_buffer_size;   /* 用户态 period_buffer 的字节容量。 */
    int bytes_per_sample;        /* 单个采样点字节数。 */
    int frame_bytes;             /* 一个多声道采样帧的字节数。 */
    uint64_t frame_id;           /* 下一个采集帧序号来源。 */
    uint64_t xrun_count;         /* ALSA xrun 恢复计数。 */
    uint64_t pts_anchor_us;      /* 当前连续采集段首个 PCM 帧的单调时钟 PTS。 */
    uint64_t pts_frames;         /* 从 pts_anchor_us 起累计输出的每声道采样帧数。 */
    uint64_t last_capture_done_us; /* 上一个 period 的采集完成时刻，用于计算实际采集间隔。 */
    int pts_initialized;         /* PTS 采样时钟是否已经建立；xrun 恢复后重新锚定。 */
    int initialized;             /* 模块是否初始化完成。 */
    uint64_t buffer_frames;      /* 最终协商容量，用于状态观测，不影响原有采集数据布局。 */
} AudioCaptureCtx;

/**
 * @description: 读取采集设备的只读状态，不启动、恢复或重新配置PCM。
 * @param ctx 已初始化实例；仅采集所属线程在read调用之外查询，不与read/deinit并发。
 * @param timing 非空输出；仅MEDIA_OK时读取，delay和timestamp仍需分别检查有效标志。
 * @return MEDIA_OK成功；未初始化、非法参数、状态查询或时钟错误时报错并返回MediaResult。
 */
MediaResult audio_capture_get_timing(const AudioCaptureCtx *ctx, AudioCaptureTiming *timing);

/**
 * @description: 初始化 ALSA 音频采集设备，并预分配周期缓冲区。
 * @param {AudioCaptureCtx *} ctx 音频采集上下文。
 * @param {AudioCaptureConfig *} config 完整输入配置，不可为 NULL；非法参数直接返回失败。
 * @return {int} 0 成功，-1 失败。
 */
int audio_capture_init(AudioCaptureCtx *ctx, const AudioCaptureConfig *config);

/**
 * @description: 阻塞读取一个完整音频 period，返回 PCM 帧元数据。
 * @param {AudioCaptureCtx *} ctx 音频采集上下文。
 * @param {AudioCaptureFrame *} frame 输出音频帧；data 指向 ctx 内部缓冲区。
 * @return {int} 0 成功，-1 失败。
 */
int audio_capture_read_frame(AudioCaptureCtx *ctx, AudioCaptureFrame *frame);

/**
 * @brief 获取当前累计的 ALSA XRUN 恢复次数。
 * @param ctx 音频采集上下文。
 * @return XRUN 累计次数；ctx 为空时返回 0。
 * @note 该接口使用原子读取，可由调试线程与采集线程并发调用。
 */
uint64_t audio_capture_get_xrun_count(const AudioCaptureCtx *ctx);

/**
 * @description: 关闭 ALSA 设备并释放内部缓冲区。
 * @param {AudioCaptureCtx *} ctx 音频采集上下文。
 * @return {void}
 */
void audio_capture_deinit(AudioCaptureCtx *ctx);

#ifdef __cplusplus
}
#endif

#endif
