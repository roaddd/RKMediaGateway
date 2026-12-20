/**
 * @file ipcamSetup.h
 * @brief IpCam 资源初始化、硬件配置与输出装配内部接口。
 */
#ifndef IPCAM_SETUP_H
#define IPCAM_SETUP_H

#include "ipcamInternal.h"

#ifdef __cplusplus
extern "C" {
#endif

int init_ipcam_base(IpCam *ctx, const IpCamConfig *config);
int init_ipcam_isp(IpCam *ctx);
int init_ipcam_captures(IpCam *ctx);
int apply_ipcam_isp_ae_fps_constraint(IpCam *ctx, int target_fps);
int configure_ipcam_sensor_fps(IpCam *ctx);
int init_ipcam_video_encoders(IpCam *ctx);
int init_ipcam_audio(IpCam *ctx);
int init_ipcam_audio_talkback(IpCam *ctx);
int init_ipcam_outputs(IpCam *ctx);
void deinit_ipcam_outputs(IpCam *ctx);
int init_ipcam_record_file(IpCam *ctx);
int init_ipcam_runtime_stats(IpCam *ctx);

#ifdef __cplusplus
}
#endif
#endif
