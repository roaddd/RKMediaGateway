/**
 * @file audioEncoderConfig.cpp
 * @brief 集中校验音频编码参数并补齐缺省值。
 */
#include "audioEncoderConfig.h"

#include "logger.h"

namespace rkmedia {
namespace {

const int kDefaultG711SampleRate = 8000;
const int kDefaultG711MaxSamples = 320;
const int kDefaultAacSampleRate = 8000;
const int kDefaultAacMaxSamples = 1024;
const int kDefaultAacBitrate = 32000;
const AudioEncoderAacObjectType kDefaultAacObjectType = AUDIO_ENCODER_AAC_OBJECT_TYPE_LC;
const int kDefaultOpusSampleRate = 48000;
const int kDefaultOpusBitrate = 24000;
const int kDefaultOpusComplexity = 6;
const int kDefaultOpusPacketLossPercent = 10;
const int kDefaultOpusPacketBytes = 4000;

bool isSupportedOpusSampleRate(int sample_rate)
{
    return sample_rate == 8000 || sample_rate == 12000 || sample_rate == 16000 ||
           sample_rate == 24000 || sample_rate == 48000;
}

bool isSupportedOpusApplication(AudioEncoderOpusApplication application)
{
    return application == AUDIO_ENCODER_OPUS_APPLICATION_VOIP ||
           application == AUDIO_ENCODER_OPUS_APPLICATION_AUDIO ||
           application == AUDIO_ENCODER_OPUS_APPLICATION_RESTRICTED_LOW_DELAY;
}

bool isSupportedAacObjectType(AudioEncoderAacObjectType object_type)
{
    return object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_LC ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_HE ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_LD ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_HE_V2 ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_ELD;
}

} // namespace

/**
 * @description: 将各编码器原有的缺省规则集中到统一接口，并校验公共参数组合。
 */
int normalizeAudioEncoderConfig(const AudioEncoderConfig &config,
                                AudioEncoderConfig *normalized)
{
    AudioEncoderConfig result;

    if (!normalized) {
        LOG_ERROR("normalizeAudioEncoderConfig failed: normalized is NULL codec=%d", config.codec);
        return -1;
    }
    result = config;
    if (result.codec != MEDIA_CODEC_G711A && result.codec != MEDIA_CODEC_G711U &&
        result.codec != MEDIA_CODEC_AAC && result.codec != MEDIA_CODEC_OPUS) {
        LOG_ERROR("normalizeAudioEncoderConfig failed: unsupported codec=%d", result.codec);
        return -1;
    }
    if (result.encoder_channels <= 0)
        result.encoder_channels = 1;

    /* mono 编码需要保留输入声道选择；stereo 输入不执行单声道选择。 */
    if (result.encoder_channels == 1) {
        if (result.capture_channel_index < 0)
            result.capture_channel_index = 0;
    } else {
        result.capture_channel_index = -1;
    }

    if (result.codec == MEDIA_CODEC_G711A || result.codec == MEDIA_CODEC_G711U) {
        if (result.sample_rate <= 0)
            result.sample_rate = kDefaultG711SampleRate;
        if (result.max_samples_per_frame <= 0)
            result.max_samples_per_frame = kDefaultG711MaxSamples;
        if (result.encoder_channels != 1) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: G711 requires mono channels=%d", result.encoder_channels);
            return -1;
        }
    } else if (result.codec == MEDIA_CODEC_AAC) {
        if (result.sample_rate <= 0)
            result.sample_rate = kDefaultAacSampleRate;
        if (result.max_samples_per_frame <= 0)
            result.max_samples_per_frame = kDefaultAacMaxSamples;
        if (result.aac.bitrate <= 0)
            result.aac.bitrate = kDefaultAacBitrate;
        if (result.aac.object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_INVALID)
            result.aac.object_type = kDefaultAacObjectType;
        if (!isSupportedAacObjectType(result.aac.object_type)) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: unsupported AAC object_type=%d",
                      static_cast<int>(result.aac.object_type));
            return -1;
        }
        if (result.encoder_channels != 1 && result.encoder_channels != 2) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: AAC channels=%d expected=1..2", result.encoder_channels);
            return -1;
        }
    } else {
        if (result.sample_rate <= 0)
            result.sample_rate = kDefaultOpusSampleRate;
        if (result.opus.bitrate <= 0)
            result.opus.bitrate = kDefaultOpusBitrate;
        if (result.opus.complexity < 0 || result.opus.complexity > 10)
            result.opus.complexity = kDefaultOpusComplexity;
        if (result.opus.application == AUDIO_ENCODER_OPUS_APPLICATION_INVALID)
            result.opus.application = AUDIO_ENCODER_OPUS_APPLICATION_VOIP;
        if (result.opus.max_packet_bytes <= 0)
            result.opus.max_packet_bytes = kDefaultOpusPacketBytes;
        result.opus.enable_vbr = result.opus.enable_vbr ? 1 : 0;
        result.opus.enable_fec = result.opus.enable_fec ? 1 : 0;
        result.opus.enable_dtx = result.opus.enable_dtx ? 1 : 0;
        /* Opus 不使用公共最大输入采样数，帧长由每次 encode 的合法时长决定。 */
        result.max_samples_per_frame = 0;
        if (!isSupportedOpusSampleRate(result.sample_rate)) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: unsupported Opus sample_rate=%d", result.sample_rate);
            return -1;
        }
        if (!isSupportedOpusApplication(result.opus.application)) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: unsupported Opus application=%d",
                      static_cast<int>(result.opus.application));
            return -1;
        }
        if (result.encoder_channels != 1 && result.encoder_channels != 2) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: Opus channels=%d expected=1..2", result.encoder_channels);
            return -1;
        }
        if (result.opus.packet_loss_percent < 0 || result.opus.packet_loss_percent > 100) {
            LOG_ERROR("normalizeAudioEncoderConfig failed: Opus packet_loss_percent=%d expected=0..100",
                      result.opus.packet_loss_percent);
            return -1;
        }
    }

    *normalized = result;
    return 0;
}

} // namespace rkmedia
