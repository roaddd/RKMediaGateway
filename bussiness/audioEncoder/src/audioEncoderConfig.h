/**
 * @file audioEncoderConfig.h
 * @brief 音频编码模块内部的配置类型与归一化接口。
 */
#ifndef __AUDIO_ENCODER_CONFIG_H__
#define __AUDIO_ENCODER_CONFIG_H__

#include "audioEncoder.h"

namespace rkmedia {

/** @description: AAC 编码器私有参数。 */
struct AudioEncoderAacOptions {
    int bitrate;                            /* 目标码率，单位 bit/s。 */
    AudioEncoderAacObjectType object_type; /* AAC Audio Object Type。 */

    AudioEncoderAacOptions()
        : bitrate(32000),
          object_type(AUDIO_ENCODER_AAC_OBJECT_TYPE_LC)
    {
    }
};

/** @description: Opus 编码器私有参数。 */
struct AudioEncoderOpusOptions {
    int bitrate;             /* 目标码率，单位 bit/s。 */
    int complexity;          /* 编码复杂度，范围 0..10。 */
    int enable_vbr;          /* 是否启用 VBR。 */
    int enable_fec;          /* 是否启用带内 FEC。 */
    int enable_dtx;          /* 是否启用 DTX。 */
    int packet_loss_percent; /* 预期丢包率，范围 0..100。 */
    AudioEncoderOpusApplication application; /* Opus 内容与时延优化模式。 */
    int max_packet_bytes;    /* 单个 Opus packet 的最大输出缓冲字节数。 */

    AudioEncoderOpusOptions()
        : bitrate(24000),
          complexity(6),
          enable_vbr(1),
          enable_fec(1),
          enable_dtx(0),
          packet_loss_percent(10),
          application(AUDIO_ENCODER_OPUS_APPLICATION_INVALID),
          max_packet_bytes(4000)
    {
    }
};

/**
 * @description: 统一音频编码器创建参数。
 *
 * codec 决定实际创建的适配器。公共参数描述 PCM 输入格式，aac/opus 仅在选择
 * 对应编码格式时生效。结构体可以使用零初始化，具体默认值由现有编码器归一化。
 */
struct AudioEncoderConfig {
    MediaCodecType codec;          /* G711A、G711U、AAC 或 Opus。 */
    int sample_rate;               /* PCM 输入采样率。 */
    int encoder_channels;          /* 送入编码器并写入码流的目标通道数。 */
    int max_samples_per_frame;     /* 单次输入的每通道最大采样数。 */
    int capture_channel_index;     /* 单声道编码时选择的采集 PCM 通道下标。 */
    AudioEncoderAacOptions aac;    /* AAC 私有参数。 */
    AudioEncoderOpusOptions opus;  /* Opus 私有参数。 */

    AudioEncoderConfig()
        : codec(MEDIA_CODEC_NONE),
          sample_rate(0),
          encoder_channels(1),
          max_samples_per_frame(0),
          capture_channel_index(0),
          aac(),
          opus()
    {
    }
};

/** @description: 将缺省参数转换为确定值，并校验编码格式和参数组合。 */
int normalizeAudioEncoderConfig(const AudioEncoderConfig &config,
                                AudioEncoderConfig *normalized);

} // namespace rkmedia

#endif
