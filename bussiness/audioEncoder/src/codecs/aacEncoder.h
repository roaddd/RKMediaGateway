/**
 * @file aacEncoder.h
 * @brief FDK-AAC 编码上下文及 PCM 提交、AAC 访问单元提取接口。
 */
#ifndef __AAC_ENCODER_H__
#define __AAC_ENCODER_H__

#include <stddef.h>
#include <stdint.h>

#include "audioEncoder.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int sample_rate;             /* 输入 PCM 采样率。 */
    int channels;                /* 输入声道数，支持 mono/stereo。 */
    int bitrate;                 /* AAC 目标码率，单位 bit/s。 */
    AudioEncoderAacObjectType object_type; /* AAC Audio Object Type。 */
    int max_samples_per_frame;   /* 单批 PCM 允许提交的最大每声道样本数。 */
} AacEncoderConfig;

typedef struct {
    AacEncoderConfig config;     /* 归一化后的编码配置。 */
    void *handle;                /* 具体 AAC 后端句柄，当前支持 FDK-AAC。 */
    uint8_t *out_buffer;         /* 编码器持有的复用缓冲区，保存当前 AAC 码流。 */
    size_t out_capacity;         /* AAC 码流缓冲区容量，单位为字节。 */
    int16_t *pcm_buffer;         /* 尚未被 FDK 消费的交错 PCM。 */
    size_t pcm_count;            /* 已缓存的采样总数，包含所有声道。 */
    size_t pcm_capacity;         /* PCM 缓冲的采样容量，包含所有声道。 */
    int encoder_frame_samples;   /* FDK 约定的每个 AAC 帧的每声道样本数，AAC-LC 默认 1024。 */
    uint64_t first_pts_us;       /* 首批输入 PCM 的起始 PTS。 */
    uint64_t output_samples;     /* 已输出的 AAC 帧覆盖的每声道样本总数，用于计算下一帧 PTS。 */
    int has_first_pts;           /* first_pts_us 是否有效。 */
    int initialized;             /* 编码器是否已初始化。 */
} AacEncoderCtx;

/**
 * @description: 初始化 AAC 编码器。当前真实编码后端为 FDK-AAC，输出 raw AAC access unit，供 RTSP MPEG4-GENERIC 发送。
 */
int aac_encoder_init(AacEncoderCtx *ctx, const AacEncoderConfig *config);

/**
 * @brief 丢弃上一段 PCM 和编码历史，下一批输入将建立新的 PTS 基准。
 * @param ctx 已初始化且由当前编码线程独占的 AAC 上下文。
 * @return 0 表示成功，-1 表示重置失败。
 */
int aac_encoder_reset(AacEncoderCtx *ctx);

/**
 * @brief 追加一批交错 S16LE PCM，并尝试输出一个 AAC 访问单元。
 * @details samples_per_channel 是每声道样本数。未被 FDK 消费的样本保存在上下文。
 *          只提交一次本批 PCM。若得到输出，可调用 aac_encoder_drain() 继续提取。
 * @note out_size 是压缩码流的字节数。out_data 指向编码器复用的缓冲区，
 *       下一次编码或提取前须用完这段数据，异步发送时应先复制。
 */
int aac_encoder_encode_s16le(AacEncoderCtx *ctx,
                             const int16_t *pcm,
                             int samples_per_channel,
                             uint64_t pts_us,
                             const uint8_t **out_data,
                             size_t *out_size,
                             uint64_t *out_pts_us,
                             MediaCodecType *out_codec);

/**
 * @brief 使用上下文中已缓存的 PCM，提取最多一个 AAC 访问单元。
 * @details out_size 为 0 表示当前没有可返回的码流，例如 PCM 尚未凑齐一帧。
 *          out_data 仍指向编码器复用的缓冲区，输出数据的生命周期同编码接口。
 */
int aac_encoder_drain(AacEncoderCtx *ctx,
                      const uint8_t **out_data,
                      size_t *out_size,
                      uint64_t *out_pts_us,
                      MediaCodecType *out_codec);

/**
 * @description: 释放 AAC 编码器资源。
 */
void aac_encoder_deinit(AacEncoderCtx *ctx);

#ifdef __cplusplus
}
#endif

#endif
