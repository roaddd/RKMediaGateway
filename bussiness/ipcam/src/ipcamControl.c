/**
 * @file ipcamControl.c
 * @brief IpCam 运行期控制事务、自适应下发、网络反馈与主循环统计刷新实现。
 */

#include "ipcamInternal.h"
#include "ipcamClock.h"
#include "ipcamCapabilityAdapter.h"
#include "ipcamMetrics.h"
#include "ipcamPipeline.h"
#include "ipcamPolicy.h"
#include "ipcamMediaProcess.h"
#include "ipcamStats.h"
#include "ipcamConfig.h"
#include "ipcamDebug.h"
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
#include "ipcamControl.h"
#include "ipcamManagement.h"
#include "ipcamSetup.h"

/** @brief 提供跨 CLI 和 HTTP 的一致请求结果描述。 */
const char *ipcam_fps_request_message(IpCamFpsRequestCode code)
{
    switch (code)
    {
    case IPCAM_FPS_ACCEPTED: return "accepted";
    case IPCAM_FPS_INVALID: return "invalid fps input";
    case IPCAM_FPS_NOT_READY: return "ipcam or capture source not ready";
    case IPCAM_FPS_DISABLED: return "light_fps disabled";
    case IPCAM_FPS_UNSUPPORTED: return "video capability rejected";
    }
    return "unknown fps request result";
}

/** @brief 预检采集和编码能力，再通过请求槽唤醒控制循环。 */
IpCamFpsRequestResult ipcam_request_capture_fps(IpCam *ctx, int fps)
{
    IpCamFpsRequestResult result = {0};
    MediaVideoEncodeCapability capability = {0};

    result.code = IPCAM_FPS_INVALID;
    if (!ctx || (fps != 0 && fps != 15 && fps != 30 && fps != 60))
        return result;

    if (fps && !ctx->config.policy.light_fps.enabled)
    {
        result.code = IPCAM_FPS_DISABLED;
        return result;
    }
    if (fps)
    {
        result.capability_result = ipcam_evaluate_video_source_fps(&ctx->config.video, 0, fps,
                                                                 &capability, &result.validation);
        if (result.capability_result != MEDIA_OK)
        {
            result.code = IPCAM_FPS_UNSUPPORTED;
            return result;
        }
    }

    /* 就绪状态与待处理请求共用一把锁，避免停止后再提交。 */
    pthread_mutex_lock(&ctx->metrics.lock);
    if (!ctx->metrics.fps_ready || !ipcam_is_running(ctx) || (fps && !ctx->video.captures[0].ready))
    {
        result.code = IPCAM_FPS_NOT_READY;
    }
    else
    {
        /* 尚未被主循环取走的请求用最新设置覆盖。 */
        ctx->metrics.fps_request_target = fps;
        ctx->metrics.fps_request_pending = 1;
        result.code = IPCAM_FPS_ACCEPTED;
    }
    pthread_mutex_unlock(&ctx->metrics.lock);
    if (result.code == IPCAM_FPS_ACCEPTED)
        ipcam_notify_control(ctx);
    return result;
}

/** @brief 由控制线程取走最新请求并更新其独占的运行时策略。 */
static void apply_pending_fps_request(IpCam *ctx)
{
    MediaLightFpsState *state = &ctx->policy.light_fps;
    int fps = 0;
    int pending = 0;

    pthread_mutex_lock(&ctx->metrics.lock);
    pending = ctx->metrics.fps_request_pending;
    fps = ctx->metrics.fps_request_target;
    ctx->metrics.fps_request_pending = 0;
    /* 在发布本轮硬件状态前，读者仍需看到切换中的状态。 */
    if (pending)
        ctx->metrics.fps_switching = 1;
    pthread_mutex_unlock(&ctx->metrics.lock);
    if (!pending)
        return;

    state->manual_override = fps != 0;
    state->pending_fps = fps;
    state->pending_since_ts_us = 0;
    if (fps)
    {
        state->target_fps = fps;
        snprintf(state->reason, sizeof(state->reason), "manual target fps=%d", fps);
    }
    else
    {
        snprintf(state->reason, sizeof(state->reason), "manual override disabled");
    }
    LOG_INFO("[DYNAMIC_FPS] control request applied mode=%s target=%d current=%d",
             fps ? "manual" : "auto", state->target_fps, state->current_fps);
}

/** @brief 将控制线程的状态复制到管理和调试线程可读取的快照。 */
void ipcam_publish_fps_status(IpCam *ctx, int ready, int switching)
{
    pthread_mutex_lock(&ctx->metrics.lock);
    ctx->metrics.fps_snapshot = ctx->policy.light_fps;
    ctx->metrics.fps_ready = ready;
    ctx->metrics.fps_switching = switching;
    pthread_mutex_unlock(&ctx->metrics.lock);
}

/** @brief 返回一份完整的帧率策略快照。 */
MediaLightFpsState ipcam_get_light_fps_snapshot(IpCam *ctx)
{
    MediaLightFpsState state;

    pthread_mutex_lock(&ctx->metrics.lock);
    state = ctx->metrics.fps_snapshot;
    pthread_mutex_unlock(&ctx->metrics.lock);
    return state;
}

/** @brief 读取主采集帧率，切换期间隐藏上一档位的实测值。 */
IpCamFpsStatus ipcam_get_fps_status(IpCam *ctx)
{
    IpCamFpsStatus status = {0};
    const IpCamCaptureFpsConsistencyStats *measured = &ctx->metrics.capture_fps_consistency;

    pthread_mutex_lock(&ctx->metrics.lock);
    status.ready = ctx->metrics.fps_ready && ipcam_is_running(ctx);
    status.enabled = ctx->config.policy.light_fps.enabled;
    status.manual = ctx->metrics.fps_snapshot.manual_override;
    status.current_fps = ctx->metrics.fps_snapshot.current_fps;
    status.target_fps = ctx->metrics.fps_snapshot.target_fps;
    status.switching = ctx->metrics.fps_request_pending || ctx->metrics.fps_switching ||
                       (status.manual && status.current_fps != status.target_fps);
    status.measured_valid = status.ready && !status.switching && measured->valid &&
                            measured->expected_fps == status.current_fps;
    status.measured_fps = measured->actual_fps;
    pthread_mutex_unlock(&ctx->metrics.lock);
    return status;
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
 * 该函数只比较 ipcam 运行期配置快照，不直接访问 MPP。
 */
static int adaptive_target_params_need_apply(IpCam *ctx)
{
    int i = 0;
    int compare_stream = 0;
    MediaVideoEncodeParams current = {0};

    if (!ctx)
        return 0;
    for (i = 0; i < ctx->config.video.stream_count && i < IPCAM_MAX_STREAMS; ++i)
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
static int adaptive_effective_target_fps(IpCam *ctx)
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
static int ipcam_string_equal(const char *left, const char *right)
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
static int ipcam_find_feedback_stream_index(IpCam *ctx,
                                                    const MediaOutputNetFeedbackInfo *feedback)
{
    IpCamStreamConfig *stream = NULL;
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
                         stream_idx < IPCAM_MAX_STREAMS;
         ++stream_idx)
    {
        stream = &ctx->config.video.streams[stream_idx];
        if (!stream->enabled)
            continue;
        session_matched = ipcam_string_equal(feedback->session_name,
                                                     stream->rtsp.session_name);
        if (session_matched)
            return stream_idx;
    }
    if (feedback->output_type == MEDIA_OUTPUT_TYPE_RTSP && has_session_name)
        return -1;

    for (output_idx = 0; output_idx < ctx->output.count &&
                         output_idx < IPCAM_MAX_OUTPUTS;
         ++output_idx)
    {
        output = &ctx->output.channels[output_idx].output;
        output_matched = ipcam_string_equal(feedback->output_name,
                                                    output->config.name);
        if (!output_matched)
            continue;
        mapped_stream_idx = ctx->output.channels[output_idx].stream_index;
        if (mapped_stream_idx >= 0 && mapped_stream_idx < IPCAM_MAX_STREAMS)
            return mapped_stream_idx;
    }

    return -1;
}
/**
 * @brief 接收输出层上报的网络反馈。
 * RTSP output 将 RTCP RR 转换为统一反馈结构后调用本函数，ipcam 按码流缓存指标。
 */
void ipcam_handle_output_network_feedback(const MediaOutputNetFeedbackInfo *feedback,
                                                         void *userdata)
{
    IpCam *ctx = (IpCam *)userdata;
    MediaAdaptNetworkState *network = NULL;
    int stream_idx = -1;

    if (!ctx || !feedback || feedback->is_audio)
        return;
    stream_idx = ipcam_find_feedback_stream_index(ctx, feedback);
    if (stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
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
    network->last_rtcp_feedback_ts_us = ipcam_get_now_us();
    if (ctx->metrics.lock_ready)
        pthread_mutex_unlock(&ctx->metrics.lock);
}
/**
 * @brief 判断本轮是否需要向指定输出通道下发 RTP pacer 配置。
 *
 * pacing 配置频繁下发会重置 RTSP server 内部 pacer 节奏，造成发送间隔抖动。
 * 该函数用开关变化、最小下发间隔和 rate 变化百分比共同节流：
 * 1. pacer 开关变化时立即下发；
 * 2. rate 变化超过配置百分比时立即下发；
 * 3. 其它变化至少等待 pacing_update_interval_ms 后再下发。
 */
static bool ipcam_should_apply_video_pacer(IpCam *ctx,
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

    if (output_idx < 0 || output_idx >= IPCAM_MAX_OUTPUTS)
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
 * ipcam 只负责计算每路 pacing_rate_bps；真正的 RTP 包级 pacer
 * 在 RTSP server 内部执行。非 RTSP 输出当前没有 RTP 包级执行点，输出层会忽略。
 */
static void ipcam_apply_adaptive_video_pacer_to_outputs(IpCam *ctx)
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

    now_us = ipcam_get_now_us();
    if (ctx->config.policy.network_encode.pacing_enabled)
        pacer_mode = MEDIA_OUTPUT_PACER_ENABLED;

    for (output_idx = 0; output_idx < ctx->output.count && output_idx < IPCAM_MAX_OUTPUTS; ++output_idx)
    {
        stream_idx = ctx->output.channels[output_idx].stream_index;
        if (stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
        {
            LOG_ERROR("[ADAPTIVE_CONTROL] apply video pacer failed: invalid stream index %d", stream_idx);
            continue;
        }

        if (pacer_mode == MEDIA_OUTPUT_PACER_ENABLED)
            pacing_rate_bps = ctx->policy.adaptive.output.pacing_rate_bps[stream_idx];
        else
            pacing_rate_bps = 0;

        if (!ipcam_should_apply_video_pacer(ctx,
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
/**
 * @brief 非阻塞向指定编码线程投递设置帧率命令。
 */
static int submit_encoder_fps_command(IpCamRunResources *res,
                                      int stream_idx,
                                      uint64_t request_id,
                                      int target_fps)
{
    MediaSetFpsRequest request = {0};
    ThreadMessage command = {0};
    int ret = 0;

    if (!res || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS ||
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
    ret = ipcam_pipeline_submit_video_command(&res->pipeline,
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
static int submit_encoder_params_command(IpCamRunResources *res,
                                          int stream_idx,
                                          uint64_t request_id,
                                          const MediaVideoEncodeParams *params)
{
    MediaSetVideoEncodeParamsRequest request = {0};
    ThreadMessage command = {0};
    int ret = 0;

    if (!res || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS ||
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
    ret = ipcam_pipeline_submit_video_command(&res->pipeline,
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
static int submit_sensor_fps_command(IpCamRunResources *res,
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
static void submit_pending_encoder_control_commands(IpCam *ctx,
                                                IpCamRunResources *res,
                                                uint32_t retry_mask)
{
    IpCamVideoControlTransition *transition = NULL;
    IpCamStreamConfig *stream_cfg = NULL;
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
         stream_idx < ctx->config.video.stream_count && stream_idx < IPCAM_MAX_STREAMS;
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
        transition->retry_after_ts_us = ipcam_get_now_us() +
                                        (uint64_t)IPCAM_COMMAND_RETRY_MS * 1000ULL;
    }
}
/**
 * @brief 在整条链路确认成功后提交视频控制事务状态。
 */
static void commit_video_control_transition(IpCam *ctx,
                                  IpCamRunResources *res)
{
    IpCamVideoControlTransition *transition = NULL;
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
    if (transition->phase != IPCAM_FPS_TRANSITION_ENCODERS_PENDING ||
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
        ctx->policy.light_fps.last_switch_ts_us = ipcam_get_now_us();
    LOG_WARN("[VIDEO_CONTROL] async transition completed old=%d new=%d request=%" PRIu64,
             old_fps,
             transition->target_fps,
             transition->request_id);
    /*
     * 仅当当前配置已经等于最新手动目标时才清除 pending。若 Shell 在旧事务执行期间
     * 又发布了新值，则保留 pending，让主循环继续发起下一次参数事务。
     */
    for (stream_idx = 0; stream_idx < IPCAM_MAX_STREAMS; ++stream_idx)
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
    transition->phase = IPCAM_FPS_TRANSITION_IDLE;
    transition->encoder_pending_mask = 0;
    transition->encoder_success_mask = 0;
    transition->encoder_failed_mask = 0;
    transition->retry_after_ts_us = 0;
}
/**
 * @brief 处理一条 worker 控制命令执行结果。
 */
static void handle_fps_command_result(IpCam *ctx,
                                      IpCamRunResources *res,
                                      const ThreadMessage *result)
{
    IpCamVideoControlTransition *transition = NULL;
    uint32_t bit = 0;

    /*
     * 结果处理运行在 ipcam 主循环线程中。worker 只负责执行命令并回传结果，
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
    if (transition->phase == IPCAM_FPS_TRANSITION_SENSOR_PENDING &&
        result->endpoint_type == MEDIA_CONTROL_ENDPOINT_CAPTURE &&
        result->endpoint_index == 0)
    {
        if (result->status != 0)
        {
            LOG_ERROR("[VIDEO_CONTROL] sensor async apply failed target=%d request=%" PRIu64,
                      transition->target_fps,
                      transition->request_id);
            /* Sensor 切换失败后恢复原帧率的 AE 曝光约束，避免控制目标长期不一致。 */
            if (apply_ipcam_isp_ae_fps_constraint(ctx, ctx->policy.light_fps.current_fps) != MEDIA_OK)
            {
                LOG_ERROR("[VIDEO_CONTROL] rollback AE constraint after sensor failure failed current=%d request=%" PRIu64,
                          ctx->policy.light_fps.current_fps,
                          transition->request_id);
            }
            transition->phase = IPCAM_FPS_TRANSITION_IDLE;
            transition->retry_after_ts_us = ipcam_get_now_us() +
                                            (uint64_t)IPCAM_COMMAND_RETRY_MS * 1000ULL;
            return;
        }

        /*
         * Sensor 已切换成功，进入编码器阶段。初次投递 retry_mask 为 0，
         * 表示向所有启用且绑定 source 0 的编码器发送控制命令。
         */
        transition->phase = IPCAM_FPS_TRANSITION_ENCODERS_PENDING;
        transition->encoder_success_mask = 0;
        submit_pending_encoder_control_commands(ctx, res, 0);
        return;
    }

    /*
     * 非 Sensor 结果必须是编码器阶段的合法编码线程结果。
     * 端点类型、下标或事务阶段不匹配时，不允许更新任何位图。
     */
    if (transition->phase != IPCAM_FPS_TRANSITION_ENCODERS_PENDING ||
        result->endpoint_type != MEDIA_CONTROL_ENDPOINT_ENCODER ||
        result->endpoint_index < 0 ||
        result->endpoint_index >= IPCAM_MAX_STREAMS)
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
        transition->retry_after_ts_us = ipcam_get_now_us() +
                                        (uint64_t)IPCAM_COMMAND_RETRY_MS * 1000ULL;
        LOG_ERROR("[VIDEO_CONTROL] encoder async apply failed stream=%d target=%d request=%" PRIu64,
                  result->endpoint_index,
                  transition->target_fps,
                  transition->request_id);
    }
}
/**
 * @brief 非阻塞处理 worker 回传结果，并限制单次处理数量。
 */
static void drain_worker_results(IpCam *ctx,
                                 IpCamRunResources *res)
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
     * ipcam 主循环负责 try_pop。使用非阻塞读取，结果未到达时立即返回。
     */
    while (result_count < IPCAM_MAX_RESULTS_PER_LOOP)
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
 * 取消事务时只清理 ipcam 侧状态，不尝试从 worker 队列中删除已投递命令：
 * 1. 已经入队的旧命令可能正在被 worker 执行，跨线程删除反而会引入复杂同步；
 * 2. 后续新事务会分配新的 request_id，旧结果回到统一结果队列时会被 request_id 过滤；
 * 3. 状态机回到 IDLE 后，会按最新 target_fps 重新发起完整 Sensor -> Encoder 切换。
 *
 * @param ctx ipcam 上下文，用于读取最新策略目标。
 * @param res 当前 run 生命周期资源，保存未完成事务状态。
 */
static void cancel_video_control_transition_for_target_change(IpCam *ctx,
                                                    IpCamRunResources *res)
{
    IpCamVideoControlTransition *transition = NULL;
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
    if (transition->phase == IPCAM_FPS_TRANSITION_IDLE)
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
    transition->phase = IPCAM_FPS_TRANSITION_IDLE;
    transition->target_fps = 0;
    transition->encoder_pending_mask = 0;
    transition->encoder_success_mask = 0;
    transition->encoder_failed_mask = 0;
    transition->retry_after_ts_us = 0;
}
/**
 * @brief 驱动运行期视频控制异步切换事务。
 *
 * 本函数由 process_ipcam_control_and_stats 调用，是亮度帧率策略、网络自适应策略与资源工作线程之间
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
 * @param ctx ipcam 上下文，提供融合后的控制目标和当前已提交状态。
 * @param res 当前 run 生命周期资源，保存命令队列、结果队列和事务状态。
 */
static void ipcam_apply_adaptive_video_source_and_encoder_controls(IpCam *ctx,
                                                                           IpCamRunResources *res)
{
    IpCamVideoControlTransition *transition = NULL;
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

    for (stream_idx = 0; stream_idx < IPCAM_MAX_STREAMS; ++stream_idx)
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
    now_us = ipcam_get_now_us();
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
    if (transition->phase == IPCAM_FPS_TRANSITION_ENCODERS_PENDING &&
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
    
    if (transition->phase != IPCAM_FPS_TRANSITION_IDLE ||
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
    capability_result = ipcam_evaluate_video_source_fps(&ctx->config.video,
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
        transition->phase = IPCAM_FPS_TRANSITION_ENCODERS_PENDING;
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
    submit_ret = apply_ipcam_isp_ae_fps_constraint(ctx, transition->target_fps);
    if (submit_ret != MEDIA_OK)
    {
        transition->retry_after_ts_us = now_us +
                                        (uint64_t)IPCAM_COMMAND_RETRY_MS * 1000ULL;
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
        if (apply_ipcam_isp_ae_fps_constraint(ctx, ctx->policy.light_fps.current_fps) != MEDIA_OK)
        {
            LOG_ERROR("[VIDEO_CONTROL] rollback AE fps constraint failed current=%d request=%" PRIu64,
                      ctx->policy.light_fps.current_fps,
                      transition->request_id);
        }
        /* 命令入队失败时保持 IDLE，设置退避时间后重新发起完整事务。 */
        transition->retry_after_ts_us = now_us +
                                        (uint64_t)IPCAM_COMMAND_RETRY_MS * 1000ULL;
        LOG_WARN("[VIDEO_CONTROL] submit sensor command failed target=%d ret=%d",
                 transition->target_fps,
                 submit_ret);
        return;
    }
    /* Sensor 命令成功入队，状态机转入等待采集线程结果阶段。 */
    transition->phase = IPCAM_FPS_TRANSITION_SENSOR_PENDING;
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
static void ipcam_run_adaptive_control_once(IpCam *ctx, IpCamRunResources *res)
{
    if (!ctx || !res)
    {
        LOG_ERROR("[ADAPTIVE_CONTROL] run adaptive control failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return;
    }

    ipcam_refresh_adaptive_policy_targets_if_due(ctx);
#if 0
    ipcam_apply_adaptive_video_pacer_to_outputs(ctx);
#endif
    ipcam_apply_adaptive_video_source_and_encoder_controls(ctx, res);
}
/**
 * @brief 将run生命周期内帧源的统计快照同步到稳定的网关运行时对象。
 *
 * MediaFrameSource属于ipcam_run栈上的短期资源，调试命令不能保存其指针。
 * 主循环周期性复制纯数据快照，使其它线程可通过IpCam安全读取统计值。
 */
int refresh_capture_source_stats(IpCam *ctx,
                                        IpCamRunResources *res,
                                        int force_refresh)
{
    MediaFrameSourceStats snapshots[IPCAM_MAX_CAPTURE_SOURCES] = {{0}};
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

    now_us = ipcam_get_now_us();
    if (!force_refresh && res->last_capture_stats_refresh_us != 0U &&
        now_us - res->last_capture_stats_refresh_us <
            IPCAM_CAPTURE_STATS_REFRESH_INTERVAL_US)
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
 * 检查器运行在ipcam主循环，调试命令运行在独立线程，因此通过metrics锁
 * 提交完整快照，避免getStatus读到一半更新的数据。
 */
static int publish_capture_fps_consistency_stats(
    IpCam *ctx,
    const IpCamCaptureFpsConsistencyStats *stats)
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
static int check_capture_fps_consistency(IpCam *ctx,
                                         IpCamRunResources *res)
{
    IpCamCaptureFpsMonitor *monitor = NULL;
    IpCamCaptureFpsConsistencyStats stats = {0};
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
    now_us = ipcam_get_now_us();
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
        res->video_control_transition.phase != IPCAM_FPS_TRANSITION_IDLE)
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
            IPCAM_CAPTURE_FPS_SWITCH_GRACE_US)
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
    if (elapsed_us < IPCAM_CAPTURE_FPS_CHECK_INTERVAL_US)
        return MEDIA_OK;

    if (source_stats.captured_frames >= monitor->baseline_frames)
        frame_delta = source_stats.captured_frames - monitor->baseline_frames;
    stats.valid = 1;
    stats.expected_fps = expected_fps;
    stats.actual_fps = elapsed_us > 0U
                           ? (double)frame_delta * 1000000.0 / (double)elapsed_us
                           : 0.0;
    stats.checked_ts_us = now_us;
    mismatch = stats.actual_fps < (double)expected_fps * IPCAM_CAPTURE_FPS_MIN_RATIO ||
               stats.actual_fps > (double)expected_fps * IPCAM_CAPTURE_FPS_MAX_RATIO;

    if (mismatch)
    {
        monitor->consecutive_mismatch++;
        if (monitor->consecutive_mismatch == IPCAM_CAPTURE_FPS_MISMATCH_CONFIRM_WINDOWS ||
            (monitor->consecutive_mismatch > IPCAM_CAPTURE_FPS_MISMATCH_CONFIRM_WINDOWS &&
             monitor->consecutive_mismatch % IPCAM_CAPTURE_FPS_WARNING_REPEAT_WINDOWS == 0U))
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
int process_ipcam_control_and_stats(IpCam *ctx,
                                             IpCamRunResources *res)
{
    if (!ctx || !res)
    {
        LOG_ERROR("process_ipcam_control_and_stats failed: ctx=%p res=%p",
                  (void *)ctx,
                  (void *)res);
        return -1;
    }

    /* 检查 pipeline 状态, todo:这里pipeline有错误就退出进程吗，不太合适吧 */
    if (ipcam_pipeline_get_ret(&res->pipeline) != 0)
    {
        LOG_ERROR("process_ipcam_control_and_stats failed: pipeline ret");
        return -1;
    }
    /* todo:这一步是不是可以省掉呢，直接在shell命令中通过media_frame_source_get_stats获取也可以吧 */
    if (refresh_capture_source_stats(ctx, res, 0) != MEDIA_OK)
    {
        LOG_ERROR("process_ipcam_control_and_stats failed: refresh capture source stats");
        return -1;
    }

    /* 执行运行期自适应控制：策略目标刷新、输出 pacer 下发、视频硬件控制下发。 */
    apply_pending_fps_request(ctx);
    ipcam_run_adaptive_control_once(ctx, res);

    /* 使用实际DQBUF帧计数闭环校验控制事务记录的Sensor目标帧率。 */
    if (check_capture_fps_consistency(ctx, res) != MEDIA_OK)
    {
        LOG_ERROR("process_ipcam_control_and_stats failed: check capture fps consistency");
        return -1;
    }

    ipcam_publish_fps_status(ctx, 1, res->video_control_transition.phase != IPCAM_FPS_TRANSITION_IDLE);

    pthread_mutex_lock(&ctx->metrics.lock);
    ipcam_log_throughput_if_due(ctx);
    pthread_mutex_unlock(&ctx->metrics.lock);
    return 0;
}
