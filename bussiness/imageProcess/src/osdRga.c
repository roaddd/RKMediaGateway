/**
 * @file osdRga.c
 * @brief 通过 RGA 在 NV12 DMA-BUF 上合成文字。
 */
#ifdef IMAGE_PROCESS_RGA
#define MODULE_TAG "image_osd_rga"
#include "imageProcessInternal.h"

#include <rga.h> /* RK_FORMAT_* 像素格式由 librga 公共头文件定义。 */
#include <im2d.h>
#include <stdlib.h>
#include <string.h>
#include "mpp_buffer.h"

struct ImageRga {
    MppBufferGroup group;
    MppBuffer result;
    MppBuffer region;
    MppBuffer rgba;
    uint64_t version;
    time_t second;
    im_rect cached_region;
};

/**
 * @brief 为 RGA 准备可复用的 DMA-BUF。
 * @param[in] group MPP 缓冲池。
 * @param[in,out] buffer 缓冲句柄。
 * @param[in] size 所需的字节数。
 * @return 分配结果。
 */
static int reserve_buffer(MppBufferGroup group, MppBuffer *buffer, size_t size)
{
    if (*buffer && mpp_buffer_get_size(*buffer) >= size)
        return 0;
    if (*buffer)
        mpp_buffer_put(*buffer);
    *buffer = NULL;
    return mpp_buffer_get(group, buffer, size);
}

/**
 * @brief 计算裁剪且满足 NV12 采样对齐的 OSD 区域。
 * @param[in] patch OSD 位图。
 * @param[in] width 视频宽度。
 * @param[in] height 视频高度。
 * @return 合成区域，宽高为零表示不可见。
 */
static im_rect overlay_region(const ImageOsdPatch *patch, int width, int height)
{
    im_rect region = {0};
    int right = patch->x + patch->width;
    int bottom = patch->y + patch->height;

    if (!patch->width || !patch->height || right <= 0 || bottom <= 0 ||
        patch->x >= width || patch->y >= height)
        return region;
    region.x = patch->x < 0 ? 0 : patch->x & ~1;
    region.y = patch->y < 0 ? 0 : patch->y & ~1;
    region.width = (right < width ? (right + 1) & ~1 : width) - region.x;
    region.height = (bottom < height ? (bottom + 1) & ~1 : height) - region.y;
    return region;
}

/**
 * @brief 为 RGA 重建透明 RGBA 位图。
 * @param[in,out] state 当前码流的 RGA 缓冲。
 * @param[in] patch 字形位图，0 为透明、1 为黑底、2 为白字。
 * @param[in] region 裁剪后的覆盖区域。
 * @return 位图准备结果。
 */
static MediaResult update_rgba(ImageRga *state, const ImageOsdPatch *patch, im_rect region)
{
    size_t size = (size_t)region.width * region.height * 4;
    int fd = -1;
    int row = 0;
    int col = 0;
    int x = 0;
    int y = 0;
    uint8_t value = 0;
    uint8_t *rgba = NULL;
    uint8_t *pixel = NULL;

    if (state->rgba && state->version == patch->version && state->second == patch->second &&
        state->cached_region.x == region.x && state->cached_region.y == region.y &&
        state->cached_region.width == region.width && state->cached_region.height == region.height)
        return MEDIA_OK;
    if (reserve_buffer(state->group, &state->rgba, size) != 0)
        return MEDIA_ERR_NO_MEMORY;
    fd = mpp_buffer_get_fd(state->rgba);
    rgba = mpp_buffer_get_ptr(state->rgba);
    if (!rgba || fd < 0 || image_dmabuf_sync(fd, 1, 1) != 0)
        return MEDIA_ERR;
    for (row = 0; row < region.height; ++row)
    {
        y = row + region.y - patch->y;
        for (col = 0; col < region.width; ++col)
        {
            x = col + region.x - patch->x;
            value = x >= 0 && x < patch->width && y >= 0 && y < patch->height
                    ? patch->pixels[y * patch->width + x] : 0;
            pixel = rgba + ((size_t)row * region.width + col) * 4;
            pixel[0] = pixel[1] = pixel[2] = value == 2 ? 255 : 0;
            pixel[3] = value ? 255 : 0;
        }
    }
    if (image_dmabuf_sync(fd, 1, 0) != 0)
        return MEDIA_ERR;
    state->version = patch->version;
    state->second = patch->second;
    state->cached_region = region;
    return MEDIA_OK;
}

/**
 * @brief 将 NV12 小区域转为 RGB，混合 OSD 后写回同一区域。
 * @param[in,out] state 码流专用 RGA 缓冲。
 * @param[in] video RGA 合成帧。
 * @param[in] patch 当前 OSD 位图。
 * @param[in] region 对齐后的叠加区域。
 * @param[out] stage 失败时用于定位处理阶段。
 * @return RGA 合成结果。
 */
static MediaResult blend_region(ImageRga *state, rga_buffer_t video, const ImageOsdPatch *patch,
                                im_rect region, const char **stage)
{
    im_rect local = {0, 0, region.width, region.height};
    im_rect unused = {0};
    rga_buffer_t empty = {0};
    rga_buffer_t rgba = {0};
    rga_buffer_t rgb = {0};
    MediaResult result = MEDIA_OK;

    *stage = "prepare_rgba";
    result = update_rgba(state, patch, region);
    if (result != MEDIA_OK)
        return result;
    *stage = "allocate_region";
    if (reserve_buffer(state->group, &state->region, (size_t)region.width * region.height * 4) != 0)
        return MEDIA_ERR_NO_MEMORY;
    rgba = wrapbuffer_fd_t(mpp_buffer_get_fd(state->rgba), region.width, region.height,
                           region.width, region.height, RK_FORMAT_RGBA_8888);
    rgb = wrapbuffer_fd_t(mpp_buffer_get_fd(state->region), region.width, region.height,
                          region.width, region.height, RK_FORMAT_RGBA_8888);
    /* RGA 的 Alpha 混合支持 RGB 背景。保留区域外的 NV12 样本。 */
    *stage = "region_nv12_to_rgba";
    rgb.color_space_mode = IM_YUV_TO_RGB_BT601_LIMIT;
    if (improcess(video, rgb, empty, region, local, unused, IM_SYNC) != IM_STATUS_SUCCESS)
        return MEDIA_ERR;
    rgb.color_space_mode = 0;
    *stage = "blend_rgba";
    if (imblend_t(rgba, empty, rgb, IM_ALPHA_BLEND_SRC_OVER, 1) != IM_STATUS_SUCCESS)
        return MEDIA_ERR;
    video.color_space_mode = IM_RGB_TO_YUV_BT601_LIMIT;
    *stage = "region_rgba_to_nv12";
    if (improcess(rgb, video, empty, local, region, unused, IM_SYNC) != IM_STATUS_SUCCESS)
        return MEDIA_ERR;
    return MEDIA_OK;
}

/**
 * @brief 生成可直接导入 MPP 的合成缓冲，合成与同步在返回前完成。
 * @param[in,out] state 码流专用 RGA 状态。
 * @param[in] src V4L2 导出的 NV12。
 * @param[in] width 输出宽度。
 * @param[in] height 输出高度。
 * @param[in] stride MPP 水平步进。
 * @param[in] storage_height MPP 垂直步进。
 * @param[in] patch 当前 OSD 位图。
 * @param[out] out 合成 DMA-BUF 及布局。
 * @param[out] stage 失败时用于定位处理阶段。
 * @return 合成结果。
 */
MediaResult image_rga_overlay(ImageRga **state, const ImageNv12 *src,
                              int width, int height, int stride, int storage_height,
                              const ImageOsdPatch *patch, ImageNv12 *out,
                              const char **stage)
{
    ImageRga *rga = *state;
    size_t size = 0;
    int fd = -1;
    rga_buffer_t input = {0};
    rga_buffer_t output = {0};
    rga_buffer_t empty = {0};
    im_rect unused = {0};
    im_rect input_rect = {0};
    im_rect output_rect = {0, 0, width, height};
    im_rect region = overlay_region(patch, width, height);
    MediaResult result = MEDIA_OK;

    *stage = "input_layout";
    if (!image_nv12_valid(src) || src->fd < 0 || width <= 0 || height <= 0 ||
        width > 4096 || height > 4096 || ((width | height | storage_height) & 1) ||
        stride < width || (stride & 3) || storage_height < height)
        return MEDIA_ERR_UNSUPPORTED;
    /* 屏幕外的位图在无缩放且布局匹配时直接沿用采集缓冲。 */
    if (!region.width && src->width == width && src->height == height &&
        src->stride == stride && src->storage_height == storage_height &&
        src->size >= (size_t)stride * storage_height * 3 / 2)
    {
        *out = *src;
        return MEDIA_OK;
    }
    *stage = "allocate_dmabuf";
    if (!rga)
    {
        rga = calloc(1, sizeof(*rga));
        if (!rga)
            return MEDIA_ERR_NO_MEMORY;
        if (mpp_buffer_group_get_internal(&rga->group, MPP_BUFFER_TYPE_DRM) != MPP_OK &&
            mpp_buffer_group_get_internal(&rga->group, MPP_BUFFER_TYPE_ION) != MPP_OK)
        {
            free(rga);
            return MEDIA_ERR;
        }
        *state = rga;
    }
    size = (size_t)stride * storage_height * 3 / 2;
    if (reserve_buffer(rga->group, &rga->result, size) != 0)
        return MEDIA_ERR_NO_MEMORY;
    fd = mpp_buffer_get_fd(rga->result);
    if (fd < 0)
        return MEDIA_ERR;
    input = wrapbuffer_fd_t(src->fd, src->width, src->height, src->stride,
                            src->storage_height, RK_FORMAT_YCbCr_420_SP);
    output = wrapbuffer_fd_t(fd, width, height, stride, storage_height, RK_FORMAT_YCbCr_420_SP);
    input_rect.width = src->width;
    input_rect.height = src->height;
    /* 保留原始采集帧，RGA 将全帧复制或缩放到 MPP 所需布局的输出缓冲。 */
    *stage = "copy_or_scale_nv12";
    if (improcess(input, output, empty, input_rect, output_rect, unused, IM_SYNC) != IM_STATUS_SUCCESS)
        return MEDIA_ERR;
    if (region.width)
    {
        result = blend_region(rga, output, patch, region, stage);
        if (result != MEDIA_OK)
            return result;
    }
    *out = (ImageNv12){mpp_buffer_get_ptr(rga->result), size, fd, width, height,
                       stride, storage_height, 1};
    return MEDIA_OK;
}

/**
 * @brief 释放 RGA 任务使用的每路缓冲。
 * @param[in,out] state 码流专用 RGA 状态，可以为空。
 */
void image_rga_destroy(ImageRga *state)
{
    if (!state)
        return;
    if (state->rgba) mpp_buffer_put(state->rgba);
    if (state->region) mpp_buffer_put(state->region);
    if (state->result) mpp_buffer_put(state->result);
    if (state->group) mpp_buffer_group_put(state->group);
    free(state);
}
#endif
