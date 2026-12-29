/**
 * @file jpegEncoder.c
 * @brief 使用独立的 Rockchip MPP 会话编码单张 JPEG。
 */
#define MODULE_TAG "image_jpeg"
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
    MppCtx ctx = NULL;
    MppApi *mpi = NULL;
    MppEncCfg config = NULL;
    MppBufferGroup group = NULL;
    MppBuffer input = NULL;
    MppBuffer output = NULL;
    MppFrame mpp_frame = NULL;
    MppPacket packet = NULL;
    MppPacket encoded = NULL;
    RK_S64 timeout = 500;
    int stride = 0;
    int storage_height = 0;
    uint8_t *nv12 = NULL;
    const uint8_t *bytes = NULL;
    size_t length = 0;
    MediaResult result = MEDIA_ERR;
    MPP_RET mpp_result = MPP_OK;
    const char *stage = "initialize";

    if (!image_nv12_valid(frame) || !frame->data || !jpeg || !jpeg_size)
    {
        LOG_ERROR("JPEG encode rejected invalid NV12 or output arguments");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *jpeg = NULL;
    *jpeg_size = 0;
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
    mpp_frame_set_eos(mpp_frame, 1);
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
    memcpy(*jpeg, bytes, length);
    *jpeg_size = length;
    result = MEDIA_OK;

out:
    if (result != MEDIA_OK)
        LOG_ERROR("MPP JPEG failed stage=%s size=%dx%d result=%d mpp_ret=%d packet_size=%zu",
                  stage, frame->width, frame->height, result, mpp_result, length);
    /* 先关闭会话，确保失败或超时时硬件不再持有输入、输出缓冲。 */
    if (ctx) mpp_destroy(ctx);
    if (encoded && encoded != packet) mpp_packet_deinit(&encoded);
    if (packet) mpp_packet_deinit(&packet);
    if (mpp_frame) mpp_frame_deinit(&mpp_frame);
    if (input) mpp_buffer_put(input);
    if (output) mpp_buffer_put(output);
    if (group) mpp_buffer_group_put(group);
    if (config) mpp_enc_cfg_deinit(config);
    return result;
}
