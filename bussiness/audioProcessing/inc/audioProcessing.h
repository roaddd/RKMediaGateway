/**
 * @file audioProcessing.h
 * @brief 公共采集 PCM 的 AEC 处理接口，不暴露 APM、ALSA 或 WebRTC 协议类型。
 *
 * 一个实例对应一套实际麦克风/播放设备。播放线程按实际播放顺序提交参考，
 * 采集线程顺序处理 PCM；处理结果可交给所有音频编码组复用。
 */
#ifndef RKMEDIA_AUDIO_PROCESSING_H
#define RKMEDIA_AUDIO_PROCESSING_H

#include "commonDef.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AudioProcessingHandle AudioProcessingHandle; /* 内部 C++ 实例的不透明句柄。 */

/** @brief 两个方向的 PCM 格式；当前仅接受交错 S16_LE。 */
typedef struct {
    int sample_rate;                   /* 两路共同采样率，支持 8000/16000/32000/48000 Hz。 */
    int capture_channels;              /* 采集及处理输出声道数，必须为 1 或 2，不自动选择或平均硬件声道。 */
    int render_channels;               /* 实际播放参考声道数，必须为 1 或 2，允许与采集声道数不同。 */
    int max_samples_per_channel;       /* 一次调用最多接收的每声道采样数，必须为 10 ms 整数倍且不超过 120 ms。 */
} AudioProcessingPcmConfig;

/** @brief AEC 开关与参考有效期限，所有字段必须显式填写。 */
typedef struct {
    int enabled;                      /* 全局 AEC 开关，只接受 0 或 1；关闭时逐采样直通。 */
    int reference_timeout_ms;          /* 无新参考后的有效期限，20～5000 ms；按本机单调时钟计时，不使用 RTP PTS。 */
} AudioProcessingAecConfig;

/** @brief 初始化配置；非法参数直接返回错误，不归一化、不填充缺省值。 */
typedef struct {
    AudioProcessingPcmConfig pcm; /* PCM 格式与单次数据量上限。 */
    AudioProcessingAecConfig aec; /* AEC 开关与参考缓存策略；本轮不启用 NS、AGC。 */
    int diagnostics_enabled;     /* 0关闭诊断；1安装内置残余回声检测器并导出指标/线性音频，当前只接受单声道MIC。 */
} AudioProcessingConfig;

/** @brief 可选算法指标；valid=0 时 value 无意义，不得写作“实测0”。 */
typedef struct {
    int valid;    /* 1：底层实际提供了有限值；0：不可用或没有实际执行AEC。 */
    double value; /* 数值单位由具体指标字段定义。 */
} AudioProcessingMetric;

/** @brief 算法观测快照，约每秒采样；不是硬件时序或声学质量判定。 */
typedef struct {
    uint64_t sampled_us;                  /* 单调时钟查询完成时刻；0表示没有有效查询，非ADC/DAC时间。 */
    AudioProcessingMetric delay_ms;       /* AEC内部瞬时延迟估计，毫秒，不是外部delay配置值。 */
    AudioProcessingMetric erl;            /* 算法提供的回声返回损耗，dB。 */
    AudioProcessingMetric erle;           /* 算法估计的回声衰减，dB；不等于原始/最终总RMS之比。 */
    AudioProcessingMetric residual_echo;  /* 独立检测器的0～1回声可能性分数，非音量/dB/剩余回声比例；诊断安装，旁路无效。 */
    AudioProcessingMetric divergent;      /* 线性滤波器发散时间占比，底层不提供时无效。 */
} AudioProcessingMetrics;

/** @brief 一个10ms线性AEC输出；使用16kHz单声道归一化float，不是原始48kHz S16。 */
typedef struct {
    int valid;          /* 0时不得使用samples，也不得把补零解释为真实线性输出。 */
    float samples[160]; /* valid=1时有160个采样，采集块编号由上层记录，不逐采样对齐原始PCM。 */
} AudioProcessingLinearBlock;

/** @brief 当前采集调用的诊断，自有固定存储，上限为120ms；失败时整体无效。 */
typedef struct {
    int block_count;                         /* 对应当前采集输入的10ms块数，最大12；旁路时块均无效。 */
    AudioProcessingLinearBlock blocks[12];   /* 每次ProcessStream之后立即复制的中间结果，不借用APM内部指针。 */
    AudioProcessingMetrics metrics;          /* 最近快照；旁路、控制复位后不沿用旧有效指标。 */
} AudioProcessingDiagnostics;

/** @brief 只读 PCM 视图，数据至少包含 samples_per_channel * channels 个 int16_t。 */
typedef struct {
    const int16_t *data;     /* 交错 PCM 首地址，仅在当前调用期间借用，不允许为 NULL。 */
    int samples_per_channel; /* 每声道采样数，必须为 10 ms 整数倍并符合配置上限。 */
    int sample_rate;         /* 必须与初始化采样率一致，模块不隐式重采样。 */
    int channels;            /* 参考/采集方向分别匹配 render_channels/capture_channels。 */
    uint64_t pts_us;         /* 首个采样的媒体时间戳；采集输出原样继承，不用于推算本地参考延迟。 */
} AudioProcessingPcmInput;

/** @brief 一次采集处理请求。 */
typedef struct {
    AudioProcessingPcmInput pcm; /* 麦克风采集 PCM。 */
} AudioProcessingCaptureInput;

/** @brief 本次成功输出采用的处理模式；AEC 模式不等于声学质量已经验收。 */
typedef enum {
    AUDIO_PROCESSING_MODE_INVALID = 0,             /* 输出无效，例如处理失败。 */
    AUDIO_PROCESSING_MODE_AEC = 1,                 /* 已向 APM 提交参考并执行采集处理。 */
    AUDIO_PROCESSING_MODE_BYPASS_DISABLED = 2,     /* 全局 AEC 关闭，原始 PCM 直通。 */
    AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE = 3  /* 尚无参考或参考过期，原始 PCM 直通。 */
} AudioProcessingMode;

/** @brief 调用方持有输出存储；模块不会返回下次调用可能失效的内部 PCM 视图。 */
typedef struct {
    int16_t *data;              /* 调用方预先分配；允许与 input.pcm.data 相同，其他情况下建议使用独立缓冲。 */
    size_t capacity_samples;   /* 缓冲容量，单位为所有声道的 int16_t 采样总数，不是字节数。 */
    int samples_per_channel;  /* 成功后等于采集输入的每声道采样数。 */
    int sample_rate;          /* 成功后等于初始化采样率。 */
    int channels;             /* 成功后等于 capture_channels。 */
    uint64_t pts_us;           /* 成功后原样继承采集输入 PTS，不增加处理耗时。 */
    AudioProcessingMode mode; /* 实际采用的 AEC 或直通模式。 */
} AudioProcessingPcmOutput;

/** @brief 累计统计；reset/切换开关不会清除累计值。 */
typedef struct {
    uint64_t capture_frames;              /* 成功输出的调用次数，不是 10 ms 块数。 */
    uint64_t capture_samples_per_channel; /* 已成功输出的每声道采样总数。 */
    uint64_t aec_frames;                  /* 实际进入 AEC 的采集调用次数。 */
    uint64_t bypass_disabled_frames;      /* 因关闭 AEC 而直通的调用次数。 */
    uint64_t bypass_no_reference_frames; /* 因参考缺失/过期而直通的调用次数。 */
    uint64_t render_frames;               /* 通过格式校验的参考提交次数，含关闭时忽略的参考。 */
    uint64_t render_blocks_processed;     /* 累计交给 APM 的 10 ms 参考块数。 */
    uint64_t reference_timeout_events;    /* 有效参考第一次过期的事件数，不逐帧重复累计。 */
    uint64_t resets;                      /* 包装层显式重置、开关变化或失效恢复次数，不含APM内部全部调整。 */
    uint64_t processing_errors;           /* 初始化之后的底层 APM 调用失败次数。 */
    uint64_t capture_process_total_us;    /* 成功处理调用累计耗时，包含锁等待、复制和算法，不含音频设备/网络。 */
    uint64_t capture_process_max_us;      /* 上述单次成功调用最大耗时。 */
} AudioProcessingStats;

/**
 * @description: 严格校验并创建 AEC3 实例，内部估计延迟，不要求外部延迟猜测。
 * @param config 所有成员均显式填写的配置，不能为空。
 * @param handle 输出句柄，不能为空；失败时写入 NULL。
 * @return MEDIA_OK 成功；否则返回参数、配置、内存或底层初始化错误。
 */
MediaResult audio_processing_create(const AudioProcessingConfig *config, AudioProcessingHandle **handle);

/**
 * @description: 销毁实例及缓存，NULL 时不执行操作。
 * @param handle 创建成功的句柄或 NULL。
 * @note 调用方必须先停止所有使用该句柄的线程，销毁不能与其他接口并发。
 */
void audio_processing_destroy(AudioProcessingHandle *handle);

/**
 * @description: 按 10ms 同步分析实际播放参考，不等待采集调用，不修改输入 PCM。
 * @param handle 已创建实例。
 * @param input 最终声道/软件音量处理后的实际播放参考，不能直接传入 Opus 包。
 * @return MEDIA_OK 已分析（或 AEC 关闭时已忽略）；其他错误记录日志并返回 MediaResult。
 * @note 成功写入后及时提交完整块；XRUN/部分写入需显式 reset。返回后可释放输入。
 */
MediaResult audio_processing_submit_render(AudioProcessingHandle *handle, const AudioProcessingPcmInput *input);

/**
 * @description: 按 10ms 分块处理采集，保持采样数、声道和 PTS 不变。
 * @param handle 对应当前实际声学链路的实例。
 * @param input 采集 PCM，不能为空；使用内部延迟估计，不调用 set_stream_delay_ms。
 * @param output 调用方提供的输出缓冲，不能为空；仅 MEDIA_OK 时数据和元数据有效。
 * @return MEDIA_OK 成功（含明确的直通）；否则为参数、未就绪或算法错误。
 * @note render/capture 可并发，同方向顺序由调用方保证；控制操作排他等待两方向。
 *       不持算法锁进行 ALSA IO；销毁前必须停止全部使用句柄的线程。
 *       不能跨独立采集流共享实例；参考未超时但暂时没有新块时仍可继续 AEC。
 */
MediaResult audio_processing_process_capture(AudioProcessingHandle *handle,
                                            const AudioProcessingCaptureInput *input,
                                            AudioProcessingPcmOutput *output);

/**
 * @description: 切换全局 AEC 开关；状态变化时重置算法并丢弃旧参考，累计统计保留。
 * @param handle 已创建实例。
 * @param enabled 只接受 0 或 1；重复设置当前状态时无操作成功。
 * @return MEDIA_OK 成功；否则返回参数、未就绪或算法错误。
 */
MediaResult audio_processing_set_aec_enabled(AudioProcessingHandle *handle, int enabled);

/**
 * @description: 处理采集并返回逐10ms线性中间输出与指标，算法参数与普通处理接口相同。
 * @param handle 启用diagnostics_enabled创建的句柄，当前诊断只支持单声道MIC。
 * @param input/output 与普通采集接口契约相同；保持原采集PTS和最终PCM格式。
 * @param diagnostics 必须非NULL；仅MEDIA_OK时可读，各块及指标仍须分别检查valid。
 * @return MEDIA_OK 成功；配置未启用诊断或参数非法时报错，底层处理失败时输出无效。
 * @note 两个采集入口共用同一方向锁，不得为同一输入同时调用两次。此接口不执行IO或创建线程。
 */
MediaResult audio_processing_process_capture_diagnostics(AudioProcessingHandle *handle,
    const AudioProcessingCaptureInput *input, AudioProcessingPcmOutput *output,
    AudioProcessingDiagnostics *diagnostics);

/**
 * @description: 清除旧参考并重置算法，供 XRUN、播放中断、流切换等事件调用。
 * @param handle 已创建实例。
 * @return MEDIA_OK 成功；否则返回未就绪或算法错误；累计统计不清零。
 */
MediaResult audio_processing_reset(AudioProcessingHandle *handle);

/**
 * @description: 获取当前完整配置（含当前 AEC 开关）。
 * @param handle 已创建实例。
 * @param config 输出配置副本，不能为空。
 * @return MEDIA_OK 成功；空句柄返回 MEDIA_ERR_NOT_READY，空输出返回 MEDIA_ERR_INVALID_PARAM。
 */
MediaResult audio_processing_get_config(const AudioProcessingHandle *handle, AudioProcessingConfig *config);

/**
 * @description: 获取两个方向一致的累计统计快照。
 * @param handle 已创建实例。
 * @param stats 输出统计副本，不能为空。
 * @return MEDIA_OK 成功；空句柄返回 MEDIA_ERR_NOT_READY，空输出返回 MEDIA_ERR_INVALID_PARAM。
 */
MediaResult audio_processing_get_stats(const AudioProcessingHandle *handle, AudioProcessingStats *stats);

#ifdef __cplusplus
}
#endif
#endif /* RKMEDIA_AUDIO_PROCESSING_H */
