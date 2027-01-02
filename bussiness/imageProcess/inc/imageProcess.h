/**
 * @file imageProcess.h
 * @brief 码流 OSD 控制、NV12 帧处理和异步 JPEG 抓图。
 */
#ifndef IMAGE_PROCESS_H
#define IMAGE_PROCESS_H

#include <stddef.h>
#include <stdint.h>
#include "commonDef.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IMAGE_OSD_TEXT_SIZE 64       /**< OSD 文本缓冲容量，含结尾空字符。 */
#define IMAGE_SNAPSHOT_PATH_SIZE 256 /**< 抓图路径缓冲容量，含结尾空字符。 */

/** @brief 持有各路 OSD 状态和 JPEG 工作线程的图像处理实例。 */
typedef struct ImageProcess ImageProcess;

/** @brief 单路码流的 OSD 显示配置。 */
typedef struct {
    int enable;                    /**< OSD 开关，0 关闭，1 开启。 */
    int time_enable;               /**< 本地时间显示开关，0 隐藏，1 显示。 */
    int x;                         /**< 文字起始位置的横坐标，单位为像素。 */
    int y;                         /**< 文字起始位置的纵坐标，单位为像素。 */
    int scale;                     /**< 字体放大倍数，取 1 或 2。 */
    int background;                /**< 文字背景样式，0 透明，1 黑底。 */
    char text[IMAGE_OSD_TEXT_SIZE]; /**< 以空字符结尾的可打印 ASCII 文本，空串表示隐藏静态文字。 */
} ImageOsdConfig;

/** @brief 可按位组合的 OSD 更新字段。 */
enum {
    IMAGE_OSD_ENABLE = 1 << 0,     /**< 更新 OSD 开关。 */
    IMAGE_OSD_TIME = 1 << 1,       /**< 更新时间显示开关。 */
    IMAGE_OSD_X = 1 << 2,          /**< 更新文字横坐标。 */
    IMAGE_OSD_Y = 1 << 3,          /**< 更新文字纵坐标。 */
    IMAGE_OSD_SCALE = 1 << 4,      /**< 更新字体放大倍数。 */
    IMAGE_OSD_BACKGROUND = 1 << 5, /**< 更新背景样式。 */
    IMAGE_OSD_TEXT = 1 << 6        /**< 更新静态文本。 */
};

/** @brief 供控制线程查询的 OSD 状态快照。 */
typedef struct {
    ImageOsdConfig config;   /**< 最近一次生效的配置。 */
    uint64_t applied_version; /**< 已生效的配置版本号。 */
    uint64_t pending_version; /**< 待处理的配置版本号，0 表示没有待处理的更新。 */
    uint64_t failed_version;  /**< 最近一次记录的失败版本号，0 表示当前无失败记录。 */
    const char *backend;      /**< OSD 后端状态，指向静态字符串，由模块管理。
                               * off 表示关闭，rga 表示硬件叠加已生效。
                               * rga_error 表示 RGA 合成失败，mpp_error 表示 MPP 编码失败。 */
} ImageOsdStatus;

/** @brief 编码线程在帧边界获取的本帧处理计划。 */
typedef struct {
    ImageOsdConfig osd;    /**< 本帧采用的 OSD 配置副本。 */
    uint64_t osd_version;  /**< 本帧采用的配置版本号。 */
    uint64_t snapshot_id; /**< 本帧可供帧的抓图请求编号，0 表示无请求。 */
} ImageFramePlan;

/**
 * @brief 单缓冲连续 NV12 的借用视图，Y 平面起于缓冲首地址。
 * @note UV 平面偏移为 stride * storage_height。缓冲和 fd 由提供方管理。
 */
typedef struct {
    const uint8_t *data; /**< CPU 可读地址，仅通过 DMA-BUF 使用时允许为 NULL。 */
    size_t size;         /**< 从缓冲起点可访问的字节数。 */
    int fd;              /**< DMA-BUF 文件描述符，-1 表示仅使用 CPU 地址。 */
    int width;           /**< 可见宽度，单位为像素。 */
    int height;          /**< 可见高度，单位为像素。 */
    int stride;          /**< Y 和 UV 平面的行步进，单位为字节。 */
    int storage_height;  /**< 包含对齐填充的 Y 平面存储行数。 */
    int sync_cpu_read;   /**< 非零表示 CPU 读 RGA 输出前后需要进行 DMA-BUF 同步。 */
} ImageNv12;

/** @brief 已完成的单帧 JPEG 抓图信息。 */
typedef struct {
    int width;                           /**< JPEG 宽度，单位为像素。 */
    int height;                          /**< JPEG 高度，单位为像素。 */
    uint64_t frame_id;                   /**< 抓图对应的采集帧编号。 */
    uint64_t osd_version;                /**< 该帧采用的 OSD 配置版本号。 */
    size_t jpeg_size;                    /**< JPEG 文件大小，单位为字节。 */
    uint64_t encode_us;                  /**< JPEG 编码阶段耗时，单位为微秒。 */
    char path[IMAGE_SNAPSHOT_PATH_SIZE]; /**< 以空字符结尾的 JPEG 文件路径。 */
} ImageSnapshotResult;

/**
 * @brief 创建图像处理实例并启动 JPEG 工作线程，各路 OSD 初始关闭。
 * @param[in] stream_count 码流数量，须大于 0，码流索引从 0 开始。
 * @return 成功返回实例，由调用方通过 image_process_destroy() 释放。失败返回 NULL。
 */
ImageProcess *image_process_create(int stream_count);

/**
 * @brief 停止接收更新和抓图请求，唤醒等待抓图结果的调用线程。
 * @param[in,out] image 图像处理实例，允许为 NULL。
 * @note 可重复调用。工作线程由 image_process_destroy() 等待退出。
 */
void image_process_stop(ImageProcess *image);

/**
 * @brief 等待 JPEG 工作线程退出并释放实例及其缓冲。
 * @param[in,out] image 图像处理实例，允许为 NULL。
 * @note 调用前须确保编码线程、命令线程和查询线程已停止访问该实例。
 */
void image_process_destroy(ImageProcess *image);

/**
 * @brief 合并并提交指定码流的 OSD 配置，更新在后续帧处理时生效。
 * @param[in,out] image 已创建的图像处理实例。
 * @param[in] stream 目标码流索引，范围为 [0, stream_count)。
 * @param[in] update 提供本次选中字段的值，内容由模块复制。
 * @param[in] fields 至少一个 IMAGE_OSD_* 字段标志的按位组合。
 * @param[out] version 成功时返回已接收的配置版本号。
 * @return 接收成功返回 MEDIA_OK，否则返回对应的 MediaResult 错误码。
 * @note 调用 image_process_get_osd() 确认版本是否生效。
 */
MediaResult image_process_set_osd(ImageProcess *image, int stream,
                                 const ImageOsdConfig *update, unsigned fields,
                                 uint64_t *version);

/**
 * @brief 查询指定码流的生效配置、待处理版本及后端状态。
 * @param[in] image 已创建的图像处理实例。
 * @param[in] stream 目标码流索引，范围为 [0, stream_count)。
 * @param[out] status 成功时返回运行状态快照。
 * @return 查询成功返回 MEDIA_OK，否则返回对应的 MediaResult 错误码。
 */
MediaResult image_process_get_osd(ImageProcess *image, int stream, ImageOsdStatus *status);

/**
 * @brief 在帧开始时获取本帧的 OSD 配置和抓图请求编号。
 * @param[in,out] image 图像处理实例，允许为 NULL。
 * @param[in] stream 当前编码码流索引，范围为 [0, stream_count)。
 * @return 本帧处理计划。实例为空或已停止时返回全零计划。
 * @note 由该路编码线程调用，同一帧的合成、编码结果确认及抓图须使用同一计划。
 */
ImageFramePlan image_process_begin_frame(ImageProcess *image, int stream);

/**
 * @brief 校验连续 NV12 的几何、行步进和可见像素访问范围。
 * @param[in] frame 待校验的 NV12 视图，允许为 NULL。
 * @return 布局与范围有效返回 1，否则返回 0。
 */
int image_nv12_valid(const ImageNv12 *frame);

/**
 * @brief 按各自布局拷贝 NV12 的可见 Y 和 UV 像素。
 * @param[out] dst 容量充足且与源缓冲不重叠的目标地址。
 * @param[in] stride 目标 Y 和 UV 平面的行步进，单位为字节。
 * @param[in] storage_height 目标 Y 平面的存储行数，用于计算 UV 偏移。
 * @param[in] src 布局已校验且已完成所需 CPU 读同步的源 NV12 视图。
 * @note 目标步进和存储行数须分别覆盖可见宽度和高度。
 */
void image_nv12_copy(uint8_t *dst, int stride, int storage_height, const ImageNv12 *src);

/**
 * @brief 使用 RGA 按本帧配置合成 OSD，返回供 MPP 导入的 NV12 DMA-BUF。
 * @param[in,out] image 已创建的图像处理实例。
 * @param[in] stream 当前编码码流索引，范围为 [0, stream_count)。
 * @param[in] plan 启用 OSD 的本帧处理计划。
 * @param[in] src 提供有效 DMA-BUF 的采集帧视图。
 * @param[in] width 目标可见宽度，单位为像素。
 * @param[in] height 目标可见高度，单位为像素。
 * @param[in] output_stride MPP 所需的输出行步进，单位为字节。
 * @param[in] output_storage_height MPP 所需的输出 Y 平面存储行数。
 * @param[out] out 成功时返回借用视图。无可见叠加且布局匹配时可引用源帧。
 * @return 合成成功返回 MEDIA_OK，否则返回对应的 MediaResult 错误码。
 * @note 由该路编码线程调用。在该路下一次合成前消费输出。输出引用源帧时须同时保留源缓冲引用。
 */
MediaResult image_process_overlay(ImageProcess *image, int stream,
                                 const ImageFramePlan *plan, const ImageNv12 *src,
                                 int width, int height, int output_stride, int output_storage_height,
                                 ImageNv12 *out);

/**
 * @brief 根据 MPP 编码结果确认 OSD 生效版本或记录该版本失败。
 * @param[in,out] image 已创建的图像处理实例。
 * @param[in] stream 当前编码码流索引，范围为 [0, stream_count)。
 * @param[in] plan 用于合成本帧的处理计划。
 * @param[in] encode_result 0 表示 MPP 已产出本帧的编码包，非零表示失败。
 * @note 由该路编码线程在合成帧送入 MPP 并取得编码结果后调用。
 */
void image_process_finish_osd(ImageProcess *image, int stream, const ImageFramePlan *plan,
                              int encode_result);

/**
 * @brief 为本帧匹配的抓图请求复制 NV12 并唤醒 JPEG 工作线程。
 * @param[in,out] image 图像处理实例，允许为 NULL。
 * @param[in] stream 当前编码码流索引，范围为 [0, stream_count)。
 * @param[in] plan 本帧处理计划，包含需要供帧的抓图请求编号。
 * @param[in] src 可供 CPU 读取的最终 NV12 视图，传 NULL 表示本帧供帧失败。
 * @param[in] frame_id 采集帧编号。
 * @note 由该路编码线程调用。函数返回后，抓图任务只使用已复制的帧。
 */
void image_process_offer_snapshot(ImageProcess *image, int stream, const ImageFramePlan *plan,
                                  const ImageNv12 *src, uint64_t frame_id);

/**
 * @brief 提交单帧 JPEG 抓图请求并在调用线程等待文件发布结果。
 * @param[in,out] image 已创建的图像处理实例。
 * @param[in] stream 目标码流索引，范围为 [0, stream_count)。
 * @param[in] stream_name 目标码流名称，用于默认文件命名。
 * @param[in] path JPEG 文件路径，NULL 或空串使用默认目录及文件名。
 * @param[in] width 目标码流宽度，单位为像素，须为正偶数。
 * @param[in] height 目标码流高度，单位为像素，须为正偶数。
 * @param[out] result 成功时返回文件和对应帧的信息。
 * @return 抓图成功返回 MEDIA_OK，否则返回对应的 MediaResult 错误码。同路已有请求时返回 MEDIA_ERR_BUSY。
 * @note 此函数会阻塞等待，调用方须位于目标码流编码线程之外。
 */
MediaResult image_process_snapshot(ImageProcess *image, int stream, const char *stream_name,
                                  const char *path, int width, int height,
                                  ImageSnapshotResult *result);

#ifdef __cplusplus
}
#endif
#endif
