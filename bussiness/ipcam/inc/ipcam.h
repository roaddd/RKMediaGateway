/**
 * @file ipcam.h
 * @brief IpCam 设备应用核心的对外生命周期与统计查询接口。
 *
 * 对外仅暴露不透明句柄 IpCam 与启动配置，内部运行态结构定义在模块私有头文件
 * ipcamInternal.h 中。
 */
#ifndef IPCAM_H
#define IPCAM_H

#include <stdint.h>

#include "ipcamConfig.h"
#include "ipcamVideoPipelineStats.h"
#include "mediaFrameSourceStats.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct IpCam IpCam;

typedef struct {
    double fps;                                            /* 当前统计窗口内的平均帧率。 */
    uint64_t bytes;                                        /* 当前统计窗口内累计视频字节数。 */
} IpCamStreamStatsSnapshot;

typedef struct {
    IpCamStreamStatsSnapshot streams[IPCAM_MAX_STREAMS]; /* 各码流当前统计窗口快照。 */
} IpCamStatsSnapshot;

/**
 * @brief 校验配置、分配上下文并完成全部长生命周期资源初始化。
 * @param config 启动配置；字符串需在 ipcam 生命周期内保持有效。
 * @return 成功返回非空句柄；配置非法或资源初始化失败返回 NULL。
 */
IpCam *ipcam_create(const IpCamConfig *config);

/**
 * @brief 运行 IpCam 主循环，启动采集帧源、编码流水线和输出通道。
 * @param ipcam ipcam_create 返回的句柄。
 * @return 0 表示正常退出，-1 表示初始化或运行期错误。
 */
int ipcam_run(IpCam *ipcam);

/**
 * @brief 原子查询主循环是否仍在运行。
 * @return 正在运行返回 1；句柄为空或已停止返回 0。
 */
int ipcam_is_running(const IpCam *ipcam);

/**
 * @brief 唤醒主循环，使其读取已提交的控制命令结果或状态变更。
 */
void ipcam_notify_control(IpCam *ipcam);

/**
 * @brief 请求主循环退出；资源由 ipcam_destroy 统一释放。
 */
void ipcam_request_stop(IpCam *ipcam);

/**
 * @brief 释放全部资源并销毁句柄；允许传入 NULL。
 */
void ipcam_destroy(IpCam *ipcam);

/**
 * @brief 读取当前统计窗口快照。
 */
void ipcam_get_stats_snapshot(IpCam *ipcam, IpCamStatsSnapshot *snapshot);

/**
 * @brief 获取指定采集源的正式链路累计统计快照。
 * @return 成功返回 MEDIA_OK；参数或运行状态非法返回对应 MediaResult 错误码。
 */
MediaResult ipcam_get_capture_source_stats(IpCam *ipcam,
                                           int source_idx,
                                           MediaFrameSourceStats *stats);

/**
 * @brief 获取指定视频流的正式编码 pipeline 累计统计快照。
 * @return 成功返回 MEDIA_OK；参数或运行状态非法返回对应 MediaResult 错误码。
 */
MediaResult ipcam_get_video_pipeline_stats(IpCam *ipcam,
                                           int stream_idx,
                                           IpCamVideoPipelineStats *stats);

#ifdef __cplusplus
}
#endif
#endif
