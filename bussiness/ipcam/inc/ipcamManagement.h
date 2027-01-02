/**
 * @file ipcamManagement.h
 * @brief IPC 管理操作以及供 Web 和命令行读取的设备状态。
 */
#ifndef IPCAM_MANAGEMENT_H
#define IPCAM_MANAGEMENT_H

#include "mediaCapability.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct IpCam IpCam;

/** @brief 帧率请求的同步校验与接收结果。 */
typedef enum {
    IPCAM_FPS_ACCEPTED,
    IPCAM_FPS_INVALID,
    IPCAM_FPS_NOT_READY,
    IPCAM_FPS_DISABLED,
    IPCAM_FPS_UNSUPPORTED
} IpCamFpsRequestCode;

typedef struct {
    IpCamFpsRequestCode code;                  /* 请求能否提交给控制循环。 */
    MediaResult capability_result;             /* 能力校验的原始返回值。 */
    MediaVideoCapabilityValidation validation; /* 能力拒绝时的详细原因。 */
} IpCamFpsRequestResult;

typedef struct {
    int ready;           /* 采集和编码线程已经启动，控制循环可处理请求。 */
    int enabled;         /* 启动配置是否开启动态帧率。 */
    int manual;          /* 当前已启用手动帧率覆盖。 */
    int current_fps;     /* 采集和编码事务已确认的档位。 */
    int target_fps;      /* 控制循环发布的目标档位。 */
    int switching;       /* 有新的请求待处理，或硬件切换尚未确认。 */
    int measured_valid;  /* 实测值对应当前已确认的档位。 */
    double measured_fps; /* 主采集源的实测帧率。 */
} IpCamFpsStatus;

/**
 * @brief 校验帧率并向设备控制循环提交请求。
 * @param ctx 已初始化的 IPC 实例。
 * @param fps 固定档位，传 0 时解除手动覆盖。
 * @return 请求校验结果。ACCEPTED 表示已接收，硬件生效状态由快照查询。
 */
IpCamFpsRequestResult ipcam_request_capture_fps(IpCam *ctx, int fps);

/** @brief 读取已初始化 IPC 实例的帧率状态一致性快照。 */
IpCamFpsStatus ipcam_get_fps_status(IpCam *ctx);

/** @brief 将请求结果转换为可供接口和调试输出使用的描述。 */
const char *ipcam_fps_request_message(IpCamFpsRequestCode code);

/**
 * @brief 读取实际 WebRTC 配置中的设备 ID 与逻辑码流 ID。
 * @param ipcam 已初始化的 IPC 实例。
 * @param device_id 输出设备 ID，借用至实例销毁。
 * @param stream_id 输出码流 ID，借用至实例销毁，未启用时为空字符串。
 */
void ipcam_get_webrtc_identity(const IpCam *ipcam, const char **device_id, const char **stream_id);

#ifdef __cplusplus
}
#endif

#endif
