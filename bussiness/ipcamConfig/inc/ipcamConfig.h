/**
 * @file ipcamConfig.h
 * @brief IpCam 配置数据结构与启动期配置准备接口。
 *
 * 本模块只包含配置定义、缺省值填充、合法性校验、能力准入和脱敏报告，
 * 不依赖硬件、线程或运行态结构，可被公共配置解析层和离线测试单独引用。
 */
#ifndef IPCAM_CONFIG_H
#define IPCAM_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "mppEncoder.h"
#include "v4l2Capture.h"
#include "mediaOutput.h"
#include "mediaControlMessage.h"
#include "audioCapture.h"
#include "audioEncoder.h"
#include "audioTalkbackModule.h"
#include "ispController.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPCAM_MAX_STREAMS 2
#define IPCAM_MAX_OUTPUTS 8
#define IPCAM_MAX_CAPTURE_SOURCES IPCAM_MAX_STREAMS
#define IPCAM_MAX_AUDIO_ENCODER_GROUPS 8
#define IPCAM_AUDIO_ENCODER_GROUP_NAME_SIZE 64

typedef struct {
    int normal_fps;                  /* 普通场景目标帧率。 */
    int low_light_fps;               /* 低照度场景目标帧率，OV13850 可用 15。 */
    int bright_fps;                  /* 亮光/低延迟场景目标帧率，OV13850 可用 60。 */
} IpCamLightFpsTargets;

typedef struct {
    int min_switch_interval_ms;      /* 两次目标帧率切换的最小间隔。 */
    int evaluate_interval_ms;        /* 策略评估周期。 */
    int bright_confirm_ms;           /* 亮光场景候选持续多久后允许切换。 */
    int low_light_confirm_ms;        /* 低照场景候选持续多久后允许切换。 */
    int ae_scene_confirm_ms;         /* AE 三态候选默认确认时间。 */
} IpCamLightFpsTiming;

typedef struct {
    float bright_max_exposure_us;    /* 亮光进入 60fps 的最大 AE 曝光时间，单位微秒。 */
    float bright_max_analog_gain;    /* 亮光进入 60fps 的最大模拟增益。 */
    float bright_min_mean_luma;      /* 亮光进入 60fps 的最小平均亮度。 */
    float low_light_min_exposure_ratio; /* 低照进入 15fps 的曝光/当前帧周期比例阈值。 */
    float low_light_min_analog_gain; /* 低照进入 15fps 的最小模拟增益。 */
    float low_light_max_mean_luma;   /* 低照进入 15fps 的最大平均亮度。 */
} IpCamLightFpsAeConfig;

typedef struct {
    int enabled;                     /* 是否启用亮度/AE 感知帧率策略。 */
    IpCamLightFpsTargets targets; /* 目标帧率集合。 */
    IpCamLightFpsTiming timing;   /* 评估、确认和切换节流参数。 */
    IpCamLightFpsAeConfig ae;     /* AE 曝光/增益/亮度三态判定阈值。 */
} IpCamLightFpsPolicyConfig;

typedef enum {
    IPCAM_SCENE_NORMAL = 0,     /* 常规光照场景。 */
    IPCAM_SCENE_LOW_LIGHT = 1,  /* 低照场景。 */
    IPCAM_SCENE_BRIGHT = 2      /* 亮光/低延迟场景。 */
} IpCamSceneState;

typedef enum {
    IPCAM_NETWORK_GOOD = 0,      /* 网络良好。 */
    IPCAM_NETWORK_NORMAL = 1,    /* 网络一般。 */
    IPCAM_NETWORK_BAD = 2,       /* 网络较差。 */
    IPCAM_NETWORK_VERY_BAD = 3   /* 网络很差。 */
} IpCamNetworkState;

typedef struct {
    int max_fps;                      /* 当前网络等级允许的最高帧率。 */
    int bitrate_percent;              /* 当前网络等级码率系数，百分比。 */
    int pacing_percent;               /* 当前网络等级 RTP pacing 系数，百分比。 */
    int min_pacing_rate_bps;          /* 当前网络等级 RTP pacing 最小发送速率，单位 bit/s。 */
    int keyframe_interval_ms;         /* 当前网络等级关键帧时间间隔，单位毫秒。 */
} IpCamNetworkLevelConfig;

typedef struct {
    uint8_t min_fraction_lost;        /* 进入当前网络等级的最小 RTCP fraction lost，0 表示不按丢包判定。 */
    uint32_t min_rtt_ms;              /* 进入当前网络等级的最小 RTT，单位毫秒，0 表示不按 RTT 判定。 */
    uint32_t min_jitter_ms;           /* 进入当前网络等级的最小 RTCP jitter，单位毫秒，0 表示不按 jitter 判定。 */
    int min_queue_depth;              /* 进入当前网络等级的最小输出队列深度，0 表示不按队列深度判定。 */
} IpCamNetworkDetectLevelConfig;

typedef struct {
    IpCamNetworkDetectLevelConfig normal;   /* NORMAL 网络等级判定阈值。 */
    IpCamNetworkDetectLevelConfig bad;      /* BAD 网络等级判定阈值。 */
    IpCamNetworkDetectLevelConfig very_bad; /* VERY_BAD 网络等级判定阈值。 */
} IpCamNetworkDetectorConfig;

typedef struct {
    IpCamNetworkLevelConfig good;     /* GOOD 网络等级的编码和 pacing 约束。 */
    IpCamNetworkLevelConfig normal;   /* NORMAL 网络等级的编码和 pacing 约束。 */
    IpCamNetworkLevelConfig bad;      /* BAD 网络等级的编码和 pacing 约束。 */
    IpCamNetworkLevelConfig very_bad; /* VERY_BAD 网络等级的编码和 pacing 约束。 */
} IpCamNetworkActionConfig;

typedef struct {
    IpCamNetworkDetectorConfig detector; /* 网络等级判定阈值配置。 */
    IpCamNetworkActionConfig action;     /* 网络等级对应的编码和 RTP pacing 输出动作。 */
} IpCamNetworkAdaptiveConfig;

typedef struct {
    int enabled;                      /* 是否启用 RTCP/队列反馈驱动的网络自适应编码参数控制。 */
    int pacing_enabled;               /* 是否启用 RTCP/队列反馈生成的 RTP pacing 下发，可独立关闭用于定位卡顿来源。 */
    int pacing_update_interval_ms;    /* pacing 下发最小间隔，避免频繁重置 RTSP pacer 节奏。 */
    int pacing_update_change_percent; /* pacing rate 变化超过该百分比时允许提前下发。 */
    int network_downgrade_confirm_count; /* 网络状态降级需要连续命中的次数。 */
    int network_upgrade_confirm_count;   /* 网络状态升级需要连续命中的次数。 */
    int base_fps;                     /* 码率按帧率缩放时使用的基准帧率。 */
    int min_bitrate;                  /* 自适应控制允许的最低目标码率，bit/s。 */
    int max_bitrate;                  /* 自适应控制允许的最高目标码率，bit/s。 */
    IpCamNetworkAdaptiveConfig network; /* 网络状态分级和约束配置。 */
} IpCamNetworkEncodePolicyConfig;

typedef struct {
    int enabled;                     /* 该采集源是否启用。 */
    const char *name;                /* 采集源名称，例如 main_path/self_path。 */
    const char *device_path;         /* V4L2 设备节点，例如 /dev/video0。 */
    int width;                       /* 采集宽度。 */
    int height;                      /* 采集高度。 */
    uint32_t pixelformat;            /* V4L2 像素格式，例如 V4L2_PIX_FMT_NV12。 */
    int buffer_count;                /* V4L2 mmap buffer 数量。 */
} CaptureSourceConfig;

typedef struct {
    const char *device_name;         /* ALSA 采集设备，例如 default/hw:0,0。 */
    int sample_rate;                 /* 音频采样率，G711 常用 8000，Opus/WebRTC 使用 48000。 */
    int channels;                    /* ALSA 硬件采集声道数，不等同于编码输出声道数。 */
    AudioSampleFormat format;        /* 采集 PCM 格式，当前支持 S16LE。 */
    int period_frames;               /* 每个采集周期的 PCM frame 数；每个 frame 包含所有采集声道。 */
    int buffer_periods;              /* ALSA 设备缓冲周期数。 */
    AudioCaptureMixerConfig mixer;   /* PCM 启动前需要应用的 ALSA 采集输入路由。 */
} IpCamAudioCaptureConfig;

typedef struct {
    int source_slots;                /* audioFrameSource ring buffer 槽位数。 */
    int retry_ms;                    /* 音频采集失败后的重试间隔。 */
    int max_consecutive_failures;    /* 连续音频采集失败阈值。 */
} IpCamAudioRuntimeConfig;

typedef struct {
    int bitrate;                            /* AAC 目标码率，单位 bit/s。 */
    AudioEncoderAacObjectType object_type; /* AAC Audio Object Type。 */
} IpCamAudioAacConfig;

typedef struct {
    int bitrate;                     /* Opus 目标码率，单位 bit/s。 */
    int complexity;                  /* Opus 编码复杂度 0..10。 */
    int vbr;                         /* 是否启用 Opus VBR。 */
    int fec;                         /* 是否启用 Opus 带内 FEC。 */
    int dtx;                         /* 是否启用 Opus DTX。 */
    int packet_loss_percent;         /* Opus 预期丢包率 0..100。 */
    AudioEncoderOpusApplication application; /* Opus 内容与时延优化模式。 */
} IpCamAudioOpusConfig;

typedef struct {
    MediaCodecType codec;            /* 音频编码格式：G711A/G711U/AAC/OPUS。 */
    int sample_rate;                 /* 编码输出采样率；可低于 ALSA 采集率。 */
    int channels;                    /* 编码输入及码流声道数，与 ALSA 采集声道数独立配置。 */
    int input_channel;               /* 采集多声道转编码单声道时选择的输入声道，下标从 0 开始。 */
    IpCamAudioAacConfig aac;
    IpCamAudioOpusConfig opus;
} IpCamAudioEncoderConfig;

typedef struct {
    char name[IPCAM_AUDIO_ENCODER_GROUP_NAME_SIZE]; /* 配置中引用的稳定编码组名称。 */
    IpCamAudioEncoderConfig encoder;                 /* 该名称对应的编码格式和参数。 */
} IpCamAudioEncoderGroupConfig;

typedef struct {
    int enabled;                     /* 是否启用音频采集与编码。 */
    IpCamAudioCaptureConfig capture; /* ALSA 设备及 PCM 帧参数。 */
    IpCamAudioRuntimeConfig runtime; /* 帧源队列和失败重试参数。 */
    int encoder_group_count;        /* 配置的具名音频编码组数量。 */
    IpCamAudioEncoderGroupConfig encoder_groups[IPCAM_MAX_AUDIO_ENCODER_GROUPS];
} AudioSourceConfig;

typedef struct {
    const char *encoder_group;       /* 输出引用的具名音频编码配置；空字符串表示不发送音频。 */
} IpCamOutputAudioBinding;

typedef struct {
    int enabled;                     /* 是否启用 RKAIQ/ISP 控制链路。 */
    const char *sensor_name;         /* sensor media entity 名称；为空时按 video_device 自动反查。 */
    const char *video_device;        /* 用于反查 sensor 的 video node，例如 /dev/video0。 */
    const char *iq_dir;              /* IQ 文件目录。 */
    const char *force_iq_file;       /* 可选：强制使用指定 IQ 文件。 */
    int width;                       /* RKAIQ prepare 宽度，<=0 时使用主采集源宽度。 */
    int height;                      /* RKAIQ prepare 高度，<=0 时使用主采集源高度。 */
    int working_mode;                /* rk_aiq_working_mode_t，0 表示 normal。 */
    int keep_external_hw_state;      /* stop 时是否保留外部补光/IRCut 等硬件状态。 */
    int fallback_on_error;           /* ISP 初始化失败时是否降级继续运行。 */
    IspControllerImageControls controls; /* ISP runtime image controls. */
    int health_check_enable;         /* 是否启用 ISP/RKAIQ 健康诊断。 */
    int meta_timeout_ms;             /* started 后 metas 回调允许停滞的最长时间。 */
    int max_error_count;             /* RKAIQ error 回调累计诊断阈值。 */
    int restart_on_fault;            /* 预留：健康异常时是否允许上层执行协同重启。 */
    IspControllerLowLightConfig low_light; /* 低照度自动优化策略配置。 */
} IspSourceConfig;

typedef struct {
    MediaVideoEncodeParams low_light; /* 低照场景使用的完整编码参数档位。 */
    MediaVideoEncodeParams normal;    /* 常规场景使用的完整编码参数档位。 */
    MediaVideoEncodeParams bright;    /* 亮光/低延迟场景使用的完整编码参数档位。 */
} IpCamDynamicProfiles;

typedef struct {
    int enabled;                     /* 该码流是否启用。 */
    const char *name;                /* 码流名称，建议 main/sub。 */
    int source_index;                /* 绑定的采集源下标。 */
    int width;                       /* 该码流编码宽度。 */
    int height;                      /* 该码流编码高度。 */
    int fps;                         /* 该码流帧率。 */
    int bitrate;                     /* 该码流目标码率，单位 bit/s。 */
    int gop;                         /* 该码流 GOP 长度。 */
    int rc_mode;                     /* 该码流码率控制模式。 */
    MediaCodecType codec;            /* 本路视频编码，零值兼容旧调用方并解析为 H.264。 */
    int h265_profile;                /* HEVC general_profile_idc，当前支持 8-bit Main。 */
    int h265_level;                  /* HEVC general_level_idc，例如 123 表示 Level 4.1。 */
    int h264_profile;                /* 该码流 H264 profile。 */
    int h264_level;                  /* 该码流 H264 level。 */
    int h264_cabac_en;               /* 该码流是否启用 CABAC。 */
    int qp_init;                     /* 该码流初始 QP。 */
    int qp_min;                      /* 该码流 P/B 最小 QP。 */
    int qp_max;                      /* 该码流 P/B 最大 QP。 */
    int qp_min_i;                    /* 该码流 I 帧最小 QP。 */
    int qp_max_i;                    /* 该码流 I 帧最大 QP。 */
    int qp_max_step;                 /* 该码流相邻帧最大 QP 变化步长。 */
    IpCamDynamicProfiles dynamic_profiles; /* 每路码流按场景切换的完整编码参数档位。 */

    int enable_rtsp;                 /* 该码流是否启用 RTSP 输出。 */
    int enable_rtmp;                 /* 该码流是否启用 RTMP 输出。 */
    int enable_gb28181;              /* 该码流是否启用 GB28181 输出。 */
    int enable_webrtc;               /* 运行期派生标志：该码流是否被当前 WebRTC 质量档位选中。 */
    MediaOutputRtspConfig rtsp;      /* 该码流 RTSP 输出配置。 */
    MediaOutputRtmpConfig rtmp;      /* 该码流 RTMP 输出配置。 */
    MediaOutputGb28181Config gb28181;/* 该码流 GB28181 输出配置。 */
    MediaOutputWebRtcConfig webrtc;  /* 该码流 WebRTC 输出配置。 */
    IpCamOutputAudioBinding rtsp_audio;   /* RTSP 到音频编码组的显式绑定。 */
    IpCamOutputAudioBinding rtmp_audio;   /* RTMP 到音频编码组的显式绑定。 */
    IpCamOutputAudioBinding gb28181_audio;/* GB28181 到音频编码组的显式绑定。 */
    IpCamOutputAudioBinding webrtc_audio; /* WebRTC 到音频编码组的显式绑定。 */
} IpCamStreamConfig;

typedef struct {
    int enable_rtsp;                 /* 是否启用 RTSP 输出链路。 */
    int enable_rtmp;                 /* 是否启用 RTMP 输出链路。 */
    int enable_gb28181;              /* 是否启用 GB28181 设备输出链路。 */
    int enable_webrtc;               /* 是否启用 WebRTC 浏览器输出链路。 */
} IpCamOutputSwitchConfig;

/** WebRTC 视频质量档位。 */
typedef enum {
    IPCAM_WEBRTC_QUALITY_SMOOTH = 0, /* 流畅档：默认绑定低码率子码流。 */
    IPCAM_WEBRTC_QUALITY_HD = 1,     /* 高清档：绑定高质量主码流。 */
    IPCAM_WEBRTC_QUALITY_BUTT
} IpCamWebRtcQualityProfile;

/** 单个 WebRTC 视频质量档位到已有编码流的显式绑定。 */
typedef struct {
    const char *stream_name; /* 引用 video.streams 中的码流名称，不创建新编码器。 */
} IpCamWebRtcQualityBinding;

/** WebRTC 视频档位选择及运行期解析结果。 */
typedef struct {
    IpCamWebRtcQualityProfile active_profile; /* 当前启用的质量档位。 */
    IpCamWebRtcQualityBinding smooth;         /* 流畅档绑定。 */
    IpCamWebRtcQualityBinding hd;             /* 高清档绑定。 */
    int selected_stream_index; /* 校验阶段解析出的实际码流下标，-1 表示 WebRTC 未启用。 */
} IpCamWebRtcVideoBindingConfig;

typedef struct {
    int fps;                         /* 顶层默认编码帧率；多码流配置以 streams[i].fps 为准。 */
    int bitrate;                     /* 顶层默认编码目标码率，单位 bit/s；多码流配置以 streams[i].bitrate 为准。 */
    int gop;                         /* 顶层默认 GOP 长度；多码流配置以 streams[i].gop 为准。 */
    int rc_mode;                     /* 默认码率控制模式，取值来自 MPP_ENC_RC_MODE_*。 */
    int h264_profile;                /* 默认 H264 profile 配置，例如 66/77/100。 */
    int h264_level;                  /* 默认 H264 level 配置，例如 40。 */
    int h264_cabac_en;               /* 默认是否启用 CABAC。 */
    int qp_init;                     /* 默认初始 QP；<=0 表示使用 MPP 默认值。 */
    int qp_min;                      /* 默认 P/B 帧最小 QP；<=0 表示使用 MPP 默认值。 */
    int qp_max;                      /* 默认 P/B 帧最大 QP；<=0 表示使用 MPP 默认值。 */
    int qp_min_i;                    /* 默认 I 帧最小 QP；<=0 表示使用 MPP 默认值。 */
    int qp_max_i;                    /* 默认 I 帧最大 QP；<=0 表示使用 MPP 默认值。 */
    int qp_max_step;                 /* 默认相邻帧最大 QP 变化步长；<=0 表示使用 MPP 默认值。 */
} IpCamEncodeDefaultConfig;

typedef struct {
    int low_latency_mode;            /* 低延时模式开关，主要影响调试和日志输出策略。 */
    int stats_interval_sec;          /* 统计信息输出周期，单位秒。 */
    int capture_retry_ms;            /* 采集失败后的重试间隔，单位毫秒。 */
    int max_consecutive_failures;    /* 连续失败达到该阈值时主循环退出。 */
    const char *config_file_path;    /* 预留的配置文件路径钩子。 */
} IpCamRuntimeConfig;

typedef struct {
    int enabled;
    const char *directory;
    const char *mount_point;         /* 为空时允许普通目录。 */
    const char *stream;
    const char *audio_encoder_group; /* 为空时只录视频。 */
    const char *legacy_file_path;
    int segment_seconds;
    uint64_t segment_max_bytes;
    int max_total_mb;
    int min_free_mb;
    int retry_interval_ms;
    int queue_max_bytes;
    int sync_fragments;
    int stream_index;
    int audio_group_index;
} IpCamRecordConfig;

typedef struct {
    int enabled;                     /* 是否开启性能测试埋点日志。 */
    int sample_every;                /* 性能埋点每隔多少帧采样一次。 */
    int print_interval_sec;          /* 性能埋点日志打印周期，单位秒。 */
} IpCamBenchConfig;

typedef struct {
    int level;                       /* 全局日志等级：0 debug, 1 info, 2 warn, 3 error。 */
} IpCamLogConfig;

typedef struct {
    IpCamRuntimeConfig runtime; /* 网关运行期公共配置。 */
    IpCamRecordConfig record;  /* 本地录像配置。 */
    IpCamBenchConfig bench;    /* 性能埋点配置。 */
    IpCamLogConfig log;        /* 日志配置。 */
} IpCamSystemConfig;

typedef struct {
    int capture_source_count;        /* 采集源数量。 */
    CaptureSourceConfig capture_sources[IPCAM_MAX_CAPTURE_SOURCES]; /* 采集源配置。 */
    IspSourceConfig isp;             /* RKAIQ/ISP 初始化与生命周期配置。 */
} IpCamInputConfig;

typedef struct {
    IpCamEncodeDefaultConfig encode; /* 顶层编码默认值；多码流配置以 streams[i] 为准。 */
    int stream_count;                /* 流配置数量，<=0 表示不初始化视频流。 */
    IpCamStreamConfig streams[IPCAM_MAX_STREAMS]; /* 多路码流配置。 */
} IpCamVideoConfig;

typedef struct {
    AudioSourceConfig source;        /* 音频采集与编码配置。 */
    struct {
        int enabled;                 /* 是否启用浏览器到设备的双向语音播放链路。 */
        AudioTalkbackConfig module;  /* 抖动缓冲、Opus 解码和 ALSA Playback 配置。 */
    } talkback;
} IpCamAudioConfig;

typedef struct {
    IpCamOutputSwitchConfig switches; /* 顶层输出开关配置；多码流配置以 streams[i] 为准。 */
    MediaOutputRtspConfig rtsp;      /* RTSP 协议专用配置块。 */
    MediaOutputRtmpConfig rtmp;      /* RTMP 协议专用配置块。 */
    MediaOutputGb28181Config gb28181;/* GB28181/SIP+RTP 协议专用配置块。 */
    MediaOutputWebRtcSharedConfig webrtc_shared; /* 网关级云端信令与 ICE 共享配置。 */
    IpCamWebRtcVideoBindingConfig webrtc_video; /* WebRTC 质量档位与已有视频流的绑定。 */
} IpCamOutputConfig;

typedef struct {
    IpCamLightFpsPolicyConfig light_fps; /* 环境亮度调帧率策略配置，可独立开关。 */
    IpCamNetworkEncodePolicyConfig network_encode; /* RTCP/队列反馈调编码参数策略配置，可独立开关。 */
} IpCamPolicyConfig;

typedef struct {
    IpCamSystemConfig system; /* 运行期、日志、统计和录像配置。 */
    IpCamInputConfig input;   /* 视频采集源与 ISP 配置。 */
    IpCamVideoConfig video;   /* 视频编码默认值与多码流配置。 */
    IpCamAudioConfig audio;   /* 音频采集与编码配置。 */
    IpCamOutputConfig output; /* 输出协议开关与协议默认配置。 */
    IpCamPolicyConfig policy; /* 运行期自适应策略配置。 */
} IpCamConfig;

/**
 * @brief 校验原始配置、填充现有缺省参数，并产生协议输出的有效绑定。
 * @param[out] prepared 接收完整有效配置，可与 source 指向同一对象。
 * @param[in] source 待准备配置；字符串必须在 ipcam 使用期间保持有效。
 * @return MEDIA_OK 成功；非零表示配置非法，失败后的 prepared 不得用于初始化。
 * @note 本函数不访问硬件或网络，也不创建线程；不会修改独立的 source 对象。
 */
MediaResult ipcam_prepare_config(IpCamConfig *prepared, const IpCamConfig *source);

#ifdef __cplusplus
}
#endif
#endif
