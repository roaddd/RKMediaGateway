/**
 * @file osdRga.c
 * @brief 通过 RGA 在 NV12 DMA-BUF 上合成文字。
 */
#ifdef IMAGE_PROCESS_RGA
#define MODULE_TAG "image_osd_rga" /* MPP 分配 OSD 硬件缓冲时使用的模块标识。 */
#include "imageProcessInternal.h"

#include <errno.h>
#include <rga.h> /* RK_FORMAT_* 像素格式由 librga 公共头文件定义。 */
#include <im2d.h>
#include <stdlib.h>
#include <string.h>
#include "logger.h"
#include "mpp_buffer.h"

/** @brief 某路编码线程独占并在连续帧之间复用的 RGA 缓冲。 */
struct ImageRga {
    MppBufferGroup buffer_group;      /**< 前景、背景和整帧输出共用的 DMA-BUF 分配池。 */
    MppBuffer output_nv12_buffer;     /**< 合成后的全帧 NV12，供 MPP 导入或抓图读取。 */
    MppBuffer background_rgba_buffer; /**< 从 NV12 转出的局部背景，也是混合结果缓冲。 */
    MppBuffer foreground_rgba_buffer; /**< 字形及底框展开后的 RGBA 前景缓存。 */
    uint64_t cached_osd_version;      /**< RGBA 前景对应的 OSD 配置版本。 */
    time_t cached_osd_second;         /**< RGBA 前景对应的时间戳秒值。 */
    im_rect cached_blend_rect;        /**< RGBA 前景对应的裁剪及对齐矩形。 */
};

/**
 * @brief 归还单个 MPP 缓冲，释放失败时记录原始返回码。
 * @param[in] buffer 要归还的缓冲，可以为 NULL。
 * @param[in] buffer_name 缓冲用途，用于日志区分不同资源。
 */
static void release_buffer(MppBuffer buffer, const char *buffer_name)
{
    MPP_RET release_status = MPP_OK; /* MPP 缓冲释放的原始返回码。 */

    if (!buffer)
        return;
    release_status = mpp_buffer_put(buffer);
    if (release_status != MPP_OK)
        LOG_ERROR("RGA buffer release failed buffer=%s mpp_ret=%d", buffer_name, release_status);
}

/**
 * @brief 为 RGA 准备可复用的 DMA-BUF。
 * @param[in] buffer_group MPP 缓冲池。
 * @param[in,out] buffer 缓冲句柄。
 * @param[in] required_bytes 所需的字节数。
 * @param[in] buffer_name 缓冲用途，用于日志区分前景、背景和整帧输出。
 * @return MPP_OK 表示成功，失败时返回 MPP 原始错误码。
 */
static MPP_RET reserve_buffer(MppBufferGroup buffer_group, MppBuffer *buffer,
                              size_t required_bytes, const char *buffer_name)
{
    /* 帧布局和位图尺寸通常稳定，容量足够时复用现有 DMA-BUF。 */
    if (*buffer && mpp_buffer_get_size(*buffer) >= required_bytes)
        return MPP_OK;
    release_buffer(*buffer, buffer_name);
    *buffer = NULL;
    return mpp_buffer_get(buffer_group, buffer, required_bytes);
}

/**
 * @brief 计算裁剪且满足 NV12 采样对齐的 OSD 区域。
 * @param[in] patch OSD 位图。
 * @param[in] frame_width 输出帧的可见宽度。
 * @param[in] frame_height 输出帧的可见高度。
 * @return 合成区域，宽高为零表示不可见。
 */
static im_rect overlay_region(const ImageOsdPatch *patch, int frame_width, int frame_height)
{
    im_rect blend_rect = {0};                    /* 裁剪和对齐后的输出矩形。 */
    int patch_right = patch->x + patch->width;   /* 原位图右边界，边界像素不计入。 */
    int patch_bottom = patch->y + patch->height; /* 原位图下边界，边界像素不计入。 */

    /* 空位图或整块位图越界时，后续只处理帧布局。 */
    if (!patch->width || !patch->height || patch_right <= 0 || patch_bottom <= 0 ||
        patch->x >= frame_width || patch->y >= frame_height)
        return blend_rect;
    /* NV12 的色度样本覆盖 2×2 像素，向外对齐边界并限制在可见画面内。 */
    blend_rect.x = patch->x < 0 ? 0 : patch->x & ~1;
    blend_rect.y = patch->y < 0 ? 0 : patch->y & ~1;
    blend_rect.width = (patch_right < frame_width ? (patch_right + 1) & ~1 : frame_width) - blend_rect.x;
    blend_rect.height = (patch_bottom < frame_height ? (patch_bottom + 1) & ~1 : frame_height) - blend_rect.y;
    return blend_rect;
}

/**
 * @brief 将索引位图展开为 RGA Alpha 混合所需的 RGBA 前景。
 * @param[in,out] rga_state 当前码流的 RGA 缓冲。
 * @param[in] patch 字形位图，0 为透明、1 为黑底、2 为白字。
 * @param[in] blend_rect 经过裁剪和 NV12 对齐的混合矩形。
 * @return 位图准备结果。
 */
static MediaResult update_foreground_rgba(ImageRga *rga_state, const ImageOsdPatch *patch,
                                          im_rect blend_rect)
{
    size_t foreground_bytes = (size_t)blend_rect.width * blend_rect.height * 4; /* 前景所需字节数。 */
    int foreground_fd = -1;            /* 前景 DMA-BUF 的文件描述符，用于 CPU 写同步。 */
    int foreground_row = 0;            /* 当前像素在 RGBA 前景缓冲中的行索引。 */
    int foreground_column = 0;         /* 当前像素在 RGBA 前景缓冲中的列索引。 */
    int patch_x = 0;                   /* 当前像素相对于原位图的横坐标。 */
    int patch_y = 0;                   /* 当前像素相对于原位图的纵坐标。 */
    uint8_t patch_index = 0;           /* 位图索引值，映射为透明、黑底或白字。 */
    uint8_t *foreground_pixels = NULL; /* RGBA 前景的 CPU 映射地址。 */
    uint8_t *foreground_pixel = NULL;  /* 当前像素的 R、G、B、A 四字节地址。 */
    MPP_RET allocation_status = MPP_OK; /* 前景缓冲的原始分配结果。 */

    /* 配置版本、秒值和覆盖区域均一致时，直接复用已同步的 RGBA 前景。 */
    if (rga_state->foreground_rgba_buffer && rga_state->cached_osd_version == patch->version &&
        rga_state->cached_osd_second == patch->second &&
        rga_state->cached_blend_rect.x == blend_rect.x && rga_state->cached_blend_rect.y == blend_rect.y &&
        rga_state->cached_blend_rect.width == blend_rect.width &&
        rga_state->cached_blend_rect.height == blend_rect.height)
        return MEDIA_OK;
    allocation_status = reserve_buffer(rga_state->buffer_group, &rga_state->foreground_rgba_buffer,
                                       foreground_bytes, "rgba_foreground");
    if (allocation_status != MPP_OK)
    {
        LOG_ERROR("RGA buffer allocation failed buffer=rgba_foreground bytes=%zu mpp_ret=%d",
                  foreground_bytes, allocation_status);
        return MEDIA_ERR_NO_MEMORY;
    }
    foreground_fd = mpp_buffer_get_fd(rga_state->foreground_rgba_buffer);
    foreground_pixels = mpp_buffer_get_ptr(rga_state->foreground_rgba_buffer);
    if (!foreground_pixels || foreground_fd < 0)
    {
        LOG_ERROR("RGA foreground buffer access failed fd=%d mapped=%d bytes=%zu",
                  foreground_fd, foreground_pixels != NULL, foreground_bytes);
        return MEDIA_ERR;
    }
    if (image_dmabuf_sync(foreground_fd, 1, 1) != 0)
    {
        LOG_ERROR("RGA foreground DMA-BUF sync failed phase=begin_cpu_write fd=%d errno=%d",
                  foreground_fd, errno);
        return MEDIA_ERR;
    }
    /* 将前景缓冲的局部坐标换算为原位图坐标，保留文字在输出帧中的位置。 */
    for (foreground_row = 0; foreground_row < blend_rect.height; ++foreground_row)
    {
        patch_y = foreground_row + blend_rect.y - patch->y;
        for (foreground_column = 0; foreground_column < blend_rect.width; ++foreground_column)
        {
            patch_x = foreground_column + blend_rect.x - patch->x;
            /* 偶数对齐产生的额外边缘在位图之外，使用透明像素补齐。 */
            patch_index = patch_x >= 0 && patch_x < patch->width && patch_y >= 0 && patch_y < patch->height
                          ? patch->pixels[patch_y * patch->width + patch_x] : 0;
            foreground_pixel = foreground_pixels +
                               ((size_t)foreground_row * blend_rect.width + foreground_column) * 4;
            /* RGBA8888 的前三字节存 RGB。白字用 255，黑底和透明像素用 0。 */
            foreground_pixel[0] = foreground_pixel[1] = foreground_pixel[2] = patch_index == 2 ? 255 : 0;
            /* 第四字节存 Alpha。文字和底框完全不透明，其余位置透出视频背景。 */
            foreground_pixel[3] = patch_index ? 255 : 0;
        }
    }
    if (image_dmabuf_sync(foreground_fd, 1, 0) != 0)
    {
        LOG_ERROR("RGA foreground DMA-BUF sync failed phase=end_cpu_write fd=%d errno=%d",
                  foreground_fd, errno);
        return MEDIA_ERR;
    }
    /* 前景结束 CPU 写访问后才记录缓存键，下一帧才能复用这份位图。 */
    rga_state->cached_osd_version = patch->version;
    rga_state->cached_osd_second = patch->second;
    rga_state->cached_blend_rect = blend_rect;
    return MEDIA_OK;
}

/**
 * @brief 将 NV12 局部画面转为 RGBA，混合 OSD 后转回 NV12 并写回原位置。
 * @param[in,out] rga_state 码流专用 RGA 缓冲。
 * @param[in] output_nv12 整帧 NV12 的 RGA 描述，底层缓冲会被局部写回。
 * @param[in] patch 文字和底框的像素，以及位图在输出帧中的原始位置。
 * @param[in] blend_rect 位图经过画面裁剪及 NV12 偶数对齐后，RGA 实际处理的矩形。
 * @param[out] stage 失败时用于定位处理阶段。
 * @return RGA 合成结果。
 */
static MediaResult blend_region(ImageRga *rga_state, rga_buffer_t output_nv12, const ImageOsdPatch *patch,
                                im_rect blend_rect, const char **stage)
{
    im_rect local_rgba_rect = {0, 0, blend_rect.width, blend_rect.height}; /* 临时缓冲从 (0, 0) 起读写。 */
    im_rect unused_pattern_rect = {0};     /* RGA 接口中未使用的额外图像矩形。 */
    rga_buffer_t unused_pattern = {0};     /* RGA 接口中未使用的额外图像描述。 */
    rga_buffer_t foreground_rgba = {0};    /* 文字和底框的 RGBA8888 前景。 */
    rga_buffer_t background_rgba = {0};    /* 视频的 RGBA8888 背景，也是混合结果的写入目标。 */
    size_t background_bytes = (size_t)blend_rect.width * blend_rect.height * 4; /* 背景所需字节数。 */
    MediaResult foreground_status = MEDIA_OK; /* 前景准备阶段的返回码。 */
    MPP_RET allocation_status = MPP_OK;       /* 背景缓冲的原始分配结果。 */
    int foreground_fd = -1;                   /* RGBA 前景的 DMA-BUF 文件描述符。 */
    int background_fd = -1;                   /* RGBA 背景的 DMA-BUF 文件描述符。 */
    IM_STATUS rga_status = IM_STATUS_SUCCESS; /* 最近一次局部 RGA 操作的原始返回码。 */

    /* 第 1 步，准备文字和底框。命中缓存时复用前景，否则展开 patch 并完成 DMA-BUF 的 CPU 写同步。
     * 每个阶段先设置 stage，失败时调用方可用它定位问题。前景准备失败时直接返回原错误。
     */
    *stage = "prepare_rgba";
    foreground_status = update_foreground_rgba(rga_state, patch, blend_rect);
    if (foreground_status != MEDIA_OK)
        return foreground_status;
    /* 第 2 步，准备本帧的局部背景缓冲。容量够时复用上次分配的内存，像素由第 4 步重新写入。 */
    *stage = "allocate_region";
    allocation_status = reserve_buffer(rga_state->buffer_group, &rga_state->background_rgba_buffer,
                                       background_bytes, "rgba_background");
    if (allocation_status != MPP_OK)
    {
        LOG_ERROR("RGA buffer allocation failed buffer=rgba_background bytes=%zu mpp_ret=%d",
                  background_bytes, allocation_status);
        return MEDIA_ERR_NO_MEMORY;
    }
    /* 第 3 步，取出 RGA 访问两块 DMA-BUF 所需的 fd。任一 fd 无效时立即停止，避免提交无效任务。 */
    foreground_fd = mpp_buffer_get_fd(rga_state->foreground_rgba_buffer);
    background_fd = mpp_buffer_get_fd(rga_state->background_rgba_buffer);
    if (foreground_fd < 0 || background_fd < 0)
    {
        LOG_ERROR("RGA region DMA-BUF unavailable foreground_fd=%d background_fd=%d size=%dx%d",
                  foreground_fd, background_fd, blend_rect.width, blend_rect.height);
        return MEDIA_ERR;
    }
    /* 为前景和背景填充相同尺寸的 RGBA8888 图像描述。两块缓冲都从 (0, 0) 开始，
     * 同一局部坐标上的像素会配对混合。wrapbuffer_fd_t 只填描述，像素由后面的 RGA 任务读写。
     */
    foreground_rgba = wrapbuffer_fd_t(foreground_fd, blend_rect.width, blend_rect.height,
                                      blend_rect.width, blend_rect.height, RK_FORMAT_RGBA_8888);
    background_rgba = wrapbuffer_fd_t(background_fd, blend_rect.width, blend_rect.height,
                                      blend_rect.width, blend_rect.height, RK_FORMAT_RGBA_8888);
    /* 第 4 步，从整帧取出当前画面的背景。imblend_t 的目标缓冲同时提供背景，需要 RGB 格式。
     * RGA 从整帧的 blend_rect 读取每像素的 Y，以及每 2×2 像素共享的 UV，
     * 按 BT.601 有限范围换算为逐像素的 RGB，写入 RGBA8888 背景缓冲的 local_rgba_rect。
     * IM_SYNC 等待转换完成，下一步才能读取这份背景。
     */
    *stage = "region_nv12_to_rgba";
    background_rgba.color_space_mode = IM_YUV_TO_RGB_BT601_LIMIT;
    rga_status = improcess(output_nv12, background_rgba, unused_pattern,
                           blend_rect, local_rgba_rect, unused_pattern_rect, IM_SYNC);
    if (rga_status != IM_STATUS_SUCCESS)
    {
        LOG_ERROR("RGA region conversion failed stage=%s region=(%d,%d,%d,%d) rga_ret=%d",
                  *stage, blend_rect.x, blend_rect.y, blend_rect.width, blend_rect.height, rga_status);
        return MEDIA_ERR;
    }
    /* 第 5 步，清除上一步的色彩转换模式，直接对两块 RGBA 缓冲执行 SRC_OVER 混合。
     * 前景 Alpha 为 0 时保留背景色，为 255 时使用前景色。结果同步写回 background_rgba，
     * 供下一步转回整帧缓冲 output_nv12。
     */
    background_rgba.color_space_mode = 0;
    *stage = "blend_rgba";
    rga_status = imblend_t(foreground_rgba, unused_pattern, background_rgba, IM_ALPHA_BLEND_SRC_OVER, 1);
    if (rga_status != IM_STATUS_SUCCESS)
    {
        LOG_ERROR("RGA region blend failed stage=%s foreground_fd=%d background_fd=%d size=%dx%d rga_ret=%d",
                  *stage, foreground_fd, background_fd, blend_rect.width, blend_rect.height, rga_status);
        return MEDIA_ERR;
    }
    /* 第 6 步，从 background_rgba 的 local_rgba_rect 读取混合结果，按 BT.601 有限范围转回 NV12。
     * RGA 按 4:2:0 布局写回整帧的 blend_rect，写入范围限定在这个矩形内。
     * 写回失败时向调用方返回错误，由调用方丢弃本帧并结束对应的抓图请求。
     */
    output_nv12.color_space_mode = IM_RGB_TO_YUV_BT601_LIMIT;
    *stage = "region_rgba_to_nv12";
    rga_status = improcess(background_rgba, output_nv12, unused_pattern,
                           local_rgba_rect, blend_rect, unused_pattern_rect, IM_SYNC);
    if (rga_status != IM_STATUS_SUCCESS)
    {
        LOG_ERROR("RGA region conversion failed stage=%s region=(%d,%d,%d,%d) rga_ret=%d",
                  *stage, blend_rect.x, blend_rect.y, blend_rect.width, blend_rect.height, rga_status);
        return MEDIA_ERR;
    }
    /* 同步写回完成，调用方可继续使用已叠加 OSD 的整帧 NV12。 */
    return MEDIA_OK;
}

/**
 * @brief 生成可直接导入 MPP 的合成缓冲，合成与同步在返回前完成。
 * @param[in,out] state 码流专用 RGA 状态。
 * @param[in] src V4L2 导出的 NV12。
 * @param[in] width 输出宽度。
 * @param[in] height 输出高度。
 * @param[in] stride MPP 水平步进，每行实际字节数。
 * @param[in] storage_height MPP 的 Y 平面存储行数，包含垂直对齐的填充行。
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
    ImageRga *rga_state = *state;                              /* 当前码流的持久化 RGA 资源。 */
    size_t output_bytes = 0;                                  /* 输出 NV12 布局占用的总字节数。 */
    int output_fd = -1;                                       /* 可交给 MPP 导入的输出 DMA-BUF 文件描述符。 */
    rga_buffer_t source_nv12 = {0};                            /* 源 NV12 的 DMA-BUF 和布局描述。 */
    rga_buffer_t output_nv12 = {0};                            /* 目标 NV12 的 DMA-BUF 和布局描述。 */
    rga_buffer_t unused_pattern = {0};                        /* RGA 接口中未使用的额外图像描述。 */
    im_rect unused_pattern_rect = {0};                        /* RGA 接口中未使用的额外图像矩形。 */
    im_rect source_frame_rect = {0};                          /* 源帧的全可见区域。 */
    im_rect output_frame_rect = {0, 0, width, height};        /* 输出帧的全可见区域。 */
    im_rect blend_rect = overlay_region(patch, width, height); /* 裁剪及对齐后的 OSD 混合矩形。 */
    MediaResult blend_status = MEDIA_OK;                      /* 局部 OSD 混合的返回码。 */
    MPP_RET drm_group_status = MPP_OK;                         /* DRM 缓冲池分配的原始返回码。 */
    MPP_RET ion_group_status = MPP_OK;                         /* ION 缓冲池分配的原始返回码。 */
    MPP_RET allocation_status = MPP_OK;                        /* 整帧 NV12 输出缓冲的原始分配结果。 */
    IM_STATUS copy_status = IM_STATUS_SUCCESS;                 /* 整帧复制或缩放的原始返回码。 */

    *stage = "input_layout";
    if (!image_nv12_valid(src) || src->fd < 0 || width <= 0 || height <= 0 ||
        width > 4096 || height > 4096 || ((width | height | storage_height) & 1) ||
        stride < width || (stride & 3) || storage_height < height)
    {
        if (src)
            LOG_ERROR("RGA rejected NV12 layout src=%dx%d stride=%d storage_height=%d fd=%d bytes=%zu "
                      "dst=%dx%d stride=%d storage_height=%d",
                      src->width, src->height, src->stride, src->storage_height, src->fd, src->size,
                      width, height, stride, storage_height);
        else
            LOG_ERROR("RGA rejected NV12 layout: missing source frame");
        return MEDIA_ERR_UNSUPPORTED;
    }
    /* 屏幕外的位图在无缩放且布局匹配时直接沿用采集缓冲。 */
    if (!blend_rect.width && src->width == width && src->height == height &&
        src->stride == stride && src->storage_height == storage_height &&
        src->size >= (size_t)stride * storage_height * 3 / 2)
    {
        *out = *src;
        return MEDIA_OK;
    }
    *stage = "allocate_dmabuf";
    /* 第一次实际需要 RGA 时才初始化，关闭 OSD 或复用采集缓冲时可省掉分配。 */
    if (!rga_state)
    {
        rga_state = calloc(1, sizeof(*rga_state));
        if (!rga_state)
        {
            LOG_ERROR("RGA state allocation failed bytes=%zu errno=%d", sizeof(*rga_state), errno);
            return MEDIA_ERR_NO_MEMORY;
        }
        /* 优先建立 DRM 缓冲池，DRM 分配失败后尝试板端旧版 SDK 使用的 ION。 */
        drm_group_status = mpp_buffer_group_get_internal(&rga_state->buffer_group, MPP_BUFFER_TYPE_DRM);
        if (drm_group_status != MPP_OK)
        {
            ion_group_status = mpp_buffer_group_get_internal(&rga_state->buffer_group, MPP_BUFFER_TYPE_ION);
            if (ion_group_status != MPP_OK)
            {
                LOG_ERROR("RGA buffer pool allocation failed drm_ret=%d ion_ret=%d",
                          drm_group_status, ion_group_status);
                free(rga_state);
                return MEDIA_ERR;
            }
        }
        *state = rga_state;
    }
    /* 按对齐后的行步进和存储行数分配。NV12 的 UV 平面占 Y 平面一半的空间。 */
    /* 例如 1920 × 1080 的画面采用 1920 × 1088 的存储布局时，需要 3,133,440 字节。 */
    output_bytes = (size_t)stride * storage_height * 3 / 2;
    allocation_status = reserve_buffer(rga_state->buffer_group, &rga_state->output_nv12_buffer,
                                       output_bytes, "nv12_output");
    if (allocation_status != MPP_OK)
    {
        LOG_ERROR("RGA buffer allocation failed buffer=nv12_output bytes=%zu mpp_ret=%d "
                  "dst=%dx%d stride=%d storage_height=%d", output_bytes, allocation_status,
                  width, height, stride, storage_height);
        return MEDIA_ERR_NO_MEMORY;
    }

    /* 借用输出缓冲的 DMA-BUF fd 作为 RGA 写入目标，完成后复用该 fd 交给 MPP。 */
    output_fd = mpp_buffer_get_fd(rga_state->output_nv12_buffer);
    if (output_fd < 0)
    {
        LOG_ERROR("RGA output DMA-BUF unavailable fd=%d size=%dx%d bytes=%zu",
                  output_fd, width, height, output_bytes);
        return MEDIA_ERR;
    }
    /* 分别描述采集缓冲和输出缓冲的可见尺寸、行步进及存储行数。 */
    /* 此处只填充 RGA 图像描述，后面的同步任务才读取源帧并写入输出缓冲。 */
    source_nv12 = wrapbuffer_fd_t(src->fd, src->width, src->height, src->stride,
                                  src->storage_height, RK_FORMAT_YCbCr_420_SP);
    output_nv12 = wrapbuffer_fd_t(output_fd, width, height, stride, storage_height, RK_FORMAT_YCbCr_420_SP);
    source_frame_rect.width = src->width;
    source_frame_rect.height = src->height;
    /* 保留原始采集帧，RGA 将全帧复制或缩放到 MPP 所需布局的输出缓冲。 */
    *stage = "copy_or_scale_nv12";
    copy_status = improcess(source_nv12, output_nv12, unused_pattern,
                            source_frame_rect, output_frame_rect, unused_pattern_rect, IM_SYNC);
    if (copy_status != IM_STATUS_SUCCESS)
    {
        LOG_ERROR("RGA full-frame operation failed stage=%s src_fd=%d src=%dx%d dst_fd=%d dst=%dx%d rga_ret=%d",
                  *stage, src->fd, src->width, src->height, output_fd, width, height, copy_status);
        return MEDIA_ERR;
    }
    /* blend_rect.width 为 0 表示没有可见 OSD，直接保留复制或缩放后的 NV12 帧。 */
    if (blend_rect.width)
    {
        /* patch 保存文字和底框的像素，以及位图原本要画在输出帧的哪个位置。
         * blend_rect 是将 patch 按画面边界裁剪并按 NV12 的 2×2 色度采样对齐后得到的矩形，
         * 决定 RGA 从 output_nv12 的哪一块读取背景并写回混合结果。
         * 对齐扩出的像素用透明前景补齐，文字仍按 patch 的原始坐标绘制。
         */
        blend_status = blend_region(rga_state, output_nv12, patch, blend_rect, stage);
        /* 混合失败时直接返回，避免把可能未完成的输出帧交给编码器或抓图。 */
        if (blend_status != MEDIA_OK)
            return blend_status;
    }
    /* 同步任务已完成。将输出视图交给 MPP，视频编码线程为抓图复制该帧时同步 CPU 读访问。 */
    *out = (ImageNv12){mpp_buffer_get_ptr(rga_state->output_nv12_buffer), output_bytes, output_fd, width, height,
                       stride, storage_height, 1};
    return MEDIA_OK;
}

/**
 * @brief 释放 RGA 任务使用的每路缓冲。
 * @param[in,out] rga_state 码流专用 RGA 状态，可以为空。
 */
void image_rga_destroy(ImageRga *rga_state)
{
    MPP_RET release_status = MPP_OK; /* MPP 缓冲池释放的原始返回码。 */

    if (!rga_state)
        return;
    /* 先归还各个缓冲，再释放负责分配它们的缓冲池。 */
    release_buffer(rga_state->foreground_rgba_buffer, "rgba_foreground");
    release_buffer(rga_state->background_rgba_buffer, "rgba_background");
    release_buffer(rga_state->output_nv12_buffer, "nv12_output");
    if (rga_state->buffer_group)
    {
        release_status = mpp_buffer_group_put(rga_state->buffer_group);
        if (release_status != MPP_OK)
            LOG_ERROR("RGA buffer pool release failed mpp_ret=%d", release_status);
    }
    free(rga_state);
}
#endif
