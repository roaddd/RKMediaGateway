/**
 * @file ipcamControl.h
 * @brief IpCam 运行期控制事务、网络反馈与统计刷新接口。
 */
#ifndef IPCAM_CONTROL_H
#define IPCAM_CONTROL_H

#include <stdint.h>

#include "ipcamInternal.h"
#include "mediaCapability.h"
#include "ipcamPipeline.h"
#include "audioFrameSource.h"
#include "mediaFrameSource.h"
#include "threadMessageQueue.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IPCAM_FPS_TRANSITION_IDLE = 0,
    IPCAM_FPS_TRANSITION_SENSOR_PENDING,
    IPCAM_FPS_TRANSITION_ENCODERS_PENDING
} IpCamVideoControlTransitionPhase;

typedef struct {
    IpCamVideoControlTransitionPhase phase; /* 当前异步视频控制阶段。 */
    uint64_t next_request_id;             /* 下一个事务请求编号。 */
    uint64_t request_id;                  /* 当前事务请求编号。 */
    uint64_t retry_after_ts_us;           /* 失败后允许再次投递的时间。 */
    int target_fps;                       /* 当前事务目标帧率。 */
    uint32_t encoder_pending_mask;        /* 等待结果的编码器集合。 */
    uint32_t encoder_success_mask;        /* 已成功编码器集合。 */
    uint32_t encoder_failed_mask;         /* 待重试编码器集合。 */
    int rejected_target_fps;              /* 最近被能力准入拒绝的目标帧率；0 表示无拒绝记录。 */
    MediaVideoCapabilityCode rejection_code; /* 最近一次能力拒绝原因，用于目标变化诊断。 */
} IpCamVideoControlTransition;

/** @description: 运行期Sensor目标帧率与实际采集帧率检查器的私有状态。 */
typedef struct {
    uint64_t baseline_ts_us;       /* 当前统计窗口起点。 */
    uint64_t baseline_frames;      /* 窗口起点的主采集源累计帧数。 */
    uint32_t consecutive_mismatch; /* 连续不一致窗口数。 */
    int expected_fps;              /* 当前采样基线对应的已提交Sensor目标帧率。 */
    int baseline_valid;            /* 是否已有可用于计算增量的窗口起点。 */
    int warning_active;            /* 是否已经输出过持续不一致告警。 */
    int suspended;                 /* 切换事务或收敛期内是否已发布暂停状态。 */
} IpCamCaptureFpsMonitor;

typedef struct {
    IpCamPipeline pipeline;                               /* 运行期音视频编码流水线。 */
    /* todo:下面三个成员变量可以合并成数组 */
    MediaFrameSource frame_sources[IPCAM_MAX_CAPTURE_SOURCES]; /* 视频帧源线程对象。 */
    int frame_source_inited[IPCAM_MAX_CAPTURE_SOURCES];  /* 对应视频帧源是否已初始化。 */
    int frame_source_started[IPCAM_MAX_CAPTURE_SOURCES]; /* 对应视频帧源线程是否已启动。 */
    AudioFrameSource audio_source;                               /* 音频帧源线程对象。 */
    int audio_source_inited;                                     /* 音频帧源是否已初始化。 */
    ThreadMessageQueue result_queue;                              /* 所有 worker 共用的执行结果队列。 */
    int result_queue_inited;                                      /* 结果队列是否初始化成功。 */
    IpCamVideoControlTransition video_control_transition;      /* 运行期视频控制异步事务。 */
    uint64_t last_capture_stats_refresh_us;                       /* 上次缓存采集统计快照的时间。 */
    IpCamCaptureFpsMonitor capture_fps_monitor;             /* Sensor目标帧率与实际采集帧率检查器。 */
} IpCamRunResources;

void ipcam_handle_output_network_feedback(const MediaOutputNetFeedbackInfo *feedback,
                                          void *userdata);
int process_ipcam_control_and_stats(IpCam *ctx, IpCamRunResources *res);
int refresh_capture_source_stats(IpCam *ctx, IpCamRunResources *res, int force_refresh);

/** @brief 在初始化、控制循环推进和停止时发布帧率快照。 */
void ipcam_publish_fps_status(IpCam *ctx, int ready, int switching);

/** @brief 获取控制循环最近发布的帧率策略副本，供调试输出使用。 */
MediaLightFpsState ipcam_get_light_fps_snapshot(IpCam *ctx);

#ifdef __cplusplus
}
#endif
#endif
