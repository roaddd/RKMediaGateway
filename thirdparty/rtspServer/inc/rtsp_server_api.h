/**
 * @file rtsp_server_api.h
 * @brief 可嵌入应用的 RTSP 服务器公开接口。
 *
 * 上层提供完整编码帧并控制流生命周期；库负责协议协商、网络分发和内部线程回收。
 */
#ifndef _RTSP_SERVER_API_H_
#define _RTSP_SERVER_API_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum VIDEO_e
{
    VIDEO_H264 = 1,
    VIDEO_H265,
    VIDEO_NONE,
};

enum AUDIO_e
{
    AUDIO_AAC = 1,
    AUDIO_PCMA,
    AUDIO_NONE,
};

#ifndef RTSP_VIDEO_PACER_MODE_DEFINED
#define RTSP_VIDEO_PACER_MODE_DEFINED
/*
 * RTSP 媒体流的视频 RTP pacer 开关状态。
 * 使用枚举替代裸 int，避免调用层把开关值和 pacing rate 混用。
 */
typedef enum {
    RTSP_VIDEO_PACER_DISABLED = 0, /* 关闭视频 RTP 包级 pacer。 */
    RTSP_VIDEO_PACER_ENABLED = 1   /* 开启视频 RTP 包级 pacer。 */
} RtspVideoPacerMode;
#endif

#ifndef RTSP_VIDEO_PACER_STATS_DEFINED
#define RTSP_VIDEO_PACER_STATS_DEFINED
#define RTSP_VIDEO_PACER_STATS_MAX_CLIENTS 16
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
} RtspVideoPacerClientStats;

typedef struct {
    RtspVideoPacerMode mode;       /* 当前媒体流的 pacer 开关。 */
    int pacing_rate_bps;           /* 当前媒体流的 pacer 目标码率。 */
    int total_client_count;        /* 当前媒体流的客户端总数。 */
    int reported_client_count;     /* 本快照实际填充的客户端数量。 */
    RtspVideoPacerClientStats clients[RTSP_VIDEO_PACER_STATS_MAX_CLIENTS];
} RtspVideoPacerStats;
#endif

#ifndef RTSP_MEDIA_FRAME_DEFINED
#define RTSP_MEDIA_FRAME_DEFINED
/*
 * 上游媒体流水线传入的一帧编码数据。
 * data/data_len 指向完整帧缓存。H264 Annex-B 帧内可以包含多个 NALU；
 * RTSP server 负责在内部做 RTP 打包。
 * pts_us 是媒体显示时间戳，单位微秒，不是 RTP tick。
 */
typedef struct RtspMediaFrame {
    uint8_t *data;
    int data_len;
    uint64_t pts_us;
} RtspMediaFrame;
#endif

/* RTCP Receiver Report 解析后的网络反馈快照，由 RTSP server 通过回调通知上层。 */
typedef struct RtspRtcpReceiverReport {
    const char *stream_path;      /* 注册媒体流的 URL 路径。 */
    const char *client_ip;        /* 反馈来源客户端 IP。 */
    int is_audio;                 /* 0 表示视频 RTCP，1 表示音频 RTCP。 */
    uint8_t fraction_lost;        /* RTCP RR fraction lost，0~255 对应 0~100%。 */
    int32_t cumulative_lost;      /* RTCP RR 累计丢包数，24-bit signed 扩展到 int32。 */
    uint32_t jitter;              /* RTCP RR interarrival jitter，单位为对应 RTP 时钟 tick。 */
    uint32_t rtt_ms;              /* 根据 LSR/DLSR 估算出的 RTT，单位毫秒。 */
    uint64_t rr_count;            /* 当前客户端/媒体方向累计收到的 RR 数量。 */
} RtspRtcpReceiverReport;

/* RTCP RR 反馈回调。RTSP server 只上报指标，不参与上层自适应策略决策。 */
typedef void (*RtspRtcpReportCallback)(const RtspRtcpReceiverReport *report, void *userdata);

int rtspModuleInit(void);
void rtspModuleDel(void);

/** @brief 由 RTSP 库持有的注册媒体流句柄，内部字段对调用方不可见。 */
typedef struct rtsp_stream RtspStream;

/**
 * @brief 客户端完成首次 PLAY 并注册到媒体流后收到的通知。
 * @param stream 本次播放对应的注册流，与注册接口返回的句柄相同。
 * @param userdata 注册此流时提供的应用上下文。
 */
typedef void (*RtspStreamPlayCallback)(RtspStream *stream, void *userdata);

/** @brief 音频轨道的 SDP 与 RTP 时钟配置。 */
typedef struct {
    enum AUDIO_e codec;   /* AUDIO_NONE 表示没有音频轨道。 */
    int profile;          /* AAC profile 编号，1 表示 AAC-LC；PCMA 忽略此字段。 */
    int sample_rate;      /* RTP 时钟频率，单位 Hz。 */
    int channels;         /* 轨道的声道数。 */
} RtspAudioTrackConfig;

/** @brief 一次性描述媒体流路径、轨道和播放回调。 */
typedef struct {
    uint32_t struct_size;        /* 当前配置结构体的大小。 */
    const char *stream_path;     /* 不带前导斜杠、短于 100 字节的 URL 路径。 */
    enum VIDEO_e video_codec;    /* VIDEO_NONE 表示没有视频轨道。 */
    RtspAudioTrackConfig audio;  /* 音频轨道配置。 */
    RtspStreamPlayCallback on_play; /* 首次 PLAY 回调，可为 NULL。 */
    void *userdata;              /* 回调上下文，由调用方持有。 */
    const char *video_fmtp;       /* 可选 HEVC fmtp 参数文本，不含 a=fmtp 前缀；注册时复制。 */
} RtspStreamConfig;

/* 留出空间给 SDP 会话信息、音频轨和 DESCRIBE 响应头。包含结尾 NUL。 */
#define RTSP_VIDEO_FMTP_CAPACITY 3072

/* 初始化结构体大小，并将音频轨道、视频轨道和回调设为空。 */
#define RTSP_STREAM_CONFIG_INIT \
    { (uint32_t)sizeof(RtspStreamConfig), 0, VIDEO_NONE, {AUDIO_NONE, 0, 0, 0}, 0, 0, 0 }

/**
 * @brief 原子注册一条带完整轨道配置的媒体流，模块初始化后可调用。
 * @param config 使用 RTSP_STREAM_CONFIG_INIT 初始化，至少配置一个音视频轨道。
 * @return 成功返回流句柄，路径重复、配置无效或资源不足时返回 NULL。
 * @note 库复制路径和轨道配置。userdata 须有效至流删除或模块销毁返回。
 *       回调由握手线程执行且可能并发，可查询流状态，但不得从回调内启停服务或删除流。
 */
RtspStream *rtspRegisterStream(const RtspStreamConfig *config);

/** @brief 更新后续 DESCRIBE 使用的 HEVC 参数，调用期间流须保持注册。 */
int rtspStreamSetVideoFmtp(RtspStream *stream, const char *fmtp);

/**
 * @brief 注销媒体流，等待在途 PLAY 回调并关闭其客户端连接。
 * @param stream 注册接口返回的媒体流句柄。
 * @note 调用前须停止向此流送帧；返回后流句柄失效。
 */
void rtspUnregisterStream(RtspStream *stream);

/**
 * @brief 后台服务器启动配置。
 * @note 使用 RTSP_SERVER_CONFIG_INIT 初始化，预留字段保持为零。
 * 字符串仅需在启动调用期间有效，库不会在返回后保留配置对象或字符串指针。
 */
typedef struct RtspServerConfig {
    uint32_t struct_size;       /* 当前调用方的结构体字节数，用于校验及后续扩展兼容。 */
    const char *server_ip;      /* IPv4 监听地址；默认 0.0.0.0。 */
    int server_port;           /* 监听端口，范围 1～65535；默认 8554。 */
    int auth_enable;           /* 1 表示启用鉴权，0 表示关闭；默认关闭。 */
    const char *user;          /* 鉴权用户名，必须非空指针；当前最多 29 字节。 */
    const char *password;      /* 鉴权密码，必须非空指针；当前最多 29 字节。 */
    uint32_t reserved[8];      /* 预留扩展空间，调用方必须清零，当前版本不读取。 */
} RtspServerConfig;

/* 统一设置结构体大小、监听默认值及全零预留字段，适用于 C 和 C++。 */
#define RTSP_SERVER_CONFIG_INIT \
    { (uint32_t)sizeof(RtspServerConfig), "0.0.0.0", 8554, 0, "", "", {0} }

int rtspStartServer(int auth, const char *server_ip, int server_port, const char *user, const char *password);
/**
 * @brief 启动库托管的后台服务器，绑定、监听和线程创建全部成功才返回 0。
 * @note 调用方串行控制生命周期；停止会等待接入、握手及事件线程退出，之后不再触发回调。
 * 删除流或销毁模块之前须停止相应送帧线程；禁止在库回调中停止服务或销毁对象。
 * 启动失败返回负值且允许重试；重复启动一个运行中的服务返回负值。
 * @param config 启动配置，不得为空；struct_size 至少为本版本结构体大小。
 * 大于本版本的结构体允许传入，当前版本只读取已定义字段。
 */
int rtspStartServerAsync(const RtspServerConfig *config);
void rtspStopServer(void);
/* 注册 RTCP RR 反馈回调；传 NULL 可取消注册。 */
void rtspSetRtcpReportCallback(RtspRtcpReportCallback callback, void *userdata);

/*
 * 设置指定媒体流的视频 RTP 包级 pacer。
 * mode 为 RTSP_VIDEO_PACER_DISABLED 表示关闭 pacer，此时忽略 pacing_rate_bps；
 * mode 为 RTSP_VIDEO_PACER_ENABLED 表示开启 pacer，此时 pacing_rate_bps 必须大于 0。
 * 音频 RTP 不受该接口影响。
 */
int rtspStreamSetVideoPacer(RtspStream *stream, RtspVideoPacerMode mode, int pacing_rate_bps);
int rtspStreamGetVideoPacerStats(RtspStream *stream, RtspVideoPacerStats *stats);

/*
 * 整帧发送 API。server 会把 frame->pts_us 换算到对应媒体的 RTP 时钟域，
 * 并保证同一帧拆出的所有 RTP 包使用同一个 timestamp。
 */
int rtspStreamSendVideoFrame(RtspStream *stream, const RtspMediaFrame *frame);

/** @brief 发送完整视频访问单元，新客户端等待 is_random_access 非零的首帧。 */
int rtspStreamSendVideoAccessUnit(RtspStream *stream, const RtspMediaFrame *frame, int is_random_access);
int rtspStreamSendAudioFrame(RtspStream *stream, const RtspMediaFrame *frame);
/** @brief 查询指定媒体流的客户端数；空句柄返回负值。 */
int rtspStreamGetClientCount(RtspStream *stream);

#ifdef __cplusplus
}
#endif

#endif
