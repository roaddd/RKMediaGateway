/**
 * @file ipcamConfig.c
 * @brief 网关启动配置的纯校验、缺省参数填充和协议绑定。
 *
 * 不创建线程、硬件、网络连接或输出队列；初始化和离线回归测试共用此实现。
 */
#include "ipcamConfig.h"
#include "ipcamWebRtcProfile.h"
#include "audioFrameSource.h"
#include "commonDef.h"
#include "logger.h"

#include <stdio.h>
#include <string.h>

/** @brief 为旧配置的可选字符串提供缺省值，不转移字符串所有权。 */
static const char *safe_str(const char *value, const char *fallback)
{
    return (value && value[0] != '\0') ? value : fallback;
}

static int is_empty_string(const char *value)
{
    return !value || value[0] == '\0';
}

static int config_error_string(const char *field)
{
    LOG_ERROR("ipcam config invalid: %s is empty", field);
    return MEDIA_ERR_INVALID_CONFIG;
}

static int config_error_int(const char *field, int value, const char *rule)
{
    LOG_ERROR("ipcam config invalid: %s=%d %s", field, value, rule);
    return MEDIA_ERR_INVALID_CONFIG;
}

static int require_non_empty_string(const char *field, const char *value)
{
    return is_empty_string(value) ? config_error_string(field) : 0;
}

static int require_positive_int(const char *field, int value)
{
    return (value <= 0) ? config_error_int(field, value, "must be > 0") : 0;
}

static int require_even_positive_int(const char *field, int value)
{
    if (value <= 0)
        return config_error_int(field, value, "must be > 0");
    if (value & 1)
        return config_error_int(field, value, "must be even");
    return 0;
}

/**
 * @description: 归一化 ISP 运行时图像控制配置。
 *
 * 当控制功能未启用时，将所有控制项设置为“不修改”哨兵值，避免 RKAIQ 启动后
 * 被默认配置意外改写亮度、曝光、白平衡、降噪等 IQ/3A 参数。控制功能启用时保留
 * 用户配置，由 ispController 在下发前按各字段范围进一步裁剪。
 */
static void fill_default_isp_controls(IspControllerImageControls *controls)
{
    if (!controls)
        return;

    controls->enabled = controls->enabled ? 1 : 0;
    if (!controls->enabled)
    {
        controls->brightness = -1;
        controls->contrast = -1;
        controls->saturation = -1;
        controls->hue = -1;
        controls->sharpness = -1;
        controls->exposure_mode = -1;
        controls->exposure_time = -1.0f;
        controls->exposure_gain = -1.0f;
        controls->wb_mode = -1;
        controls->wb_ct = 0;
        controls->wb_rgain = -1.0f;
        controls->wb_grgain = -1.0f;
        controls->wb_gbgain = -1.0f;
        controls->wb_bgain = -1.0f;
        controls->anti_flicker_enable = -1;
        controls->power_line_freq = -1;
        controls->nr_mode = -1;
        controls->anr_strength = -1;
        controls->dehaze_mode = -1;
        controls->dehaze_strength = -1;
    }
}

/**
 * @description: 归一化低照度自动优化配置。
 *
 * 该函数只补齐策略阈值和合法范围，不直接修改 ISP 或编码器状态。真正的低照度检测、
 * RKAIQ 参数下发和码率联动会在运行期统计周期中完成。
 */
static void fill_default_low_light_config(IspControllerLowLightConfig *cfg)
{
    if (!cfg)
        return;

    /*
     * 低照度策略默认关闭，避免未经过板端验证时自动改变曝光、降噪、锐度和码率。
     * 启用后使用 env_lux + mean_luma 双阈值判断，并通过 enter/exit 差值形成回滞。
     */
    cfg->enabled = cfg->enabled ? 1 : 0;
    if (cfg->enter_lux <= 0.0f)
        cfg->enter_lux = 20.0f;
    if (cfg->exit_lux <= cfg->enter_lux)
        cfg->exit_lux = 35.0f;
    if (cfg->enter_mean_luma <= 0.0f)
        cfg->enter_mean_luma = 35.0f;
    if (cfg->exit_mean_luma <= cfg->enter_mean_luma)
        cfg->exit_mean_luma = 48.0f;
    if (cfg->nr_strength < -1)
        cfg->nr_strength = -1;
    if (cfg->sharpness < -1)
        cfg->sharpness = -1;
    if (cfg->normal_nr_strength < -1)
        cfg->normal_nr_strength = -1;
    if (cfg->normal_sharpness < -1)
        cfg->normal_sharpness = -1;
    /*
     * 码率提升按百分比配置，IpCamStats 会以每路原始配置码率为基准计算目标码率。
     * 这里只做合法性归一化，不直接改 stream bitrate。
     */
    if (cfg->bitrate_boost_percent < 0)
        cfg->bitrate_boost_percent = 0;
    if (cfg->qp_delta < -20)
        cfg->qp_delta = -20;
    if (cfg->qp_delta > 20)
        cfg->qp_delta = 20;
    if (cfg->min_switch_interval_ms <= 0)
        cfg->min_switch_interval_ms = 5000;
}

static int normalize_supported_light_fps(int fps, int fallback)
{
    if (fps == 15 || fps == 30 || fps == 60)
        return fps;
    return fallback;
}

static void fill_default_light_fps_policy_config(IpCamLightFpsPolicyConfig *cfg)
{
    if (!cfg)
        return;

    cfg->enabled = cfg->enabled ? 1 : 0;
    cfg->targets.normal_fps = normalize_supported_light_fps(cfg->targets.normal_fps, DEFAULT_ENCODE_FPS);
    cfg->targets.low_light_fps = normalize_supported_light_fps(cfg->targets.low_light_fps, 15);
    cfg->targets.bright_fps = normalize_supported_light_fps(cfg->targets.bright_fps, 60);
    if (cfg->timing.min_switch_interval_ms <= 0)
        cfg->timing.min_switch_interval_ms = DEFAULT_DYNAMIC_FPS_MIN_SWITCH_INTERVAL_MS;
    if (cfg->timing.evaluate_interval_ms <= 0)
        cfg->timing.evaluate_interval_ms = DEFAULT_DYNAMIC_FPS_EVALUATE_INTERVAL_MS;
    if (cfg->timing.bright_confirm_ms <= 0)
        cfg->timing.bright_confirm_ms = DEFAULT_DYNAMIC_FPS_BRIGHT_CONFIRM_MS;
    if (cfg->timing.low_light_confirm_ms <= 0)
        cfg->timing.low_light_confirm_ms = DEFAULT_DYNAMIC_FPS_LOW_LIGHT_CONFIRM_MS;
    if (cfg->timing.ae_scene_confirm_ms <= 0)
        cfg->timing.ae_scene_confirm_ms = 3000;
    if (cfg->ae.bright_max_exposure_us <= 0.0f)
        cfg->ae.bright_max_exposure_us = 8000.0f;
    if (cfg->ae.bright_max_analog_gain <= 0.0f)
        cfg->ae.bright_max_analog_gain = 2.0f;
    if (cfg->ae.bright_min_mean_luma <= 0.0f)
        cfg->ae.bright_min_mean_luma = 58.0f;
    if (cfg->ae.low_light_min_exposure_ratio <= 0.0f)
        cfg->ae.low_light_min_exposure_ratio = 0.85f;
    if (cfg->ae.low_light_min_analog_gain <= 0.0f)
        cfg->ae.low_light_min_analog_gain = 4.0f;
    if (cfg->ae.low_light_max_mean_luma <= 0.0f)
        cfg->ae.low_light_max_mean_luma = 42.0f;
}

/**
 * @brief 填充网络自适应编码参数控制默认参数。
 * enabled 保持调用方配置值，便于独立测试亮度调帧率和 RTCP/队列反馈调编码参数。
 */
static void fill_default_network_encode_policy_config(IpCamNetworkEncodePolicyConfig *cfg,
                                                  const IpCamLightFpsPolicyConfig *light_fps)
{
    if (!cfg || !light_fps)
        return;

    /* TODO:下面的这些值都是怎么确定的呢？ */
    cfg->enabled = cfg->enabled ? 1 : 0;
#if 0
    if (cfg->pacing_enabled <= 0)
        cfg->pacing_enabled = 1;
#endif
    cfg->pacing_enabled = 0;
    if (cfg->pacing_update_interval_ms <= 0)
        cfg->pacing_update_interval_ms = 1000;
    if (cfg->pacing_update_change_percent <= 0)
        cfg->pacing_update_change_percent = 15;
    if (cfg->network_downgrade_confirm_count <= 0)
        cfg->network_downgrade_confirm_count = 2;
    if (cfg->network_upgrade_confirm_count <= 0)
        cfg->network_upgrade_confirm_count = 5;
    if (cfg->base_fps <= 0)
        cfg->base_fps = light_fps->targets.normal_fps > 0 ? light_fps->targets.normal_fps : DEFAULT_ENCODE_FPS;
    if (cfg->min_bitrate <= 0)
        cfg->min_bitrate = DEFAULT_ADAPTIVE_MIN_BITRATE;
    if (cfg->max_bitrate <= 0)
        cfg->max_bitrate = DEFAULT_ADAPTIVE_MAX_BITRATE;
    if (cfg->network.detector.normal.min_fraction_lost == 0)
        cfg->network.detector.normal.min_fraction_lost = 3;
    if (cfg->network.detector.normal.min_rtt_ms == 0)
        cfg->network.detector.normal.min_rtt_ms = 81;
    if (cfg->network.detector.normal.min_jitter_ms == 0)
        cfg->network.detector.normal.min_jitter_ms = 20;
    if (cfg->network.detector.normal.min_queue_depth <= 0)
        cfg->network.detector.normal.min_queue_depth = 4;
    if (cfg->network.detector.bad.min_fraction_lost == 0)
        cfg->network.detector.bad.min_fraction_lost = 9;
    if (cfg->network.detector.bad.min_rtt_ms == 0)
        cfg->network.detector.bad.min_rtt_ms = 151;
    if (cfg->network.detector.bad.min_jitter_ms == 0)
        cfg->network.detector.bad.min_jitter_ms = 80;
    if (cfg->network.detector.bad.min_queue_depth <= 0)
        cfg->network.detector.bad.min_queue_depth = 8;
    if (cfg->network.detector.very_bad.min_fraction_lost == 0)
        cfg->network.detector.very_bad.min_fraction_lost = 21;
    if (cfg->network.detector.very_bad.min_rtt_ms == 0)
        cfg->network.detector.very_bad.min_rtt_ms = 301;
    if (cfg->network.detector.very_bad.min_jitter_ms == 0)
        cfg->network.detector.very_bad.min_jitter_ms = 150;
    if (cfg->network.detector.very_bad.min_queue_depth <= 0)
        cfg->network.detector.very_bad.min_queue_depth = 16;
    if (cfg->network.action.good.max_fps <= 0)
        cfg->network.action.good.max_fps = light_fps->targets.bright_fps;
    if (cfg->network.action.good.bitrate_percent <= 0)
        cfg->network.action.good.bitrate_percent = 100; /* GOOD网络状况下的 bitrate 百分比 */
    if (cfg->network.action.good.pacing_percent <= 0)
        cfg->network.action.good.pacing_percent = 200; /* GOOD网络状况下的 pacing 百分比 */
    if (cfg->network.action.good.min_pacing_rate_bps <= 0)
        cfg->network.action.good.min_pacing_rate_bps = 4 * 1024 * 1024;
    if (cfg->network.action.good.keyframe_interval_ms <= 0)
        cfg->network.action.good.keyframe_interval_ms = 2000;
    if (cfg->network.action.normal.max_fps <= 0)
        cfg->network.action.normal.max_fps = light_fps->targets.normal_fps;
    if (cfg->network.action.normal.bitrate_percent <= 0)
        cfg->network.action.normal.bitrate_percent = 85;
    if (cfg->network.action.normal.pacing_percent <= 0)
        cfg->network.action.normal.pacing_percent = 180;
    if (cfg->network.action.normal.min_pacing_rate_bps <= 0)
        cfg->network.action.normal.min_pacing_rate_bps = 4 * 1024 * 1024;
    if (cfg->network.action.normal.keyframe_interval_ms <= 0)
        cfg->network.action.normal.keyframe_interval_ms = cfg->network.action.good.keyframe_interval_ms;
    if (cfg->network.action.bad.max_fps <= 0)
        cfg->network.action.bad.max_fps = 20;
    if (cfg->network.action.bad.bitrate_percent <= 0)
        cfg->network.action.bad.bitrate_percent = 65;
    if (cfg->network.action.bad.pacing_percent <= 0)
        cfg->network.action.bad.pacing_percent = 160;
    if (cfg->network.action.bad.min_pacing_rate_bps <= 0)
        cfg->network.action.bad.min_pacing_rate_bps = 3 * 1024 * 1024;
    if (cfg->network.action.bad.keyframe_interval_ms <= 0)
        cfg->network.action.bad.keyframe_interval_ms = 1500;
    if (cfg->network.action.very_bad.max_fps <= 0)
        cfg->network.action.very_bad.max_fps = light_fps->targets.low_light_fps;
    if (cfg->network.action.very_bad.bitrate_percent <= 0)
        cfg->network.action.very_bad.bitrate_percent = 45;
    if (cfg->network.action.very_bad.pacing_percent <= 0)
        cfg->network.action.very_bad.pacing_percent = 150;
    if (cfg->network.action.very_bad.min_pacing_rate_bps <= 0)
        cfg->network.action.very_bad.min_pacing_rate_bps = 2 * 1024 * 1024;
    if (cfg->network.action.very_bad.keyframe_interval_ms <= 0)
        cfg->network.action.very_bad.keyframe_interval_ms = 1000;
}

/**
 * @description: 归一化一个视频采集源配置。
 */
static void fill_default_capture_source(CaptureSourceConfig *dst,
                                        const CaptureSourceConfig *src,
                                        int source_idx)
{
    CaptureSourceConfig src_copy = {0};
    int has_src = 0;

    if (src)
    {
        src_copy = *src;
        has_src = 1;
    }

    memset(dst, 0, sizeof(*dst));
    if (has_src)
        *dst = src_copy;

    dst->enabled = dst->enabled ? 1 : 0;
    dst->name = safe_str(dst->name, (source_idx == 0) ? "main_path" : "self_path");
    dst->device_path = safe_str(dst->device_path, (source_idx == 0) ? "/dev/video0" : "/dev/video1");
    if (dst->width <= 0)
        dst->width = (source_idx == 0) ? CAPTURE_WIDTH : 1280;
    if (dst->height <= 0)
        dst->height = (source_idx == 0) ? CAPTURE_HEIGHT : 720;
    if (dst->width & 1)
        dst->width -= 1;
    if (dst->height & 1)
        dst->height -= 1;
    if (dst->pixelformat == 0)
        dst->pixelformat = CAPTURE_FORMAT;
    if (dst->buffer_count <= 0)
        dst->buffer_count = V4L2_CAPTURE_BUFFER_COUNT;
    if (dst->buffer_count > V4L2_CAPTURE_BUFFER_COUNT)
        dst->buffer_count = V4L2_CAPTURE_BUFFER_COUNT;
}

/**
 * @description: 归一化一个码流配置及其协议输出子配置。
 */
static void fill_default_stream(IpCamStreamConfig *dst,
                                const IpCamStreamConfig *src,
                                int stream_idx)
{
    int default_width = (stream_idx == 0) ? CAPTURE_WIDTH : (CAPTURE_WIDTH / 2);
    int default_height = (stream_idx == 0) ? CAPTURE_HEIGHT : (CAPTURE_HEIGHT / 2);
    IpCamStreamConfig src_copy = {0};
    int has_src = 0;

    if (src)
    {
        src_copy = *src;
        has_src = 1;
    }

    memset(dst, 0, sizeof(*dst));
    if (has_src)
        *dst = src_copy;

    dst->enabled = dst->enabled ? 1 : 0;
    dst->name = safe_str(dst->name, (stream_idx == 0) ? "main" : "sub");
    if (!has_src || dst->source_index < 0 || dst->source_index >= IPCAM_MAX_CAPTURE_SOURCES)
        dst->source_index = stream_idx;
    if (dst->width <= 0)
        dst->width = default_width;
    if (dst->height <= 0)
        dst->height = default_height;
    if (dst->width & 1)
        dst->width -= 1;
    if (dst->height & 1)
        dst->height -= 1;
    if (dst->fps <= 0)
        dst->fps = DEFAULT_ENCODE_FPS;
    if (dst->bitrate <= 0)
        dst->bitrate = (stream_idx == 0) ? DEFAULT_ENCODE_BITRATE : (DEFAULT_ENCODE_BITRATE / 2);
    if (dst->gop <= 0)
        dst->gop = DEFAULT_ENCODE_GOP;
    if (!has_src || dst->rc_mode < 0 || dst->rc_mode >= MPP_ENC_RC_MODE_BUTT)
        dst->rc_mode = DEFAULT_RC_MODE;
    if (dst->h264_profile <= 0)
        dst->h264_profile = DEFAULT_H264_PROFILE;
    if (dst->h264_level <= 0)
        dst->h264_level = DEFAULT_H264_LEVEL;
    dst->h264_cabac_en = dst->h264_cabac_en ? 1 : 0;

    dst->rtsp.name = safe_str(dst->rtsp.name, (stream_idx == 0) ? "rtsp-main" : "rtsp-sub");
    dst->rtsp.session_name = safe_str(dst->rtsp.session_name, (stream_idx == 0) ? "live_main" : "live_sub");
    dst->rtsp.server_ip = safe_str(dst->rtsp.server_ip, "0.0.0.0");
    if (dst->rtsp.server_port <= 0)
        dst->rtsp.server_port = 8554;
    dst->rtsp.user = safe_str(dst->rtsp.user, "admin");
    dst->rtsp.password = safe_str(dst->rtsp.password, "123456");
    if (dst->rtsp.queue_capacity <= 0)
        dst->rtsp.queue_capacity = 32;
    dst->rtmp.name = safe_str(dst->rtmp.name, (stream_idx == 0) ? "rtmp-main" : "rtmp-sub");
    dst->rtmp.video_codec_name = safe_str(dst->rtmp.video_codec_name, "H264");
    dst->rtmp.encoder_name = safe_str(dst->rtmp.encoder_name, "RK-IPC");
    if (dst->rtmp.queue_capacity <= 0)
        dst->rtmp.queue_capacity = 64;
    if (dst->rtmp.reconnect_interval_ms <= 0)
        dst->rtmp.reconnect_interval_ms = 1000;
    if (dst->rtmp.connect_timeout_ms <= 0)
        dst->rtmp.connect_timeout_ms = 3000;
    if (dst->rtmp.video_width <= 0)
        dst->rtmp.video_width = dst->width;
    if (dst->rtmp.video_height <= 0)
        dst->rtmp.video_height = dst->height;
    if (dst->rtmp.video_fps <= 0)
        dst->rtmp.video_fps = dst->fps;
    if (dst->rtmp.video_bitrate <= 0)
        dst->rtmp.video_bitrate = dst->bitrate;

    dst->gb28181.name = safe_str(dst->gb28181.name, (stream_idx == 0) ? "gb28181-main" : "gb28181-sub");
    dst->gb28181.server_ip = safe_str(dst->gb28181.server_ip, "192.168.1.1");
    if (dst->gb28181.server_port <= 0)
        dst->gb28181.server_port = 5060;
    dst->gb28181.server_domain = safe_str(dst->gb28181.server_domain, "3402000000");
    dst->gb28181.server_id = safe_str(dst->gb28181.server_id, "34020000002000000001");
    dst->gb28181.device_id = safe_str(dst->gb28181.device_id, "34020000001320000001");
    dst->gb28181.device_domain = safe_str(dst->gb28181.device_domain, dst->gb28181.server_domain);
    dst->gb28181.device_password = safe_str(dst->gb28181.device_password, "12345678");
    dst->gb28181.bind_ip = safe_str(dst->gb28181.bind_ip, "0.0.0.0");
    if (dst->gb28181.local_sip_port <= 0)
        dst->gb28181.local_sip_port = 5060;
    dst->gb28181.sip_contact_ip = safe_str(dst->gb28181.sip_contact_ip, "127.0.0.1");
    dst->gb28181.media_ip = safe_str(dst->gb28181.media_ip, dst->gb28181.sip_contact_ip);
    if (dst->gb28181.media_port <= 0)
        dst->gb28181.media_port = 30000;
    if (dst->gb28181.register_expires <= 0)
        dst->gb28181.register_expires = 3600;
    if (dst->gb28181.keepalive_interval_sec <= 0)
        dst->gb28181.keepalive_interval_sec = 60;
    if (dst->gb28181.register_retry_interval_sec <= 0)
        dst->gb28181.register_retry_interval_sec = 5;
    dst->gb28181.device_name = safe_str(dst->gb28181.device_name, "RK3568 Camera");
    dst->gb28181.manufacturer = safe_str(dst->gb28181.manufacturer, "Topeet");
    dst->gb28181.model = safe_str(dst->gb28181.model, "RK-IPC");
    dst->gb28181.firmware = safe_str(dst->gb28181.firmware, "1.0.0");
    dst->gb28181.channel_id = safe_str(dst->gb28181.channel_id, dst->gb28181.device_id);
    dst->gb28181.user_agent = safe_str(dst->gb28181.user_agent, "RK-IPC-GB28181/1.0");
    if (dst->gb28181.queue_capacity <= 0)
        dst->gb28181.queue_capacity = 64;

    /* 名称已随输入快照复制；仅补空值，禁止源/目标重叠的 snprintf 自拷贝。 */
    if (dst->webrtc.name[0] == '\0')
        snprintf(dst->webrtc.name, sizeof(dst->webrtc.name), "%s", (stream_idx == 0) ? "webrtc-main" : "webrtc-sub");
    if (dst->webrtc.queue_capacity <= 0)
        dst->webrtc.queue_capacity = 32;
    if (dst->webrtc.media.video_fps <= 0)
        dst->webrtc.media.video_fps = dst->fps;
    /* 运行时句柄由网关创建，不能沿用外部传入的非拥有指针。 */
    dst->webrtc.runtime = NULL;
    dst->rtsp_audio.encoder_group = safe_str(dst->rtsp_audio.encoder_group, "");
    dst->rtmp_audio.encoder_group = safe_str(dst->rtmp_audio.encoder_group, "");
    dst->gb28181_audio.encoder_group = safe_str(dst->gb28181_audio.encoder_group, "");
    dst->webrtc_audio.encoder_group = safe_str(dst->webrtc_audio.encoder_group, "");
}

/**
 * @description: 归一化 ipcam 顶层配置和外部声明的码流配置。
 */
/** @brief 校验启用的录像配置，并把码流和 AAC 组名解析成配置索引。 */
static MediaResult resolve_record_config(IpCamConfig *cfg)
{
    IpCamRecordConfig *rec = &cfg->system.record;
    int i;

    rec->stream_index = -1;
    rec->audio_group_index = -1;
    if (!rec->enabled)
        return MEDIA_OK;
    if (!rec->directory || rec->directory[0] != '/' || !rec->stream || !rec->stream[0] ||
        rec->segment_seconds < 1 || rec->segment_seconds > 3600 ||
        rec->segment_max_bytes > INT64_MAX ||
        rec->max_total_mb < 0 || rec->min_free_mb < 0 ||
        rec->queue_max_bytes < 524288 || rec->queue_max_bytes > 67108864 ||
        rec->retry_interval_ms < 1000 || rec->retry_interval_ms > 60000)
    {
        LOG_ERROR("ipcam config invalid: record directory, stream or numeric limits");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (rec->mount_point && rec->mount_point[0])
    {
        size_t length = strlen(rec->mount_point);
        if (rec->mount_point[0] != '/' || rec->mount_point[length - 1] == '/' ||
            strncmp(rec->directory, rec->mount_point, length) != 0 ||
            rec->directory[length] != '/')
        {
            LOG_ERROR("ipcam config invalid: record.directory must be under record.mount_point");
            return MEDIA_ERR_INVALID_CONFIG;
        }
    }
    if (rec->stream[strspn(rec->stream, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")])
        return MEDIA_ERR_INVALID_CONFIG;
    for (i = 0; i < cfg->video.stream_count; ++i)
    {
        if (cfg->video.streams[i].enabled && cfg->video.streams[i].name &&
            strcmp(rec->stream, cfg->video.streams[i].name) == 0)
            rec->stream_index = i;
    }
    if (rec->stream_index < 0)
    {
        LOG_ERROR("ipcam config invalid: record.stream is not an enabled stream");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (!rec->audio_encoder_group || !rec->audio_encoder_group[0])
        return MEDIA_OK;
    if (cfg->audio.source.enabled)
    {
        for (i = 0; i < cfg->audio.source.encoder_group_count; ++i)
        {
            const IpCamAudioEncoderGroupConfig *group = &cfg->audio.source.encoder_groups[i];
            if (strcmp(rec->audio_encoder_group, group->name) == 0 &&
                group->encoder.codec == MEDIA_CODEC_AAC && group->encoder.sample_rate == 48000 &&
                group->encoder.channels == 1 &&
                group->encoder.aac.object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_LC)
            {
                rec->audio_group_index = i;
                return MEDIA_OK;
            }
        }
    }
    LOG_ERROR("ipcam config invalid: record audio requires enabled 48 kHz mono AAC-LC");
    return MEDIA_ERR_INVALID_CONFIG;
}

static int validate_raw_capture_source_config(const CaptureSourceConfig *cfg, int source_idx)
{
    if (!cfg || !cfg->enabled)
        return 0;

    if (require_non_empty_string("capture_sources[].name", cfg->name) != 0 ||
        require_non_empty_string("capture_sources[].device_path", cfg->device_path) != 0 ||
        require_even_positive_int("capture_sources[].width", cfg->width) != 0 ||
        require_even_positive_int("capture_sources[].height", cfg->height) != 0 ||
        require_positive_int("capture_sources[].buffer_count", cfg->buffer_count) != 0)
    {
        LOG_ERROR("ipcam config invalid: capture source index=%d", source_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->pixelformat == 0)
    {
        LOG_ERROR("ipcam config invalid: capture_sources[].pixelformat is 0 source=%d", source_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->buffer_count > V4L2_CAPTURE_BUFFER_COUNT)
    {
        LOG_ERROR("ipcam config invalid: capture_sources[].buffer_count=%d exceeds max=%d source=%d",
                  cfg->buffer_count,
                  V4L2_CAPTURE_BUFFER_COUNT,
                  source_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return 0;
}

static int validate_raw_rtsp_config(const MediaOutputRtspConfig *cfg, int stream_idx)
{
    if (require_non_empty_string("streams[].rtsp.name", cfg->name) != 0 ||
        require_non_empty_string("streams[].rtsp.session_name", cfg->session_name) != 0 ||
        require_non_empty_string("streams[].rtsp.server_ip", cfg->server_ip) != 0 ||
        require_positive_int("streams[].rtsp.server_port", cfg->server_port) != 0 ||
        require_positive_int("streams[].rtsp.queue_capacity", cfg->queue_capacity) != 0)
    {
        LOG_ERROR("ipcam config invalid: RTSP stream=%d", stream_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->auth_enable &&
        (require_non_empty_string("streams[].rtsp.user", cfg->user) != 0 ||
         require_non_empty_string("streams[].rtsp.password", cfg->password) != 0))
    {
        LOG_ERROR("ipcam config invalid: RTSP auth stream=%d", stream_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return 0;
}

static int validate_raw_rtmp_config(const MediaOutputRtmpConfig *cfg, int stream_idx)
{
    if (require_non_empty_string("streams[].rtmp.name", cfg->name) != 0 ||
        require_non_empty_string("streams[].rtmp.publish_url", cfg->publish_url) != 0 ||
        require_positive_int("streams[].rtmp.queue_capacity", cfg->queue_capacity) != 0 ||
        require_positive_int("streams[].rtmp.reconnect_interval_ms", cfg->reconnect_interval_ms) != 0 ||
        require_positive_int("streams[].rtmp.connect_timeout_ms", cfg->connect_timeout_ms) != 0 ||
        require_positive_int("streams[].rtmp.video_width", cfg->video_width) != 0 ||
        require_positive_int("streams[].rtmp.video_height", cfg->video_height) != 0 ||
        require_positive_int("streams[].rtmp.video_fps", cfg->video_fps) != 0 ||
        require_positive_int("streams[].rtmp.video_bitrate", cfg->video_bitrate) != 0 ||
        require_non_empty_string("streams[].rtmp.video_codec_name", cfg->video_codec_name) != 0 ||
        require_non_empty_string("streams[].rtmp.encoder_name", cfg->encoder_name) != 0)
    {
        LOG_ERROR("ipcam config invalid: RTMP stream=%d", stream_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return 0;
}

static int validate_raw_gb28181_config(const MediaOutputGb28181Config *cfg, int stream_idx)
{
    if (require_non_empty_string("streams[].gb28181.name", cfg->name) != 0 ||
        require_non_empty_string("streams[].gb28181.server_ip", cfg->server_ip) != 0 ||
        require_positive_int("streams[].gb28181.server_port", cfg->server_port) != 0 ||
        require_non_empty_string("streams[].gb28181.server_domain", cfg->server_domain) != 0 ||
        require_non_empty_string("streams[].gb28181.server_id", cfg->server_id) != 0 ||
        require_non_empty_string("streams[].gb28181.device_id", cfg->device_id) != 0 ||
        require_non_empty_string("streams[].gb28181.device_domain", cfg->device_domain) != 0 ||
        require_non_empty_string("streams[].gb28181.device_password", cfg->device_password) != 0 ||
        require_non_empty_string("streams[].gb28181.bind_ip", cfg->bind_ip) != 0 ||
        require_positive_int("streams[].gb28181.local_sip_port", cfg->local_sip_port) != 0 ||
        require_non_empty_string("streams[].gb28181.sip_contact_ip", cfg->sip_contact_ip) != 0 ||
        require_non_empty_string("streams[].gb28181.media_ip", cfg->media_ip) != 0 ||
        require_positive_int("streams[].gb28181.media_port", cfg->media_port) != 0 ||
        require_positive_int("streams[].gb28181.register_expires", cfg->register_expires) != 0 ||
        require_positive_int("streams[].gb28181.keepalive_interval_sec", cfg->keepalive_interval_sec) != 0 ||
        require_positive_int("streams[].gb28181.register_retry_interval_sec", cfg->register_retry_interval_sec) != 0 ||
        require_non_empty_string("streams[].gb28181.device_name", cfg->device_name) != 0 ||
        require_non_empty_string("streams[].gb28181.manufacturer", cfg->manufacturer) != 0 ||
        require_non_empty_string("streams[].gb28181.model", cfg->model) != 0 ||
        require_non_empty_string("streams[].gb28181.firmware", cfg->firmware) != 0 ||
        require_non_empty_string("streams[].gb28181.channel_id", cfg->channel_id) != 0 ||
        require_non_empty_string("streams[].gb28181.user_agent", cfg->user_agent) != 0 ||
        require_positive_int("streams[].gb28181.queue_capacity", cfg->queue_capacity) != 0)
    {
        LOG_ERROR("ipcam config invalid: GB28181 stream=%d", stream_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return 0;
}

/**
 * @description: 校验网关级 WebRTC 参数；云端凭据只在启用云端输出时要求。
 */
static int validate_webrtc_shared_config(const MediaOutputWebRtcSharedConfig *cfg)
{
    size_t url_length = 0;

    if (!cfg)
    {
        LOG_ERROR("ipcam config invalid: WebRTC shared config is NULL");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    url_length = strlen(cfg->cloud.url);
    if (cfg->cloud.device_id[0] == '\0' || cfg->cloud.token_file[0] == '\0' ||
        url_length < 7 ||
        (strncmp(cfg->cloud.url, "ws://", 5) != 0 &&
         strncmp(cfg->cloud.url, "wss://", 6) != 0) ||
        strcmp(cfg->cloud.url + url_length - 7, "/device") != 0)
    {
        LOG_ERROR("ipcam config invalid: cloud URL must end with /device and device ID/token file must be set");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if ((cfg->ice.stun.host[0] &&
         (cfg->ice.stun.port <= 0 || cfg->ice.stun.port > 65535)) ||
        (cfg->ice.turn.host[0] &&
         (cfg->ice.turn.port <= 0 || cfg->ice.turn.port > 65535 ||
          cfg->ice.turn.username[0] == '\0' ||
          cfg->ice.turn.password_file[0] == '\0')) ||
        (cfg->ice.relay_only && cfg->ice.turn.host[0] == '\0') ||
        (cfg->ice.relay_only != 0 && cfg->ice.relay_only != 1))
    {
        LOG_ERROR("ipcam config invalid: WebRTC shared ICE server settings");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return 0;
}

/**
 * @brief 校验 RK3568 NV12 输出可用的 HEVC Main 档位。
 * @details 表项来自 HEVC Annex A，使用 SPS general_level_idc、最大图像亮度样本数
 * 和每秒亮度样本数。先限制单帧大小，再计算每秒负载，避免非法配置溢出。
 * @param cfg 已通过尺寸和帧率正值检查的流配置。
 * @return 支持为 0，不支持为 -1；调用方记录流下标及配置值。
 */
static int validate_hevc_level(const IpCamStreamConfig *cfg)
{
    static const struct {
        int level_idc;
        uint32_t max_samples_per_frame;
        uint32_t max_samples_per_second;
    } levels[] = {
        {30, 36864, 552960}, {60, 122880, 3686400}, {63, 245760, 7372800},
        {90, 552960, 16588800}, {93, 983040, 33177600},
        {120, 2228224, 66846720}, {123, 2228224, 133693440}
    };
    if (cfg->h265_profile != 1)
        return -1;
    uint64_t samples = (uint64_t)cfg->width * cfg->height;
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i)
    {
        if (cfg->h265_level == levels[i].level_idc)
            return samples <= levels[i].max_samples_per_frame &&
                   samples * cfg->fps <= levels[i].max_samples_per_second ? 0 : -1;
    }
    return -1;
}

/**
 * @brief 校验启用码流的编码、输入路由和对外发布参数。
 * @param cfg 单路原始配置。
 * @param stream_idx 用于定位配置错误的码流下标。
 * @param capture_source_count 已定义的输入源总数。
 * @return 有效或未启用时为 0，配置非法时为 MEDIA_ERR_INVALID_CONFIG。
 */
static int validate_raw_stream_config(const IpCamStreamConfig *cfg,
                                      int stream_idx,
                                      int capture_source_count)
{
    if (!cfg || !cfg->enabled)
        return 0;

    if (require_non_empty_string("streams[].name", cfg->name) != 0 ||
        require_even_positive_int("streams[].width", cfg->width) != 0 ||
        require_even_positive_int("streams[].height", cfg->height) != 0 ||
        require_positive_int("streams[].fps", cfg->fps) != 0 ||
        require_positive_int("streams[].bitrate", cfg->bitrate) != 0 ||
        require_positive_int("streams[].gop", cfg->gop) != 0)
    {
        LOG_ERROR("ipcam config invalid: stream=%d", stream_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->codec == MEDIA_CODEC_H265)
    {
        if (validate_hevc_level(cfg) != 0)
        {
            LOG_ERROR("ipcam config invalid: stream=%d HEVC profile=%d level=%d size=%dx%d fps=%d",
                      stream_idx, cfg->h265_profile, cfg->h265_level, cfg->width, cfg->height, cfg->fps);
            return MEDIA_ERR_INVALID_CONFIG;
        }
    }
    else if (cfg->codec == MEDIA_CODEC_H264 || cfg->codec == MEDIA_CODEC_NONE)
    {
        if (require_positive_int("streams[].h264_profile", cfg->h264_profile) != 0 ||
            require_positive_int("streams[].h264_level", cfg->h264_level) != 0)
            return MEDIA_ERR_INVALID_CONFIG;
    }
    else
    {
        LOG_ERROR("ipcam config invalid: stream=%d codec=%d", stream_idx, cfg->codec);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->source_index < 0 || cfg->source_index >= capture_source_count)
    {
        LOG_ERROR("ipcam config invalid: streams[].source_index=%d out of range stream=%d capture_source_count=%d",
                  cfg->source_index,
                  stream_idx,
                  capture_source_count);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->rc_mode < 0 || cfg->rc_mode >= MPP_ENC_RC_MODE_BUTT)
    {
        LOG_ERROR("ipcam config invalid: streams[].rc_mode=%d stream=%d", cfg->rc_mode, stream_idx);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (cfg->enable_rtsp && validate_raw_rtsp_config(&cfg->rtsp, stream_idx) != 0)
        return MEDIA_ERR_INVALID_CONFIG;
    if (cfg->enable_rtmp && validate_raw_rtmp_config(&cfg->rtmp, stream_idx) != 0)
        return MEDIA_ERR_INVALID_CONFIG;
    if (cfg->enable_gb28181 && validate_raw_gb28181_config(&cfg->gb28181, stream_idx) != 0)
        return MEDIA_ERR_INVALID_CONFIG;
    return 0;
}

/**
 * @description: 校验协议输出引用的编码组名称，避免初始化硬件后才发现路由错误。
 */
static int validate_audio_output_binding(const AudioSourceConfig *audio,
                                         const char *group_name,
                                         const char *protocol,
                                         int stream_idx)
{
    int i = 0;

    if (!group_name || group_name[0] == '\0')
        return 0;
    if (!audio || !audio->enabled)
    {
        LOG_ERROR("ipcam config invalid: stream=%d protocol=%s binds audio group=%s while audio is disabled",
                  stream_idx,
                  protocol ? protocol : "unknown",
                  group_name);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    for (i = 0; i < audio->encoder_group_count; ++i)
    {
        if (strcmp(audio->encoder_groups[i].name, group_name) == 0)
            return 0;
    }
    LOG_ERROR("ipcam config invalid: stream=%d protocol=%s references unknown audio encoder group=%s",
              stream_idx,
              protocol ? protocol : "unknown",
              group_name);
    return MEDIA_ERR_INVALID_CONFIG;
}

/**
 * @description: 判断 Opus 每声道采样数是否对应 2.5/5/10/20/40/60ms 合法帧长。
 */
static int is_valid_opus_frame_samples(int sample_rate, int samples_per_channel)
{
    int64_t scaled_samples = 0;

    if (sample_rate <= 0 || samples_per_channel <= 0)
        return 0;
    scaled_samples = (int64_t)samples_per_channel * 400;
    return scaled_samples == sample_rate ||
           scaled_samples == (int64_t)sample_rate * 2 ||
           scaled_samples == (int64_t)sample_rate * 4 ||
           scaled_samples == (int64_t)sample_rate * 8 ||
           scaled_samples == (int64_t)sample_rate * 16 ||
           scaled_samples == (int64_t)sample_rate * 24;
}

/** @description: 判断 Opus application 是否为公共接口支持的有限选项。 */
static int is_valid_opus_application(AudioEncoderOpusApplication application)
{
    return application == AUDIO_ENCODER_OPUS_APPLICATION_VOIP ||
           application == AUDIO_ENCODER_OPUS_APPLICATION_AUDIO ||
           application == AUDIO_ENCODER_OPUS_APPLICATION_RESTRICTED_LOW_DELAY;
}

/**
 * @brief 准备供资源初始化使用的有效配置，确保派生的输出绑定不被缺省值填充覆盖。
 * @param[out] dst 接收有效配置；允许与 src 指向同一对象。
 * @param[in] src 原始配置；本函数不修改独立的原始对象。
 * @return MEDIA_OK 成功；非零表示参数或配置非法，错误原因写入日志。
 */
MediaResult ipcam_prepare_config(IpCamConfig *dst, const IpCamConfig *src)
{
    int i = 0;
    int j = 0;
    int source_idx = 0;
    int encoder_period_frames = 0;
    int rate_ratio = 0;
    int webrtc_enabled = 0;
    int source_stream_owner[IPCAM_MAX_CAPTURE_SOURCES] = {0};
    const IpCamAudioEncoderConfig *audio_encoder = NULL;
    IpCamConfig src_copy = {0};
    int has_src = 0;

    if (!dst || !src)
    {
        LOG_ERROR("ipcam_prepare_config failed: dst=%p src=%p", (void *)dst, (const void *)src);
        return MEDIA_ERR_INVALID_PARAM;
    }

    if (src)
    {
        src_copy = *src;
        has_src = 1;
    }
    memset(dst, 0, sizeof(*dst));
    if (has_src)
        *dst = src_copy;

    if (dst->system.runtime.stats_interval_sec <= 0)
        return config_error_int("runtime.stats_interval_sec", dst->system.runtime.stats_interval_sec, "must be > 0");
    if (dst->system.runtime.capture_retry_ms <= 0)
        return config_error_int("runtime.capture_retry_ms", dst->system.runtime.capture_retry_ms, "must be > 0");
    if (dst->system.runtime.max_consecutive_failures <= 0)
        return config_error_int("runtime.max_consecutive_failures", dst->system.runtime.max_consecutive_failures, "must be > 0");
    if (dst->system.bench.enabled)
    {
        if (dst->system.bench.sample_every <= 0)
            return config_error_int("bench.sample_every", dst->system.bench.sample_every, "must be > 0 when bench is enabled");
        if (dst->system.bench.print_interval_sec <= 0)
            return config_error_int("bench.print_interval_sec", dst->system.bench.print_interval_sec, "must be > 0 when bench is enabled");
    }
    if (dst->input.capture_source_count < 0 || dst->input.capture_source_count > IPCAM_MAX_CAPTURE_SOURCES)
        return config_error_int("capture_source_count", dst->input.capture_source_count, "must be between 0 and IPCAM_MAX_CAPTURE_SOURCES");
    if (dst->video.stream_count < 0 || dst->video.stream_count > IPCAM_MAX_STREAMS)
        return config_error_int("stream_count", dst->video.stream_count, "must be between 0 and IPCAM_MAX_STREAMS");
    if (dst->video.stream_count > 0 && dst->input.capture_source_count <= 0)
        return config_error_int("capture_source_count", dst->input.capture_source_count, "must be > 0 when streams are configured");
    if (ipcam_resolve_webrtc_video_binding(dst) != 0)
    {
        LOG_ERROR("ipcam config invalid: resolve WebRTC video quality profile");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    for (i = 0; i < IPCAM_MAX_CAPTURE_SOURCES; ++i)
        source_stream_owner[i] = -1;
    for (i = 0; i < dst->video.stream_count; ++i)
    {
        if (validate_raw_stream_config(&dst->video.streams[i], i, dst->input.capture_source_count) != 0)
            return MEDIA_ERR_INVALID_CONFIG;
        if (dst->video.streams[i].enabled)
        {
            if (dst->video.streams[i].enable_webrtc)
            {
                webrtc_enabled = 1;
                /* 云端以 stream_id 路由会话，同一设备内不能出现重复登记。 */
                for (j = 0; j < i; ++j)
                {
                    if (dst->video.streams[j].enabled &&
                        dst->video.streams[j].enable_webrtc &&
                        strcmp(dst->video.streams[i].webrtc.signaling.stream_id,
                               dst->video.streams[j].webrtc.signaling.stream_id) == 0)
                    {
                        LOG_ERROR("ipcam config invalid: cloud stream_id=%s duplicated by streams %d and %d",
                                  dst->video.streams[i].webrtc.signaling.stream_id, j, i);
                        return MEDIA_ERR_INVALID_CONFIG;
                    }
                }
            }
            source_idx = dst->video.streams[i].source_index;
            /* 直接消费模式要求一个帧源只有一个消费者，避免多个编码线程竞争 latest-frame。 */
            if (source_stream_owner[source_idx] >= 0)
            {
                LOG_ERROR("ipcam config invalid: streams %d and %d share source_index=%d; direct video source consumption requires one enabled stream per source",
                          source_stream_owner[source_idx],
                          i,
                          source_idx);
                return MEDIA_ERR_INVALID_CONFIG;
            }
            source_stream_owner[source_idx] = i;
            dst->input.capture_sources[source_idx].enabled = 1;
        }
    }
    if (webrtc_enabled && validate_webrtc_shared_config(&dst->output.webrtc_shared) != 0)
    {
        LOG_ERROR("ipcam config invalid: shared WebRTC settings");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    for (i = 0; i < dst->input.capture_source_count; ++i)
    {
        if (validate_raw_capture_source_config(&dst->input.capture_sources[i], i) != 0)
            return MEDIA_ERR_INVALID_CONFIG;
    }
    if (dst->input.isp.enabled)
    {
        if (require_non_empty_string("isp.video_device", dst->input.isp.video_device) != 0 ||
            require_non_empty_string("isp.iq_dir", dst->input.isp.iq_dir) != 0 ||
            require_positive_int("isp.width", dst->input.isp.width) != 0 ||
            require_positive_int("isp.height", dst->input.isp.height) != 0 ||
            require_positive_int("isp.meta_timeout_ms", dst->input.isp.meta_timeout_ms) != 0 ||
            require_positive_int("isp.max_error_count", dst->input.isp.max_error_count) != 0)
            return MEDIA_ERR_INVALID_CONFIG;
        if (dst->input.isp.working_mode < 0)
            return config_error_int("isp.working_mode", dst->input.isp.working_mode, "must be >= 0");
    }
    if (dst->input.isp.low_light.enabled)
    {
        if (dst->input.isp.low_light.enter_lux <= 0.0f ||
            dst->input.isp.low_light.exit_lux <= dst->input.isp.low_light.enter_lux ||
            dst->input.isp.low_light.enter_mean_luma <= 0.0f ||
            dst->input.isp.low_light.exit_mean_luma <= dst->input.isp.low_light.enter_mean_luma)
        {
            LOG_ERROR("ipcam config invalid: isp.low_light thresholds are invalid");
            return MEDIA_ERR_INVALID_CONFIG;
        }
        if (dst->input.isp.low_light.min_switch_interval_ms <= 0)
            return config_error_int("isp.low_light.min_switch_interval_ms", dst->input.isp.low_light.min_switch_interval_ms, "must be > 0");
        if (dst->input.isp.low_light.bitrate_boost_percent < 0)
            return config_error_int("isp.low_light.bitrate_boost_percent", dst->input.isp.low_light.bitrate_boost_percent, "must be >= 0");
        if (dst->input.isp.low_light.qp_delta < -20 || dst->input.isp.low_light.qp_delta > 20)
            return config_error_int("isp.low_light.qp_delta", dst->input.isp.low_light.qp_delta, "must be between -20 and 20");
        if (dst->input.isp.low_light.nr_strength < -1 ||
            dst->input.isp.low_light.sharpness < -1 ||
            dst->input.isp.low_light.normal_nr_strength < -1 ||
            dst->input.isp.low_light.normal_sharpness < -1)
        {
            LOG_ERROR("ipcam config invalid: isp.low_light image control values must be >= -1");
            return MEDIA_ERR_INVALID_CONFIG;
        }
    }
    if (dst->audio.source.enabled)
    {
        if (require_non_empty_string("audio.device_name", dst->audio.source.capture.device_name) != 0 ||
            require_positive_int("audio.sample_rate", dst->audio.source.capture.sample_rate) != 0 ||
            require_positive_int("audio.capture.channels", dst->audio.source.capture.channels) != 0 ||
            require_positive_int("audio.period_frames", dst->audio.source.capture.period_frames) != 0 ||
            require_positive_int("audio.buffer_periods", dst->audio.source.capture.buffer_periods) != 0 ||
            require_positive_int("audio.source_slots", dst->audio.source.runtime.source_slots) != 0 ||
            require_positive_int("audio.retry_ms", dst->audio.source.runtime.retry_ms) != 0 ||
            require_positive_int("audio.max_consecutive_failures", dst->audio.source.runtime.max_consecutive_failures) != 0)
            return MEDIA_ERR_INVALID_CONFIG;
        if (dst->audio.source.capture.format != AUDIO_SAMPLE_FORMAT_S16LE)
            return config_error_int("audio.format", dst->audio.source.capture.format, "is unsupported");
        if (dst->audio.source.capture.channels != 1 && dst->audio.source.capture.channels != 2)
            return config_error_int("audio.capture.channels", dst->audio.source.capture.channels, "must be 1 or 2");
        if (dst->audio.source.capture.mixer.enabled != 0 &&
            dst->audio.source.capture.mixer.enabled != 1)
            return config_error_int("audio.capture.mixer.enabled",
                                    dst->audio.source.capture.mixer.enabled,
                                    "must be 0 or 1");
        if (dst->audio.source.capture.mixer.enabled &&
            (require_non_empty_string("audio.capture.mixer.card",
                                      dst->audio.source.capture.mixer.card_name) != 0 ||
             require_non_empty_string("audio.capture.mixer.capture_path_control",
                                      dst->audio.source.capture.mixer.control_name) != 0 ||
             require_non_empty_string("audio.capture.mixer.capture_path_value",
                                      dst->audio.source.capture.mixer.value_name) != 0))
            return MEDIA_ERR_INVALID_CONFIG;
        if (dst->audio.source.encoder_group_count <= 0 ||
            dst->audio.source.encoder_group_count > IPCAM_MAX_AUDIO_ENCODER_GROUPS)
            return config_error_int("audio.encoder_group_count", dst->audio.source.encoder_group_count, "must be between 1 and IPCAM_MAX_AUDIO_ENCODER_GROUPS");

        /* 每个具名配置独立校验，输出绑定后才能安全选择任意一个编码组。 */
        for (i = 0; i < dst->audio.source.encoder_group_count; ++i)
        {
            audio_encoder = &dst->audio.source.encoder_groups[i].encoder;
            if (dst->audio.source.encoder_groups[i].name[0] == '\0')
            {
                LOG_ERROR("ipcam config invalid: audio encoder group index=%d has empty name", i);
                return MEDIA_ERR_INVALID_CONFIG;
            }
            for (j = 0; j < i; ++j)
            {
                if (strcmp(dst->audio.source.encoder_groups[j].name,
                           dst->audio.source.encoder_groups[i].name) == 0)
                {
                    LOG_ERROR("ipcam config invalid: duplicate audio encoder group name=%s",
                              dst->audio.source.encoder_groups[i].name);
                    return MEDIA_ERR_INVALID_CONFIG;
                }
            }
            if (audio_encoder->codec != MEDIA_CODEC_G711A && audio_encoder->codec != MEDIA_CODEC_G711U &&
                audio_encoder->codec != MEDIA_CODEC_AAC && audio_encoder->codec != MEDIA_CODEC_OPUS)
                return config_error_int("audio.encoder_groups[].codec", audio_encoder->codec, "is unsupported");
            if (require_positive_int("audio.encoder_groups[].sample_rate", audio_encoder->sample_rate) != 0)
                return MEDIA_ERR_INVALID_CONFIG;
            if (dst->audio.source.capture.sample_rate < audio_encoder->sample_rate ||
                dst->audio.source.capture.sample_rate % audio_encoder->sample_rate != 0)
            {
                LOG_ERROR("ipcam config invalid: group=%s unsupported rate conversion capture=%d encoder=%d; only integer downsampling is supported",
                          dst->audio.source.encoder_groups[i].name,
                          dst->audio.source.capture.sample_rate,
                          audio_encoder->sample_rate);
                return MEDIA_ERR_INVALID_CONFIG;
            }
            rate_ratio = dst->audio.source.capture.sample_rate / audio_encoder->sample_rate;
            if (rate_ratio <= 0 || dst->audio.source.capture.period_frames % rate_ratio != 0)
            {
                LOG_ERROR("ipcam config invalid: group=%s period_frames=%d is not aligned to rate ratio=%d",
                          dst->audio.source.encoder_groups[i].name,
                          dst->audio.source.capture.period_frames,
                          rate_ratio);
                return MEDIA_ERR_INVALID_CONFIG;
            }
            encoder_period_frames = dst->audio.source.capture.period_frames / rate_ratio;
            if (audio_encoder->channels != 1 && audio_encoder->channels != 2)
                return config_error_int("audio.encoder_groups[].channels", audio_encoder->channels, "must be 1 or 2");
            if (audio_encoder->channels != dst->audio.source.capture.channels &&
                !(dst->audio.source.capture.channels == 2 && audio_encoder->channels == 1))
            {
                LOG_ERROR("ipcam config invalid: group=%s unsupported channel conversion capture=%d encoder=%d",
                          dst->audio.source.encoder_groups[i].name,
                          dst->audio.source.capture.channels,
                          audio_encoder->channels);
                return MEDIA_ERR_INVALID_CONFIG;
            }
            if (audio_encoder->channels == 1 &&
                (audio_encoder->input_channel < 0 || audio_encoder->input_channel >= dst->audio.source.capture.channels))
                return config_error_int("audio.encoder_groups[].input_channel", audio_encoder->input_channel, "must reference a capture channel");
            if ((audio_encoder->codec == MEDIA_CODEC_G711A || audio_encoder->codec == MEDIA_CODEC_G711U) && audio_encoder->channels != 1)
                return config_error_int("audio.encoder_groups[].channels", audio_encoder->channels, "must be 1 for G711");
            if ((audio_encoder->codec == MEDIA_CODEC_G711A || audio_encoder->codec == MEDIA_CODEC_G711U) &&
                audio_encoder->sample_rate != 8000)
                return config_error_int("audio.encoder_groups[].sample_rate", audio_encoder->sample_rate, "must be 8000 for G711");
            if (audio_encoder->codec == MEDIA_CODEC_AAC &&
                (require_positive_int("audio.encoder_groups[].aac_bitrate", audio_encoder->aac.bitrate) != 0 ||
                 require_positive_int("audio.encoder_groups[].aac_object_type",
                                      audio_encoder->aac.object_type) != 0))
                return MEDIA_ERR_INVALID_CONFIG;
            if (audio_encoder->codec == MEDIA_CODEC_OPUS)
            {
                if (audio_encoder->sample_rate != 8000 && audio_encoder->sample_rate != 12000 &&
                    audio_encoder->sample_rate != 16000 && audio_encoder->sample_rate != 24000 &&
                    audio_encoder->sample_rate != 48000)
                    return config_error_int("audio.encoder_groups[].sample_rate", audio_encoder->sample_rate, "must be an Opus-supported rate");
                if (!is_valid_opus_frame_samples(audio_encoder->sample_rate, encoder_period_frames))
                    return config_error_int("audio.period_frames", dst->audio.source.capture.period_frames, "does not produce a valid Opus frame duration");
                if (require_positive_int("audio.encoder_groups[].opus_bitrate", audio_encoder->opus.bitrate) != 0)
                    return MEDIA_ERR_INVALID_CONFIG;
                if (audio_encoder->opus.complexity < 0 || audio_encoder->opus.complexity > 10)
                    return config_error_int("audio.encoder_groups[].opus_complexity", audio_encoder->opus.complexity, "must be between 0 and 10");
                if (audio_encoder->opus.packet_loss_percent < 0 || audio_encoder->opus.packet_loss_percent > 100)
                    return config_error_int("audio.encoder_groups[].opus_packet_loss_percent", audio_encoder->opus.packet_loss_percent, "must be between 0 and 100");
                if (!is_valid_opus_application(audio_encoder->opus.application))
                    return config_error_int("audio.encoder_groups[].opus_application",
                                            audio_encoder->opus.application,
                                            "must be 1 (VOIP), 2 (AUDIO), or 3 (RESTRICTED_LOW_DELAY)");
            }
        }
    }
    for (i = 0; i < dst->video.stream_count; ++i)
    {
        if (!dst->video.streams[i].enabled)
            continue;
        if ((dst->video.streams[i].enable_rtsp &&
             validate_audio_output_binding(&dst->audio.source, dst->video.streams[i].rtsp_audio.encoder_group, "rtsp", i) != 0) ||
            (dst->video.streams[i].enable_rtmp &&
             validate_audio_output_binding(&dst->audio.source, dst->video.streams[i].rtmp_audio.encoder_group, "rtmp", i) != 0) ||
            (dst->video.streams[i].enable_gb28181 &&
             validate_audio_output_binding(&dst->audio.source, dst->video.streams[i].gb28181_audio.encoder_group, "gb28181", i) != 0) ||
            (dst->video.streams[i].enable_webrtc &&
             validate_audio_output_binding(&dst->audio.source, dst->video.streams[i].webrtc_audio.encoder_group, "webrtc", i) != 0))
            return MEDIA_ERR_INVALID_CONFIG;
    }
    if (dst->policy.light_fps.enabled)
    {
        if (normalize_supported_light_fps(dst->policy.light_fps.targets.normal_fps, 0) != dst->policy.light_fps.targets.normal_fps ||
            normalize_supported_light_fps(dst->policy.light_fps.targets.low_light_fps, 0) != dst->policy.light_fps.targets.low_light_fps ||
            normalize_supported_light_fps(dst->policy.light_fps.targets.bright_fps, 0) != dst->policy.light_fps.targets.bright_fps)
        {
            LOG_ERROR("ipcam config invalid: light_fps target fps must be one of 15/30/60");
            return MEDIA_ERR_INVALID_CONFIG;
        }
        if (dst->policy.light_fps.timing.min_switch_interval_ms <= 0 ||
            dst->policy.light_fps.timing.evaluate_interval_ms <= 0 ||
            dst->policy.light_fps.timing.bright_confirm_ms <= 0 ||
            dst->policy.light_fps.timing.low_light_confirm_ms <= 0 ||
            dst->policy.light_fps.timing.ae_scene_confirm_ms <= 0)
        {
            LOG_ERROR("ipcam config invalid: light_fps timing values must be > 0");
            return MEDIA_ERR_INVALID_CONFIG;
        }
        if (dst->policy.light_fps.ae.bright_max_exposure_us <= 0.0f ||
            dst->policy.light_fps.ae.bright_max_analog_gain <= 0.0f ||
            dst->policy.light_fps.ae.bright_min_mean_luma <= 0.0f ||
            dst->policy.light_fps.ae.low_light_min_exposure_ratio <= 0.0f ||
            dst->policy.light_fps.ae.low_light_min_analog_gain <= 0.0f ||
            dst->policy.light_fps.ae.low_light_max_mean_luma <= 0.0f)
        {
            LOG_ERROR("ipcam config invalid: light_fps AE values must be > 0");
            return MEDIA_ERR_INVALID_CONFIG;
        }
    }

    dst->output.switches.enable_rtsp = dst->output.switches.enable_rtsp ? 1 : 0;
    dst->output.switches.enable_rtmp = dst->output.switches.enable_rtmp ? 1 : 0;
    dst->output.switches.enable_gb28181 = dst->output.switches.enable_gb28181 ? 1 : 0;
    dst->output.switches.enable_webrtc = dst->output.switches.enable_webrtc ? 1 : 0;
    if (dst->video.encode.fps <= 0)
        dst->video.encode.fps = DEFAULT_ENCODE_FPS;
    if (dst->video.encode.bitrate <= 0)
        dst->video.encode.bitrate = DEFAULT_ENCODE_BITRATE;
    if (dst->video.encode.gop <= 0)
        dst->video.encode.gop = DEFAULT_ENCODE_GOP;
    if (!has_src || dst->video.encode.rc_mode < 0 || dst->video.encode.rc_mode >= MPP_ENC_RC_MODE_BUTT)
        dst->video.encode.rc_mode = DEFAULT_RC_MODE;
    if (dst->video.encode.h264_profile <= 0)
        dst->video.encode.h264_profile = DEFAULT_H264_PROFILE;
    if (dst->video.encode.h264_level <= 0)
        dst->video.encode.h264_level = DEFAULT_H264_LEVEL;
    dst->video.encode.h264_cabac_en = dst->video.encode.h264_cabac_en ? 1 : 0;
    dst->system.runtime.low_latency_mode = dst->system.runtime.low_latency_mode ? 1 : 0;
    if (dst->system.runtime.stats_interval_sec <= 0)
        dst->system.runtime.stats_interval_sec = DEFAULT_STATS_INTERVAL_SEC;
    if (dst->system.runtime.capture_retry_ms <= 0)
        dst->system.runtime.capture_retry_ms = DEFAULT_CAPTURE_RETRY_MS;
    if (dst->system.runtime.max_consecutive_failures <= 0)
        dst->system.runtime.max_consecutive_failures = DEFAULT_MAX_CONSECUTIVE_FAILURES;
    dst->system.bench.enabled = dst->system.bench.enabled ? 1 : 0;
    if (dst->system.bench.sample_every <= 0)
        dst->system.bench.sample_every = DEFAULT_BENCH_SAMPLE_EVERY;
    if (dst->system.bench.print_interval_sec <= 0)
        dst->system.bench.print_interval_sec = DEFAULT_BENCH_PRINT_INTERVAL_SEC;
    fill_default_light_fps_policy_config(&dst->policy.light_fps);
    fill_default_network_encode_policy_config(&dst->policy.network_encode, &dst->policy.light_fps);

    dst->input.isp.enabled = dst->input.isp.enabled ? 1 : 0;
    dst->input.isp.video_device = safe_str(dst->input.isp.video_device, "/dev/video0");
    dst->input.isp.iq_dir = safe_str(dst->input.isp.iq_dir, "thirdparty/rkaiq");
    dst->input.isp.force_iq_file = safe_str(dst->input.isp.force_iq_file, "");
    dst->input.isp.sensor_name = safe_str(dst->input.isp.sensor_name, "");
    if (dst->input.isp.working_mode < 0)
        dst->input.isp.working_mode = 0;
    dst->input.isp.keep_external_hw_state = dst->input.isp.keep_external_hw_state ? 1 : 0;
    dst->input.isp.fallback_on_error = dst->input.isp.fallback_on_error ? 1 : 0;
    dst->input.isp.health_check_enable = dst->input.isp.health_check_enable ? 1 : 0;
    if (dst->input.isp.meta_timeout_ms <= 0)
        dst->input.isp.meta_timeout_ms = 2000;
    if (dst->input.isp.max_error_count <= 0)
        dst->input.isp.max_error_count = 3;
    dst->input.isp.restart_on_fault = dst->input.isp.restart_on_fault ? 1 : 0;
    fill_default_isp_controls(&dst->input.isp.controls);
    fill_default_low_light_config(&dst->input.isp.low_light);

    if (dst->input.capture_source_count > IPCAM_MAX_CAPTURE_SOURCES)
        dst->input.capture_source_count = IPCAM_MAX_CAPTURE_SOURCES;
    for (i = 0; i < dst->input.capture_source_count; ++i)
        fill_default_capture_source(&dst->input.capture_sources[i], has_src ? &src_copy.input.capture_sources[i] : NULL, i);
    for (i = dst->input.capture_source_count; i < IPCAM_MAX_CAPTURE_SOURCES; ++i)
        memset(&dst->input.capture_sources[i], 0, sizeof(dst->input.capture_sources[i]));

    dst->audio.source.enabled = dst->audio.source.enabled ? 1 : 0;
    dst->audio.source.capture.device_name = safe_str(dst->audio.source.capture.device_name, AUDIO_CAPTURE_DEFAULT_DEVICE);
    if (dst->audio.source.capture.sample_rate <= 0)
        dst->audio.source.capture.sample_rate = AUDIO_CAPTURE_DEFAULT_SAMPLE_RATE;
    if (dst->audio.source.capture.channels <= 0)
        dst->audio.source.capture.channels = AUDIO_CAPTURE_DEFAULT_CHANNELS;
    if (dst->audio.source.capture.format == 0)
        dst->audio.source.capture.format = AUDIO_SAMPLE_FORMAT_S16LE;
    if (dst->audio.source.capture.period_frames <= 0)
        dst->audio.source.capture.period_frames = AUDIO_CAPTURE_DEFAULT_PERIOD_FRAMES;
    if (dst->audio.source.capture.buffer_periods <= 0)
        dst->audio.source.capture.buffer_periods = AUDIO_CAPTURE_DEFAULT_BUFFER_PERIODS;
    dst->audio.source.capture.mixer.card_name =
        safe_str(dst->audio.source.capture.mixer.card_name, "hw:0");
    dst->audio.source.capture.mixer.control_name =
        safe_str(dst->audio.source.capture.mixer.control_name, "Capture MIC Path");
    dst->audio.source.capture.mixer.value_name =
        safe_str(dst->audio.source.capture.mixer.value_name, "Main Mic");
    if (dst->audio.source.runtime.source_slots <= 0)
        dst->audio.source.runtime.source_slots = AUDIO_FRAME_SOURCE_DEFAULT_SLOTS;
    if (dst->audio.source.runtime.retry_ms <= 0)
        dst->audio.source.runtime.retry_ms = DEFAULT_AUDIO_RETRY_MS;
    if (dst->audio.source.runtime.max_consecutive_failures <= 0)
        dst->audio.source.runtime.max_consecutive_failures = DEFAULT_AUDIO_MAX_CONSECUTIVE_FAILURES;
    for (i = 0; i < dst->audio.source.encoder_group_count; ++i)
    {
        dst->audio.source.encoder_groups[i].encoder.opus.vbr =
            dst->audio.source.encoder_groups[i].encoder.opus.vbr ? 1 : 0;
        dst->audio.source.encoder_groups[i].encoder.opus.fec =
            dst->audio.source.encoder_groups[i].encoder.opus.fec ? 1 : 0;
        dst->audio.source.encoder_groups[i].encoder.opus.dtx =
            dst->audio.source.encoder_groups[i].encoder.opus.dtx ? 1 : 0;
    }

    if (dst->video.stream_count > IPCAM_MAX_STREAMS)
        dst->video.stream_count = IPCAM_MAX_STREAMS;
    /*
     * 档位解析已在 dst 中派生唯一的 WebRTC 启用标志。后续必须原地补齐当前
     * 有效配置，不能再从 src_copy 复制原始 enable_webrtc=0 覆盖绑定结果。
     * fill_default_stream 自带输入快照，支持输入与输出为同一对象。
     */
    for (i = 0; i < dst->video.stream_count; ++i)
        fill_default_stream(&dst->video.streams[i], &dst->video.streams[i], i);
    for (i = dst->video.stream_count; i < IPCAM_MAX_STREAMS; ++i)
        memset(&dst->video.streams[i], 0, sizeof(dst->video.streams[i]));

    for (i = 0; i < dst->video.stream_count; ++i)
    {
        if (dst->video.streams[i].enabled)
        {
            source_idx = dst->video.streams[i].source_index;
            if (source_idx < 0 || source_idx >= dst->input.capture_source_count)
            {
                source_idx = 0;
                dst->video.streams[i].source_index = 0;
            }
            dst->input.capture_sources[source_idx].enabled = 1;
        }
    }
    return resolve_record_config(dst);
}
