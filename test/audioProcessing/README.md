# 独立音频 AEC 模块与离线测试（第二步）

## 1. 本步范围

本步新增 `bussiness/audioProcessing`，封装已经验证的 WebRTC Audio Processing 2.1（AEC3）。只实现算法模块及独立契约/文件回放测试，不修改网关、ALSA、AudioTalkback 或编码组的正式运行链路；NS、AGC 关闭。

后续接入时，一套实际播放/采集链路使用一个实例：播放方向提交最终实际播放的 PCM，采集方向处理一次，然后所有编码组共用同一份处理后 PCM。模块不依赖 WebRTC 会话或协议；不应每个编码组创建一个 AEC。

本轮测试通过不代表真实声学回声已消除。下一步才验证声卡缓冲延迟、参考对齐、远端单讲、近端单讲和双讲。

后续已增加 [Mic 与软件播放参考基础验证](duplex/README.md)：独立录放程序先关闭 AEC，保存真实采集、软件播放参考与时序证据；该目标不依赖 APM SDK，不改正式网关链路。完整命令和人工验收要求见该文档。

## 2. 目录与 Interface

- `bussiness/audioProcessing/inc/audioProcessing.h`：唯一公共头，纯 C Interface；只暴露不透明句柄、PCM 视图、配置和统计，返回 `MediaResult`。
- `bussiness/audioProcessing/src/audioProcessing.cpp`：C 入口、资源生命周期和异常隔离。
- `bussiness/audioProcessing/src/audioProcessor.h/.cpp`：内部 C++ 类，持有 APM、参考环形队列和处理状态；不再套 Pimpl 或假想的多算法继承层。
- `audio_processing_test.cpp`：直接通过公共 Interface 调用真实 APM，包含 C11 头文件编译检查。
- `audio_processing_replay_test.cpp`：成对 PCM 文件离线输入，输出处理后的 PCM。
- `test_replay.sh`：文件工具的 6 个黑盒回归用例，兼容板端 BusyBox，不需要 Python。

公共操作为 `create/destroy`、`submit_render`、`process_capture`、`set_aec_enabled`、`reset`、`get_config/get_stats`。配置必须完整填写；非法参数直接报错，不填充缺省值，不隐式重采样、混音或选择硬件声道。

## 3. 格式、线程和直通约定

### 3.1 PCM 格式

- 交错 S16_LE；采样率支持 8/16/32/48 kHz。采集/输出声道为 1 或 2，播放参考独立配置为 1 或 2。
- 两方向采样率必须一致，声道数允许不同；输出采样数、声道及 PTS 保持采集输入不变。
- 每次输入为完整的 10 ms 整数倍，最大 120 ms。48 kHz 的 20 ms 是**每声道 960 个采样**；双声道共 1920 个 `int16_t`，即 3840 字节。
- 模块内部按 10 ms 调用 APM；不在此处建立采样率转换或任意长度 FIFO。
- `output.capacity_samples` 是所有声道的采样总数，不是字节数。允许原地处理，也允许独立输出缓冲。

### 3.2 线程与参考缓存

播放线程只复制参考到预分配的有界环形队列，不执行 APM；返回后可复用输入存储。采集线程取走参考快照、释放参考锁，再执行 APM。采集处理、重置及开关操作共用处理锁，保证算法状态串行。调用方仍须保证每个方向的数据顺序。

参考队列容量按 10 ms 块计。溢出时丢最旧块、保留新块，记录计数并限频告警；下一次采集先重置 APM，避免把断裂的参考历史继续当作连续流。包装层不逐帧申请参考存储；APM 自身的内部初始化/分配不在此承诺范围内。

### 3.3 三种成功输出

| mode | 行为 | PCM 是否逐采样保持 |
|---|---|---|
| `AEC` | 使用真实参考调用 APM | 不保证；算法会改变信号 |
| `BYPASS_DISABLED` | AEC 全局关闭 | 是 |
| `BYPASS_NO_REFERENCE` | 尚未收到参考，或参考已过期 | 是 |

参考过期按**本机单调时钟**与最近提交时刻判断，不使用 RTP PTS。暂时没有新参考块、但此前参考尚有效时仍可继续处理；不重复喂旧参考、不人为补静音。播放停止、XRUN、切换说话人等明确的不连续事件应调用 `reset`；真正播放静音时应提交实际静音 PCM。

`path_delay_ms` 是本地播放参考到对应采集的路径延迟估计，不是网络 RTT，不能直接拿 ICE RTT 填入。正式值需要下一步结合 ALSA 排队量和采样时序测量。

切换开关或 reset 会清旧参考和算法历史，但保留累计统计。再次启用后需重新提交参考。销毁前必须停止所有访问句柄的线程。

## 4. 算法 SDK 准备

固定依赖见 [第一步依赖验证](../webRTC/apm_dependency_validation/README.md)。本地和编译服务器已放入同一份经验证的 ARM64 SDK：

```text
thirdparty/webrtc-apm/
  inc/webrtc-audio-processing-2/
  inc/absl/
  lib/libwebrtc-audio-processing-2.so.1
  licenses/
  VERSION.txt
```

该目录受 Git 忽略规则保护，不随源码提交。Abseil 已静态链接到 APM，共享库不需要再部署独立 Abseil `.so`。不要误将 ARM64 库用于 x86 本机运行，也不要替换板端系统 libc/libstdc++。

若需重新打包第一步 SDK，在虚拟机执行：

```sh
cd /home/topeet/source_code/webRTC-APM
bash validation/package_sdk.sh
```

脚本生成 `build/rkmgw-apm-2.1-rk3568-sdk.tar`。默认安装目录、来源提交和校验信息见上述第一步文档。Windows 解包应保留实际文件名 `.so.1`，无需依赖符号链接。

## 5. 构建命令

### 5.1 随项目构建

编译服务器更新源码后：

```sh
cd /home/topeet/source_code/RKMediaGateway
sh build/build.sh audio_processing_test Release
```

这一测试子目录会同时生成 `build/output/audio_processing_test` 和 `build/output/audio_processing_replay_test`。`all` 也会构建二者，要求已准备 APM SDK；其他单独目标不会额外依赖 APM。

生产程序尚未链接或调用本模块，所以本步不会改变各输出协议当前音频内容，也没有新增 TOML 算法开关。

### 5.2 只构建本模块及测试（不依赖 MPP/ALSA/网关其他三方库）

```sh
cd /home/topeet/source_code/RKMediaGateway
export LD_LIBRARY_PATH=/home/topeet/source_code/linux/rk356x_linux/rk356x_linux/prebuilts/gcc/linux-x86/aarch64/gcc-buildroot-9.3.0-2020.03-x86_64_aarch64-rockchip-linux-gnu/lib:${LD_LIBRARY_PATH:-}
cmake -S test/audioProcessing -B build/audio-processing-only \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/build/rk3568.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build/audio-processing-only -- -j4
```

若服务器 CMake 为 3.10，不支持 `-S/-B`，使用等价命令：

```sh
mkdir -p /home/topeet/source_code/webRTC-APM/build/audio-processing-only
cd /home/topeet/source_code/webRTC-APM/build/audio-processing-only
export LD_LIBRARY_PATH=/home/topeet/source_code/linux/rk356x_linux/rk356x_linux/prebuilts/gcc/linux-x86/aarch64/gcc-buildroot-9.3.0-2020.03-x86_64_aarch64-rockchip-linux-gnu/lib:${LD_LIBRARY_PATH:-}
cmake /home/topeet/source_code/RKMediaGateway/test/audioProcessing \
  -DCMAKE_TOOLCHAIN_FILE=/home/topeet/source_code/RKMediaGateway/build/rk3568.cmake \
  -DCMAKE_BUILD_TYPE=Release
cmake --build . -- -j4
```

默认 SDK 固定在项目 `thirdparty/webrtc-apm`，特殊验证目录可显式传 `-DRKMGW_APM_ROOT=/absolute/sdk/path`。不能在 x86 编译服务器执行 ARM64 程序或 `ctest`；如需本机测试，必须先准备同版本、同目录布局的 x86 SDK，并在全新构建目录使用宿主编译器。

## 6. TFTP 部署与板端验证

以下按 5.1 的输出位置打包；若使用 5.2，则只替换前两条 `cp` 的二进制来源。所有运行库只为测试进程指定局部路径。

### 6.1 编译服务器准备普通 tar 包

```sh
cd /home/topeet/source_code/RKMediaGateway
mkdir -p /home/topeet/source_code/webRTC-APM/build/stage2-package
cp build/output/audio_processing_test /home/topeet/source_code/webRTC-APM/build/stage2-package/
cp build/output/audio_processing_replay_test /home/topeet/source_code/webRTC-APM/build/stage2-package/
cp test/audioProcessing/test_replay.sh /home/topeet/source_code/webRTC-APM/build/stage2-package/
cp thirdparty/webrtc-apm/lib/libwebrtc-audio-processing-2.so.1 /home/topeet/source_code/webRTC-APM/build/stage2-package/
cd /home/topeet/source_code/webRTC-APM/build/stage2-package
md5sum audio_processing_test audio_processing_replay_test test_replay.sh \
  libwebrtc-audio-processing-2.so.1 > MD5SUMS
tar -cf /home/tftptest/rkmgw-audio-processing-stage2.tar \
  audio_processing_test audio_processing_replay_test test_replay.sh libwebrtc-audio-processing-2.so.1 MD5SUMS
md5sum /home/tftptest/rkmgw-audio-processing-stage2.tar
```

### 6.2 开发板执行

文档统一使用不含个人信息的示例测试目录 `/opt/rkmedia_gateway/test`。请先将文件部署到该目录；这里只调整文档，不会自动迁移设备上的现有文件。

```sh
mkdir -p /opt/rkmedia_gateway/test
cd /opt/rkmedia_gateway/test
mkdir -p audio-processing-stage2
cd audio-processing-stage2
tftp -g -r rkmgw-audio-processing-stage2.tar 192.168.1.2
md5sum rkmgw-audio-processing-stage2.tar
tar -xf rkmgw-audio-processing-stage2.tar
md5sum -c MD5SUMS
chmod +x audio_processing_test audio_processing_replay_test

LD_LIBRARY_PATH="$PWD" ./audio_processing_test > contract.log 2>&1
contract_ret=$?
cat contract.log
echo "contract_exit=$contract_ret"

LD_LIBRARY_PATH="$PWD" sh test_replay.sh "$PWD/audio_processing_replay_test" > replay.log 2>&1
replay_ret=$?
cat replay.log
echo "replay_exit=$replay_ret"
```

期望两个退出码都为 `0`，契约测试打印 9 组 `[OK]` 以及总通过，文件测试打印 6 项通过。非法配置和非法 PCM 用例会**主动触发 ERROR 日志**，溢出用例会主动触发 WARN；不能只凭出现 ERROR/WARN 判断整个回归失败，应同时看用例断言和退出码。

无需停止网关，不会播放任何测试音。程序直接输出终端，不经过 common-logger 的文件重定向。

## 7. 已有成对录音的离线验证

录音必须是同一段时间、已确认参考含义的两路 S16_LE PCM，而不是 Opus 包或 WAV 容器。下面只是格式为 48 kHz、采集单声道、参考双声道的命令示例，`40 ms` 不是已经测得的板端延迟。

```sh
# output 路径必须不存在，程序拒绝覆盖已有文件。
LD_LIBRARY_PATH="$PWD" ./audio_processing_replay_test \
  capture.pcm render.pcm capture_aec_off.pcm 48000 1 2 40 0
off_ret=$?
echo "off_exit=$off_ret"
cmp capture.pcm capture_aec_off.pcm

LD_LIBRARY_PATH="$PWD" ./audio_processing_replay_test \
  capture.pcm render.pcm capture_aec_on.pcm 48000 1 2 40 1
on_ret=$?
echo "on_exit=$on_ret"
wc -c capture.pcm capture_aec_on.pcm
```

两路必须等时长，且各自长度为 20 ms 整数倍，否则明确失败；错误时可能留下部分输出，不能把它作为完整结果。它只是离线算法入口，不负责估算任意录音的真实时差，也不替代下一步 ALSA 链路测试。

## 8. 第二步实测记录

2026-11-08：在指定虚拟机、独立目录 `/home/topeet/source_code/webRTC-APM` 交叉编译；开发板执行真实 ARM64 程序。旁路和参考/采集主路径分别执行过“未实现时失败 → 实现后成功”的测试。新增源文件以 `-Wall -Wextra -Werror` 检查。

板端结果和精确构建记录保存在 [results](results/)。合成 PCM 的成功标准是格式、状态、生命周期、输出存储和错误处理契约，**不是 AEC 效果验收**。真实喇叭回声、近端语音保护、双讲、长时钟漂移及真实负载均需后续验证。
