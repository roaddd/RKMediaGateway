#ifndef __MEDIA_OUTPUT_H__
#define __MEDIA_OUTPUT_H__

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "mediaPacket.h"
#include "commonDef.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @description: 输出通道协议类型。
 */
typedef enum {
    MEDIA_OUTPUT_TYPE_RTSP = 0,    /* RTSP 服务端输出。 */
    MEDIA_OUTPUT_TYPE_RTMP = 1,    /* RTMP 推流输出。 */
    MEDIA_OUTPUT_TYPE_GB28181 = 2, /* GB28181/SIP+RTP 设备输出。 */
    MEDIA_OUTPUT_TYPE_WEBRTC = 3   /* WebRTC 浏览器输出。 */
} MediaOutputType;

/*
 * 输出通道视频 RTP pacer 开关状态。
 * 使用枚举替代裸 int，避免调用层把开关值和 pacing rate 混用。
 */
typedef enum {
    MEDIA_OUTPUT_PACER_DISABLED = 0, /* 关闭视频 RTP 包级 pacer。 */
    MEDIA_OUTPUT_PACER_ENABLED = 1   /* 开启视频 RTP 包级 pacer。 */
} MediaOutputPacerMode;

typedef struct MediaOutput MediaOutput;

#define MEDIA_OUTPUT_MAX_AUDIO_CAPABILITIES 4

/**
 * @description: 协议对一种音频编码格式的参数约束。
 */
typedef struct {
    MediaCodecType codec; /* 音频编码格式。 */
    int sample_rate;      /* 固定采样率；0 表示协议层不额外限制。 */
    int min_channels;     /* 最小通道数。 */
    int max_channels;     /* 最大通道数。 */
} MediaOutputAudioCapability;

/**
 * @description: 协议输出支持的音频编码及其参数约束集合。
 */
typedef struct {
    uint64_t codec_mask; /* 以 MediaCodecType 为位下标的快速查询位图。 */
    int count;           /* entries 中的有效元素数量。 */
    MediaOutputAudioCapability entries[MEDIA_OUTPUT_MAX_AUDIO_CAPABILITIES];
} MediaOutputAudioCapabilities;

#define MEDIA_OUTPUT_AUDIO_CODEC_MASK(codec) (UINT64_C(1) << (unsigned int)(codec))

/**
 * @description: RTSP 输出配置。
 */
typedef struct {
    const char *name;         /* 输出通道名称，用于日志和统计。 */
    const char *session_name; /* 已注册媒体流的 URL 路径，沿用现有配置字段名。 */
    const char *server_ip;    /* RTSP 服务监听地址。 */
    int server_port;          /* RTSP 服务监听端口。 */
    int auth_enable;          /* 是否启用 RTSP 鉴权。 */
    const char *user;         /* 鉴权用户名。 */
    const char *password;     /* 鉴权密码。 */
    int queue_capacity;       /* 单类媒体队列容量；音频和视频各自拥有该容量。 */
    MediaCodecType audio_codec; /* RTSP SDP 中声明的音频编码，支持 G711A/PCMA 或 AAC。 */
    int audio_sample_rate;      /* RTSP 音频采样率。 */
    int audio_channels;         /* RTSP 音频声道数。 */
    int aac_object_type;        /* AAC Audio Object Type，2 表示 AAC-LC。 */
    struct NetFeedbackCbInfo *feedback_holder; /* RTCP/协议网络反馈回调入口，由业务层注入。 */
    MediaCodecType video_codec; /* 编码实例的实际视频编码；零值兼容 H.264。 */
    const uint8_t *hevc_header; /* 借用初始化时的 Annex-B 参数集，setup 返回前即解析。 */
    size_t hevc_header_size;    /* hevc_header 的有效字节数。 */
} MediaOutputRtspConfig;

/**
 * @description: RTMP 输出配置。
 */
typedef struct {
    const char *name;          /* 输出通道名称，用于日志和统计。 */
    const char *publish_url;   /* RTMP 推流地址，例如 rtmp://host/app/stream。 */
    int queue_capacity;        /* 单类媒体队列容量；音频和视频各自拥有该容量。 */
    int reconnect_interval_ms; /* 连接失败后的重连间隔，单位毫秒。 */
    int connect_timeout_ms;    /* 建立 RTMP 连接的超时时间，单位毫秒。 */
    int audio_enabled;         /* 音频通路预留开关，当前主要用于元数据描述。 */
    int video_width;           /* 元数据中的视频宽度。 */
    int video_height;          /* 元数据中的视频高度。 */
    int video_fps;             /* 元数据中的视频帧率。 */
    int video_bitrate;         /* 元数据中的视频码率。 */
    const char *video_codec_name; /* 元数据中的视频编码名称。 */
    const char *encoder_name;     /* 元数据中的编码器名称。 */
    MediaCodecType video_codec;   /* 编码实例的实际视频编码；零值兼容 H.264。 */
    int hevc_legacy_flv;          /* 非零使用 FLV CodecID 12；默认使用 Enhanced RTMP hvc1。 */
} MediaOutputRtmpConfig;

/**
 * @description: GB28181 输出配置。
 */
typedef struct {
    const char *name;                  /* 输出通道名称，便于日志和运行统计定位。 */
    const char *server_ip;             /* GB28181/SIP 平台地址。 */
    int server_port;                   /* SIP 服务端口。 */
    const char *server_id;             /* 平台国标编码。 */
    const char *server_domain;         /* 平台域。 */
    const char *device_id;             /* 设备国标编码。 */
    const char *device_domain;         /* 设备所属域。 */
    const char *device_password;       /* SIP Digest 鉴权密码。 */
    const char *bind_ip;               /* 本地 SIP 监听绑定地址。 */
    int local_sip_port;                /* 本地 SIP 监听端口。 */
    const char *sip_contact_ip;        /* SIP Contact 对外声明的设备 IP。 */
    const char *media_ip;              /* SDP 中对外声明的媒体发送 IP。 */
    int media_port;                    /* 本地 RTP 绑定端口。 */
    int register_expires;              /* REGISTER 有效期，单位秒。 */
    int keepalive_interval_sec;        /* Keepalive 周期，单位秒。 */
    int register_retry_interval_sec;   /* 注册失败后的重试间隔，单位秒。 */
    const char *device_name;           /* DeviceInfo/Catalog 响应里的设备名。 */
    const char *manufacturer;          /* DeviceInfo/Catalog 响应里的厂商字段。 */
    const char *model;                 /* DeviceInfo/Catalog 响应里的型号字段。 */
    const char *firmware;              /* DeviceInfo 响应里的固件版本字段。 */
    const char *channel_id;            /* 当前单通道实现里的通道编码。 */
    const char *user_agent;            /* SIP User-Agent。 */
    int queue_capacity;                /* 单类媒体队列容量；音频和视频各自拥有该容量。 */
    MediaCodecType video_codec;         /* PS 节目映射中声明的实际视频编码，零值兼容 H.264。 */
    MediaCodecType audio_codec;         /* 已绑定音频编码，PS 的视频与音频包共用此声明。 */
} MediaOutputGb28181Config;

/** @brief WebRTC 入站音频包的 C 侧只读视图。 */
typedef struct {
    const char *session_id;     /* 云端分配的会话 ID；仅在回调执行期间有效。 */
    MediaCodecType codec;       /* SDP 已协商的音频编码格式。 */
    uint8_t payload_type;       /* RTP Payload Type。 */
    uint32_t ssrc;              /* 浏览器音频发送源 SSRC。 */
    uint16_t sequence_number;   /* RTP 序号。 */
    uint32_t rtp_timestamp;     /* RTP 媒体时间戳。 */
    uint64_t arrival_time_us;   /* 到达设备的单调时钟时间，单位微秒。 */
    const uint8_t *payload;     /* 编码负载，只在回调执行期间有效。 */
    size_t payload_size;        /* 编码负载字节数。 */
} MediaOutputIncomingAudioPacket;

/** WebRTC 入站音频回调；异步消费者必须在回调内复制 payload。 */
typedef void (*MediaOutputIncomingAudioCallback)(
    const MediaOutputIncomingAudioPacket *packet,
    void *user_data);

/** 每路输出在共享云端信令连接中的身份。 */
typedef struct {
    char stream_id[64]; /* 本输出在云端注册的码流标识，同一设备内必须唯一。 */
} MediaOutputWebRtcSignalingConfig;

/** 网关共享的云端设备连接配置，不属于任何单路输出。 */
typedef struct {
    char url[256];        /* 云端 WebSocket 地址，路径为 /device。 */
    char device_id[128];  /* 云端登记的设备 ID。 */
    char token_file[256]; /* 设备凭据文件路径；凭据内容只在运行时加载。 */
} MediaOutputWebRtcCloudConfig;

/** 网关共享的 STUN 服务器配置。 */
typedef struct {
    char host[128]; /* 服务器主机；为空时不启用。 */
    int port;       /* UDP 端口。 */
} MediaOutputWebRtcStunConfig;

/** 网关共享的 TURN 服务器配置。 */
typedef struct {
    char host[128];          /* 服务器主机；为空时不启用。 */
    int port;                /* UDP 端口。 */
    char username[128];      /* TURN 用户名。 */
    char password_file[256]; /* TURN 密码文件路径。 */
} MediaOutputWebRtcTurnConfig;

/** 同一网关全部 WebRTC 会话共用的 ICE 策略。 */
typedef struct {
    MediaOutputWebRtcStunConfig stun; /* STUN 服务器。 */
    MediaOutputWebRtcTurnConfig turn; /* TURN 服务器。 */
    int relay_only;                   /* 是否只接受 TURN 中继候选。 */
} MediaOutputWebRtcIceConfig;

/** 网关级 WebRTC 参数，仅在共享运行时创建时传入一次。 */
typedef struct {
    MediaOutputWebRtcCloudConfig cloud; /* 共享设备信令连接参数。 */
    MediaOutputWebRtcIceConfig ice;     /* 所有会话采用同一 ICE 策略。 */
} MediaOutputWebRtcSharedConfig;

/** WebRTC 音频媒体参数及浏览器上行音频接收回调。 */
typedef struct {
    MediaCodecType codec; /* 输出音频编码，支持 G711A/G711U/Opus。 */
    int sample_rate;      /* 输出音频采样率。 */
    int channels;         /* 输出音频声道数。 */
    MediaOutputIncomingAudioCallback incoming_audio_callback; /* 上行音频消费者。 */
    void *incoming_audio_user_data; /* 回调的业务上下文。 */
} MediaOutputWebRtcAudioConfig;

/** 每路 WebRTC 输出媒体参数。 */
typedef struct {
    int video_fps;                    /* 视频帧率，用于 RTP 媒体时间。 */
    MediaOutputWebRtcAudioConfig audio; /* 音频参数与接收回调。 */
} MediaOutputWebRtcMediaConfig;

/** 共享信令及 ICE 运行时；具体实现仅在 WebRTC 模块内部可见。 */
typedef struct MediaOutputWebRtcRuntime MediaOutputWebRtcRuntime;

/** 每路 WebRTC 输出配置；runtime 由网关创建和销毁，本路不拥有。 */
typedef struct {
    char name[64];                       /* 输出通道名称，用于日志和统计。 */
    int queue_capacity;                  /* 音频、视频队列各自的容量。 */
    MediaOutputWebRtcMediaConfig media;   /* 本路音视频媒体参数。 */
    MediaOutputWebRtcSignalingConfig signaling; /* 本路在云端登记的码流身份。 */
    MediaOutputWebRtcRuntime *runtime;   /* 网关共享运行时，非拥有指针。 */
} MediaOutputWebRtcConfig;

/**
 * @description: 创建网关共享 WebRTC 运行时，但暂不发起云端连接。
 * @param config 网关级云端信令及 ICE 配置。
 * @param runtime 返回创建的运行时，由调用方持有。
 * @return MEDIA_OK 成功，其他 MediaResult 为失败。
 */
MediaResult media_output_webrtc_runtime_create(const MediaOutputWebRtcSharedConfig *config,
                                               MediaOutputWebRtcRuntime **runtime);

/**
 * @description: 全部输出登记后启动共享信令连接。
 * @param runtime 已创建的网关共享运行时。
 * @return MEDIA_OK 成功，其他 MediaResult 为失败。
 */
MediaResult media_output_webrtc_runtime_start(MediaOutputWebRtcRuntime *runtime);

/**
 * @description: 先终止共享连接和回调，再停止各路输出。
 * @param runtime 网关共享运行时；NULL 时不执行操作。
 */
void media_output_webrtc_runtime_stop(MediaOutputWebRtcRuntime *runtime);

/**
 * @description: 全部输出释放后销毁共享运行时。
 * @param runtime 网关共享运行时；NULL 时不执行操作。
 */
void media_output_webrtc_runtime_destroy(MediaOutputWebRtcRuntime *runtime);

/**
 * @description: 输出通道创建配置，按 type 选择对应协议配置块。
 */
typedef struct {
    MediaOutputType type;              /* 输出协议类型。 */
    union {
        MediaOutputRtspConfig rtsp;
        MediaOutputRtmpConfig rtmp;
        MediaOutputGb28181Config gb28181;
        MediaOutputWebRtcConfig webrtc;
    } protocol;
} MediaOutputConfig;

/**
 * @description: 协议实现传给通用输出层的公共通道配置。
 */
typedef struct {
    const char *name;                         /* 输出通道名称，用于日志和统计。 */
    int queue_capacity;                       /* 单类媒体队列容量；音频和视频各自拥有该容量。 */
    int reconnect_interval_ms;                /* 连接失败后的重试间隔，单位毫秒。 */
    int drop_until_keyframe_after_reconnect;  /* 重连后是否丢弃非关键帧，直到关键帧恢复发送。 */
    struct NetFeedbackCbInfo *feedback_holder; /* 输出层通用网络反馈回调入口。 */
} MediaOutputChannelConfig;

/* 输出协议上报给业务层的网络反馈快照。 */
typedef struct {
    MediaOutputType output_type; /* 输出协议类型，例如 RTSP/RTMP/GB28181。 */
    const char *output_name;     /* 输出通道名称。 */
    const char *session_name;    /* 协议会话名称，RTSP 中对应 URL session。 */
    const char *client_ip;       /* 反馈来源客户端 IP。 */
    int is_audio;                /* 0 表示视频反馈，1 表示音频反馈。 */
    uint8_t fraction_lost;       /* RTCP RR fraction lost，0~255 对应 0~100%。 */
    int32_t cumulative_lost;     /* RTCP RR 累计丢包数。 */
    uint32_t jitter;             /* RTCP RR 抖动，单位为对应 RTP 时钟 tick。 */
    uint32_t rtt_ms;             /* RTCP 推算 RTT，单位毫秒。 */
    uint64_t rr_count;           /* 累计 RR 数量。 */
} MediaOutputNetFeedbackInfo;

/* 输出协议网络反馈回调。输出层只上报指标，不直接参与编码自适应决策。 */
typedef void (*NetFeedbackCb)(const MediaOutputNetFeedbackInfo *feedback,
                                                   void *userdata);

/* 回调和业务私有上下文打包对象，便于协议 output 在创建时透传。 */
typedef struct NetFeedbackCbInfo {
    NetFeedbackCb callback; /* 业务层反馈处理函数。 */
    void *userdata;                              /* 业务层私有上下文。 */
} NetFeedbackCbInfo;

/**
 * @description: 输出通道运行统计快照。
 */
typedef struct {
    uint64_t sent_frames;       /* 成功发送的媒体包数量。 */
    uint64_t sent_bytes;        /* 成功发送的媒体负载字节数。 */
    uint64_t dropped_frames;    /* 因队列满、等待关键帧等原因丢弃的媒体包数量。 */
    uint64_t protocol_ready_count; /* 协议后端成功进入可发送状态的累计次数，包括首次就绪和失败恢复。 */
    uint64_t send_failures;     /* 协议发送失败次数。 */
    int queue_depth;            /* 当前音频队列和视频队列深度之和。 */
    int video_queue_depth;      /* 当前视频输出队列元素个数。 */
    int audio_queue_depth;      /* 当前音频输出队列元素个数。 */
    int protocol_ready;         /* 协议后端是否已具备接收媒体包的条件，不等同于远端客户端已连接。 */
    int waiting_for_keyframe;   /* 当前是否处于等待关键帧恢复发送的状态。 */
} MediaOutputStats;

#define MEDIA_OUTPUT_PACER_STATS_MAX_CLIENTS 16
typedef struct {
    int in_use;                    /* 客户端槽位是否正在使用。 */
    char client_ip[40];            /* 客户端 IP。 */
    int client_rtp_port;           /* 客户端视频 RTP 端口。 */
    int transport;                 /* RTSP transport 类型。 */
    int rate_bps;                  /* 当前客户端 pacer 目标码率。 */
    uint64_t packet_count;         /* pacer 观察到的视频 RTP 包数量。 */
    uint64_t byte_count;           /* pacer 观察到的视频 RTP 字节数。 */
    uint64_t sleep_count;          /* pacer 实际 sleep 次数。 */
    uint64_t total_sleep_us;       /* pacer 累计 sleep 时间。 */
    uint32_t last_packet_bytes;    /* 最近一次 RTP 包字节数。 */
    uint32_t last_sleep_us;        /* 最近一次 sleep 时间。 */
    uint32_t last_interval_us;     /* 最近一次按 rate 计算的发送间隔。 */
    uint64_t last_window_bps;      /* 最近完成的 100ms 窗口估算码率。 */
    uint64_t max_window_bps;       /* 已观察到的最大 100ms 窗口估算码率。 */
    uint64_t current_window_bps;   /* 当前未完成窗口按已用时间估算的码率。 */
    uint64_t last_window_bytes;    /* 最近完成窗口内 RTP 字节数。 */
    uint32_t last_window_packets;  /* 最近完成窗口内 RTP 包数。 */
    uint64_t last_window_elapsed_us; /* 最近完成窗口持续时间。 */
    uint64_t max_window_bytes;     /* 最大码率窗口内 RTP 字节数。 */
    uint32_t max_window_packets;   /* 最大码率窗口内 RTP 包数。 */
    uint64_t max_window_elapsed_us; /* 最大码率窗口持续时间。 */
    uint64_t reset_count;          /* pacer 时间基准被重置的次数。 */
    uint32_t last_reset_reason;    /* 最近一次重置原因：1=首次/未初始化，2=落后超过保护阈值。 */
    uint64_t last_reset_lag_us;    /* 最近一次落后重置时，当前时间超过计划发送时间的微秒数。 */
    uint64_t last_reset_now_us;    /* 最近一次重置发生时的单调时间。 */
    uint64_t last_reset_next_send_ts_us; /* 最近一次重置前的计划发送时间。 */
    uint64_t last_reset_window_bytes; /* 最近一次重置时当前统计窗口内已经发送的 RTP 字节数。 */
    uint32_t last_reset_window_packets; /* 最近一次重置时当前统计窗口内已经发送的 RTP 包数。 */
} MediaOutputPacerClientStats;

typedef struct {
    MediaOutputPacerMode mode;     /* 当前输出通道 pacer 开关。 */
    int pacing_rate_bps;           /* 当前输出通道目标 pacing rate。 */
    int total_client_count;        /* 当前输出通道总客户端数量。 */
    int reported_client_count;     /* 本快照实际填充的客户端数量。 */
    MediaOutputPacerClientStats clients[MEDIA_OUTPUT_PACER_STATS_MAX_CLIENTS];
} MediaOutputPacerStats;

/**
 * @description: 具体协议输出实现的回调表。
 */
typedef struct {
    int (*start)(MediaOutput *output);                            /* 启动协议私有资源。 */
    int (*connect)(MediaOutput *output);                          /* 检查或建立协议发送条件，使后端进入 protocol_ready 状态。 */
    int (*send_packet)(MediaOutput *output, const MediaPacket *packet); /* 发送一个媒体包。 */
    void (*disconnect)(MediaOutput *output);                      /* 发送失败后清理协议状态；服务端型协议不一定对应断开客户端。 */
    void (*stop)(MediaOutput *output);                            /* 停止协议私有资源。 */
    int (*set_video_pacer)(MediaOutput *output, MediaOutputPacerMode mode, int pacing_rate_bps); /* 设置视频 RTP 包级 pacer；不支持的协议可为空。 */
    int (*get_video_pacer_stats)(MediaOutput *output, MediaOutputPacerStats *stats); /* 获取视频 RTP pacer 调试统计；不支持的协议可为空。 */
    int (*get_audio_capabilities)(const MediaOutput *output, MediaOutputAudioCapabilities *capabilities); /* 查询协议当前真实支持的音频编码集合。 */
    int (*needs_audio)(const MediaOutput *output); /* 可选。由协议判断当前是否需要上游继续编码音频。 */
} MediaOutputVTable;

/**
 * @description: 单类媒体环形队列，音频和视频在 MediaOutput 中各使用一个实例。
 */
typedef struct {
    MediaPacket *items; /* 环形队列槽位，保存 MediaPacket 引用副本。 */
    int capacity;       /* 队列总容量。 */
    int head;           /* 当前队头下标。 */
    int size;           /* 当前有效元素数量。 */
} MediaOutputPacketQueue;

/**
 * @description: 通用输出通道对象，封装队列、发送线程、统计和协议回调。
 */
struct MediaOutput {
    MediaOutputType type;                    /* 输出协议类型。 */
    MediaOutputChannelConfig config;         /* 通用输出通道配置。 */
    MediaOutputStats stats;                  /* 运行期统计信息。 */
    const MediaOutputVTable *vtable;         /* 协议输出回调函数表。 */
    void *impl;                              /* 具体协议实现的私有上下文。 */
    pthread_t thread;                        /* 后台发送线程。 */
    pthread_mutex_t lock;                    /* 保护队列和统计信息的互斥锁。 */
    pthread_cond_t cond;                     /* 队列为空时阻塞/唤醒发送线程的条件变量。 */
    MediaOutputPacketQueue video_queue;      /* 视频包队列。 */
    MediaOutputPacketQueue audio_queue;      /* 音频包队列。 */
    int running;                             /* 发送线程是否已经启动。 */
    int stop_requested;                      /* 是否已请求发送线程退出。 */
    int protocol_ready;                      /* 协议后端是否可以接收 send_packet，不表示一定存在远端客户端。 */
    int waiting_for_keyframe;                /* 重连后是否仍在等待关键帧恢复发送。 */
    MediaOutputPacerMode video_pacer_mode;   /* 当前已下发到协议层的视频 RTP pacer 开关。 */
    int video_pacing_rate_bps;               /* 当前已下发到协议层的视频 RTP pacing 码率，单位 bit/s。 */
    uint64_t last_audio_send_start_us;        /* 上一个音频包开始发送时刻，仅由输出线程访问。 */
};

/**
 * @description: 按协议类型创建并初始化一个输出通道。
 * @param output 输出通道对象。
 * @param config 输出协议配置。
 * @return MEDIA_OK 成功，错误码表示失败原因。
 */
/* 返回 MEDIA_OK 表示成功，错误码表示参数非法、协议类型不支持或协议层初始化失败。 */
int media_output_setup(MediaOutput *output, const MediaOutputConfig *config);

/**
 * @description: 启动输出通道协议资源和后台发送线程。
 * @param output 输出通道对象。
 * @return MEDIA_OK 成功，错误码表示失败原因。
 */
/* 返回 MEDIA_OK 表示成功，错误码表示参数非法、协议层启动失败或线程创建失败。 */
int media_output_start(MediaOutput *output);

/**
 * @description: 查询指定协议输出当前支持的音频编码集合。
 * @param output 已完成 setup 的输出通道。
 * @param capabilities 返回协议音频能力，函数会先清零该结构体。
 * @return MEDIA_OK 成功，错误码表示参数非法或协议未实现能力查询。
 */
int media_output_get_audio_capabilities(const MediaOutput *output,
                                        MediaOutputAudioCapabilities *capabilities);

/**
 * @brief 查询已启动的输出通道是否需要上游编码音频。
 * @details 调用期间输出通道的生命周期由网关保证。未实现需求查询的协议默认需要音频。
 * @return 1 表示需要音频，0 表示当前可跳过该通道的音频编码。
 */
int media_output_needs_audio(const MediaOutput *output);

/**
 * @description: 校验指定音频编码及其关键参数是否能够发送到该协议输出。
 * @param output 已完成 setup 的输出通道。
 * @param codec 待发送的音频编码格式；MEDIA_CODEC_NONE 表示未启用音频。
 * @param sample_rate 编码音频采样率。
 * @param channels 编码音频通道数。
 * @return MEDIA_OK 表示支持，MEDIA_ERR_UNSUPPORTED 表示协议不支持该格式。
 */
int media_output_validate_audio_format(const MediaOutput *output,
                                       MediaCodecType codec,
                                       int sample_rate,
                                       int channels);

/**
 * @description: 将媒体包引用压入对应音频/视频输出队列，不复制底层媒体数据。
 * @param output 输出通道对象。
 * @param packet 待发送媒体包。
 * @return MEDIA_OK 成功或按丢帧策略丢弃，错误码表示参数非法或入队失败。
 */
/* 返回 MEDIA_OK 表示成功或按丢帧策略丢弃，错误码表示参数非法或队列入队失败。 */
int media_output_enqueue(MediaOutput *output, const MediaPacket *packet);

/**
 * @description: 消费协议侧触发的外部 IDR 请求，例如新 RTSP 客户端接入或 GB28181 点播。
 * @param output 输出通道对象。
 * @return 1 需要请求编码器立即出 IDR，0 无请求。
 */
int media_output_consume_external_idr_request(MediaOutput *output);

/**
 * @description: 请求输出通道停止，并等待后台发送线程退出。
 * @param output 输出通道对象。
 */
void media_output_stop(MediaOutput *output);

/**
 * @description: 释放输出通道队列、同步原语和通用状态。
 * @param output 输出通道对象。
 */
void media_output_deinit(MediaOutput *output);

/**
 * @description: 读取输出通道运行统计快照。
 * @param output 输出通道对象。
 * @param stats 输出统计快照。
 */
void media_output_get_stats(MediaOutput *output, MediaOutputStats *stats);

/**
 * @description: 设置输出通道的视频 RTP 包级 pacer。
 * @param output 输出通道对象。
 * @param mode pacer 开关状态。
 * @param pacing_rate_bps 目标码率，单位 bit/s；mode 为 MEDIA_OUTPUT_PACER_ENABLED 时必须大于 0。
 * @return MEDIA_OK 成功，错误码表示参数非法或协议层设置失败。
 */
/* 返回 MEDIA_OK 表示成功，错误码表示参数非法或协议层 pacing 设置失败。 */
/*
 * 设置输出通道的视频 RTP 包级 pacer。
 * mode 为 MEDIA_OUTPUT_PACER_DISABLED 表示关闭 pacer，此时忽略 pacing_rate_bps；
 * mode 为 MEDIA_OUTPUT_PACER_ENABLED 表示开启 pacer，此时 pacing_rate_bps 必须大于 0。
 */
int media_output_set_video_pacer(MediaOutput *output, MediaOutputPacerMode mode, int pacing_rate_bps);
int media_output_get_video_pacer_stats(MediaOutput *output, MediaOutputPacerStats *stats);

/**
 * @description: 协议实现内部使用的通用输出通道初始化函数。
 * @param output 输出通道对象。
 * @param config 通用输出通道配置。
 * @param vtable 协议回调表。
 * @param impl 协议私有上下文。
 * @return MEDIA_OK 成功，错误码表示失败原因。
 */
/* 返回 MEDIA_OK 表示成功，错误码表示参数非法或队列资源初始化失败。 */
int media_output_init(MediaOutput *output,
                      const MediaOutputChannelConfig *config,
                      const MediaOutputVTable *vtable,
                      void *impl);

#ifdef __cplusplus
}
#endif

#endif
