/**
 * @file audioEncoder.cpp
 * @brief 实现 audioEncoder.h 的 C 接口，转交编码组管理器执行。
 */
#include "audioEncoder.h"

#include "audioEncoderManager.h"
#include "logger.h"

#include <new>

/** @brief 由 C 接口管理生命周期的编码管理器句柄。 */
struct AudioEncoderManagerHandle {
    rkmedia::AudioEncoderManager manager;
};

static rkmedia::AudioEncoderConfig make_cpp_config(const AudioEncoderParams *params)
{
    rkmedia::AudioEncoderConfig config;

    if (!params)
    {
        LOG_ERROR("make_cpp_config failed: params is NULL");
        return config;
    }

    config.codec = params->codec;
    config.sample_rate = params->sample_rate;
    config.encoder_channels = params->channels;
    config.max_samples_per_frame = params->max_samples_per_frame;
    config.capture_channel_index = params->input_channel;
    /* codec 是联合体的判别字段，只读取当前编码格式对应的专用参数。 */
    if (params->codec == MEDIA_CODEC_AAC) {
        config.aac.bitrate = params->codec_params.aac.bitrate;
        config.aac.object_type = params->codec_params.aac.object_type;
    } else if (params->codec == MEDIA_CODEC_OPUS) {
        config.opus.bitrate = params->codec_params.opus.bitrate;
        config.opus.complexity = params->codec_params.opus.complexity;
        config.opus.enable_vbr = params->codec_params.opus.enable_vbr;
        config.opus.enable_fec = params->codec_params.opus.enable_fec;
        config.opus.enable_dtx = params->codec_params.opus.enable_dtx;
        config.opus.packet_loss_percent = params->codec_params.opus.packet_loss_percent;
        config.opus.application = params->codec_params.opus.application;
        config.opus.max_packet_bytes = params->codec_params.opus.max_packet_bytes;
    }
    return config;
}

static void fill_c_params(const rkmedia::AudioEncoderConfig &config,
                          AudioEncoderParams *params)
{
    if (!params)
        return;
    params->codec = config.codec;
    params->sample_rate = config.sample_rate;
    params->channels = config.encoder_channels;
    params->max_samples_per_frame = config.max_samples_per_frame;
    params->input_channel = config.capture_channel_index;
    /* 只回填当前编码格式真正生效的私有参数，避免调用方误读无关默认值。 */
    if (config.codec == MEDIA_CODEC_AAC) {
        params->codec_params.aac.bitrate = config.aac.bitrate;
        params->codec_params.aac.object_type = config.aac.object_type;
    } else if (config.codec == MEDIA_CODEC_OPUS) {
        params->codec_params.opus.bitrate = config.opus.bitrate;
        params->codec_params.opus.complexity = config.opus.complexity;
        params->codec_params.opus.enable_vbr = config.opus.enable_vbr;
        params->codec_params.opus.enable_fec = config.opus.enable_fec;
        params->codec_params.opus.enable_dtx = config.opus.enable_dtx;
        params->codec_params.opus.packet_loss_percent = config.opus.packet_loss_percent;
        params->codec_params.opus.application = config.opus.application;
        params->codec_params.opus.max_packet_bytes = config.opus.max_packet_bytes;
    }
}

extern "C" int audio_encoder_manager_create(AudioEncoderManagerHandle **handle)
{
    AudioEncoderManagerHandle *created = NULL;

    if (!handle) {
        LOG_ERROR("audio_encoder_manager_create failed: handle is NULL");
        return -1;
    }
    *handle = NULL;
    created = new (std::nothrow) AudioEncoderManagerHandle();
    if (!created) {
        LOG_ERROR("audio_encoder_manager_create failed: allocate manager handle");
        return -1;
    }
    *handle = created;
    return 0;
}

extern "C" void audio_encoder_manager_destroy(AudioEncoderManagerHandle *handle)
{
    delete handle;
}

extern "C" int audio_encoder_manager_register(AudioEncoderManagerHandle *handle,
                                                const AudioEncoderParams *params,
                                                AudioEncoderRuntimeGroupId *group_id,
                                                int *reused)
{
    rkmedia::AudioEncoderConfig config;
    rkmedia::AudioEncoderGroupRegistration registration;

    if (!handle || !params || !group_id || !reused) {
        LOG_ERROR("audio_encoder_manager_register failed: handle=%p params=%p group_id=%p reused=%p",
                  static_cast<void *>(handle),
                  static_cast<const void *>(params),
                  static_cast<void *>(group_id),
                  static_cast<void *>(reused));
        return -1;
    }
    *group_id = AUDIO_ENCODER_INVALID_GROUP_ID;
    *reused = 0;
    config = make_cpp_config(params);
    if (handle->manager.registerGroup(config, &registration) != 0) {
        LOG_ERROR("audio_encoder_manager_register failed: codec=%d rate=%d channels=%d",
                  params->codec,
                  params->sample_rate,
                  params->channels);
        return -1;
    }
    *group_id = registration.group_id;
    *reused = registration.reused ? 1 : 0;
    return 0;
}

extern "C" size_t audio_encoder_manager_group_count(const AudioEncoderManagerHandle *handle)
{
    if (!handle) {
        LOG_ERROR("audio_encoder_manager_group_count failed: handle is NULL");
        return 0;
    }
    return handle->manager.groupCount();
}

extern "C" int audio_encoder_manager_group_at(const AudioEncoderManagerHandle *handle,
                                                size_t index,
                                                AudioEncoderRuntimeGroupId *group_id,
                                                AudioEncoderParams *params)
{
    const rkmedia::AudioEncoderConfig *config = NULL;
    rkmedia::AudioEncoderGroupId cpp_group_id = rkmedia::kInvalidAudioEncoderGroupId;

    if (!handle || !group_id || !params) {
        LOG_ERROR("audio_encoder_manager_group_at failed: handle=%p index=%zu group_id=%p params=%p",
                  static_cast<const void *>(handle),
                  index,
                  static_cast<void *>(group_id),
                  static_cast<void *>(params));
        return -1;
    }
    *group_id = AUDIO_ENCODER_INVALID_GROUP_ID;
    *params = AudioEncoderParams();
    if (handle->manager.groupAt(index, &cpp_group_id, &config) != 0 || !config) {
        LOG_ERROR("audio_encoder_manager_group_at failed: lookup index=%zu", index);
        return -1;
    }
    *group_id = cpp_group_id;
    fill_c_params(*config, params);
    return 0;
}

extern "C" int audio_encoder_manager_encode(AudioEncoderManagerHandle *handle,
                                              AudioEncoderRuntimeGroupId group_id,
                                              const AudioEncoderPcmInput *input,
                                              AudioEncoderOutput *output)
{
    if (!handle || !input || !input->data || input->samples_per_channel <= 0 ||
        input->sample_rate <= 0 || input->channels <= 0 || !output) {
        LOG_ERROR("audio_encoder_manager_encode failed: handle=%p group_id=%llu input=%p pcm=%p samples=%d rate=%d channels=%d output=%p",
                  static_cast<void *>(handle),
                  static_cast<unsigned long long>(group_id),
                  static_cast<const void *>(input),
                  input ? static_cast<const void *>(input->data) : NULL,
                  input ? input->samples_per_channel : 0,
                  input ? input->sample_rate : 0,
                  input ? input->channels : 0,
                  static_cast<void *>(output));
        return -1;
    }
    *output = AudioEncoderOutput();
    if (handle->manager.encode(group_id, *input, output) != 0) {
        LOG_ERROR("audio_encoder_manager_encode failed: group_id=%llu samples=%d pts=%llu",
                  static_cast<unsigned long long>(group_id),
                  input->samples_per_channel,
                  static_cast<unsigned long long>(input->pts_us));
        return -1;
    }
    return 0;
}

/** @brief 通知指定编码组下一批 PCM 来自新的连续采集区间。 */
extern "C" int audio_encoder_manager_reset_after_gap(AudioEncoderManagerHandle *handle,
                                                      AudioEncoderRuntimeGroupId group_id)
{
    if (!handle) {
        LOG_ERROR("audio_encoder_manager_reset_after_gap failed: handle is NULL group_id=%llu",
                  static_cast<unsigned long long>(group_id));
        return -1;
    }
    return handle->manager.resetAfterGap(group_id);
}

/** @description: 从指定编码组提取一个编码包，输出视图的有效期与 encode 相同。 */
extern "C" int audio_encoder_manager_drain(AudioEncoderManagerHandle *handle,
                                           AudioEncoderRuntimeGroupId group_id,
                                           AudioEncoderOutput *output)
{
    if (!handle || !output) {
        LOG_ERROR("audio_encoder_manager_drain failed: invalid handle or output");
        return -1;
    }
    *output = AudioEncoderOutput();
    return handle->manager.drain(group_id, output);
}
