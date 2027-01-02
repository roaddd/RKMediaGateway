/**
 * @file imageProcessInternal.h
 * @brief 图像处理模块内部的 OSD 位图和硬件接口。
 */
#ifndef IMAGE_PROCESS_INTERNAL_H
#define IMAGE_PROCESS_INTERNAL_H

#include <time.h>
#include "imageProcess.h"

#define IMAGE_OSD_PATCH_WIDTH 1024 /**< OSD 位图预留的最大宽度，单位为像素。 */
#define IMAGE_OSD_PATCH_HEIGHT 80  /**< OSD 位图预留的最大高度，单位为像素。 */

/**
 * @brief 一路码流的 OSD 字形缓存，由该路视频编码线程独占。
 * @note 坐标相对于输出帧，可因背景留边而为负。实际覆盖区域由 RGA 路径裁剪。
 */
typedef struct {
    uint64_t version; /**< 已渲染位图对应的 OSD 配置版本。 */
    time_t second;    /**< 渲染时间戳时使用的秒值，关闭时间显示时为 0。 */
    int x;            /**< 位图左上角在输出帧中的横坐标。 */
    int y;            /**< 位图左上角在输出帧中的纵坐标。 */
    int width;        /**< 位图有效宽度，也是 pixels 的行步进。 */
    int height;       /**< 位图有效高度，0 表示没有可绘制内容。 */
    uint8_t pixels[IMAGE_OSD_PATCH_WIDTH * IMAGE_OSD_PATCH_HEIGHT]; /**< 索引像素，0 透明、1 黑底、2 白字。 */
} ImageOsdPatch;

/**
 * @brief 按本帧配置生成时间和静态文字的位图。
 * @param[in,out] patch 当前编码线程持有的字形缓存。
 * @param[in] plan 本帧的 OSD 配置与版本快照。
 * @note 配置版本和时间秒值都未变化时直接复用现有位图。
 */
void image_osd_render(ImageOsdPatch *patch, const ImageFramePlan *plan);

/**
 * @brief 通过独立的 MPP 会话将一帧 NV12 编码为 JPEG。
 * @param[in] frame 抓图线程持有的可读 NV12 帧。
 * @param[out] jpeg 成功时返回 JPEG 缓冲，由调用方使用 free() 释放。
 * @param[out] jpeg_size 成功时返回 JPEG 字节数。
 * @return 编码成功返回 MEDIA_OK，否则返回对应的 MediaResult 错误码。
 */
MediaResult image_jpeg_encode(const ImageNv12 *frame, uint8_t **jpeg, size_t *jpeg_size);

#ifdef IMAGE_PROCESS_RGA
/** @brief 由当前码流编码线程独占的 RGA 合成缓冲和位图缓存状态。 */
typedef struct ImageRga ImageRga;
#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 同步完成 NV12 缩放和 OSD 叠加，返回满足 MPP 布局的 DMA-BUF 视图。
 * @param[in,out] state 该路码流的 RGA 状态指针，首次需要缓冲时分配实例。
 * @param[in] src 带有效 DMA-BUF 描述符的采集帧视图。
 * @param[in] width 输出帧可见宽度，单位为像素。
 * @param[in] height 输出帧可见高度，单位为像素。
 * @param[in] stride MPP 输入所需的行步进，单位为字节。
 * @param[in] storage_height MPP 输入所需的 Y 平面存储行数。
 * @param[in] patch 本帧使用的 OSD 位图。
 * @param[out] out 成功时返回借用视图，无可见叠加且布局一致时可引用源帧。
 * @param[out] stage 失败时返回当前处理阶段的静态字符串，供上层日志使用。
 * @return 处理成功返回 MEDIA_OK，否则返回对应的 MediaResult 错误码。
 * @note 输出须在该路下一次合成前使用。输出引用源帧时，调用方须保留源缓冲。
 */
MediaResult image_rga_overlay(ImageRga **state, const ImageNv12 *src,
                              int width, int height, int stride, int storage_height,
                              const ImageOsdPatch *patch, ImageNv12 *out,
                              const char **stage);

/**
 * @brief 释放某路码流的 RGA 状态及其持有的 DMA-BUF。
 * @param[in,out] state 码流专用 RGA 状态，可以为 NULL。
 * @note 调用方须先确保该路编码线程及输出缓冲的使用方已退出。
 */
void image_rga_destroy(ImageRga *state);
#ifdef __cplusplus
}
#endif

/**
 * @brief 在 CPU 访问 DMA-BUF 的前后执行缓存同步。
 * @param[in] fd 待同步的 DMA-BUF 文件描述符。
 * @param[in] write_access 1 表示 CPU 写访问，0 表示读访问。
 * @param[in] start 1 表示开始访问，0 表示结束访问。
 * @return ioctl 的结果，0 表示成功，非零表示失败。
 * @note 对同一次访问使用相同的访问方向，成对调用开始和结束。
 */
int image_dmabuf_sync(int fd, int write_access, int start);
#endif
#endif
