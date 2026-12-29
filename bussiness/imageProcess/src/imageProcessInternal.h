/**
 * @file imageProcessInternal.h
 * @brief 图像处理模块内部的 OSD 位图和硬件接口。
 */
#ifndef IMAGE_PROCESS_INTERNAL_H
#define IMAGE_PROCESS_INTERNAL_H

#include <time.h>
#include "imageProcess.h"

#define IMAGE_OSD_PATCH_WIDTH 1024
#define IMAGE_OSD_PATCH_HEIGHT 80

typedef struct {
    uint64_t version;
    time_t second;
    int x;
    int y;
    int width;
    int height;
    uint8_t pixels[IMAGE_OSD_PATCH_WIDTH * IMAGE_OSD_PATCH_HEIGHT];
} ImageOsdPatch;

void image_osd_render(ImageOsdPatch *patch, const ImageFramePlan *plan);
MediaResult image_jpeg_encode(const ImageNv12 *frame, uint8_t **jpeg, size_t *jpeg_size);

#ifdef IMAGE_PROCESS_RGA
typedef struct ImageRga ImageRga;
#ifdef __cplusplus
extern "C" {
#endif
MediaResult image_rga_overlay(ImageRga **state, const ImageNv12 *src,
                              int width, int height, int stride, int storage_height,
                              const ImageOsdPatch *patch, ImageNv12 *out,
                              const char **stage);
void image_rga_destroy(ImageRga *state);
#ifdef __cplusplus
}
#endif
int image_dmabuf_sync(int fd, int write_access, int start);
#endif
#endif
