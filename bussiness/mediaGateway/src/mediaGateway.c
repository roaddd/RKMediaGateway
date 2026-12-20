/**
 * @file mediaGateway.c
 * @brief MediaGateway 配置、模块生命周期和主循环调度实现。
 *
 * 主循环负责运行期策略评估和异步控制事务协调，不再搬运音视频帧，也不直接执行
 * V4L2 或 MPP 运行期控制调用。硬件控制命令由资源所属 worker 串行执行。
 */

#include "mediaGateway.h"
#include "mediaGatewayClock.h"
#include "mediaGatewayCapabilityAdapter.h"
#include "mediaGatewayMetrics.h"
#include "mediaGatewayPipeline.h"
#include "mediaGatewayPolicy.h"
#include "mediaGatewayProcess.h"
#include "mediaGatewayStats.h"
#include "mediaGatewayConfig.h"
#include "mediaGatewayDebug.h"
#include "videoFrameRate.h"

#include "audioFrameSource.h"
#include "mediaControlMessage.h"
#include "mediaFrameSource.h"

#include "commonDef.h"

#include "logger.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define MEDIA_GATEWAY_CAPTURE_STATS_REFRESH_INTERVAL_US 100000ULL
#define MEDIA_GATEWAY_CAPTURE_FPS_CHECK_INTERVAL_US 5000000ULL
#define MEDIA_GATEWAY_CAPTURE_FPS_SWITCH_GRACE_US 3000000ULL
#define MEDIA_GATEWAY_CAPTURE_FPS_MIN_RATIO 0.80
#define MEDIA_GATEWAY_CAPTURE_FPS_MAX_RATIO 1.20
#define MEDIA_GATEWAY_CAPTURE_FPS_MISMATCH_CONFIRM_WINDOWS 3U
#define MEDIA_GATEWAY_CAPTURE_FPS_WARNING_REPEAT_WINDOWS 6U
#define MEDIA_GATEWAY_NETWORK_CONTROL_POLL_MS 1 /* 保留已开启网络策略时的连续命中判定节奏。 */

typedef enum {
    MEDIA_GATEWAY_FPS_TRANSITION_IDLE = 0,
    MEDIA_GATEWAY_FPS_TRANSITION_SENSOR_PENDING,
    MEDIA_GATEWAY_FPS_TRANSITION_ENCODERS_PENDING
} MediaGatewayVideoControlTransitionPhase;

typedef struct {
    MediaGatewayVideoControlTransitionPhase phase; /* 当前异步视频控制阶段。 */
    uint64_t next_request_id;             /* 下一个事务请求编号。 */
    uint64_t request_id;                  /* 当前事务请求编号。 */
    uint64_t retry_after_ts_us;           /* 失败后允许再次投递的时间。 */
    int target_fps;                       /* 当前事务目标帧率。 */
    uint32_t encoder_pending_mask;        /* 等待结果的编码器集合。 */
    uint32_t encoder_success_mask;        /* 已成功编码器集合。 */
    uint32_t encoder_failed_mask;         /* 待重试编码器集合。 */
    int rejected_target_fps;              /* 最近被能力准入拒绝的目标帧率；0 表示无拒绝记录。 */
    MediaVideoCapabilityCode rejection_code; /* 最近一次能力拒绝原因，用于目标变化诊断。 */
} MediaGatewayVideoControlTransition;

/** @description: 运行期Sensor目标帧率与实际采集帧率检查器的私有状态。 */
typedef struct {
    uint64_t baseline_ts_us;       /* 当前统计窗口起点。 */
    uint64_t baseline_frames;      /* 窗口起点的主采集源累计帧数。 */
    uint32_t consecutive_mismatch; /* 连续不一致窗口数。 */
    int expected_fps;              /* 当前采样基线对应的已提交Sensor目标帧率。 */
    int baseline_valid;            /* 是否已有可用于计算增量的窗口起点。 */
    int warning_active;            /* 是否已经输出过持续不一致告警。 */
    int suspended;                 /* 切换事务或收敛期内是否已发布暂停状态。 */
} MediaGatewayCaptureFpsMonitor;

typedef struct {
    MediaGatewayPipeline pipeline;                               /* 运行期音视频编码流水线。 */
    /* todo:下面三个成员变量可以合并成数组 */
    MediaFrameSource frame_sources[MEDIA_GATEWAY_MAX_CAPTURE_SOURCES]; /* 视频帧源线程对象。 */
    int frame_source_inited[MEDIA_GATEWAY_MAX_CAPTURE_SOURCES];  /* 对应视频帧源是否已初始化。 */
    int frame_source_started[MEDIA_GATEWAY_MAX_CAPTURE_SOURCES]; /* 对应视频帧源线程是否已启动。 */
    AudioFrameSource audio_source;                               /* 音频帧源线程对象。 */
    int audio_source_inited;                                     /* 音频帧源是否已初始化。 */
    ThreadMessageQueue result_queue;                              /* 所有 worker 共用的执行结果队列。 */
    int result_queue_inited;                                      /* 结果队列是否初始化成功。 */
    MediaGatewayVideoControlTransition video_control_transition;      /* 运行期视频控制异步事务。 */
    uint64_t last_capture_stats_refresh_us;                       /* 上次缓存采集统计快照的时间。 */
    MediaGatewayCaptureFpsMonitor capture_fps_monitor;             /* Sensor目标帧率与实际采集帧率检查器。 */
} MediaGatewayRunResources;

/**
 * @description: 将 WebRTC 输出层的临时入站音频视图同步复制到 AudioTalkbackModule。
 *
 * 回调运行在 WebRTC 接收线程，禁止在这里解码或写 ALSA；submit 只完成参数校验、
 * 负载复制和有序缓冲插入，真正的媒体处理由模块自己的 worker 串行完成。
 */
static void media_gateway_on_incoming_audio(
    const MediaOutputIncomingAudioPacket *packet,
    void *user_data)
{
    AudioTalkbackPacket talkback_packet = {0};
    MediaResult result = MEDIA_OK;

    (void)user_data;
    if (!packet)
    {
        LOG_ERROR("incoming audio callback failed: packet is NULL");
        return;
    }
    talkback_packet.session_id = packet->session_id;
    talkback_packet.codec = packet->codec;
    talkback_packet.payload_type = packet->payload_type;
    talkback_packet.ssrc = packet->ssrc;
    talkback_packet.sequence_number = packet->sequence_number;
    talkback_packet.rtp_timestamp = packet->rtp_timestamp;
    talkback_packet.arrival_time_us = packet->arrival_time_us;
    talkback_packet.payload = packet->payload;
    talkback_packet.payload_size = packet->payload_size;
    result = audio_talkback_submit(&talkback_packet);
    if (result != MEDIA_OK && result != MEDIA_ERR_BUSY && result != MEDIA_ERR_FULL)
    {
        LOG_ERROR("incoming audio submit failed: session_id=%s ssrc=%u seq=%u result=%d",
                  packet->session_id ? packet->session_id : "(null)",
                  packet->ssrc,
                  packet->sequence_number,
                  result);
    }
}

/**
 * @brief 比较两个编码运行参数是否完全一致。
 * 统一控制器在投递编码参数前用该函数去重，避免重复下发相同运行参数。
 */
static int video_encode_params_equal(const MediaVideoEncodeParams *a,
                               const MediaVideoEncodeParams *b)
{
    if (!a || !b)
        return 0;
    return a->fps == b->fps &&
           a->bitrate == b->bitrate &&
           a->gop == b->gop &&
           a->rc_mode == b->rc_mode &&
           a->qp_init == b->qp_init &&
           a->qp_min == b->qp_min &&
           a->qp_max == b->qp_max &&
           a->qp_min_i == b->qp_min_i &&
           a->qp_max_i == b->qp_max_i &&
           a->qp_max_step == b->qp_max_step;
}

/**
 * @brief 判断统一控制器生成的目标编码运行参数是否尚未全部生效。
 * 该函数只比较 gateway 运行期配置快照，不直接访问 MPP。
 */
static int adaptive_target_params_need_apply(MediaGatewayCtx *ctx)
{
    int i = 0;
    int compare_stream = 0;
    MediaVideoEncodeParams current = {0};

    if (!ctx)
        return 0;
    for (i = 0; i < ctx->config.video.stream_count && i < MEDIA_GATEWAY_MAX_STREAMS; ++i)
    {
        if (!ctx->video.streams[i].enabled || !ctx->video.streams[i].encoder_ready)
            continue;
        compare_stream = ctx->config.policy.network_encode.enabled ||
                         __atomic_load_n(&ctx->policy.adaptive.encode_params.manual_bitrate_enabled[i], __ATOMIC_ACQUIRE) ||
                         __atomic_load_n(&ctx->policy.adaptive.encode_params.manual_bitrate_pending[i], __ATOMIC_ACQUIRE);
        if (!compare_stream)
            continue;
        memset(&current, 0, sizeof(current));
        current.fps = ctx->config.video.streams[i].fps;
        current.bitrate = ctx->config.video.streams[i].bitrate;
        current.gop = ctx->config.video.streams[i].gop;
        current.rc_mode = ctx->config.video.streams[i].rc_mode;
        current.qp_init = ctx->config.video.streams[i].qp_init;
        current.qp_min = ctx->config.video.streams[i].qp_min;
        current.qp_max = ctx->config.video.streams[i].qp_max;
        current.qp_min_i = ctx->config.video.streams[i].qp_min_i;
        current.qp_max_i = ctx->config.video.streams[i].qp_max_i;
        current.qp_max_step = ctx->config.video.streams[i].qp_max_step;
        if (!video_encode_params_equal(&current, &ctx->policy.adaptive.encode_params.target[i]))
            return 1;
    }
    return 0;
}

/**
 * @brief 获取当前应下发到硬件链路的最终目标帧率。
 * 亮度策略或网络策略任一开启后，都优先使用策略层融合后的最终目标。
 */
static int adaptive_effective_target_fps(MediaGatewayCtx *ctx)
{
    int runtime_policy_enabled = 0;

    if (!ctx)
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] get effective fps failed: ctx is NULL");
        return 0;
    }
    runtime_policy_enabled = ctx->config.policy.light_fps.enabled || ctx->config.policy.network_encode.enabled;
    if (!runtime_policy_enabled) /* 如果场景和网络反馈都没开启，则直接返回错误 */
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] get effective fps failed: runtime policies are disabled");
        return 0;
    }
    if (ctx->policy.adaptive.output.target_fps > 0)
        return ctx->policy.adaptive.output.target_fps;
    LOG_ERROR("[ADAPTIVE_CONTROL] get effective fps failed: fused target_fps=%d",
              ctx->policy.adaptive.output.target_fps);
    return ctx->policy.light_fps.target_fps;
}

/**
 * @brief 比较两个非空字符串是否相等。
 */
static int media_gateway_string_equal(const char *left, const char *right)
{
    if (!left || !right)
        return 0;
    if (left[0] == '\0' || right[0] == '\0')
        return 0;
    return strcmp(left, right) == 0;
}

/**
 * @brief 根据输出层上报的 sessionName/outputName 找到对应的码流下标。
 *
 * RTSP 反馈优先使用 session_name 匹配，因为主码流和子码流可能共用同一
 * RTSP server，但 URL session 必须不同；output_name 作为辅助校验，便于
 * 后续接入其他协议反馈时复用这条查找链路。
 */
static int media_gateway_find_feedback_stream_index(MediaGatewayCtx *ctx,
                                                    const MediaOutputNetFeedbackInfo *feedback)
{
    MediaGatewayStreamConfig *stream = NULL;
    MediaOutput *output = NULL;
    int stream_idx = 0;
    int output_idx = 0;
    int mapped_stream_idx = -1;
    int session_matched = 0;
    int output_matched = 0;
    int has_session_name = 0;

    if (!ctx || !feedback)
        return -1;
    has_session_name = feedback->session_name && feedback->session_name[0] != '\0';

    for (stream_idx = 0; stream_idx < ctx->config.video.stream_count &&
                         stream_idx < MEDIA_GATEWAY_MAX_STREAMS;
         ++stream_idx)
    {
        stream = &ctx->config.video.streams[stream_idx];
        if (!stream->enabled)
            continue;
        session_matched = media_gateway_string_equal(feedback->session_name,
                                                     stream->rtsp.session_name);
        if (session_matched)
            return stream_idx;
    }
    if (feedback->output_type == MEDIA_OUTPUT_TYPE_RTSP && has_session_name)
        return -1;

    for (output_idx = 0; output_idx < ctx->output.count &&
                         output_idx < MEDIA_GATEWAY_MAX_OUTPUTS;
         ++output_idx)
    {
        output = &ctx->output.channels[output_idx].output;
        output_matched = media_gateway_string_equal(feedback->output_name,
                                                    output->config.name);
        if (!output_matched)
            continue;
        mapped_stream_idx = ctx->output.channels[output_idx].stream_index;
        if (mapped_stream_idx >= 0 && mapped_stream_idx < MEDIA_GATEWAY_MAX_STREAMS)
            return mapped_stream_idx;
    }

    return -1;
}

/**
 * @brief 接收输出层上报的网络反馈。
 * RTSP output 将 RTCP RR 转换为统一反馈结构后调用本函数，gateway 按码流缓存指标。
 */
static void media_gateway_handle_output_network_feedback(const MediaOutputNetFeedbackInfo *feedback,
                                                         void *userdata)
{
    MediaGatewayCtx *ctx = (MediaGatewayCtx *)userdata;
    MediaAdaptNetworkState *network = NULL;
    int stream_idx = -1;

    if (!ctx || !feedback || feedback->is_audio)
        return;
    stream_idx = media_gateway_find_feedback_stream_index(ctx, feedback);
    if (stream_idx < 0 || stream_idx >= MEDIA_GATEWAY_MAX_STREAMS)
    {
        LOG_WARN("[ADAPTIVE_CONTROL] ignore network feedback: output=%s session=%s client=%s",
                 feedback->output_name ? feedback->output_name : "unknown",
                 feedback->session_name ? feedback->session_name : "unknown",
                 feedback->client_ip ? feedback->client_ip : "unknown");
        return;
    }

    network = &ctx->policy.adaptive.stream_network[stream_idx];
    if (ctx->metrics.lock_ready)
        pthread_mutex_lock(&ctx->metrics.lock);
    /*
     * TODO: 同一码流的多个 RTSP 客户端目前共用这一份网络状态。
     * 每次 RR 都直接覆盖上次指标，因此后到的健康客户端反馈可能掩盖
     * 先到的差网络客户端反馈，反过来也可能让单个差客户端拉低整路码流。
     * 后续可先按客户端分别保存反馈和接收时间、淘汰过期项，再根据共享
     * 编码器的控制目标选择最差值或其他聚合策略；不能仅用“最后一份”决策。
     */
    network->rtcp_fraction_lost = feedback->fraction_lost;
    network->rtcp_jitter = feedback->jitter;
    network->rtcp_rtt_ms = feedback->rtt_ms;
    network->last_rtcp_feedback_ts_us = media_gateway_get_now_us();
    if (ctx->metrics.lock_ready)
        pthread_mutex_unlock(&ctx->metrics.lock);
}

/* 视频 RTP pacer 暂停使用；恢复时同步去掉策略计算和 RTSP 发送点的 #if 0。 */
#if 0
/**
 * @brief 判断本轮是否需要向指定输出通道下发 RTP pacer 配置。
 *
 * pacing 配置频繁下发会重置 RTSP server 内部 pacer 节奏，造成发送间隔抖动。
 * 该函数用开关变化、最小下发间隔和 rate 变化百分比共同节流：
 * 1. pacer 开关变化时立即下发；
 * 2. rate 变化超过配置百分比时立即下发；
 * 3. 其它变化至少等待 pacing_update_interval_ms 后再下发。
 */
static bool media_gateway_should_apply_video_pacer(MediaGatewayCtx *ctx,
                                                   int output_idx,
                                                   MediaOutputPacerMode pacer_mode,
                                                   int pacing_rate_bps,
                                                   uint64_t now_us)
{
    MediaAdaptOutputState *output = NULL;
    MediaAdaptPacingApplyState *pacing_state = NULL;
    int enabled = 0;
    int last_enabled = 0;
    int last_rate_bps = 0;
    int change_percent = 0;
    int interval_ms = 0;
    int elapsed_due = 0;
    int rate_delta = 0;
    int rate_change_percent = 0;

    if (!ctx)
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] check video pacer apply failed: ctx is NULL");
        return false;
    }

    if (output_idx < 0 || output_idx >= MEDIA_GATEWAY_MAX_OUTPUTS)
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] check video pacer apply failed: invalid output_idx=%d", output_idx);
        return false;
    }

    output = &ctx->policy.adaptive.output;
    pacing_state = &output->output_pacing[output_idx];
    enabled = (pacer_mode == MEDIA_OUTPUT_PACER_ENABLED) ? 1 : 0;
    last_enabled = pacing_state->enabled;
    last_rate_bps = pacing_state->rate_bps;
    change_percent = ctx->config.policy.network_encode.pacing_update_change_percent;
    interval_ms = ctx->config.policy.network_encode.pacing_update_interval_ms;

    if (pacing_state->apply_ts_us == 0)
        return true;
    if (last_enabled != enabled)
        return true;
    if (!enabled)
        return false;

    elapsed_due = now_us >= pacing_state->apply_ts_us &&
                  now_us - pacing_state->apply_ts_us >=
                      (uint64_t)interval_ms * 1000ULL;
    rate_delta = pacing_rate_bps > last_rate_bps ?
                 pacing_rate_bps - last_rate_bps :
                 last_rate_bps - pacing_rate_bps;
    if (last_rate_bps > 0)
        rate_change_percent = rate_delta * 100 / last_rate_bps;
    else if (rate_delta > 0)
        rate_change_percent = 100;

    if (rate_change_percent >= change_percent)
        return true;
    if (elapsed_due && rate_delta > 0)
        return true;
    return false;
}

/**
 * @brief 将策略层生成的每路视频 RTP pacing 码率下发到输出层。
 *
 * mediaGateway 只负责计算每路 pacing_rate_bps；真正的 RTP 包级 pacer
 * 在 RTSP server 内部执行。非 RTSP 输出当前没有 RTP 包级执行点，输出层会忽略。
 */
static void media_gateway_apply_adaptive_video_pacer_to_outputs(MediaGatewayCtx *ctx)
{
    int output_idx = 0;
    int stream_idx = 0;
    MediaOutputPacerMode pacer_mode = MEDIA_OUTPUT_PACER_DISABLED;
    int pacing_rate_bps = 0;
    uint64_t now_us = 0;

    if (!ctx)
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] apply video pacer failed: ctx is NULL");
        return;
    }

    now_us = media_gateway_get_now_us();
    if (ctx->config.policy.network_encode.pacing_enabled)
        pacer_mode = MEDIA_OUTPUT_PACER_ENABLED;

    for (output_idx = 0; output_idx < ctx->output.count && output_idx < MEDIA_GATEWAY_MAX_OUTPUTS; ++output_idx)
    {
        stream_idx = ctx->output.channels[output_idx].stream_index;
        if (stream_idx < 0 || stream_idx >= MEDIA_GATEWAY_MAX_STREAMS)
        {
            LOG_ERROR("[ADAPTIVE_CONTROL] apply video pacer failed: invalid stream index %d", stream_idx);
            continue;
        }

        if (pacer_mode == MEDIA_OUTPUT_PACER_ENABLED)
            pacing_rate_bps = ctx->policy.adaptive.output.pacing_rate_bps[stream_idx];
        else
            pacing_rate_bps = 0;

        if (!media_gateway_should_apply_video_pacer(ctx,
                                                    output_idx,
                                                    pacer_mode,
                                                    pacing_rate_bps,
                                                    now_us))
        {
            continue;
        }

        /* 将 pacing 配置下发到输出层 */
        if (media_output_set_video_pacer(&ctx->output.channels[output_idx].output, pacer_mode, pacing_rate_bps) != MEDIA_OK)
        {
            LOG_WARN("[ADAPTIVE_CONTROL] apply video pacer failed output=%s stream=%d enabled=%d rate=%d",
                     ctx->output.channels[output_idx].output.config.name ? ctx->output.channels[output_idx].output.config.name : "unknown",
                     stream_idx,
                     pacer_mode == MEDIA_OUTPUT_PACER_ENABLED ? 1 : 0,
                     pacing_rate_bps);
            continue;
        }
        ctx->policy.adaptive.output.output_pacing[output_idx].enabled =
            (pacer_mode == MEDIA_OUTPUT_PACER_ENABLED) ? 1 : 0;
        ctx->policy.adaptive.output.output_pacing[output_idx].rate_bps = pacing_rate_bps;
        ctx->policy.adaptive.output.output_pacing[output_idx].apply_ts_us = now_us;
    }
}
#endif

/**
 * @description: 返回非空字符串；输入为空时返回 fallback。
 */
static const char *safe_str(const char *value, const char *fallback)
{
    return (value && value[0] != '\0') ? value : fallback;
}


/**
 * @description: 获取单调时钟时间戳，单位微秒。
 */
uint64_t media_gateway_get_now_us(void)
{
    struct timespec ts = {0};

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}


/**
 * @description: 按名称解析输出绑定的音频编码配置组。
 * @param group 返回配置组地址；未绑定音频时返回 NULL。
 * @param group_index 返回稳定的配置组下标；未绑定音频时返回 -1。
 */
static int resolve_audio_encoder_group(MediaGatewayCtx *ctx,
                                       const char *group_name,
                                       const MediaGatewayAudioEncoderGroupConfig **group,
                                       int *group_index)
{
    int i = 0;

    if (!ctx || !group || !group_index)
    {
        LOG_ERROR("resolve_audio_encoder_group failed: invalid argument ctx=%p group=%p index=%p",
                  (void *)ctx,
                  (void *)group,
                  (void *)group_index);
        return -1;
    }
    *group = NULL;
    *group_index = -1;
    if (!group_name || group_name[0] == '\0')
        return 0;
    if (!ctx->config.audio.source.enabled)
    {
        LOG_ERROR("audio output binding invalid: group=%s but audio capture is disabled", group_name);
        return -1;
    }

    for (i = 0; i < ctx->config.audio.source.encoder_group_count; ++i)
    {
        if (strcmp(ctx->config.audio.source.encoder_groups[i].name, group_name) == 0)
        {
            *group = &ctx->config.audio.source.encoder_groups[i];
            *group_index = i;
            return 0;
        }
    }
    LOG_ERROR("audio output binding invalid: encoder_group=%s was not configured", group_name);
    return -1;
}

/**
 * @description: 为指定 stream 创建其启用的协议输出通道，并解析音频编码组绑定。
 */
static int setup_outputs_for_stream(MediaGatewayCtx *ctx, int stream_idx)
{
    const MediaGatewayStreamConfig *s = &ctx->config.video.streams[stream_idx];
    const MediaGatewayAudioEncoderGroupConfig *audio_group = NULL;
    MediaOutputConfig output_config = {0};
    int audio_group_index = -1;

    if (!s->enabled)
        return 0;

    /* 该路流是否开启了RTSP */
    if (s->enable_rtsp)
    {
        if (ctx->output.count >= MEDIA_GATEWAY_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: RTSP output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      MEDIA_GATEWAY_MAX_OUTPUTS);
            return -1;
        }
        memset(&output_config, 0, sizeof(output_config));
        if (resolve_audio_encoder_group(ctx, s->rtsp_audio.encoder_group, &audio_group, &audio_group_index) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: resolve RTSP audio binding stream=%d", stream_idx);
            return -1;
        }
        output_config.type = MEDIA_OUTPUT_TYPE_RTSP;
        output_config.protocol.rtsp = s->rtsp;
        output_config.protocol.rtsp.feedback_holder = &ctx->output.network_feedback_holder;
        if (audio_group)
        {
            output_config.protocol.rtsp.audio_codec = audio_group->encoder.codec;
            output_config.protocol.rtsp.audio_sample_rate = audio_group->encoder.sample_rate;
            output_config.protocol.rtsp.audio_channels = audio_group->encoder.channels;
            output_config.protocol.rtsp.aac_object_type = audio_group->encoder.aac.object_type;
        }
        else
        {
            output_config.protocol.rtsp.audio_codec = MEDIA_CODEC_NONE;
        }
        if (media_output_setup(&ctx->output.channels[ctx->output.count].output, &output_config) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: setup RTSP stream=%d name=%s",
                      stream_idx,
                      s->name ? s->name : "unknown");
            return -1;
        }
        ctx->output.channels[ctx->output.count].stream_index = stream_idx;
        ctx->output.channels[ctx->output.count].audio_encoder_config_index = audio_group_index;
        ctx->output.channels[ctx->output.count].audio_encoder_group_id =
            (audio_group_index >= 0) ? ctx->audio.encoder_group_ids[audio_group_index] : AUDIO_ENCODER_INVALID_GROUP_ID;
        ctx->video.streams[stream_idx].rtsp_output_index = ctx->output.count;
        ctx->output.count++;
    }

    /* 该路流是否开启了RTMP */
    if (s->enable_rtmp)
    {
#if defined(ENABLE_RTMP_OUTPUT)
        if (ctx->output.count >= MEDIA_GATEWAY_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: RTMP output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      MEDIA_GATEWAY_MAX_OUTPUTS);
            return -1;
        }
        memset(&output_config, 0, sizeof(output_config));
        if (resolve_audio_encoder_group(ctx, s->rtmp_audio.encoder_group, &audio_group, &audio_group_index) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: resolve RTMP audio binding stream=%d", stream_idx);
            return -1;
        }
        output_config.type = MEDIA_OUTPUT_TYPE_RTMP;
        output_config.protocol.rtmp = s->rtmp;
        output_config.protocol.rtmp.audio_enabled = audio_group ? 1 : 0;
        if (media_output_setup(&ctx->output.channels[ctx->output.count].output, &output_config) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: setup RTMP stream=%d name=%s",
                      stream_idx,
                      s->name ? s->name : "unknown");
            return -1;
        }
        ctx->output.channels[ctx->output.count].stream_index = stream_idx;
        ctx->output.channels[ctx->output.count].audio_encoder_config_index = audio_group_index;
        ctx->output.channels[ctx->output.count].audio_encoder_group_id =
            (audio_group_index >= 0) ? ctx->audio.encoder_group_ids[audio_group_index] : AUDIO_ENCODER_INVALID_GROUP_ID;
        ctx->output.count++;
#endif
    }
    /* 该路流是否开启了GB28181 */
    if (s->enable_gb28181)
    {
        if (ctx->output.count >= MEDIA_GATEWAY_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: GB28181 output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      MEDIA_GATEWAY_MAX_OUTPUTS);
            return -1;
        }
        memset(&output_config, 0, sizeof(output_config));
        if (resolve_audio_encoder_group(ctx, s->gb28181_audio.encoder_group, &audio_group, &audio_group_index) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: resolve GB28181 audio binding stream=%d", stream_idx);
            return -1;
        }
        output_config.type = MEDIA_OUTPUT_TYPE_GB28181;
        output_config.protocol.gb28181 = s->gb28181;
        if (media_output_setup(&ctx->output.channels[ctx->output.count].output, &output_config) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: setup GB28181 stream=%d name=%s",
                      stream_idx,
                      s->name ? s->name : "unknown");
            return -1;
        }
        ctx->output.channels[ctx->output.count].stream_index = stream_idx;
        ctx->output.channels[ctx->output.count].audio_encoder_config_index = audio_group_index;
        ctx->output.channels[ctx->output.count].audio_encoder_group_id =
            (audio_group_index >= 0) ? ctx->audio.encoder_group_ids[audio_group_index] : AUDIO_ENCODER_INVALID_GROUP_ID;
        ctx->video.streams[stream_idx].gb28181_output_index = ctx->output.count;
        ctx->output.count++;
    }
    /* 该路流是否开启了 WebRTC */
    if (s->enable_webrtc)
    {
        if (ctx->output.count >= MEDIA_GATEWAY_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: WebRTC output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      MEDIA_GATEWAY_MAX_OUTPUTS);
            return -1;
        }
        memset(&output_config, 0, sizeof(output_config));
        if (resolve_audio_encoder_group(ctx, s->webrtc_audio.encoder_group, &audio_group, &audio_group_index) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: resolve WebRTC audio binding stream=%d", stream_idx);
            return -1;
        }
        output_config.type = MEDIA_OUTPUT_TYPE_WEBRTC;
        output_config.protocol.webrtc = s->webrtc;
        output_config.protocol.webrtc.runtime = ctx->output.webrtc_runtime;
        if (ctx->config.audio.talkback.enabled && audio_group && audio_group->encoder.codec == MEDIA_CODEC_OPUS)
        {
            output_config.protocol.webrtc.media.audio.incoming_audio_callback = media_gateway_on_incoming_audio;
            output_config.protocol.webrtc.media.audio.incoming_audio_user_data = NULL;
        }
        if (audio_group)
        {
            output_config.protocol.webrtc.media.audio.codec = audio_group->encoder.codec;
            output_config.protocol.webrtc.media.audio.sample_rate = audio_group->encoder.sample_rate;
            output_config.protocol.webrtc.media.audio.channels = audio_group->encoder.channels;
        }
        else
        {
            output_config.protocol.webrtc.media.audio.codec = MEDIA_CODEC_NONE;
        }
        if (media_output_setup(&ctx->output.channels[ctx->output.count].output, &output_config) != 0)
        {
            LOG_ERROR("setup_outputs_for_stream failed: setup WebRTC stream=%d name=%s",
                      stream_idx,
                      s->name ? s->name : "unknown");
            return -1;
        }
        ctx->output.channels[ctx->output.count].stream_index = stream_idx;
        ctx->output.channels[ctx->output.count].audio_encoder_config_index = audio_group_index;
        ctx->output.channels[ctx->output.count].audio_encoder_group_id =
            (audio_group_index >= 0) ? ctx->audio.encoder_group_ids[audio_group_index] : AUDIO_ENCODER_INVALID_GROUP_ID;
        ctx->output.count++;
    }
    return 0;
}

/**
 * @description: 返回启动校验日志使用的音频编码名称。
 */
static const char *media_gateway_audio_codec_name(MediaCodecType codec)
{
    switch (codec)
    {
    case MEDIA_CODEC_AAC:
        return "aac";
    case MEDIA_CODEC_G711A:
        return "g711a";
    case MEDIA_CODEC_G711U:
        return "g711u";
    case MEDIA_CODEC_OPUS:
        return "opus";
    case MEDIA_CODEC_NONE:
        return "none";
    default:
        return "unknown";
    }
}

/**
 * @description: 在启动协议线程前，校验每个输出显式绑定的音频编码参数。
 */
static int validate_output_audio_capabilities(MediaGatewayCtx *ctx)
{
    MediaCodecType codec = MEDIA_CODEC_NONE;
    const MediaGatewayAudioEncoderGroupConfig *group = NULL;
    MediaOutput *output = NULL;
    int group_index = -1;
    int sample_rate = 0;
    int channels = 0;
    int ret = MEDIA_ERR;
    int i = 0;

    if (!ctx)
    {
        LOG_ERROR("validate_output_audio_capabilities failed: ctx is NULL");
        return -1;
    }
    if (!ctx->config.audio.source.enabled)
        return 0;

    /* 未绑定编码组的输出只发送视频；已绑定输出按各自组参数独立校验。 */
    for (i = 0; i < ctx->output.count; ++i)
    {
        group_index = ctx->output.channels[i].audio_encoder_config_index;
        if (group_index < 0)
            continue;
        if (group_index >= ctx->config.audio.source.encoder_group_count)
        {
            LOG_ERROR("audio capability validation failed: output=%d invalid group_index=%d", i, group_index);
            return -1;
        }

        group = &ctx->config.audio.source.encoder_groups[group_index];
        if (ctx->output.channels[i].audio_encoder_group_id == AUDIO_ENCODER_INVALID_GROUP_ID)
        {
            LOG_ERROR("audio capability validation failed: output=%d group=%s has no runtime encoder",
                      i,
                      group->name);
            return -1;
        }
        codec = group->encoder.codec;
        sample_rate = group->encoder.sample_rate;
        channels = group->encoder.channels;
        output = &ctx->output.channels[i].output;
        ret = media_output_validate_audio_format(output, codec, sample_rate, channels);
        if (ret != MEDIA_OK)
        {
            LOG_ERROR("audio capability validation failed: output=%s type=%d stream=%d codec=%s(%d) rate=%d channels=%d ret=%d",
                      output->config.name ? output->config.name : "unknown",
                      output->type,
                      ctx->output.channels[i].stream_index,
                      media_gateway_audio_codec_name(codec),
                      codec,
                      sample_rate,
                      channels,
                      ret);
            return -1;
        }
        LOG_INFO("audio capability validated: output=%s type=%d stream=%d encoder_group=%s codec=%s rate=%d channels=%d",
                 output->config.name ? output->config.name : "unknown",
                 output->type,
                 ctx->output.channels[i].stream_index,
                 group->name,
                 media_gateway_audio_codec_name(codec),
                 sample_rate,
                 channels);
    }
    return 0;
}

/**
 * @description: 为全部启用 stream 创建输出通道。
 */
static int setup_outputs(MediaGatewayCtx *ctx)
{
    int i = 0;

    for (i = 0; i < MEDIA_GATEWAY_MAX_STREAMS; ++i)
    {
        if (!ctx->video.streams[i].enabled)
            continue;
        /* 为stream创建每个协议对应的输出通道 */
        if (setup_outputs_for_stream(ctx, i) != 0)
        {
            LOG_ERROR("setup_outputs failed: stream=%d name=%s",
                      i,
                      ctx->config.video.streams[i].name ? ctx->config.video.streams[i].name : "unknown");
            return -1;
        }
    }
    if (ctx->output.count <= 0)
    {
        LOG_ERROR("setup_outputs failed: no enabled output configured");
        return -1;
    }
    if (validate_output_audio_capabilities(ctx) != 0)
    {
        LOG_ERROR("setup_outputs failed: audio codec is incompatible with one or more bound outputs");
        return -1;
    }
    return 0;
}

/**
 * @description: 启动所有已创建的输出线程。
 */
static int start_outputs(MediaGatewayCtx *ctx)
{
    int i = 0;

    for (i = 0; i < ctx->output.count; ++i)
    {
        if (media_output_start(&ctx->output.channels[i].output) != 0)
        {
            LOG_ERROR("start_outputs failed: idx=%d name=%s stream=%d",
                      i,
                      ctx->output.channels[i].output.config.name ? ctx->output.channels[i].output.config.name : "unknown",
                      ctx->output.channels[i].stream_index);
            return -1;
        }
    }
    return 0;
}

/**
 * @description: 停止所有输出线程。
 */
static void stop_outputs(MediaGatewayCtx *ctx)
{
    int i = 0;

    for (i = 0; i < ctx->output.count; ++i)
        media_output_stop(&ctx->output.channels[i].output);
}

/**
 * @description: 释放所有输出对象及其协议实现对象。
 */
static void deinit_outputs(MediaGatewayCtx *ctx)
{
    int i = 0;
    void *impl = NULL;

    for (i = 0; i < ctx->output.count; ++i)
    {
        impl = ctx->output.channels[i].output.impl;
        media_output_deinit(&ctx->output.channels[i].output);
        free(impl);
    }
    ctx->output.count = 0;
}

/**
 * @description: 打印归一化后的关键配置。
 */
static void log_effective_config(const MediaGatewayConfig *cfg)
{
    if (!cfg)
        return;
    LOG_INFO("[CFG] capture_source_count=%d stream_count=%d low_latency=%d stats_interval_sec=%d isp_enable=%d",
             cfg->input.capture_source_count,
             cfg->video.stream_count,
             cfg->system.runtime.low_latency_mode,
             cfg->system.runtime.stats_interval_sec,
             cfg->input.isp.enabled);
    LOG_INFO("[CFG] light_fps enable=%d normal=%d low_light=%d bright=%d min_switch_ms=%d eval_ms=%d ae_bright(exp<=%.2fus gain<=%.2f luma>=%.2f) ae_low(exp_ratio>=%.2f gain>=%.2f luma<=%.2f)",
             cfg->policy.light_fps.enabled,
             cfg->policy.light_fps.targets.normal_fps,
             cfg->policy.light_fps.targets.low_light_fps,
             cfg->policy.light_fps.targets.bright_fps,
             cfg->policy.light_fps.timing.min_switch_interval_ms,
             cfg->policy.light_fps.timing.evaluate_interval_ms,
             cfg->policy.light_fps.ae.bright_max_exposure_us,
             cfg->policy.light_fps.ae.bright_max_analog_gain,
             cfg->policy.light_fps.ae.bright_min_mean_luma,
             cfg->policy.light_fps.ae.low_light_min_exposure_ratio,
             cfg->policy.light_fps.ae.low_light_min_analog_gain,
             cfg->policy.light_fps.ae.low_light_max_mean_luma);
}

/**
 * @description: 初始化基础上下文、统计锁和归一化配置。
 */
static int init_gateway_base(MediaGatewayCtx *ctx, const MediaGatewayConfig *config)
{
    MediaVideoEncodeCapability video_capability = {0};
    MediaVideoCapabilityValidation video_validation = {0};
    MediaResult capability_result = MEDIA_ERR;
    int i = 0;

    memset(ctx, 0, sizeof(*ctx));
    for (i = 0; i < MEDIA_GATEWAY_MAX_OUTPUTS; ++i)
        ctx->output.channels[i].audio_encoder_config_index = -1;
    if (pthread_mutex_init(&ctx->metrics.lock, NULL) != 0)
    {
        LOG_ERROR("failed: pthread_mutex_init stats_lock");
        return -1;
    }
    ctx->metrics.lock_ready = 1;
    if (media_gateway_prepare_config(&ctx->config, config) != 0)
    {
        LOG_ERROR("failed: invalid config");
        return -1;
    }
    log_set_level((LogLevel)ctx->config.system.log.level);

    /*
     * 配置已经完成结构和取值校验，此时在创建 V4L2、MPP 等硬件资源前执行整机
     * 编码能力准入。这样超出实例数或总像素吞吐预算的组合会直接拒绝启动。
     */
    capability_result = media_gateway_evaluate_video_capability(&ctx->config.video,
                                                                 &video_capability,
                                                                 &video_validation);
    if (capability_result != MEDIA_OK)
    {
        LOG_ERROR("media gateway video capability rejected: result=%d reason=%s confidence=%s active_instances=%d requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64 " rejected_stream=%d",
                  capability_result,
                  media_video_capability_code_string(video_validation.code),
                  media_capability_confidence_string(video_validation.confidence),
                  video_validation.active_encoder_instances,
                  video_validation.requested_pixels_per_second,
                  video_validation.limit_pixels_per_second,
                  video_validation.rejected_stream_index);
        return -1;
    }
    LOG_INFO("media gateway video capability accepted: confidence=%s active_instances=%d requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64,
             media_capability_confidence_string(video_capability.confidence),
             video_validation.active_encoder_instances,
             video_validation.requested_pixels_per_second,
             video_validation.limit_pixels_per_second);

    log_effective_config(&ctx->config);
    ctx->output.network_feedback_holder.callback = media_gateway_handle_output_network_feedback;
    ctx->output.network_feedback_holder.userdata = ctx;
    if (ctx->config.video.stream_count > 0)
    {
        ctx->policy.light_fps.current_fps = ctx->config.video.streams[0].fps;
        ctx->policy.light_fps.target_fps = ctx->config.video.streams[0].fps;
        ctx->policy.light_fps.last_logged_target_fps = ctx->config.video.streams[0].fps;
        ctx->policy.adaptive.output.target_fps = ctx->config.video.streams[0].fps;
    }
    for (i = 0; i < MEDIA_GATEWAY_MAX_STREAMS; ++i)
    {
        ctx->video.streams[i].rtsp_output_index = -1;
        ctx->video.streams[i].gb28181_output_index = -1;
        if (i < ctx->config.video.stream_count)
        {
            ctx->policy.adaptive.encode_params.base[i].fps = ctx->config.video.streams[i].fps;
            ctx->policy.adaptive.encode_params.base[i].bitrate = ctx->config.video.streams[i].bitrate;
            ctx->policy.adaptive.encode_params.base[i].gop = ctx->config.video.streams[i].gop;
            ctx->policy.adaptive.encode_params.base[i].rc_mode = ctx->config.video.streams[i].rc_mode;
            ctx->policy.adaptive.encode_params.base[i].qp_init = ctx->config.video.streams[i].qp_init;
            ctx->policy.adaptive.encode_params.base[i].qp_min = ctx->config.video.streams[i].qp_min;
            ctx->policy.adaptive.encode_params.base[i].qp_max = ctx->config.video.streams[i].qp_max;
            ctx->policy.adaptive.encode_params.base[i].qp_min_i = ctx->config.video.streams[i].qp_min_i;
            ctx->policy.adaptive.encode_params.base[i].qp_max_i = ctx->config.video.streams[i].qp_max_i;
            ctx->policy.adaptive.encode_params.base[i].qp_max_step = ctx->config.video.streams[i].qp_max_step;
            ctx->policy.adaptive.encode_params.target[i].fps = ctx->config.video.streams[i].fps;
            ctx->policy.adaptive.encode_params.target[i].bitrate = ctx->config.video.streams[i].bitrate;
            ctx->policy.adaptive.encode_params.target[i].gop = ctx->config.video.streams[i].gop;
            ctx->policy.adaptive.encode_params.target[i].rc_mode = ctx->config.video.streams[i].rc_mode;
            ctx->policy.adaptive.encode_params.target[i].qp_init = ctx->config.video.streams[i].qp_init;
            ctx->policy.adaptive.encode_params.target[i].qp_min = ctx->config.video.streams[i].qp_min;
            ctx->policy.adaptive.encode_params.target[i].qp_max = ctx->config.video.streams[i].qp_max;
            ctx->policy.adaptive.encode_params.target[i].qp_min_i = ctx->config.video.streams[i].qp_min_i;
            ctx->policy.adaptive.encode_params.target[i].qp_max_i = ctx->config.video.streams[i].qp_max_i;
            ctx->policy.adaptive.encode_params.target[i].qp_max_step = ctx->config.video.streams[i].qp_max_step;
        }
    }
    return 0;
}

/**
 * @description: 初始化 RKAIQ/ISP 控制链路；失败时可按配置降级继续运行。
 */
static int init_gateway_isp(MediaGatewayCtx *ctx)
{
    IspControllerConfig isp_config = {0};
    int source_idx = 0;

    if (!ctx->config.input.isp.enabled)
    {
        LOG_WARN("[ISP] disabled in config; gateway continues with plain V4L2 capture");
        return 0;
    }

    isp_config.lifecycle.enabled = ctx->config.input.isp.enabled;
    isp_config.sensor.sensor_name = ctx->config.input.isp.sensor_name;
    isp_config.sensor.video_device = safe_str(ctx->config.input.isp.video_device,
                                              ctx->config.input.capture_sources[0].device_path);
    isp_config.sensor.iq_dir = ctx->config.input.isp.iq_dir;
    isp_config.sensor.force_iq_file = ctx->config.input.isp.force_iq_file;
    isp_config.sensor.width = ctx->config.input.isp.width;
    isp_config.sensor.height = ctx->config.input.isp.height;
    isp_config.sensor.working_mode = ctx->config.input.isp.working_mode;
    isp_config.lifecycle.keep_external_hw_state = ctx->config.input.isp.keep_external_hw_state;
    isp_config.lifecycle.fallback_on_error = ctx->config.input.isp.fallback_on_error;
    isp_config.controls = ctx->config.input.isp.controls;
    isp_config.health.check_enable = ctx->config.input.isp.health_check_enable;
    isp_config.health.meta_timeout_ms = ctx->config.input.isp.meta_timeout_ms;
    isp_config.health.max_error_count = ctx->config.input.isp.max_error_count;
    isp_config.health.restart_on_fault = ctx->config.input.isp.restart_on_fault;
    isp_config.low_light = ctx->config.input.isp.low_light;

    if (ctx->config.input.capture_source_count > 0)
        source_idx = 0;
    if (isp_config.sensor.width <= 0)
        isp_config.sensor.width = ctx->config.input.capture_sources[source_idx].width;
    if (isp_config.sensor.height <= 0)
        isp_config.sensor.height = ctx->config.input.capture_sources[source_idx].height;

    if (isp_controller_init(&ctx->video.isp, &isp_config) != 0)
    {
        LOG_ERROR("init ISP failed: sensor=%s iq_dir=%s fallback=%d",
                  safe_str(isp_config.sensor.sensor_name, "auto"),
                  safe_str(isp_config.sensor.iq_dir, "unknown"),
                  isp_config.lifecycle.fallback_on_error);
        return -1;
    }

    ctx->video.isp_ready = isp_controller_is_started(&ctx->video.isp);
    if (ctx->config.input.isp.enabled && !ctx->video.isp_ready)
    {
        LOG_WARN("[ISP] requested but not active; gateway continues with plain V4L2 capture");
    }
    return 0;
}

/**
 * @description: 初始化所有启用的视频采集设备。
 */
static int init_gateway_captures(MediaGatewayCtx *ctx)
{
    int i = 0;
    V4L2CaptureConfig capture_config = {0};
    const CaptureSourceConfig *source = NULL;

    for (i = 0; i < ctx->config.input.capture_source_count; ++i)
    {
        source = &ctx->config.input.capture_sources[i];
        if (!source->enabled)
            continue;

        memset(&capture_config, 0, sizeof(capture_config));
        capture_config.device_path = source->device_path;
        capture_config.width = source->width;
        capture_config.height = source->height;
        capture_config.pixelformat = source->pixelformat;
        capture_config.buffer_count = source->buffer_count;
        if (v4l2_capture_init_with_config(&ctx->video.captures[i].capture, &capture_config) < 0)
        {
            LOG_ERROR("init capture source=%d name=%s device=%s",
                      i,
                      source->name ? source->name : "unknown",
                      source->device_path ? source->device_path : "unknown");
            return -1;
        }
        ctx->video.captures[i].ready = 1;
        ctx->config.input.capture_sources[i].width = ctx->video.captures[i].capture.format.width;
        ctx->config.input.capture_sources[i].height = ctx->video.captures[i].capture.format.height;
        ctx->config.input.capture_sources[i].pixelformat = ctx->video.captures[i].capture.format.pixelformat;
    }
    return 0;
}

/**
 * @brief 将应用层目标帧率转换为 RKAIQ 自动曝光的帧周期约束。
 *
 * ISP 未启用或已经降级时保持普通 V4L2 行为；ISP 正常运行时，约束下发失败
 * 必须阻止后续 Sensor 帧率切换，避免 Sensor 与 AE 对 VTS/VBLANK 的控制目标冲突。
 */
static int apply_gateway_isp_ae_fps_constraint(MediaGatewayCtx *ctx, int target_fps)
{
    int ret = 0;

    if (!ctx || target_fps <= 0)
    {
        LOG_ERROR("apply_gateway_isp_ae_fps_constraint failed: ctx=%p target_fps=%d",
                  (void *)ctx,
                  target_fps);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (!ctx->video.isp_ready)
        return MEDIA_OK;

    ret = isp_controller_set_ae_fps_constraint(&ctx->video.isp, target_fps);
    if (ret != 0)
    {
        LOG_ERROR("apply_gateway_isp_ae_fps_constraint failed: target_fps=%d ret=%d",
                  target_fps,
                  ret);
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

/**
 * @brief 按全部启用码流的最高帧率配置共享Sensor输入帧率。
 *
 * RKISP mainpath和selfpath来自同一个Sensor时，共享同一个物理输入帧率。这里通过
 * 第一条启用码流绑定的采集节点找到Sensor subdev并设置最高需求帧率；较低帧率码流
 * 由各自视频worker执行确定性门控。
 */
static int configure_gateway_sensor_fps(MediaGatewayCtx *ctx)
{
    VideoFrameRateRequirement requirements[MEDIA_GATEWAY_MAX_STREAMS] = {{0}};
    MediaResult plan_ret = MEDIA_OK;
    int sensor_fps = 0;
    int sensor_source_idx = -1;
    int stream_idx = 0;
    int set_ret = 0;

    if (!ctx)
    {
        LOG_ERROR("configure_gateway_sensor_fps failed: ctx is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (ctx->config.video.stream_count <= 0)
        return MEDIA_OK;

    for (stream_idx = 0; stream_idx < ctx->config.video.stream_count; ++stream_idx)
    {
        requirements[stream_idx].enabled = ctx->config.video.streams[stream_idx].enabled;
        requirements[stream_idx].target_fps = ctx->config.video.streams[stream_idx].fps;
        if (sensor_source_idx < 0 && requirements[stream_idx].enabled)
            sensor_source_idx = ctx->config.video.streams[stream_idx].source_index;
    }
    plan_ret = video_frame_rate_select_source_fps(requirements,
                                                   (size_t)ctx->config.video.stream_count,
                                                   &sensor_fps);
    if (plan_ret != MEDIA_OK)
    {
        LOG_ERROR("configure_gateway_sensor_fps failed: select sensor fps ret=%d",
                  plan_ret);
        return plan_ret;
    }
    if (sensor_source_idx < 0 ||
        sensor_source_idx >= ctx->config.input.capture_source_count ||
        !ctx->video.captures[sensor_source_idx].ready)
    {
        LOG_ERROR("configure_gateway_sensor_fps failed: source=%d count=%d ready=%d",
                  sensor_source_idx,
                  ctx->config.input.capture_source_count,
                  (sensor_source_idx >= 0 &&
                   sensor_source_idx < MEDIA_GATEWAY_MAX_CAPTURE_SOURCES)
                      ? ctx->video.captures[sensor_source_idx].ready
                      : 0);
        return MEDIA_ERR_NOT_READY;
    }

    /*
     * 必须先更新 AE 最大曝光时间，再切换 Sensor 帧率。这样 RKAIQ 下一帧生成的
     * 曝光结果已经受新帧周期约束，不会在 Sensor 切换后重新写入旧 VBLANK。
     */
    set_ret = apply_gateway_isp_ae_fps_constraint(ctx, sensor_fps);
    if (set_ret != MEDIA_OK)
    {
        LOG_ERROR("configure_gateway_sensor_fps failed: apply AE constraint fps=%d ret=%d",
                  sensor_fps,
                  set_ret);
        return set_ret;
    }

    set_ret = v4l2_capture_set_fps(
        &ctx->video.captures[sensor_source_idx].capture,
        sensor_fps);
    if (set_ret != MEDIA_OK)
    {
        LOG_ERROR("configure_gateway_sensor_fps failed: source=%d fps=%d ret=%d",
                  sensor_source_idx,
                  sensor_fps,
                  set_ret);
        return set_ret;
    }
    LOG_INFO("gateway sensor fps configured: source=%d fps=%d streams=%d",
             sensor_source_idx,
             sensor_fps,
             ctx->config.video.stream_count);
    return MEDIA_OK;
}

/**
 * @description: 初始化所有启用 stream 的视频编码器。
 */
static int init_gateway_video_encoders(MediaGatewayCtx *ctx)
{
    int i = 0;
    int source_idx = 0;

    for (i = 0; i < ctx->config.video.stream_count; ++i)
    {
        if (!ctx->config.video.streams[i].enabled)
            continue;
        source_idx = ctx->config.video.streams[i].source_index;
        if (source_idx < 0 || source_idx >= ctx->config.input.capture_source_count || !ctx->video.captures[source_idx].ready)
        {
            LOG_ERROR("stream=%d name=%s capture source not ready index=%d",
                      i,
                      ctx->config.video.streams[i].name ? ctx->config.video.streams[i].name : "unknown",
                      source_idx);
            return -1;
        }
        if (media_gateway_reset_encoder(ctx, i) != 0)
        {
            LOG_ERROR("reset_encoder stream=%d name=%s",
                      i,
                      ctx->config.video.streams[i].name ? ctx->config.video.streams[i].name : "unknown");
            return -1;
        }
        ctx->video.streams[i].enabled = 1;
    }
    return 0;
}

/**
 * @description: 判断具名编码配置是否至少被一个已启用协议输出引用。
 */
static int audio_encoder_group_is_referenced(const MediaGatewayConfig *config,
                                             const char *group_name)
{
    const MediaGatewayStreamConfig *stream = NULL;
    int i = 0;

    if (!config || !group_name || group_name[0] == '\0')
        return 0;
    for (i = 0; i < config->video.stream_count; ++i)
    {
        stream = &config->video.streams[i];
        if (!stream->enabled)
            continue;
        if ((stream->enable_rtsp && strcmp(stream->rtsp_audio.encoder_group, group_name) == 0) ||
            (stream->enable_rtmp && strcmp(stream->rtmp_audio.encoder_group, group_name) == 0) ||
            (stream->enable_gb28181 && strcmp(stream->gb28181_audio.encoder_group, group_name) == 0) ||
            (stream->enable_webrtc && strcmp(stream->webrtc_audio.encoder_group, group_name) == 0))
            return 1;
    }
    return 0;
}

/**
 * @description: 初始化音频采集设备，并建立输出实际引用的去重编码组。
 */
static int init_gateway_audio(MediaGatewayCtx *ctx)
{
    AudioCaptureConfig audio_capture_config = {0};
    AudioEncoderParams encoder_params = {0};
    const MediaGatewayAudioEncoderGroupConfig *group = NULL;
    MediaGatewayAudioEncoderGroupStats *group_stats = NULL;
    AudioEncoderRuntimeGroupId group_id = AUDIO_ENCODER_INVALID_GROUP_ID;
    size_t unique_group_count = 0;
    size_t stats_index = 0;
    int reused = 0;
    int i = 0;

    if (ctx->config.audio.source.enabled)
    {
        audio_capture_config.device_name = ctx->config.audio.source.capture.device_name;
        audio_capture_config.sample_rate = ctx->config.audio.source.capture.sample_rate;
        audio_capture_config.channels = ctx->config.audio.source.capture.channels;
        audio_capture_config.format = ctx->config.audio.source.capture.format;
        audio_capture_config.period_frames = ctx->config.audio.source.capture.period_frames;
        audio_capture_config.buffer_periods = ctx->config.audio.source.capture.buffer_periods;
        audio_capture_config.mixer = ctx->config.audio.source.capture.mixer;
        if (audio_capture_init(&ctx->audio.capture, &audio_capture_config) != 0)
        {
            LOG_ERROR("init audio capture failed: device=%s rate=%d channels=%d",
                      ctx->config.audio.source.capture.device_name ? ctx->config.audio.source.capture.device_name : "unknown",
                      ctx->config.audio.source.capture.sample_rate,
                      ctx->config.audio.source.capture.channels);
            return -1;
        }
        ctx->audio.capture_ready = 1; /* 音频采集设备初始化成功 */
        ctx->config.audio.source.capture.sample_rate = ctx->audio.capture.config.sample_rate;
        ctx->config.audio.source.capture.channels = ctx->audio.capture.config.channels;
        ctx->config.audio.source.capture.period_frames = ctx->audio.capture.config.period_frames;

        if (audio_encoder_manager_create(&ctx->audio.encoder_manager) != 0)
        {
            LOG_ERROR("init_gateway_audio failed: create audio encoder manager");
            return -1;
        }

        /* 每个配置名先注册到 manager；相同参数会得到相同的运行时 group_id。 */
        for (i = 0; i < ctx->config.audio.source.encoder_group_count; ++i)
        {
            group = &ctx->config.audio.source.encoder_groups[i];
            if (!audio_encoder_group_is_referenced(&ctx->config, group->name))
            {
                LOG_INFO("audio encoder config skipped: index=%d name=%s reason=unreferenced", i, group->name);
                continue;
            }
            if (group->encoder.channels != ctx->audio.capture.config.channels &&
                !(ctx->audio.capture.config.channels == 2 && group->encoder.channels == 1))
            {
                LOG_ERROR("init_gateway_audio failed: group=%s unsupported negotiated channel conversion capture=%d encoder=%d",
                          group->name,
                          ctx->audio.capture.config.channels,
                          group->encoder.channels);
                return -1;
            }
            if (ctx->audio.capture.config.sample_rate < group->encoder.sample_rate ||
                ctx->audio.capture.config.sample_rate % group->encoder.sample_rate != 0)
            {
                LOG_ERROR("init_gateway_audio failed: group=%s unsupported negotiated rate conversion capture=%d encoder=%d",
                          group->name,
                          ctx->audio.capture.config.sample_rate,
                          group->encoder.sample_rate);
                return -1;
            }
            if (ctx->audio.capture.config.period_frames %
                    (ctx->audio.capture.config.sample_rate / group->encoder.sample_rate) != 0)
            {
                LOG_ERROR("init_gateway_audio failed: group=%s period_frames=%d is not aligned to negotiated rates capture=%d encoder=%d",
                          group->name,
                          ctx->audio.capture.config.period_frames,
                          ctx->audio.capture.config.sample_rate,
                          group->encoder.sample_rate);
                return -1;
            }
            if (group->encoder.channels == 1 &&
                (group->encoder.input_channel < 0 ||
                 group->encoder.input_channel >= ctx->audio.capture.config.channels))
            {
                LOG_ERROR("init_gateway_audio failed: group=%s input_channel=%d capture_channels=%d",
                          group->name,
                          group->encoder.input_channel,
                          ctx->audio.capture.config.channels);
                return -1;
            }
            memset(&encoder_params, 0, sizeof(encoder_params));
            encoder_params.codec = group->encoder.codec;
            encoder_params.sample_rate = group->encoder.sample_rate;
            encoder_params.channels = group->encoder.channels;
            encoder_params.max_samples_per_frame =
                ctx->audio.capture.config.period_frames /
                (ctx->audio.capture.config.sample_rate / group->encoder.sample_rate);
            encoder_params.input_channel = group->encoder.input_channel;
            if (group->encoder.codec == MEDIA_CODEC_AAC)
            {
                encoder_params.codec_params.aac.bitrate = group->encoder.aac.bitrate;
                encoder_params.codec_params.aac.object_type = group->encoder.aac.object_type;
            }
            else if (group->encoder.codec == MEDIA_CODEC_OPUS)
            {
                encoder_params.codec_params.opus.bitrate = group->encoder.opus.bitrate;
                encoder_params.codec_params.opus.complexity = group->encoder.opus.complexity;
                encoder_params.codec_params.opus.enable_vbr = group->encoder.opus.vbr;
                encoder_params.codec_params.opus.enable_fec = group->encoder.opus.fec;
                encoder_params.codec_params.opus.enable_dtx = group->encoder.opus.dtx;
                encoder_params.codec_params.opus.packet_loss_percent = group->encoder.opus.packet_loss_percent;
                encoder_params.codec_params.opus.application = group->encoder.opus.application;
            }
            group_id = AUDIO_ENCODER_INVALID_GROUP_ID;
            reused = 0;
            if (audio_encoder_manager_register(ctx->audio.encoder_manager,
                                               &encoder_params,
                                               &group_id,
                                               &reused) != 0)
            {
                LOG_ERROR("init_gateway_audio failed: register group index=%d name=%s codec=%d",
                          i,
                          group->name,
                          group->encoder.codec);
                return -1;
            }
            ctx->audio.encoder_group_ids[i] = group_id;
            stats_index = (size_t)(group_id - 1);
            if (stats_index >= MEDIA_GATEWAY_MAX_AUDIO_ENCODER_GROUPS)
            {
                LOG_ERROR("init_gateway_audio failed: runtime group id out of range group_id=%llu max=%d",
                          (unsigned long long)group_id,
                          MEDIA_GATEWAY_MAX_AUDIO_ENCODER_GROUPS);
                return -1;
            }
            if (!reused)
            {
                group_stats = &ctx->metrics.throughput.audio_groups[stats_index];
                memset(group_stats, 0, sizeof(*group_stats));
                snprintf(group_stats->name, sizeof(group_stats->name), "%s", group->name);
                group_stats->group_id = group_id;
                group_stats->codec = group->encoder.codec;
                group_stats->sample_rate = group->encoder.sample_rate;
                group_stats->channels = group->encoder.channels;
            }
            LOG_INFO("audio encoder config registered: index=%d name=%s runtime_group=%llu reused=%d codec=%d rate=%d channels=%d input_channel=%d",
                     i,
                     group->name,
                     (unsigned long long)group_id,
                     reused,
                     group->encoder.codec,
                     group->encoder.sample_rate,
                     group->encoder.channels,
                     group->encoder.input_channel);
        }
        unique_group_count = audio_encoder_manager_group_count(ctx->audio.encoder_manager);
        if (unique_group_count == 0)
        {
            LOG_ERROR("init_gateway_audio failed: no runtime audio encoder group");
            return -1;
        }
        ctx->metrics.throughput.audio_group_count = unique_group_count;
        ctx->audio.encoder_ready = 1;
        LOG_INFO("audio pipeline configured: device=%s rate=%d capture_channels=%d period_frames=%d configured_groups=%d unique_groups=%zu",
                 ctx->audio.capture.config.device_name ? ctx->audio.capture.config.device_name : "unknown",
                 ctx->audio.capture.config.sample_rate,
                 ctx->audio.capture.config.channels,
                 ctx->audio.capture.config.period_frames,
                 ctx->config.audio.source.encoder_group_count,
                 unique_group_count);
    }
    return 0;
}

/**
 * @description: 创建并启动浏览器到设备的双向语音模块。
 */
static int init_gateway_audio_talkback(MediaGatewayCtx *ctx)
{
    MediaResult result = MEDIA_OK;

    if (!ctx->config.audio.talkback.enabled)
    {
        LOG_WARN("audio talkback disabled in config; gateway continues without talkback");
        return 0;
    }

    result = audio_talkback_init(&ctx->config.audio.talkback.module);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("init gateway audio talkback failed: init result=%d", result);
        return -1;
    }
    LOG_INFO("audio talkback configured: device=%s rate=%d decoder_channels=%d playback_channels=%d",
             ctx->config.audio.talkback.module.playback_device,
             ctx->config.audio.talkback.module.sample_rate,
             ctx->config.audio.talkback.module.decoder_channels,
             ctx->config.audio.talkback.module.playback_channels);
    return 0;
}

/**
 * @description: 按已启用的 WebRTC 输出创建网关共享运行时。
 *
 * 本函数只负责运行时准备，不启动云端连接。每路云端输出需要在
 * start_outputs 阶段先登记 stream_id，之后才能建立共享设备连接。
 */
static int init_gateway_webrtc_runtime(MediaGatewayCtx *ctx)
{
    int i = 0;
    int has_webrtc = 0;
    MediaResult result = MEDIA_OK;

    if (!ctx)
    {
        LOG_ERROR("init_gateway_webrtc_runtime failed: ctx is NULL");
        return -1;
    }

    for (i = 0; i < ctx->config.video.stream_count; ++i)
    {
        if (!ctx->config.video.streams[i].enabled || !ctx->config.video.streams[i].enable_webrtc)
            continue;

        has_webrtc = 1;
    }
    if (!has_webrtc)
        return 0;

    /*
     * 所有 WebRTC 输出共用一份 ICE 配置和云端设备连接。
     */
    result = media_output_webrtc_runtime_create(&ctx->config.output.webrtc_shared,
                                                &ctx->output.webrtc_runtime);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("init_gateway_webrtc_runtime failed: create runtime result=%d",
                  result);
        return -1;
    }
    return 0;
}

/**
 * @description: 所有云端码流登记完成后启动 WebRTC 共享运行时。
 */
static int start_gateway_webrtc_runtime(MediaGatewayCtx *ctx)
{
    MediaResult result = MEDIA_OK;

    if (!ctx)
    {
        LOG_ERROR("start_gateway_webrtc_runtime failed: ctx is NULL");
        return -1;
    }
    if (!ctx->output.webrtc_runtime)
        return 0;

    result = media_output_webrtc_runtime_start(ctx->output.webrtc_runtime);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("start_gateway_webrtc_runtime failed: start runtime result=%d",
                  result);
        return -1;
    }
    return 0;
}

/**
 * @description: 创建并启动全部输出通道。
 */
static int init_gateway_outputs(MediaGatewayCtx *ctx)
{
    /*
     * WebRTC 输出在 setup/start 阶段借用共享运行时并登记 stream_id，
     * 因此共享运行时必须先创建、后连接。
     */
    if (init_gateway_webrtc_runtime(ctx) != 0)
    {
        LOG_ERROR("init_gateway_outputs failed: init WebRTC runtime");
        return -1;
    }
    if (setup_outputs(ctx) != 0)
    {
        LOG_ERROR("init_gateway_outputs failed: setup outputs");
        return -1;
    }
    if (start_outputs(ctx) != 0)
    {
        LOG_ERROR("init_gateway_outputs failed: start outputs");
        return -1;
    }
    /* 启动webRTC信令客户端 */
    if (start_gateway_webrtc_runtime(ctx) != 0)
    {
        LOG_ERROR("init_gateway_outputs failed: start WebRTC runtime");
        return -1;
    }
    return 0;
}

/**
 * @description: 按依赖顺序停止并释放全部输出资源。
 *
 * 共享信令回调可能访问 WebRTC 输出，因此必须先停止共享连接，再释放
 * 各输出通道；所有借用者销毁后，最后释放共享运行时。
 */
static void deinit_gateway_outputs(MediaGatewayCtx *ctx)
{
    if (!ctx)
        return;

    if (ctx->output.webrtc_runtime)
        media_output_webrtc_runtime_stop(ctx->output.webrtc_runtime);

    stop_outputs(ctx);
    deinit_outputs(ctx);

    if (ctx->output.webrtc_runtime)
    {
        media_output_webrtc_runtime_destroy(ctx->output.webrtc_runtime);
        ctx->output.webrtc_runtime = NULL;
    }
}

/**
 * @description: 按配置打开本地录像文件。
 */
static int init_gateway_record_file(MediaGatewayCtx *ctx)
{
    if (ctx->config.system.record.file_path && ctx->config.system.record.file_path[0] != '\0')
    {
        ctx->record_fp = fopen(ctx->config.system.record.file_path, "ab");
        if (!ctx->record_fp)
        {
            LOG_ERROR("init gateway record file failed: open record file path=%s errno=%d(%s)",
                      ctx->config.system.record.file_path,
                      errno,
                      strerror(errno));
            return -1;
        }
    }
    return 0;
}

/**
 * @description: 初始化运行期统计和 benchmark 窗口。
 */
static int init_gateway_runtime_stats(MediaGatewayCtx *ctx)
{
    MediaResult stats_ret = MEDIA_OK;
    int stream_idx = 0;

    if (!ctx)
    {
        LOG_ERROR("init_gateway_runtime_stats failed: ctx is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }

    for (stream_idx = 0; stream_idx < MEDIA_GATEWAY_MAX_STREAMS; ++stream_idx)
    {
        stats_ret = media_gateway_video_pipeline_stats_init(
            &ctx->metrics.video_pipeline[stream_idx]);
        if (stats_ret != MEDIA_OK)
        {
            LOG_ERROR("init_gateway_runtime_stats failed: init video stats stream=%d ret=%d",
                      stream_idx,
                      stats_ret);
            return stats_ret;
        }
    }
    __atomic_store_n(&ctx->running, 1, __ATOMIC_RELEASE);
    ctx->metrics.throughput.last_ts_us = media_gateway_get_now_us();
    ctx->metrics.benchmark.enable = ctx->config.system.bench.enabled ? 1 : 0;
    ctx->metrics.benchmark.sample_every = ctx->config.system.bench.sample_every;
    ctx->metrics.benchmark.print_interval_sec = ctx->config.system.bench.print_interval_sec;
    if (ctx->metrics.benchmark.sample_every <= 0)
        ctx->metrics.benchmark.sample_every = DEFAULT_BENCH_SAMPLE_EVERY;
    if (ctx->metrics.benchmark.print_interval_sec <= 0)
        ctx->metrics.benchmark.print_interval_sec = DEFAULT_BENCH_PRINT_INTERVAL_SEC;
    ctx->metrics.benchmark.last_ts_us = ctx->metrics.throughput.last_ts_us;
    LOG_INFO("[CFG] bench enable=%d sample_every=%d print_interval_sec=%d",
             ctx->metrics.benchmark.enable,
             ctx->metrics.benchmark.sample_every,
             ctx->metrics.benchmark.print_interval_sec);
    media_gateway_bench_reset_window(ctx);
    return MEDIA_OK;
}

/**
 * @description: 初始化 media gateway 上下文和所有长期持有的资源。
 */
int media_gateway_init(MediaGatewayCtx *ctx, const MediaGatewayConfig *config)
{
    if (!ctx)
    {
        LOG_ERROR("ctx is NULL");
        return -1;
    }
    if (init_gateway_base(ctx, config) != 0)
    {
        LOG_ERROR("init gateway base");
        return -1;
    }
    /* 在调试和退出线程启动前创建通知 fd，释放时先回收所有通知方。 */
    ctx->control_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ctx->control_event_fd < 0)
    {
        LOG_ERROR("media_gateway_init failed: control eventfd errno=%d(%s)", errno, strerror(errno));
        goto fail;
    }
    ctx->control_event_ready = 1;
    /* 初始化ISP控制 */
    if (init_gateway_isp(ctx) != 0)
    {
        LOG_ERROR("init gateway ISP");
        goto fail;
    }
    if (init_gateway_captures(ctx) != 0)
    {
        LOG_ERROR("init gateway captures");
        goto fail;
    }
    if (configure_gateway_sensor_fps(ctx) != MEDIA_OK)
    {
        LOG_ERROR("init gateway sensor fps");
        goto fail;
    }
    if (init_gateway_video_encoders(ctx) != 0)
    {
        LOG_ERROR("init gateway video encoders");
        goto fail;
    }
    /* 初始化音频采集设备和音频编码器 */
    if (init_gateway_audio(ctx) != 0)
    {
        LOG_ERROR("init gateway audio");
        goto fail;
    }
    if (init_gateway_audio_talkback(ctx) != 0)
    {
        LOG_ERROR("init gateway audio talkback");
        goto fail;
    }
    if (init_gateway_outputs(ctx) != 0)
    {
        LOG_ERROR("init gateway outputs");
        goto fail;
    }
    if (init_gateway_record_file(ctx) != 0)
    {
        LOG_ERROR("init gateway record file");
        goto fail;
    }

    if (init_gateway_runtime_stats(ctx) != MEDIA_OK)
    {
        LOG_ERROR("media_gateway_init failed: init runtime stats");
        goto fail;
    }

    /* 初始化调试命令 */
    if (media_gateway_debug_register_debug_commands(ctx) != 0)
        LOG_WARN("warning: register shell commands failed");
    return 0;

fail:
    LOG_ERROR("rollback: deinit partially initialized resources");
    media_gateway_deinit(ctx);
    return -1;
}

/**
 * @description: 启动 run 生命周期内的视频采集帧源。
 */
static int start_run_frame_sources(MediaGatewayCtx *ctx, MediaGatewayRunResources *res)
{
    int source_idx = 0;

    for (source_idx = 0; source_idx < ctx->config.input.capture_source_count; ++source_idx)
    {
        if (!ctx->video.captures[source_idx].ready)
            continue;
        if (media_frame_source_init(&res->frame_sources[source_idx],
                                    &ctx->video.captures[source_idx].capture,
                                    ctx->config.input.capture_sources[source_idx].name,
                                    ctx->config.system.runtime.capture_retry_ms,
                                    ctx->config.system.runtime.max_consecutive_failures,
                                    source_idx,
                                    &res->result_queue) != 0)
        {
            LOG_ERROR("media_gateway_run failed: init frame source source=%d", source_idx);
            return -1;
        }
        res->frame_source_inited[source_idx] = 1;
        if (media_frame_source_start(&res->frame_sources[source_idx]) != 0)
        {
            LOG_ERROR("media_gateway_run failed: start frame source source=%d", source_idx);
            return -1;
        }
        res->frame_source_started[source_idx] = 1;
    }
    return 0;
}

/**
 * @description: 启动 run 生命周期内的音频采集帧源。
 */
static int start_run_audio_source(MediaGatewayCtx *ctx, MediaGatewayRunResources *res)
{
    if (ctx->config.audio.source.enabled && ctx->audio.capture_ready)
    {
        if (audio_frame_source_init(&res->audio_source,
                                    &ctx->audio.capture,
                                    ctx->config.audio.source.runtime.source_slots,
                                    ctx->config.audio.source.runtime.retry_ms,
                                    ctx->config.audio.source.runtime.max_consecutive_failures) != 0)
        {
            LOG_ERROR("media_gateway_run failed: init audio frame source");
            return -1;
        }
        res->audio_source_inited = 1;
        if (audio_frame_source_start(&res->audio_source) != 0)
        {
            LOG_ERROR("media_gateway_run failed: start audio frame source");
            return -1;
        }
    }
    return 0;
}

/**
 * @brief 非阻塞向指定编码线程投递设置帧率命令。
 */
static int submit_encoder_fps_command(MediaGatewayRunResources *res,
                                      int stream_idx,
                                      uint64_t request_id,
                                      int target_fps)
{
    MediaSetFpsRequest request = {0};
    ThreadMessage command = {0};
    int ret = 0;

    if (!res || stream_idx < 0 || stream_idx >= MEDIA_GATEWAY_MAX_STREAMS ||
        request_id == 0 || target_fps <= 0)
    {
        LOG_ERROR("submit_encoder_fps_command failed: res=%p stream=%d request=%" PRIu64 " target=%d",
                  (void *)res,
                  stream_idx,
                  request_id,
                  target_fps);
        return -1;
    }

    /*
     * payload 位于当前函数栈上，但 push_copy 会在返回前深拷贝数据，
     * 因此命令投递成功后无需延长 request 的生命周期。
     */
    request.target_fps = target_fps;
    command.type = MEDIA_CONTROL_MESSAGE_SET_FPS;
    command.request_id = request_id;
    command.endpoint_type = MEDIA_CONTROL_ENDPOINT_ENCODER;
    command.endpoint_index = stream_idx;
    command.data = &request;
    command.data_size = sizeof(request);
    ret = media_gateway_pipeline_submit_video_command(&res->pipeline,
                                                      stream_idx,
                                                      &command);
    if (ret != 0)
    {
        LOG_ERROR("submit_encoder_fps_command failed: submit stream=%d request=%" PRIu64 " target=%d ret=%d",
                  stream_idx,
                  request_id,
                  target_fps,
                  ret);
    }
    /* 本函数只负责非阻塞投递，MPP 配置由对应编码线程执行。 */
    return ret;
}

/**
 * @brief 非阻塞向指定编码线程投递完整编码运行参数命令。
 * 联合控制器使用该接口一次性下发 fps、码率、GOP、RC 和 QP。
 */
static int submit_encoder_params_command(MediaGatewayRunResources *res,
                                          int stream_idx,
                                          uint64_t request_id,
                                          const MediaVideoEncodeParams *params)
{
    MediaSetVideoEncodeParamsRequest request = {0};
    ThreadMessage command = {0};
    int ret = 0;

    if (!res || stream_idx < 0 || stream_idx >= MEDIA_GATEWAY_MAX_STREAMS ||
        request_id == 0 || !params || params->fps <= 0 ||
        params->bitrate <= 0 || params->gop <= 0)
    {
        LOG_ERROR("submit_encoder_params_command failed: res=%p stream=%d request=%" PRIu64 " params=%p",
                  (void *)res,
                  stream_idx,
                  request_id,
                  (const void *)params);
        return -1;
    }

    request.params = *params;
    command.type = MEDIA_CONTROL_MESSAGE_SET_VIDEO_ENCODE_PARAMS;
    command.request_id = request_id;
    command.endpoint_type = MEDIA_CONTROL_ENDPOINT_ENCODER;
    command.endpoint_index = stream_idx;
    command.data = &request;
    command.data_size = sizeof(request);
    ret = media_gateway_pipeline_submit_video_command(&res->pipeline,
                                                      stream_idx,
                                                      &command);
    if (ret != 0)
    {
        LOG_ERROR("submit_encoder_params_command failed: submit stream=%d request=%" PRIu64 " fps=%d bitrate=%d gop=%d ret=%d",
                  stream_idx,
                  request_id,
                  params->fps,
                  params->bitrate,
                  params->gop,
                  ret);
    }
    return ret;
}

/**
 * @brief 非阻塞向第一个视频采集线程投递设置帧率命令。
 */
static int submit_sensor_fps_command(MediaGatewayRunResources *res,
                                     uint64_t request_id,
                                     int target_fps)
{
    MediaSetFpsRequest request = {0};
    ThreadMessage command = {0};
    int ret = 0;

    if (!res || request_id == 0 || target_fps <= 0 ||
        !res->frame_source_inited[0] || !res->frame_source_started[0])
    {
        LOG_ERROR("submit_sensor_fps_command failed: res=%p request=%" PRIu64 " target=%d inited=%d started=%d",
                  (void *)res,
                  request_id,
                  target_fps,
                  res ? res->frame_source_inited[0] : 0,
                  res ? res->frame_source_started[0] : 0);
        return -1;
    }

    /*
     * 当前动态帧率策略只控制 capture source 0。命令参数由消息队列深拷贝，
     * 实际 VIDIOC_S_PARM 调用在采集线程的两次取帧操作之间执行。
     */
    request.target_fps = target_fps;
    command.type = MEDIA_CONTROL_MESSAGE_SET_FPS;
    command.request_id = request_id;
    command.endpoint_type = MEDIA_CONTROL_ENDPOINT_CAPTURE;
    command.endpoint_index = 0;
    command.data = &request;
    command.data_size = sizeof(request);
    ret = media_frame_source_submit_command(&res->frame_sources[0], &command);
    if (ret != 0)
    {
        LOG_ERROR("submit_sensor_fps_command failed: submit request=%" PRIu64 " target=%d ret=%d",
                  request_id,
                  target_fps,
                  ret);
    }
    /* 返回值只表示命令是否成功入队，不表示 Sensor 已经完成切换。 */
    return ret;
}

/**
 * @brief 投递当前事务中尚未成功的编码器控制命令。
 */
static void submit_pending_encoder_control_commands(MediaGatewayCtx *ctx,
                                                MediaGatewayRunResources *res,
                                                uint32_t retry_mask)
{
    MediaGatewayVideoControlTransition *transition = NULL;
    MediaGatewayStreamConfig *stream_cfg = NULL;
    const MediaVideoEncodeParams *params = NULL;
    uint32_t bit = 0;
    int stream_idx = 0;
    int submit_ret = 0;

    if (!ctx || !res)
    {
        LOG_ERROR("submit_pending_encoder_control_commands failed: ctx=%p res=%p retry_mask=0x%x",
                  (void *)ctx,
                  (void *)res,
                  retry_mask);
        return;
    }

    transition = &res->video_control_transition;
    /*
     * 每轮投递前重新构造 pending/failed 集合。success_mask 保留此前已经
     * 成功的编码器，重试时无需再次配置这些编码器。
     */
    transition->encoder_pending_mask = 0;
    transition->encoder_failed_mask = 0;
    for (stream_idx = 0;
         stream_idx < ctx->config.video.stream_count && stream_idx < MEDIA_GATEWAY_MAX_STREAMS;
         ++stream_idx)
    {
        bit = 1U << stream_idx;
        stream_cfg = &ctx->config.video.streams[stream_idx];
        if (!stream_cfg->enabled || stream_cfg->source_index != 0 ||
            !ctx->video.streams[stream_idx].encoder_ready)
            continue;
        /*
         * retry_mask 为 0 表示首次投递全部相关编码器；非 0 时只投递上轮
         * 失败的编码器，避免重复配置已经成功的流。
         */
        if (retry_mask != 0 && (retry_mask & bit) == 0)
            continue;

        params = &ctx->policy.adaptive.encode_params.target[stream_idx];
        if ((ctx->config.policy.network_encode.enabled ||
             __atomic_load_n(&ctx->policy.adaptive.encode_params.manual_bitrate_enabled[stream_idx], __ATOMIC_ACQUIRE) ||
             __atomic_load_n(&ctx->policy.adaptive.encode_params.manual_bitrate_pending[stream_idx], __ATOMIC_ACQUIRE)) &&
            params && params->fps > 0 && params->bitrate > 0 && params->gop > 0)
        {
            submit_ret = submit_encoder_params_command(res,
                                                        stream_idx,
                                                        transition->request_id,
                                                        params);
        }
        else
        {
            submit_ret = submit_encoder_fps_command(res,
                                                    stream_idx,
                                                    transition->request_id,
                                                    transition->target_fps);
        }
        if (submit_ret == 0)
        {
            /* 入队成功后等待该编码线程通过统一结果队列回传执行结果。 */
            transition->encoder_pending_mask |= bit;
        }
        else
        {
            transition->encoder_failed_mask |= bit;
            LOG_ERROR("submit_pending_encoder_control_commands failed: stream=%d request=%" PRIu64 " target=%d ret=%d",
                      stream_idx,
                      transition->request_id,
                      transition->target_fps,
                      submit_ret);
        }
    }
    /*
     * 命令入队失败也视为该编码器本轮失败。设置统一退避时间，避免主循环
     * 每次迭代都立即重试并持续刷日志或占用队列。
     */
    if (transition->encoder_failed_mask != 0)
    {
        transition->retry_after_ts_us = media_gateway_get_now_us() +
                                        (uint64_t)MEDIA_GATEWAY_COMMAND_RETRY_MS * 1000ULL;
    }
}

/**
 * @brief 在整条链路确认成功后提交视频控制事务状态。
 */
static void commit_video_control_transition(MediaGatewayCtx *ctx,
                                  MediaGatewayRunResources *res)
{
    MediaGatewayVideoControlTransition *transition = NULL;
    int old_fps = 0;
    int stream_idx = 0;
    int manual_enabled = 0;
    int desired_bitrate = 0;

    if (!ctx || !res)
    {
        LOG_ERROR("commit_video_control_transition failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return;
    }

    transition = &res->video_control_transition;
    /*
     * 只有编码器阶段全部返回、且没有失败项时才能提交全链路状态。
     * 该校验防止调用顺序错误导致 current_fps 提前变化。
     */
    if (transition->phase != MEDIA_GATEWAY_FPS_TRANSITION_ENCODERS_PENDING ||
        transition->target_fps <= 0 ||
        transition->encoder_pending_mask != 0 ||
        transition->encoder_failed_mask != 0)
    {
        LOG_ERROR("commit_video_control_transition failed: phase=%d target=%d pending=0x%x failed=0x%x request=%" PRIu64,
                  transition->phase,
                  transition->target_fps,
                  transition->encoder_pending_mask,
                  transition->encoder_failed_mask,
                  transition->request_id);
        return;
    }

    /*
     * 此处提交的是“整条受控链路已经一致”的 FPS。Sensor 和各编码器的
     * 实际硬件配置此前已由各自 worker 完成。
     */
    old_fps = ctx->policy.light_fps.current_fps;
    ctx->policy.light_fps.current_fps = transition->target_fps;
    if (old_fps != transition->target_fps)
        ctx->policy.light_fps.last_switch_ts_us = media_gateway_get_now_us();
    LOG_WARN("[VIDEO_CONTROL] async transition completed old=%d new=%d request=%" PRIu64,
             old_fps,
             transition->target_fps,
             transition->request_id);
    /*
     * 仅当当前配置已经等于最新手动目标时才清除 pending。若 Shell 在旧事务执行期间
     * 又发布了新值，则保留 pending，让主循环继续发起下一次参数事务。
     */
    for (stream_idx = 0; stream_idx < MEDIA_GATEWAY_MAX_STREAMS; ++stream_idx)
    {
        manual_enabled = __atomic_load_n(
            &ctx->policy.adaptive.encode_params.manual_bitrate_enabled[stream_idx],
            __ATOMIC_ACQUIRE);
        desired_bitrate = manual_enabled
                              ? __atomic_load_n(
                                    &ctx->policy.adaptive.encode_params.manual_bitrate_bps[stream_idx],
                                    __ATOMIC_RELAXED)
                              : ctx->policy.adaptive.encode_params.base[stream_idx].bitrate;
        if (ctx->config.video.streams[stream_idx].bitrate == desired_bitrate)
        {
            __atomic_store_n(&ctx->policy.adaptive.encode_params.manual_bitrate_pending[stream_idx],
                             0,
                             __ATOMIC_RELEASE);
        }
    }
    /* 提交完成后清理事务位图，使状态机可以接受下一次目标切换。 */
    transition->phase = MEDIA_GATEWAY_FPS_TRANSITION_IDLE;
    transition->encoder_pending_mask = 0;
    transition->encoder_success_mask = 0;
    transition->encoder_failed_mask = 0;
    transition->retry_after_ts_us = 0;
}

/**
 * @brief 处理一条 worker 控制命令执行结果。
 */
static void handle_fps_command_result(MediaGatewayCtx *ctx,
                                      MediaGatewayRunResources *res,
                                      const ThreadMessage *result)
{
    MediaGatewayVideoControlTransition *transition = NULL;
    uint32_t bit = 0;

    /*
     * 结果处理运行在 gateway 主循环线程中。worker 只负责执行命令并回传结果，
     * 所有事务阶段和编码器位图均由本线程更新，因此这里不需要额外加锁。
     */
    if (!ctx || !res || !result)
    {
        LOG_ERROR("handle_fps_command_result failed: ctx=%p res=%p result=%p",
                  (void *)ctx,
                  (void *)res,
                  (const void *)result);
        return;
    }
    transition = &res->video_control_transition;

    /*
     * request_id 用于关联命令与结果。事务重试或下一次切换开始后，旧 worker
     * 结果可能延迟到达，必须丢弃，避免旧结果修改当前事务状态。
     */
    if (result->request_id != transition->request_id)
    {
        LOG_ERROR("[VIDEO_CONTROL] ignore stale result request=%" PRIu64 " current_request=%" PRIu64
                 " endpoint_type=%u endpoint_index=%d",
                 result->request_id,
                 transition->request_id,
                 result->endpoint_type,
                 result->endpoint_index);
        return;
    }
    /* 统一结果队列未来可能承载其他控制命令，此函数只处理帧率或完整编码运行参数结果。 */
    if (result->type != MEDIA_CONTROL_MESSAGE_SET_FPS &&
        result->type != MEDIA_CONTROL_MESSAGE_SET_VIDEO_ENCODE_PARAMS)
    {
        LOG_ERROR("[VIDEO_CONTROL] ignore unexpected result type=%u request=%" PRIu64
                 " expected_type=%u/%u",
                 result->type,
                 result->request_id,
                 MEDIA_CONTROL_MESSAGE_SET_FPS,
                 MEDIA_CONTROL_MESSAGE_SET_VIDEO_ENCODE_PARAMS);
        return;
    }

    /*
     * 第一阶段等待采集线程修改 Sensor FPS。
     * Sensor 失败时不能继续修改编码器，否则会造成采集帧率与编码帧率不一致；
     * 事务退回 IDLE，并设置退避时间，由 drive 函数稍后重新发起完整事务。
     */
    if (transition->phase == MEDIA_GATEWAY_FPS_TRANSITION_SENSOR_PENDING &&
        result->endpoint_type == MEDIA_CONTROL_ENDPOINT_CAPTURE &&
        result->endpoint_index == 0)
    {
        if (result->status != 0)
        {
            LOG_ERROR("[VIDEO_CONTROL] sensor async apply failed target=%d request=%" PRIu64,
                      transition->target_fps,
                      transition->request_id);
            /* Sensor 切换失败后恢复原帧率的 AE 曝光约束，避免控制目标长期不一致。 */
            if (apply_gateway_isp_ae_fps_constraint(ctx, ctx->policy.light_fps.current_fps) != MEDIA_OK)
            {
                LOG_ERROR("[VIDEO_CONTROL] rollback AE constraint after sensor failure failed current=%d request=%" PRIu64,
                          ctx->policy.light_fps.current_fps,
                          transition->request_id);
            }
            transition->phase = MEDIA_GATEWAY_FPS_TRANSITION_IDLE;
            transition->retry_after_ts_us = media_gateway_get_now_us() +
                                            (uint64_t)MEDIA_GATEWAY_COMMAND_RETRY_MS * 1000ULL;
            return;
        }

        /*
         * Sensor 已切换成功，进入编码器阶段。初次投递 retry_mask 为 0，
         * 表示向所有启用且绑定 source 0 的编码器发送控制命令。
         */
        transition->phase = MEDIA_GATEWAY_FPS_TRANSITION_ENCODERS_PENDING;
        transition->encoder_success_mask = 0;
        submit_pending_encoder_control_commands(ctx, res, 0);
        return;
    }

    /*
     * 非 Sensor 结果必须是编码器阶段的合法编码线程结果。
     * 端点类型、下标或事务阶段不匹配时，不允许更新任何位图。
     */
    if (transition->phase != MEDIA_GATEWAY_FPS_TRANSITION_ENCODERS_PENDING ||
        result->endpoint_type != MEDIA_CONTROL_ENDPOINT_ENCODER ||
        result->endpoint_index < 0 ||
        result->endpoint_index >= MEDIA_GATEWAY_MAX_STREAMS)
    {
        LOG_ERROR("[VIDEO_CONTROL] ignore result with unexpected state phase=%d endpoint_type=%u endpoint_index=%d request=%" PRIu64,
                  transition->phase,
                  result->endpoint_type,
                  result->endpoint_index,
                  result->request_id);
        return;
    }

    /*
     * 每个编码器使用一个 bit 记录状态：
     * pending_mask 表示仍在等待结果，success_mask 表示已经成功，
     * failed_mask 表示执行失败、后续需要重试。
     */
    bit = 1U << result->endpoint_index;
    /*
     * pending 位已经清除，说明该编码器结果已处理，或者本次事务从未向它
     * 投递命令。忽略重复/非请求结果，避免重复修改事务状态。
     */
    if ((transition->encoder_pending_mask & bit) == 0)
    {
        LOG_ERROR("[VIDEO_CONTROL] ignore duplicate or unsolicited encoder result stream=%d request=%" PRIu64
                  " pending_mask=0x%x",
                  result->endpoint_index,
                  result->request_id,
                 transition->encoder_pending_mask);
        return;
    }

    /* 收到结果后先清除 pending，再根据 worker 返回状态记录成功或失败。 */
    transition->encoder_pending_mask &= ~bit;
    if (result->status == 0)
    {
        transition->encoder_success_mask |= bit;
    }
    else
    {
        /*
         * 编码器失败不会回滚已经成功的 Sensor 和其他编码器。
         * 记录失败位并设置退避时间，drive 函数后续只重试 failed_mask 中的流。
         */
        transition->encoder_failed_mask |= bit;
        transition->retry_after_ts_us = media_gateway_get_now_us() +
                                        (uint64_t)MEDIA_GATEWAY_COMMAND_RETRY_MS * 1000ULL;
        LOG_ERROR("[VIDEO_CONTROL] encoder async apply failed stream=%d target=%d request=%" PRIu64,
                  result->endpoint_index,
                  transition->target_fps,
                  transition->request_id);
    }
}

/**
 * @brief 非阻塞处理 worker 回传结果，并限制单次处理数量。
 */
static void drain_worker_results(MediaGatewayCtx *ctx,
                                 MediaGatewayRunResources *res)
{
    ThreadMessage result = {0};
    int pop_ret = 0;
    int result_count = 0;

    if (!ctx || !res || !res->result_queue_inited)
    {
        LOG_ERROR("drain_worker_results failed: ctx=%p res=%p result_queue_inited=%d",
                  (void *)ctx,
                  (void *)res,
                  res ? res->result_queue_inited : 0);
        return;
    }

    /*
     * 结果队列是多生产者、单消费者模型：采集线程和各编码线程负责 push，
     * gateway 主循环负责 try_pop。使用非阻塞读取，结果未到达时立即返回。
     */
    while (result_count < MEDIA_GATEWAY_MAX_RESULTS_PER_LOOP)
    {
        pop_ret = thread_message_queue_try_pop(&res->result_queue, &result);
        if (pop_ret < 0)
        {
            if (pop_ret != MEDIA_ERR_STOPPED)
            {
                LOG_ERROR("drain_worker_results failed: pop result ret=%d processed=%d",
                          pop_ret,
                          result_count);
            }
            break;
        }
        if (pop_ret == 0)
            break;

        /*
         * 先处理结果，再释放 pop 转移给本线程的动态 payload。
         * 单轮限制处理数量，避免结果积压时长时间占用帧调度主循环。
         */
        handle_fps_command_result(ctx, res, &result);
        thread_message_release(&result);
        result_count++;
    }
}

/**
 * @brief 因策略目标变化取消尚未完成的视频控制事务。
 *
 * 视频控制命令可能因为 Sensor 或编码器临时失败而进入重试。如果重试期间策略目标已经变化，
 * 继续执行旧事务会导致硬件恢复后先切到旧目标、再切到新目标，形成一次不必要的波动。
 * 因此未完成事务发现目标变化时必须作废。
 *
 * 取消事务时只清理 gateway 侧状态，不尝试从 worker 队列中删除已投递命令：
 * 1. 已经入队的旧命令可能正在被 worker 执行，跨线程删除反而会引入复杂同步；
 * 2. 后续新事务会分配新的 request_id，旧结果回到统一结果队列时会被 request_id 过滤；
 * 3. 状态机回到 IDLE 后，会按最新 target_fps 重新发起完整 Sensor -> Encoder 切换。
 *
 * @param ctx gateway 上下文，用于读取最新策略目标。
 * @param res 当前 run 生命周期资源，保存未完成事务状态。
 */
static void cancel_video_control_transition_for_target_change(MediaGatewayCtx *ctx,
                                                    MediaGatewayRunResources *res)
{
    MediaGatewayVideoControlTransition *transition = NULL;
    int old_target_fps = 0;
    int new_target_fps = 0;

    if (!ctx || !res)
    {
        LOG_ERROR("cancel_video_control_transition_for_target_change failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return;
    }

    transition = &res->video_control_transition;
    if (transition->phase == MEDIA_GATEWAY_FPS_TRANSITION_IDLE)
        return;

    old_target_fps = transition->target_fps;
    new_target_fps = adaptive_effective_target_fps(ctx);
    if (old_target_fps == new_target_fps)
        return;

    LOG_WARN("[VIDEO_CONTROL] cancel pending transition because target changed old_target=%d new_target=%d request=%" PRIu64 " phase=%d pending=0x%x failed=0x%x",
             old_target_fps,
             new_target_fps,
             transition->request_id,
             transition->phase,
             transition->encoder_pending_mask,
             transition->encoder_failed_mask);

    /*
     * 保留 request_id 不变，等待下一次启动新事务时再递增。
     * 这样旧 worker 结果在新事务启动前也不会被误处理：phase 已经回到 IDLE，
     * handle_fps_command_result 会因阶段/端点不匹配而忽略。
     */
    transition->phase = MEDIA_GATEWAY_FPS_TRANSITION_IDLE;
    transition->target_fps = 0;
    transition->encoder_pending_mask = 0;
    transition->encoder_success_mask = 0;
    transition->encoder_failed_mask = 0;
    transition->retry_after_ts_us = 0;
}

/**
 * @brief 驱动运行期视频控制异步切换事务。
 *
 * 本函数由 process_gateway_control_and_stats 调用，是亮度帧率策略、网络自适应策略与资源工作线程之间
 * 的异步协调器。函数本身只读取状态、收集结果和投递命令，不直接调用
 * V4L2 ioctl 或 MPP control，因此不会因硬件配置操作阻塞主循环的帧调度。
 *
 * 状态机执行顺序：
 * 1. 非阻塞读取采集线程和编码线程回传的命令执行结果；
 * 2. Sensor 切换成功后，再向 source_index 为 0 的相关编码线程投递 FPS 或完整编码参数命令；
 * 3. 等待所有相关编码器返回结果，全部成功后提交 current_fps；
 * 4. 未完成事务期间如果策略 target_fps 已变化，取消旧事务并按最新目标重新发起；
 * 5. 某路编码器失败时，只在退避时间到达后重试失败的编码器；
 * 6. 空闲状态下发现 target_fps 与 current_fps 不同时，创建新的 request_id，
 *    并首先向采集线程投递 Sensor FPS 切换命令；
 * 7. 空闲状态下只有网络侧编码参数变化时，跳过 Sensor，直接向编码线程投递完整编码参数命令。
 *
 * 同一时间只允许一个视频控制事务处于执行状态。request_id 用于过滤上一事务
 * 延迟到达的旧结果，pending/success/failed 位图用于记录各编码器执行状态。
 *
 * @param ctx gateway 上下文，提供融合后的控制目标和当前已提交状态。
 * @param res 当前 run 生命周期资源，保存命令队列、结果队列和事务状态。
 */
static void media_gateway_apply_adaptive_video_source_and_encoder_controls(MediaGatewayCtx *ctx,
                                                                           MediaGatewayRunResources *res)
{
    MediaGatewayVideoControlTransition *transition = NULL;
    MediaVideoEncodeCapability video_capability = {0};
    MediaVideoCapabilityValidation video_validation = {0};
    MediaResult capability_result = MEDIA_ERR;
    uint64_t now_us = 0;
    uint32_t retry_mask = 0;
    int target_fps = 0;
    int need_params_apply = 0;
    int need_sensor_fps = 0;
    int submit_ret = 0;
    int manual_bitrate_work = 0;
    int stream_idx = 0;

    /* 参数检查完成后，再统一判断场景策略、网络策略和手动码率覆盖是否需要运行。 */
    if (!ctx || !res)
    {
        return;
    }

    for (stream_idx = 0; stream_idx < MEDIA_GATEWAY_MAX_STREAMS; ++stream_idx)
    {
        if (__atomic_load_n(&ctx->policy.adaptive.encode_params.manual_bitrate_enabled[stream_idx], __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&ctx->policy.adaptive.encode_params.manual_bitrate_pending[stream_idx], __ATOMIC_ACQUIRE))
        {
            manual_bitrate_work = 1;
            break;
        }
    }
    /* 场景、网络策略和手动码率覆盖都未启用时，无需运行视频控制事务。 */
    if (!ctx->config.policy.light_fps.enabled &&
        !ctx->config.policy.network_encode.enabled &&
        !manual_bitrate_work)
        return;

    transition = &res->video_control_transition;
    now_us = media_gateway_get_now_us();
    /*
     * 如果旧事务还没完成，而策略层已经根据新环境更新了 target_fps，
     * 必须先作废旧事务，再消费 worker 结果。否则旧 Sensor 成功结果可能
     * 在 drain 阶段触发旧目标编码器命令投递，恢复后仍可能产生一次旧目标波动。
     */
    cancel_video_control_transition_for_target_change(ctx, res);

    /*
     * 消费 worker 回传结果，使事务状态反映最新执行进度，
     * 再决定提交事务、重试失败编码器或启动下一次切换。
     */
    drain_worker_results(ctx, res);

    /*
     * 编码器阶段没有 pending 项，表示本轮所有已投递命令都已有结果。
     */
    if (transition->phase == MEDIA_GATEWAY_FPS_TRANSITION_ENCODERS_PENDING &&
        transition->encoder_pending_mask == 0)
    {
        /* 无失败项时提交整条链路状态 */
        if (transition->encoder_failed_mask == 0)
        {
            commit_video_control_transition(ctx, res);
        }
        /* 有失败项时等待退避时间到达后重试失败编码器 */
        else if (now_us >= transition->retry_after_ts_us)
        {
            retry_mask = transition->encoder_failed_mask;
            submit_pending_encoder_control_commands(ctx, res, retry_mask);
        }
        return;
    }

    /*
     * 先拆分本轮需要执行的控制动作：
     * 1. 最终帧率变化时，需要先切 Sensor，再切编码器；
     * 2. 仅网络反馈导致码率/GOP/QP 等编码参数变化时，直接投递编码器命令。
     */
    target_fps = adaptive_effective_target_fps(ctx);
    /* 判断根据网络反馈得到的编码参数是否与目前的一致，如果一致则不需要进行配置  */
    need_params_apply = adaptive_target_params_need_apply(ctx);
    need_sensor_fps = (target_fps != ctx->policy.light_fps.current_fps);
    
    if (transition->phase != MEDIA_GATEWAY_FPS_TRANSITION_IDLE ||
        (!need_sensor_fps && !need_params_apply) ||
        now_us < transition->retry_after_ts_us ||
        (need_sensor_fps && !res->frame_source_started[0]))
        return;

    /*
     * 策略层只负责计算目标值。在创建 request_id 和投递任何硬件命令前，必须用
     * 变更后的完整码流组合执行能力准入，保证拒绝结果不会产生部分硬件变更。
     * 相同目标被拒绝后不在每轮主循环重复评估，直到策略生成新的目标帧率。
     */
    if (transition->rejected_target_fps == target_fps)
        return;
    if (transition->rejected_target_fps != 0 && transition->rejected_target_fps != target_fps)
    {
        transition->rejected_target_fps = 0;
        transition->rejection_code = MEDIA_VIDEO_CAPABILITY_OK;
    }
    capability_result = media_gateway_evaluate_video_source_fps(&ctx->config.video,
                                                                 0,
                                                                 target_fps,
                                                                 &video_capability,
                                                                 &video_validation);
    if (capability_result != MEDIA_OK)
    {
        transition->rejected_target_fps = target_fps;
        transition->rejection_code = video_validation.code;
        LOG_ERROR("[VIDEO_CONTROL] capability rejected before transition: target=%d result=%d reason=%s active_instances=%d requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64 " rejected_stream=%d",
                  target_fps,
                  capability_result,
                  media_video_capability_code_string(video_validation.code),
                  video_validation.active_encoder_instances,
                  video_validation.requested_pixels_per_second,
                  video_validation.limit_pixels_per_second,
                  video_validation.rejected_stream_index);
        return;
    }
    transition->rejected_target_fps = 0;
    transition->rejection_code = MEDIA_VIDEO_CAPABILITY_OK;

    /*
     * 为新事务生成非零 request_id。worker 回传相同 request_id，
     * 主循环据此过滤延迟到达的旧事务结果。
     */
    transition->next_request_id++;
    if (transition->next_request_id == 0)
        transition->next_request_id = 1;
    transition->request_id = transition->next_request_id;
    transition->target_fps = target_fps;

    if (!need_sensor_fps && need_params_apply)
    {
        /*
         * 网络自适应只改变编码运行参数时，不需要触碰 Sensor。
         * 直接进入编码器阶段，等待所有相关编码线程回传执行结果后提交状态。
         */
        transition->phase = MEDIA_GATEWAY_FPS_TRANSITION_ENCODERS_PENDING;
        transition->encoder_success_mask = 0;
        submit_pending_encoder_control_commands(ctx, res, 0);
        if (transition->encoder_pending_mask == 0 &&
            transition->encoder_failed_mask == 0)
        {
            commit_video_control_transition(ctx, res);
        }
        LOG_WARN("[VIDEO_CONTROL] async encoder params transition started current=%d target=%d request=%" PRIu64,
                 ctx->policy.light_fps.current_fps,
                 transition->target_fps,
                 transition->request_id);
        return;
    }

    /*
     * 先约束 RKAIQ 自动曝光，再切换 Sensor。只有 Sensor 返回成功后，
     * handle_fps_command_result 才会向编码线程投递命令。
     */
    submit_ret = apply_gateway_isp_ae_fps_constraint(ctx, transition->target_fps);
    if (submit_ret != MEDIA_OK)
    {
        transition->retry_after_ts_us = now_us +
                                        (uint64_t)MEDIA_GATEWAY_COMMAND_RETRY_MS * 1000ULL;
        LOG_ERROR("[VIDEO_CONTROL] apply AE fps constraint failed target=%d ret=%d request=%" PRIu64,
                  transition->target_fps,
                  submit_ret,
                  transition->request_id);
        return;
    }

    submit_ret = submit_sensor_fps_command(res,
                                           transition->request_id,
                                           transition->target_fps);
    if (submit_ret != 0)
    {
        /* Sensor 未接受新目标时恢复当前帧率对应的曝光上限。 */
        if (apply_gateway_isp_ae_fps_constraint(ctx, ctx->policy.light_fps.current_fps) != MEDIA_OK)
        {
            LOG_ERROR("[VIDEO_CONTROL] rollback AE fps constraint failed current=%d request=%" PRIu64,
                      ctx->policy.light_fps.current_fps,
                      transition->request_id);
        }
        /* 命令入队失败时保持 IDLE，设置退避时间后重新发起完整事务。 */
        transition->retry_after_ts_us = now_us +
                                        (uint64_t)MEDIA_GATEWAY_COMMAND_RETRY_MS * 1000ULL;
        LOG_WARN("[VIDEO_CONTROL] submit sensor command failed target=%d ret=%d",
                 transition->target_fps,
                 submit_ret);
        return;
    }
    /* Sensor 命令成功入队，状态机转入等待采集线程结果阶段。 */
    transition->phase = MEDIA_GATEWAY_FPS_TRANSITION_SENSOR_PENDING;
    LOG_WARN("[VIDEO_CONTROL] async transition started current=%d target=%d request=%" PRIu64,
             ctx->policy.light_fps.current_fps,
             transition->target_fps,
             transition->request_id);
}

/**
 * @brief 执行一轮运行期自适应控制调度。
 *
 * 本函数把自适应控制拆成三个清晰阶段：
 * 1. 刷新策略目标：根据亮度、RTCP 和输出队列刷新目标帧率与编码参数；
 * 2. 下发视频控制：通过命令队列异步切换 Sensor 帧率和编码器运行参数。
 *
 * 策略阶段只计算目标值；涉及硬件或协议发送点的变更，都交给各自组件接口执行。
 */
static void media_gateway_run_adaptive_control_once(MediaGatewayCtx *ctx, MediaGatewayRunResources *res)
{
    if (!ctx || !res)
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] run adaptive control failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return;
    }

    media_gateway_refresh_adaptive_policy_targets_if_due(ctx);
#if 0
    media_gateway_apply_adaptive_video_pacer_to_outputs(ctx);
#endif
    media_gateway_apply_adaptive_video_source_and_encoder_controls(ctx, res);
}

/**
 * @brief 将run生命周期内帧源的统计快照同步到稳定的网关运行时对象。
 *
 * MediaFrameSource属于media_gateway_run栈上的短期资源，调试命令不能保存其指针。
 * 主循环周期性复制纯数据快照，使其它线程可通过MediaGatewayCtx安全读取统计值。
 */
static int refresh_capture_source_stats(MediaGatewayCtx *ctx,
                                        MediaGatewayRunResources *res,
                                        int force_refresh)
{
    MediaFrameSourceStats snapshots[MEDIA_GATEWAY_MAX_CAPTURE_SOURCES] = {{0}};
    uint64_t now_us = 0;
    int source_idx = 0;
    int lock_ret = 0;

    if (!ctx || !res)
    {
        LOG_ERROR("refresh_capture_source_stats failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return MEDIA_ERR_INVALID_PARAM;
    }

    now_us = media_gateway_get_now_us();
    if (!force_refresh && res->last_capture_stats_refresh_us != 0U &&
        now_us - res->last_capture_stats_refresh_us <
            MEDIA_GATEWAY_CAPTURE_STATS_REFRESH_INTERVAL_US)
    {
        return MEDIA_OK;
    }

    /* 先逐个读取帧源锁，避免持有metrics锁时嵌套获取帧源锁。 */
    for (source_idx = 0;
         source_idx < ctx->config.input.capture_source_count;
         ++source_idx)
    {
        if (!res->frame_source_inited[source_idx])
            continue;
        if (media_frame_source_get_stats(&res->frame_sources[source_idx],
                                         &snapshots[source_idx]) != MEDIA_OK)
        {
            LOG_ERROR("refresh_capture_source_stats failed: snapshot source=%d",
                      source_idx);
            return MEDIA_ERR;
        }
    }

    lock_ret = pthread_mutex_lock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("refresh_capture_source_stats failed: lock ret=%d", lock_ret);
        return MEDIA_ERR;
    }
    memcpy(ctx->metrics.capture_sources,
           snapshots,
           sizeof(ctx->metrics.capture_sources));
    lock_ret = pthread_mutex_unlock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("refresh_capture_source_stats failed: unlock ret=%d", lock_ret);
        return MEDIA_ERR;
    }
    res->last_capture_stats_refresh_us = now_us;
    return MEDIA_OK;
}

/**
 * @brief 发布采集帧率一致性检查快照。
 *
 * 检查器运行在gateway主循环，调试命令运行在独立线程，因此通过metrics锁
 * 提交完整快照，避免getStatus读到一半更新的数据。
 */
static int publish_capture_fps_consistency_stats(
    MediaGatewayCtx *ctx,
    const MediaGatewayCaptureFpsConsistencyStats *stats)
{
    int lock_ret = 0;

    if (!ctx || !stats)
    {
        LOG_ERROR("publish_capture_fps_consistency_stats failed: ctx=%p stats=%p",
                  (void *)ctx,
                  (const void *)stats);
        return MEDIA_ERR_INVALID_PARAM;
    }

    lock_ret = pthread_mutex_lock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("publish_capture_fps_consistency_stats failed: lock ret=%d", lock_ret);
        return MEDIA_ERR;
    }
    ctx->metrics.capture_fps_consistency = *stats;
    lock_ret = pthread_mutex_unlock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("publish_capture_fps_consistency_stats failed: unlock ret=%d", lock_ret);
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

/**
 * @brief 检查Sensor目标帧率与主V4L2采集源实际帧率是否持续一致。
 *
 * 主要逻辑：
 * 1. 视频控制事务执行期间持续重建基线，事务提交后立即发布新目标快照；
 * 2. 收敛期不判错且不移动新基线，每5秒根据source0帧数增量计算实际FPS；
 * 3. 实际FPS偏离目标20%以上时累计异常窗口，连续3个窗口后输出告警；
 * 4. 后续窗口恢复正常时输出恢复日志，并清除连续异常状态。
 */
static int check_capture_fps_consistency(MediaGatewayCtx *ctx,
                                         MediaGatewayRunResources *res)
{
    MediaGatewayCaptureFpsMonitor *monitor = NULL;
    MediaGatewayCaptureFpsConsistencyStats stats = {0};
    MediaFrameSourceStats source_stats = {0};
    uint64_t now_us = 0;
    uint64_t elapsed_us = 0;
    uint64_t frame_delta = 0;
    int expected_fps = 0;
    int expected_changed = 0;
    int mismatch = 0;
    int lock_ret = 0;

    if (!ctx || !res)
    {
        LOG_ERROR("check_capture_fps_consistency failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return MEDIA_ERR_INVALID_PARAM;
    }

    monitor = &res->capture_fps_monitor;
    now_us = media_gateway_get_now_us();
    expected_fps = ctx->policy.light_fps.current_fps;

    lock_ret = pthread_mutex_lock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("check_capture_fps_consistency failed: lock ret=%d", lock_ret);
        return MEDIA_ERR;
    }
    source_stats = ctx->metrics.capture_sources[0];
    lock_ret = pthread_mutex_unlock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("check_capture_fps_consistency failed: unlock ret=%d", lock_ret);
        return MEDIA_ERR;
    }

    expected_changed = monitor->expected_fps != expected_fps;

    /*
     * Sensor或编码器控制事务执行期间，硬件尚未形成一致状态。此时持续把
     * 最新帧计数作为基线，确保后续统计窗口不会跨越帧率切换过程。
     */
    if (!res->frame_source_started[0] || expected_fps <= 0 ||
        res->video_control_transition.phase != MEDIA_GATEWAY_FPS_TRANSITION_IDLE)
    {
        monitor->baseline_ts_us = now_us;
        monitor->baseline_frames = source_stats.captured_frames;
        monitor->baseline_valid = 1;
        monitor->consecutive_mismatch = 0;
        monitor->warning_active = 0;
        if (!monitor->suspended || expected_changed)
        {
            monitor->expected_fps = expected_fps;
            monitor->suspended = 1;
            stats.expected_fps = expected_fps;
            return publish_capture_fps_consistency_stats(ctx, &stats);
        }
        return MEDIA_OK;
    }

    /*
     * 完整视频控制事务提交后，current_fps 才代表整条链路共同生效的帧率。
     * 目标变化时立即发布新的无效窗口快照并重建基线，避免getStatus继续
     * 显示上一个目标值，或用旧目标下的帧数计算新目标FPS。
     */
    if (expected_changed)
    {
        monitor->expected_fps = expected_fps;
        monitor->baseline_ts_us = now_us;
        monitor->baseline_frames = source_stats.captured_frames;
        monitor->baseline_valid = 1;
        monitor->consecutive_mismatch = 0;
        monitor->warning_active = 0;
        monitor->suspended = 1;
        stats.expected_fps = expected_fps;
        return publish_capture_fps_consistency_stats(ctx, &stats);
    }

    /*
     * 收敛期内暂不判错，但不反复移动采样基线。基线从事务提交时开始，
     * 因而切换后约一个检查周期即可形成首个有效窗口，而不是等待
     * “收敛期 + 完整检查周期”。
     */
    if (ctx->policy.light_fps.last_switch_ts_us > 0U &&
        now_us >= ctx->policy.light_fps.last_switch_ts_us &&
        now_us - ctx->policy.light_fps.last_switch_ts_us <
            MEDIA_GATEWAY_CAPTURE_FPS_SWITCH_GRACE_US)
    {
        monitor->suspended = 1;
        return MEDIA_OK;
    }

    monitor->suspended = 0;

    if (!monitor->baseline_valid)
    {
        monitor->baseline_ts_us = now_us;
        monitor->baseline_frames = source_stats.captured_frames;
        monitor->baseline_valid = 1;
        return MEDIA_OK;
    }

    elapsed_us = now_us - monitor->baseline_ts_us;
    if (elapsed_us < MEDIA_GATEWAY_CAPTURE_FPS_CHECK_INTERVAL_US)
        return MEDIA_OK;

    if (source_stats.captured_frames >= monitor->baseline_frames)
        frame_delta = source_stats.captured_frames - monitor->baseline_frames;
    stats.valid = 1;
    stats.expected_fps = expected_fps;
    stats.actual_fps = elapsed_us > 0U
                           ? (double)frame_delta * 1000000.0 / (double)elapsed_us
                           : 0.0;
    stats.checked_ts_us = now_us;
    mismatch = stats.actual_fps < (double)expected_fps * MEDIA_GATEWAY_CAPTURE_FPS_MIN_RATIO ||
               stats.actual_fps > (double)expected_fps * MEDIA_GATEWAY_CAPTURE_FPS_MAX_RATIO;

    if (mismatch)
    {
        monitor->consecutive_mismatch++;
        if (monitor->consecutive_mismatch == MEDIA_GATEWAY_CAPTURE_FPS_MISMATCH_CONFIRM_WINDOWS ||
            (monitor->consecutive_mismatch > MEDIA_GATEWAY_CAPTURE_FPS_MISMATCH_CONFIRM_WINDOWS &&
             monitor->consecutive_mismatch % MEDIA_GATEWAY_CAPTURE_FPS_WARNING_REPEAT_WINDOWS == 0U))
        {
            LOG_WARN("[CAPTURE_FPS_MISMATCH] source=0 expected=%d actual=%.2f frames=%" PRIu64
                     " window_ms=%" PRIu64 " consecutive=%u",
                     expected_fps,
                     stats.actual_fps,
                     frame_delta,
                     elapsed_us / 1000U,
                     monitor->consecutive_mismatch);
            monitor->warning_active = 1;
        }
    }
    else
    {
        if (monitor->warning_active)
        {
            LOG_INFO("[CAPTURE_FPS_RECOVERED] source=0 expected=%d actual=%.2f previous_consecutive=%u",
                     expected_fps,
                     stats.actual_fps,
                     monitor->consecutive_mismatch);
        }
        monitor->consecutive_mismatch = 0;
        monitor->warning_active = 0;
    }

    stats.mismatch = mismatch;
    stats.consecutive_count = monitor->consecutive_mismatch;
    monitor->baseline_ts_us = now_us;
    monitor->baseline_frames = source_stats.captured_frames;
    return publish_capture_fps_consistency_stats(ctx, &stats);
}

/**
 * @brief 唤醒后处理网关控制事务和到期的统计任务。
 * @param ctx 网关运行上下文。
 * @param res 主循环持有的帧源、控制结果队列和事务状态。
 * @return 0 表示继续运行，-1 表示控制或统计任务遇到错误。
 */
static int process_gateway_control_and_stats(MediaGatewayCtx *ctx,
                                             MediaGatewayRunResources *res)
{
    if (!ctx || !res)
    {
        LOG_ERROR("process_gateway_control_and_stats failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return -1;
    }

    /* 检查 pipeline 状态, todo:这里pipeline有错误就退出进程吗，不太合适吧 */
    if (media_gateway_pipeline_get_ret(&res->pipeline) != 0)
    {
        LOG_ERROR("process_gateway_control_and_stats failed: pipeline ret");
        return -1;
    }
    /* todo:这一步是不是可以省掉呢，直接在shell命令中通过media_frame_source_get_stats获取也可以吧 */
    if (refresh_capture_source_stats(ctx, res, 0) != MEDIA_OK)
    {
        LOG_ERROR("process_gateway_control_and_stats failed: refresh capture source stats");
        return -1;
    }

    /* 执行运行期自适应控制：策略目标刷新、输出 pacer 下发、视频硬件控制下发。 */
    media_gateway_run_adaptive_control_once(ctx, res);

    /* 使用实际DQBUF帧计数闭环校验控制事务记录的Sensor目标帧率。 */
    if (check_capture_fps_consistency(ctx, res) != MEDIA_OK)
    {
        LOG_ERROR("process_gateway_control_and_stats failed: check capture fps consistency");
        return -1;
    }

    pthread_mutex_lock(&ctx->metrics.lock);
    media_gateway_log_throughput_if_due(ctx);
    pthread_mutex_unlock(&ctx->metrics.lock);
    return 0;
}

void media_gateway_notify_control(MediaGatewayCtx *ctx)
{
    uint64_t count = 1;
    ssize_t written = 0;

    if (!ctx || !ctx->control_event_ready)
        return;

    do
    {
        written = write(ctx->control_event_fd, &count, sizeof(count));
    } while (written < 0 && errno == EINTR);
    /* 计数器已满时 fd 仍然可读，已排队的唤醒足以让主循环处理状态。 */
    if (written < 0 && errno != EAGAIN)
        LOG_ERROR("media_gateway_notify_control failed: errno=%d(%s)", errno, strerror(errno));
}

/** @brief 适配结果队列的通知回调，采集和编码线程共用同一个通知 fd。 */
static void notify_gateway_result(void *user_data)
{
    media_gateway_notify_control(user_data);
}

/**
 * @brief 等待控制结果、手动命令、停止请求或下一次定期检查。
 * @details 首次进入时采集统计已经到期。后续每 100 ms 刷新一次；
 *          亮度评估和失败重试存在更早的截止时间时，
 *          提前唤醒；启用网络策略时保留原有评估节奏，避免改变连续命中确认时间。
 */
static int wait_for_gateway_control(const MediaGatewayCtx *ctx,
                                    const MediaGatewayRunResources *res)
{
    struct pollfd fd = { .fd = ctx->control_event_fd, .events = POLLIN };
    uint64_t now_us = media_gateway_get_now_us();
    uint64_t deadline_us = now_us;
    uint64_t retry_us = res->video_control_transition.retry_after_ts_us;
    const MediaGatewayLightFpsPolicyConfig *light = &ctx->config.policy.light_fps;
    int timeout_ms = 0;
    int ret = 0;
    uint64_t count = 0;
    ssize_t received = 0;

    if (res->last_capture_stats_refresh_us != 0)
        deadline_us = res->last_capture_stats_refresh_us + MEDIA_GATEWAY_CAPTURE_STATS_REFRESH_INTERVAL_US;
    if (retry_us > now_us && retry_us < deadline_us)
        deadline_us = retry_us;
    if (light->enabled && !ctx->policy.light_fps.manual_override &&
        light->timing.evaluate_interval_ms > 0)
    {
        uint64_t evaluate_us = ctx->policy.light_fps.last_evaluate_ts_us +
                               (uint64_t)light->timing.evaluate_interval_ms * 1000ULL;
        if (evaluate_us < deadline_us)
            deadline_us = evaluate_us;
    }
    if (ctx->config.policy.network_encode.enabled &&
        deadline_us > now_us + (uint64_t)MEDIA_GATEWAY_NETWORK_CONTROL_POLL_MS * 1000ULL)
        deadline_us = now_us + (uint64_t)MEDIA_GATEWAY_NETWORK_CONTROL_POLL_MS * 1000ULL;

    /* 信号打断 poll 时，继续等原来的截止时间。 */
    do
    {
        now_us = media_gateway_get_now_us();
        timeout_ms = deadline_us > now_us ? (int)((deadline_us - now_us + 999ULL) / 1000ULL) : 0;
        ret = poll(&fd, 1, timeout_ms);
    } while (ret < 0 && errno == EINTR);
    if (ret == 0)
        return 0;
    if (ret < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))
    {
        LOG_ERROR("wait_for_gateway_control failed: poll ret=%d revents=0x%x errno=%d",
                  ret, fd.revents, ret < 0 ? errno : 0);
        return -1;
    }

    /* 返回后由主循环处理队列和已提交的状态。新通知留给下一次等待。 */
    do
    {
        received = read(fd.fd, &count, sizeof(count));
    } while (received < 0 && errno == EINTR);
    if (received < 0 && errno != EAGAIN)
    {
        LOG_ERROR("wait_for_gateway_control failed: eventfd read errno=%d(%s)", errno, strerror(errno));
        return -1;
    }
    return 0;
}

/**
 * @description: 清理 run 生命周期内创建的短期资源。
 */
static void cleanup_run_resources(MediaGatewayCtx *ctx, MediaGatewayRunResources *res)
{
    int source_idx = 0;

    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    /* 第一步：停止帧源并发送停止通知，唤醒直接等待帧源的音视频编码线程。 */
    if (res->audio_source_inited)
        audio_frame_source_stop(&res->audio_source);
    for (source_idx = 0; source_idx < MEDIA_GATEWAY_MAX_CAPTURE_SOURCES; ++source_idx)
    {
        if (res->frame_source_inited[source_idx])
            media_frame_source_stop(&res->frame_sources[source_idx]);
    }
    /* 第二步：消费者退出后释放其持有的帧引用和控制 eventfd。 */
    media_gateway_pipeline_join_workers(&res->pipeline);
    media_gateway_pipeline_deinit(&res->pipeline);
    /* 帧源和消费者均已停止，此时保存的退出快照不会再发生变化。 */
    if (refresh_capture_source_stats(ctx, res, 1) != MEDIA_OK)
        LOG_ERROR("cleanup_run_resources failed: refresh final capture source stats");
    /* 第三步：编码线程不再 poll 帧源 fd 后，才能安全关闭 fd 并销毁视频帧槽。 */
    for (source_idx = 0; source_idx < MEDIA_GATEWAY_MAX_CAPTURE_SOURCES; ++source_idx)
    {
        if (res->frame_source_inited[source_idx])
            media_frame_source_deinit(&res->frame_sources[source_idx]);
    }
    /* 编码线程退出后才能销毁 AudioFrameSource 的 slot、锁和条件变量。 */
    if (res->audio_source_inited)
        audio_frame_source_deinit(&res->audio_source);
    if (res->result_queue_inited)
    {
        thread_message_queue_deinit(&res->result_queue);
        res->result_queue_inited = 0;
    }
}

/**
 * @description: 启动 gateway 运行循环，负责采集帧分发和 worker 生命周期管理。
 */
int media_gateway_run(MediaGatewayCtx *ctx)
{
    MediaGatewayRunResources res = {0};
    int ret = 0;

    if (!ctx || !media_gateway_is_running(ctx))
    {
        LOG_ERROR("media_gateway_run failed: invalid ctx or not running");
        return -1;
    }

    res.video_control_transition.next_request_id = 0;

    /* 初始化所有 worker 共用的执行结果队列 */
    if (thread_message_queue_init(&res.result_queue,
                                  MEDIA_GATEWAY_RESULT_QUEUE_CAPACITY) != MEDIA_OK)
    {
        LOG_ERROR("media_gateway_run failed: init result queue");
        ret = -1;
        goto out;
    }
    res.result_queue_inited = 1;
    res.result_queue.notify_push = notify_gateway_result;
    res.result_queue.notify_push_data = ctx;

    /*
     * 先启动音频帧源，再启动直接等待它的音频编码 worker。
     * AudioFrameSource 自己就是 FIFO，不再经由 gateway 主循环搬运到第二级队列。
     */
    if (start_run_audio_source(ctx, &res) != 0)
    {
        ret = -1;
        goto out;
    }

    /* 先启动视频帧源，使 pipeline 初始化时可以绑定有效的 frame eventfd。 */
    if (start_run_frame_sources(ctx, &res) != 0)
    {
        LOG_ERROR("media_gateway_run failed: start video frame sources");
        ret = -1;
        goto out;
    }

    /* 初始化各路流的编码 pipeline、帧源引用和控制命令队列。 */
    if (media_gateway_pipeline_init(&res.pipeline,
                                    ctx,
                                    &res.result_queue,
                                    res.frame_sources,
                                    res.audio_source_inited ? &res.audio_source : NULL) != 0)
    {
        LOG_ERROR("media_gateway_run failed: init pipeline");
        ret = -1;
        goto out;
    }
    /* 启动所有的视频编码线程和音频编码线程 */
    if (media_gateway_pipeline_start_workers(&res.pipeline) != 0)
    {
        LOG_ERROR("media_gateway_run failed: start pipeline workers");
        ret = -1;
        goto out;
    }
    while (media_gateway_is_running(ctx))
    {
        ret = wait_for_gateway_control(ctx, &res);
        if (ret != 0)
            break;

        /* 停止通知唤醒主循环后直接进入清理。 */
        if (!media_gateway_is_running(ctx))
            break;

        ret = process_gateway_control_and_stats(ctx, &res);
        if (ret != 0)
            break;
    }
    /* worker 可能在主循环阻塞时标记失败并请求退出，退出前读取其失败状态。 */
    if (media_gateway_pipeline_get_ret(&res.pipeline) != 0)
        ret = -1;

out:
    cleanup_run_resources(ctx, &res);
    return ret;
}

/**
 * @brief 原子查询网关主循环是否仍在运行。
 * @param[in] ctx 网关上下文。
 * @return 正在运行返回1，ctx为空或已经停止返回0。
 */
int media_gateway_is_running(const MediaGatewayCtx *ctx)
{
    if (!ctx)
        return 0;
    return __atomic_load_n(&ctx->running, __ATOMIC_ACQUIRE) != 0;
}

/**
 * @description: 请求 gateway 运行循环退出。
 */
void media_gateway_stop(MediaGatewayCtx *ctx)
{
    if (!ctx)
        return;
    /* 先发布停止状态再唤醒主循环，资源由既定清理链路统一释放。 */
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    media_gateway_notify_control(ctx);
}

/**
 * @description: 释放 media gateway 初始化阶段持有的全部资源。
 */
void media_gateway_deinit(MediaGatewayCtx *ctx)
{
    int i = 0;
    MediaResult talkback_result = MEDIA_OK;

    if (!ctx)
        return;

    deinit_gateway_outputs(ctx);

    talkback_result = audio_talkback_deinit();
    if (talkback_result != MEDIA_OK)
    {
        LOG_ERROR("media gateway deinit: audio talkback deinit failed result=%d",
                  talkback_result);
    }

    if (ctx->record_fp)
    {
        fflush(ctx->record_fp);
        fclose(ctx->record_fp);
        ctx->record_fp = NULL;
    }
    if (ctx->audio.encoder_manager)
    {
        audio_encoder_manager_destroy(ctx->audio.encoder_manager);
        ctx->audio.encoder_manager = NULL;
        ctx->audio.encoder_ready = 0;
    }
    if (ctx->audio.capture_ready)
    {
        audio_capture_deinit(&ctx->audio.capture);
        ctx->audio.capture_ready = 0;
    }
    /*
     * media_gateway_run() 已等待所有编码 worker 退出。此处先销毁 MPP 上下文，确保
     * RKVENC 不再引用任何采集 DMA-BUF，然后才能进入后面的 V4L2 资源释放阶段。
     */
    for (i = 0; i < MEDIA_GATEWAY_MAX_STREAMS; ++i)
    {
        if (ctx->video.streams[i].encoder_ready)
        {
            mpp_encoder_deinit(&ctx->video.streams[i].encoder);
            ctx->video.streams[i].encoder_ready = 0;
        }
        free(ctx->video.streams[i].scaled_frame_cache);
        ctx->video.streams[i].scaled_frame_cache = NULL;
        ctx->video.streams[i].scaled_frame_cache_size = 0;
    }
    /* MPP 已完全停止后，v4l2_capture_deinit() 才会关闭导出的 DMA-BUF fd。 */
    for (i = 0; i < MEDIA_GATEWAY_MAX_CAPTURE_SOURCES; ++i)
    {
        if (ctx->video.captures[i].ready)
        {
            v4l2_capture_deinit(&ctx->video.captures[i].capture);
            ctx->video.captures[i].ready = 0;
        }
    }
    if (ctx->video.isp_ready || ctx->video.isp.initialized || ctx->video.isp.status_lock_ready)
    {
        isp_controller_deinit(&ctx->video.isp);
        ctx->video.isp_ready = 0;
    }
    if (ctx->metrics.lock_ready)
    {
        pthread_mutex_destroy(&ctx->metrics.lock);
        ctx->metrics.lock_ready = 0;
    }
    if (ctx->control_event_ready)
    {
        close(ctx->control_event_fd);
        ctx->control_event_ready = 0;
    }
    memset(&ctx->config, 0, sizeof(ctx->config));
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
}

