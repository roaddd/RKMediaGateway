#include "ipcamMediaProcess.h"
#include "imageProcess.h"
#include "record.h"

#include "ipcamClock.h"
#include "ipcamMetrics.h"

#include "logger.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum
{
    SCALE_PATH_ISP_DIRECT = 0,
    SCALE_PATH_RGA = 1,
    SCALE_PATH_CPU_NEAREST = 2
} ScalePath;

#if defined(ENABLE_RGA_SCALER)
__attribute__((weak)) int ipcam_rga_scale_nv12(const uint8_t *src,
                                                       int src_w,
                                                       int src_h,
                                                       uint8_t *dst,
                                                       int dst_w,
                                                       int dst_h);
#endif

/**
 * @description: 确保指定 stream 的缩放缓存容量足够。
 */
static int ensure_scaled_frame_cache(IpCam *ctx, int stream_idx, size_t need_size)
{
    uint8_t *new_buf;
    if (!ctx || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
    {
        LOG_ERROR("ensure_scaled_frame_cache failed: invalid args ctx=%p stream=%d need=%zu",
                  (void *)ctx,
                  stream_idx,
                  need_size);
        return -1;
    }
    if (ctx->video.streams[stream_idx].scaled_frame_cache_size >= need_size)
        return 0;

    new_buf = (uint8_t *)realloc(ctx->video.streams[stream_idx].scaled_frame_cache, need_size);
    if (!new_buf)
    {
        LOG_ERROR("realloc scaled frame cache failed stream=%d need=%zu", stream_idx, need_size);
        return -1;
    }
    ctx->video.streams[stream_idx].scaled_frame_cache = new_buf;
    ctx->video.streams[stream_idx].scaled_frame_cache_size = need_size;
    return 0;
}

/**
 * @description: CPU nearest-neighbor NV12 缩放 fallback。
 */
static int scale_nv12_nearest(const uint8_t *src,
                              int src_w,
                              int src_h,
                              uint8_t *dst,
                              int dst_w,
                              int dst_h)
{
    const uint8_t *src_y;
    const uint8_t *src_uv;
    uint8_t *dst_y;
    uint8_t *dst_uv;
    int x;
    int y;

    if (!src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
    {
        LOG_ERROR("scale_nv12_nearest failed: invalid args src=%p dst=%p src=%dx%d dst=%dx%d",
                  (const void *)src,
                  (void *)dst,
                  src_w,
                  src_h,
                  dst_w,
                  dst_h);
        return -1;
    }
    if ((src_w & 1) || (src_h & 1) || (dst_w & 1) || (dst_h & 1))
    {
        LOG_ERROR("scale_nv12_nearest failed: odd dimensions src=%dx%d dst=%dx%d",
                  src_w,
                  src_h,
                  dst_w,
                  dst_h);
        return -1;
    }

    src_y = src;
    src_uv = src + (size_t)src_w * src_h;
    dst_y = dst;
    dst_uv = dst + (size_t)dst_w * dst_h;

    for (y = 0; y < dst_h; ++y)
    {
        int sy = (y * src_h) / dst_h;
        const uint8_t *src_line = src_y + (size_t)sy * src_w;
        uint8_t *dst_line = dst_y + (size_t)y * dst_w;
        for (x = 0; x < dst_w; ++x)
        {
            int sx = (x * src_w) / dst_w;
            dst_line[x] = src_line[sx];
        }
    }

    for (y = 0; y < dst_h / 2; ++y)
    {
        int sy = (y * (src_h / 2)) / (dst_h / 2);
        const uint8_t *src_line = src_uv + (size_t)sy * src_w;
        uint8_t *dst_line = dst_uv + (size_t)y * dst_w;
        for (x = 0; x < dst_w; x += 2)
        {
            int sx = ((x / 2) * (src_w / 2)) / (dst_w / 2);
            dst_line[x] = src_line[sx * 2];
            dst_line[x + 1] = src_line[sx * 2 + 1];
        }
    }
    return 0;
}

/**
 * @description: 如果集成了 RGA hook，则尝试使用 RGA 缩放 NV12。
 */
static int scale_nv12_rga_if_available(const uint8_t *src,
                                       int src_w,
                                       int src_h,
                                       uint8_t *dst,
                                       int dst_w,
                                       int dst_h)
{
#if defined(ENABLE_RGA_SCALER)
    if (ipcam_rga_scale_nv12)
        return ipcam_rga_scale_nv12(src, src_w, src_h, dst, dst_w, dst_h);
#endif
    (void)src;
    (void)src_w;
    (void)src_h;
    (void)dst;
    (void)dst_w;
    (void)dst_h;
    return -1;
}

/**
 * @description: 为指定 stream 准备编码输入，必要时执行缩放。
 */
static int prepare_stream_encode_input(IpCam *ctx,
                                       int stream_idx,
                                       const uint8_t *raw_frame,
                                       size_t raw_len,
                                       const uint8_t **encode_input,
                                       size_t *encode_input_len,
                                       ScalePath *path_used)
{
    const IpCamStreamConfig *stream_cfg;
    size_t scaled_len;

    if (!ctx || !raw_frame || !encode_input || !encode_input_len || !path_used)
    {
        LOG_ERROR("prepare_stream_encode_input failed: invalid args ctx=%p raw=%p encode_input=%p len=%p path=%p",
                  (void *)ctx,
                  (const void *)raw_frame,
                  (void *)encode_input,
                  (void *)encode_input_len,
                  (void *)path_used);
        return -1;
    }
    if (stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
    {
        LOG_ERROR("prepare_stream_encode_input failed: invalid stream=%d", stream_idx);
        return -1;
    }

    stream_cfg = &ctx->config.video.streams[stream_idx];

    {
        int source_idx = stream_cfg->source_index;
        int capture_width;
        int capture_height;

        if (source_idx < 0 || source_idx >= ctx->config.input.capture_source_count)
        {
            LOG_ERROR("prepare_stream_encode_input failed: invalid source=%d stream=%d source_count=%d",
                      source_idx,
                      stream_idx,
                      ctx->config.input.capture_source_count);
            return -1;
        }
        capture_width = ctx->config.input.capture_sources[source_idx].width;
        capture_height = ctx->config.input.capture_sources[source_idx].height;

        if (stream_cfg->width == capture_width && stream_cfg->height == capture_height)
        {
            *encode_input = raw_frame;
            *encode_input_len = raw_len;
            *path_used = SCALE_PATH_ISP_DIRECT;
            return 0;
        }

        scaled_len = (size_t)stream_cfg->width * stream_cfg->height * 3 / 2;
        if (ensure_scaled_frame_cache(ctx, stream_idx, scaled_len) != 0)
        {
            LOG_ERROR("prepare_stream_encode_input failed: ensure scale cache stream=%d size=%zu",
                      stream_idx,
                      scaled_len);
            return -1;
        }

        if (scale_nv12_rga_if_available(raw_frame,
                                        capture_width,
                                        capture_height,
                                        ctx->video.streams[stream_idx].scaled_frame_cache,
                                        stream_cfg->width,
                                        stream_cfg->height) == 0)
        {
            *encode_input = ctx->video.streams[stream_idx].scaled_frame_cache;
            *encode_input_len = scaled_len;
            *path_used = SCALE_PATH_RGA;
            return 0;
        }

        if (scale_nv12_nearest(raw_frame,
                               capture_width,
                               capture_height,
                               ctx->video.streams[stream_idx].scaled_frame_cache,
                               stream_cfg->width,
                               stream_cfg->height) != 0)
        {
            LOG_ERROR("prepare_stream_encode_input failed: CPU scale stream=%d src=%dx%d dst=%dx%d",
                      stream_idx,
                      capture_width,
                      capture_height,
                      stream_cfg->width,
                      stream_cfg->height);
            return -1;
        }

        *encode_input = ctx->video.streams[stream_idx].scaled_frame_cache;
        *encode_input_len = scaled_len;
        *path_used = SCALE_PATH_CPU_NEAREST;
        return 0;
    }
}

/**
 * @description: 将 stream 配置转换为 MPP 编码器选项。
 */
static void build_encoder_options(const IpCamStreamConfig *cfg, MppEncoderOptions *opt)
{
    memset(opt, 0, sizeof(*opt));
    opt->rc_mode = (MppEncoderRcMode)cfg->rc_mode;
    opt->codec = cfg->codec;
    opt->h265_profile = cfg->h265_profile;
    opt->h265_level = cfg->h265_level;
    opt->h264_profile = (MppEncoderH264Profile)cfg->h264_profile;
    opt->h264_level = (MppEncoderH264Level)cfg->h264_level;
    opt->h264_cabac_en = (MppEncoderCabacMode)cfg->h264_cabac_en;
    opt->qp_init = cfg->qp_init;
    opt->qp_min = cfg->qp_min;
    opt->qp_max = cfg->qp_max;
    opt->qp_min_i = cfg->qp_min_i;
    opt->qp_max_i = cfg->qp_max_i;
    opt->qp_max_step = cfg->qp_max_step;
}

/**
 * @description: 使用 V4L2 协商结果覆盖 MPP 输入 stride，优先尝试 DMA-BUF 直通。
 */
static void apply_capture_layout_encoder_options(IpCam *ctx, int stream_idx, MppEncoderOptions *opt)
{
    const IpCamStreamConfig *stream_cfg;
    const V4L2CaptureFormat *capture_format;
    int source_idx;

    if (!ctx || !opt || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
        return;

    stream_cfg = &ctx->config.video.streams[stream_idx];
    source_idx = stream_cfg->source_index;
    if (source_idx < 0 || source_idx >= ctx->config.input.capture_source_count || !ctx->video.captures[source_idx].ready)
        return;

    capture_format = &ctx->video.captures[source_idx].capture.format;
    if (capture_format->pixelformat != V4L2_PIX_FMT_NV12 ||
        capture_format->num_planes != 1 ||
        stream_cfg->width != capture_format->width ||
        stream_cfg->height != capture_format->height ||
        capture_format->planes[0].bytesperline == 0)
    {
        return;
    }

    /*
     * 尝试让 MPP 按 V4L2 single-plane NV12 的真实布局解释 DMA-BUF。
     * main 1920x1080 的 V4L2 sizeimage 是紧凑 NV12，因此 ver_stride 先用
     * 有效高度 1080，而不是默认对齐到 1088。
     */
    opt->input_hor_stride = (int)capture_format->planes[0].bytesperline;
    opt->input_ver_stride = capture_format->height;
    LOG_INFO("stream=%d use capture layout for MPP input: size=%dx%d stride=%dx%d sizeimage=%u",
             stream_idx,
             capture_format->width,
             capture_format->height,
             opt->input_hor_stride,
             opt->input_ver_stride,
             capture_format->planes[0].sizeimage);
}

/**
 * @description: 按当前 stream 配置重建 MPP 编码器。
 */
int ipcam_reset_encoder(IpCam *ctx, int stream_idx)
{
    MppEncoderOptions options;
    const IpCamStreamConfig *stream_cfg;
    if (!ctx || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
    {
        LOG_ERROR("ipcam_reset_encoder failed: invalid args ctx=%p stream=%d",
                  (void *)ctx,
                  stream_idx);
        return -1;
    }

    stream_cfg = &ctx->config.video.streams[stream_idx];
    build_encoder_options(stream_cfg, &options);
    apply_capture_layout_encoder_options(ctx, stream_idx, &options);
    if (ctx->video.streams[stream_idx].encoder_ready)
    {
        mpp_encoder_deinit(&ctx->video.streams[stream_idx].encoder);
        ctx->video.streams[stream_idx].encoder_ready = 0;
    }
    if (mpp_encoder_init(&ctx->video.streams[stream_idx].encoder,
                         stream_cfg->width,
                         stream_cfg->height,
                         stream_cfg->fps,
                         stream_cfg->bitrate,
                         stream_cfg->gop,
                         &options) != 0)
    {
        LOG_ERROR("ipcam_reset_encoder failed: mpp init stream=%d size=%dx%d fps=%d bitrate=%d gop=%d",
                  stream_idx,
                  stream_cfg->width,
                  stream_cfg->height,
                  stream_cfg->fps,
                  stream_cfg->bitrate,
                  stream_cfg->gop);
        return -1;
    }
    ctx->video.streams[stream_idx].encoder_ready = 1;
    return 0;
}

/**
 * @description: 消费外部输出通道的 IDR 请求并通知编码器。
 */
static void trigger_external_idr_if_needed(IpCam *ctx, int stream_idx)
{
    int output_idx;
    int need_idr = 0;
    if (!ctx || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
        return;

    /*
     * 按码流遍历所有输出通道，而不是只检查 RTSP 和 GB28181。
     * WebRTC 新 video Track 就绪后也会请求 IDR；统一扫描可避免
     * 为每种新协议在 IpCam 中维护一套专用 output 索引。
     */
    for (output_idx = 0; output_idx < ctx->output.count; ++output_idx)
    {
        if (ctx->output.channels[output_idx].stream_index != stream_idx) {
            continue;
        }
        if (media_output_consume_external_idr_request(&ctx->output.channels[output_idx].output)) {
            need_idr = 1;
        }
    }

    if (need_idr)
    {
        if (mpp_encoder_request_idr(&ctx->video.streams[stream_idx].encoder) != 0)
            LOG_WARN("stream=%d failed to request IDR from external output event", stream_idx);
    }
}

/**
 * @description: 准备单帧编码输入并记录缩放 fallback 告警。
 */
static int ensure_stream_input(IpCam *ctx,
                               IpCamRunState *state,
                               int stream_idx,
                               const MediaFrame *frame,
                               const uint8_t **encode_input,
                               size_t *encode_input_len)
{
    ScalePath scale_path = SCALE_PATH_ISP_DIRECT;
    const IpCamStreamConfig *stream_cfg = &ctx->config.video.streams[stream_idx];

    if (prepare_stream_encode_input(ctx,
                                    stream_idx,
                                    frame->raw_frame,
                                    (size_t)frame->raw_len,
                                    encode_input,
                                    encode_input_len,
                                    &scale_path) != 0)
    {
        LOG_ERROR("ipcam_run failed: prepare_stream_encode_input stream=%d name=%s",
                  stream_idx,
                  stream_cfg->name ? stream_cfg->name : "unknown");
        return -1;
    }

    if (scale_path == SCALE_PATH_CPU_NEAREST && !state->rga_fallback_warned[stream_idx])
    {
        LOG_WARN("stream=%d fallback to CPU nearest scaler (RGA unavailable or failed)",
                 stream_idx);
        state->rga_fallback_warned[stream_idx] = 1;
    }
    return 0;
}

/**
 * @description: 检查当前 V4L2 DMA-BUF 是否与 MPP 输入布局满足直通条件。
 */
static int can_encode_stream_dmabuf_direct(const IpCam *ctx,
                                           int stream_idx,
                                           const MediaFrame *frame,
                                           int dmabuf_fd,
                                           size_t dmabuf_size,
                                           const char **reason)
{
    const IpCamStreamConfig *stream_cfg;
    const V4L2CaptureFormat *capture_format;
    const MppEncoderCtx *encoder;
    size_t mpp_frame_size;

    if (reason)
        *reason = "invalid arguments";
    if (!ctx || !frame || stream_idx < 0 || stream_idx >= IPCAM_MAX_STREAMS)
        return 0;

    stream_cfg = &ctx->config.video.streams[stream_idx];
    encoder = &ctx->video.streams[stream_idx].encoder;
    if (!frame->capture_buffer || !frame->capture_buffer->capture)
    {
        if (reason) *reason = "frame has no retained capture buffer";
        return 0;
    }
    if (dmabuf_fd < 0)
    {
        if (reason) *reason = "capture buffer has no exported dmabuf fd";
        return 0;
    }

    capture_format = &frame->capture_buffer->capture->format;
    if (capture_format->pixelformat != V4L2_PIX_FMT_NV12)
    {
        if (reason) *reason = "capture pixelformat is not NV12";
        return 0;
    }
    if (capture_format->num_planes != 1)
    {
        if (reason) *reason = "capture NV12 is not single-plane layout";
        return 0;
    }
    if (stream_cfg->width != capture_format->width ||
        stream_cfg->height != capture_format->height ||
        encoder->input.width != capture_format->width ||
        encoder->input.height != capture_format->height)
    {
        if (reason) *reason = "capture and encoder effective size differ";
        return 0;
    }
    if ((int)capture_format->planes[0].bytesperline != encoder->input.hor_stride)
    {
        if (reason) *reason = "capture bytesperline differs from MPP hor_stride";
        return 0;
    }

    /*
     * MPP 按自己的 hor_stride/ver_stride 解释外部 NV12。当前 single-plane
     * V4L2 协商结果能直接给出行步进和容量，先要求两边容量覆盖 MPP 读区间，
     * 避免 compact 1080p buffer 被按 1088 高度布局直通。
     */
    mpp_frame_size = (size_t)encoder->input.hor_stride * encoder->input.ver_stride * 3 / 2;
    if ((size_t)capture_format->planes[0].sizeimage < mpp_frame_size)
    {
        if (reason) *reason = "capture sizeimage is smaller than MPP stride frame";
        return 0;
    }
    if (dmabuf_size < mpp_frame_size)
    {
        if (reason) *reason = "dmabuf size is smaller than MPP stride frame";
        return 0;
    }

    if (reason)
        *reason = "layout matched";
    return 1;
}

/**
 * @brief 编码一帧视频，并在连续失败时重建编码器。
 * @param[in,out] ctx 网关上下文。
 * @param[in,out] state 编码运行状态。
 * @param[in] stream_idx 码流索引。
 * @param[in] frame 源帧及其采集引用。
 * @param[in] composed RGA 处理后的 DMA-BUF，走原路径时传 NULL。
 * @param[in] encode_input 原路径的 CPU 输入指针。
 * @param[in] encode_input_len 原路径输入长度。
 * @param[out] encoded_data 编码包地址。
 * @param[out] encoded_size 编码包大小。
 * @param[out] is_key_frame 关键帧标志。
 * @param[out] encode_start_ts_us 编码开始时间。
 * @param[out] encode_done_ts_us 编码完成时间。
 * @param[out] encoder_timing 编码耗时分解。
 * @return 0 成功，1 本帧编码失败，-1 重建编码器失败。
 */
static int encode_stream_frame(IpCam *ctx,
                               IpCamRunState *state,
                               int stream_idx,
                               const MediaFrame *frame,
                               const ImageNv12 *composed,
                               const uint8_t *encode_input,
                               size_t encode_input_len,
                               uint8_t **encoded_data,
                               size_t *encoded_size,
                               int *is_key_frame,
                               uint64_t *encode_start_ts_us,
                               uint64_t *encode_done_ts_us,
                               MppEncoderTiming *encoder_timing)
{
    const IpCamStreamConfig *stream_cfg = &ctx->config.video.streams[stream_idx];
    int dmabuf_fd = -1;
    size_t dmabuf_size = 0;
    const char *dmabuf_direct_reason = NULL;
    int dmabuf_direct = 0;

    if (composed)
    {
        /* OSD 帧导入 RGA 输出，原始采集 fd 不参与这次编码。 */
        dmabuf_fd = composed->fd;
        dmabuf_size = composed->size;
        dmabuf_direct = 1;
    }
    else
    {
        if (frame->capture_buffer)
        {
            dmabuf_fd = v4l2_capture_buffer_dmabuf_fd(frame->capture_buffer);
            dmabuf_size = v4l2_capture_buffer_size(frame->capture_buffer);
        }
        dmabuf_direct = can_encode_stream_dmabuf_direct(ctx, stream_idx, frame, dmabuf_fd,
                                                         dmabuf_size, &dmabuf_direct_reason);
    }
    /* 如果有输出通道需要请求IDR帧，则通知编码器 */
    trigger_external_idr_if_needed(ctx, stream_idx);

    if (!composed && !state->dmabuf_direct_logged[stream_idx])
    {
        if (dmabuf_direct)
        {
            const V4L2CaptureFormat *format = &frame->capture_buffer->capture->format;
            LOG_WARN("DMA-BUF direct enabled stream=%d name=%s size=%dx%d bytesperline=%u sizeimage=%u mpp_stride=%dx%d",
                     stream_idx,
                     stream_cfg->name ? stream_cfg->name : "unknown",
                     format->width,
                     format->height,
                     format->planes[0].bytesperline,
                     format->planes[0].sizeimage,
                     ctx->video.streams[stream_idx].encoder.input.hor_stride,
                     ctx->video.streams[stream_idx].encoder.input.ver_stride);
        }
        else
        {
            LOG_WARN("DMA-BUF direct disabled stream=%d name=%s reason=%s; fallback to copy encode",
                     stream_idx,
                     stream_cfg->name ? stream_cfg->name : "unknown",
                     dmabuf_direct_reason ? dmabuf_direct_reason : "unknown");
        }
        state->dmabuf_direct_logged[stream_idx] = 1;
    }

    /* 采集直通和 RGA 输出均经布局校验，可直接导入 MPP。 */
    if (dmabuf_direct &&
        mpp_encoder_encode_dmabuf(&ctx->video.streams[stream_idx].encoder,
                                  dmabuf_fd,
                                  dmabuf_size,
                                  frame->frame_id,
                                  encoded_data,
                                  encoded_size,
                                  is_key_frame,
                                  encode_start_ts_us,
                                  encode_done_ts_us,
                                  encoder_timing) == 0 &&
        (!composed || (*encoded_data && *encoded_size)))
    {
        state->consecutive_encode_fail[stream_idx] = 0;
        return 0;
    }

    if (!composed &&
        mpp_encoder_encode_frame(&ctx->video.streams[stream_idx].encoder,
                                 encode_input,
                                 encode_input_len,
                                 frame->frame_id,
                                 encoded_data,
                                 encoded_size,
                                 is_key_frame,
                                 encode_start_ts_us,
                                 encode_done_ts_us,
                                 encoder_timing) == 0)
    {
        state->consecutive_encode_fail[stream_idx] = 0;
        return 0;
    }

    state->consecutive_encode_fail[stream_idx]++;
    if (composed)
        LOG_ERROR("MPP failed to consume RGA output stream=%d frame=%" PRIu64 " fd=%d size=%zu",
                  stream_idx, frame->frame_id, dmabuf_fd, dmabuf_size);
    /* 复用 RGA 输出前，重建超时或失败的 MPP 会话以释放可能残留的输入引用。 */
    if (composed || state->consecutive_encode_fail[stream_idx] >= 3)
    {
        if (ipcam_reset_encoder(ctx, stream_idx) != 0)
        {
            LOG_ERROR("ipcam_run failed: reset_encoder stream=%d name=%s",
                      stream_idx,
                      stream_cfg->name ? stream_cfg->name : "unknown");
            return -1;
        }
        state->consecutive_encode_fail[stream_idx] = 0;
    }
    return 1;
}

/**
 * @description: 将 H.264 或 HEVC 视频包分发到该码流绑定的所有输出。
 */
static int enqueue_stream_packet(IpCam *ctx,
                                 int stream_idx,
                                 const MediaFrame *frame,
                                 uint8_t *encoded_data,
                                 size_t encoded_size,
                                 int is_key_frame,
                                 uint64_t encode_start_ts_us,
                                 const MppEncoderTiming *encoder_timing)
{
    MediaBuffer *buffer = NULL;
    MediaPacket packet;
    int i;
    int output_hit = 0;

    /* 从media_buffer_pool中获取buffer */
    if (media_buffer_create_copy(encoded_data, encoded_size, &buffer) != 0)
    {
        LOG_ERROR("ipcam_run failed: media_buffer_create_copy stream=%d size=%zu",
                  stream_idx,
                  encoded_size);
        return -1;
    }

    media_packet_init(&packet);
    packet.frame_type = MEDIA_FRAME_TYPE_VIDEO;
    packet.codec = ctx->video.streams[stream_idx].encoder.codec;
    packet.buffer = buffer;
    packet.frame_id = frame->frame_id;
    /*
     * MediaPacket 的 PTS/DTS 是输出层媒体时间戳，单位是微秒。
     * 这里使用 V4L2 DQBUF 的驱动时间戳，后续 RTSP 会将 pts_us 换算成 RTP timestamp，
     * 播放端依赖它判断播放节奏、帧顺序和音视频同步。
     */
    packet.pts_us = frame->dqbuf_ts_us;
    /*
     * 当前 H.264 和 HEVC 编码均使用无 B 帧的实时链路，DTS 与 PTS 相同。
     */
    packet.dts_us = frame->dqbuf_ts_us;
    packet.path_metrics.enqueue_ts_us = ipcam_get_now_us();
    packet.path_metrics.dqbuf_to_encode_start_us = (encode_start_ts_us >= frame->dqbuf_ts_us)
                                                       ? (encode_start_ts_us - frame->dqbuf_ts_us)
                                                       : 0;
    packet.path_metrics.encode_us = encoder_timing ? encoder_timing->encode_frame_total_us : 0;
    packet.path_metrics.stream_name = ctx->config.video.streams[stream_idx].name;
    /* 打印本包路径延时的条件：1.配置开启了统计选项；2.采样间隔帧数大于0；3.当前采集帧号是采样间隔帧数的倍数 */
    packet.path_metrics.sample = ctx->metrics.benchmark.enable &&
                                 ctx->metrics.benchmark.sample_every > 0 &&
                                 ((frame->frame_id % (uint64_t)ctx->metrics.benchmark.sample_every) == 0);
    packet.is_key_frame = is_key_frame;
    ipcam_metrics_log_frame_trace(ctx, stream_idx, frame, &packet, encoded_size);
    /* 只提交订阅的码流。录像和网络输出分别持有各自的包引用。 */
    if (ctx->record && stream_idx == ctx->config.system.record.stream_index)
        record_enqueue_video(ctx->record, stream_idx, &packet);

    for (i = 0; i < ctx->output.count; ++i)
    {
        /* 检查输出通道是否绑定到当前流 */
        if (ctx->output.channels[i].stream_index != stream_idx)
            continue;
        output_hit = 1;
        media_output_enqueue(&ctx->output.channels[i].output, &packet);
    }

    if (output_hit)
    {
        ctx->metrics.throughput.streams[stream_idx].frames++;
        ctx->metrics.throughput.streams[stream_idx].bytes += encoded_size;
    }
    media_packet_reset(&packet);
    return 0;
}

/** @brief 按启动时解析出的运行时编码组 ID 筛选录像音频。 */
static int is_record_audio_group(const IpCam *ctx, AudioEncoderRuntimeGroupId group_id)
{
    int group_index = ctx->config.system.record.audio_group_index;
    return ctx->record && group_index >= 0 &&
           group_id != AUDIO_ENCODER_INVALID_GROUP_ID && group_id == ctx->audio.encoder_group_ids[group_index];
}

/**
 * @description: 将编码后的音频包分发到支持音频的输出。
 */
static int enqueue_audio_packet(IpCam *ctx,
                                AudioEncoderRuntimeGroupId group_id,
                                const AudioFrame *frame,
                                const uint8_t *audio_data,
                                size_t audio_len,
                                uint64_t pts_us,
                                MediaCodecType codec,
                                uint64_t encode_start_us,
                                uint64_t encode_done_us)
{
    MediaBuffer *buffer = NULL;
    MediaPacket packet;
    int enqueue_ret = MEDIA_OK;
    int i = 0;
    int output_hit = 0;
    int result = 0;

    if (!ctx || !frame || !audio_data || audio_len == 0)
    {
        LOG_ERROR("enqueue_audio_packet failed: invalid args ctx=%p frame=%p audio=%p len=%zu",
                  (void *)ctx,
                  (const void *)frame,
                  (const void *)audio_data,
                  audio_len);
        return -1;
    }
    /* 从media_buffer_pool中获取buffer */
    if (media_buffer_create_copy(audio_data, audio_len, &buffer) != 0)
    {
        LOG_ERROR("enqueue_audio_packet failed: media_buffer_create_copy group_id=%llu size=%zu",
                  (unsigned long long)group_id,
                  audio_len);
        return -1;
    }

    media_packet_init(&packet);
    packet.frame_type = MEDIA_FRAME_TYPE_AUDIO; /* 区分该帧是音频帧 */
    packet.codec = codec;
    packet.buffer = buffer;
    packet.frame_id = frame->frame_id;
    packet.pts_us = pts_us;
    packet.dts_us = pts_us;
    packet.is_key_frame = 0;
    packet.path_metrics.enqueue_ts_us = ipcam_get_now_us();
    packet.path_metrics.encode_us = encode_done_us >= encode_start_us
                                        ? encode_done_us - encode_start_us
                                        : 0;
    packet.path_metrics.stream_name = NULL;
    packet.path_metrics.sample = ctx->metrics.benchmark.enable &&
                                 ctx->metrics.benchmark.sample_every > 0 &&
                                 ((frame->frame_id % (uint64_t)ctx->metrics.benchmark.sample_every) == 0);
    packet.path_metrics.audio_capture_done_us = frame->path_timing.capture_done_us;
    packet.path_metrics.audio_capture_interval_us = frame->path_timing.capture_interval_us;
    packet.path_metrics.audio_capture_read_us = frame->read_us;
    packet.path_metrics.audio_source_publish_us = frame->path_timing.source_publish_us;
    packet.path_metrics.audio_source_acquire_us = frame->path_timing.source_acquire_us;
    packet.path_metrics.audio_encoder_input_ready_us = frame->path_timing.encoder_input_ready_us;
    packet.path_metrics.audio_encode_start_us = encode_start_us;
    packet.path_metrics.audio_encode_done_us = encode_done_us;
    if (is_record_audio_group(ctx, group_id))
        record_enqueue_audio(ctx->record, group_id, &packet);

    for (i = 0; i < ctx->output.count; ++i)
    {
        if (ctx->output.channels[i].audio_encoder_group_id != group_id)
            continue;
        if (ctx->output.channels[i].output.type != MEDIA_OUTPUT_TYPE_RTSP &&
            ctx->output.channels[i].output.type != MEDIA_OUTPUT_TYPE_RTMP &&
            ctx->output.channels[i].output.type != MEDIA_OUTPUT_TYPE_GB28181 &&
            ctx->output.channels[i].output.type != MEDIA_OUTPUT_TYPE_WEBRTC)
        {
            continue;
        }
        if (ctx->output.channels[i].stream_index < 0 ||
            ctx->output.channels[i].stream_index >= ctx->config.video.stream_count)
        {
            LOG_ERROR("enqueue_audio_packet failed: output=%d invalid stream=%d",
                      i,
                      ctx->output.channels[i].stream_index);
            result = -1;
            continue;
        }
        packet.path_metrics.stream_name = ctx->config.video.streams[ctx->output.channels[i].stream_index].name;
        output_hit = 1;
        enqueue_ret = media_output_enqueue(&ctx->output.channels[i].output, &packet);
        if (enqueue_ret != MEDIA_OK)
        {
            LOG_ERROR("enqueue_audio_packet failed: output=%d group_id=%llu codec=%d ret=%d",
                      i,
                      (unsigned long long)group_id,
                      codec,
                      enqueue_ret);
            result = -1;
        }
    }

    if (output_hit)
    {
        ctx->metrics.throughput.audio.frames++;
        ctx->metrics.throughput.audio.bytes += audio_len;
    }
    media_packet_reset(&packet);
    return result;
}

/* 同一编码组可被多个输出共用，只要有一个输出需要音频就应继续编码。 */
static int audio_encoder_group_needs_pcm(const IpCam *ctx,
                                         AudioEncoderRuntimeGroupId group_id)
{
    if (is_record_audio_group(ctx, group_id) && record_needs_audio_group(ctx->record, group_id))
        return 1;
    for (int i = 0; i < ctx->output.count; ++i)
    {
        const IpCamOutputChannelRuntime *channel = &ctx->output.channels[i];
        if (channel->audio_encoder_group_id == group_id &&
            media_output_needs_audio(&channel->output))
            return 1;
    }
    return 0;
}

/**
 * @description: 为有输出需求的编码组处理一批 PCM，并投递到绑定该组的输出。
 */
int ipcam_process_audio_group(IpCam *ctx,
                                      const AudioFrame *frame,
                                      AudioEncoderRuntimeGroupId group_id)
{
    AudioEncoderPcmInput input = {0};
    AudioEncoderOutput output = {0};
    IpCamAudioEncoderGroupStats *group_stats = NULL;
    uint64_t encode_start_us = 0;
    uint64_t encode_done_us = 0;
    uint64_t encode_duration_us = 0;
    size_t stats_index = 0;
    int encode_ret = 0;
    int lock_ret = 0;
    int ret = 0;
    int new_input = 1;

    if (!ctx || !frame || !frame->data || frame->size == 0)
    {
        LOG_ERROR("ipcam_process_audio_group failed: invalid args ctx=%p frame=%p data=%p size=%zu group_id=%llu",
                  (void *)ctx,
                  (const void *)frame,
                  frame ? (const void *)frame->data : NULL,
                  frame ? frame->size : 0,
                  (unsigned long long)group_id);
        return -1;
    }
    if (!ctx->audio.encoder_ready || !ctx->audio.encoder_manager)
        return 0;
    if (group_id == AUDIO_ENCODER_INVALID_GROUP_ID)
    {
        LOG_ERROR("ipcam_process_audio_group failed: invalid group id");
        return -1;
    }
    if (frame->format != AUDIO_SAMPLE_FORMAT_S16LE)
    {
        LOG_ERROR("process_ipcam_audio failed: unsupported format=%d channels=%d",
                  frame->format,
                  frame->channels);
        return -1;
    }
    input.data = (const int16_t *)frame->data;
    input.samples_per_channel = frame->samples_per_channel;
    input.sample_rate = frame->sample_rate;
    input.channels = frame->channels;
    input.pts_us = frame->pts_us;
    stats_index = (size_t)(group_id - 1);
    if (stats_index >= ctx->metrics.throughput.audio_group_count ||
        stats_index >= IPCAM_MAX_AUDIO_ENCODER_GROUPS)
    {
        LOG_ERROR("ipcam_process_audio_group failed: stats group_id=%llu count=%zu",
                  (unsigned long long)group_id,
                  ctx->metrics.throughput.audio_group_count);
        return -1;
    }
    group_stats = &ctx->metrics.throughput.audio_groups[stats_index];

    /* 空载 PCM 由帧源释放。AAC 恢复前要丢弃旧缓存，以新的 PCM 时间为基准。 */
    if (!audio_encoder_group_needs_pcm(ctx, group_id))
    {
        if (group_stats->codec == MEDIA_CODEC_AAC)
            ctx->audio.aac_reset_pending[stats_index] = 1;
        return 0;
    }

    /*
     * 首轮 encode() 追加本批 PCM，后续 drain() 只处理已缓存的样本。
     * 当前主流每批输入 960 个单声道样本，AAC-LC 每帧需要 1024 个，正常每批
     * 产出 0 或 1 帧。批次变大时，已缓存的样本和本批输入可能凑出多个完整帧，
     * 所以只要还有 AAC 输出，就继续提取，直到 output.size 为 0。
     */
    while (1)
    {
        encode_start_us = ipcam_get_now_us();
        if (new_input)
        {
            if (ctx->audio.aac_reset_pending[stats_index])
            {
                encode_ret = audio_encoder_manager_reset_after_gap(ctx->audio.encoder_manager, group_id);
                /* 失败时保留待重置状态，本批 PCM 不进入编码器。 */
                if (encode_ret == 0)
                    ctx->audio.aac_reset_pending[stats_index] = 0;
            }
            if (encode_ret == 0)
                encode_ret = audio_encoder_manager_encode(ctx->audio.encoder_manager, group_id, &input, &output);
        }
        else
            encode_ret = audio_encoder_manager_drain(ctx->audio.encoder_manager, group_id, &output);
        encode_done_us = ipcam_get_now_us();
        encode_duration_us = encode_done_us >= encode_start_us ? encode_done_us - encode_start_us : 0;

        lock_ret = pthread_mutex_lock(&ctx->metrics.lock);
        if (lock_ret != 0)
        {
            LOG_ERROR("ipcam_process_audio_group failed: pthread_mutex_lock ret=%d", lock_ret);
            return -1;
        }
        if (new_input)
            group_stats->input_frames++;
        group_stats->encode_total_us += encode_duration_us;
        if (encode_duration_us > group_stats->encode_max_us)
            group_stats->encode_max_us = encode_duration_us;
        if (encode_ret != 0)
            group_stats->encode_failures++;
        else if (output.size != 0)
        {
            group_stats->encoded_packets++;
            group_stats->encoded_bytes += output.size;
            /*
             * output.data 借用编码器的输出缓冲区。投递函数先将本帧复制到
             * 独立的 MediaBuffer 再入队，之后 drain() 可以安全复用原缓冲区。
             */
            if (enqueue_audio_packet(ctx, group_id, frame, output.data, output.size, output.pts_us,
                                     output.codec, encode_start_us, encode_done_us) != 0)
                ret = -1;
        }
        else if (new_input)
            group_stats->empty_outputs++;

        lock_ret = pthread_mutex_unlock(&ctx->metrics.lock);
        if (lock_ret != 0)
        {
            LOG_ERROR("ipcam_process_audio_group failed: pthread_mutex_unlock ret=%d", lock_ret);
            return -1;
        }
        if (encode_ret != 0)
        {
            LOG_ERROR("ipcam_process_audio_group failed: encode group_id=%llu frame=%" PRIu64,
                      (unsigned long long)group_id, frame->frame_id);
            return -1;
        }
        if (output.size == 0 || output.codec != MEDIA_CODEC_AAC)
            break;
        new_input = 0;
    }
    return ret;
}

/**
 * @description: 按配置记录指定视频帧的 benchmark 样本。
 */
static void record_stream_benchmark(IpCam *ctx,
                                    int stream_idx,
                                    const MediaFrame *frame,
                                    uint64_t encode_start_ts_us,
                                    uint64_t encode_done_ts_us,
                                    const MppEncoderTiming *encoder_timing)
{
    uint64_t output_queued_ts_us = 0;
    uint64_t dqbuf_to_encode_start_us = 0;
    uint64_t encode_start_to_done_us = 0;
    uint64_t dqbuf_to_encode_done_us = 0;
    uint64_t dqbuf_to_output_queued_us = 0;

    if (!ctx->metrics.benchmark.enable)
        return;
    if ((frame->frame_id % (uint64_t)ctx->metrics.benchmark.sample_every) != 0)
        return;

    output_queued_ts_us = ipcam_get_now_us();
    dqbuf_to_encode_start_us = (encode_start_ts_us >= frame->dqbuf_ts_us) ? (encode_start_ts_us - frame->dqbuf_ts_us) : 0;
    encode_start_to_done_us = (encode_done_ts_us >= encode_start_ts_us) ? (encode_done_ts_us - encode_start_ts_us) : 0;
    dqbuf_to_encode_done_us = (encode_done_ts_us >= frame->dqbuf_ts_us) ? (encode_done_ts_us - frame->dqbuf_ts_us) : 0;
    dqbuf_to_output_queued_us = (output_queued_ts_us >= frame->dqbuf_ts_us) ? (output_queued_ts_us - frame->dqbuf_ts_us) : 0;

    ipcam_bench_record_sample(ctx,
                                      stream_idx,
                                      frame->metrics.camera_buffer_wait_us,
                                      frame->metrics.dqbuf_ioctl_duration_us,
                                      frame->metrics.capture_call_duration_us,
                                      frame->metrics.mmap_to_frame_cache_copy_us,
                                      frame->metrics.frame_source_publish_us,
                                      frame->metrics.frame_source_publish_copy_us,
                                      frame->metrics.video_input_publish_copy_us,
                                      frame->metrics.video_input_acquire_copy_us,
                                      dqbuf_to_encode_start_us,
                                      encode_start_to_done_us,
                                      encoder_timing,
                                      dqbuf_to_encode_done_us,
                                      dqbuf_to_output_queued_us);
}

/**
 * @brief 记录一次正式链路MPP编码结果及分阶段耗时。
 *
 * 本函数只负责把具体MPP结构转换为硬件无关的统计视图。统计模块不直接依赖
 * MppEncoderTiming，便于在没有RK MPP SDK的主机上独立执行单元测试。
 */
static int record_video_pipeline_encode_stats(IpCam *ctx,
                                              int stream_idx,
                                              int encode_result,
                                              const MppEncoderTiming *encoder_timing)
{
    IpCamVideoEncodeTiming timing = {0};
    MediaResult stats_ret = MEDIA_OK;
    uint64_t frame_period_us = 0;
    int fps = 0;
    int lock_ret = 0;

    if (!ctx || !encoder_timing || stream_idx < 0 ||
        stream_idx >= IPCAM_MAX_STREAMS)
    {
        LOG_ERROR("record_video_pipeline_encode_stats failed: ctx=%p stream=%d timing=%p",
                  (void *)ctx,
                  stream_idx,
                  (const void *)encoder_timing);
        return MEDIA_ERR_INVALID_PARAM;
    }

    fps = ctx->config.video.streams[stream_idx].fps;
    if (fps <= 0)
    {
        LOG_ERROR("record_video_pipeline_encode_stats failed: invalid fps stream=%d fps=%d",
                  stream_idx,
                  fps);
        return MEDIA_ERR_INVALID_PARAM;
    }
    frame_period_us = 1000000ULL / (uint64_t)fps;
    timing.input_import_us = encoder_timing->encoder_input_buffer_copy_us +
                             encoder_timing->encoder_input_buffer_import_us;
    timing.submit_us = encoder_timing->encoder_submit_frame_call_us;
    timing.packet_wait_us = encoder_timing->encoder_poll_packet_call_us;
    timing.packet_copy_us = encoder_timing->encoder_packet_copy_us;
    timing.total_us = encoder_timing->encode_frame_total_us;

    lock_ret = pthread_mutex_lock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("record_video_pipeline_encode_stats failed: lock stream=%d ret=%d",
                  stream_idx,
                  lock_ret);
        return MEDIA_ERR;
    }
    stats_ret = ipcam_video_pipeline_stats_record_encode(
        &ctx->metrics.video_pipeline[stream_idx],
        frame_period_us,
        encode_result,
        &timing);
    lock_ret = pthread_mutex_unlock(&ctx->metrics.lock);
    if (lock_ret != 0)
    {
        LOG_ERROR("record_video_pipeline_encode_stats failed: unlock stream=%d ret=%d",
                  stream_idx,
                  lock_ret);
        return MEDIA_ERR;
    }
    if (stats_ret != MEDIA_OK)
    {
        LOG_ERROR("record_video_pipeline_encode_stats failed: record stream=%d ret=%d",
                  stream_idx,
                  stats_ret);
        return stats_ret;
    }
    return MEDIA_OK;
}

/**
 * @brief 从已持有的 V4L2 缓冲中取得 NV12 布局。
 * @param[in] frame 采集帧。
 * @return NV12 视图，无有效布局时返回空视图。
 */
static ImageNv12 get_image_source(const MediaFrame *frame)
{
    const V4L2CaptureFormat *format = NULL;
    size_t offset = 0;
    ImageNv12 source = {.fd = -1};

    if (!frame->capture_buffer || !frame->capture_buffer->capture || frame->raw_len <= 0)
        return source;
    format = &frame->capture_buffer->capture->format;
    offset = frame->capture_buffer->data_offset;
    if (format->pixelformat != V4L2_PIX_FMT_NV12 || format->num_planes != 1 ||
        offset >= (size_t)frame->raw_len)
        return source;
    source.data = frame->raw_frame + offset;
    source.size = (size_t)frame->raw_len - offset;
    source.width = format->width;
    source.height = format->height;
    source.stride = (int)format->planes[0].bytesperline;
    source.storage_height = format->height;
    /* librga 的 fd 包装从缓冲首地址开始，存在数据偏移时仅供 CPU 抓图读取。 */
    if (!offset)
        source.fd = v4l2_capture_buffer_dmabuf_fd(frame->capture_buffer);
    return source;
}

/**
 * @brief 处理一路码流的一帧视频，完成 OSD、按需抓图、MPP 编码和输出分发。
 *
 * 由该路视频编码线程调用。帧开始时固定 OSD 配置和抓图请求，再选择原始输入
 * 或 RGA 合成缓冲。抓图只在本线程复制 NV12，JPEG 编码和写文件由独立线程完成。
 *
 * @param[in,out] ctx 网关上下文，包含编码器、图像处理、输出通道和统计状态。
 * @param[in,out] state 各路的 DMA-BUF 路径日志及连续编码失败状态。
 * @param[in] frame 采集帧。调用方持有其缓冲引用，返回后由调用方释放。
 * @param[in] stream_idx 目标码流索引，须对应已配置的码流。
 * @return 0 表示已处理、跳过或丢弃本帧，编码线程可继续。-1 表示流水线错误。
 */
int ipcam_process_stream(IpCam *ctx,
                                 IpCamRunState *state,
                                 const MediaFrame *frame,
                                 int stream_idx)
{
    const uint8_t *encode_input = NULL;      /* OSD 关闭时的输入地址，指向采集帧或缩放缓存。 */
    size_t encode_input_len = 0;             /* encode_input 的有效字节数。 */
    uint8_t *encoded_data = NULL;            /* 由 MPP 编码模块持有的码流数据，入队时复制。 */
    size_t encoded_size = 0;                 /* 本帧编码输出的字节数。 */
    int is_key_frame = 0;                    /* MPP 输出的关键帧标记，随视频包分发。 */
    uint64_t encode_start_ts_us = 0;         /* 编码开始时间戳，单位微秒。 */
    uint64_t encode_done_ts_us = 0;          /* 编码结束时间戳，单位微秒。 */
    MppEncoderTiming encoder_timing = {0};   /* MPP 导入、送帧、取包等阶段的耗时。 */
    const MppEncoderInputFrame *encoder_input = &ctx->video.streams[stream_idx].encoder.input; /* 目标可见尺寸及 MPP 输入步进。 */
    ImageFramePlan image_plan = {0};         /* 本帧固定的 OSD 配置、版本和抓图请求编号。 */
    ImageNv12 source = {.fd = -1};           /* 提供给 RGA 的原始采集帧视图。 */
    ImageNv12 processed = {.fd = -1};        /* 本帧供抓图读取的 NV12 视图，开启 OSD 时承接 RGA 输出。 */
    const ImageNv12 *composed = NULL;        /* 非空时 MPP 导入此 RGA 输出，空时走原编码路径。 */
    int encode_ret = 0;                      /* 编码助手返回值，0 成功，正值可恢复，负值为致命错误。 */

    if (!ctx->video.streams[stream_idx].enabled)
        return 0;

    /* 配置和抓图请求在帧边界确定。处理中途提交的更新由后续帧处理。 */
    image_plan = image_process_begin_frame(ctx->image_process, stream_idx);
    if (image_plan.osd.enable)
    {
        /* 使用采集帧的布局作为 RGA 输入，输出按 MPP 要求的尺寸和步进分配。 */
        source = get_image_source(frame);
        if (image_process_overlay(ctx->image_process, stream_idx, &image_plan, &source,
                                  encoder_input->width, encoder_input->height,
                                  encoder_input->hor_stride, encoder_input->ver_stride,
                                  &processed) != MEDIA_OK)
        {
            /* 丢弃合成失败的帧并结束同帧抓图，视频 worker 继续处理下一帧。 */
            image_process_offer_snapshot(ctx->image_process, stream_idx, &image_plan, NULL,
                                         frame->frame_id);
            return 0;
        }
        composed = &processed;
    }
    /* OSD 关闭时沿用原输入准备流程。MPP 随后决定采集 DMA-BUF 能否直通。 */
    else if (ensure_stream_input(ctx, state, stream_idx, frame, &encode_input, &encode_input_len) != 0)
    {
        LOG_ERROR("ipcam_process_stream failed: ensure input stream=%d frame=%" PRIu64,
                  stream_idx,
                  frame ? frame->frame_id : 0);
        return -1;
    }

    /* OSD 关闭时可以在送 MPP 前供帧。采集帧沿用驱动布局，缩放缓存使用紧凑 NV12。 */
    if (image_plan.snapshot_id)
    {
        if (!composed)
        {
            if (encode_input == frame->raw_frame)
                processed = get_image_source(frame);
            else
                processed = (ImageNv12){encode_input, encode_input_len, -1, encoder_input->width,
                                        encoder_input->height, encoder_input->width, encoder_input->height, 0};
            image_process_offer_snapshot(ctx->image_process, stream_idx, &image_plan, &processed,
                                         frame->frame_id);
        }
    }

    /* 两条输入路径共用一次 MPP 编码，输出包再由录像和各网络通道使用。 */
    encode_ret = encode_stream_frame(ctx,
                                     state,
                                     stream_idx,
                                     frame,
                                     composed,
                                     encode_input,
                                     encode_input_len,
                                     &encoded_data,
                                     &encoded_size,
                                     &is_key_frame,
                                     &encode_start_ts_us,
                                     &encode_done_ts_us,
                                     &encoder_timing);
    if (composed)
    {
        /* MPP 产出编码包后才确认 OSD 生效。抓图与视频共用合成帧，失败时结束抓图请求。 */
        image_process_finish_osd(ctx->image_process, stream_idx, &image_plan, encode_ret);
        image_process_offer_snapshot(ctx->image_process, stream_idx, &image_plan,
                                     encode_ret == 0 ? composed : NULL, frame->frame_id);
    }
    /* 先记录本次编码结果和耗时，失败的编码调用也纳入统计。 */
    if (record_video_pipeline_encode_stats(ctx,
                                           stream_idx,
                                           encode_ret == 0 ? MEDIA_OK : MEDIA_ERR,
                                           &encoder_timing) != MEDIA_OK)
    {
        LOG_ERROR("ipcam_process_stream failed: record encode stats stream=%d frame=%" PRIu64,
                  stream_idx,
                  frame ? frame->frame_id : 0);
        return -1;
    }
    if (encode_ret != 0)
    {
        LOG_ERROR("ipcam_process_stream failed: encode stream=%d frame=%" PRIu64 " ret=%d",
                  stream_idx,
                  frame ? frame->frame_id : 0,
                  encode_ret);
        /* 单帧失败时继续处理下一帧。编码器无法恢复时交给流水线处理。 */
        return (encode_ret < 0) ? -1 : 0;
    }

    if (!encoded_data || encoded_size == 0)
    {
        LOG_WARN("ipcam_process_stream failed: empty encode output stream=%d frame=%" PRIu64,
                  stream_idx,
                  frame ? frame->frame_id : 0);
        return 0;
    }

    /* 分发编码包时会更新共享的帧数和字节数，与下面的延迟采样一起持锁更新。 */
    pthread_mutex_lock(&ctx->metrics.lock);
    if (enqueue_stream_packet(ctx,
                              stream_idx,
                              frame,
                              encoded_data,
                              encoded_size,
                              is_key_frame,
                              encode_start_ts_us,
                              &encoder_timing) != 0)
    {
        LOG_ERROR("ipcam_process_stream failed: enqueue stream=%d frame=%" PRIu64 " size=%zu key=%d",
                  stream_idx,
                  frame->frame_id,
                  encoded_size,
                  is_key_frame);
        pthread_mutex_unlock(&ctx->metrics.lock);
        return -1;
    }

    /* 依据配置的采样间隔记录从采集、编码到输出入队的延迟。 */
    record_stream_benchmark(ctx, stream_idx, frame, encode_start_ts_us, encode_done_ts_us, &encoder_timing);
    pthread_mutex_unlock(&ctx->metrics.lock);
    return 0;
}
