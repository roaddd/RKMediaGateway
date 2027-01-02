/**
 * @file ipcamWeb.h
 * @brief IPC 内置 Web 通信模块的启停接口。
 */
#ifndef IPCAM_WEB_H
#define IPCAM_WEB_H

struct IpCam;
struct IpCamWebServer;

/**
 * @brief 启动板端 Web 监听和独立事件循环。
 * @param ipcam 已初始化且在 Web 服务生命周期内有效的业务实例。
 * @return 服务句柄。未启用或启动失败时返回空指针。
 */
IpCamWebServer *ipcam_web_start(IpCam *ipcam);

/** @brief 停止监听并等待 Web 线程退出，允许传空指针。 */
void ipcam_web_stop(IpCamWebServer *server);

#endif
