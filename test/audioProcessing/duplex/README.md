# Mic 与软件播放参考基础验证（AEC 接入前）

## 1. 本阶段做什么

`audio_processing_duplex_test` 复用正式 `audioCapture` 和 `audioPlayback`，验证真实录放基础链路。**不链接或调用 APM，不启用 AEC/NS/AGC，不修改正式网关、WebRTC 对讲或音频编码组。**

先测试 mic，再测试音箱，最后边播边录。程序成功只代表录放与归档没有检测到错误，不代表麦克风、参考质量或 AEC 效果已经验收。

提供三种模式：

| 模式 | 行为 | 适用检查 |
|---|---|---|
| `capture` | 单独录音，保留所有配置声道 | 说话、安静环境、声道映射、削顶和底噪 |
| `playback` | 单独播放本地 PCM，归档成功交付 ALSA 的数据 | 音箱、AUX/PHONE、音量、参考内容 |
| `duplex` | 两方向独立执行，播完排空后再采集约 200ms | 声学回声、时序、XRUN、参考连续性 |

当前是**应用层软回采**：`render_reference.pcm` 是成功写入 ALSA 的 PCM 副本，不是从 ADC 录回的硬件参考。它不能证明音箱确实发声，也不包含外接音箱内部的处理和失真。播放路由和听音验证仍不可省略。

## 2. 代码与构建

- `main.cpp`：入口及错误隔离。
- `duplexOptions.h/.cpp`：参数与裸 PCM 预检，不访问声卡。
- `duplexSession.cpp`：设备初始化、录放和结果归档流程。
- `duplexRecorder.h/.cpp`：固定容量队列与异步落盘，实时录放线程不逐 period 写文件。
- `playback_timing_test.cpp`：通过公开 `AudioPlayback::getTiming()` 验证状态和生命周期。
- `test_cli.py`：命令行、文件、实际模块和 ALSA `null` 的自动化测试；不代替硬件测试。

### 2.1 随项目交叉编译

在项目根目录执行：

```sh
sh build/build.sh audio_processing_duplex_test Release
```

生成 `build/output/audio_processing_duplex_test` 和 `build/output/audio_playback_timing_test`。`all` 也包含这两个程序；本阶段单独目标不需要准备 APM SDK。

依赖系统 ALSA、pthread、libstdc++、libm，不需要 MPP、Opus、FDK-AAC 或 APM 运行库。不要为了此测试替换板端系统 libc/libstdc++。

### 2.2 独立构建，避开项目其他三方依赖

在项目根目录执行，兼容 CMake 3.10：

```sh
mkdir -p build/audio-duplex-arm64
cd build/audio-duplex-arm64
cmake ../../test/audioProcessing/duplex \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=../../build/rk3568.cmake
cmake --build . -- -j4
```

工具链若需要其自带的宿主运行库，请按现有 `build/build.sh` 的方式为当前编译命令设置 `LD_LIBRARY_PATH`。独立构建目录与 `build/output` 不共用 CMake 缓存。

### 2.3 编译服务器本机自动化测试（不访问物理声卡）

在项目根目录、使用全新目录执行，不要复用 ARM64 构建目录：

```sh
mkdir -p build/audio-duplex-host
cd build/audio-duplex-host
cmake ../../test/audioProcessing/duplex -DCMAKE_BUILD_TYPE=Debug
cmake --build . -- -j4
ctest --output-on-failure
```

自动化使用 ALSA `null`，不会播放声音；需要 Python 3.6 或更新版本才能执行命令行测试。交叉编译出来的 ARM64 程序不能直接在 x86 编译服务器执行 `ctest`。

## 3. 准备设备和素材

1. 停止正在运行的网关和其他占用 `hw:0,0` 的程序，等待完全退出。
2. 接通音箱电源，连接开发板 PHONE 与音箱 AUX。不要把音箱输出直接接入 MIC。
3. 从较低音量开始，固定音箱、麦克风的位置和音量后再比较各次结果。
4. 将编译产物和人声素材部署到自己的测试目录。本页使用不含个人信息的示例 `/opt/rkmedia_gateway/test`，不自动迁移设备已有文件。

在有 FFmpeg 的电脑或编译服务器准备原始 PCM，输入为你有权使用的正常人声素材，时长至少 10 秒：

```sh
ffmpeg -i voice.wav -t 10 -ar 48000 -ac 2 -c:a pcm_s16le -f s16le voice_48k_stereo.pcm
```

10 秒、48kHz、双声道、S16_LE 应为 **1920000 字节**。输入必须是裸 PCM，不是只改扩展名的 WAV/MP3/Opus。文件字节数必须为 20ms 整块；工具不循环短素材、不自动补静音，也不能自动判断裸 PCM 实际是不是你填写的采样率和声道数。

在设备上回读声卡和实际路由：

```sh
cat /proc/asound/cards
arecord -l
aplay -l
amixer -c 0 contents
amixer -c 0 cset name='Capture MIC Path' 'Main Mic'
amixer -c 0 cset name='Playback Path' 'HP'
amixer -c 0 cget name='Capture MIC Path'
amixer -c 0 cget name='Playback Path'
```

以上路由对应已验证的 RK809 配置；其他板子必须按自己的 `amixer` 输出选择，不盲目套用。程序有意不暗中改 Mixer。`getTiming()` 查询也不会自动恢复 XRUN 或启动播放。

## 4. 逐步执行设备测试

### 4.1 部署后的参数与素材预检（不打开声卡）

```sh
cd /opt/rkmedia_gateway/test
chmod +x audio_processing_duplex_test audio_playback_timing_test
./audio_processing_duplex_test --help
./audio_processing_duplex_test \
  --input voice_48k_stereo.pcm --duration 10 \
  --output-dir duplex_probe --validate-only
test_ret=$?
echo "preflight_exit=$test_ret"
```

预期退出码 0，打印 `aec=off`，不创建 `duplex_probe`。只查询文件与参数，不证明素材内容正确或硬件可用。

如果板端已有运行库保存在专用目录，按你的部署位置为命令设置 `LD_LIBRARY_PATH`。本工具直接输出终端/stdout/stderr，**不重定向 `/tmp/rkmedia_gateway.log`**，不需要 `RKMGW_LOG_REDIRECT_STDIO`。

### 4.2 单独验证 mic：说话与安静环境各录一次

关闭音箱声音，面向设备麦克风正常说话：

```sh
./audio_processing_duplex_test --mode capture \
  --capture-device hw:0,0 --duration 10 \
  --output-dir mic_speech >mic_speech.console.log 2>&1
test_ret=$?
echo "mic_speech_exit=$test_ret"
cat mic_speech.console.log
cat mic_speech/summary.txt
```

然后保持安静：

```sh
./audio_processing_duplex_test --mode capture \
  --capture-device hw:0,0 --duration 10 \
  --output-dir mic_quiet >mic_quiet.console.log 2>&1
test_ret=$?
echo "mic_quiet_exit=$test_ret"
cat mic_quiet.console.log
cat mic_quiet/summary.txt
```

两次各应采集 480000 帧，默认双声道文件为 1920000 字节。逐声道听音、检查波形：确认哪个通道是有效 MIC，不能因为配置双声道就假定两个物理麦克风，也不能把无声声道当成硬回采。`chN_near_rail` 是接近满幅样本数，不是“已确认削顶数”；没有接近满幅也不能排除模拟前端提前失真。

### 4.3 单独验证播放与软件参考

接通音箱电源，选择 AUX 输入，以较低音量开始：

```sh
./audio_processing_duplex_test --mode playback \
  --playback-device hw:0,0 --duration 10 \
  --input voice_48k_stereo.pcm --output-dir speaker_voice \
  >speaker_voice.console.log 2>&1
test_ret=$?
echo "speaker_exit=$test_ret"
cat speaker_voice.console.log
cat speaker_voice/summary.txt
cmp voice_48k_stereo.pcm speaker_voice/render_reference.pcm
```

应听到正常人声、无明显破音。素材恰好 10 秒时，`cmp` 应无输出并返回 0；素材更长时，工具只播放前 10 秒，不能直接用整个文件做 `cmp`。软件参考一致但音箱没声音时，先检查路由、线材、电源和音箱输入，不调 AEC。

### 4.4 双工验证：仅音箱发声，设备旁不说话

```sh
./audio_processing_duplex_test --mode duplex \
  --capture-device hw:0,0 --playback-device hw:0,0 \
  --input voice_48k_stereo.pcm --duration 10 \
  --output-dir duplex_far_only >duplex_far_only.console.log 2>&1
test_ret=$?
echo "duplex_exit=$test_ret"
cat duplex_far_only.console.log
cat duplex_far_only/summary.txt
wc -c duplex_far_only/capture_raw.pcm duplex_far_only/render_reference.pcm
```

软件参考中应有原播放内容，麦克风原始录音中应能听到音箱声音。这一步**本来就应该能录到回声**，因为 AEC 关闭。不会生成 `capture_aec.pcm`。

播放请求为 10 秒，采集会持续到 `drain()` 完成后约 200ms，所以两份 PCM **不要求同长度或首样本对齐**。不能直接把它们按相同块编号送入已有成对离线工具，或仅裁到同长度就认定对齐。

确认 10 秒结果正常后，可准备至少 300 秒的素材、执行相同命令并把 `--duration` 改成 `300`，观察长时间相对时差是否漂移。输出目录和 console 文件请换新名字。

300 秒、48k 双声道两方向原始录音合计约 116MB，另有输入素材、CSV 和运行开销；先用 `df -h .` 检查空间，不要把磁盘写满。素材预读最多约 55MiB，录音队列固定分配，结果文件不全量缓存在内存中。

### 4.5 中断与异常

Ctrl-C / SIGTERM 只置停止标志。音频所属线程在当前阻塞 IO 返回后退出，主线程等待写盘、关闭文件并关闭设备。**无法保证驱动永久卡在阻塞 IO 时立即退出**，不应把这种情况描述成已解决。

中断、XRUN、设备错误、队满或写盘失败均返回非 0；保留部分文件用于诊断，不算通过。发生 XRUN 时旧的已交付数据可能并未真正播放，参考文件不能再当成完整物理播放历史。不要重跑覆盖旧目录。

## 5. 输出和解释边界

每次新建目录包含：

| 文件 | 含义 |
|---|---|
| `capture_raw.pcm` | 所有配置采集声道的交错 S16_LE PCM；仅播放模式为空 |
| `render_reference.pcm` | 成功交付 ALSA 的 PCM；仅采集模式为空 |
| `timing.csv` | 每次录放的样本起点、调用时间、软件 PTS、状态、延迟、电平及 XRUN |
| `summary.txt` | 模式、格式、采样总数、XRUN、最终工程错误码和观测边界 |

裸 PCM 在 Audacity 导入时选择：Signed 16-bit PCM、Little-endian、实际采样率及相应声道数。用电脑耳机听原始录音，不把它实时送回设备音箱。

CSV 主要字段：

- `direction`：`capture` 或 `render`，同一方向内部有序，跨方向入队顺序不代表硬件先后。
- `first_sample_index` / `frames`：此方向每声道帧的累计起点及本次帧数，不是字节数。
- `call_begin_us` / `call_end_us`：本机单调时钟包围 `read/write` 调用；不能当作 ADC/DAC 精确采样时刻。
- `capture_pts_us`：现有采集模块按累计采样数推导的媒体时钟，不是硬件 ADC 时间戳。
- `capture_interval_us`：两次采集完成时刻间隔，调度或缓存可能让它短时间不等于 20ms。
- `query_begin_us` / `query_end_us`：播放状态查询的本机时间区间；与上述调用时间分开记录。
- `playback_state`：0 INVALID、1 PREPARED、2 RUNNING、3 XRUN、4 SUSPENDED、5 DRAINING、6 OTHER。
- `delay_valid`：只有正常 RUNNING 且报告非负延迟时为 1；PREPARED 的 0 不能解释成零延迟。
- `delay_frames` / `delay_us`：同一次 `snd_pcm_status` 报告的播放延迟及换算值，不能直接等同 APM 完整 `path_delay_ms`。
- `available_frames`：同一次查询的可写空间；`buffer_frames` 是实际总容量，不是当前播放延迟。
- `accepted_total`：累计已交付帧数，不是已发声帧数。
- `chN_peak` / `chN_rms`：每块各声道样本绝对峰值和 RMS，范围以 S16 数值表示，不是 dBFS。
- `chN_near_rail`：绝对值至少 32760 的样本数；`chN_zero`：精确零样本数。
- 采集行中播放专属字段为 0，应按 `direction` 区分，不解释为“采集延迟为零”。

播放延迟只覆盖驱动报告范围，不测空气传播和外接音箱内部缓存。采集模块当前也没有提供硬件 ADC 时间戳/采集排队量，因此**不能只凭 CSV 自动证明逐样本对齐、同一时钟或计算完整 AEC 路径延迟**。本轮先保存原始证据，结合已知播放素材的波形/特征检查实际时差；若证据不足，下一步再补采集侧硬件时序观测，不凭软件 PTS 强行配对。

## 6. 本轮退出条件与后续

进入 AEC 实测前应同时满足：

1. 退出码和 `summary.txt.result` 都为 0，两方向 XRUN 为 0，文件和时间线完整。
2. 确认有效 MIC 声道与正常底噪，正常说话及选定音箱音量下无明显失真。
3. 参考与播放素材一致，物理音箱正常发声，mic 中确实录到对应声学回声。
4. 没有未解释的数据断裂；原始证据足以继续分析相对延迟和漂移。

下一步才在同一测试程序接入 `audioProcessing` 并额外保存 `capture_aec.pcm`，做远端单讲、近端单讲、双讲和恢复测试；本轮不提前实现这部分。

## 7. 构建与自动化验证记录

2026-11-14，在编译虚拟机独立临时目录验证，不覆盖服务器项目工作区：

- GCC 7.5 宿主 Debug 构建，新增目标开启 `-Wall -Wextra -Werror`。
- `audio_playback_timing_null` 通过，覆盖未初始化/空参/准备/运行/关闭状态和查询不改变累计写入量。
- `audio_duplex_cli_contract` 的 6 项测试通过：无设备预检、真实播放模块+null 逐字节归档、真实采集模块+null 长度、非法输入、旧结果保护、设备失败归档。
- RK3568 GCC 9.3 Release 交叉编译通过，两个程序均识别为 ARM aarch64 ELF。
- **未连接开发板执行录放，未播放声音；实际音箱/MIC 验收由用户接好设备后执行。**
