/**
 * @file ipcamDebug.h
 * @brief IpCam 运行期调试命令注册接口。
 */

#ifndef IPCAM_DEBUG_H
#define IPCAM_DEBUG_H

#include "ipcam.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @description: 注册 IpCam shell 调试命令。
 *
 * shell 命令服务的初始化、启动和释放由 main 程序负责，本接口只注册
 * IpCam 相关命令。
 */
int ipcam_debug_register_debug_commands(IpCamCtx *ctx);

#ifdef __cplusplus
}
#endif

#endif
