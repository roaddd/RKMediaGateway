#ifndef IPCAM_H
#define IPCAM_H

#include <pthread.h>
#include <stdio.h>
#include <stdint.h>

#include "mppEncoder.h"
#include "v4l2Capture.h"
#include "mediaOutput.h"
#include "mediaControlMessage.h"
#include "mediaFrameSourceStats.h"
#include "ipcamVideoPipelineStats.h"
#include "audioCapture.h"
#include "audioEncoder.h"
#include "audioTalkbackModule.h"
#include "ispController.h"
#include "ipcamConfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t frames;                                       /* 当前统计窗口内累计视频帧数。 */
    uint64_t bytes;                                        /* 当前统计窗口内累计视频字节数。 */
} IpCamStreamStats;

typedef struct {
    uint64_t frames;                                       /* 当前统计窗口内累计音频帧数。 */
    uint64_t bytes;                                        /* 当前统计窗口内累计音频字节数。 */
} IpCamAudioStats;

typedef struct {
    char name[IPCAM_AUDIO_ENCODER_GROUP_NAME_SIZE]; /* 第一个映射到该运行时组的配置名称。 */
    AudioEncoderRuntimeGroupId group_id;                   /* 去重后的运行时编码组 ID。 */
    MediaCodecType codec;                                  /* 该运行时组输出的编码格式。 */
    int sample_rate;                                       /* 该运行时组输出采样率。 */
    int channels;                                          /* 该运行时组输出声道数。 */
    uint64_t input_frames;                                 /* 累计提交的 PCM 批数，每批只计一次。 */
    uint64_t encoded_packets;                              /* 累计产生的非空编码包数。 */
    uint64_t empty_outputs;                                /* 首次提交成功且没有输出编码包的累计批数。 */
    uint64_t encode_failures;                              /* encode 或 drain 调用失败的累计次数，包含 PCM 适配失败。 */
    uint64_t encoded_bytes;                                /* 累计产出的压缩码流字节数。 */
    uint64_t encode_total_us;                              /* encode 和 drain 的累计耗时，包含 PCM 适配，单位为微秒。 */
    uint64_t encode_max_us;                                /* 单次 encode 或 drain 的最大耗时，单位为微秒。 */
} IpCamAudioEncoderGroupStats;

typedef struct {
    double fps;                                            /* 当前统计窗口内的平均帧率。 */
    uint64_t bytes;                                        /* 当前统计窗口内累计视频字节数。 */
} IpCamStreamStatsSnapshot;

typedef struct {
    IpCamStreamStatsSnapshot streams[IPCAM_MAX_STREAMS]; /* 各码流当前统计窗口快照。 */
} IpCamStatsSnapshot;

typedef struct {
    uint64_t last_ts_us;                                   /* 上次吞吐统计输出时间戳。 */
    IpCamStreamStats streams[IPCAM_MAX_STREAMS]; /* 各码流当前统计窗口。 */
    IpCamAudioStats audio;                          /* 音频当前统计窗口。 */
    size_t audio_group_count;                              /* 去重后的运行时音频编码组数量。 */
    IpCamAudioEncoderGroupStats audio_groups[IPCAM_MAX_AUDIO_ENCODER_GROUPS];
} IpCamStats;

typedef struct {
    uint64_t sum_us;                                       /* 当前窗口内耗时累计。 */
    uint64_t max_us;                                       /* 当前窗口内最大耗时。 */
} benchmarkMetric;

typedef struct {
    uint64_t sample_count;                                 /* 当前窗口内采样帧数。 */
    benchmarkMetric camera_buffer_wait;        /* 摄像头/驱动缓冲等待到 DQBUF 返回的时间。 */
    benchmarkMetric dqbuf_ioctl_duration;      /* VIDIOC_DQBUF ioctl 调用耗时。 */
    benchmarkMetric capture_call_duration;     /* v4l2_capture_frame 整体调用耗时。 */
    benchmarkMetric mmap_to_frame_cache_copy;  /* V4L2 mmap buffer 拷贝到 frame_cache 耗时。 */
    benchmarkMetric frame_source_publish;      /* 采集线程发布到 MediaFrameSource 槽位的总耗时。 */
    benchmarkMetric frame_source_publish_copy; /* frame source 发布时整帧拷贝耗时。 */
    benchmarkMetric video_input_publish_copy;  /* 发布到视频编码输入槽的整帧拷贝耗时。 */
    benchmarkMetric video_input_acquire_copy;  /* 编码线程从视频输入槽取本地副本的拷贝耗时。 */
    benchmarkMetric dqbuf_to_encode_start;     /* DQBUF 返回到开始送入编码器的时间。 */
    benchmarkMetric encode_start_to_done;      /* 开始送入编码器到拿到编码包的时间。 */
    benchmarkMetric encoder_input_buffer_copy; /* NV12 拷贝到 MPP 输入缓冲耗时。 */
    benchmarkMetric encoder_submit_frame_call; /* encode_put_frame 调用耗时。 */
    benchmarkMetric encoder_poll_packet_call;  /* encode_get_packet 调用耗时。 */
    benchmarkMetric encoder_packet_copy;       /* H264 packet 拷贝耗时。 */
    benchmarkMetric encode_frame_total;        /* mpp_encoder_encode_frame 总耗时。 */
    benchmarkMetric dqbuf_to_encode_done;      /* DQBUF 返回到拿到编码包的时间。 */
    benchmarkMetric dqbuf_to_output_queued;    /* DQBUF 返回到输出队列入队完成的时间。 */
} IpCamBenchmarkWindow;

typedef struct {
    int enable;                                            /* 是否开启 benchmark 埋点。 */
    int sample_every;                                      /* 采样间隔帧数。 */
    int print_interval_sec;                                /* benchmark 输出周期，单位秒。 */
    uint64_t last_ts_us;                                   /* 上次 benchmark 输出时间戳。 */
    IpCamBenchmarkWindow streams[IPCAM_MAX_STREAMS]; /* 各码流 benchmark 统计窗口。 */
} IpCamBenchmarkStats;

typedef struct {
    int current_fps;                                      /* 当前已应用/初始帧率。 */
    int target_fps;                                       /* 当前策略目标帧率。 */
    int last_logged_target_fps;                           /* 上次日志记录的目标帧率。 */
    int ae_scene_low_light_detected;                       /* 最近一次AE场景评估是否判定为低照；不表示ISP低照增强模式已启用。 */
    int ae_scene_bright_detected;                          /* 最近一次AE场景评估是否判定为亮光。 */
    uint64_t last_evaluate_ts_us;                         /* 上次策略评估时间。 */
    uint64_t last_switch_ts_us;                           /* 上次目标帧率切换时间。 */
    int pending_fps;                                      /* AE 候选目标帧率。 */
    uint64_t pending_since_ts_us;                         /* AE 候选目标开始持续时间。 */
    int manual_override;                                  /* shell 手动固定帧率标志；置 1 时暂停 AE 自动动态帧率策略。 */
    char reason[128];                                     /* 最近一次策略决策原因。 */
} MediaLightFpsState;

/** @description: Sensor目标帧率与V4L2实际采集帧率的一致性检查快照。 */
typedef struct {
    int valid;                  /* 是否已经完成至少一个有效统计窗口。 */
    int expected_fps;           /* 检查窗口使用的Sensor目标帧率。 */
    double actual_fps;          /* 根据采集帧计数增量计算出的实际帧率。 */
    int mismatch;               /* 当前窗口是否超出允许偏差。 */
    uint32_t consecutive_count; /* 连续不一致窗口数量。 */
    uint64_t checked_ts_us;     /* 最近一次检查完成时的单调时钟时间戳。 */
} IpCamCaptureFpsConsistencyStats;

typedef struct {
    IpCamSceneState state; /* 最近一次场景状态判定。 */
    int max_fps;                  /* 场景侧给出的帧率上限。 */
} MediaAdaptSceneState;

typedef struct {
    IpCamNetworkState state;     /* 最近一次网络状态判定。 */
    int max_fps;                        /* 网络侧给出的帧率上限。 */
    int max_output_queue_depth;         /* 最近一次评估看到的最大输出队列深度。 */
    uint8_t rtcp_fraction_lost;         /* 最近一次 RTCP RR fraction lost。 */
    uint32_t rtcp_jitter;               /* 最近一次 RTCP RR jitter，原始 RTP timestamp tick。 */
    uint32_t rtcp_jitter_ms;            /* 最近一次 RTCP RR jitter 换算后的毫秒值，用于网络状态判定。 */
    uint32_t rtcp_rtt_ms;               /* 最近一次 RTCP RR RTT，单位毫秒。 */
    uint64_t last_rtcp_feedback_ts_us;  /* 最近一次收到 RTCP 网络反馈的时间。 */
    IpCamNetworkState pending_state; /* 防抖候选网络状态。 */
    int pending_state_count;            /* 候选网络状态连续命中次数。 */
} MediaAdaptNetworkState;

typedef struct {
    int enabled;                    /* 上次实际下发到输出通道的 pacer 开关。 */
    int rate_bps;                   /* 上次实际下发到输出通道的 pacing rate。 */
    uint64_t apply_ts_us;           /* 上次下发 pacing 配置的时间。 */
} MediaAdaptPacingApplyState;

typedef struct {
    IpCamSceneState scene;
    IpCamNetworkState network;
    int scene_fps;
    int network_fps;
    int queue_depth;
    uint8_t fraction_lost;
    uint32_t rtt_ms;
    uint32_t jitter;
    uint32_t jitter_ms;
} MediaAdaptOutputReason; /* 最近一次成功融合所用的说明字段，供日志和调试命令格式化。 */

typedef struct {
    int target_fps;               /* min(scene.max_fps, network.max_fps) 后的最终帧率。 */
    int pacing_rate_bps[IPCAM_MAX_STREAMS]; /* 每路码流根据目标码率和网络状态计算出的 pacing rate。 */
    MediaAdaptPacingApplyState output_pacing[IPCAM_MAX_OUTPUTS]; /* 每个输出通道的 pacing 下发节流状态。 */
    uint64_t last_decision_ts_us; /* 最近一次统一控制器决策时间。 */
    MediaAdaptOutputReason reason; /* 与决策时间一起发布的结构化原因。 */
} MediaAdaptOutputState;

typedef struct {
    MediaVideoEncodeParams base[IPCAM_MAX_STREAMS];   /* 每路编码器自适应计算基准参数。 */
    MediaVideoEncodeParams target[IPCAM_MAX_STREAMS]; /* 每路编码器最终目标参数。 */
    int manual_bitrate_enabled[IPCAM_MAX_STREAMS];    /* Shell 手动码率覆盖开关；跨线程访问时使用原子操作。 */
    int manual_bitrate_bps[IPCAM_MAX_STREAMS];        /* Shell 指定的目标码率，单位 bit/s；仅在对应开关开启时有效。 */
    int manual_bitrate_pending[IPCAM_MAX_STREAMS];    /* 设置或 auto 恢复尚未完成异步下发；跨线程访问时使用原子操作。 */
} MediaAdaptEncodeParamsState;

typedef struct {
    MediaAdaptSceneState scene;          /* 场景侧约束状态。 */
    MediaAdaptNetworkState stream_network[IPCAM_MAX_STREAMS]; /* 每路码流独立的网络反馈和网络侧约束状态。 */
    MediaAdaptNetworkState aggregate_network; /* 多路码流融合后的网络约束状态，用于统一 fps 决策和日志；单 sensor 下如需主/子码流不同帧率，应在编码/输出前增加按流抽帧。 */
    MediaAdaptOutputState output;        /* 联合控制最终输出状态。 */
    MediaAdaptEncodeParamsState encode_params; /* 每路编码器基准参数和目标参数。 */
} MediaAdaptCtrlState;

/** @description: 单个视频采集源的运行时资源和初始化状态。 */
typedef struct {
    V4L2CaptureCtx capture; /* V4L2 采集上下文。 */
    int ready;              /* 采集源是否已初始化成功。 */
} IpCamVideoCaptureRuntime;

/** @description: 单个视频码流的编码资源、缓存和输出索引。 */
typedef struct {
    MppEncoderCtx encoder;          /* 该码流的 MPP 视频编码器。 */
    int enabled;                    /* 该码流是否启用。 */
    int encoder_ready;              /* 视频编码器是否已初始化成功。 */
    uint8_t *scaled_frame_cache;    /* 缩放后的 NV12 帧缓存。 */
    size_t scaled_frame_cache_size; /* 缩放帧缓存容量，单位字节。 */
    int rtsp_output_index;          /* 该码流绑定的 RTSP 输出索引，-1 表示未绑定。 */
    int gb28181_output_index;       /* 该码流绑定的 GB28181 输出索引，-1 表示未绑定。 */
} IpCamVideoStreamRuntime;

/** @description: 视频采集、ISP 和各码流编码的运行时状态。 */
typedef struct {
    IpCamVideoCaptureRuntime captures[IPCAM_MAX_CAPTURE_SOURCES];
    IpCamVideoStreamRuntime streams[IPCAM_MAX_STREAMS];
    IspControllerCtx isp; /* RKAIQ/ISP 控制上下文。 */
    int isp_ready;        /* ISP 控制链路是否已启动。 */
} IpCamVideoRuntime;

/** @description: 音频采集及去重编码组的运行时状态。 */
typedef struct {
    AudioCaptureCtx capture; /* ALSA 音频采集上下文。 */
    int capture_ready;       /* 音频采集是否已初始化成功。 */
    AudioEncoderManagerHandle *encoder_manager; /* 统一音频编码管理器。 */
    int encoder_ready;       /* 至少一个音频编码组是否已初始化成功。 */
    AudioEncoderRuntimeGroupId encoder_group_ids[IPCAM_MAX_AUDIO_ENCODER_GROUPS]; /* 配置组下标到去重运行时编码组 ID 的映射；未创建的配置组为 AUDIO_ENCODER_INVALID_GROUP_ID。 */
    uint8_t aac_reset_pending[IPCAM_MAX_AUDIO_ENCODER_GROUPS]; /* 按运行时组记录 PCM 中断，仅由音频编码线程访问。 */
} IpCamAudioRuntime;

/** @description: 单个协议输出通道及其视频、音频路由信息。 */
typedef struct {
    MediaOutput output;                              /* 协议输出通道实例。 */
    int stream_index;                                /* 绑定的视频码流下标。 */
    int audio_encoder_config_index;                  /* 音频配置组下标，-1 表示无音频。 */
    AudioEncoderRuntimeGroupId audio_encoder_group_id; /* 去重后的音频编码组 ID。 */
} IpCamOutputChannelRuntime;

/** @description: 全部协议输出通道及共享网络反馈入口。 */
typedef struct {
    IpCamOutputChannelRuntime channels[IPCAM_MAX_OUTPUTS];
    int count;                               /* 当前已启用的输出通道数量。 */
    MediaOutputWebRtcRuntime *webrtc_runtime; /* 网关持有的共享 WebRTC 信令及 ICE 运行时。 */
    NetFeedbackCbInfo network_feedback_holder; /* 输出层网络反馈回调入口。 */
} IpCamOutputRuntime;

/** @description: 网关吞吐统计、性能埋点及其同步状态。 */
typedef struct {
    pthread_mutex_t lock;          /* 保护吞吐、benchmark 和本地录像写入。 */
    int lock_ready;                /* lock 是否已初始化。 */
    IpCamStats throughput;  /* 吞吐统计窗口。 */
    IpCamBenchmarkStats benchmark; /* benchmark 埋点配置与统计窗口。 */
    MediaFrameSourceStats capture_sources[IPCAM_MAX_CAPTURE_SOURCES]; /* 主循环缓存的采集源统计快照。 */
    IpCamCaptureFpsConsistencyStats capture_fps_consistency; /* Sensor目标帧率与实际采集帧率的一致性状态。 */
    IpCamVideoPipelineStatsTracker video_pipeline[IPCAM_MAX_STREAMS]; /* 正式视频链路累计统计。 */
} IpCamMetricsRuntime;

/** @description: 低照度、动态帧率和网络自适应策略的运行时状态。 */
typedef struct {
    int low_light_bitrate_active;    /* 低照度编码联动策略是否已应用。 */
    uint64_t last_isp_policy_ts_us;  /* 上次运行 ISP/低照度策略的时间戳。 */
    MediaLightFpsState light_fps;    /* 亮度/AE 感知帧率策略状态。 */
    MediaAdaptCtrlState adaptive;    /* 场景与网络联合自适应状态。 */
} IpCamPolicyRuntime;

typedef struct {
    IpCamConfig config;          /* 启动配置及归一化后的有效参数。 */
    IpCamVideoRuntime video;     /* 视频采集、ISP 和码流编码状态。 */
    IpCamAudioRuntime audio;     /* 音频采集和编码组状态。 */
    IpCamOutputRuntime output;   /* 协议输出通道及其路由状态。 */
    IpCamMetricsRuntime metrics; /* 吞吐统计和 benchmark 状态。 */
    IpCamPolicyRuntime policy;   /* 场景和网络自适应策略状态。 */
    int running;                        /* 主循环运行标志，只能通过原子访问接口读写。 */
    int control_event_fd;               /* 主循环通知 fd，初始化后保持有效直到通知方全部退出。 */
    int control_event_ready;            /* 通知 fd 是否已创建，兼容部分初始化后的清理。 */
    FILE *record_fp;                    /* 本地录像文件句柄。 */
} IpCamCtx;

typedef struct {
    int consecutive_encode_fail[IPCAM_MAX_STREAMS]; /* 每路连续编码失败次数。 */
    int rga_fallback_warned[IPCAM_MAX_STREAMS];     /* 每路 CPU 缩放 fallback 告警是否已打印。 */
    int dmabuf_direct_logged[IPCAM_MAX_STREAMS];    /* 每路 DMA-BUF 直通判断日志是否已打印。 */
} IpCamRunState;

/**
 * @description: 初始化 ipcam 长生命周期资源和归一化配置。
 */
int ipcam_init(IpCamCtx *ctx, const IpCamConfig *config);

/**
 * @description: 运行 ipcam 主循环，启动采集源和音视频编码流水线。
 */
int ipcam_run(IpCamCtx *ctx);

/**
 * @brief 原子查询网关主循环是否仍在运行。
 * @param[in] ctx 网关上下文。
 * @return 正在运行返回1，ctx为空或已经停止返回0。
 * @note 供主循环、worker、调试线程和退出信号线程跨线程读取运行状态。
 */
int ipcam_is_running(const IpCamCtx *ctx);

/**
 * @brief 唤醒网关主循环，使其读取已提交的控制命令结果或状态变更。
 * @param ctx 已初始化且尚未释放的网关上下文。
 */
void ipcam_notify_control(IpCamCtx *ctx);

/**
 * @description: 请求 ipcam 主循环退出。
 */
void ipcam_stop(IpCamCtx *ctx);

/**
 * @description: 释放 ipcam 持有的全部资源。
 */
void ipcam_deinit(IpCamCtx *ctx);

/**
 * @description: 读取当前统计窗口快照。
 */
void ipcam_get_stats_snapshot(IpCamCtx *ctx, IpCamStatsSnapshot *snapshot);

/**
 * @brief 获取指定采集源的正式链路累计统计快照。
 * @param ctx 网关上下文。
 * @param source_idx 采集源下标。
 * @param stats 输出统计快照。
 * @return 成功返回MEDIA_OK；参数或运行状态非法返回对应MediaResult错误码。
 */
MediaResult ipcam_get_capture_source_stats(IpCamCtx *ctx,
                                                   int source_idx,
                                                   MediaFrameSourceStats *stats);

/**
 * @brief 获取指定视频流的正式编码pipeline累计统计快照。
 * @param ctx 网关上下文。
 * @param stream_idx 视频流下标。
 * @param stats 输出统计快照。
 * @return 成功返回MEDIA_OK；参数或运行状态非法返回对应MediaResult错误码。
 */
MediaResult ipcam_get_video_pipeline_stats(
    IpCamCtx *ctx,
    int stream_idx,
    IpCamVideoPipelineStats *stats);

#ifdef __cplusplus
}
#endif

#endif




