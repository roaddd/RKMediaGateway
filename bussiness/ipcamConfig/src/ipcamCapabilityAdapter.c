/**
 * @file ipcamCapabilityAdapter.c
 * @brief IpCam 视频配置到全局视频编码能力需求的转换实现。
 */

#include "ipcamCapabilityAdapter.h"

#include "logger.h"

#include <string.h>

/**
 * @brief 把网关码流配置转换为 capability 模块的通用需求数组。
 *
 * 转换时保留原始码流下标和 enabled 状态，使能力模块返回的
 * rejected_stream_index 能够直接对应 IpCam 的 stream 下标。
 */
static MediaResult build_video_requirements(
    const IpCamVideoConfig *video_config,
    MediaVideoEncodeRequirement *requirements,
    size_t requirement_capacity,
    size_t *requirement_count)
{
    int stream_index = 0;

    if (!video_config || !requirements || !requirement_count)
    {
        LOG_ERROR("build_video_requirements failed: invalid argument config=%p requirements=%p count=%p",
                  (const void *)video_config,
                  (void *)requirements,
                  (void *)requirement_count);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (video_config->stream_count < 0 ||
        video_config->stream_count > IPCAM_MAX_STREAMS ||
        (size_t)video_config->stream_count > requirement_capacity)
    {
        LOG_ERROR("build_video_requirements failed: stream_count=%d capacity=%lu",
                  video_config->stream_count,
                  (unsigned long)requirement_capacity);
        return MEDIA_ERR_INVALID_CONFIG;
    }

    memset(requirements, 0, requirement_capacity * sizeof(requirements[0]));
    for (stream_index = 0; stream_index < video_config->stream_count; ++stream_index)
    {
        requirements[stream_index].enabled = video_config->streams[stream_index].enabled;
        requirements[stream_index].codec = video_config->streams[stream_index].codec;
        if (requirements[stream_index].codec == MEDIA_CODEC_NONE)
            requirements[stream_index].codec = MEDIA_CODEC_H264;
        requirements[stream_index].width = video_config->streams[stream_index].width;
        requirements[stream_index].height = video_config->streams[stream_index].height;
        requirements[stream_index].fps = video_config->streams[stream_index].fps;
    }

    *requirement_count = (size_t)video_config->stream_count;
    return MEDIA_OK;
}

/**
 * @brief 按各流实际编码评估单路限制和共享编码预算。
 * @param video_config 视频配置，含启用状态和每路编码类型。
 * @param[out] capability 用于报告的能力条目，包含 HEVC 时采用 HEVC 条目。
 * @param[out] validation 本次准入结果及拒绝原因。
 * @return 准入通过为 MEDIA_OK，否则返回具体错误。
 */
MediaResult ipcam_evaluate_video_capability(
    const IpCamVideoConfig *video_config,
    MediaVideoEncodeCapability *capability,
    MediaVideoCapabilityValidation *validation)
{
    MediaVideoEncodeRequirement requirements[IPCAM_MAX_STREAMS];
    size_t requirement_count = 0;
    MediaResult result = MEDIA_ERR;

    if (!video_config || !capability || !validation)
    {
        LOG_ERROR("ipcam_evaluate_video_capability failed: config=%p capability=%p validation=%p",
                  (const void *)video_config,
                  (void *)capability,
                  (void *)validation);
        return MEDIA_ERR_INVALID_PARAM;
    }

    memset(requirements, 0, sizeof(requirements));
    memset(capability, 0, sizeof(*capability));
    memset(validation, 0, sizeof(*validation));

    /* 转换实际码流集合后，交给能力模块判断单路约束及共享资源预算。 */
    result = build_video_requirements(video_config,
                                      requirements,
                                      IPCAM_MAX_STREAMS,
                                      &requirement_count);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("ipcam_evaluate_video_capability failed: build requirements result=%d",
                  result);
        return result;
    }

    /* 混合编码沿用同一资源上限，显示 HEVC 条目的置信度和已验证组合数。 */
    MediaCodecType codec = MEDIA_CODEC_H264;
    for (size_t i = 0; i < requirement_count; ++i)
    {
        if (requirements[i].enabled && requirements[i].codec == MEDIA_CODEC_H265)
            codec = MEDIA_CODEC_H265;
    }
    result = media_capability_get_video_encode(codec, capability);
    if (result != MEDIA_OK)
        return result;

    result = media_capability_validate_video_encode(requirements,
                                                    requirement_count,
                                                    validation);
    if (result != MEDIA_OK)
    {
        LOG_ERROR("ipcam_evaluate_video_capability failed: result=%d reason=%s rejected_stream=%d active_instances=%d requested_pixels_per_second=%llu limit_pixels_per_second=%llu",
                  result,
                  media_video_capability_code_string(validation->code),
                  validation->rejected_stream_index,
                  validation->active_encoder_instances,
                  (unsigned long long)validation->requested_pixels_per_second,
                  (unsigned long long)validation->limit_pixels_per_second);
    }
    return result;
}

MediaResult ipcam_evaluate_video_source_fps(
    const IpCamVideoConfig *video_config,
    int source_index,
    int target_fps,
    MediaVideoEncodeCapability *capability,
    MediaVideoCapabilityValidation *validation)
{
    IpCamVideoConfig candidate_config = {0};
    MediaResult result = MEDIA_ERR;
    int stream_index = 0;
    int matched_stream_count = 0;

    if (!video_config || !capability || !validation || source_index < 0 || target_fps <= 0)
    {
        LOG_ERROR("ipcam_evaluate_video_source_fps failed: config=%p source=%d target_fps=%d capability=%p validation=%p",
                  (const void *)video_config,
                  source_index,
                  target_fps,
                  (void *)capability,
                  (void *)validation);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (video_config->stream_count < 0 || video_config->stream_count > IPCAM_MAX_STREAMS)
    {
        LOG_ERROR("ipcam_evaluate_video_source_fps failed: invalid stream_count=%d",
                  video_config->stream_count);
        return MEDIA_ERR_INVALID_CONFIG;
    }

    candidate_config = *video_config;
    /* 同一采集源绑定的启用码流必须作为一个候选组合同时切换和校验。 */
    for (stream_index = 0; stream_index < candidate_config.stream_count; ++stream_index)
    {
        if (!candidate_config.streams[stream_index].enabled ||
            candidate_config.streams[stream_index].source_index != source_index)
        {
            continue;
        }
        candidate_config.streams[stream_index].fps = target_fps;
        ++matched_stream_count;
    }
    if (matched_stream_count == 0)
    {
        LOG_ERROR("ipcam_evaluate_video_source_fps failed: no enabled stream for source=%d",
                  source_index);
        return MEDIA_ERR_NOT_FOUND;
    }

    result = ipcam_evaluate_video_capability(&candidate_config,
                                                      capability,
                                                      validation);
    return result;
}
