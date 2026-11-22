# APM 源码选型与实施验证过程

## 2026-11-22 更新：诊断修改归入独立APM工程

以下2026-11-08章节保留为最初选型和SDK验证记录。当前诊断SDK不再由网关保存或应用patch；依赖源码及构建流程改为：

| 项目 | 当前值 |
|---|---|
| 官方上游 | <https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing> |
| 上游基线 | `846fe90a289f58b7c9303a635142aa2c7caa93e5`（v2.1） |
| APM本地维护分支 | `rkmgw/apm-2.1-diagnostics` |
| APM维护提交 | `141d9b45a542db582a6d4c743568eae477453102` |
| 构建入口 | APM源码工程的 `rkmgw/build_diagnostic_sdk.sh` |

维护提交直接修改 `audio_processing_impl.cc` 和 `audio_processing_builder_impl.cc`：修复线性输出开关传递，并增加内置残余回声检测器安装入口。APM源码仓库同时维护中文说明和构建脚本；SDK的 `VERSION.txt` 记录实际源码提交，`linear_export.sha256` 绑定产物共享库。SDK构建不再应用补丁，不自动拉取移动的最新分支。

维护分支当前只存在于编译服务器的APM本地仓库，尚未发布到远端；官方地址只能取得基线，不能取得本地维护提交。迁移机器时须另外同步该维护分支（包括其Git历史），再按固定提交构建，不应重新克隆官方v2.1后假定已含诊断修改。

网关仅消费 `inc/`、`lib/`、来源和许可证文件；保留编译期hash检查、运行期能力检查及公开接口测试，不包含第三方源码维护流程。当前构建与部署命令以 [双工测试README第9.1节](../../../../test/audioProcessing/duplex/README.md) 为准；下文旧版 `validation/package_sdk.sh` 仅用于追溯首轮非诊断SDK，不能代替当前诊断SDK。

本次已从该维护提交通过APM工程脚本重新构建宿主与RK3568 SDK；网关的5项宿主CTest和包装层ASan/UBSan回归通过，ARM64模拟器的15组公开接口测试通过，双工测试程序交叉构建成功。没有启动开发板录放；这些结果只确认迁移后的构建和接口行为，不代替声学效果或板端性能验收。

## 1. 文档范围与结论

本文记录音频回声消除工作的前两步：如何确定源码、固定依赖、验证 RK3568 交叉编译和最小运行，以及如何形成独立 `audioProcessing` 模块。记录基线为 2026-11-08，不代表推荐无条件采用某个“最新版本”。

| 阶段 | 已完成内容 | 尚不能证明的内容 |
|---|---|---|
| 第一步：依赖验证 | 固定 APM/Abseil，交叉编译 ARM64 库，检查 ABI，开发板执行 4 个最小用例 | 真实回声消除效果、完整网关实时性能 |
| 第二步：独立模块 | C Interface、参考队列、分块处理、开关/重置/统计，9 组契约与 6 项离线文件测试 | ALSA 真实延迟、声学参考对齐、近端保护、双讲和长时漂移 |
| 后续阶段 | 独立真实播放/采集验证，再接入公共 PCM 编码链路 | 当前尚未完成 |

目前没有把 APM 接入正式网关，没有新增生产 TOML 算法开关，也没有改变现有编码组实际接收的 PCM。配套说明见 [模块详细设计](02_audioProcessing模块详细设计.md)。

## 2. 从需求确定依赖范围

### 2.1 需要的是音频算法，不是另一套网络栈

目标是处理设备侧声学回声：取得实际播放 PCM 作为参考，取得麦克风 PCM 作为采集输入，执行 AEC，再让全部音频编码组共用这一份处理结果。

本次不需要更换现有 WebRTC 信令、ICE、RTP、DTLS/SRTP 实现，也不需要为了 AEC 引入完整 `libwebrtc`。

因此选择范围收敛为 WebRTC AudioProcessing 的独立 Linux 封装。APM 是算法依赖；项目中的 `audioProcessing` 则封装配置、缓存、线程契约和错误处理，两者不是同一个层次。

### 2.2 为什么选择 freedesktop 独立封装

该项目把 WebRTC AudioProcessing 整理成适合 Linux 打包的独立库，提供 Meson 构建入口，适合嵌入式 Linux 的交叉编译验证。来源见 [APM 官方项目说明](https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/)。

选择依据是工程接入范围、可固定的源码和可验证的目标构建，不是已经证明它在本硬件上比所有其他算法音质更好。本轮没有完成多种 AEC 算法的真实声学横向评测。

先前检查过 1.3 的构建要求，但最终实际编译和上板验证采用的是 2.1，不能把“考虑过旧版本”误写成“最终只能用旧版本”。

## 3. 源码地址与固定版本

### 3.1 APM

| 项目 | 固定内容 |
|---|---|
| 项目 | `webrtc-audio-processing` |
| 官方 Git 仓库 | `https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing.git` |
| 验证发行版 | `v2.1` |
| 验证提交 | `846fe90a289f58b7c9303a635142aa2c7caa93e5` |
| 算法代码基线 | WebRTC M131，依据固定版本源码 `NEWS`；2.1 延续 2.0 基线并包含构建/安装修正 |
| 构建方式 | Meson + Ninja |

源码入口：[v2.1 源码树](https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing/-/tree/v2.1)、[固定提交源码树](https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing/-/tree/846fe90a289f58b7c9303a635142aa2c7caa93e5)、[固定版本 NEWS](https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing/-/blob/846fe90a289f58b7c9303a635142aa2c7caa93e5/NEWS)。

实施时先在本机确定项目来源和版本，再在编译虚拟机检出，而不是在虚拟机反复搜索并混用不同来源的同名库。复现时检查 tag 和 commit；只写 `git clone` 不固定提交，不能说明以后构建的源码仍与本轮一致。

### 3.2 Abseil 与 Meson 补丁

| 项目 | 实际验证基线 | 来源 |
|---|---|---|
| Abseil C++ | `20240722.0` | [官方发行说明](https://github.com/abseil/abseil-cpp/releases/tag/20240722.0) |
| 源码归档 | `abseil-cpp-20240722.0.tar.gz` | [固定版本归档](https://github.com/abseil/abseil-cpp/releases/download/20240722.0/abseil-cpp-20240722.0.tar.gz) |
| 构建补丁 | `abseil-cpp_20240722.0-3_patch.zip` | [Meson wrapdb 补丁](https://wrapdb.mesonbuild.com/v2/abseil-cpp_20240722.0-3/get_patch) |

补丁用于提供 Meson 构建描述，不是本项目修改 AEC 算法。校验值固定在脚本中：

```text
Abseil 源码：f50e5ac311a81382da7fa75b97310e4b9006474f9560ac46f54a9967f07d4ae3
Meson 补丁：12dd8df1488a314c53e3751abd2750cf233b830651d168b6a9f15e7d0cf71f7b
```

**投产前风险项：**上游 `20240722.0` 发行说明已提示哈希容器分配/调整容量中的整数溢出问题，建议更新到 `20240722.1`，见[上游修复说明](https://github.com/abseil/abseil-cpp/commit/5a0e2cb5e3958dd90bb8569a2766622cb74d90c1)。

本文保留 `20240722.0` 是为了如实记录已经构建和运行的历史基线，不是认定其可直接投产。当前 APM 调用链是否能触发该问题尚未分析；应单独评估兼容的修复版本，重新固定源码、补丁及哈希，重跑 ABI、模块与声学回归。不能仅替换一个头文件或静态库就宣布升级完成。本次文档工作没有修改依赖产物。

## 4. 隔离验证目录和脚本

### 4.1 路径约定

文档只使用中性示例路径，不记录个人目录、登录凭据或真实公网地址。下列变量须按实际环境设置，不会自动迁移已有文件。

```sh
export APM_WORK_ROOT=/opt/rkmgw-dev/webRTC-APM
export PROJECT_ROOT=/opt/rkmgw-dev/RKMediaGateway
export RK3568_TOOLCHAIN_ROOT=/opt/rk3568-sdk/toolchain
export RK3568_SYSROOT=/opt/rk3568-sdk/sysroot
export TFTP_ROOT=/srv/tftp
```

独立依赖脚本支持显式工作根目录及工具链环境变量。项目自己的 `build/rk3568.cmake` 仍须与本机 SDK 对齐，不能误以为这些变量会改写该文件。

```text
webRTC-APM/
├── downloads/                       # 固定归档、wheel、SHA-256 缓存
├── sources/webrtc-audio-processing-2.1/
├── tools/                           # 私有宿主 Python、Meson、Ninja
├── validation/                      # 验证脚本副本
├── build/apm-2.1-rk3568/
├── install/apm-2.1-rk3568/
├── build/deploy-apm-2.1/             # 第一阶段最小测试包内容
├── stage2-source/                    # 第二阶段独立模块验证源码
├── stage2-project/                   # 项目构建入口验证副本
└── logs/
```

源码、工具、安装产物和证据分开保存，避免在正式项目工作区直接试验依赖，也避免覆盖服务器已有配置修改。

### 4.2 仓库中的验证文件

下表文件位于 [apm_dependency_validation](../../../../test/webRTC/apm_dependency_validation/)：

| 文件 | 作用 |
|---|---|
| `download_deps.ps1` | 本机下载固定工具和 Abseil 缓存，检查 SHA-256 |
| `bootstrap.sh` | 校验缓存，展开隔离工具，检出并校验 APM commit |
| `rk3568-cross.ini.in` | 明确编译器、sysroot、AArch64、小端及 Cortex-A55 参数 |
| `build.sh` | 配置 Meson、固定 Abseil fallback、交叉编译和安装 |
| `apm_smoke_test.cpp` | 不打开声卡的处理、重置和旁路最小验证 |
| `build_smoke.sh` | 使用安装后的 SDK 编译外部程序，检查 ELF、依赖并打包 |
| `run_smoke.sh` | 板端校验文件并执行测试 |
| `package_sdk.sh` | 整理头文件、真实 SONAME 库及许可证 |

## 5. 实际实施顺序

### 5.1 本机确定来源，准备缓存

先核对官方项目、tag、commit 和依赖 wrap，再将下载源及校验规则写进脚本，不把一次手工下载的未知文件当成可复现依赖。

本机项目根目录执行：

```powershell
powershell -NoProfile -ExecutionPolicy RemoteSigned `
  -File test/webRTC/apm_dependency_validation/download_deps.ps1 `
  -Destination "$env:TEMP/rkmgw-apm-cache"
```

将缓存上传到验证工作区 `downloads/`，脚本上传到 `validation/`。SSH 密码交互输入，不写进脚本、文档或 Git。

### 5.2 隔离宿主工具，不升级系统 Python

本轮使用私有 CPython `3.11.10`、Meson `0.63.3`、Ninja Python 分发包 `1.11.1.1`。它们只在 x86 编译主机运行，不部署到 RK3568，也不替换系统 Python。

```sh
bash "$APM_WORK_ROOT/validation/bootstrap.sh" "$APM_WORK_ROOT"
git -C "$APM_WORK_ROOT/sources/webrtc-audio-processing-2.1" rev-parse HEAD
```

commit 必须等于第 3.1 节固定值。已有源码不一致时脚本报错，不强制清理用户修改或自动切分支。

### 5.3 明确交叉目标，隔离宿主依赖

Meson 目标为 `aarch64 / cortex-a55 / little endian`，使用项目对应的 RK3568 GCC 9.3 工具链及目标 sysroot，包含 ARMv8-A/Cortex-A55 参数并启用 NEON。

关键策略：

- APM 为共享库，语言标准 C++17；
- `--force-fallback-for abseil-cpp` 固定依赖，不混入宿主 Abseil；
- `--wrap-mode nodownload` 只使用已校验缓存，缺依赖即失败；
- Abseil 为静态 PIC 库并链接进 APM，减少运行时动态依赖；
- 检查 APM commit 及已跟踪文件状态，拒绝未经记录的算法源码修改。

```sh
bash "$APM_WORK_ROOT/validation/build.sh" "$APM_WORK_ROOT"
bash "$APM_WORK_ROOT/validation/build_smoke.sh" "$APM_WORK_ROOT"
```

APM 上游构建存在一些告警，本轮没有为消除告警修改其算法，不能把“本项目测试代码通过 `-Werror`”写成“所有第三方源码零告警”。

### 5.4 验证安装成果物和 ABI

最小程序只使用安装后的头文件和库，不直接包含源码树中的临时内部头；这能验证将来项目拿到 SDK 后也能独立编译。

用 `file`、目标 `readelf -h/-d/--version-info` 得到：

| 检查项 | 本轮结果 |
|---|---|
| ELF 架构 | ARM AArch64，非 x86_64 |
| APM 文件 | `libwebrtc-audio-processing-2.so.1` |
| APM 直接动态依赖 | `libstdc++.so.6`、`libm.so.6`、`libgcc_s.so.1`、`libc.so.6` |
| 是否额外部署 Abseil `.so` | 不需要，本轮静态并入 APM |
| 产物最高符号版本需求 | `GLIBC_2.34`、`GLIBCXX_3.4.21`、`CXXABI_1.3.9` |

此结论只对应本轮工具链、产物和固件，不代表任意 RK3568 镜像都兼容；不能覆盖系统 libc/libstdc++ 强行加载。

### 5.5 TFTP 上板，不覆盖网关及系统库

板端使用独立测试目录和进程局部库路径。设备 BusyBox `tar` 不支持 `-z`，使用普通 `.tar`；设备没有 `sha256sum` 时用 MD5 检查传输完整性。MD5 在这里不承担源码来源认证，下载缓存仍用 SHA-256。

```sh
# 编译主机，TFTP_ROOT 以实际服务配置为准。
install -m 644 "$APM_WORK_ROOT/build/rkmgw-apm-2.1-rk3568-smoke.tar" "$TFTP_ROOT/"
```

```sh
# 开发板，先将示例主机名替换为可达的 TFTP 服务器地址。
mkdir -p /opt/rkmedia_gateway/test/apm-validation-2.1
cd /opt/rkmedia_gateway/test/apm-validation-2.1
tftp -g -r rkmgw-apm-2.1-rk3568-smoke.tar tftp-server.example
tar -xf rkmgw-apm-2.1-rk3568-smoke.tar
./run_smoke.sh > apm-smoke-board.log 2>&1
test_ret=$?
cat apm-smoke-board.log
echo "exit_code=$test_ret"
```

4 个用例均处理 1000 个 10 ms 块，并中途重置一次：48 kHz 单声道关闭处理、48 kHz 单声道 AEC3、48 kHz 双声道 AEC3、16 kHz 单声道 AEC3。最终退出码为 0，见[原始板端日志](../../../../test/webRTC/apm_dependency_validation/results/apm-smoke-board.log)。

曾尝试现有 QEMU 2.11.1，但不能执行目标 SDK libc 使用的部分原子指令，未作为验收依据，最终以真实板端结果为准。

### 5.6 最小测试发现的输出缓冲约束

首次旁路检查发现：该版本 S16 路径在无活动处理时，不能假定 `ProcessStream` 一定把输入复制到独立 `dest`。成功返回不等于独立输出必然已写入。

最小程序改用受支持的原地调用；第二步包装进一步规定：关闭 AEC 或缺少有效参考时由本模块 `memmove` 实现逐采样直通；开启时也先复制到调用方输出，再分块原地处理。没有通过放宽误差让旁路测试“通过”。

第一步最小测试关闭了 NS、AGC、独立高通及 AEC 强制高通；第二步包装保留 AEC 默认相关预处理，不能把两阶段耗时直接当作同一配置的性能对照。

### 5.7 整理项目 SDK

```sh
bash "$APM_WORK_ROOT/validation/package_sdk.sh" "$APM_WORK_ROOT"
```

生成 `build/rkmgw-apm-2.1-rk3568-sdk.tar`，解包后项目目录为：

```text
thirdparty/webrtc-apm/
├── inc/webrtc-audio-processing-2/
├── inc/absl/
├── lib/libwebrtc-audio-processing-2.so.1
├── licenses/
└── VERSION.txt
```

打包真实 `.so.1`，不要求 Windows 复制时保留 Linux 软链接；不携带绑定验证机绝对前缀的 pkg-config 文件。SDK 已复制到本地与编译服务器项目中，但三方依赖保持 Git 忽略，不随业务源码提交。

许可证、版权和专利声明属于第三方分发要求，不能为清理个人隐私而删除依赖要求保留的声明；产品发布前仍须核对完整依赖清单及其分发义务。

## 6. 第二步模块的实现与验证

1. 确定纯 C Interface：创建/销毁、参考提交、采集处理、开关、重置及查询，隐藏第三方类型。
2. 从公共接口验证旁路，观察未实现时失败，再实现逐采样直通及元数据保持。
3. 增加真实参考/采集用例，再实现有界队列、10 ms 分块和串行 APM 调用。
4. 补充格式矩阵、非法参数、超时、溢出、实例隔离及并发回归，不靠 mock APM 宣布集成成功。
5. 增加成对 PCM 离线文件工具，检查采样完整性、坏尾帧、时长不一致及禁止覆盖已有输出。
6. 验证独立 CMake 和项目 `build.sh` 入口；使用隔离副本，不覆盖服务器已有业务源码和配置。
7. 打包 Release 程序和共享库上板，执行回归并回收、核对日志。

| 验证项 | 结果 |
|---|---|
| 自有模块和测试告警 | `-Wall -Wextra -Werror`，第三方头作为系统头隔离 |
| 公共头 | C11 编译检查通过 |
| 契约测试 | 9 组通过，含 4 档采样率 × 2 档采集声道 × 2 档参考声道 |
| 可变长度 | 10/20/120 ms，含 AEC 原地处理 |
| 文件工具 | 6 项黑盒回归通过 |
| 板端退出码 | 两个测试入口均为 0 |

证据：[验证记录](../../../../test/audioProcessing/results/validation.txt)、[契约日志](../../../../test/audioProcessing/results/contract-release.log)、[离线日志](../../../../test/audioProcessing/results/replay-release.log)、[项目入口构建日志](../../../../test/audioProcessing/results/build-via-project-release.log)。重跑命令见 [模块测试 README](../../../../test/audioProcessing/README.md)。

## 7. 后续工作

1. 评估 Abseil 已知问题与修复版本兼容性，确定投产基线并重新构建、回归。
2. 独立接入 ALSA 播放/采集，保存 raw/render/processed PCM，核对时序和本地延迟。
3. 验证远端单讲、近端单讲、双讲、中断/XRUN 恢复及长时漂移。
4. 验证后接入公共音频 worker，使 AEC 处理一次，所有编码组复用。
5. 在完整网关和音视频网络负载下重测 CPU、时延、XRUN、音质及稳定性。

“成功链接算法库”“离线契约正确”“真实声学合格”“完整产品可投产”是不同验收层次，不能相互替代。
