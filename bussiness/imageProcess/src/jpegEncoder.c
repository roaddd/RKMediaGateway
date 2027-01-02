/**
 * @file jpegEncoder.c
 * @brief 使用独立的 Rockchip MPP 会话编码单张 JPEG。
 */
#define MODULE_TAG "image_jpeg" /* MPP 日志及缓冲分配的模块标识。 */
#include "imageProcessInternal.h"

#include <stdlib.h>
#include <string.h>
#include "logger.h"
#include "rk_mpi.h"
#include "rk_venc_rc.h"

/**
 * @brief 将 NV12 编码为一张 Baseline JPEG。
 * @param[in] frame 抓图线程拥有的可读 NV12。
 * @param[out] jpeg 成功时由调用方释放的 JPEG 缓冲。
 * @param[out] jpeg_size 成功时返回 JPEG 长度。
 * @return 编码结果。
 */
MediaResult image_jpeg_encode(const ImageNv12 *frame, uint8_t **jpeg, size_t *jpeg_size)
{
    MppCtx ctx = NULL;               /* 本次抓图专用的 MPP JPEG 会话。 */
    MppApi *mpi = NULL;              /* 会话的控制、送帧和取包函数表。 */
    MppEncCfg config = NULL;         /* JPEG 编码配置和输入布局。 */
    MppBufferGroup group = NULL;     /* 分配输入和输出 DMA 缓冲的缓冲池。 */
    MppBuffer input = NULL;          /* 保存对齐后 NV12 帧的输入缓冲。 */
    MppBuffer output = NULL;         /* 接收压缩字节的输出缓冲。 */
    MppFrame mpp_frame = NULL;       /* 向 MPP 描述单帧输入和输出包的帧对象。 */
    MppPacket packet = NULL;         /* 提交给 MPP 的预分配输出包。 */
    MppPacket encoded = NULL;        /* MPP 实际返回的输出包，可能与 packet 相同。 */
    RK_S64 timeout = 500;            /* MPP 输入和输出各自的等待时限，单位毫秒。 */
    int stride = 0;                 /* 对齐后的 NV12 行步进，单位为字节。 */
    int storage_height = 0;         /* 对齐后的 Y 平面行数，用于计算 UV 起点。 */
    uint8_t *nv12 = NULL;            /* input 的 CPU 映射地址，用于准备帧数据。 */
    const uint8_t *bytes = NULL;     /* 返回包中有效 JPEG 数据的起点。 */
    size_t length = 0;              /* 返回包中有效 JPEG 数据的字节数。 */
    MediaResult result = MEDIA_ERR; /* 本函数向抓图线程返回的结果码。 */
    MPP_RET mpp_result = MPP_OK;     /* 最近一次 MPP 调用的原始返回值。 */
    const char *stage = "initialize"; /* 日志中标识失败的处理阶段。 */

    if (!image_nv12_valid(frame) || !frame->data || !jpeg || !jpeg_size)
    {
        LOG_ERROR("JPEG encode rejected invalid NV12 or output arguments");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *jpeg = NULL;
    *jpeg_size = 0;
    /* 可见尺寸保留原值，硬件输入缓冲按 16 像素边界分配。 */
    stride = (frame->width + 15) & ~15;
    storage_height = (frame->height + 15) & ~15;

    /* JPEG 单帧会话只在抓图线程中创建，限制输入和输出等待时间。 */
    if ((mpp_result = mpp_create(&ctx, &mpi)) != MPP_OK ||
        (mpp_result = mpi->control(ctx, MPP_SET_INPUT_TIMEOUT, &timeout)) != MPP_OK ||
        (mpp_result = mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout)) != MPP_OK ||
        (mpp_result = mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingMJPEG)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_init(&config)) != MPP_OK ||
        (mpp_result = mpi->control(ctx, MPP_ENC_GET_CFG, config)) != MPP_OK)
        goto out;
    /* 配置可见尺寸、对齐布局和 JPEG 质量，再与硬件会话同步。 */
    stage = "configure";
    if ((mpp_result = mpp_enc_cfg_set_s32(config, "prep:width", frame->width)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_set_s32(config, "prep:height", frame->height)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_set_s32(config, "prep:hor_stride", stride)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_set_s32(config, "prep:ver_stride", storage_height)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_set_s32(config, "prep:format", MPP_FMT_YUV420SP)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_set_s32(config, "rc:mode", MPP_ENC_RC_MODE_FIXQP)) != MPP_OK ||
        (mpp_result = mpp_enc_cfg_set_s32(config, "jpeg:q_factor", 85)) != MPP_OK ||
        (mpp_result = mpi->control(ctx, MPP_ENC_SET_CFG, config)) != MPP_OK)
        goto out;

    /* 优先用 DRM 分配硬件缓冲，兼容使用 ION 的板端环境。 */
    stage = "allocate_buffers";
    if (((mpp_result = mpp_buffer_group_get_internal(&group, MPP_BUFFER_TYPE_DRM)) != MPP_OK &&
         (mpp_result = mpp_buffer_group_get_internal(&group, MPP_BUFFER_TYPE_ION)) != MPP_OK) ||
        (mpp_result = mpp_buffer_get(group, &input, (size_t)stride * storage_height * 3 / 2)) != MPP_OK ||
        (mpp_result = mpp_buffer_get(group, &output, (size_t)stride * storage_height * 3 + 4096)) != MPP_OK ||
        (mpp_result = mpp_frame_init(&mpp_frame)) != MPP_OK ||
        (mpp_result = mpp_packet_init_with_buffer(&packet, output)) != MPP_OK)
        goto out;
    nv12 = mpp_buffer_get_ptr(input);
    if (!nv12)
        goto out;
    /* MPP 以对齐布局读取图像。仅从源帧复制可见区域，其余位置填充。 */
    memset(nv12, 16, (size_t)stride * storage_height);
    memset(nv12 + (size_t)stride * storage_height, 128, (size_t)stride * storage_height / 2);
    image_nv12_copy(nv12, stride, storage_height, frame);
    mpp_frame_set_width(mpp_frame, frame->width);
    mpp_frame_set_height(mpp_frame, frame->height);
    mpp_frame_set_hor_stride(mpp_frame, stride);
    mpp_frame_set_ver_stride(mpp_frame, storage_height);
    mpp_frame_set_fmt(mpp_frame, MPP_FMT_YUV420SP);
    mpp_frame_set_eos(mpp_frame, 1); /* 一次抓图只提交一帧，该帧也是结束帧。 */
    mpp_frame_set_buffer(mpp_frame, input);
    /* JPEG 硬件编码使用调用方提供的输出包，提交前必须清空包长度。 */
    mpp_packet_set_length(packet, 0);
    stage = "submit";
    if ((mpp_result = mpp_meta_set_packet(mpp_frame_get_meta(mpp_frame), KEY_OUTPUT_PACKET, packet)) != MPP_OK ||
        (mpp_result = mpi->encode_put_frame(ctx, mpp_frame)) != MPP_OK)
        goto out;
    stage = "receive";
    if ((mpp_result = mpi->encode_get_packet(ctx, &encoded)) != MPP_OK || !encoded)
        goto out;
    stage = "validate_output";
    bytes = mpp_packet_get_pos(encoded);
    length = mpp_packet_get_length(encoded);
    /* 校验数据范围和 JPEG 的起止标记，避免交付空包或截断包。 */
    if (!bytes || length < 4 || length > mpp_buffer_get_size(output) ||
        bytes[0] != 0xff || bytes[1] != 0xd8 || bytes[length - 2] != 0xff ||
        bytes[length - 1] != 0xd9)
        goto out;
    stage = "allocate_jpeg";
    *jpeg = malloc(length);
    if (!*jpeg)
    {
        result = MEDIA_ERR_NO_MEMORY;
        goto out;
    }
    /* 拷贝到调用方持有的缓冲，MPP 会话和包释放后 JPEG 仍可落盘。 */
    memcpy(*jpeg, bytes, length);
    *jpeg_size = length;
    result = MEDIA_OK;

out:
    if (result != MEDIA_OK)
        LOG_ERROR("MPP JPEG failed stage=%s size=%dx%d result=%d mpp_ret=%d packet_size=%zu",
                  stage, frame->width, frame->height, result, mpp_result, length);
    /* 先关闭会话，确保失败或超时时硬件不再持有输入、输出缓冲。 */
    if (ctx) mpp_destroy(ctx);
    /* 返回包和预分配包可能是同一对象，同一对象只释放一次。 */
    if (encoded && encoded != packet) mpp_packet_deinit(&encoded);
    if (packet) mpp_packet_deinit(&packet);
    if (mpp_frame) mpp_frame_deinit(&mpp_frame);
    if (input) mpp_buffer_put(input);
    if (output) mpp_buffer_put(output);
    if (group) mpp_buffer_group_put(group);
    if (config) mpp_enc_cfg_deinit(config);
    return result;
}
