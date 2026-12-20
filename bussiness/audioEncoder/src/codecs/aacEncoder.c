/**
 * @file aacEncoder.c
 * @brief 将任意批次的 S16LE PCM 按 FDK-AAC 的帧长编码为原始 AAC 访问单元。
 * @details 本模块保留未交给 FDK 的 PCM，并按输出帧覆盖的采样数生成时间戳。
 *          输入批次大小由采集链路决定，AAC 帧长由 FDK 的编码配置决定。
 */
#include "aacEncoder.h"

#include "logger.h"

#include <stdlib.h>
#include <string.h>

#include <aacenc_lib.h>

#define AAC_DEFAULT_SAMPLE_RATE 8000
#define AAC_DEFAULT_CHANNELS 1
#define AAC_DEFAULT_BITRATE 32000
#define AAC_DEFAULT_OBJECT_TYPE AUDIO_ENCODER_AAC_OBJECT_TYPE_LC
#define AAC_DEFAULT_MAX_SAMPLES 1024
#define AAC_DEFAULT_OUT_CAPACITY 4096

/**
 * @description: 归一化 AAC 配置，为调用方未填写或填写为非正数的字段补齐默认值。
 * @param dst 输出的完整配置，函数返回后每个字段都有明确值。
 * @param src 调用方配置；允许为 NULL，此时全部使用默认值。
 */
static void normalize_aac_config(AacEncoderConfig *dst, const AacEncoderConfig *src)
{
    /* 先清零再复制，保证 src 为空时也不会残留未初始化数据。 */
    memset(dst, 0, sizeof(*dst));
    if (src)
        *dst = *src;

    /* 每个字段独立补默认值，调用方只需要设置关心的编码参数。 */
    if (dst->sample_rate <= 0)
        dst->sample_rate = AAC_DEFAULT_SAMPLE_RATE;
    if (dst->channels <= 0)
        dst->channels = AAC_DEFAULT_CHANNELS;
    if (dst->bitrate <= 0)
        dst->bitrate = AAC_DEFAULT_BITRATE;
    if (dst->object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_INVALID)
        dst->object_type = AAC_DEFAULT_OBJECT_TYPE;
    if (dst->max_samples_per_frame <= 0)
        dst->max_samples_per_frame = AAC_DEFAULT_MAX_SAMPLES;
}

/**
 * @description: 将业务层声道数转换成 FDK-AAC 的声道模式。
 * @param channels 已校验的声道数，只允许 1 或 2。
 * @return 单声道返回 MODE_1，双声道返回 MODE_2。
 */
static CHANNEL_MODE aac_channel_mode(int channels)
{
    return (channels == 2) ? MODE_2 : MODE_1;
}

/**
 * @description: 校验项目枚举是否属于当前 AAC 编码模块支持的 Audio Object Type。
 */
static int aac_object_type_is_supported(AudioEncoderAacObjectType object_type)
{
    return object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_LC ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_HE ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_LD ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_HE_V2 ||
           object_type == AUDIO_ENCODER_AAC_OBJECT_TYPE_ELD;
}

/**
 * @description: 统一检查 FDK-AAC 初始化阶段的返回值并记录失败步骤。
 * @param step 当前执行的 FDK-AAC 操作名称，用于定位初始化失败位置。
 * @param err FDK-AAC 返回的错误码。
 * @return AACENC_OK 返回 0，否则打印错误并返回 -1。
 */
static int aac_check_fdk(const char *step, AACENC_ERROR err)
{
    if (err != AACENC_OK)
    {
        LOG_ERROR("aac_encoder_init failed: %s err=0x%x", step, (unsigned)err);
        return -1;
    }
    return 0;
}

/**
 * @description: 创建并配置 FDK-AAC 编码器，准备可复用的编码输出缓冲区。
 */
int aac_encoder_init(AacEncoderCtx *ctx, const AacEncoderConfig *config)
{
    AacEncoderConfig normalized = {0};
    HANDLE_AACENCODER handle = NULL;
    AACENC_InfoStruct info = {0};
    size_t max_pcm_frames = 0;

    /* 1. 校验上下文并归一化调用方配置。 */
    if (!ctx)
    {
        LOG_ERROR("aac_encoder_init failed: ctx is NULL");
        return -1;
    }
    memset(ctx, 0, sizeof(*ctx));
    normalize_aac_config(&normalized, config);

    if (normalized.channels != 1 && normalized.channels != 2)
    {
        LOG_ERROR("aac_encoder_init failed: unsupported channels=%d", normalized.channels);
        return -1;
    }
    if (!aac_object_type_is_supported(normalized.object_type))
    {
        LOG_ERROR("aac_encoder_init failed: unsupported object_type=%d", (int)normalized.object_type);
        return -1;
    }

    /* 2. 创建指定声道数的 FDK-AAC 编码器实例，并立即交由 ctx 管理失败清理。 */
    if (aac_check_fdk("aacEncOpen", aacEncOpen(&handle, 0, (UINT)normalized.channels)) != 0)
        return -1;
    ctx->handle = handle;

    /*
     * 3. 配置编码格式和码流参数。
     * RTSP 使用 MPEG4-GENERIC/RFC3640 发送 AAC，RTP 负载应是 raw AAC access unit，
     * 因此选择 TT_MP4_RAW，不附加 ADTS 头；SDP config 由输出模块根据
     * object_type/sample_rate/channels 生成。
     */
    if (aac_check_fdk("AACENC_AOT", aacEncoder_SetParam(handle, AACENC_AOT, (UINT)normalized.object_type)) != 0 ||
        aac_check_fdk("AACENC_SAMPLERATE", aacEncoder_SetParam(handle, AACENC_SAMPLERATE, (UINT)normalized.sample_rate)) != 0 ||
        aac_check_fdk("AACENC_CHANNELMODE", aacEncoder_SetParam(handle, AACENC_CHANNELMODE, (UINT)aac_channel_mode(normalized.channels))) != 0 ||
        aac_check_fdk("AACENC_CHANNELORDER", aacEncoder_SetParam(handle, AACENC_CHANNELORDER, 1)) != 0 ||
        aac_check_fdk("AACENC_BITRATE", aacEncoder_SetParam(handle, AACENC_BITRATE, (UINT)normalized.bitrate)) != 0 ||
        aac_check_fdk("AACENC_TRANSMUX", aacEncoder_SetParam(handle, AACENC_TRANSMUX, TT_MP4_RAW)) != 0 ||
        aac_check_fdk("aacEncEncode init", aacEncEncode(handle, NULL, NULL, NULL, NULL)) != 0)
    {
        aac_encoder_deinit(ctx);
        return -1;
    }

    /*
     * 4. 查询 FDK 初始化后的帧长和码流容量。frameLength 的单位是每声道样本数，
     *    AAC-LC 默认是 1024。maxOutBufBytes 的单位是字节，用于分配压缩码流缓冲区。
     */
    if (aac_check_fdk("aacEncInfo", aacEncInfo(handle, &info)) != 0)
    {
        aac_encoder_deinit(ctx);
        return -1;
    }

    /* 5. 输出缓冲区由编码器上下文长期持有，在编码热路径中反复复用。 */
    ctx->out_capacity = (info.maxOutBufBytes > 0) ? (size_t)info.maxOutBufBytes : AAC_DEFAULT_OUT_CAPACITY;
    ctx->out_buffer = (uint8_t *)malloc(ctx->out_capacity);
    if (!ctx->out_buffer)
    {
        LOG_ERROR("aac_encoder_init failed: output buffer alloc size=%zu", ctx->out_capacity);
        aac_encoder_deinit(ctx);
        return -1;
    }

    /* PCM 缓冲区同时预留一个 AAC 帧和一批最大输入，容量统一按所有声道的样本总数计算。 */
    ctx->encoder_frame_samples = (info.frameLength > 0) ? (int)info.frameLength : 1024;
    max_pcm_frames = SIZE_MAX / sizeof(*ctx->pcm_buffer) / (size_t)normalized.channels;
    if ((size_t)ctx->encoder_frame_samples > max_pcm_frames ||
        (size_t)normalized.max_samples_per_frame > max_pcm_frames - (size_t)ctx->encoder_frame_samples)
    {
        LOG_ERROR("aac_encoder_init failed: invalid PCM capacity max_input=%d frame_samples=%d",
                  normalized.max_samples_per_frame, ctx->encoder_frame_samples);
        aac_encoder_deinit(ctx);
        return -1;
    }
    ctx->pcm_capacity = ((size_t)normalized.max_samples_per_frame + (size_t)ctx->encoder_frame_samples) *
                        (size_t)normalized.channels;
    ctx->pcm_buffer = malloc(ctx->pcm_capacity * sizeof(*ctx->pcm_buffer));
    if (!ctx->pcm_buffer)
    {
        LOG_ERROR("aac_encoder_init failed: PCM buffer alloc samples=%zu", ctx->pcm_capacity);
        aac_encoder_deinit(ctx);
        return -1;
    }

    /* 所有资源准备完成后再置 initialized，避免半初始化上下文被误用。 */
    ctx->config = normalized;
    ctx->initialized = 1;
    LOG_INFO("aac encoder init success: rate=%d channels=%d bitrate=%d object_type=%d frame_samples=%d",
             ctx->config.sample_rate,
             ctx->config.channels,
             ctx->config.bitrate,
             (int)ctx->config.object_type,
             ctx->encoder_frame_samples);
    return 0;
}

/**
 * @brief 重置 FDK 编码状态及本地 PCM 和时间戳基准。
 */
int aac_encoder_reset(AacEncoderCtx *ctx)
{
    HANDLE_AACENCODER handle = NULL;

    if (!ctx || !ctx->initialized)
    {
        LOG_ERROR("aac_encoder_reset failed: encoder is not initialized");
        return -1;
    }
    if (!ctx->has_first_pts)
        return 0;

    handle = (HANDLE_AACENCODER)ctx->handle;
    /* 使用原参数重置编码历史与内部缓存，保留已分配的外部缓冲区。 */
    if (aac_check_fdk("AACENC_CONTROL_STATE", aacEncoder_SetParam(handle, AACENC_CONTROL_STATE, AACENC_INIT_ALL)) != 0 ||
        aac_check_fdk("aacEncEncode reset", aacEncEncode(handle, NULL, NULL, NULL, NULL)) != 0)
        return -1;

    ctx->pcm_count = 0;
    ctx->first_pts_us = 0;
    ctx->output_samples = 0;
    ctx->has_first_pts = 0;
    return 0;
}

/**
 * @brief 将一批 PCM 追加到待编码缓冲区，再尝试输出一个 AAC 访问单元。
 * @param ctx 已初始化的 AAC 编码上下文。
 * @param pcm 按上下文声道数交错排列的 S16LE PCM。
 * @param samples_per_channel 本批输入的每声道样本数。
 * @param pts_us 本批 PCM 起始 PTS，单位为微秒。第一批的 PTS 用作输出基准。
 * @param out_data 输出数据指针，指向编码器复用的码流缓冲区。
 * @param out_size 输出码流字节数，0 表示本次尚无完整的 AAC 访问单元。
 * @param out_pts_us 输出 AAC 访问单元的 PTS，单位为微秒，有输出时有效。
 * @param out_codec 输出编解码类型。
 * @return 成功返回 0，参数无效、缓存空间不足或编码失败时返回 -1。
 */
int aac_encoder_encode_s16le(AacEncoderCtx *ctx,
                             const int16_t *pcm,
                             int samples_per_channel,
                             uint64_t pts_us,
                             const uint8_t **out_data,
                             size_t *out_size,
                             uint64_t *out_pts_us,
                             MediaCodecType *out_codec)
{
    size_t samples = 0;

    /* 1. 校验上下文状态、PCM 输入以及所有输出参数。 */
    if (!ctx || !ctx->initialized || !pcm || samples_per_channel <= 0 ||
        !out_data || !out_size || !out_pts_us || !out_codec)
    {
        LOG_ERROR("aac_encoder_encode_s16le failed: invalid args ctx=%p initialized=%d pcm=%p samples=%d",
                  (void *)ctx,
                  ctx ? ctx->initialized : 0,
                  (const void *)pcm,
                  samples_per_channel);
        return -1;
    }
    if (samples_per_channel > ctx->config.max_samples_per_frame)
    {
        LOG_ERROR("aac_encoder_encode_s16le failed: samples exceed max samples=%d max=%d",
                  samples_per_channel,
                  ctx->config.max_samples_per_frame);
        return -1;
    }

    /* 输入参数按每声道计数，交错 PCM 缓冲区按所有声道的样本总数计数。 */
    samples = (size_t)samples_per_channel * (size_t)ctx->config.channels;
    if (samples > ctx->pcm_capacity - ctx->pcm_count)
    {
        LOG_ERROR("aac_encoder_encode_s16le failed: PCM buffer full queued=%zu input=%zu", ctx->pcm_count, samples);
        return -1;
    }
    if (!ctx->has_first_pts)
    {
        ctx->first_pts_us = pts_us;
        ctx->has_first_pts = 1;
    }
    /*
     * 新输入接在未消费的 PCM 后面。以主流 AAC 为例，连续两批各送入 960 个单声道样本。
     * 第一批先保留，第二批追加后共 1920 个样本，够送一帧 1024 个样本给 FDK。
     */
    memcpy(ctx->pcm_buffer + ctx->pcm_count, pcm, samples * sizeof(*pcm));
    ctx->pcm_count += samples;
    return aac_encoder_drain(ctx, out_data, out_size, out_pts_us, out_codec);
}

/**
 * @brief 从已缓存的 PCM 中提取下一个原始 AAC 访问单元。
 * @details 每次调用 FDK 时最多提交一帧 PCM，按 FDK 报告的实际消费量推进缓存。
 *          一次函数调用最多返回一个访问单元，输出后可再次调用以继续提取。
 * @param ctx 已初始化的 AAC 编码上下文。
 * @param out_data 输出码流的借用指针，下次编码或提取可能覆盖其内容。
 * @param out_size 输出码流字节数，0 表示当前没有可返回的访问单元。
 * @param out_pts_us 输出 AAC 访问单元的起始 PTS，单位为微秒，有输出时有效。
 * @param out_codec 输出编解码类型。
 * @return 成功返回 0，参数或 FDK 编码结果无效时返回 -1。
 */
int aac_encoder_drain(AacEncoderCtx *ctx,
                      const uint8_t **out_data,
                      size_t *out_size,
                      uint64_t *out_pts_us,
                      MediaCodecType *out_codec)
{
    AACENC_BufDesc in_desc = {0};
    AACENC_BufDesc out_desc = {0};
    AACENC_InArgs in_args = {0};
    AACENC_OutArgs out_args = {0};
    void *in_ptr = NULL;
    void *out_ptr = NULL;
    INT in_id = IN_AUDIO_DATA;
    INT out_id = OUT_BITSTREAM_DATA;
    INT in_size = 0;
    INT in_elem_size = (INT)sizeof(int16_t);
    INT out_size_int = 0;
    INT out_elem_size = 1;

    if (!ctx || !ctx->initialized || !out_data || !out_size || !out_pts_us || !out_codec)
    {
        LOG_ERROR("aac_encoder_drain failed: invalid args");
        return -1;
    }
    *out_data = NULL;
    *out_size = 0;
    *out_pts_us = ctx->first_pts_us;
    *out_codec = MEDIA_CODEC_AAC;

    /*
     * in_ptr 指向 PCM 缓存头部，提交范围由 numInSamples 和 bufSizes 共同描述。
     * numInSamples 是一帧所需的全部声道样本数，bufSizes 是这段 PCM 的字节数。
     * 例如单声道 AAC-LC 一帧提交 1024 个 S16LE 样本，对应 2048 字节。
     * 缓存里即使还有后续 PCM，这次也只提交开头一个帧长的数据。
     */
    in_args.numInSamples = ctx->encoder_frame_samples * ctx->config.channels;
    in_size = in_args.numInSamples * in_elem_size;
    in_ptr = ctx->pcm_buffer;
    in_desc.numBufs = 1;
    in_desc.bufs = &in_ptr;
    in_desc.bufferIdentifiers = &in_id;
    in_desc.bufSizes = &in_size;
    in_desc.bufElSizes = &in_elem_size;
    /* 输出描述符给出复用缓冲区的容量，实际压缩码流大小由 numOutBytes 返回。 */
    out_size_int = (INT)ctx->out_capacity;
    out_ptr = ctx->out_buffer;
    out_desc.numBufs = 1;
    out_desc.bufs = &out_ptr;
    out_desc.bufferIdentifiers = &out_id;
    out_desc.bufSizes = &out_size_int;
    out_desc.bufElSizes = &out_elem_size;

    /*
     * 缓存至少凑齐一个 AAC 帧所需的 PCM 才调用 FDK。FDK 可以先接收样本，
     * 后续调用再产出码流。只要还有一帧可提交，就能继续尝试提取输出。
     */
    while (ctx->pcm_count >= (size_t)in_args.numInSamples)
    {
        AACENC_ERROR err = aacEncEncode((HANDLE_AACENCODER)ctx->handle, &in_desc, &out_desc, &in_args, &out_args);
        if (err != AACENC_OK || out_args.numInSamples < 0 || out_args.numInSamples > in_args.numInSamples ||
            out_args.numOutBytes < 0 || (size_t)out_args.numOutBytes > ctx->out_capacity ||
            (out_args.numInSamples == 0 && out_args.numOutBytes == 0))
        {
            LOG_ERROR("aac_encoder_drain failed: err=0x%x consumed=%d produced=%d",
                      (unsigned)err, out_args.numInSamples, out_args.numOutBytes);
            return -1;
        }

        /*
         * out_args.numInSamples 是 FDK 实际消费的样本总数，out_args.numOutBytes 是
         * 本轮产出的压缩字节数。用前者移除缓存头部的样本，并将其余样本移回头部。
         * 例如缓存 1920 个单声道样本，FDK 消费 1024 个后，剩下 896 个继续保留。
         */
        ctx->pcm_count -= (size_t)out_args.numInSamples;
        if (out_args.numInSamples != 0 && ctx->pcm_count != 0)
        {
            memmove(ctx->pcm_buffer, ctx->pcm_buffer + out_args.numInSamples,
                    ctx->pcm_count * sizeof(*ctx->pcm_buffer));
        }
        if (out_args.numOutBytes > 0)
        {
            *out_data = ctx->out_buffer;
            *out_size = (size_t)out_args.numOutBytes;
            /*
             * AAC 帧长决定输出的播放时长。48 kHz AAC-LC 下，一帧覆盖
             * 1024 / 48000 秒，约 21.333 ms，压缩后的字节数随编码结果变化。
             * 每次按累计输出的每声道样本数换算 PTS，避免逐帧取整累积误差。
             */
            *out_pts_us = ctx->first_pts_us + ctx->output_samples * 1000000ULL / (uint64_t)ctx->config.sample_rate;
            ctx->output_samples += (uint64_t)ctx->encoder_frame_samples;
            break;
        }
    }

    return 0;
}

/**
 * @description: 关闭 FDK-AAC 句柄、释放输出缓冲区并清空上下文。
 */
void aac_encoder_deinit(AacEncoderCtx *ctx)
{
    HANDLE_AACENCODER handle = NULL;

    if (!ctx)
        return;

    /* FDK 通过句柄地址关闭实例，因此使用局部强类型句柄接收不透明指针。 */
    if (ctx->handle)
    {
        handle = (HANDLE_AACENCODER)ctx->handle;
        aacEncClose(&handle);
    }

    /* free(NULL) 安全；最后清零可避免释放后的句柄和 initialized 状态被继续使用。 */
    free(ctx->out_buffer);
    free(ctx->pcm_buffer);
    memset(ctx, 0, sizeof(*ctx));
}
