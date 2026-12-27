/**
 * @file rtspOutput.c
 * @brief 媒体输出框架与 RTSP 服务器之间的适配层。
 *
 * 上层维护输出和共享服务的使用关系；服务器内部线程及监听结果由 RTSP 库管理。
 * 完整编码帧和 PTS 交给协议库，反馈按注册流路径精确映射。
 */
#include "../inc/rtspOutput.h"

#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <limits.h>
#include <time.h>
#include <openssl/evp.h>

#include "commonDef.h"
#include "logger.h"
#include "mediaHevc.h"
#include "rtsp_server_api.h"
#include "util.h"

#define DEFAULT_RTSP_OUTPUT_NAME "rtsp"
#define DEFAULT_RTSP_STREAM_PATH "live"
#define DEFAULT_RTSP_IP "0.0.0.0"
#define DEFAULT_RTSP_PORT 8554
#define DEFAULT_RTSP_USER "admin"
#define DEFAULT_RTSP_PASSWORD "123456"
#define MAX_RTSP_FEEDBACK_OUTPUTS 16

typedef struct {
    int in_use;                    /* 共享 RTSP 服务是否已被启用。 */
    int module_ready;              /* rtspModuleInit 是否成功。 */
    int auth_enable;               /* 鉴权开关。 */
    int server_port;               /* 共享服务监听端口。 */
    char server_ip[64];            /* 共享服务监听地址。 */
    char user[64];                 /* 鉴权用户名。 */
    char password[64];             /* 鉴权密码。 */
} RtspSharedServer;

typedef struct {
    MediaOutputRtspConfig config;         /* 当前 output 的配置副本。 */
    RtspStream *stream;            /* 当前输出绑定的 RTSP 媒体流句柄。 */
    int shared_server_acquired;    /* 是否已持有共享服务引用计数。 */
    atomic_ullong pending_play_ts_plus_one;                /* 待消费的播放通知时间加 1，0 表示没有请求。 */
    atomic_int awaiting_first_keyframe_after_external_idr;  /* 已请求外部IDR，等待首个关键帧发出。 */
    atomic_ullong idr_play_ts_us;                          /* 本次 IDR 对应的播放通知时间。 */
    atomic_ullong external_idr_request_ts_us;              /* 外部IDR请求被消费并准备向编码器请求时刻。 */
    int unsupported_audio_warned;                           /* 避免不支持的音频格式反复刷日志。 */
    MediaHevcConfig hevc;         /* 当前 VPS/SPS/PPS，setup 初始化后由发送线程更新。 */
    char hevc_fmtp[RTSP_VIDEO_FMTP_CAPACITY]; /* 注册时传入，参数集变化后同步给 RTSP 服务。 */
} RtspOutputImpl;

static RtspSharedServer g_rtsp_shared_server;
static pthread_mutex_t g_rtsp_shared_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_rtsp_shared_ref_count = 0;
static pthread_mutex_t g_rtsp_feedback_lock = PTHREAD_MUTEX_INITIALIZER;
static RtspOutputImpl *g_rtsp_feedback_outputs[MAX_RTSP_FEEDBACK_OUTPUTS];

/* 单调时钟微秒时间戳，用于时延统计，避免系统时间跳变带来的误差。 */
static uint64_t now_us(void) {
#if defined(__linux__) || defined(__linux)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
#else
    return 0;
#endif
}

/**
 * @brief 为当前输出记录一条等待编码线程消费的播放通知。
 * @param stream 产生通知的流，注册时已经与当前输出绑定。
 * @param userdata 绑定到此流的 RtspOutputImpl。
 * @note 在 RTSP 握手线程调用；短时间内多个客户端的请求可以合并为一次 IDR。
 */
static void rtsp_output_on_play(RtspStream *stream, void *userdata) {
    RtspOutputImpl *impl = (RtspOutputImpl *)userdata;
    (void)stream;

    atomic_store(&impl->pending_play_ts_plus_one, now_us() + 1);
}

/* 安全复制字符串到固定长度缓冲区，保证以 '\0' 结束。 */
static void copy_string_field(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, dst_size - 1);
    dst[dst_size - 1] = '\0';
}

/* 比较两个字符串是否相等（支持 NULL 安全比较）。 */
static int string_equals(const char *a, const char *b) {
    if (!a && !b) {
        return 1;
    }
    if (!a || !b) {
        return 0;
    }
    return strcmp(a, b) == 0;
}

/* 流路径由 RTSP server 原样上报，精确匹配，避免后缀相同的流串扰。 */
static int rtsp_stream_path_matches(const char *reported_name, const char *configured_name) {
    if (!reported_name || !configured_name) {
        return 0;
    }
    return strcmp(reported_name, configured_name) == 0;
}

/*
 * 将当前 RTSP output 注册为 RTCP RR 反馈接收目标。
 * 回调来源是 simple-rtsp-server 的库级通知，输出层按媒体流分发到业务层回调。
 */
static void rtsp_output_register_feedback_target(RtspOutputImpl *impl) {
    int i = 0;

    if (!impl || !impl->config.feedback_holder || !impl->config.feedback_holder->callback) {
        return;
    }
    pthread_mutex_lock(&g_rtsp_feedback_lock);
    for (i = 0; i < MAX_RTSP_FEEDBACK_OUTPUTS; ++i) {
        if (g_rtsp_feedback_outputs[i] == impl) {
            pthread_mutex_unlock(&g_rtsp_feedback_lock);
            return;
        }
    }
    for (i = 0; i < MAX_RTSP_FEEDBACK_OUTPUTS; ++i) {
        if (!g_rtsp_feedback_outputs[i]) {
            g_rtsp_feedback_outputs[i] = impl;
            break;
        }
    }
    pthread_mutex_unlock(&g_rtsp_feedback_lock);
}

/* 从 RTCP RR 反馈目标表移除当前输出，避免媒体流删除后仍收到异步反馈。 */
static void rtsp_output_unregister_feedback_target(RtspOutputImpl *impl) {
    int i = 0;

    pthread_mutex_lock(&g_rtsp_feedback_lock);
    for (i = 0; i < MAX_RTSP_FEEDBACK_OUTPUTS; ++i) {
        if (g_rtsp_feedback_outputs[i] == impl) {
            g_rtsp_feedback_outputs[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_rtsp_feedback_lock);
}

/*
 * RTSP 库级 RTCP RR 回调入口。
 * 本函数不做自适应决策，只把 RTCP 指标转换为 MediaOutputNetFeedbackInfo，
 * 再通过 output 创建时注入的回调交给 IpCam 统一控制器。
 */
static void rtsp_output_handle_rtcp_report(const RtspRtcpReceiverReport *report, void *userdata) {
    int i = 0;
    RtspOutputImpl *impl = NULL;
    MediaOutputNetFeedbackInfo feedback = {0};

    (void)userdata;
    if (!report) 
    {
        LOG_ERROR("rtsp_output_handle_rtcp_report failed: report is NULL");
        return;
    }
    pthread_mutex_lock(&g_rtsp_feedback_lock);
    for (i = 0; i < MAX_RTSP_FEEDBACK_OUTPUTS; ++i) {
        impl = g_rtsp_feedback_outputs[i];
        if (!impl || !impl->config.feedback_holder || !impl->config.feedback_holder->callback) {
            continue;
        }
        if (!rtsp_stream_path_matches(report->stream_path, impl->config.session_name)) {
            continue;
        }
        memset(&feedback, 0, sizeof(feedback));
        feedback.output_type = MEDIA_OUTPUT_TYPE_RTSP;
        feedback.output_name = impl->config.name;
        feedback.session_name = impl->config.session_name;
        feedback.client_ip = report->client_ip;
        feedback.is_audio = report->is_audio;
        feedback.fraction_lost = report->fraction_lost;
        feedback.cumulative_lost = report->cumulative_lost;
        feedback.jitter = report->jitter;
        feedback.rtt_ms = report->rtt_ms;
        feedback.rr_count = report->rr_count;
        impl->config.feedback_holder->callback(&feedback, impl->config.feedback_holder->userdata);
    }
    pthread_mutex_unlock(&g_rtsp_feedback_lock);
}

/* 发送一帧编码音频到 RTSP server，并保留媒体 PTS；返回 MEDIA_OK 或统一错误码。 */
static int rtsp_output_send_audio_packet(RtspOutputImpl *impl, const MediaPacket *packet) {
    RtspMediaFrame frame;
    if (packet->codec != MEDIA_CODEC_G711A && packet->codec != MEDIA_CODEC_AAC) {
        if (!impl->unsupported_audio_warned) {
            LOG_WARN("rtsp_output_send_audio_packet skip unsupported audio codec=%d, only G711A/PCMA and AAC are supported",
                     packet->codec);
            impl->unsupported_audio_warned = 1;
        }
        return MEDIA_OK;
    }

    frame.data = (uint8_t *)packet->buffer->data;
    frame.data_len = (int)packet->buffer->size;
    frame.pts_us = packet->pts_us; /* 这个pts_us是DBUF的时间，rtp_ts = pts_us * 90000ULL / 1000000ULL; */
    if (rtspStreamSendAudioFrame(impl->stream, &frame) < 0) {
        LOG_ERROR("rtsp_output_send_audio_packet failed: rtspStreamSendAudioFrame size=%zu frame=%" PRIu64,
                  packet->buffer->size,
                  packet->frame_id);
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

/**
 * @brief 将 IpCam 的音频编码配置转换为 RTSP 流的轨道参数。
 * @param config IpCam 的 RTSP 输出配置。
 * @param audio 待注册的音频轨道，调用前由 RTSP_STREAM_CONFIG_INIT 初始化。
 */
static void rtsp_output_configure_audio(const MediaOutputRtspConfig *config, RtspAudioTrackConfig *audio) {
    MediaCodecType codec = config->audio_codec;
    if (codec == MEDIA_CODEC_NONE) {
        return;
    }

    if (codec == MEDIA_CODEC_AAC) {
        audio->codec = AUDIO_AAC;
        /* IpCam 保存 MPEG-4 Audio Object Type，RTSP 库接收从零编号的 AAC profile。 */
        audio->profile = config->aac_object_type > 0 ? config->aac_object_type - 1 : 1;
    } else if (codec == MEDIA_CODEC_G711A) {
        audio->codec = AUDIO_PCMA;
    } else {
        LOG_WARN("rtsp_output_start skip unsupported declared audio codec=%d session=%s",
                 codec,
                 config->session_name ? config->session_name : "unknown");
        return;
    }

    audio->sample_rate = config->audio_sample_rate > 0 ? config->audio_sample_rate : 8000;
    audio->channels = config->audio_channels > 0 ? config->audio_channels : 1;
}

static void rtsp_output_report_first_keyframe_after_idr(RtspOutputImpl *impl, const MediaPacket *packet) {
    uint64_t now;
    uint64_t detect_ts;
    uint64_t idr_req_ts;
    uint64_t detect_to_idr_req;
    uint64_t idr_req_to_send;
    uint64_t detect_to_send;

    if (!packet->is_key_frame || !atomic_exchange(&impl->awaiting_first_keyframe_after_external_idr, 0)) {
        return;
    }

    now = now_us();
    detect_ts = atomic_load(&impl->idr_play_ts_us);
    idr_req_ts = atomic_load(&impl->external_idr_request_ts_us);
    detect_to_idr_req = (detect_ts > 0 && now >= detect_ts) ? (now - detect_ts) : 0;
    idr_req_to_send = (idr_req_ts > 0 && now >= idr_req_ts) ? (now - idr_req_ts) : 0;
    detect_to_send = (detect_ts > 0 && now >= detect_ts) ? (now - detect_ts) : 0;
    printf("[E2E] event=first_keyframe_sent_after_new_client session=%s frame_id=%" PRIu64
           " detect_to_idr_req_us=%" PRIu64 " idr_req_to_send_us=%" PRIu64 " detect_to_send_us=%" PRIu64 "\n",
           impl->config.session_name ? impl->config.session_name : "unknown",
           packet->frame_id,
           detect_to_idr_req,
           idr_req_to_send,
           detect_to_send);
}

/**
 * @brief 按 RFC 7798 生成参数集的 SDP 文本。
 * @param impl RTSP 输出实例，保存原参数集和 SDP。
 * @param data 借用的 Annex-B 参数集或完整 IDR。
 * @param size 输入字节数。
 * @return 已更新或内容相同为 0，解析、编码或发布失败为 -1。
 */
static int rtsp_output_update_hevc_fmtp(RtspOutputImpl *impl, const uint8_t *data, size_t size)
{
    /* 先处理副本，格式错误或 RTSP 拒绝更新时保留原有信令。 */
    MediaHevcConfig current = impl->hevc;
    size_t offset = 0;
    MediaHevcNal nal;
    int result, changed = 0;
    while ((result = media_hevc_next_nal(data, size, &offset, &nal)) > 0) {
        result = media_hevc_update_config(&current, &nal);
        if (result < 0)
            return -1;
        changed |= result;
    }
    if (result < 0)
        return -1;
    if (!media_hevc_config_ready(&current)) {
        LOG_ERROR("RTSP HEVC SDP missing required parameter sets size=%zu", size);
        return -1;
    }
    if (!changed)
        return 0;

    static const char *const names[] = {"sprop-vps=", ";sprop-sps=", ";sprop-pps="};
    char fmtp[RTSP_VIDEO_FMTP_CAPACITY];
    size_t index = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const MediaHevcParameterSet *set = &current.sets[i];
        size_t name_length = strlen(names[i]);
        size_t encoded_length = 4 * ((set->size + 2) / 3);
        if (name_length + encoded_length >= sizeof(fmtp) - index) {
            LOG_ERROR("RTSP HEVC fmtp exceeds capacity parameter_set=%u bytes=%zu", i, encoded_length);
            return -1;
        }
        memcpy(fmtp + index, names[i], name_length);
        index += name_length;
        if (EVP_EncodeBlock((uint8_t *)fmtp + index, set->data, (int)set->size) != (int)encoded_length) {
            LOG_ERROR("RTSP HEVC Base64 encoding failed parameter_set=%u bytes=%zu", i, set->size);
            return -1;
        }
        index += encoded_length;
    }
    if (impl->stream && rtspStreamSetVideoFmtp(impl->stream, fmtp) != 0)
        return -1;
    memcpy(impl->hevc_fmtp, fmtp, index + 1);
    impl->hevc = current;
    return 0;
}

/**
 * @brief 将完整访问单元交给 RTSP 库，由注册的编码决定 RTP 分包。
 * @param impl 已注册的 RTSP 输出。
 * @param packet 借用的视频包。
 * @return 成功或跳过其他编码为 MEDIA_OK，提交失败为 MEDIA_ERR。
 */
static int rtsp_output_send_video_packet(RtspOutputImpl *impl, const MediaPacket *packet) {
    RtspMediaFrame frame;
    int ret = MEDIA_OK;

    if (packet->codec != impl->config.video_codec) {
        return MEDIA_OK;
    }
    /* RTSP 接口用 int 表示长度，先检查再转换，避免超大包被截断。 */
    if (packet->buffer->size > INT_MAX) {
        LOG_ERROR("RTSP video frame too large session=%s frame=%" PRIu64 " bytes=%zu",
                  impl->config.session_name, packet->frame_id, packet->buffer->size);
        return MEDIA_ERR;
    }
    if (packet->codec == MEDIA_CODEC_H265 && packet->is_key_frame &&
        rtsp_output_update_hevc_fmtp(impl, packet->buffer->data, packet->buffer->size) != 0) {
        LOG_ERROR("RTSP HEVC parameter set update failed session=%s", impl->config.session_name);
        return MEDIA_ERR;
    }

    rtsp_output_report_first_keyframe_after_idr(impl, packet);
    /*
     * 这里不要拆 Annex-B。rtsp-server 需要完整 access unit，
     * 这样同一帧里的 SPS/PPS/slice 才能共用一个 RTP timestamp 和一个 marker。
     */
    frame.data = (uint8_t *)packet->buffer->data;
    frame.data_len = (int)packet->buffer->size;
    frame.pts_us = packet->pts_us;
    /* 播放回调请求 IDR；服务只让新 HEVC 观看者等待，已有观看者继续接收。 */
    ret = packet->codec == MEDIA_CODEC_H265 ?
          rtspStreamSendVideoAccessUnit(impl->stream, &frame, packet->is_key_frame) :
          rtspStreamSendVideoFrame(impl->stream, &frame);
    if (ret < 0) {
        LOG_ERROR("RTSP video submission failed session=%s frame=%" PRIu64 " codec=%d ret=%d",
                  impl->config.session_name, packet->frame_id, packet->codec, ret);
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

/* 校验新 output 的 server 参数是否与共享 server 一致。 */
static int shared_rtsp_config_compatible(const MediaOutputRtspConfig *cfg) {
    if (!cfg) {
        return 0;
    }
    if (g_rtsp_shared_server.auth_enable != cfg->auth_enable) {
        return 0;
    }
    if (g_rtsp_shared_server.server_port != cfg->server_port) {
        return 0;
    }
    if (!string_equals(g_rtsp_shared_server.server_ip, cfg->server_ip)) {
        return 0;
    }
    if (!string_equals(g_rtsp_shared_server.user, cfg->user)) {
        return 0;
    }
    if (!string_equals(g_rtsp_shared_server.password, cfg->password)) {
        return 0;
    }
    return 1;
}

/**
 * @description: 管理“共享 RTSP 服务器进程内实例”
 * 第一次调用：启动 RTSP 模块，等待库确认 ip:port 已监听
 * 后续调用：不重复启动，只增加引用计数
 * 并检查新 output 的 server 参数是否和已启动的一致（端口/鉴权等）
 * 确保 main/sub 共用同一个 8554 服务端
 * @param {MediaOutputRtspConfig} *cfg
 * @return {*}
 */

/* 获取共享 RTSP server 引用；返回 MEDIA_OK 或统一错误码。 */
static int shared_rtsp_server_acquire(const MediaOutputRtspConfig *cfg) {
    int ret = 0;
    RtspServerConfig server_config = RTSP_SERVER_CONFIG_INIT;
    pthread_mutex_lock(&g_rtsp_shared_lock);

    if (g_rtsp_shared_ref_count == 0) {
        memset(&g_rtsp_shared_server, 0, sizeof(g_rtsp_shared_server));
        g_rtsp_shared_server.auth_enable = cfg->auth_enable;
        g_rtsp_shared_server.server_port = cfg->server_port;
        copy_string_field(g_rtsp_shared_server.server_ip, sizeof(g_rtsp_shared_server.server_ip), cfg->server_ip);
        copy_string_field(g_rtsp_shared_server.user, sizeof(g_rtsp_shared_server.user), cfg->user);
        copy_string_field(g_rtsp_shared_server.password, sizeof(g_rtsp_shared_server.password), cfg->password);
        /* 初始化rtspServer */
        if (rtspModuleInit() < 0) {
            LOG_ERROR("shared_rtsp_server_acquire failed: rtspModuleInit ip=%s port=%d",
                      cfg->server_ip ? cfg->server_ip : "unknown",
                      cfg->server_port);
            pthread_mutex_unlock(&g_rtsp_shared_lock);
            return MEDIA_ERR;
        }
        rtspSetRtcpReportCallback(rtsp_output_handle_rtcp_report, NULL);
        g_rtsp_shared_server.module_ready = 1;
        g_rtsp_shared_server.in_use = 1;
        /* 初始化宏负责结构体大小及预留字段；库托管服务线程并确认监听成功。 */
        server_config.server_ip = cfg->server_ip;
        server_config.server_port = cfg->server_port;
        server_config.auth_enable = cfg->auth_enable;
        server_config.user = cfg->user;
        server_config.password = cfg->password;
        ret = rtspStartServerAsync(&server_config);
        if (ret != 0) {
            LOG_ERROR("shared_rtsp_server_acquire failed: listen/start ret=%d ip=%s port=%d",
                      ret,
                      cfg->server_ip ? cfg->server_ip : "unknown",
                      cfg->server_port);
            rtspModuleDel();
            memset(&g_rtsp_shared_server, 0, sizeof(g_rtsp_shared_server));
            pthread_mutex_unlock(&g_rtsp_shared_lock);
            return MEDIA_ERR;
        }
    } else if (!shared_rtsp_config_compatible(cfg)) {
        LOG_ERROR("RTSP shared server config conflict: expect %s:%d auth=%d user=%s",
                  g_rtsp_shared_server.server_ip,
                  g_rtsp_shared_server.server_port,
                  g_rtsp_shared_server.auth_enable,
                  g_rtsp_shared_server.user);
        pthread_mutex_unlock(&g_rtsp_shared_lock);
        return MEDIA_ERR_INVALID_CONFIG;
    }

    g_rtsp_shared_ref_count++;
    pthread_mutex_unlock(&g_rtsp_shared_lock);
    return MEDIA_OK;
}

/* 释放共享 RTSP server：最后一个引用释放时才停止并反初始化。 */
static void shared_rtsp_server_release(void) {
    pthread_mutex_lock(&g_rtsp_shared_lock);

    if (g_rtsp_shared_ref_count <= 0) {
        pthread_mutex_unlock(&g_rtsp_shared_lock);
        return;
    }

    g_rtsp_shared_ref_count--;
    if (g_rtsp_shared_ref_count == 0) {
        /* 返回时库内部线程和回调均已结束，之后才能释放模块资源。 */
        rtspStopServer();
        if (g_rtsp_shared_server.module_ready) {
            rtspSetRtcpReportCallback(NULL, NULL);
            rtspModuleDel();
        }
        memset(&g_rtsp_shared_server, 0, sizeof(g_rtsp_shared_server));
    }

    pthread_mutex_unlock(&g_rtsp_shared_lock);
}

/**
 * @brief 启用共享 RTSP 服务并注册当前输出的媒体流。
 * @param output 待启动的 RTSP 输出对象。
 * @return 成功返回 MEDIA_OK，参数无效或启动、注册失败时返回对应错误码。
 */
static int rtsp_output_start(MediaOutput *output) {
    RtspOutputImpl *impl = (RtspOutputImpl *)output->impl;
    if (!impl) {
        LOG_ERROR("rtsp_output_start failed: impl is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }

    if (shared_rtsp_server_acquire(&impl->config) != MEDIA_OK) {
        LOG_ERROR("rtsp_output_start failed: acquire shared server ip=%s port=%d session=%s",
                  impl->config.server_ip ? impl->config.server_ip : "unknown",
                  impl->config.server_port,
                  impl->config.session_name ? impl->config.session_name : "unknown");
        return MEDIA_ERR;
    }
    impl->shared_server_acquired = 1;

    RtspStreamConfig stream_config = RTSP_STREAM_CONFIG_INIT;
    stream_config.stream_path = impl->config.session_name;
    stream_config.video_codec = impl->config.video_codec == MEDIA_CODEC_H265 ? VIDEO_H265 : VIDEO_H264;
    stream_config.video_fmtp = impl->config.video_codec == MEDIA_CODEC_H265 ? impl->hevc_fmtp : NULL;
    stream_config.on_play = rtsp_output_on_play;
    stream_config.userdata = impl;
    rtsp_output_configure_audio(&impl->config, &stream_config.audio);

    /* 注册成功后客户端即可开始播放，先初始化回调使用的 IDR 请求状态。 */
    atomic_store(&impl->pending_play_ts_plus_one, 0);
    atomic_store(&impl->awaiting_first_keyframe_after_external_idr, 0);
    atomic_store(&impl->idr_play_ts_us, 0);
    atomic_store(&impl->external_idr_request_ts_us, 0);
    impl->stream = rtspRegisterStream(&stream_config);
    if (!impl->stream) {
        LOG_ERROR("rtsp_output_start failed: register RTSP stream session=%s",
                  impl->config.session_name ? impl->config.session_name : "unknown");
        shared_rtsp_server_release();
        impl->shared_server_acquired = 0;
        return MEDIA_ERR;
    }
    rtsp_output_register_feedback_target(impl);

    printf("[INFO] RTSP output ready: rtsp://%s:%d/%s\n",
           impl->config.server_ip,
           impl->config.server_port,
           impl->config.session_name);
    return MEDIA_OK;
}

/*
 * RTSP 的 protocol_ready 状态：当前媒体流已注册，
 * send_packet 可以把媒体交给服务器分发。该状态不表示已有 RTSP 客户端连接，
 * 实际客户端数量和播放状态由 RTSP Server 内部维护。
 */
static int rtsp_output_connect(MediaOutput *output) {
    RtspOutputImpl *impl = (RtspOutputImpl *)output->impl;
    if (!impl || !impl->stream) {
        LOG_ERROR("rtsp_output_connect failed: stream is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return MEDIA_OK;
}

/* output 发送：视频发送 H264，音频发送 G711A/PCMA；返回 MEDIA_OK 或统一错误码。 */
static int rtsp_output_send_packet(MediaOutput *output, const MediaPacket *packet) {
    RtspOutputImpl *impl = (RtspOutputImpl *)output->impl;

    if (!impl || !impl->stream || !packet || !packet->buffer) {
        LOG_ERROR("rtsp_output_send_packet failed: invalid args session_ready=%d packet=%p buffer=%p",
                  (impl && impl->stream) ? 1 : 0,
                  (void *)packet,
                  (void *)(packet ? packet->buffer : NULL));
        return MEDIA_ERR_INVALID_PARAM;
    }

    if (packet->frame_type == MEDIA_FRAME_TYPE_AUDIO) {
        return rtsp_output_send_audio_packet(impl, packet);
    }
    if (packet->frame_type == MEDIA_FRAME_TYPE_VIDEO) {
        return rtsp_output_send_video_packet(impl, packet);
    }
    return MEDIA_OK;
}

/** @brief 设置当前 RTSP 媒体流的视频 RTP 包级 pacer。 */
static int rtsp_output_set_video_pacer(MediaOutput *output, MediaOutputPacerMode mode, int pacing_rate_bps) {
    RtspOutputImpl *impl = NULL;
    RtspVideoPacerMode rtsp_mode = RTSP_VIDEO_PACER_DISABLED;
    int enabled = 0;

    if (!output) {
        LOG_ERROR("output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }

    switch (mode) {
    case MEDIA_OUTPUT_PACER_DISABLED:
        enabled = 0;
        rtsp_mode = RTSP_VIDEO_PACER_DISABLED;
        break;
    case MEDIA_OUTPUT_PACER_ENABLED:
        enabled = 1;
        rtsp_mode = RTSP_VIDEO_PACER_ENABLED;
        break;
    default:
        LOG_ERROR("invalid mode=%d", mode);
        return MEDIA_ERR_INVALID_PARAM;
    }

    if (enabled && pacing_rate_bps <= 0) {
        LOG_ERROR("enabled=%d invalid rate=%d",
                  enabled,
                  pacing_rate_bps);
        return MEDIA_ERR_INVALID_PARAM;
    }

    impl = (RtspOutputImpl *)output->impl;
    if (!impl || !impl->stream) {
        /*
         * 媒体流未注册时不能缓存为已应用；返回失败让通用层保留旧值，
         * 后续 output start 后 ipcam 主循环会继续下发当前 pacing 目标。
         */
        LOG_ERROR("stream is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    if (rtspStreamSetVideoPacer(impl->stream, rtsp_mode, pacing_rate_bps) != 0) {
        LOG_ERROR("session=%s enabled=%d rate=%d",
                  impl->config.session_name ? impl->config.session_name : "unknown",
                  enabled,
                  pacing_rate_bps);
        return MEDIA_ERR;
    }
    LOG_WARN("[RTSP_PACER] session=%s enabled=%d video_pacing_rate_bps=%d",
             impl->config.session_name ? impl->config.session_name : "unknown",
             enabled,
             pacing_rate_bps);
    return MEDIA_OK;
}

/** @brief 查询当前 RTSP 媒体流的视频 RTP pacer 调试统计。 */
static int rtsp_output_get_video_pacer_stats(MediaOutput *output, MediaOutputPacerStats *stats) {
    RtspOutputImpl *impl = NULL;
    RtspVideoPacerStats rtsp_stats = {0};
    int i = 0;

    if (!output || !stats) {
        LOG_ERROR("rtsp_output_get_video_pacer_stats failed: output=%p stats=%p",
                  (void *)output,
                  (void *)stats);
        return MEDIA_ERR_INVALID_PARAM;
    }

    memset(stats, 0, sizeof(*stats));
    impl = (RtspOutputImpl *)output->impl;
    if (!impl || !impl->stream) {
        LOG_ERROR("rtsp_output_get_video_pacer_stats failed: stream is NULL");
        return MEDIA_ERR_NOT_READY;
    }

    if (rtspStreamGetVideoPacerStats(impl->stream, &rtsp_stats) != 0) {
        LOG_ERROR("rtsp_output_get_video_pacer_stats failed: session=%s",
                  impl->config.session_name ? impl->config.session_name : "unknown");
        return MEDIA_ERR;
    }

    stats->mode = rtsp_stats.mode == RTSP_VIDEO_PACER_ENABLED ?
                  MEDIA_OUTPUT_PACER_ENABLED :
                  MEDIA_OUTPUT_PACER_DISABLED;
    stats->pacing_rate_bps = rtsp_stats.pacing_rate_bps;
    stats->total_client_count = rtsp_stats.total_client_count;
    stats->reported_client_count = rtsp_stats.reported_client_count;
    for (i = 0; i < rtsp_stats.reported_client_count &&
                i < MEDIA_OUTPUT_PACER_STATS_MAX_CLIENTS &&
                i < RTSP_VIDEO_PACER_STATS_MAX_CLIENTS; ++i) {
        stats->clients[i].in_use = rtsp_stats.clients[i].in_use;
        snprintf(stats->clients[i].client_ip,
                 sizeof(stats->clients[i].client_ip),
                 "%s",
                 rtsp_stats.clients[i].client_ip);
        stats->clients[i].client_rtp_port = rtsp_stats.clients[i].client_rtp_port;
        stats->clients[i].transport = rtsp_stats.clients[i].transport;
        stats->clients[i].rate_bps = rtsp_stats.clients[i].rate_bps;
        stats->clients[i].packet_count = rtsp_stats.clients[i].packet_count;
        stats->clients[i].byte_count = rtsp_stats.clients[i].byte_count;
        stats->clients[i].sleep_count = rtsp_stats.clients[i].sleep_count;
        stats->clients[i].total_sleep_us = rtsp_stats.clients[i].total_sleep_us;
        stats->clients[i].last_packet_bytes = rtsp_stats.clients[i].last_packet_bytes;
        stats->clients[i].last_sleep_us = rtsp_stats.clients[i].last_sleep_us;
        stats->clients[i].last_interval_us = rtsp_stats.clients[i].last_interval_us;
        stats->clients[i].last_window_bps = rtsp_stats.clients[i].last_window_bps;
        stats->clients[i].max_window_bps = rtsp_stats.clients[i].max_window_bps;
        stats->clients[i].current_window_bps = rtsp_stats.clients[i].current_window_bps;
        stats->clients[i].last_window_bytes = rtsp_stats.clients[i].last_window_bytes;
        stats->clients[i].last_window_packets = rtsp_stats.clients[i].last_window_packets;
        stats->clients[i].last_window_elapsed_us = rtsp_stats.clients[i].last_window_elapsed_us;
        stats->clients[i].max_window_bytes = rtsp_stats.clients[i].max_window_bytes;
        stats->clients[i].max_window_packets = rtsp_stats.clients[i].max_window_packets;
        stats->clients[i].max_window_elapsed_us = rtsp_stats.clients[i].max_window_elapsed_us;
        stats->clients[i].reset_count = rtsp_stats.clients[i].reset_count;
        stats->clients[i].last_reset_reason = rtsp_stats.clients[i].last_reset_reason;
        stats->clients[i].last_reset_lag_us = rtsp_stats.clients[i].last_reset_lag_us;
        stats->clients[i].last_reset_now_us = rtsp_stats.clients[i].last_reset_now_us;
        stats->clients[i].last_reset_next_send_ts_us = rtsp_stats.clients[i].last_reset_next_send_ts_us;
        stats->clients[i].last_reset_window_bytes = rtsp_stats.clients[i].last_reset_window_bytes;
        stats->clients[i].last_reset_window_packets = rtsp_stats.clients[i].last_reset_window_packets;
    }
    return MEDIA_OK;
}

/* 当前实现无需主动断链，保留该钩子用于接口一致性。 */
static void rtsp_output_disconnect(MediaOutput *output) {
    (void)output;
}

/** @brief 删除当前流并等待其播放回调结束，再释放共享服务引用。 */
static void rtsp_output_stop(MediaOutput *output) {
    RtspOutputImpl *impl = (RtspOutputImpl *)output->impl;
    if (!impl) {
        return;
    }
    if (impl->stream) {
        rtsp_output_unregister_feedback_target(impl);
        rtspUnregisterStream(impl->stream);
        impl->stream = NULL;
    }
    if (impl->shared_server_acquired) {
        shared_rtsp_server_release();
        impl->shared_server_acquired = 0;
    }
}

/* 查询 RTSP 后端当前能够写入 RTP/SDP 音频 track 的编码集合。 */
static int rtsp_output_get_audio_capabilities(const MediaOutput *output,
                                              MediaOutputAudioCapabilities *capabilities) {
    (void)output;

    if (!capabilities) {
        LOG_ERROR("rtsp_output_get_audio_capabilities failed: capabilities is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    capabilities->codec_mask = MEDIA_OUTPUT_AUDIO_CODEC_MASK(MEDIA_CODEC_AAC) |
                               MEDIA_OUTPUT_AUDIO_CODEC_MASK(MEDIA_CODEC_G711A);
    capabilities->count = 2;
    capabilities->entries[0].codec = MEDIA_CODEC_AAC;
    capabilities->entries[0].sample_rate = 0;
    capabilities->entries[0].min_channels = 1;
    capabilities->entries[0].max_channels = 2;
    capabilities->entries[1].codec = MEDIA_CODEC_G711A;
    capabilities->entries[1].sample_rate = 8000;
    capabilities->entries[1].min_channels = 1;
    capabilities->entries[1].max_channels = 1;
    return MEDIA_OK;
}

/**
 * @brief 查询 RTSP 是否需要继续编码音频。
 * @details AAC 在没有已进入 PLAY 的客户端时可以暂停。客户端数按流统计，
 *          有播放会话时提前保留音频供给。其他编码维持原有行为。
 */
static int rtsp_output_needs_audio(const MediaOutput *output) {
    const RtspOutputImpl *impl = (const RtspOutputImpl *)output->impl;

    if (!impl)
        return 0;
    if (impl->config.audio_codec != MEDIA_CODEC_AAC)
        return 1;

    /* 查询失败时保守地继续供给音频，只有确认人数为 0 才暂停。 */
    return impl->stream && rtspStreamGetClientCount(impl->stream) != 0;
}

/* 构建并初始化一个 RTSP output；返回 MEDIA_OK 或统一错误码。 */
int media_output_setup_rtsp(MediaOutput *output, const MediaOutputRtspConfig *config) {
    static const MediaOutputVTable vtable = {
        rtsp_output_start,
        rtsp_output_connect,
        rtsp_output_send_packet,
        rtsp_output_disconnect,
        rtsp_output_stop,
        rtsp_output_set_video_pacer,
        rtsp_output_get_video_pacer_stats,
        rtsp_output_get_audio_capabilities,
        rtsp_output_needs_audio
    };
    MediaOutputChannelConfig output_config;
    RtspOutputImpl *impl;

    if (!output) {
        LOG_ERROR("media_output_setup_rtsp failed: output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }

    impl = (RtspOutputImpl *)calloc(1, sizeof(*impl));
    if (!impl) {
        LOG_ERROR("media_output_setup_rtsp failed: impl alloc");
        return MEDIA_ERR_NO_MEMORY;
    }

    if (config) {
        impl->config = *config;
    }
    if (impl->config.video_codec == MEDIA_CODEC_NONE)
        impl->config.video_codec = MEDIA_CODEC_H264;
    if (impl->config.video_codec == MEDIA_CODEC_H265 &&
        (!impl->config.hevc_header_size ||
         rtsp_output_update_hevc_fmtp(impl, impl->config.hevc_header, impl->config.hevc_header_size) != 0)) {
        LOG_ERROR("RTSP HEVC setup requires valid VPS/SPS/PPS for DESCRIBE");
        free(impl);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    /* 参数集已经复制到 impl。初始化调用方可以释放原始 Annex-B 缓冲。 */
    impl->config.hevc_header = NULL;
    impl->config.hevc_header_size = 0;
    if (!impl->config.name) {
        impl->config.name = DEFAULT_RTSP_OUTPUT_NAME;
    }
    if (!impl->config.session_name) {
        impl->config.session_name = DEFAULT_RTSP_STREAM_PATH;
    }
    if (!impl->config.server_ip) {
        impl->config.server_ip = DEFAULT_RTSP_IP;
    }
    if (impl->config.server_port <= 0) {
        impl->config.server_port = DEFAULT_RTSP_PORT;
    }
    if (!impl->config.user) {
        impl->config.user = DEFAULT_RTSP_USER;
    }
    if (!impl->config.password) {
        impl->config.password = DEFAULT_RTSP_PASSWORD;
    }
    memset(&output_config, 0, sizeof(output_config));
    output_config.name = impl->config.name;
    output_config.queue_capacity = (impl->config.queue_capacity > 0) ? impl->config.queue_capacity : 32;
    output_config.reconnect_interval_ms = 1000;
    output_config.drop_until_keyframe_after_reconnect = 0;
    output_config.feedback_holder = impl->config.feedback_holder;

    if (media_output_init(output, &output_config, &vtable, impl) != MEDIA_OK) {
        LOG_ERROR("media_output_setup_rtsp failed: media_output_init name=%s session=%s",
                  impl->config.name ? impl->config.name : "unknown",
                  impl->config.session_name ? impl->config.session_name : "unknown");
        free(impl);
        return MEDIA_ERR;
    }
    output->type = MEDIA_OUTPUT_TYPE_RTSP;
    return MEDIA_OK;
}

/** @brief 由媒体管线消费一次播放通知，并开始记录本次 IDR 的时延。 */
int media_output_rtsp_consume_external_idr_request(MediaOutput *output) {
    RtspOutputImpl *impl;
    uint64_t now;
    uint64_t detect_ts;
    if (!output) {
        return 0;
    }
    impl = (RtspOutputImpl *)output->impl;
    if (!impl || !impl->stream) {
        return 0;
    }
    /* 原子取出通知时间，消费期间到达的下一次通知会留给后续调用。 */
    uint64_t pending = atomic_exchange(&impl->pending_play_ts_plus_one, 0);
    if (pending == 0) {
        return 0;
    }
    now = now_us();
    detect_ts = pending - 1;
    atomic_store(&impl->idr_play_ts_us, detect_ts);
    atomic_store(&impl->external_idr_request_ts_us, now);
    atomic_store(&impl->awaiting_first_keyframe_after_external_idr, 1);
    printf("[E2E] event=external_idr_requested session=%s detect_to_idr_req_us=%" PRIu64 " ts_us=%" PRIu64 "\n",
           impl->config.session_name ? impl->config.session_name : "unknown",
           (detect_ts > 0 && now >= detect_ts) ? (now - detect_ts) : 0,
           now);
    return 1;
}
