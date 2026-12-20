/**
 * @file audioEncoderFactory.cpp
 * @brief 适配 G.711、AAC 和 Opus 后端，并按已校验的配置创建编码器。
 */
#include "audioEncoderInternal.h"

#include "codecs/aacEncoder.h"
#include "codecs/g711Encoder.h"
#include "codecs/opusEncoder.h"
#include "logger.h"

#include <new>

namespace rkmedia {
namespace {

/** 清空输出视图，避免编码失败或 AAC 暂无输出时遗留上一帧数据。 */
void resetOutput(AudioEncoderOutput *output, uint64_t pts_us, MediaCodecType codec)
{
    if (!output)
        return;
    output->data = NULL;
    output->size = 0;
    output->pts_us = pts_us;
    output->codec = codec;
}

/**
 * @description: 使用现有 G711 C 编码器实现统一接口。
 */
class G711AudioEncoderAdapter : public AudioEncoder {
public:
    G711AudioEncoderAdapter() : ctx_() {}

    ~G711AudioEncoderAdapter()
    {
        g711_encoder_deinit(&ctx_);
    }

    int initialize(const AudioEncoderConfig &config)
    {
        G711EncoderConfig native_config = {};

        if (config.codec != MEDIA_CODEC_G711A && config.codec != MEDIA_CODEC_G711U) {
            LOG_ERROR("G711AudioEncoderAdapter initialize failed: unsupported codec=%d", config.codec);
            return -1;
        }
        native_config.mode = (config.codec == MEDIA_CODEC_G711U)
                                 ? G711_ENCODER_MODE_ULAW
                                 : G711_ENCODER_MODE_ALAW;
        native_config.sample_rate = config.sample_rate;
        native_config.channels = config.encoder_channels;
        native_config.max_samples_per_frame = config.max_samples_per_frame;
        if (g711_encoder_init(&ctx_, &native_config) != 0) {
            LOG_ERROR("G711AudioEncoderAdapter initialize failed: rate=%d channels=%d max_samples=%d codec=%d",
                      config.sample_rate,
                      config.encoder_channels,
                      config.max_samples_per_frame,
                      config.codec);
            return -1;
        }
        return 0;
    }

    MediaCodecType codec() const
    {
        return (ctx_.config.mode == G711_ENCODER_MODE_ULAW) ? MEDIA_CODEC_G711U : MEDIA_CODEC_G711A;
    }

    int sampleRate() const
    {
        return ctx_.config.sample_rate;
    }

    int channels() const
    {
        return ctx_.config.channels;
    }

    int encode(const int16_t *pcm,
               int samples_per_channel,
               uint64_t pts_us,
               AudioEncoderOutput *output)
    {
        const uint8_t *data = NULL;
        size_t size = 0;
        MediaCodecType output_codec = MEDIA_CODEC_NONE;

        if (!output) {
            LOG_ERROR("G711AudioEncoderAdapter encode failed: output is NULL");
            return -1;
        }
        resetOutput(output, pts_us, codec());
        if (g711_encoder_encode_s16le(&ctx_, pcm, samples_per_channel,
                                      &data, &size, &output_codec) != 0) {
            LOG_ERROR("G711AudioEncoderAdapter encode failed: pcm=%p samples=%d pts=%llu",
                      static_cast<const void *>(pcm),
                      samples_per_channel,
                      static_cast<unsigned long long>(pts_us));
            return -1;
        }
        output->data = data;
        output->size = size;
        output->pts_us = pts_us;
        output->codec = output_codec;
        return 0;
    }

private:
    G711EncoderCtx ctx_;
};

/**
 * @description: 使用现有 AAC C 编码器实现统一接口，并保留其 PCM 缓存和 PTS 语义。
 */
class AacAudioEncoderAdapter : public AudioEncoder {
public:
    AacAudioEncoderAdapter() : ctx_() {}

    ~AacAudioEncoderAdapter()
    {
        aac_encoder_deinit(&ctx_);
    }

    int initialize(const AudioEncoderConfig &config)
    {
        AacEncoderConfig native_config = {};

        if (config.codec != MEDIA_CODEC_AAC) {
            LOG_ERROR("AacAudioEncoderAdapter initialize failed: unsupported codec=%d", config.codec);
            return -1;
        }
        native_config.sample_rate = config.sample_rate;
        native_config.channels = config.encoder_channels;
        native_config.bitrate = config.aac.bitrate;
        native_config.object_type = config.aac.object_type;
        native_config.max_samples_per_frame = config.max_samples_per_frame;
        if (aac_encoder_init(&ctx_, &native_config) != 0) {
            LOG_ERROR("AacAudioEncoderAdapter initialize failed: rate=%d channels=%d bitrate=%d object_type=%d max_samples=%d",
                      config.sample_rate,
                      config.encoder_channels,
                      config.aac.bitrate,
                      static_cast<int>(config.aac.object_type),
                      config.max_samples_per_frame);
            return -1;
        }
        return 0;
    }

    MediaCodecType codec() const
    {
        return MEDIA_CODEC_AAC;
    }

    int sampleRate() const
    {
        return ctx_.config.sample_rate;
    }

    int channels() const
    {
        return ctx_.config.channels;
    }

    int encode(const int16_t *pcm,
               int samples_per_channel,
               uint64_t pts_us,
               AudioEncoderOutput *output)
    {
        const uint8_t *data = NULL;
        size_t size = 0;
        uint64_t output_pts_us = pts_us;
        MediaCodecType output_codec = MEDIA_CODEC_NONE;

        if (!output) {
            LOG_ERROR("AacAudioEncoderAdapter encode failed: output is NULL");
            return -1;
        }
        resetOutput(output, pts_us, codec());
        if (aac_encoder_encode_s16le(&ctx_, pcm, samples_per_channel, pts_us,
                                     &data, &size, &output_pts_us, &output_codec) != 0) {
            LOG_ERROR("AacAudioEncoderAdapter encode failed: pcm=%p samples=%d pts=%llu",
                      static_cast<const void *>(pcm),
                      samples_per_channel,
                      static_cast<unsigned long long>(pts_us));
            return -1;
        }
        output->data = data;
        output->size = size;
        output->pts_us = output_pts_us;
        output->codec = output_codec;
        return 0;
    }

    int drain(AudioEncoderOutput *output) override
    {
        return aac_encoder_drain(&ctx_, &output->data, &output->size, &output->pts_us, &output->codec);
    }

    /** @brief 在恢复 AAC 编码时清除旧输入，并让下一批 PCM 重新确定 PTS。 */
    int resetAfterGap() override
    {
        return aac_encoder_reset(&ctx_);
    }

private:
    AacEncoderCtx ctx_;
};

/**
 * @description: 使用现有 Opus C ABI 适配统一接口。
 */
class OpusAudioEncoderAdapter : public AudioEncoder {
public:
    OpusAudioEncoderAdapter() : ctx_() {}

    ~OpusAudioEncoderAdapter()
    {
        opus_audio_encoder_deinit(&ctx_);
    }

    int initialize(const AudioEncoderConfig &config)
    {
        OpusEncoderConfig native_config = {};

        if (config.codec != MEDIA_CODEC_OPUS) {
            LOG_ERROR("OpusAudioEncoderAdapter initialize failed: unsupported codec=%d", config.codec);
            return -1;
        }
        native_config.sample_rate = config.sample_rate;
        native_config.channels = config.encoder_channels;
        native_config.bitrate = config.opus.bitrate;
        native_config.complexity = config.opus.complexity;
        native_config.enable_vbr = config.opus.enable_vbr;
        native_config.enable_fec = config.opus.enable_fec;
        native_config.enable_dtx = config.opus.enable_dtx;
        native_config.packet_loss_percent = config.opus.packet_loss_percent;
        native_config.application = config.opus.application;
        native_config.max_packet_bytes = config.opus.max_packet_bytes;
        if (opus_audio_encoder_init(&ctx_, &native_config) != 0) {
            LOG_ERROR("OpusAudioEncoderAdapter initialize failed: rate=%d channels=%d bitrate=%d complexity=%d",
                      config.sample_rate,
                      config.encoder_channels,
                      config.opus.bitrate,
                      config.opus.complexity);
            return -1;
        }
        return 0;
    }

    MediaCodecType codec() const
    {
        return MEDIA_CODEC_OPUS;
    }

    int sampleRate() const
    {
        return ctx_.config.sample_rate;
    }

    int channels() const
    {
        return ctx_.config.channels;
    }

    int encode(const int16_t *pcm,
               int samples_per_channel,
               uint64_t pts_us,
               AudioEncoderOutput *output)
    {
        const uint8_t *data = NULL;
        size_t size = 0;
        MediaCodecType output_codec = MEDIA_CODEC_NONE;

        if (!output) {
            LOG_ERROR("OpusAudioEncoderAdapter encode failed: output is NULL");
            return -1;
        }
        resetOutput(output, pts_us, codec());
        if (opus_audio_encoder_encode_s16le(&ctx_, pcm, samples_per_channel,
                                            &data, &size, &output_codec) != 0) {
            LOG_ERROR("OpusAudioEncoderAdapter encode failed: pcm=%p samples=%d pts=%llu",
                      static_cast<const void *>(pcm),
                      samples_per_channel,
                      static_cast<unsigned long long>(pts_us));
            return -1;
        }
        output->data = data;
        output->size = size;
        output->pts_us = pts_us;
        output->codec = output_codec;
        return 0;
    }

private:
    OpusEncoderCtx ctx_;
};

} // namespace

/**
 * @description: 创建具体适配器、完成底层编码器初始化，并以统一接口返回。
 */
std::unique_ptr<AudioEncoder> createAudioEncoder(const AudioEncoderConfig &normalized)
{
    std::unique_ptr<AudioEncoder> result;
    G711AudioEncoderAdapter *g711_encoder = NULL;
    AacAudioEncoderAdapter *aac_encoder = NULL;
    OpusAudioEncoderAdapter *opus_encoder = NULL;

    /* 先按编码格式选择适配器，再初始化“格式 + 参数”唯一确定的编码器实例。 */
    if (normalized.codec == MEDIA_CODEC_G711A || normalized.codec == MEDIA_CODEC_G711U) {
        g711_encoder = new (std::nothrow) G711AudioEncoderAdapter();
        if (!g711_encoder) {
            LOG_ERROR("createAudioEncoder failed: allocate G711 adapter codec=%d", normalized.codec);
            return std::unique_ptr<AudioEncoder>();
        }
        if (g711_encoder->initialize(normalized) != 0) {
            LOG_ERROR("createAudioEncoder failed: initialize G711 adapter codec=%d", normalized.codec);
            delete g711_encoder;
            return std::unique_ptr<AudioEncoder>();
        }
        result.reset(g711_encoder);
    } else if (normalized.codec == MEDIA_CODEC_AAC) {
        aac_encoder = new (std::nothrow) AacAudioEncoderAdapter();
        if (!aac_encoder) {
            LOG_ERROR("createAudioEncoder failed: allocate AAC adapter");
            return std::unique_ptr<AudioEncoder>();
        }
        if (aac_encoder->initialize(normalized) != 0) {
            LOG_ERROR("createAudioEncoder failed: initialize AAC adapter");
            delete aac_encoder;
            return std::unique_ptr<AudioEncoder>();
        }
        result.reset(aac_encoder);
    } else if (normalized.codec == MEDIA_CODEC_OPUS) {
        opus_encoder = new (std::nothrow) OpusAudioEncoderAdapter();
        if (!opus_encoder) {
            LOG_ERROR("createAudioEncoder failed: allocate Opus adapter");
            return std::unique_ptr<AudioEncoder>();
        }
        if (opus_encoder->initialize(normalized) != 0) {
            LOG_ERROR("createAudioEncoder failed: initialize Opus adapter");
            delete opus_encoder;
            return std::unique_ptr<AudioEncoder>();
        }
        result.reset(opus_encoder);
    } else {
        LOG_ERROR("createAudioEncoder failed: unsupported normalized codec=%d", normalized.codec);
        return std::unique_ptr<AudioEncoder>();
    }
    return result;
}

} // namespace rkmedia
