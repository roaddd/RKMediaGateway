/**
 * @file ipcamSetup.c
 * @brief IpCam 采集、ISP、编码、音频、输出与共享运行时资源初始化实现。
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
#include "ipcamSetup.h"
#include "record.h"
#include "ipcamControl.h"

/**
 * @description: 将 WebRTC 输出层的临时入站音频视图同步复制到 AudioTalkbackModule。
 *
 * 回调运行在 WebRTC 接收线程，禁止在这里解码或写 ALSA；submit 只完成参数校验、
 * 负载复制和有序缓冲插入，真正的媒体处理由模块自己的 worker 串行完成。
 */
static void ipcam_on_incoming_audio(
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
 * @description: 返回非空字符串；输入为空时返回 fallback。
 */
static const char *safe_str(const char *value, const char *fallback)
{
    return (value && value[0] != '\0') ? value : fallback;
}
/**
 * @description: 按名称解析输出绑定的音频编码配置组。
 * @param group 返回配置组地址；未绑定音频时返回 NULL。
 * @param group_index 返回稳定的配置组下标；未绑定音频时返回 -1。
 */
static int resolve_audio_encoder_group(IpCam *ctx,
                                       const char *group_name,
                                       const IpCamAudioEncoderGroupConfig **group,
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
static int setup_outputs_for_stream(IpCam *ctx, int stream_idx)
{
    const IpCamStreamConfig *s = &ctx->config.video.streams[stream_idx];
    const IpCamAudioEncoderGroupConfig *audio_group = NULL;
    MediaOutputConfig output_config = {0};
    int audio_group_index = -1;

    if (!s->enabled)
        return 0;

    /* 该路流是否开启了RTSP */
    if (s->enable_rtsp)
    {
        if (ctx->output.count >= IPCAM_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: RTSP output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      IPCAM_MAX_OUTPUTS);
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
        output_config.protocol.rtsp.video_codec = ctx->video.streams[stream_idx].encoder.codec;
        output_config.protocol.rtsp.feedback_holder = &ctx->output.network_feedback_holder;
        /* 编码线程尚未启动，可同步拿到首次 DESCRIBE 需要的参数集。 */
        uint8_t hevc_header[16 * 1024];
        if (output_config.protocol.rtsp.video_codec == MEDIA_CODEC_H265)
        {
            if (mpp_encoder_get_hevc_header(&ctx->video.streams[stream_idx].encoder, hevc_header,
                                            sizeof(hevc_header), &output_config.protocol.rtsp.hevc_header_size) != 0)
                return -1;
            output_config.protocol.rtsp.hevc_header = hevc_header;
        }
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
        if (ctx->output.count >= IPCAM_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: RTMP output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      IPCAM_MAX_OUTPUTS);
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
        output_config.protocol.rtmp.video_codec = ctx->video.streams[stream_idx].encoder.codec;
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
        if (ctx->output.count >= IPCAM_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: GB28181 output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      IPCAM_MAX_OUTPUTS);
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
        output_config.protocol.gb28181.video_codec = ctx->video.streams[stream_idx].encoder.codec;
        output_config.protocol.gb28181.audio_codec = audio_group ? audio_group->encoder.codec : MEDIA_CODEC_NONE;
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
        if (ctx->output.count >= IPCAM_MAX_OUTPUTS)
        {
            LOG_ERROR("setup_outputs_for_stream failed: WebRTC output limit stream=%d count=%d max=%d",
                      stream_idx,
                      ctx->output.count,
                      IPCAM_MAX_OUTPUTS);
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
            output_config.protocol.webrtc.media.audio.incoming_audio_callback = ipcam_on_incoming_audio;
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
static const char *ipcam_audio_codec_name(MediaCodecType codec)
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
static int validate_output_audio_capabilities(IpCam *ctx)
{
    MediaCodecType codec = MEDIA_CODEC_NONE;
    const IpCamAudioEncoderGroupConfig *group = NULL;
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
                      ipcam_audio_codec_name(codec),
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
                 ipcam_audio_codec_name(codec),
                 sample_rate,
                 channels);
    }
    return 0;
}
/**
 * @description: 为全部启用 stream 创建输出通道。
 */
static int setup_outputs(IpCam *ctx)
{
    int i = 0;

    for (i = 0; i < IPCAM_MAX_STREAMS; ++i)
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
    if (ctx->output.count <= 0 && !ctx->config.system.record.enabled)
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
static int start_outputs(IpCam *ctx)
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
static void stop_outputs(IpCam *ctx)
{
    int i = 0;

    for (i = 0; i < ctx->output.count; ++i)
        media_output_stop(&ctx->output.channels[i].output);
}
/**
 * @description: 释放所有输出对象及其协议实现对象。
 */
static void deinit_outputs(IpCam *ctx)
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
static void log_effective_config(const IpCamConfig *cfg)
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
int init_ipcam_base(IpCam *ctx, const IpCamConfig *config)
{
    MediaVideoEncodeCapability video_capability = {0};
    MediaVideoCapabilityValidation video_validation = {0};
    MediaResult capability_result = MEDIA_ERR;
    int i = 0;

    memset(ctx, 0, sizeof(*ctx));
    for (i = 0; i < IPCAM_MAX_OUTPUTS; ++i)
        ctx->output.channels[i].audio_encoder_config_index = -1;
    if (pthread_mutex_init(&ctx->metrics.lock, NULL) != 0)
    {
        LOG_ERROR("failed: pthread_mutex_init stats_lock");
        return -1;
    }
    ctx->metrics.lock_ready = 1;
    if (ipcam_prepare_config(&ctx->config, config) != 0)
    {
        LOG_ERROR("failed: invalid config");
        return -1;
    }
    log_set_level((LogLevel)ctx->config.system.log.level);

    /*
     * 配置已经完成结构和取值校验，此时在创建 V4L2、MPP 等硬件资源前执行整机
     * 编码能力准入。这样超出实例数或总像素吞吐预算的组合会直接拒绝启动。
     */
    capability_result = ipcam_evaluate_video_capability(&ctx->config.video,
                                                                 &video_capability,
                                                                 &video_validation);
    if (capability_result != MEDIA_OK)
    {
        LOG_ERROR("ipcam video capability rejected: result=%d reason=%s confidence=%s active_instances=%d requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64 " rejected_stream=%d",
                  capability_result,
                  media_video_capability_code_string(video_validation.code),
                  media_capability_confidence_string(video_validation.confidence),
                  video_validation.active_encoder_instances,
                  video_validation.requested_pixels_per_second,
                  video_validation.limit_pixels_per_second,
                  video_validation.rejected_stream_index);
        return -1;
    }
    LOG_INFO("ipcam video capability accepted: confidence=%s active_instances=%d requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64,
             media_capability_confidence_string(video_capability.confidence),
             video_validation.active_encoder_instances,
             video_validation.requested_pixels_per_second,
             video_validation.limit_pixels_per_second);

    log_effective_config(&ctx->config);
    ctx->output.network_feedback_holder.callback = ipcam_handle_output_network_feedback;
    ctx->output.network_feedback_holder.userdata = ctx;
    if (ctx->config.video.stream_count > 0)
    {
        ctx->policy.light_fps.current_fps = ctx->config.video.streams[0].fps;
        ctx->policy.light_fps.target_fps = ctx->config.video.streams[0].fps;
        ctx->policy.light_fps.last_logged_target_fps = ctx->config.video.streams[0].fps;
        ctx->policy.adaptive.output.target_fps = ctx->config.video.streams[0].fps;
    }
    for (i = 0; i < IPCAM_MAX_STREAMS; ++i)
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
int init_ipcam_isp(IpCam *ctx)
{
    IspControllerConfig isp_config = {0};
    int source_idx = 0;

    if (!ctx->config.input.isp.enabled)
    {
        LOG_WARN("[ISP] disabled in config; ipcam continues with plain V4L2 capture");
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
        LOG_WARN("[ISP] requested but not active; ipcam continues with plain V4L2 capture");
    }
    return 0;
}
/**
 * @description: 初始化所有启用的视频采集设备。
 */
int init_ipcam_captures(IpCam *ctx)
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
int apply_ipcam_isp_ae_fps_constraint(IpCam *ctx, int target_fps)
{
    int ret = 0;

    if (!ctx || target_fps <= 0)
    {
        LOG_ERROR("apply_ipcam_isp_ae_fps_constraint failed: ctx=%p target_fps=%d",
                  (void *)ctx,
                  target_fps);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (!ctx->video.isp_ready)
        return MEDIA_OK;

    ret = isp_controller_set_ae_fps_constraint(&ctx->video.isp, target_fps);
    if (ret != 0)
    {
        LOG_ERROR("apply_ipcam_isp_ae_fps_constraint failed: target_fps=%d ret=%d",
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
int configure_ipcam_sensor_fps(IpCam *ctx)
{
    VideoFrameRateRequirement requirements[IPCAM_MAX_STREAMS] = {{0}};
    MediaResult plan_ret = MEDIA_OK;
    int sensor_fps = 0;
    int sensor_source_idx = -1;
    int stream_idx = 0;
    int set_ret = 0;

    if (!ctx)
    {
        LOG_ERROR("configure_ipcam_sensor_fps failed: ctx is NULL");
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
        LOG_ERROR("configure_ipcam_sensor_fps failed: select sensor fps ret=%d",
                  plan_ret);
        return plan_ret;
    }
    if (sensor_source_idx < 0 ||
        sensor_source_idx >= ctx->config.input.capture_source_count ||
        !ctx->video.captures[sensor_source_idx].ready)
    {
        LOG_ERROR("configure_ipcam_sensor_fps failed: source=%d count=%d ready=%d",
                  sensor_source_idx,
                  ctx->config.input.capture_source_count,
                  (sensor_source_idx >= 0 &&
                   sensor_source_idx < IPCAM_MAX_CAPTURE_SOURCES)
                      ? ctx->video.captures[sensor_source_idx].ready
                      : 0);
        return MEDIA_ERR_NOT_READY;
    }

    /*
     * 必须先更新 AE 最大曝光时间，再切换 Sensor 帧率。这样 RKAIQ 下一帧生成的
     * 曝光结果已经受新帧周期约束，不会在 Sensor 切换后重新写入旧 VBLANK。
     */
    set_ret = apply_ipcam_isp_ae_fps_constraint(ctx, sensor_fps);
    if (set_ret != MEDIA_OK)
    {
        LOG_ERROR("configure_ipcam_sensor_fps failed: apply AE constraint fps=%d ret=%d",
                  sensor_fps,
                  set_ret);
        return set_ret;
    }

    set_ret = v4l2_capture_set_fps(
        &ctx->video.captures[sensor_source_idx].capture,
        sensor_fps);
    if (set_ret != MEDIA_OK)
    {
        LOG_ERROR("configure_ipcam_sensor_fps failed: source=%d fps=%d ret=%d",
                  sensor_source_idx,
                  sensor_fps,
                  set_ret);
        return set_ret;
    }
    LOG_INFO("ipcam sensor fps configured: source=%d fps=%d streams=%d",
             sensor_source_idx,
             sensor_fps,
             ctx->config.video.stream_count);
    return MEDIA_OK;
}
/**
 * @description: 初始化所有启用 stream 的视频编码器。
 */
int init_ipcam_video_encoders(IpCam *ctx)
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
        if (ipcam_reset_encoder(ctx, i) != 0)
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
static int audio_encoder_group_is_referenced(const IpCamConfig *config,
                                             const char *group_name)
{
    const IpCamStreamConfig *stream = NULL;
    int i = 0;

    if (!config || !group_name || group_name[0] == '\0')
        return 0;
    if (config->system.record.enabled && config->system.record.audio_encoder_group &&
        strcmp(config->system.record.audio_encoder_group, group_name) == 0)
        return 1;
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
int init_ipcam_audio(IpCam *ctx)
{
    AudioCaptureConfig audio_capture_config = {0};
    AudioEncoderParams encoder_params = {0};
    const IpCamAudioEncoderGroupConfig *group = NULL;
    IpCamAudioEncoderGroupStats *group_stats = NULL;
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
            LOG_ERROR("init_ipcam_audio failed: create audio encoder manager");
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
                LOG_ERROR("init_ipcam_audio failed: group=%s unsupported negotiated channel conversion capture=%d encoder=%d",
                          group->name,
                          ctx->audio.capture.config.channels,
                          group->encoder.channels);
                return -1;
            }
            if (ctx->audio.capture.config.sample_rate < group->encoder.sample_rate ||
                ctx->audio.capture.config.sample_rate % group->encoder.sample_rate != 0)
            {
                LOG_ERROR("init_ipcam_audio failed: group=%s unsupported negotiated rate conversion capture=%d encoder=%d",
                          group->name,
                          ctx->audio.capture.config.sample_rate,
                          group->encoder.sample_rate);
                return -1;
            }
            if (ctx->audio.capture.config.period_frames %
                    (ctx->audio.capture.config.sample_rate / group->encoder.sample_rate) != 0)
            {
                LOG_ERROR("init_ipcam_audio failed: group=%s period_frames=%d is not aligned to negotiated rates capture=%d encoder=%d",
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
                LOG_ERROR("init_ipcam_audio failed: group=%s input_channel=%d capture_channels=%d",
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
                LOG_ERROR("init_ipcam_audio failed: register group index=%d name=%s codec=%d",
                          i,
                          group->name,
                          group->encoder.codec);
                return -1;
            }
            ctx->audio.encoder_group_ids[i] = group_id;
            stats_index = (size_t)(group_id - 1);
            if (stats_index >= IPCAM_MAX_AUDIO_ENCODER_GROUPS)
            {
                LOG_ERROR("init_ipcam_audio failed: runtime group id out of range group_id=%llu max=%d",
                          (unsigned long long)group_id,
                          IPCAM_MAX_AUDIO_ENCODER_GROUPS);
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
            LOG_ERROR("init_ipcam_audio failed: no runtime audio encoder group");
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
int init_ipcam_audio_talkback(IpCam *ctx)
{
    MediaResult result = MEDIA_OK;

    if (!ctx->config.audio.talkback.enabled)
    {
        LOG_WARN("audio talkback disabled in config; ipcam continues without talkback");
        return 0;
    }

    result = audio_talkback_init(&ctx->config.audio.talkback.module);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("init ipcam audio talkback failed: init result=%d", result);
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
static int init_ipcam_webrtc_runtime(IpCam *ctx)
{
    int i = 0;
    int has_webrtc = 0;
    MediaResult result = MEDIA_OK;

    if (!ctx)
    {
        LOG_ERROR("init_ipcam_webrtc_runtime failed: ctx is NULL");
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
        LOG_ERROR("init_ipcam_webrtc_runtime failed: create runtime result=%d",
                  result);
        return -1;
    }
    return 0;
}
/**
 * @description: 所有云端码流登记完成后启动 WebRTC 共享运行时。
 */
static int start_ipcam_webrtc_runtime(IpCam *ctx)
{
    MediaResult result = MEDIA_OK;

    if (!ctx)
    {
        LOG_ERROR("start_ipcam_webrtc_runtime failed: ctx is NULL");
        return -1;
    }
    if (!ctx->output.webrtc_runtime)
        return 0;

    result = media_output_webrtc_runtime_start(ctx->output.webrtc_runtime);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("start_ipcam_webrtc_runtime failed: start runtime result=%d",
                  result);
        return -1;
    }
    return 0;
}
/**
 * @description: 创建并启动全部输出通道。
 */
int init_ipcam_outputs(IpCam *ctx)
{
    /*
     * WebRTC 输出在 setup/start 阶段借用共享运行时并登记 stream_id，
     * 因此共享运行时必须先创建、后连接。
     */
    if (init_ipcam_webrtc_runtime(ctx) != 0)
    {
        LOG_ERROR("init_ipcam_outputs failed: init WebRTC runtime");
        return -1;
    }
    if (setup_outputs(ctx) != 0)
    {
        LOG_ERROR("init_ipcam_outputs failed: setup outputs");
        return -1;
    }
    if (start_outputs(ctx) != 0)
    {
        LOG_ERROR("init_ipcam_outputs failed: start outputs");
        return -1;
    }
    /* 启动webRTC信令客户端 */
    if (start_ipcam_webrtc_runtime(ctx) != 0)
    {
        LOG_ERROR("init_ipcam_outputs failed: start WebRTC runtime");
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
void deinit_ipcam_outputs(IpCam *ctx)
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
 * @brief 绑定已准备的视频流和运行时音频组，启动异步录像线程。
 * @note 存储不可用由录像线程报告并重试，不影响预览启动。
 */
int init_ipcam_record(IpCam *ctx)
{
    const IpCamRecordConfig *source = &ctx->config.system.record;
    if (source->legacy_file_path && source->legacy_file_path[0])
        LOG_WARN("device.record_file_path is deprecated; use [record] for fMP4");
    if (!source->enabled)
        return 0;

    const IpCamStreamConfig *stream = &ctx->config.video.streams[source->stream_index];
    RecordConfig config = {0};
    config.directory = source->directory;
    config.mount_point = source->mount_point;
    config.stream = source->stream;
    config.stream_index = source->stream_index;
    config.width = stream->width;
    config.height = stream->height;
    config.fps = stream->fps;
    config.video_codec = ctx->video.streams[source->stream_index].encoder.codec;
    config.segment_seconds = source->segment_seconds;
    config.segment_max_bytes = source->segment_max_bytes;
    config.max_total_bytes = (uint64_t)source->max_total_mb * 1024 * 1024;
    config.min_free_bytes = (uint64_t)source->min_free_mb * 1024 * 1024;
    config.retry_interval_ms = source->retry_interval_ms;
    config.queue_max_bytes = source->queue_max_bytes;
    config.sync_fragments = source->sync_fragments;
    if (source->audio_group_index >= 0)
    {
        config.audio_group = ctx->audio.encoder_group_ids[source->audio_group_index];
        if (config.audio_group == AUDIO_ENCODER_INVALID_GROUP_ID)
        {
            LOG_ERROR("record init failed: AAC group %s did not start", source->audio_encoder_group);
            return -1;
        }
    }
    ctx->record = record_create(&config);
    return ctx->record ? 0 : -1;
}
/**
 * @description: 初始化运行期统计和 benchmark 窗口。
 */
int init_ipcam_runtime_stats(IpCam *ctx)
{
    MediaResult stats_ret = MEDIA_OK;
    int stream_idx = 0;

    if (!ctx)
    {
        LOG_ERROR("init_ipcam_runtime_stats failed: ctx is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }

    for (stream_idx = 0; stream_idx < IPCAM_MAX_STREAMS; ++stream_idx)
    {
        stats_ret = ipcam_video_pipeline_stats_init(
            &ctx->metrics.video_pipeline[stream_idx]);
        if (stats_ret != MEDIA_OK)
        {
            LOG_ERROR("init_ipcam_runtime_stats failed: init video stats stream=%d ret=%d",
                      stream_idx,
                      stats_ret);
            return stats_ret;
        }
    }
    __atomic_store_n(&ctx->running, 1, __ATOMIC_RELEASE);
    ctx->metrics.throughput.last_ts_us = ipcam_get_now_us();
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
    ipcam_bench_reset_window(ctx);
    return MEDIA_OK;
}
