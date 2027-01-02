/**
 * @file ipcamDebug.c
 * @brief IpCam shell 调试命令实现。
 */

#include "ipcamDebug.h"
#include "ipcamInternal.h"
#include "ipcamConfigReport.h"
#include "record.h"
#include "ipcamCapabilityAdapter.h"
#include "imageProcess.h"
#include "../../ipcamPolicy.h"

#include "logger.h"
#include "debugCommandServer.h"

#include <errno.h>
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IPCAM_DEBUG_COLOR_RESET "\033[0m"
#define IPCAM_DEBUG_COLOR_CYAN "\033[36m"
#define IPCAM_DEBUG_COLOR_GREEN "\033[32m"
#define IPCAM_DEBUG_COLOR_YELLOW "\033[33m"
#define IPCAM_DEBUG_COLOR_BLUE "\033[34m"
#define IPCAM_DEBUG_COLOR_MAGENTA "\033[35m"

/**
 * @brief 向 shell 回复中追加带颜色的分段标题。
 *
 * getAdapt 输出字段较多，按功能分段后更容易观察开关、场景、网络和每路码流状态。
 * ANSI 颜色码只影响支持颜色的终端；不支持颜色的客户端会看到原始转义字符。
 */
static void ipcam_debug_append_section(char *reply, size_t *offset, const char *color, const char *title)
{
    const char *use_color = NULL;
    const char *use_title = NULL;

    if (!reply || !offset)
        return;

    use_color = color ? color : IPCAM_DEBUG_COLOR_RESET;
    use_title = title ? title : "UNKNOWN";
    debug_command_reply_append(reply,
                               offset,
                               "%s--------%s--------%s\n",
                               use_color,
                               use_title,
                               IPCAM_DEBUG_COLOR_RESET);
}

/**
 * @brief 返回安全字符串，避免配置项为空时 printf 访问空指针。
 */
static const char *ipcam_debug_safe_str(const char *value)
{
    if (!value || value[0] == '\0')
        return "";
    return value;
}

/**
 * @brief 将布尔开关转换为便于 shell 阅读的文本。
 */
static const char *ipcam_debug_switch_name(int enabled)
{
    return enabled ? "on" : "off";
}

/** @description: 返回状态输出使用的音频编码名称。 */
static const char *ipcam_debug_audio_codec_name(MediaCodecType codec)
{
    switch (codec)
    {
    case MEDIA_CODEC_AAC:
        return "AAC";
    case MEDIA_CODEC_G711A:
        return "G711A";
    case MEDIA_CODEC_G711U:
        return "G711U";
    case MEDIA_CODEC_OPUS:
        return "Opus";
    default:
        return "unknown";
    }
}


/**
 * @brief 打印视频编码参数结构体。
 */
static void ipcam_debug_append_encode_params(char *reply,
                                               size_t *offset,
                                               const char *prefix,
                                               const MediaVideoEncodeParams *params)
{
    const char *use_prefix = NULL;

    if (!reply || !offset || !params)
        return;

    use_prefix = prefix ? prefix : "encode";
    debug_command_reply_append(reply, offset, "%s_fps=%d\n", use_prefix, params->fps);
    debug_command_reply_append(reply, offset, "%s_bitrate=%d\n", use_prefix, params->bitrate);
    debug_command_reply_append(reply, offset, "%s_gop=%d\n", use_prefix, params->gop);
    debug_command_reply_append(reply, offset, "%s_rc_mode=%d\n", use_prefix, params->rc_mode);
    debug_command_reply_append(reply, offset, "%s_qp_init=%d\n", use_prefix, params->qp_init);
    debug_command_reply_append(reply, offset, "%s_qp_min=%d\n", use_prefix, params->qp_min);
    debug_command_reply_append(reply, offset, "%s_qp_max=%d\n", use_prefix, params->qp_max);
    debug_command_reply_append(reply, offset, "%s_qp_min_i=%d\n", use_prefix, params->qp_min_i);
    debug_command_reply_append(reply, offset, "%s_qp_max_i=%d\n", use_prefix, params->qp_max_i);
    debug_command_reply_append(reply, offset, "%s_qp_max_step=%d\n", use_prefix, params->qp_max_step);
}

/**
 * @brief 打印从 MPP 实时查询到的编码器参数。
 */
static void ipcam_debug_append_mpp_realtime_params(char *reply,
                                                     size_t *offset,
                                                     const char *prefix,
                                                     const MppEncoderRealtimeParams *params)
{
    const char *use_prefix = NULL;

    if (!reply || !offset || !params)
        return;

    use_prefix = prefix ? prefix : "mpp";
    debug_command_reply_append(reply, offset, "%s_get_cfg_mpp_ret=%d\n", use_prefix, params->get_cfg_mpp_ret);
    debug_command_reply_append(reply, offset, "%s_read_fail_count=%d\n", use_prefix, params->read_fail_count);
    debug_command_reply_append(reply, offset, "%s_first_failed_key=%s\n", use_prefix, params->first_failed_key);
    debug_command_reply_append(reply, offset, "%s_prep_width=%d\n", use_prefix, params->prep_width);
    debug_command_reply_append(reply, offset, "%s_prep_height=%d\n", use_prefix, params->prep_height);
    debug_command_reply_append(reply, offset, "%s_prep_hor_stride=%d\n", use_prefix, params->prep_hor_stride);
    debug_command_reply_append(reply, offset, "%s_prep_ver_stride=%d\n", use_prefix, params->prep_ver_stride);
    debug_command_reply_append(reply, offset, "%s_rc_mode=%d\n", use_prefix, params->rc_mode);
    debug_command_reply_append(reply, offset, "%s_rc_gop=%d\n", use_prefix, params->rc_gop);
    debug_command_reply_append(reply, offset, "%s_fps_in_num=%d\n", use_prefix, params->fps_in_num);
    debug_command_reply_append(reply, offset, "%s_fps_in_denorm=%d\n", use_prefix, params->fps_in_denorm);
    debug_command_reply_append(reply, offset, "%s_fps_out_num=%d\n", use_prefix, params->fps_out_num);
    debug_command_reply_append(reply, offset, "%s_fps_out_denorm=%d\n", use_prefix, params->fps_out_denorm);
    debug_command_reply_append(reply, offset, "%s_bps_target=%d\n", use_prefix, params->bps_target);
    debug_command_reply_append(reply, offset, "%s_bps_max=%d\n", use_prefix, params->bps_max);
    debug_command_reply_append(reply, offset, "%s_bps_min=%d\n", use_prefix, params->bps_min);
    debug_command_reply_append(reply, offset, "%s_qp_init=%d\n", use_prefix, params->qp_init);
    debug_command_reply_append(reply, offset, "%s_qp_min=%d\n", use_prefix, params->qp_min);
    debug_command_reply_append(reply, offset, "%s_qp_max=%d\n", use_prefix, params->qp_max);
    debug_command_reply_append(reply, offset, "%s_qp_min_i=%d\n", use_prefix, params->qp_min_i);
    debug_command_reply_append(reply, offset, "%s_qp_max_i=%d\n", use_prefix, params->qp_max_i);
    debug_command_reply_append(reply, offset, "%s_qp_max_step=%d\n", use_prefix, params->qp_max_step);
    if (params->codec == MEDIA_CODEC_H265)
    {
        debug_command_reply_append(reply, offset, "%s_h265_profile=%d\n", use_prefix, params->h265_profile);
        debug_command_reply_append(reply, offset, "%s_h265_level=%d\n", use_prefix, params->h265_level);
    }
    else
    {
        debug_command_reply_append(reply, offset, "%s_h264_profile=%d\n", use_prefix, params->h264_profile);
        debug_command_reply_append(reply, offset, "%s_h264_level=%d\n", use_prefix, params->h264_level);
        debug_command_reply_append(reply, offset, "%s_h264_cabac_en=%d\n", use_prefix, params->h264_cabac_en);
    }
}

/**
 * @brief 返回场景状态名称，便于 shell 输出阅读。
 */
static const char *ipcam_debug_scene_name(IpCamSceneState state)
{
    switch (state)
    {
    case IPCAM_SCENE_LOW_LIGHT:
        return "LOW_LIGHT";
    case IPCAM_SCENE_BRIGHT:
        return "BRIGHT";
    case IPCAM_SCENE_NORMAL:
    default:
        return "NORMAL";
    }
}

/**
 * @brief 返回网络状态名称，便于 shell 输出阅读。
 */
static const char *ipcam_debug_network_name(IpCamNetworkState state)
{
    switch (state)
    {
    case IPCAM_NETWORK_NORMAL:
        return "NORMAL";
    case IPCAM_NETWORK_BAD:
        return "BAD";
    case IPCAM_NETWORK_VERY_BAD:
        return "VERY_BAD";
    case IPCAM_NETWORK_GOOD:
    default:
        return "GOOD";
    }
}

/**
 * @brief 解析 shell 输入里的 0/1/on/off/enable/disable 开关值。
 */
static int ipcam_debug_parse_enable_value(const char *value, int *enabled)
{
    if (!value || !enabled)
        return -1;
    if (strcmp(value, "1") == 0 ||
        strcmp(value, "on") == 0 ||
        strcmp(value, "enable") == 0 ||
        strcmp(value, "enabled") == 0)
    {
        *enabled = 1;
        return 0;
    }
    if (strcmp(value, "0") == 0 ||
        strcmp(value, "off") == 0 ||
        strcmp(value, "disable") == 0 ||
        strcmp(value, "disabled") == 0)
    {
        *enabled = 0;
        return 0;
    }
    return -1;
}

/**
 * @brief 获取 debug 命令使用的单调时钟，单位微秒。
 */
static uint64_t ipcam_debug_now_us(void)
{
    struct timespec ts = {0};

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/**
 * @description: 处理 getStatus 调试命令，输出 ipcam 主状态。
 *
 * 该命令用于快速确认主循环、采集源、编码器、输出链路和吞吐窗口的当前值。
 * 读取过程不改变业务状态，码流统计通过 ipcam_get_stats_snapshot 内部锁保护。
 */
static int ipcam_shell_get_status(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    IpCamStatsSnapshot stats_snapshot = {0};
    IpCamAudioEncoderGroupStats audio_group_stats[IPCAM_MAX_AUDIO_ENCODER_GROUPS] = {{0}};
    MediaFrameSourceStats capture_stats[IPCAM_MAX_CAPTURE_SOURCES] = {{0}};
    IpCamCaptureFpsConsistencyStats capture_fps_consistency = {0};
    IpCamVideoPipelineStats video_pipeline_stats[IPCAM_MAX_STREAMS] = {{0}};
    AudioTalkbackStats talkback_stats = {0};
    MediaOutputStats output_stats = {0};
    char *reply = NULL;
    size_t offset = 0;
    uint64_t audio_xruns = 0;
    size_t audio_group_count = 0;
    double average_encode_us = 0.0;
    double video_average_encode_us = 0.0;
    double video_average_wait_us = 0.0;
    int lock_ret = 0;
    MediaResult talkback_result = MEDIA_ERR_NOT_READY;
    int i = 0;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_status failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    ipcam_get_stats_snapshot(ctx, &stats_snapshot);
    audio_xruns = audio_capture_get_xrun_count(&ctx->audio.capture);
    if (ctx->config.audio.talkback.enabled)
    {
        talkback_result = audio_talkback_get_stats(&talkback_stats);
        if (talkback_result != MEDIA_OK)
            LOG_ERROR("ipcam_shell_get_status failed: get talkback stats result=%d",
                      talkback_result);
    }
    if (ctx->metrics.lock_ready)
    {
        lock_ret = pthread_mutex_lock(&ctx->metrics.lock);
        if (lock_ret != 0)
        {
            LOG_ERROR("ipcam_shell_get_status failed: pthread_mutex_lock ret=%d", lock_ret);
        }
        else
        {
            audio_group_count = ctx->metrics.throughput.audio_group_count;
            if (audio_group_count > IPCAM_MAX_AUDIO_ENCODER_GROUPS)
                audio_group_count = IPCAM_MAX_AUDIO_ENCODER_GROUPS;
            memcpy(audio_group_stats,
                   ctx->metrics.throughput.audio_groups,
                   audio_group_count * sizeof(audio_group_stats[0]));
            memcpy(capture_stats,
                   ctx->metrics.capture_sources,
                   sizeof(capture_stats));
            capture_fps_consistency = ctx->metrics.capture_fps_consistency;
            for (i = 0; i < IPCAM_MAX_STREAMS; ++i)
            {
                if (ipcam_video_pipeline_stats_snapshot(
                        &ctx->metrics.video_pipeline[i],
                        &video_pipeline_stats[i]) != MEDIA_OK)
                {
                    LOG_ERROR("ipcam_shell_get_status failed: snapshot video pipeline stream=%d",
                              i);
                }
            }
            lock_ret = pthread_mutex_unlock(&ctx->metrics.lock);
            if (lock_ret != 0)
                LOG_ERROR("ipcam_shell_get_status failed: pthread_mutex_unlock ret=%d", lock_ret);
        }
    }

    debug_command_reply_append(reply, &offset, "cmd=getStatus\n");
    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_GREEN, "RUNTIME");
    debug_command_reply_append(reply,
                               &offset,
                               "  ipcam=%-3s isp=%-3s capture_sources=%d streams=%d outputs=%d\n",
                               ipcam_debug_switch_name(ipcam_is_running(ctx)),
                               ipcam_debug_switch_name(ctx->video.isp_ready),
                               ctx->config.input.capture_source_count,
                               ctx->config.video.stream_count,
                               ctx->output.count);
    debug_command_reply_append(reply,
                               &offset,
                               "  audio  enabled=%-3s capture=%-3s encoder=%-3s\n",
                               ipcam_debug_switch_name(ctx->config.audio.source.enabled),
                               ipcam_debug_switch_name(ctx->audio.capture_ready),
                               ipcam_debug_switch_name(ctx->audio.encoder_ready));
    debug_command_reply_append(reply,
                               &offset,
                               "  audio_xruns=%" PRIu64 "\n",
                               audio_xruns);
    debug_command_reply_append(reply,
                               &offset,
                               "  talkback enabled=%-3s running=%-3s submitted=%" PRIu64 " decoded=%" PRIu64 " fec=%" PRIu64 " plc=%" PRIu64 "\n",
                               ipcam_debug_switch_name(ctx->config.audio.talkback.enabled),
                               ipcam_debug_switch_name(talkback_result == MEDIA_OK),
                               talkback_stats.submitted_packets,
                               talkback_stats.decoded_packets,
                               talkback_stats.fec_recovered_frames,
                               talkback_stats.plc_concealed_frames);
    debug_command_reply_append(reply,
                               &offset,
                               "  talkback drops duplicate=%" PRIu64 " late=%" PRIu64 " overflow=%" PRIu64 " foreign=%" PRIu64 " errors(decode=%" PRIu64 " playback=%" PRIu64 ") resets=%" PRIu64 "\n",
                               talkback_stats.duplicate_packets,
                               talkback_stats.late_packets,
                               talkback_stats.overflow_drops,
                               talkback_stats.foreign_talker_drops,
                               talkback_stats.decode_errors,
                               talkback_stats.playback_errors,
                               talkback_stats.stream_resets);

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_CYAN, "CAPTURE");
    debug_command_reply_append(reply,
                               &offset,
                               "  id  ready  captured  gap_events  gap_frames  published  overwritten  no_slot  acquired\n");
    debug_command_reply_append(reply,
                               &offset,
                               "  --  -----  --------  ----------  ----------  ---------  -----------  -------  --------\n");
    for (i = 0; i < IPCAM_MAX_CAPTURE_SOURCES; ++i)
    {
        debug_command_reply_append(reply,
                                   &offset,
                                   "  %-2d  %-5s  %8" PRIu64 "  %10" PRIu64 "  %10" PRIu64 "  %9" PRIu64 "  %11" PRIu64 "  %7" PRIu64 "  %8" PRIu64 "\n",
                                   i,
                                   ipcam_debug_switch_name(ctx->video.captures[i].ready),
                                   capture_stats[i].captured_frames,
                                   capture_stats[i].sequence_gap_events,
                                   capture_stats[i].sequence_gap_frames,
                                   capture_stats[i].published_frames,
                                   capture_stats[i].overwritten_frames,
                                   capture_stats[i].no_writable_slot_drops,
                                   capture_stats[i].acquired_frames);
    }
    debug_command_reply_append(reply,
                               &offset,
                               "  fps_consistency valid=%s expected=%d actual=%.2f mismatch=%s consecutive=%u\n",
                               ipcam_debug_switch_name(capture_fps_consistency.valid),
                               capture_fps_consistency.expected_fps,
                               capture_fps_consistency.actual_fps,
                               ipcam_debug_switch_name(capture_fps_consistency.mismatch),
                               capture_fps_consistency.consecutive_count);
    debug_command_reply_append(reply, &offset,
                               "  # expected 是主采集的设定帧率，actual 是实测帧率，仅 valid=on 时有效。\n");

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_BLUE, "VIDEO_STREAMS");
    debug_command_reply_append(reply,
                               &offset,
                               "  id  enabled  encoder  fps       bytes\n");
    debug_command_reply_append(reply,
                               &offset,
                               "  --  -------  -------  --------  --------------------\n");
    for (i = 0; i < IPCAM_MAX_STREAMS; ++i)
    {
        debug_command_reply_append(reply,
                                   &offset,
                                   "  %-2d  %-7s  %-7s  %8.2f  %20" PRIu64 "\n",
                                   i,
                                   ipcam_debug_switch_name(ctx->video.streams[i].enabled),
                                   ipcam_debug_switch_name(ctx->video.streams[i].encoder_ready),
                                   stats_snapshot.streams[i].fps,
                                   stats_snapshot.streams[i].bytes);
    }
    debug_command_reply_append(reply, &offset,
                               "  # fps 按各路送往输出通道的编码帧数和统计窗口时长计算。\n");

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_BLUE, "VIDEO_PIPELINE");
    debug_command_reply_append(reply,
                               &offset,
                               "  id  acquired  gate_drop  encoded  failures  busy_overwrite  deadline_miss  max_streak  avg_us  max_us  wait_avg_us\n");
    debug_command_reply_append(reply,
                               &offset,
                               "  --  --------  ---------  -------  --------  --------------  -------------  ----------  ------  ------  -----------\n");
    for (i = 0; i < IPCAM_MAX_STREAMS; ++i)
    {
        video_average_encode_us = 0.0;
        video_average_wait_us = 0.0;
        if (video_pipeline_stats[i].encoded_frames > 0U)
        {
            video_average_encode_us =
                (double)video_pipeline_stats[i].encode_total_us /
                (double)video_pipeline_stats[i].encoded_frames;
            video_average_wait_us =
                (double)video_pipeline_stats[i].packet_wait_total_us /
                (double)video_pipeline_stats[i].encoded_frames;
        }
        debug_command_reply_append(reply,
                                   &offset,
                                   "  %-2d  %8" PRIu64 "  %9" PRIu64 "  %7" PRIu64 "  %8" PRIu64 "  %14" PRIu64 "  %13" PRIu64 "  %10" PRIu64 "  %6.1f  %6" PRIu64 "  %11.1f\n",
                                   i,
                                   video_pipeline_stats[i].acquired_frames,
                                   video_pipeline_stats[i].frame_rate_gate_drops,
                                   video_pipeline_stats[i].encoded_frames,
                                   video_pipeline_stats[i].encode_failures,
                                   video_pipeline_stats[i].overwrites_while_encoder_busy,
                                   video_pipeline_stats[i].deadline_miss_frames,
                                   video_pipeline_stats[i].max_consecutive_deadline_misses,
                                   video_average_encode_us,
                                   video_pipeline_stats[i].encode_max_us,
                                   video_average_wait_us);
    }

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_YELLOW, "AUDIO_ENCODERS");
    debug_command_reply_append(reply,
                               &offset,
                               "  id  name                 codec   rate   ch  "
                               "pcm_batches  encoded_packets  batches_no_output  encode_failures  "
                               "encoded_bytes  avg_us_per_batch  max_us_per_call\n");
    debug_command_reply_append(reply,
                               &offset,
                               "  --  -------------------  ------  -----  --  "
                               "-----------  ---------------  -----------------  ---------------  "
                               "-------------  ----------------  ---------------\n");
    for (i = 0; i < (int)audio_group_count; ++i)
    {
        /*
         * avg_us_per_batch 将 encode 和 drain 的累计耗时按 PCM 输入批次平摊。
         * max_us_per_call 统计其中一次调用的最大耗时。
         */
        average_encode_us = audio_group_stats[i].input_frames > 0
                                ? (double)audio_group_stats[i].encode_total_us /
                                      (double)audio_group_stats[i].input_frames
                                : 0.0;
        debug_command_reply_append(reply,
                                   &offset,
                                   "  %-2llu  %-19s  %-6s  %-5d  %-2d  "
                                   "%11" PRIu64 "  %15" PRIu64 "  %17" PRIu64 "  %15" PRIu64 "  "
                                   "%13" PRIu64 "  %16.1f  %15" PRIu64 "\n",
                                   (unsigned long long)audio_group_stats[i].group_id,
                                   audio_group_stats[i].name,
                                   ipcam_debug_audio_codec_name(audio_group_stats[i].codec),
                                   audio_group_stats[i].sample_rate,
                                   audio_group_stats[i].channels,
                                   audio_group_stats[i].input_frames,
                                   audio_group_stats[i].encoded_packets,
                                   audio_group_stats[i].empty_outputs,
                                   audio_group_stats[i].encode_failures,
                                   audio_group_stats[i].encoded_bytes,
                                   average_encode_us,
                                   audio_group_stats[i].encode_max_us);
    }

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_MAGENTA, "OUTPUT_QUEUES");
    debug_command_reply_append(reply,
                               &offset,
                               "  id  name                 stream  audio_group  total  video  audio  dropped\n");
    debug_command_reply_append(reply,
                               &offset,
                               "  --  -------------------  ------  -----------  -----  -----  -----  --------------------\n");
    for (i = 0; i < ctx->output.count && i < IPCAM_MAX_OUTPUTS; ++i)
    {
        /*
         * 输出通道队列直接决定直播端到端延迟。
         * 这里分别打印视频和音频队列深度，避免只看总深度时无法判断是哪一路积压。
         */
        memset(&output_stats, 0, sizeof(output_stats));
        media_output_get_stats(&ctx->output.channels[i].output, &output_stats);
        debug_command_reply_append(reply,
                                   &offset,
                                   "  %-2d  %-19s  %-6d  %-11llu  %-5d  %-5d  %-5d  %20" PRIu64 "\n",
                                   i,
                                   ipcam_debug_safe_str(ctx->output.channels[i].output.config.name),
                                   ctx->output.channels[i].stream_index,
                                   (unsigned long long)ctx->output.channels[i].audio_encoder_group_id,
                                   output_stats.queue_depth,
                                   output_stats.video_queue_depth,
                                   output_stats.audio_queue_depth,
                                   output_stats.dropped_frames);
    }

    return 0;
}

/**
 * @description: 处理 getFps 调试命令，输出动态帧率策略状态。
 *
 * current_fps 反映控制层当前采用的帧率档位，运行期在控制事务提交后更新。
 * 实测采集与编码输出帧率由 getStatus 分别提供。
 */
static int ipcam_shell_get_fps(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaLightFpsState *state = NULL;
    char *reply = NULL;
    size_t offset = 0;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_fps failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    state = &ctx->policy.light_fps;
    reply = output;
    reply[0] = '\0';

    debug_command_reply_append(reply, &offset, "cmd=getFps\n");
    debug_command_reply_append(reply, &offset, "light_fps_enabled=%d\n", ctx->config.policy.light_fps.enabled);
    debug_command_reply_append(reply, &offset, "manual_override=%d\n", state->manual_override);
    debug_command_reply_append(reply, &offset, "current_fps=%d\n", state->current_fps);
    debug_command_reply_append(reply, &offset, "target_fps=%d\n", state->target_fps);
    debug_command_reply_append(reply, &offset, "pending_fps=%d\n", state->pending_fps);
    debug_command_reply_append(reply, &offset,
                               "# current_fps 是控制层当前设定档位，target_fps 是目标档位，pending_fps 是候选档位。\n"
                               "# 实测采集帧率和编码输出帧率请查看 getStatus。\n");
    debug_command_reply_append(reply, &offset, "ae_scene_evaluation_paused=%d\n", state->manual_override);
    debug_command_reply_append(reply, &offset, "ae_scene_low_light_detected=%d\n", state->ae_scene_low_light_detected);
    debug_command_reply_append(reply, &offset, "ae_scene_bright_detected=%d\n", state->ae_scene_bright_detected);
    debug_command_reply_append(reply, &offset, "last_evaluate_ms=%" PRIu64 "\n", state->last_evaluate_ts_us / 1000ULL);
    debug_command_reply_append(reply, &offset, "last_switch_ms=%" PRIu64 "\n", state->last_switch_ts_us / 1000ULL);
    debug_command_reply_append(reply, &offset, "reason=%s\n", state->reason);

    return 0;
}

/**
 * @description: 处理 setFps 调试命令，手动固定或恢复自动动态帧率。
 *
 * 用法：
 * setFps 15/30/60  手动固定目标帧率，复用 ipcam 的 Sensor -> Encoder 异步切换链路。
 * setFps auto      取消手动覆盖，恢复 AE 自动动态帧率策略。
 */
static int ipcam_shell_set_fps(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaLightFpsState *state = NULL;
    MediaVideoEncodeCapability video_capability = {0};
    MediaVideoCapabilityValidation video_validation = {0};
    MediaResult capability_result = MEDIA_ERR;
    char *reply = NULL;
    char *end = NULL;
    size_t offset = 0;
    long fps_value = 0;
    int target_fps = 0;

    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_set_fps failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    state = &ctx->policy.light_fps;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=setFps\n");

    if (!input || input[0] == '\0')
    {
        LOG_ERROR("ipcam_shell_set_fps failed: missing input");
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=missing fps input\n");
        debug_command_reply_append(reply, &offset, "usage=setFps <15|30|60|auto>\n");
        return -1;
    }

    if (strcmp(input, "auto") == 0)
    {
        if (!state->manual_override)
        {
            LOG_WARN("[DYNAMIC_FPS] manual override already disabled by shell current=%d target=%d",
                     state->current_fps,
                     state->target_fps);
        }
        state->manual_override = 0;
        state->pending_fps = 0;
        state->pending_since_ts_us = 0;
        snprintf(state->reason, sizeof(state->reason), "%s", "manual override disabled");
        ipcam_notify_control(ctx);
        LOG_WARN("[DYNAMIC_FPS] manual override disabled by shell current=%d target=%d",
                 state->current_fps,
                 state->target_fps);
        debug_command_reply_append(reply, &offset, "ret=0\n");
        debug_command_reply_append(reply, &offset, "manual_override=0\n");
        debug_command_reply_append(reply, &offset, "current_fps=%d\n", state->current_fps);
        debug_command_reply_append(reply, &offset, "target_fps=%d\n", state->target_fps);
        return 0;
    }

    errno = 0;
    fps_value = strtol(input, &end, 10);
    if (errno != 0 || end == input || (end && end[0] != '\0'))
    {
        LOG_ERROR("ipcam_shell_set_fps failed: invalid fps input='%s' errno=%d",
                  input,
                  errno);
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=invalid fps input\n");
        debug_command_reply_append(reply, &offset, "usage=setFps <15|30|60|auto>\n");
        return -1;
    }

    if (fps_value != 15 && fps_value != 30 && fps_value != 60)
    {
        LOG_ERROR("ipcam_shell_set_fps failed: unsupported fps=%ld", fps_value);
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=unsupported fps %ld\n", fps_value);
        debug_command_reply_append(reply, &offset, "supported=15,30,60\n");
        return -1;
    }

    target_fps = (int)fps_value;
    if (!ipcam_is_running(ctx))
    {
        LOG_ERROR("ipcam_shell_set_fps failed: ipcam not running target=%d current=%d",
                  target_fps,
                  state->current_fps);
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=ipcam not running\n");
        return -1;
    }
    if (!ctx->video.captures[0].ready)
    {
        LOG_ERROR("ipcam_shell_set_fps failed: capture source 0 not ready target=%d", target_fps);
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=capture source 0 not ready\n");
        return -1;
    }
    if (!ctx->config.policy.light_fps.enabled)
    {
        LOG_ERROR("ipcam_shell_set_fps failed: light_fps disabled, async fps transition is not driven target=%d",
                  target_fps);
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=light_fps disabled\n");
        debug_command_reply_append(reply, &offset, "hint=enable light_fps or extend transition driver for manual mode\n");
        return -1;
    }

    /*
     * 在修改手动覆盖状态前预检完整码流组合。校验失败时保留原有自动/手动状态，
     * 同时把明确的能力拒绝原因返回给调试客户端。
     */
    capability_result = ipcam_evaluate_video_source_fps(&ctx->config.video,
                                                                 0,
                                                                 target_fps,
                                                                 &video_capability,
                                                                 &video_validation);
    if (capability_result != MEDIA_OK)
    {
        LOG_ERROR("ipcam_shell_set_fps failed: capability rejected target=%d result=%d reason=%s requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64,
                  target_fps,
                  capability_result,
                  media_video_capability_code_string(video_validation.code),
                  video_validation.requested_pixels_per_second,
                  video_validation.limit_pixels_per_second);
        debug_command_reply_append(reply, &offset, "ret=%d\n", capability_result);
        debug_command_reply_append(reply, &offset, "error=video capability rejected\n");
        debug_command_reply_append(reply,
                                   &offset,
                                   "reason=%s rejected_stream=%d\n",
                                   media_video_capability_code_string(video_validation.code),
                                   video_validation.rejected_stream_index);
        debug_command_reply_append(reply,
                                   &offset,
                                   "requested_pixels_per_second=%" PRIu64 "\nlimit_pixels_per_second=%" PRIu64 "\n",
                                   video_validation.requested_pixels_per_second,
                                   video_validation.limit_pixels_per_second);
        return -1;
    }

    if (target_fps == state->current_fps)
    {
        LOG_WARN("[DYNAMIC_FPS] manual override target equals current fps current=%d target=%d",
                 state->current_fps,
                 target_fps);
    }

    state->manual_override = 1;
    state->target_fps = target_fps;
    state->pending_fps = target_fps;
    state->pending_since_ts_us = 0;
    snprintf(state->reason, sizeof(state->reason), "manual shell target fps=%d", target_fps);
    ipcam_notify_control(ctx);
    LOG_WARN("[DYNAMIC_FPS] manual override target set by shell current=%d target=%d",
             state->current_fps,
             state->target_fps);

    debug_command_reply_append(reply, &offset, "ret=0\n");
    debug_command_reply_append(reply, &offset, "manual_override=1\n");
    debug_command_reply_append(reply, &offset, "current_fps=%d\n", state->current_fps);
    debug_command_reply_append(reply, &offset, "target_fps=%d\n", state->target_fps);
    debug_command_reply_append(reply, &offset, "note=async transition will be executed by ipcam main loop\n");
    return 0;
}

/**
 * @brief 处理 setBitrate 调试命令，按码流设置或取消手动目标码率覆盖。
 *
 * 命令格式为 setBitrate <stream_id> <Mbps|auto>。Mbps 使用十进制定义，
 * 1 Mbps 等于 1,000,000 bit/s，并允许输入 1.5 等小数。函数只发布手动覆盖状态，
 * 实际 MPP 参数仍由 ipcam 主循环通过统一控制事务投递到所属编码线程执行。
 */
static int ipcam_shell_set_bitrate(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    char *reply = NULL;
    char *stream_end = NULL;
    char *bitrate_end = NULL;
    const char *bitrate_text = NULL;
    size_t offset = 0;
    long stream_value = -1;
    double bitrate_mbps = 0.0;
    double bitrate_bps_value = 0.0;
    int stream_idx = -1;
    int bitrate_bps = 0;

    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return MEDIA_ERR_INVALID_PARAM;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=setBitrate\n");
    if (!input || input[0] == '\0')
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: missing input");
        debug_command_reply_append(reply, &offset, "ret=%d\n", MEDIA_ERR_INVALID_PARAM);
        debug_command_reply_append(reply, &offset, "usage=setBitrate <stream_id> <Mbps|auto>\n");
        return MEDIA_ERR_INVALID_PARAM;
    }

    errno = 0;
    stream_value = strtol(input, &stream_end, 10);
    if (errno != 0 || stream_end == input)
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: invalid stream input='%s' errno=%d", input, errno);
        debug_command_reply_append(reply, &offset, "ret=%d\nerror=invalid stream_id\n", MEDIA_ERR_INVALID_PARAM);
        debug_command_reply_append(reply, &offset, "usage=setBitrate <stream_id> <Mbps|auto>\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    while (*stream_end == ' ' || *stream_end == '\t')
        ++stream_end;
    bitrate_text = stream_end;
    if (bitrate_text[0] == '\0' ||
        stream_value < 0 ||
        stream_value >= ctx->config.video.stream_count ||
        stream_value >= IPCAM_MAX_STREAMS)
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: stream out of range stream=%ld stream_count=%d",
                  stream_value,
                  ctx->config.video.stream_count);
        debug_command_reply_append(reply, &offset, "ret=%d\nerror=stream_id out of range\n", MEDIA_ERR_INVALID_PARAM);
        return MEDIA_ERR_INVALID_PARAM;
    }

    stream_idx = (int)stream_value;
    if (!ctx->config.policy.light_fps.enabled &&
        !ctx->config.policy.network_encode.enabled)
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: runtime video policy disabled stream=%d", stream_idx);
        debug_command_reply_append(reply, &offset, "ret=%d\nerror=runtime video policy disabled\n", MEDIA_ERR_NOT_READY);
        return MEDIA_ERR_NOT_READY;
    }
    if (!ctx->config.video.streams[stream_idx].enabled ||
        !ctx->video.streams[stream_idx].encoder_ready)
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: stream not ready stream=%d enabled=%d encoder_ready=%d",
                  stream_idx,
                  ctx->config.video.streams[stream_idx].enabled,
                  ctx->video.streams[stream_idx].encoder_ready);
        debug_command_reply_append(reply, &offset, "ret=%d\nerror=stream not ready\n", MEDIA_ERR_NOT_READY);
        return MEDIA_ERR_NOT_READY;
    }

    if (strcmp(bitrate_text, "auto") == 0)
    {
        __atomic_store_n(&ctx->policy.adaptive.encode_params.manual_bitrate_enabled[stream_idx],
                         0,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->policy.adaptive.encode_params.manual_bitrate_pending[stream_idx],
                         1,
                         __ATOMIC_RELEASE);
        ipcam_notify_control(ctx);
        LOG_WARN("[VIDEO_CONTROL] manual bitrate override disabled by shell stream=%d", stream_idx);
        debug_command_reply_append(reply, &offset, "ret=%d\n", MEDIA_OK);
        debug_command_reply_append(reply, &offset, "stream=%d\nmanual_override=0\n", stream_idx);
        debug_command_reply_append(reply, &offset, "note=policy target will be restored asynchronously\n");
        return MEDIA_OK;
    }

    errno = 0;
    bitrate_mbps = strtod(bitrate_text, &bitrate_end);
    while (bitrate_end && (*bitrate_end == ' ' || *bitrate_end == '\t'))
        ++bitrate_end;
    bitrate_bps_value = bitrate_mbps * 1000000.0;
    if (errno != 0 || bitrate_end == bitrate_text ||
        (bitrate_end && bitrate_end[0] != '\0') ||
        !isfinite(bitrate_mbps) || bitrate_mbps <= 0.0 ||
        bitrate_bps_value > (double)INT_MAX)
    {
        LOG_ERROR("ipcam_shell_set_bitrate failed: invalid Mbps input='%s' errno=%d", bitrate_text, errno);
        debug_command_reply_append(reply, &offset, "ret=%d\nerror=invalid Mbps value\n", MEDIA_ERR_INVALID_PARAM);
        debug_command_reply_append(reply, &offset, "usage=setBitrate <stream_id> <Mbps|auto>\n");
        return MEDIA_ERR_INVALID_PARAM;
    }

    bitrate_bps = (int)(bitrate_bps_value + 0.5);
    __atomic_store_n(&ctx->policy.adaptive.encode_params.manual_bitrate_bps[stream_idx],
                     bitrate_bps,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->policy.adaptive.encode_params.manual_bitrate_enabled[stream_idx],
                     1,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->policy.adaptive.encode_params.manual_bitrate_pending[stream_idx],
                     1,
                     __ATOMIC_RELEASE);
    ipcam_notify_control(ctx);
    LOG_WARN("[VIDEO_CONTROL] manual bitrate override set by shell stream=%d mbps=%.3f bitrate_bps=%d",
             stream_idx,
             bitrate_mbps,
             bitrate_bps);
    debug_command_reply_append(reply, &offset, "ret=%d\n", MEDIA_OK);
    debug_command_reply_append(reply, &offset, "stream=%d\nmanual_override=1\n", stream_idx);
    debug_command_reply_append(reply, &offset, "target_mbps=%.3f\ntarget_bitrate_bps=%d\n", bitrate_mbps, bitrate_bps);
    debug_command_reply_append(reply, &offset, "note=encoder update is asynchronous; verify with getEncoder\n");
    return MEDIA_OK;
}

/**
 * @description: 处理 getIsp 调试命令，输出 ISP/RKAIQ 聚合状态。
 *
 * 该命令通过 isp_controller_query_status 获取 ISP 模块内部快照，避免直接读
 * ISP 控制器的线程共享字段。若 ISP 未启用或未初始化，则只返回 ipcam 标志位。
 */
static int ipcam_shell_get_isp(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    IspControllerStatus status = {0};
    char *reply = NULL;
    size_t offset = 0;
    int ret = 0;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_isp failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=getIsp\n");
    debug_command_reply_append(reply, &offset, "isp_config_enabled=%d\n", ctx->config.input.isp.enabled);
    debug_command_reply_append(reply, &offset, "isp_ready=%d\n", ctx->video.isp_ready);

    if (!ctx->video.isp_ready && !ctx->video.isp.initialized && !ctx->video.isp.status_lock_ready)
        return 0;

    ret = isp_controller_query_status(&ctx->video.isp, &status);
    if (ret != 0)
    {
        LOG_ERROR("ipcam_shell_get_isp failed: isp_controller_query_status ret=%d", ret);
        debug_command_reply_append(reply, &offset, "query_status_ret=%d\n", ret);
        return -1;
    }

    debug_command_reply_append(reply, &offset, "started=%d\n", status.lifecycle.started);
    debug_command_reply_append(reply, &offset, "initialized=%d\n", status.lifecycle.initialized);
    debug_command_reply_append(reply, &offset, "prepared=%d\n", status.lifecycle.prepared);
    debug_command_reply_append(reply, &offset, "sensor_name=%s\n", status.lifecycle.sensor_name);
    debug_command_reply_append(reply, &offset, "uptime_ms=%" PRIu64 "\n", status.lifecycle.uptime_us / 1000ULL);
    debug_command_reply_append(reply, &offset, "health_enabled=%d\n", status.health.enabled);
    debug_command_reply_append(reply, &offset, "health_state=%d\n", status.health.state);
    debug_command_reply_append(reply, &offset, "health_reason=%s\n", status.health.reason);
    debug_command_reply_append(reply, &offset, "meta_callback_count=%" PRIu64 "\n", status.callbacks.meta_callback_count);
    debug_command_reply_append(reply, &offset, "meta_frame_id=%" PRIu64 "\n", status.callbacks.meta_frame_id);
    debug_command_reply_append(reply, &offset, "error_count=%" PRIu64 "\n", status.callbacks.error_count);
    debug_command_reply_append(reply, &offset, "last_error_code=%d\n", status.callbacks.last_error_code);
    debug_command_reply_append(reply, &offset, "ae_valid=%d\n", status.ae.valid);
    debug_command_reply_append(reply, &offset, "ae_mean_luma=%.2f\n", status.ae.mean_luma);
    debug_command_reply_append(reply, &offset, "ae_env_lux=%.2f\n", status.ae.env_lux);
    debug_command_reply_append(reply, &offset, "ae_integration_time=%.2f\n", status.ae.integration_time);
    debug_command_reply_append(reply, &offset, "ae_analog_gain=%.2f\n", status.ae.analog_gain);
    debug_command_reply_append(reply, &offset, "ae_fps_constraint_applied=%d\n", status.ae_constraint.applied);
    debug_command_reply_append(reply, &offset, "ae_fps_constraint_target=%d\n", status.ae_constraint.target_fps);
    debug_command_reply_append(reply, &offset, "ae_exposure_min_ms=%.3f\n", status.ae_constraint.min_exposure_time * 1000.0f);
    debug_command_reply_append(reply, &offset, "ae_exposure_max_ms=%.3f\n", status.ae_constraint.max_exposure_time * 1000.0f);
    debug_command_reply_append(reply, &offset, "low_light_enhancement_enabled=%d\n", status.low_light.enabled);
    debug_command_reply_append(reply, &offset, "low_light_enhancement_active=%d\n", status.low_light.active);
    debug_command_reply_append(reply, &offset, "low_light_enhancement_reason=%s\n", status.low_light.reason);

    return 0;
}

/**
 * @description: 处理 getAdapt 调试命令，输出亮度策略、网络策略和融合输出状态。
 *
 * 该命令用于确认 RTCP/队列反馈是否进入对应码流、每路编码参数目标值是否生成、
 * aggregate_network 是否按多路码流取到最保守的全局 fps 约束。
 */
static int ipcam_shell_get_adapt(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaAdaptCtrlState state = {0};
    MediaLightFpsState light_state = {0};
    MediaVideoEncodeParams *params = NULL;
    MediaOutputStats output_stats = {0};
    char reason[IPCAM_ADAPTIVE_REASON_CAPACITY];
    char *reply = NULL;
    const char *stream_color = NULL;
    size_t offset = 0;
    int stream_idx = 0;
    int output_idx = 0;
    int output_stream_idx = 0;
    int max_video_queue_depth = 0;
    int max_audio_queue_depth = 0;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_adapt failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    if (ctx->metrics.lock_ready)
        pthread_mutex_lock(&ctx->metrics.lock);
    state = ctx->policy.adaptive;
    light_state = ctx->policy.light_fps;
    if (ctx->metrics.lock_ready)
        pthread_mutex_unlock(&ctx->metrics.lock);

    debug_command_reply_append(reply, &offset, "cmd=getAdapt\n");

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_CYAN, "POLICY_SWITCH");
    debug_command_reply_append(reply, &offset, "light_fps_enabled=%d\n", ctx->config.policy.light_fps.enabled);
    debug_command_reply_append(reply, &offset, "network_encode_enabled=%d\n", ctx->config.policy.network_encode.enabled);
    debug_command_reply_append(reply, &offset, "network_pacing_enabled=%d\n", ctx->config.policy.network_encode.pacing_enabled);

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_GREEN, "SCENE_LIGHT_FPS");
    debug_command_reply_append(reply, &offset, "manual_override=%d\n", light_state.manual_override);
    debug_command_reply_append(reply, &offset, "light_current_fps=%d\n", light_state.current_fps);
    debug_command_reply_append(reply, &offset, "light_target_fps=%d\n", light_state.target_fps);
    debug_command_reply_append(reply, &offset, "scene_state=%s\n", ipcam_debug_scene_name(state.scene.state));
    debug_command_reply_append(reply, &offset, "scene_max_fps=%d\n", state.scene.max_fps);

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_YELLOW, "AGGREGATE_NETWORK");
    debug_command_reply_append(reply, &offset, "aggregate_network_state=%s\n", ipcam_debug_network_name(state.aggregate_network.state));
    debug_command_reply_append(reply, &offset, "aggregate_network_max_fps=%d\n", state.aggregate_network.max_fps);
    debug_command_reply_append(reply, &offset, "aggregate_network_queue_depth=%d\n", state.aggregate_network.max_output_queue_depth);
    debug_command_reply_append(reply, &offset, "aggregate_network_loss=%u\n", state.aggregate_network.rtcp_fraction_lost);
    debug_command_reply_append(reply, &offset, "aggregate_network_rtt_ms=%u\n", state.aggregate_network.rtcp_rtt_ms);
    debug_command_reply_append(reply, &offset, "aggregate_network_jitter=%u\n", state.aggregate_network.rtcp_jitter);
    debug_command_reply_append(reply, &offset, "aggregate_network_jitter_ms=%u\n", state.aggregate_network.rtcp_jitter_ms);

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_MAGENTA, "FUSED_OUTPUT");
    debug_command_reply_append(reply, &offset, "output_target_fps=%d\n", state.output.target_fps);
    debug_command_reply_append(reply, &offset, "output_last_decision_ms=%" PRIu64 "\n", state.output.last_decision_ts_us / 1000ULL);
    ipcam_format_adaptive_reason(&state.output, reason, sizeof(reason));
    debug_command_reply_append(reply, &offset, "output_reason=%s\n", reason);

    for (stream_idx = 0; stream_idx < ctx->config.video.stream_count &&
                         stream_idx < IPCAM_MAX_STREAMS;
         ++stream_idx)
    {
        max_video_queue_depth = 0;
        max_audio_queue_depth = 0;
        /*
         * 一个码流可能同时输出到 RTSP/RTMP/GB28181 等多个通道。
         * 调试时按当前码流聚合所有输出通道的最大音视频队列深度，方便定位延迟来源。
         */
        for (output_idx = 0; output_idx < ctx->output.count && output_idx < IPCAM_MAX_OUTPUTS; ++output_idx)
        {
            output_stream_idx = ctx->output.channels[output_idx].stream_index;
            if (output_stream_idx != stream_idx)
                continue;
            memset(&output_stats, 0, sizeof(output_stats));
            media_output_get_stats(&ctx->output.channels[output_idx].output, &output_stats);
            if (output_stats.video_queue_depth > max_video_queue_depth)
                max_video_queue_depth = output_stats.video_queue_depth;
            if (output_stats.audio_queue_depth > max_audio_queue_depth)
                max_audio_queue_depth = output_stats.audio_queue_depth;
        }

        params = &state.encode_params.target[stream_idx];
        stream_color = (stream_idx % 2 == 0) ? IPCAM_DEBUG_COLOR_BLUE : IPCAM_DEBUG_COLOR_CYAN;
        debug_command_reply_append(reply,
                                   &offset,
                                   "%s--------STREAM_%d--------%s\n",
                                   stream_color,
                                   stream_idx,
                                   IPCAM_DEBUG_COLOR_RESET);
        debug_command_reply_append(reply, &offset, "stream%d_enabled=%d\n", stream_idx, ctx->config.video.streams[stream_idx].enabled);
        debug_command_reply_append(reply, &offset, "stream%d_network_state=%s\n", stream_idx, ipcam_debug_network_name(state.stream_network[stream_idx].state));
        debug_command_reply_append(reply, &offset, "stream%d_network_max_fps=%d\n", stream_idx, state.stream_network[stream_idx].max_fps);
        debug_command_reply_append(reply, &offset, "stream%d_queue_depth=%d\n", stream_idx, state.stream_network[stream_idx].max_output_queue_depth);
        debug_command_reply_append(reply, &offset, "stream%d_video_queue_depth=%d\n", stream_idx, max_video_queue_depth);
        debug_command_reply_append(reply, &offset, "stream%d_audio_queue_depth=%d\n", stream_idx, max_audio_queue_depth);
        debug_command_reply_append(reply, &offset, "stream%d_rtcp_loss=%u\n", stream_idx, state.stream_network[stream_idx].rtcp_fraction_lost);
        debug_command_reply_append(reply, &offset, "stream%d_rtcp_rtt_ms=%u\n", stream_idx, state.stream_network[stream_idx].rtcp_rtt_ms);
        debug_command_reply_append(reply, &offset, "stream%d_rtcp_jitter=%u\n", stream_idx, state.stream_network[stream_idx].rtcp_jitter);
        debug_command_reply_append(reply, &offset, "stream%d_rtcp_jitter_ms=%u\n", stream_idx, state.stream_network[stream_idx].rtcp_jitter_ms);
        debug_command_reply_append(reply, &offset, "stream%d_rtcp_last_ms=%" PRIu64 "\n", stream_idx, state.stream_network[stream_idx].last_rtcp_feedback_ts_us / 1000ULL);
        debug_command_reply_append(reply, &offset, "stream%d_manual_bitrate_override=%d\n", stream_idx, state.encode_params.manual_bitrate_enabled[stream_idx]);
        debug_command_reply_append(reply, &offset, "stream%d_manual_bitrate_bps=%d\n", stream_idx, state.encode_params.manual_bitrate_bps[stream_idx]);
        debug_command_reply_append(reply, &offset, "stream%d_manual_bitrate_pending=%d\n", stream_idx, state.encode_params.manual_bitrate_pending[stream_idx]);
        debug_command_reply_append(reply, &offset, "stream%d_target_fps=%d\n", stream_idx, params->fps);
        debug_command_reply_append(reply, &offset, "stream%d_target_bitrate=%d\n", stream_idx, params->bitrate);
        debug_command_reply_append(reply, &offset, "stream%d_target_gop=%d\n", stream_idx, params->gop);
        debug_command_reply_append(reply, &offset, "stream%d_pacing_rate_bps=%d\n", stream_idx, state.output.pacing_rate_bps[stream_idx]);
    }

    return 0;
}

/**
 * @brief 处理 getCapability 调试命令，输出平台能力和当前配置的准入结果。
 *
 * 命令只读取内存中的已生效配置，不访问硬件。配置评估复用启动阶段的统一适配
 * 接口，因此 active_instances 和 requested_pixels_per_second 与启动日志口径一致。
 */
static int ipcam_shell_get_capability(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    const IpCamStreamConfig *stream = NULL;
    MediaVideoEncodeCapability capability = {0};
    MediaVideoCapabilityValidation validation = {0};
    MediaResult result = MEDIA_ERR;
    char *reply = NULL;
    size_t offset = 0;
    int stream_index = 0;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_capability failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';

    /* 通过与启动阶段相同的入口取得能力快照并重新评估当前配置。 */
    result = ipcam_evaluate_video_capability(&ctx->config.video,
                                                      &capability,
                                                      &validation);

    debug_command_reply_append(reply, &offset, "cmd=getCapability\n");
    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_GREEN, "VIDEO_ENCODE_CAPABILITY");
    debug_command_reply_append(reply,
                               &offset,
                               "  codec=%s confidence=%s verified_combinations=%lu\n",
                               capability.codec == MEDIA_CODEC_H265 ? "H265" : "H264",
                               media_capability_confidence_string(capability.confidence),
                               (unsigned long)capability.verified_combination_count);
    debug_command_reply_append(reply,
                               &offset,
                               "  limits instances=%d single_stream=%dx%d@%dfps aggregate_pixels_per_second=%" PRIu64 "\n",
                               capability.max_encoder_instances,
                               capability.max_width,
                               capability.max_height,
                               capability.max_single_stream_fps,
                               capability.max_pixels_per_second);

    ipcam_debug_append_section(reply, &offset, IPCAM_DEBUG_COLOR_CYAN, "CONFIGURED_VIDEO_LOAD");
    for (stream_index = 0;
         stream_index < ctx->config.video.stream_count && stream_index < IPCAM_MAX_STREAMS;
         ++stream_index)
    {
        stream = &ctx->config.video.streams[stream_index];
        debug_command_reply_append(reply,
                                   &offset,
                                   "  stream[%d] enabled=%s size=%dx%d fps=%d pixels_per_second=%" PRIu64 "\n",
                                   stream_index,
                                   ipcam_debug_switch_name(stream->enabled),
                                   stream->width,
                                   stream->height,
                                   stream->fps,
                                   stream->enabled
                                       ? (uint64_t)stream->width * (uint64_t)stream->height * (uint64_t)stream->fps
                                       : 0);
    }
    debug_command_reply_append(reply,
                               &offset,
                               "  validation=%s result=%d reason=%s rejected_stream=%d\n",
                               result == MEDIA_OK ? "accepted" : "rejected",
                               result,
                               media_video_capability_code_string(validation.code),
                               validation.rejected_stream_index);
    debug_command_reply_append(reply,
                               &offset,
                               "  active_instances=%d requested_pixels_per_second=%" PRIu64 " limit_pixels_per_second=%" PRIu64 " verified_match=%s\n",
                               validation.active_encoder_instances,
                               validation.requested_pixels_per_second,
                               validation.limit_pixels_per_second,
                               ipcam_debug_switch_name(validation.matched_verified_combination));

    /* 未形成明确校验结论表示能力查询或配置转换失败，不能伪装成普通能力拒绝。 */
    if (result != MEDIA_OK && validation.code == MEDIA_VIDEO_CAPABILITY_OK)
    {
        LOG_ERROR("ipcam_shell_get_capability failed: capability evaluation result=%d", result);
        return -1;
    }
    return 0;
}

static const char *const record_override_names[] = {
    [RECORD_OVERRIDE_AUTO] = "auto",
    [RECORD_OVERRIDE_ON] = "on",
    [RECORD_OVERRIDE_OFF] = "off",
};

/**
 * @brief 返回当前录像状态、覆盖模式和累计统计，不访问存储设备。
 * @param user_data 网关上下文。
 * @param input 保留参数。
 * @param[out] output 命令回复缓冲区。
 * @return MEDIA_OK 成功，参数非法时返回 MEDIA_ERR_INVALID_PARAM。
 */
static int ipcam_shell_get_record(void *user_data, const char *input, char *output)
{
    IpCam *ctx = user_data;
    RecordStats stats;
    size_t offset = 0;
    (void)input;
    if (!ctx || !output)
        return MEDIA_ERR_INVALID_PARAM;
    record_get_stats(ctx->record, &stats);
    debug_command_reply_append(output, &offset, "cmd=getRecord\nenabled=%d recording=%d last_error=%d\n",
                               ctx->config.system.record.enabled, stats.recording, stats.last_error);
    debug_command_reply_append(output, &offset, "record_override=%s desired=%d\n",
                               record_override_names[stats.override_mode], stats.desired_recording);
    debug_command_reply_append(output, &offset, "segments=%" PRIu64 " fragments=%" PRIu64
                               " recovered=%" PRIu64 " deleted=%" PRIu64 " stored_bytes=%" PRIu64 "\n",
                               stats.segments, stats.fragments, stats.recovered, stats.deleted, stats.stored_bytes);
    debug_command_reply_append(output, &offset, "queue_bytes=%" PRIu64 " dropped_video=%" PRIu64
                               " dropped_audio=%" PRIu64 " write_errors=%" PRIu64 "\n",
                               stats.queue_bytes, stats.dropped_video, stats.dropped_audio, stats.write_errors);
    return MEDIA_OK;
}

/**
 * @brief 处理 setRecord on|off|auto，向录像写线程提交覆盖请求。
 * @param user_data 网关上下文。
 * @param input 覆盖模式，允许 on、off 或 auto。
 * @param[out] output 命令回复缓冲区。
 * @return MEDIA_OK 已接受，错误码表示参数非法或录像模块未就绪。
 */
static int ipcam_shell_set_record(void *user_data, const char *input, char *output)
{
    IpCam *ctx = user_data;
    size_t offset = 0;
    if (!ctx || !output)
        return MEDIA_ERR_INVALID_PARAM;

    debug_command_reply_append(output, &offset, "cmd=setRecord\n");
    for (size_t i = 0; input && i < sizeof(record_override_names) / sizeof(record_override_names[0]); ++i)
    {
        if (strcmp(input, record_override_names[i]) != 0)
            continue;

        if (record_set_override(ctx->record, (RecordOverrideMode)i) != 0)
        {
            debug_command_reply_append(output, &offset,
                                       "ret=%d\nerror=recorder not ready; check [record] enable\n",
                                       MEDIA_ERR_NOT_READY);
            return MEDIA_ERR_NOT_READY;
        }

        debug_command_reply_append(output, &offset, "ret=0\nrecord_override=%s desired=%d\n",
                                   record_override_names[i], i != RECORD_OVERRIDE_OFF);
        return MEDIA_OK;
    }

    debug_command_reply_append(output, &offset, "ret=%d\nusage=setRecord <on|off|auto>\n", MEDIA_ERR_INVALID_PARAM);
    return MEDIA_ERR_INVALID_PARAM;
}

/**
 * @brief 处理 getConfig 命令，展示内存中的有效配置与协议输出绑定。
 * @param[in] user_data 网关上下文，不拥有其生命周期。
 * @param[in] input 保留的命令参数，本命令当前不接受筛选项。
 * @param[out] output 命令服务提供的回复缓冲区，容量为 debug_command_MAX_REPLY_SIZE。
 * @return MEDIA_OK 成功；参数非法或报告被截断时返回 MediaResult 错误码。
 * @note 不重读 TOML，也不查询 MPP 硬件或云端连接状态。
 */
static int ipcam_shell_get_config(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaResult result = MEDIA_OK;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_config failed: user_data=%p output=%p",
                  user_data, (void *)output);
        return MEDIA_ERR_INVALID_PARAM;
    }
    ctx = (IpCam *)user_data;

    /* 命令分发只负责取配置；报告布局、脱敏及容量校验集中在独立格式化模块。 */
    result = ipcam_debug_format_config(&ctx->config, output, debug_command_MAX_REPLY_SIZE);
    return result;
}

/**
 * @brief 处理 getEncoder 调试命令，从编码器模块读取当前运行参数。
 *
 * 该命令不读取 IpCamConfig，也不读取自适应策略目标值；
 * fps、bitrate、gop、rc 和 QP 均来自 MppEncoderCtx 内部当前缓存状态。
 */
static int ipcam_shell_get_encoder(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MppEncoderCtx *encoder = NULL;
    MediaVideoEncodeParams params = {0};
    MppEncoderRealtimeParams realtime_params = {0};
    char *reply = NULL;
    char prefix[64] = {0};
    size_t offset = 0;
    int stream_idx = 0;
    int ret = MEDIA_OK;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_encoder failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return MEDIA_ERR_INVALID_PARAM;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=getEncoder\n");

    for (stream_idx = 0; stream_idx < ctx->config.video.stream_count &&
                         stream_idx < IPCAM_MAX_STREAMS;
         ++stream_idx)
    {
        encoder = &ctx->video.streams[stream_idx].encoder;
        debug_command_reply_append(reply,
                                   &offset,
                                   "%s--------ENCODER_STREAM_%d--------%s\n",
                                   (stream_idx % 2 == 0) ? IPCAM_DEBUG_COLOR_BLUE : IPCAM_DEBUG_COLOR_CYAN,
                                   stream_idx,
                                   IPCAM_DEBUG_COLOR_RESET);
        debug_command_reply_append(reply, &offset, "stream%d_config_enabled=%d\n", stream_idx, ctx->config.video.streams[stream_idx].enabled);
        debug_command_reply_append(reply, &offset, "stream%d_encoder_ready=%d\n", stream_idx, ctx->video.streams[stream_idx].encoder_ready);
        if (!ctx->video.streams[stream_idx].encoder_ready)
        {
            debug_command_reply_append(reply, &offset, "stream%d_query_ret=%d\n", stream_idx, MEDIA_ERR_NOT_READY);
            continue;
        }

        memset(&params, 0, sizeof(params));
        ret = mpp_encoder_get_video_encode_params(encoder, &params);
        debug_command_reply_append(reply, &offset, "stream%d_query_ret=%d\n", stream_idx, ret);
        if (ret != MEDIA_OK)
            continue;

        /*
         * CACHED 打印的是编码器上下文缓存值，不是配置文件值，也不是策略待下发目标。
         * 这些缓存值在 MPP 初始化或 MPP_ENC_SET_CFG 成功后更新。
         */
        snprintf(prefix, sizeof(prefix), "stream%d_cached", stream_idx);
        ipcam_debug_append_encode_params(reply, &offset, prefix, &params);
        debug_command_reply_append(reply, &offset, "stream%d_encoder_input_width=%d\n", stream_idx, encoder->input.width);
        debug_command_reply_append(reply, &offset, "stream%d_encoder_input_height=%d\n", stream_idx, encoder->input.height);
        debug_command_reply_append(reply, &offset, "stream%d_encoder_hor_stride=%d\n", stream_idx, encoder->input.hor_stride);
        debug_command_reply_append(reply, &offset, "stream%d_encoder_ver_stride=%d\n", stream_idx, encoder->input.ver_stride);
        debug_command_reply_append(reply, &offset, "stream%d_encoder_pts=%" PRId64 "\n", stream_idx, encoder->runtime.pts);

        /*
         * REALTIME 通过 MPP_ENC_GET_CFG 从 MPP 当前配置对象中读取，用于和缓存值对比。
         */
        memset(&realtime_params, 0, sizeof(realtime_params));
        ret = mpp_encoder_query_realtime_params(encoder, &realtime_params);
        debug_command_reply_append(reply, &offset, "stream%d_mpp_realtime_query_ret=%d\n", stream_idx, ret);
        snprintf(prefix, sizeof(prefix), "stream%d_mpp", stream_idx);
        ipcam_debug_append_mpp_realtime_params(reply, &offset, prefix, &realtime_params);
    }

    return MEDIA_OK;
}

/**
 * @brief 处理 getPacer 调试命令，查看 RTSP 视频 RTP pacer 是否真正作用到发送路径。
 *
 * 该命令从输出层读取协议侧 pacer 统计，用于和 Wireshark 100ms IO Graph 对比：
 * max_window_bps 若明显高于 pacing_rate_bps，说明 pacer 发送节奏或抓包过滤需要继续排查。
 */
static int ipcam_shell_get_pacer(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaOutputPacerStats stats = {0};
    MediaOutputStats output_stats = {0};
    MediaOutputPacerClientStats *client = NULL;
    char *reply = NULL;
    size_t offset = 0;
    int output_idx = 0;
    int client_idx = 0;
    int ret = MEDIA_OK;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_pacer failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return MEDIA_ERR_INVALID_PARAM;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=getPacer\n");

    for (output_idx = 0; output_idx < ctx->output.count && output_idx < IPCAM_MAX_OUTPUTS; ++output_idx)
    {
        memset(&stats, 0, sizeof(stats));
        memset(&output_stats, 0, sizeof(output_stats));
        media_output_get_stats(&ctx->output.channels[output_idx].output, &output_stats);
        ret = media_output_get_video_pacer_stats(&ctx->output.channels[output_idx].output, &stats);
        debug_command_reply_append(reply,
                                   &offset,
                                   "%s--------PACER_OUTPUT_%d--------%s\n",
                                   (output_idx % 2 == 0) ? IPCAM_DEBUG_COLOR_BLUE : IPCAM_DEBUG_COLOR_CYAN,
                                   output_idx,
                                   IPCAM_DEBUG_COLOR_RESET);
        debug_command_reply_append(reply, &offset, "output%d_name=%s\n", output_idx, ctx->output.channels[output_idx].output.config.name ? ctx->output.channels[output_idx].output.config.name : "unknown");
        debug_command_reply_append(reply, &offset, "output%d_stream=%d\n", output_idx, ctx->output.channels[output_idx].stream_index);
        debug_command_reply_append(reply, &offset, "output%d_queue_depth=%d\n", output_idx, output_stats.queue_depth);
        debug_command_reply_append(reply, &offset, "output%d_video_queue_depth=%d\n", output_idx, output_stats.video_queue_depth);
        debug_command_reply_append(reply, &offset, "output%d_audio_queue_depth=%d\n", output_idx, output_stats.audio_queue_depth);
        debug_command_reply_append(reply, &offset, "output%d_query_ret=%d\n", output_idx, ret);
        if (ret != MEDIA_OK)
            continue;

        debug_command_reply_append(reply, &offset, "output%d_pacer_mode=%d\n", output_idx, stats.mode);
        debug_command_reply_append(reply, &offset, "output%d_pacing_rate_bps=%d\n", output_idx, stats.pacing_rate_bps);
        debug_command_reply_append(reply, &offset, "output%d_total_client_count=%d\n", output_idx, stats.total_client_count);
        debug_command_reply_append(reply, &offset, "output%d_reported_client_count=%d\n", output_idx, stats.reported_client_count);

        for (client_idx = 0; client_idx < stats.reported_client_count &&
                             client_idx < MEDIA_OUTPUT_PACER_STATS_MAX_CLIENTS;
             ++client_idx)
        {
            client = &stats.clients[client_idx];
            debug_command_reply_append(reply, &offset, "output%d_client%d_ip=%s\n", output_idx, client_idx, client->client_ip);
            debug_command_reply_append(reply, &offset, "output%d_client%d_rtp_port=%d\n", output_idx, client_idx, client->client_rtp_port);
            debug_command_reply_append(reply, &offset, "output%d_client%d_transport=%d\n", output_idx, client_idx, client->transport);
            debug_command_reply_append(reply, &offset, "output%d_client%d_rate_bps=%d\n", output_idx, client_idx, client->rate_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_packet_count=%" PRIu64 "\n", output_idx, client_idx, client->packet_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_byte_count=%" PRIu64 "\n", output_idx, client_idx, client->byte_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_sleep_count=%" PRIu64 "\n", output_idx, client_idx, client->sleep_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_total_sleep_us=%" PRIu64 "\n", output_idx, client_idx, client->total_sleep_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_packet_bytes=%u\n", output_idx, client_idx, client->last_packet_bytes);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_sleep_us=%u\n", output_idx, client_idx, client->last_sleep_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_interval_us=%u\n", output_idx, client_idx, client->last_interval_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_bps=%" PRIu64 "\n", output_idx, client_idx, client->last_window_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_bps=%" PRIu64 "\n", output_idx, client_idx, client->max_window_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_current_window_bps=%" PRIu64 "\n", output_idx, client_idx, client->current_window_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_bytes=%" PRIu64 "\n", output_idx, client_idx, client->last_window_bytes);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_packets=%u\n", output_idx, client_idx, client->last_window_packets);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_elapsed_us=%" PRIu64 "\n", output_idx, client_idx, client->last_window_elapsed_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_bytes=%" PRIu64 "\n", output_idx, client_idx, client->max_window_bytes);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_packets=%u\n", output_idx, client_idx, client->max_window_packets);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_elapsed_us=%" PRIu64 "\n", output_idx, client_idx, client->max_window_elapsed_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_reset_count=%" PRIu64 "\n", output_idx, client_idx, client->reset_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_reason=%u\n", output_idx, client_idx, client->last_reset_reason);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_lag_us=%" PRIu64 "\n", output_idx, client_idx, client->last_reset_lag_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_now_us=%" PRIu64 "\n", output_idx, client_idx, client->last_reset_now_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_next_send_ts_us=%" PRIu64 "\n", output_idx, client_idx, client->last_reset_next_send_ts_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_window_bytes=%" PRIu64 "\n", output_idx, client_idx, client->last_reset_window_bytes);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_window_packets=%u\n", output_idx, client_idx, client->last_reset_window_packets);
        }
    }

    return MEDIA_OK;
}

/**
 * @brief 处理 getRtpRate 调试命令，查看 RTSP 视频 RTP 发送窗口码率。
 *
 * 该命令复用 RTSP server 内部的 RTP 包级统计。pacer 关闭时只统计不等待，
 * pacer 开启时同时统计等待情况，用于对比 100ms 窗口峰值是否被削平。
 */
static int ipcam_shell_get_rtp_rate(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaOutputPacerStats stats = {0};
    MediaOutputStats output_stats = {0};
    MediaOutputPacerClientStats *client = NULL;
    char *reply = NULL;
    size_t offset = 0;
    int output_idx = 0;
    int client_idx = 0;
    int ret = MEDIA_OK;

    (void)input;
    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_get_rtp_rate failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return MEDIA_ERR_INVALID_PARAM;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=getRtpRate\n");

    for (output_idx = 0; output_idx < ctx->output.count && output_idx < IPCAM_MAX_OUTPUTS; ++output_idx)
    {
        memset(&stats, 0, sizeof(stats));
        memset(&output_stats, 0, sizeof(output_stats));
        media_output_get_stats(&ctx->output.channels[output_idx].output, &output_stats);
        ret = media_output_get_video_pacer_stats(&ctx->output.channels[output_idx].output, &stats);

        debug_command_reply_append(reply,
                                   &offset,
                                   "%s--------RTP_RATE_OUTPUT_%d--------%s\n",
                                   (output_idx % 2 == 0) ? IPCAM_DEBUG_COLOR_GREEN : IPCAM_DEBUG_COLOR_YELLOW,
                                   output_idx,
                                   IPCAM_DEBUG_COLOR_RESET);
        debug_command_reply_append(reply, &offset, "output%d_name=%s\n", output_idx, ctx->output.channels[output_idx].output.config.name ? ctx->output.channels[output_idx].output.config.name : "unknown");
        debug_command_reply_append(reply, &offset, "output%d_stream=%d\n", output_idx, ctx->output.channels[output_idx].stream_index);
        debug_command_reply_append(reply, &offset, "output%d_queue_depth=%d\n", output_idx, output_stats.queue_depth);
        debug_command_reply_append(reply, &offset, "output%d_video_queue_depth=%d\n", output_idx, output_stats.video_queue_depth);
        debug_command_reply_append(reply, &offset, "output%d_audio_queue_depth=%d\n", output_idx, output_stats.audio_queue_depth);
        debug_command_reply_append(reply, &offset, "output%d_query_ret=%d\n", output_idx, ret);
        if (ret != MEDIA_OK)
            continue;

        debug_command_reply_append(reply, &offset, "output%d_pacer_mode=%d\n", output_idx, stats.mode);
        debug_command_reply_append(reply, &offset, "output%d_pacing_rate_bps=%d\n", output_idx, stats.pacing_rate_bps);
        debug_command_reply_append(reply, &offset, "output%d_total_client_count=%d\n", output_idx, stats.total_client_count);
        debug_command_reply_append(reply, &offset, "output%d_reported_client_count=%d\n", output_idx, stats.reported_client_count);

        for (client_idx = 0; client_idx < stats.reported_client_count && client_idx < MEDIA_OUTPUT_PACER_STATS_MAX_CLIENTS; ++client_idx)
        {
            client = &stats.clients[client_idx];
            debug_command_reply_append(reply, &offset, "%s--------RTP_RATE_OUTPUT_%d_CLIENT_%d--------%s\n",
                                       IPCAM_DEBUG_COLOR_CYAN,
                                       output_idx,
                                       client_idx,
                                       IPCAM_DEBUG_COLOR_RESET);
            debug_command_reply_append(reply, &offset, "output%d_client%d_ip=%s\n", output_idx, client_idx, client->client_ip);
            debug_command_reply_append(reply, &offset, "output%d_client%d_rtp_port=%d\n", output_idx, client_idx, client->client_rtp_port);
            debug_command_reply_append(reply, &offset, "output%d_client%d_transport=%d\n", output_idx, client_idx, client->transport);
            debug_command_reply_append(reply, &offset, "output%d_client%d_packet_count=%" PRIu64 "\n", output_idx, client_idx, client->packet_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_byte_count=%" PRIu64 "\n", output_idx, client_idx, client->byte_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_bps=%" PRIu64 "\n", output_idx, client_idx, client->last_window_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_current_window_bps=%" PRIu64 "\n", output_idx, client_idx, client->current_window_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_bps=%" PRIu64 "\n", output_idx, client_idx, client->max_window_bps);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_bytes=%" PRIu64 "\n", output_idx, client_idx, client->last_window_bytes);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_packets=%u\n", output_idx, client_idx, client->last_window_packets);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_window_elapsed_us=%" PRIu64 "\n", output_idx, client_idx, client->last_window_elapsed_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_bytes=%" PRIu64 "\n", output_idx, client_idx, client->max_window_bytes);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_packets=%u\n", output_idx, client_idx, client->max_window_packets);
            debug_command_reply_append(reply, &offset, "output%d_client%d_max_window_elapsed_us=%" PRIu64 "\n", output_idx, client_idx, client->max_window_elapsed_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_sleep_count=%" PRIu64 "\n", output_idx, client_idx, client->sleep_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_total_sleep_us=%" PRIu64 "\n", output_idx, client_idx, client->total_sleep_us);
            debug_command_reply_append(reply, &offset, "output%d_client%d_reset_count=%" PRIu64 "\n", output_idx, client_idx, client->reset_count);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_reason=%u\n", output_idx, client_idx, client->last_reset_reason);
            debug_command_reply_append(reply, &offset, "output%d_client%d_last_reset_lag_us=%" PRIu64 "\n", output_idx, client_idx, client->last_reset_lag_us);
        }
    }

    return MEDIA_OK;
}

/**
 * @description: 处理 setAdaptPolicy 调试命令，运行期打开或关闭亮度/网络两个子策略。
 *
 * 用法：
 * setAdaptPolicy light 0/1      开关环境亮度调帧率策略。
 * setAdaptPolicy network 0/1    开关 RTCP/队列反馈调编码参数策略。
 * setAdaptPolicy pacing 0/1     开关 RTCP/队列反馈生成的 RTP pacing 下发。
 */
static int ipcam_shell_set_adapt_policy(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    char policy[32] = {0};
    char value[32] = {0};
    char *reply = NULL;
    size_t offset = 0;
    int enabled = 0;
    int parsed = 0;

    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_set_adapt_policy failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=setAdaptPolicy\n");

    parsed = input ? sscanf(input, "%31s %31s", policy, value) : 0;
    if (parsed != 2 || ipcam_debug_parse_enable_value(value, &enabled) != 0)
    {
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=invalid input\n");
        debug_command_reply_append(reply, &offset, "usage=setAdaptPolicy <light|network|pacing> <0|1|on|off>\n");
        return -1;
    }

    if (strcmp(policy, "light") == 0 || strcmp(policy, "light_fps") == 0 || strcmp(policy, "scene") == 0)
    {
        ctx->config.policy.light_fps.enabled = enabled;
        debug_command_reply_append(reply, &offset, "ret=0\n");
        debug_command_reply_append(reply, &offset, "light_fps_enabled=%d\n", ctx->config.policy.light_fps.enabled);
        debug_command_reply_append(reply, &offset, "network_encode_enabled=%d\n", ctx->config.policy.network_encode.enabled);
        debug_command_reply_append(reply, &offset, "network_pacing_enabled=%d\n", ctx->config.policy.network_encode.pacing_enabled);
        LOG_WARN("[ADAPTIVE_CONTROL] shell set light_fps enabled=%d", enabled);
        return 0;
    }
    if (strcmp(policy, "network") == 0 || strcmp(policy, "network_encode") == 0 || strcmp(policy, "rtcp") == 0)
    {
        ctx->config.policy.network_encode.enabled = enabled;
        debug_command_reply_append(reply, &offset, "ret=0\n");
        debug_command_reply_append(reply, &offset, "light_fps_enabled=%d\n", ctx->config.policy.light_fps.enabled);
        debug_command_reply_append(reply, &offset, "network_encode_enabled=%d\n", ctx->config.policy.network_encode.enabled);
        debug_command_reply_append(reply, &offset, "network_pacing_enabled=%d\n", ctx->config.policy.network_encode.pacing_enabled);
        LOG_WARN("[ADAPTIVE_CONTROL] shell set network_encode enabled=%d", enabled);
        return 0;
    }
    if (strcmp(policy, "pacing") == 0 || strcmp(policy, "rtp_pacing") == 0 || strcmp(policy, "pacer") == 0)
    {
        ctx->config.policy.network_encode.pacing_enabled = enabled;
        debug_command_reply_append(reply, &offset, "ret=0\n");
        debug_command_reply_append(reply, &offset, "light_fps_enabled=%d\n", ctx->config.policy.light_fps.enabled);
        debug_command_reply_append(reply, &offset, "network_encode_enabled=%d\n", ctx->config.policy.network_encode.enabled);
        debug_command_reply_append(reply, &offset, "network_pacing_enabled=%d\n", ctx->config.policy.network_encode.pacing_enabled);
        debug_command_reply_append(reply, &offset, "note=pacing takes effect on next ipcam loop\n");
        LOG_WARN("[ADAPTIVE_CONTROL] shell set network pacing enabled=%d", enabled);
        return 0;
    }

    debug_command_reply_append(reply, &offset, "ret=-1\n");
    debug_command_reply_append(reply, &offset, "error=unknown policy %s\n", policy);
    debug_command_reply_append(reply, &offset, "supported=light,network,pacing\n");
    return -1;
}

/**
 * @description: 处理 injectRtcp 调试命令，向指定码流注入模拟 RTCP 网络反馈。
 *
 * 用法：
 * injectRtcp <stream_idx> <fraction_lost> <rtt_ms> <jitter>
 */
static int ipcam_shell_inject_rtcp(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaAdaptNetworkState *network = NULL;
    char *reply = NULL;
    size_t offset = 0;
    int parsed = 0;
    int stream_idx = 0;
    int fraction_lost = 0;
    int rtt_ms = 0;
    int jitter = 0;

    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_inject_rtcp failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=injectRtcp\n");

    parsed = input ? sscanf(input, "%d %d %d %d", &stream_idx, &fraction_lost, &rtt_ms, &jitter) : 0;
    if (parsed != 4 ||
        stream_idx < 0 || stream_idx >= ctx->config.video.stream_count || stream_idx >= IPCAM_MAX_STREAMS ||
        fraction_lost < 0 || fraction_lost > 255 ||
        rtt_ms < 0 ||
        jitter < 0)
    {
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=invalid input\n");
        debug_command_reply_append(reply, &offset, "usage=injectRtcp <stream_idx> <fraction_lost 0-255> <rtt_ms> <jitter>\n");
        return -1;
    }

    network = &ctx->policy.adaptive.stream_network[stream_idx];
    if (ctx->metrics.lock_ready)
        pthread_mutex_lock(&ctx->metrics.lock);
    network->rtcp_fraction_lost = (uint8_t)fraction_lost;
    network->rtcp_rtt_ms = (uint32_t)rtt_ms;
    network->rtcp_jitter = (uint32_t)jitter;
    network->last_rtcp_feedback_ts_us = ipcam_debug_now_us();
    if (ctx->metrics.lock_ready)
        pthread_mutex_unlock(&ctx->metrics.lock);

    debug_command_reply_append(reply, &offset, "ret=0\n");
    debug_command_reply_append(reply, &offset, "stream_idx=%d\n", stream_idx);
    debug_command_reply_append(reply, &offset, "rtcp_fraction_lost=%d\n", fraction_lost);
    debug_command_reply_append(reply, &offset, "rtcp_rtt_ms=%d\n", rtt_ms);
    debug_command_reply_append(reply, &offset, "rtcp_jitter=%d\n", jitter);
    debug_command_reply_append(reply, &offset, "note=policy will consume injected values on next evaluation tick\n");
    LOG_WARN("[ADAPTIVE_CONTROL] shell inject rtcp stream=%d loss=%d rtt=%d jitter=%d",
             stream_idx,
             fraction_lost,
             rtt_ms,
             jitter);
    return 0;
}

/**
 * @description: 处理 clearRtcp 调试命令，清空指定码流或全部码流的 RTCP 指标。
 *
 * 用法：
 * clearRtcp <stream_idx|all>
 */
static int ipcam_shell_clear_rtcp(void *user_data, const char *input, char *output)
{
    IpCam *ctx = NULL;
    MediaAdaptNetworkState *network = NULL;
    char target[32] = {0};
    char *end = NULL;
    char *reply = NULL;
    size_t offset = 0;
    long stream_value = 0;
    int stream_idx = 0;
    int begin_stream = 0;
    int end_stream = 0;

    if (!user_data || !output)
    {
        LOG_ERROR("ipcam_shell_clear_rtcp failed: invalid argument user_data=%p output=%p",
                  user_data,
                  (void *)output);
        return -1;
    }

    ctx = (IpCam *)user_data;
    reply = output;
    reply[0] = '\0';
    debug_command_reply_append(reply, &offset, "cmd=clearRtcp\n");

    if (!input || sscanf(input, "%31s", target) != 1)
    {
        debug_command_reply_append(reply, &offset, "ret=-1\n");
        debug_command_reply_append(reply, &offset, "error=missing input\n");
        debug_command_reply_append(reply, &offset, "usage=clearRtcp <stream_idx|all>\n");
        return -1;
    }

    if (strcmp(target, "all") == 0)
    {
        begin_stream = 0;
        end_stream = ctx->config.video.stream_count;
    }
    else
    {
        errno = 0;
        stream_value = strtol(target, &end, 10);
        if (errno != 0 || end == target || (end && end[0] != '\0') ||
            stream_value < 0 || stream_value >= ctx->config.video.stream_count ||
            stream_value >= IPCAM_MAX_STREAMS)
        {
            debug_command_reply_append(reply, &offset, "ret=-1\n");
            debug_command_reply_append(reply, &offset, "error=invalid stream index\n");
            debug_command_reply_append(reply, &offset, "usage=clearRtcp <stream_idx|all>\n");
            return -1;
        }
        begin_stream = (int)stream_value;
        end_stream = begin_stream + 1;
    }

    if (ctx->metrics.lock_ready)
        pthread_mutex_lock(&ctx->metrics.lock);
    for (stream_idx = begin_stream; stream_idx < end_stream && stream_idx < IPCAM_MAX_STREAMS; ++stream_idx)
    {
        network = &ctx->policy.adaptive.stream_network[stream_idx];
        network->rtcp_fraction_lost = 0;
        network->rtcp_rtt_ms = 0;
        network->rtcp_jitter = 0;
        network->rtcp_jitter_ms = 0;
        network->last_rtcp_feedback_ts_us = 0;
        network->pending_state = IPCAM_NETWORK_GOOD;
        network->pending_state_count = 0;
    }
    if (ctx->metrics.lock_ready)
        pthread_mutex_unlock(&ctx->metrics.lock);

    debug_command_reply_append(reply, &offset, "ret=0\n");
    debug_command_reply_append(reply, &offset, "begin_stream=%d\n", begin_stream);
    debug_command_reply_append(reply, &offset, "end_stream=%d\n", end_stream);
    debug_command_reply_append(reply, &offset, "note=policy will return to queue-depth-only network judgement on next evaluation tick\n");
    LOG_WARN("[ADAPTIVE_CONTROL] shell clear rtcp target=%s begin=%d end=%d",
             target,
             begin_stream,
             end_stream);
    return 0;
}

/**
 * @brief 解析调试命令的码流名称及其后续参数。
 * @param[in] ctx 网关上下文。
 * @param[in,out] input 输入参数，成功时指向剩余参数。
 * @param[in] default_main 允许缺省时选 main。
 * @return 启用的码流索引，或负的错误码。
 */
static int image_command_stream(const IpCam *ctx, const char **input, int default_main)
{
    const char *start = *input ? *input : "";
    const char *name = NULL;
    size_t length = 0;
    int index = 0;

    while (isspace((unsigned char)*start))
        ++start;
    length = strcspn(start, " \t");
    *input = start + length;
    while (isspace((unsigned char)**input))
        ++*input;
    if (!length && default_main)
    {
        start = "main";
        length = 4;
    }
    for (index = 0; index < ctx->config.video.stream_count; ++index)
    {
        name = ctx->config.video.streams[index].name;
        if (name && strlen(name) == length && strncmp(start, name, length) == 0)
            return ctx->video.streams[index].enabled ? index : MEDIA_ERR_NOT_READY;
    }
    return MEDIA_ERR_NOT_FOUND;
}

/**
 * @brief 解析 OSD 开关或本次更新的键值。
 * @param[in] input setOsd 的码流名之后的参数。
 * @param[out] update 更新字段值。
 * @param[out] fields 已提供字段的位图。
 * @return 解析结果。
 */
static MediaResult parse_osd_update(const char *input, ImageOsdConfig *update, unsigned *fields)
{
    static const struct {
        const char *name;
        size_t offset;
        unsigned field;
    } keys[] = {
        {"enable", offsetof(ImageOsdConfig, enable), IMAGE_OSD_ENABLE},
        {"time_enable", offsetof(ImageOsdConfig, time_enable), IMAGE_OSD_TIME},
        {"x", offsetof(ImageOsdConfig, x), IMAGE_OSD_X},
        {"y", offsetof(ImageOsdConfig, y), IMAGE_OSD_Y},
        {"scale", offsetof(ImageOsdConfig, scale), IMAGE_OSD_SCALE},
        {"background", offsetof(ImageOsdConfig, background), IMAGE_OSD_BACKGROUND}
    };
    size_t length = 0;
    size_t key_length = 0;
    size_t index = 0;
    const char *equal = NULL;
    char *end = NULL;
    long number = 0;

    if (strcmp(input, "on") == 0 || strcmp(input, "off") == 0)
    {
        update->enable = strcmp(input, "on") == 0;
        *fields = IMAGE_OSD_ENABLE;
        return MEDIA_OK;
    }
    while (*input)
    {
        /* text 位于末尾，保留文本内的空格。 */
        if (strncmp(input, "text=", 5) == 0)
        {
            length = strlen(input + 5);
            if (length >= sizeof(update->text))
                return MEDIA_ERR_INVALID_PARAM;
            memcpy(update->text, input + 5, length + 1);
            *fields |= IMAGE_OSD_TEXT;
            return MEDIA_OK;
        }
        length = strcspn(input, " \t");
        equal = memchr(input, '=', length);
        if (!equal)
            return MEDIA_ERR_INVALID_PARAM;
        key_length = (size_t)(equal - input);
        for (index = 0; index < sizeof(keys) / sizeof(keys[0]); ++index)
            if (strlen(keys[index].name) == key_length &&
                strncmp(input, keys[index].name, key_length) == 0)
                break;
        if (index == sizeof(keys) / sizeof(keys[0]) || (*fields & keys[index].field))
            return MEDIA_ERR_INVALID_PARAM;
        errno = 0;
        number = strtol(equal + 1, &end, 10);
        if (errno != 0 || end == equal + 1 || end != input + length ||
            number < 0 || number > INT_MAX)
            return MEDIA_ERR_INVALID_PARAM;
        *(int *)((char *)update + keys[index].offset) = (int)number;
        *fields |= keys[index].field;
        input += length;
        while (isspace((unsigned char)*input))
            ++input;
    }
    return *fields ? MEDIA_OK : MEDIA_ERR_INVALID_PARAM;
}

/**
 * @brief 提交指定码流的 OSD 运行期配置。
 * @param[in] user_data 网关上下文。
 * @param[in] input 码流名称及 on、off 或键值。
 * @param[out] output 调试命令回复。
 * @return MEDIA_OK 表示已接收，生效状态由 getOsd 查询。
 */
static int ipcam_shell_set_osd(void *user_data, const char *input, char *output)
{
    IpCam *ctx = user_data;
    ImageOsdConfig update = {0};
    uint64_t version = 0;
    unsigned fields = 0;
    size_t offset = 0;
    int stream = image_command_stream(ctx, &input, 0);
    MediaResult result = stream < 0 ? (MediaResult)stream : parse_osd_update(input, &update, &fields);

    if (result == MEDIA_OK && !ipcam_is_running(ctx))
        result = MEDIA_ERR_STOPPED;
    if (result == MEDIA_OK)
        result = image_process_set_osd(ctx->image_process, stream, &update, fields, &version);
    if (result == MEDIA_OK)
        debug_command_reply_append(output, &offset, "result=accepted version=%" PRIu64 "\n", version);
    else
    {
        LOG_WARN("setOsd rejected stream=%d fields=0x%x result=%d", stream, fields, result);
        debug_command_reply_append(output, &offset, "result=error ret=%d%s\n", result,
                                   result == MEDIA_ERR_UNSUPPORTED ? " reason=rga_osd_unavailable" : "");
    }
    return result;
}

/**
 * @brief 按运行状态和显示配置分段输出指定码流的 OSD 信息。
 * @param[in] user_data 网关上下文。
 * @param[in] input 码流名称。
 * @param[out] output 调试命令回复。
 * @return 查询结果。
 */
static int ipcam_shell_get_osd(void *user_data, const char *input, char *output)
{
    IpCam *ctx = user_data;
    ImageOsdStatus status = {0};
    const char *backend_note = "未知后端状态";
    size_t offset = 0;
    int stream = image_command_stream(ctx, &input, 0);
    MediaResult result = stream < 0 ? (MediaResult)stream : MEDIA_OK;

    if (result == MEDIA_OK)
        result = *input ? MEDIA_ERR_INVALID_PARAM :
                 image_process_get_osd(ctx->image_process, stream, &status);
    if (result != MEDIA_OK)
    {
        LOG_WARN("getOsd failed stream=%d result=%d", stream, result);
        debug_command_reply_append(output, &offset, "result=error ret=%d\n", result);
        return result;
    }
    /* 将后端状态码解释为当前处理结果，区分合成失败与编码失败。 */
    if (strcmp(status.backend, "off") == 0)
        backend_note = "OSD 已关闭";
    else if (strcmp(status.backend, "rga") == 0)
        backend_note = "RGA 硬件叠加已生效";
    else if (strcmp(status.backend, "rga_error") == 0)
        backend_note = "RGA 合成失败";
    else if (strcmp(status.backend, "mpp_error") == 0)
        backend_note = "MPP 编码失败";

    ipcam_debug_append_section(output, &offset, IPCAM_DEBUG_COLOR_CYAN, "OSD_STATUS");
    debug_command_reply_append(output, &offset,
                               "  %-15s = %-10s  # 码流名称\n"
                               "  %-15s = %-10s  # %s\n"
                               "  %-15s = %-10" PRIu64 "  # 已生效的配置版本\n"
                               "  %-15s = %-10" PRIu64 "  # 待生效的版本，0 表示无\n"
                               "  %-15s = %-10" PRIu64 "  # 最近记录的失败版本，0 表示无\n",
                               "stream", ctx->config.video.streams[stream].name,
                               "backend", status.backend, backend_note,
                               "applied_version", status.applied_version,
                               "pending_version", status.pending_version,
                               "failed_version", status.failed_version);
    ipcam_debug_append_section(output, &offset, IPCAM_DEBUG_COLOR_GREEN, "OSD_CONFIG");
    debug_command_reply_append(output, &offset,
                               "  %-15s = %-10d  # OSD 开关，0 关闭，1 开启\n"
                               "  %-15s = %-10d  # 时间显示，0 隐藏，1 显示\n"
                               "  %-15s = %-10d  # 文字起点横坐标，单位像素\n"
                               "  %-15s = %-10d  # 文字起点纵坐标，单位像素\n"
                               "  %-15s = %-10d  # 字体放大倍数\n"
                               "  %-15s = %-10d  # 背景样式，0 透明，1 黑底\n"
                               "  %-15s = %-10s  # 静态文字\n",
                               "enable", status.config.enable,
                               "time_enable", status.config.time_enable,
                               "x", status.config.x,
                               "y", status.config.y,
                               "scale", status.config.scale,
                               "background", status.config.background,
                               "text", status.config.text[0] ? status.config.text : "(empty)");
    return MEDIA_OK;
}

/**
 * @brief 抓取指定码流的下一帧并写入 JPEG。
 * @param[in] user_data 网关上下文。
 * @param[in] input 可选码流名称和输出路径。
 * @param[out] output 调试命令回复。
 * @return 抓图结果。
 */
static int ipcam_shell_snapshot(void *user_data, const char *input, char *output)
{
    IpCam *ctx = user_data;
    ImageSnapshotResult snapshot = {0};
    const IpCamStreamConfig *config = NULL;
    size_t offset = 0;
    int stream = image_command_stream(ctx, &input, 1);
    MediaResult result = stream < 0 ? (MediaResult)stream : MEDIA_OK;

    if (result == MEDIA_OK && !ipcam_is_running(ctx))
        result = MEDIA_ERR_STOPPED;
    if (result == MEDIA_OK)
    {
        config = &ctx->config.video.streams[stream];
        result = image_process_snapshot(ctx->image_process, stream, config->name, input,
                                         config->width, config->height, &snapshot);
    }
    if (result != MEDIA_OK)
    {
        LOG_WARN("snapshot failed stream=%d result=%d", stream, result);
        debug_command_reply_append(output, &offset, "result=error ret=%d\n", result);
        return result;
    }
    debug_command_reply_append(output, &offset,
                               "result=ok stream=%s size=%dx%d bytes=%zu encode_us=%" PRIu64
                               " frame_id=%" PRIu64 " osd_version=%" PRIu64 " path=%s\n",
                               config->name, snapshot.width, snapshot.height, snapshot.jpeg_size,
                               snapshot.encode_us, snapshot.frame_id, snapshot.osd_version, snapshot.path);
    return MEDIA_OK;
}

/**
 * @brief 注册 ipcam 相关 shell 调试命令。
 * @param[in,out] ctx 网关上下文。
 * @return 0 成功，-1 失败。
 */
int ipcam_debug_register_debug_commands(IpCam *ctx)
{
    static const struct {
        const char *name;
        const char *description;
        DebugCommandHandler handler;
    } commands[] = {
        {"getStatus", "- 查看采集、编码和各输出通道的运行统计", ipcam_shell_get_status},
        {"getCapability", "- 查看视频能力与当前码流组合的校验结果", ipcam_shell_get_capability},
        {"getFps", "- 查看当前设定帧率、目标帧率和切换状态", ipcam_shell_get_fps},
        {"setFps", "<15|30|60|auto> - 设置采集帧率档位或恢复自动控制", ipcam_shell_set_fps},
        {"setBitrate", "<stream_id> <Mbps|auto> - 设置指定码流码率或恢复自动控制", ipcam_shell_set_bitrate},
        {"setOsd", "<stream> <on|off|key=value ...> - 提交 OSD 配置", ipcam_shell_set_osd},
        {"getOsd", "<stream> - 查询 OSD 配置、版本及实际后端", ipcam_shell_get_osd},
        {"snapshot", "[stream] [path] - 抓取指定码流的 JPEG", ipcam_shell_snapshot},
        {"getIsp", "- 查看 ISP 和自动曝光运行状态", ipcam_shell_get_isp},
        {"getAdapt", "- 查看场景、网络与发送节奏的自适应状态", ipcam_shell_get_adapt},
        {"getRecord", "- 查看本地录像状态、覆盖模式和写入统计", ipcam_shell_get_record},
        {"setRecord", "<on|off|auto> - 开始录像、收片停止或恢复配置策略", ipcam_shell_set_record},
        {"getConfig", "- 查看当前生效的配置与协议输出绑定", ipcam_shell_get_config},
        {"getEncoder", "- 查看各路编码器当前运行参数", ipcam_shell_get_encoder},
        {"getPacer", "- 查看各路输出的发送节奏与队列统计", ipcam_shell_get_pacer},
        {"getRtpRate", "- 查看各路输出的 RTP 发送统计", ipcam_shell_get_rtp_rate},
        {"setAdaptPolicy", "<light|network|pacing> <on|off|1|0> - 设置指定自适应策略", ipcam_shell_set_adapt_policy},
        {"injectRtcp", "<stream_idx> <fraction_lost 0-255> <rtt_ms> <jitter> - 注入调试用 RTCP 统计", ipcam_shell_inject_rtcp},
        {"clearRtcp", "<stream_idx|all> - 清除指定码流或所有码流的 RTCP 调试状态", ipcam_shell_clear_rtcp},
    };
    size_t i = 0;
    int result = 0;

    if (!ctx)
    {
        LOG_ERROR("ipcam_debug_register_debug_commands failed: ctx is NULL");
        return -1;
    }
    for (i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
    {
        result = regDebugCmdWithDescription(commands[i].name, commands[i].description, commands[i].handler, ctx);
        if (result != MEDIA_OK)
        {
            LOG_ERROR("ipcam_debug_register_debug_commands failed: command=%s ret=%d", commands[i].name, result);
            return -1;
        }
    }

    return 0;
}
