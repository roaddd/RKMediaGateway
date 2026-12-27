/**
 * @file ipcamConfigReport.c
 * @brief 将有效网关配置格式化为只读调试报告，不访问硬件或凭据文件。
 */
#include "ipcamConfigReport.h"
#include "logger.h"

#include <stdarg.h>
#include <stdio.h>

/** @brief 一次格式化调用的私有写入状态，不使用全局可变缓冲区。 */
typedef struct {
    char *output;       /* 调用者提供的输出缓冲区。 */
    size_t capacity;    /* 缓冲区总容量，包含末尾零字符。 */
    size_t length;      /* 当前实际写入的字节数。 */
    MediaResult result; /* 首个格式化错误；失败后停止继续追加。 */
} ConfigReportWriter;

/**
 * @brief 返回可安全打印的可选配置字符串。
 * @param[in] value 可空字符串，不转移所有权。
 * @return 原字符串或空字符串常量。
 */
static const char *ipcam_debug_safe_str(const char *value)
{
    return value && value[0] ? value : "";
}

/**
 * @brief 用稳定文本显示开关，不依赖终端颜色。
 * @param enabled 非零表示开启。
 * @return on 或 off 常量。
 */
static const char *ipcam_debug_switch_name(int enabled)
{
    return enabled ? "on" : "off";
}

/**
 * @brief 追加一段报告，记录截断错误并始终保留末尾零字符。
 * @param[in,out] writer 已通过入口校验的本次报告状态。
 * @param[in] format printf 格式字符串，后接格式化参数。
 * @note 首个错误保存在 writer 中，由顶层接口统一记录日志并返回。
 */
static void config_report_append(ConfigReportWriter *writer, const char *format, ...)
{
    va_list args; /* 必须通过 va_start 初始化，不使用普通标量初始化。 */
    int written = 0;
    size_t remaining = 0;

    if (writer->result != MEDIA_OK)
        return;
    remaining = writer->capacity - writer->length;
    va_start(args, format);
    written = vsnprintf(writer->output + writer->length, remaining, format, args);
    va_end(args);
    /* 即使平台格式化函数失败，也不能把未终止的文本交给命令服务。 */
    writer->output[writer->capacity - 1] = '\0';
    if (written < 0)
        writer->result = MEDIA_ERR;
    else if ((size_t)written >= remaining)
        writer->result = MEDIA_ERR_FULL;
    else
        writer->length += (size_t)written;
}

/**
 * @brief 使用空行及纯文本标题分隔配置，不输出 ANSI 控制字符。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] title 固定分区标题。
 */
static void config_report_section(ConfigReportWriter *writer, const char *title)
{
    config_report_append(writer, "\n--------%s--------\n", title);
}

/**
 * @brief 以紧凑格式打印一组视频编码参数。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] name 场景档位名称。
 * @param[in] params 对应档位的编码参数。
 *
 * 配置查询中同类编码参数较多，合并输出后可直接比较不同场景或不同码流的差异。
 */
static void ipcam_debug_append_encode_params_compact(ConfigReportWriter *writer,
                                                       const char *name,
                                                       const MediaVideoEncodeParams *params)
{
    const char *use_name = NULL;

    if (!writer || !params)
        return;

    use_name = name ? name : "encode";
    config_report_append(writer,
                               "  %-10s fps=%-3d bitrate=%-8d gop=%-4d rc=%d\n",
                               use_name,
                               params->fps,
                               params->bitrate,
                               params->gop,
                               params->rc_mode);
    config_report_append(writer,
                               "             qp(init=%d, p=[%d,%d], i=[%d,%d], step=%d)\n",
                               params->qp_init,
                               params->qp_min,
                               params->qp_max,
                               params->qp_min_i,
                               params->qp_max_i,
                               params->qp_max_step);
}

/**
 * @brief 以紧凑格式打印 RTSP 输出配置。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] rtsp 协议配置；音频编码绑定在所属码流的 audio_groups 行显示。
 */
static void ipcam_debug_append_rtsp_config_compact(ConfigReportWriter *writer,
                                                      const MediaOutputRtspConfig *rtsp)
{
    if (!writer || !rtsp)
        return;

    config_report_append(writer,
                               "  RTSP   name=%s session=%s listen=%s:%d queue=%d\n",
                               ipcam_debug_safe_str(rtsp->name),
                               ipcam_debug_safe_str(rtsp->session_name),
                               ipcam_debug_safe_str(rtsp->server_ip),
                               rtsp->server_port,
                               rtsp->queue_capacity);
    config_report_append(writer,
                               "         auth=%s user=%s password=%s\n",
                               ipcam_debug_switch_name(rtsp->auth_enable),
                               ipcam_debug_safe_str(rtsp->user),
                               rtsp->password && rtsp->password[0] ? "set" : "empty");
}

/**
 * @brief 以紧凑格式打印 RTMP 输出配置。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] rtmp 协议配置；发布 URL 可能包含密钥，整项脱敏。
 */
static void ipcam_debug_append_rtmp_config_compact(ConfigReportWriter *writer,
                                                      const MediaOutputRtmpConfig *rtmp)
{
    if (!writer || !rtmp)
        return;

    config_report_append(writer,
                               "  RTMP   name=%s queue=%d reconnect=%dms timeout=%dms audio=%s\n",
                               ipcam_debug_safe_str(rtmp->name),
                               rtmp->queue_capacity,
                               rtmp->reconnect_interval_ms,
                               rtmp->connect_timeout_ms,
                               ipcam_debug_switch_name(rtmp->audio_enabled));
    config_report_append(writer,
                               "         url=%s\n         metadata_video=%dx%d@%dfps bitrate=%d codec=%s encoder=%s\n",
                               rtmp->publish_url && rtmp->publish_url[0] ? "set (redacted)" : "empty",
                               rtmp->video_width,
                               rtmp->video_height,
                               rtmp->video_fps,
                               rtmp->video_bitrate,
                               ipcam_debug_safe_str(rtmp->video_codec_name),
                               ipcam_debug_safe_str(rtmp->encoder_name));
}

/**
 * @brief 以紧凑格式打印 GB28181 输出配置。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] gb28181 信令与媒体配置，不输出设备认证密码。
 */
static void ipcam_debug_append_gb28181_config_compact(ConfigReportWriter *writer,
                                                         const MediaOutputGb28181Config *gb28181)
{
    if (!writer || !gb28181)
        return;

    config_report_append(writer,
                               "  GB28181 name=%s server=%s:%d bind=%s:%d media=%s:%d queue=%d\n",
                               ipcam_debug_safe_str(gb28181->name),
                               ipcam_debug_safe_str(gb28181->server_ip),
                               gb28181->server_port,
                               ipcam_debug_safe_str(gb28181->bind_ip),
                               gb28181->local_sip_port,
                               ipcam_debug_safe_str(gb28181->media_ip),
                               gb28181->media_port,
                               gb28181->queue_capacity);
    config_report_append(writer,
                               "         server_id=%s device_id=%s channel_id=%s expires=%ds keepalive=%ds retry=%ds\n",
                               ipcam_debug_safe_str(gb28181->server_id),
                               ipcam_debug_safe_str(gb28181->device_id),
                               ipcam_debug_safe_str(gb28181->channel_id),
                               gb28181->register_expires,
                               gb28181->keepalive_interval_sec,
                               gb28181->register_retry_interval_sec);
}


/**
 * @brief 显示网关级缺省开关，并明确其不等同于输出连接状态。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 已准备的网关配置。
 */
static void config_report_ipcam(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    config_report_section(writer, "DEVICE");
    config_report_append(writer, "  source=in_memory_config (hardware parameters: getEncoder; runtime: getStatus)\n");
    config_report_append(writer, "  capture_sources=%d streams=%d stats_interval_sec=%d log_level=%d\n",
                         cfg->input.capture_source_count, cfg->video.stream_count,
                         cfg->system.runtime.stats_interval_sec, cfg->system.log.level);
    config_report_append(writer, "  global_defaults: rtsp=%s rtmp=%s gb28181=%s webrtc=%s\n",
                         ipcam_debug_switch_name(cfg->output.switches.enable_rtsp),
                         ipcam_debug_switch_name(cfg->output.switches.enable_rtmp),
                         ipcam_debug_switch_name(cfg->output.switches.enable_gb28181),
                         ipcam_debug_switch_name(cfg->output.switches.enable_webrtc));
    config_report_append(writer, "  per-stream outputs below are effective routing flags, NOT connection status\n");
}

/**
 * @brief 显示逻辑入口到物理编码流的映射，并直接揭示派生标志不一致。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 包含档位、派生绑定及共享信令参数的有效配置。
 */
static void config_report_webrtc(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    const IpCamStreamConfig *selected = NULL;
    const IpCamWebRtcVideoBindingConfig *binding = &cfg->output.webrtc_video;
    const char *profile = "invalid";
    int stream_idx = 0;
    int enabled_count = 0;
    int consistent = 0;

    if (binding->active_profile == IPCAM_WEBRTC_QUALITY_HD)
        profile = "hd";
    else if (binding->active_profile == IPCAM_WEBRTC_QUALITY_SMOOTH)
        profile = "smooth";
    for (stream_idx = 0; stream_idx < cfg->video.stream_count; ++stream_idx)
        if (cfg->video.streams[stream_idx].enable_webrtc)
            ++enabled_count;
    if (binding->selected_stream_index >= 0 && binding->selected_stream_index < cfg->video.stream_count)
        selected = &cfg->video.streams[binding->selected_stream_index];
    consistent = cfg->output.switches.enable_webrtc
        ? selected && selected->enabled && selected->enable_webrtc && enabled_count == 1
        : binding->selected_stream_index == -1 && enabled_count == 0;

    config_report_section(writer, "WEBRTC_BINDING");
    config_report_append(writer, "  enabled=%s profile=%s(%d) binding=%s\n",
                         ipcam_debug_switch_name(cfg->output.switches.enable_webrtc),
                         profile, binding->active_profile, consistent ? "consistent" : "INCONSISTENT");
    config_report_append(writer, "  profile_targets: smooth=%s hd=%s (selected at startup)\n",
                         ipcam_debug_safe_str(binding->smooth.stream_name),
                         ipcam_debug_safe_str(binding->hd.stream_name));
    config_report_append(writer, "  selected_index=%d physical_stream=%s logical_stream_id=%s\n",
                         binding->selected_stream_index,
                         selected ? ipcam_debug_safe_str(selected->name) : "none",
                         selected ? ipcam_debug_safe_str(selected->webrtc.signaling.stream_id) : "none");
    config_report_append(writer, "  cloud: device_id=%s url=%s device_credentials_file=%s\n",
                         ipcam_debug_safe_str(cfg->output.webrtc_shared.cloud.device_id),
                         cfg->output.webrtc_shared.cloud.url[0] ? "set (redacted)" : "empty",
                         cfg->output.webrtc_shared.cloud.token_file[0] ? "set" : "empty");
    config_report_append(writer, "  ice: relay_only=%s stun=%s:%d turn=%s:%d turn_password_file=%s\n",
                         ipcam_debug_switch_name(cfg->output.webrtc_shared.ice.relay_only),
                         ipcam_debug_safe_str(cfg->output.webrtc_shared.ice.stun.host),
                         cfg->output.webrtc_shared.ice.stun.port,
                         ipcam_debug_safe_str(cfg->output.webrtc_shared.ice.turn.host),
                         cfg->output.webrtc_shared.ice.turn.port,
                         cfg->output.webrtc_shared.ice.turn.password_file[0] ? "set" : "empty");
}

/**
 * @brief 显示编码缺省值；不将其误标为各 MPP 编码器当前硬件参数。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 网关配置，多码流下以逐流参数为准。
 */
static void config_report_video_defaults(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    const IpCamEncodeDefaultConfig *encode = &cfg->video.encode;
    config_report_section(writer, "VIDEO_DEFAULT");
    config_report_append(writer, "  configured streams=%d; bitrates=bit/s; per-stream values take precedence\n", cfg->video.stream_count);
    config_report_append(writer,
                               "  fallback   fps=%-3d bitrate=%-8d gop=%-4d rc=%d h264(profile=%d, level=%d, cabac=%s)\n",
                               encode->fps,
                               encode->bitrate,
                               encode->gop,
                               encode->rc_mode,
                               encode->h264_profile,
                               encode->h264_level,
                               ipcam_debug_switch_name(encode->h264_cabac_en));
    config_report_append(writer,
                               "             qp(init=%d, p=[%d,%d], i=[%d,%d], step=%d)\n",
                               encode->qp_init,
                               encode->qp_min,
                               encode->qp_max,
                               encode->qp_min_i,
                               encode->qp_max_i,
                               encode->qp_max_step);


}

/**
 * @brief 逐流展示有效编码参数、动态档位和协议路由。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 已通过数组数量校验的网关配置。
 * @note 协议详细参数缩进归属当前码流；未启用的协议配置不代表已创建输出。
 */
static void config_report_streams(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    const IpCamStreamConfig *stream = NULL;
    char title[64] = {0};
    int stream_idx = 0;
    for (stream_idx = 0; stream_idx < cfg->video.stream_count && stream_idx < IPCAM_MAX_STREAMS; ++stream_idx)
    {
        stream = &cfg->video.streams[stream_idx];
        snprintf(title, sizeof(title), "VIDEO_STREAM_%d", stream_idx);
        config_report_section(writer, title);
        config_report_append(writer,
                                   "  name=%s enabled=%s source=%d video=%dx%d@%dfps bitrate=%d gop=%d rc=%d\n",
                                   ipcam_debug_safe_str(stream->name),
                                   ipcam_debug_switch_name(stream->enabled),
                                   stream->source_index,
                                   stream->width,
                                   stream->height,
                                   stream->fps,
                                   stream->bitrate,
                                   stream->gop,
                                   stream->rc_mode);
        if (stream->codec == MEDIA_CODEC_H265)
            config_report_append(writer, "  h265(profile=%d, level=%d)",
                                 stream->h265_profile, stream->h265_level);
        else
            config_report_append(writer, "  h264(profile=%d, level=%d, cabac=%s)",
                                   stream->h264_profile,
                                   stream->h264_level,
                                   ipcam_debug_switch_name(stream->h264_cabac_en));
        config_report_append(writer, " qp(init=%d, p=[%d,%d], i=[%d,%d], step=%d)\n",
                                   stream->qp_init,
                                   stream->qp_min,
                                   stream->qp_max,
                                   stream->qp_min_i,
                                   stream->qp_max_i,
                                   stream->qp_max_step);
        config_report_append(writer,
                                   "  outputs: rtsp=%s rtmp=%s gb28181=%s webrtc=%s\n",
                                   ipcam_debug_switch_name(stream->enable_rtsp),
                                   ipcam_debug_switch_name(stream->enable_rtmp),
                                   ipcam_debug_switch_name(stream->enable_gb28181),
                                   ipcam_debug_switch_name(stream->enable_webrtc));
        config_report_append(writer, "\n  dynamic profiles (bitrate in bit/s):\n");
        ipcam_debug_append_encode_params_compact(writer, "LOW_LIGHT", &stream->dynamic_profiles.low_light);
        ipcam_debug_append_encode_params_compact(writer, "NORMAL", &stream->dynamic_profiles.normal);
        ipcam_debug_append_encode_params_compact(writer, "BRIGHT", &stream->dynamic_profiles.bright);
        config_report_append(writer, "\n  protocol settings (disabled entries do not create outputs):\n");
        config_report_append(writer, "    audio_groups: rtsp=%s rtmp=%s gb28181=%s webrtc=%s\n",
                             ipcam_debug_safe_str(stream->rtsp_audio.encoder_group),
                             ipcam_debug_safe_str(stream->rtmp_audio.encoder_group),
                             ipcam_debug_safe_str(stream->gb28181_audio.encoder_group),
                             ipcam_debug_safe_str(stream->webrtc_audio.encoder_group));
        ipcam_debug_append_rtsp_config_compact(writer, &stream->rtsp);
        ipcam_debug_append_rtmp_config_compact(writer, &stream->rtmp);
        ipcam_debug_append_gb28181_config_compact(writer, &stream->gb28181);
        config_report_append(writer, "  WebRTC name=%s selected=%s logical_stream_id=%s queue=%d rtp_fps=%d\n",
                             stream->webrtc.name, ipcam_debug_switch_name(stream->enable_webrtc),
                             stream->webrtc.signaling.stream_id, stream->webrtc.queue_capacity,
                             stream->webrtc.media.video_fps);
    }


}

/**
 * @brief 分开显示 ALSA 采集、音频编码组和对讲播放配置。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 已通过编码组数量校验的网关配置。
 * @note 采集声道与编码声道独立；配置组数不等于实际活动编码器实例数。
 */
static void config_report_audio(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    const AudioSourceConfig *audio = &cfg->audio.source;
    const IpCamAudioEncoderConfig *encoder = NULL;
    int group_idx = 0;

    config_report_section(writer, "AUDIO");
    config_report_append(writer, "  capture: enabled=%s device=%s rate_hz=%d channels=%d period_frames=%d buffer_periods=%d\n",
                         ipcam_debug_switch_name(audio->enabled), ipcam_debug_safe_str(audio->capture.device_name),
                         audio->capture.sample_rate, audio->capture.channels,
                         audio->capture.period_frames, audio->capture.buffer_periods);
    config_report_append(writer, "  encoder_groups=%d (configuration entries, not active encoder instance counts)\n", audio->encoder_group_count);
    config_report_append(writer, "  name                 codec  rate_hz channels input_channel bitrate_bps\n");
    for (group_idx = 0; group_idx < audio->encoder_group_count; ++group_idx)
    {
        encoder = &audio->encoder_groups[group_idx].encoder;
        config_report_append(writer, "  %-20s %-6d %-7d %-8d %-13d %d\n",
                             audio->encoder_groups[group_idx].name, encoder->codec,
                             encoder->sample_rate, encoder->channels, encoder->input_channel,
                             encoder->codec == MEDIA_CODEC_OPUS ? encoder->opus.bitrate
                             : encoder->codec == MEDIA_CODEC_AAC ? encoder->aac.bitrate : 0);
    }
    config_report_append(writer, "  talkback: enabled=%s device=%s rate_hz=%d decoder_channels=%d playback_channels=%d\n",
                         ipcam_debug_switch_name(cfg->audio.talkback.enabled),
                         ipcam_debug_safe_str(cfg->audio.talkback.module.playback_device),
                         cfg->audio.talkback.module.sample_rate, cfg->audio.talkback.module.decoder_channels,
                         cfg->audio.talkback.module.playback_channels);
}

/**
 * @brief 单独显示环境亮度调帧率策略的阈值与时间单位。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 提供环境策略参数，不包含当前策略执行结果。
 */
static void config_report_light_policy(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    const IpCamLightFpsPolicyConfig *light_fps = &cfg->policy.light_fps;
    config_report_section(writer, "POLICY_LIGHT_FPS");
    config_report_append(writer,
                               "  enabled=%s targets(normal=%d, low_light=%d, bright=%d)\n",
                               ipcam_debug_switch_name(light_fps->enabled),
                               light_fps->targets.normal_fps,
                               light_fps->targets.low_light_fps,
                               light_fps->targets.bright_fps);
    config_report_append(writer,
                               "  timing: evaluate=%dms switch_min=%dms confirm(bright=%dms, low=%dms, ae=%dms)\n",
                               light_fps->timing.evaluate_interval_ms,
                               light_fps->timing.min_switch_interval_ms,
                               light_fps->timing.bright_confirm_ms,
                               light_fps->timing.low_light_confirm_ms,
                               light_fps->timing.ae_scene_confirm_ms);
    config_report_append(writer,
                               "  bright: exposure<=%.2fus gain<=%.2f luma>=%.2f\n",
                               light_fps->ae.bright_max_exposure_us,
                               light_fps->ae.bright_max_analog_gain,
                               light_fps->ae.bright_min_mean_luma);
    config_report_append(writer,
                               "  low:    exposure_ratio>=%.2f gain>=%.2f luma<=%.2f\n",
                               light_fps->ae.low_light_min_exposure_ratio,
                               light_fps->ae.low_light_min_analog_gain,
                               light_fps->ae.low_light_max_mean_luma);


}

/**
 * @brief 按检测阈值和动作表显示网络编码策略，不与当前码流参数混排。
 * @param[in,out] writer 本次报告写入状态。
 * @param[in] cfg 提供网络检测阈值、码率边界及各档动作的配置。
 */
static void config_report_network_policy(ConfigReportWriter *writer, const IpCamConfig *cfg)
{
    const IpCamNetworkEncodePolicyConfig *network_encode = &cfg->policy.network_encode;
    config_report_section(writer, "POLICY_NETWORK_ENCODE");
    config_report_append(writer,
                               "  enabled=%s pacing=%s interval=%dms change=%d%% confirm(down=%d, up=%d)\n",
                               ipcam_debug_switch_name(network_encode->enabled),
                               ipcam_debug_switch_name(network_encode->pacing_enabled),
                               network_encode->pacing_update_interval_ms,
                               network_encode->pacing_update_change_percent,
                               network_encode->network_downgrade_confirm_count,
                               network_encode->network_upgrade_confirm_count);
    config_report_append(writer,
                               "  limits: base_fps=%d bitrate=[%d,%d] bit/s\n",
                               network_encode->base_fps,
                               network_encode->min_bitrate,
                               network_encode->max_bitrate);
    config_report_append(writer,
                               "  detector   lost  rtt_ms  jitter_ms  queue_depth\n"
                               "  ---------  ----  ------  ---------  -----------\n"
                               "  NORMAL     %-4u  %-6u  %-9u  %-11d\n"
                               "  BAD        %-4u  %-6u  %-9u  %-11d\n"
                               "  VERY_BAD   %-4u  %-6u  %-9u  %-11d\n",
                               network_encode->network.detector.normal.min_fraction_lost,
                               network_encode->network.detector.normal.min_rtt_ms,
                               network_encode->network.detector.normal.min_jitter_ms,
                               network_encode->network.detector.normal.min_queue_depth,
                               network_encode->network.detector.bad.min_fraction_lost,
                               network_encode->network.detector.bad.min_rtt_ms,
                               network_encode->network.detector.bad.min_jitter_ms,
                               network_encode->network.detector.bad.min_queue_depth,
                               network_encode->network.detector.very_bad.min_fraction_lost,
                               network_encode->network.detector.very_bad.min_rtt_ms,
                               network_encode->network.detector.very_bad.min_jitter_ms,
                               network_encode->network.detector.very_bad.min_queue_depth);
    config_report_append(writer,
                               "  action     max_fps  bitrate%%  pacing%%  min_pacing_bps  keyframe_ms\n"
                               "  ---------  -------  --------  -------  --------------  -----------\n"
                               "  GOOD       %-7d  %-8d  %-7d  %-14d  %-11d\n"
                               "  NORMAL     %-7d  %-8d  %-7d  %-14d  %-11d\n"
                               "  BAD        %-7d  %-8d  %-7d  %-14d  %-11d\n"
                               "  VERY_BAD   %-7d  %-8d  %-7d  %-14d  %-11d\n",
                               network_encode->network.action.good.max_fps,
                               network_encode->network.action.good.bitrate_percent,
                               network_encode->network.action.good.pacing_percent,
                               network_encode->network.action.good.min_pacing_rate_bps,
                               network_encode->network.action.good.keyframe_interval_ms,
                               network_encode->network.action.normal.max_fps,
                               network_encode->network.action.normal.bitrate_percent,
                               network_encode->network.action.normal.pacing_percent,
                               network_encode->network.action.normal.min_pacing_rate_bps,
                               network_encode->network.action.normal.keyframe_interval_ms,
                               network_encode->network.action.bad.max_fps,
                               network_encode->network.action.bad.bitrate_percent,
                               network_encode->network.action.bad.pacing_percent,
                               network_encode->network.action.bad.min_pacing_rate_bps,
                               network_encode->network.action.bad.keyframe_interval_ms,
                               network_encode->network.action.very_bad.max_fps,
                               network_encode->network.action.very_bad.bitrate_percent,
                               network_encode->network.action.very_bad.pacing_percent,
                               network_encode->network.action.very_bad.min_pacing_rate_bps,
                               network_encode->network.action.very_bad.keyframe_interval_ms);


}

/**
 * @brief 格式化有效配置快照；不访问凭据文件，不读取硬件或修改网关状态。
 * @param[in] cfg 已准备的配置快照。
 * @param[out] output 接收零结尾的纯文本报告。
 * @param capacity output 容量，包含末尾零字符。
 * @return MEDIA_OK 成功；参数非法或缓冲区不足时返回 MediaResult 错误码并记录日志。
 */
MediaResult ipcam_debug_format_config(const IpCamConfig *cfg, char *output, size_t capacity)
{
    ConfigReportWriter storage = {output, capacity, 0, MEDIA_OK};
    ConfigReportWriter *writer = &storage;

    if (output && capacity > 0)
        output[0] = '\0';
    if (!cfg || !output || capacity == 0 ||
        cfg->video.stream_count < 0 || cfg->video.stream_count > IPCAM_MAX_STREAMS ||
        cfg->audio.source.encoder_group_count < 0 ||
        cfg->audio.source.encoder_group_count > IPCAM_MAX_AUDIO_ENCODER_GROUPS)
    {
        LOG_ERROR("format ipcam config failed: cfg=%p output=%p capacity=%lu",
                  (const void *)cfg, (void *)output, (unsigned long)capacity);
        return MEDIA_ERR_INVALID_PARAM;
    }

    /* 先展示总开关及实际 WebRTC 绑定，随后按码流、音频和策略展开。 */
    config_report_append(writer, "cmd=getConfig\n");
    config_report_ipcam(writer, cfg);
    config_report_webrtc(writer, cfg);
    config_report_video_defaults(writer, cfg);
    config_report_streams(writer, cfg);
    config_report_audio(writer, cfg);
    const IpCamRecordConfig *record = &cfg->system.record;
    config_report_section(writer, "RECORD");
    config_report_append(writer, "  enabled=%d directory=%s stream=%s audio_group=%s segment_seconds=%d max_total_mb=%d\n",
                         record->enabled, ipcam_debug_safe_str(record->directory),
                         ipcam_debug_safe_str(record->stream), ipcam_debug_safe_str(record->audio_encoder_group),
                         record->segment_seconds, record->max_total_mb);
    config_report_light_policy(writer, cfg);
    config_report_network_policy(writer, cfg);
    if (writer->result != MEDIA_OK)
        LOG_ERROR("format ipcam config failed: result=%d capacity=%lu", writer->result, (unsigned long)capacity);
    return writer->result;
}
