# RKMediaGateway WebRTC 浏览器测试页

## RK3568 内置设备管理页

Web 静态文件在仓库的 `thirdparty/web/`。在编译服务器执行 `./build/build.sh rk_ipcam Release`。CMake 在交叉编译 sysroot 中检测到 libevent 后，将管理服务编入 `rk_ipcam`，并将静态文件复制到 `build/output/web/`。部署时把 `build/output/rk_ipcam` 和整个 `build/output/web/` 一起复制到板端应用目录。例如在 `/opt/ipcam` 启动应用时，页面入口文件为 `/opt/ipcam/web/index.html`。若构建提示找不到 libevent，用包含 libevent 开发文件的 Buildroot sysroot 重新配置。`-DENABLE_IPCAM_WEB=OFF` 可以显式关闭这项构建功能。

在板端的部署目录启动应用。为管理页使用单独的随机令牌，至少 24 个字符，只允许字母、数字、`-` 和 `_`。可以用 `openssl rand -hex 24` 生成，再在启动时输入。

```sh
read -r -s RK_IPCAM_WEB_TOKEN
export RK_IPCAM_WEB_TOKEN
./rk_ipcam ipcam.toml
```

服务只有在设置管理令牌后才启动，监听板端 `127.0.0.1:8081`。可用 `RK_IPCAM_WEB_PORT` 修改端口，用 `RK_IPCAM_WEB_DIR` 指定静态文件目录。开发机通过已有的 SSH 账户转发端口。

```sh
ssh -N -L 8081:127.0.0.1:8081 <板端用户>@<板端IP>
```

在开发机打开 `http://127.0.0.1:8081/`，输入设备管理令牌并点击「读取设备」。页面会读取板端当前注册的设备和码流标识，然后可用原有信令地址及浏览器信令 Token 打开 WebRTC 预览。设备管理令牌只在当前页面内存中使用，刷新后重新输入。

板上验收时选一个设备支持的固定帧率，等待显示「已生效」，再切回自动。可用 `./ipcamctl getFps` 对照当前、目标帧率，用 `./ipcamctl getStatus` 对照主采集实测帧率。`202` 代表控制循环收到待处理请求，帧率在采集和编码事务完成后才显示生效。没有有效的采样窗口时，实测值显示「等待测量」。帧率覆盖是运行时设置。

## 本机 WebRTC 连通性测试

这是第一阶段浏览器连通性测试页面，用于验证：

- WebSocket 信令连接。
- 浏览器端 `RTCPeerConnection` 创建。
- 浏览器端 Offer 生成。
- Answer / ICE candidate 处理。
- DataChannel IPC 消息收发。
- 视频、音频 Track 接收。
- 主动发送 RTCP PLI/FIR，并统计关键帧到达和出图耗时。

从项目根目录在本机启动静态服务。测试入口位于 `test/webRTC/browser/index.html`，使用 `thirdparty/web/` 中的共享 WebRTC 脚本、样式和 worker。设备管理页面由板端 `rk_ipcam` 提供，帧率等管理操作在板端页面上联调。

```bash
cd RKMediaGateway
python3 -m http.server --bind 127.0.0.1 8081
```

浏览器访问：

```text
http://127.0.0.1:8081/test/webRTC/browser/
```

信令地址示例：

```text
ws://SIGNALING_HOST:8000/browser
```

如果使用 libdatachannel 示例里的按 ID 转发信令服务器，浏览器端 `Remote ID` 填 `server`，设备端 WebSocket 客户端使用 `server` 作为本地 ID。

第一阶段预期结果：

```text
WebSocket=open
PeerConnection=connected
ICE=connected 或 completed
DataChannel=open
IPC 日志里能看到 ping/pong
```

默认不要勾选“接收视频”。默认模式只生成 DataChannel Offer，适合验证第一阶段 IPC 通路。

后续接 H264 Track 时再勾选“接收视频”，浏览器 Offer 才会包含 `m=video` 和 `recvonly`。

设备端测试服务器：

```bash
cd RKMediaGateway
./build/build.sh webrtc_ws_server_test Debug
./build/output/webrtc_ws_server_test 8000 0.0.0.0
```

浏览器页面中的 WebSocket 地址填写：

```text
ws://设备IP:8000/browser
```

当前设备端测试服务器直接处理浏览器发来的 `offer` 和 `candidate`，不需要额外的 Python/Node 信令转发服务器。

H264 单文件视频测试：

```bash
./build/output/webrtc_ws_server_test 8000 0.0.0.0 /path/to/test_720p_30fps_baseline.h264 30
```

H264 文件需要是 Annex-B 裸流格式，也就是 ffmpeg `-f h264` 生成的 `00 00 00 01` 起始码格式。
启动后在浏览器页面勾选“接收视频”，再点击开始连接。浏览器 Offer 会携带 `m=video`，设备端会把单个 H264 文件解析成帧，Answer 添加 H264 sendonly Track，并通过 WebRTC RTP 通道循环发送给浏览器。

## PLI/FIR 关键帧恢复测试

视频正常播放且“请求状态”显示“就绪”后，点击“发送 PLI/FIR”。页面通过接收端 `RTCRtpScriptTransformer.sendKeyFrameRequest()` 请求设备输出关键帧，并显示：

- `关键帧到达`：从点击按钮到浏览器收到新编码关键帧的时间。
- `画面恢复`：从点击按钮到该关键帧被 `<video>` 实际呈现的时间。

浏览器允许根据当前解码状态决定不发送请求，因此 Promise 成功不等于设备一定收到 RTCP。最终需要同时执行设备端 `getWebRTC`，确认 `video pli rx` 和目标 session 的 `pli_rx` 增加。设备端 `PliHandler` 会将 PLI 和 FIR 统一交给关键帧请求逻辑。

该接口需要较新的浏览器。如果页面显示“浏览器不支持”，请升级浏览器；页面必须通过 HTTP/HTTPS 服务打开，不能直接双击 HTML 文件，因为测试依赖独立 Worker。
