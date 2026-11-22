# Mic 与软件播放参考基础验证（AEC 接入前）

## 1. 本阶段做什么

`audio_processing_duplex_test` 复用正式 `audioCapture`、`audioPlayback` 和 `audioProcessing`。默认 `--aec off` 做基础对照；`--aec on` 使用 AEC3 内部延迟估计。NS/AGC 均关闭，**不修改正式网关、WebRTC 对讲或音频编码组。**

2026-11-17 已实现独立工具 AEC 接入；本页第 7 节是此前基础验证的历史记录，新的 AEC 对照步骤见第 8 节。尚未进行本轮物理声学效果验收。

先测试 mic，再测试音箱，最后边播边录。程序成功只代表录放与归档没有检测到错误，不代表麦克风、参考质量或 AEC 效果已经验收。

提供三种模式：

| 模式 | 行为 | 适用检查 |
|---|---|---|
| `capture` | 单独录音，保留所有配置声道 | 说话、安静环境、声道映射、削顶和底噪 |
| `playback` | 单独播放本地 PCM，归档成功交付 ALSA 的数据 | 音箱、AUX/PHONE、音量、参考内容 |
| `duplex` | 两方向独立执行，播完排空后再采集约 200ms | 声学回声、时序、XRUN、参考连续性 |

当前是**应用层软回采**：`render_reference.pcm` 是成功写入 ALSA 的 PCM 副本，不是从 ADC 录回的硬件参考。它不能证明音箱确实发声，也不包含外接音箱内部的处理和失真。播放路由和听音验证仍不可省略。

截至 2026-11-15 的进度：

- 单独 mic：已确认说话声正常、有效采集声道为第 0 声道；安静段有持续沙沙底噪，已单独登记，暂不在本轮修复。
- 单独播放与软件参考：原始合成素材、衰减 12dB 素材均已通过，实际听音正常，详见第 7.2 节。
- **下一步执行第 4.4 节双工录放**，确认 mic 能录到音箱播放的内容，再分析时差与连续性。当前尚未启用 AEC，不能把单独播放通过当成回声消除通过。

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

生成 `build/output/audio_processing_duplex_test` 和 `build/output/audio_playback_timing_test`。`all` 也包含这两个程序；双工目标现在需要准备 `thirdparty/webrtc-apm` SDK。

依赖 ALSA、APM 2.1、pthread、libstdc++、libm，不需要 MPP、Opus 或 FDK-AAC。部署额外携带已验证的 `libwebrtc-audio-processing-2.so.1`；不要替换板端系统 libc/libstdc++。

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

宿主构建需要同版本的 **x86 APM SDK**，不能使用项目中的 ARM64 库。上面的配置命令需追加 `-DRKMGW_APM_ROOT=/path/to/native-sdk`，其中应包含 `inc/` 和 `lib/`。交叉构建使用 ARM64 SDK，二者不可共用构建缓存。

## 3. 准备设备和素材

1. 停止正在运行的网关和其他占用 `hw:0,0` 的程序，等待完全退出。
2. 接通音箱电源，连接开发板 PHONE 与音箱 AUX。不要把音箱输出直接接入 MIC。
3. 从较低音量开始，固定音箱、麦克风的位置和音量后再比较各次结果。
4. 将编译产物和测试素材部署到自己的测试目录。本页使用不含个人信息的示例 `/opt/rkmedia_gateway/test`，不自动迁移设备已有文件。

当前基础验证优先使用第 3.1 节的合成素材，不需要自己录音。后续需要正常人声时，可在有 FFmpeg 的电脑或编译服务器转换你有权使用的素材：

```sh
ffmpeg -i voice.wav -t 10 -ar 48000 -ac 2 -c:a pcm_s16le -f s16le voice_48k_stereo.pcm
```

10 秒、48kHz、双声道、S16_LE 应为 **1920000 字节**。输入必须是裸 PCM，不是只改扩展名的 WAV/MP3/Opus。文件字节数必须为 20ms 整块；工具不循环短素材、不自动补静音，也不能自动判断裸 PCM 实际是不是你填写的采样率和声道数。

### 3.1 可直接生成的合成播放素材（不需要自己录音）

在电脑或编译服务器的项目根目录执行：

```sh
python3 test/audioProcessing/duplex/generate_playback_fixture.py
```

Windows 可使用 `python`。脚本只依赖 Python 3.6+ 标准库，不依赖 FFmpeg、APM，不会打开声卡或自动播放。输出在 `test/audioProcessing/duplex/assets/`，已有同名文件时拒绝覆盖；可用 `--output-dir NEW_DIR` 另存。

- `playback_48k_stereo_10s.pcm`：测试程序的输入，48kHz、双声道、交错 S16_LE，10秒，1920000 字节。
- `playback_48k_stereo_10s.wav`：电脑试听版，内容与 PCM 相同，1920044 字节。不要把 WAV 当作裸 PCM 传给程序。

| 时间 | 内容 | 用途 |
|---|---|---|
| 0～0.5秒 | 静音 | 启动留白 |
| 0.5～2秒 | 仅左声道440Hz | 检查第一声道路径 |
| 2～2.5秒 | 静音 | 分隔 |
| 2.5～4秒 | 仅右声道660Hz | 检查第二声道路径 |
| 4～4.5秒 | 静音 | 分隔 |
| 4.5～6秒 | 两声道同播880Hz | 检查双声道播放 |
| 6～6.5秒 | 静音 | 分隔 |
| 6.5～9.5秒 | 两声道同播300→3000Hz上升扫频 | 主观检查明显断音、破音 |
| 9.5～10秒 | 静音 | 收尾 |

发声段有20ms淡入淡出，各声道数字峰值约 −20dBFS，不含个人语音。音箱声压仍取决于实际增益，试听从低音量开始；一个单体音箱未必能提供空间上的左右区分，不能仅凭空间听感判断声道错误。扫频不是已经校准的频响／THD 测量。

#### 3.1.1 在编译服务器生成低音量版本

在项目根目录执行以下命令。先生成原始素材，再进入素材目录；FFmpeg 在编译服务器运行，不要求开发板安装 FFmpeg：

```sh
cd test/audioProcessing/duplex/assets
ffmpeg -f s16le -ar 48000 -ac 2 \
  -i playback_48k_stereo_10s.pcm \
  -af "volume=-12dB" -c:a pcm_s16le -f s16le \
  playback_minus12db.pcm
wc -c playback_48k_stereo_10s.pcm playback_minus12db.pcm
```

两份 PCM 均应为 **1920000 字节**。衰减 12dB 后，样本幅度约为原来的 0.251 倍，不是主观响度必然变成四分之一；采样率、声道数和时长不变。保留原文件，不对原文件就地修改。已有输出时不要直接确认覆盖。

当前程序没有运行期音量参数，可先这样缩放播放 PCM 控制数字音量。软件参考也必须保存这份**实际缩放后**交给 ALSA 的数据，不能仍用原始未衰减素材充当参考。

#### 3.1.2 电脑／虚拟机试听

在上面的素材目录执行：

```sh
ffplay -nodisp -autoexit -f s16le -ar 48000 -ac 2 playback_minus12db.pcm
```

按 `q` 停止。也可用电脑播放器打开生成的 `playback_48k_stereo_10s.wav`。虚拟机试听需要桌面音频输出正常；SSH 会话不保证能听到虚拟机声音。这里听到的是**电脑／虚拟机声卡**，不能代替开发板 PHONE → AUX 音箱验证。

此素材只用于基础播放、声道和软件参考验证，不能仅凭正弦波／扫频宣布 AEC 效果合格。后续 AEC 的收敛、近端保护和双讲仍需合适的人声素材与真实声学测试。

### 3.2 通过 TFTP 部署素材与权限检查

以下以编译服务器同时作为 TFTP 服务器为例。先在编译服务器查询配置：

```sh
cat /etc/default/tftpd-hpa
```

将下面 `TFTP_ROOT` 改为配置中 **`TFTP_DIRECTORY` 的实际值**。`/srv/tftp` 只是示例，不能在服务使用其他目录时照抄。仍在第 3.1.1 节的 `assets` 目录执行：

```sh
TFTP_ROOT=/srv/tftp
sudo install -m 644 playback_48k_stereo_10s.pcm "$TFTP_ROOT/playback_48k_stereo_10s.pcm"
sudo install -m 644 playback_minus12db.pcm "$TFTP_ROOT/playback_minus12db.pcm"
ls -l "$TFTP_ROOT/playback_48k_stereo_10s.pcm" "$TFTP_ROOT/playback_minus12db.pcm"
md5sum "$TFTP_ROOT/playback_48k_stereo_10s.pcm" "$TFTP_ROOT/playback_minus12db.pcm"
```

在开发板测试目录执行。`192.168.1.2` 为局域网 TFTP 服务器示例地址，按实际网络修改：

```sh
cd /opt/rkmedia_gateway/test
tftp -g -r playback_48k_stereo_10s.pcm 192.168.1.2 -b 8192
tftp -g -r playback_minus12db.pcm 192.168.1.2 -b 8192
wc -c playback_48k_stereo_10s.pcm playback_minus12db.pcm
md5sum playback_48k_stereo_10s.pcm playback_minus12db.pcm
```

应与服务器文件大小、MD5 一致。只传 `.pcm` 给测试程序；`.wav` 供电脑试听。

本轮遇到过 `tftp: server error: (0) Permission denied`：服务器原始素材权限为 `0600`，TFTP 服务账号无法读取，并非已经确认是 `-b 8192` 引起。确认文件位于正确根目录后，仅修正对应文件的读取权限：

```sh
sudo chmod 644 "$TFTP_ROOT/playback_48k_stereo_10s.pcm"
```

修改文件权限无需重启 TFTP 服务。不要递归 `chmod 777` 整个目录；若仍失败，再检查父目录可遍历权限和服务配置。TFTP 不提供加密或身份认证，仅用于可信测试网中的这些非敏感素材。

### 3.3 设备路由回读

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
  --input playback_48k_stereo_10s.pcm --duration 10 \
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

接通音箱电源，选择 AUX 输入，以较低音量开始。以下命令均在开发板测试目录执行。输出目录必须不存在；复测改为 `_02` 等新名称，日志名也同步修改。先测试衰减版本：

```sh
amixer -c 0 cset name='Playback Path' 'HP'
amixer -c 0 cget name='Playback Path'
./audio_processing_duplex_test --mode playback \
  --playback-device hw:0,0 --duration 10 \
  --input playback_minus12db.pcm \
  --output-dir speaker_minus12db_01 >speaker_minus12db_01.console.log 2>&1
test_ret=$?
echo "playback_exit=$test_ret"
cat speaker_minus12db_01.console.log
cat speaker_minus12db_01/summary.txt
wc -c speaker_minus12db_01/render_reference.pcm
cmp playback_minus12db.pcm speaker_minus12db_01/render_reference.pcm
compare_ret=$?
echo "reference_compare_exit=$compare_ret"
```

确认声音不过大、无明显失真后，可保持音箱位置和设置不变，对照原始版本：

```sh
./audio_processing_duplex_test --mode playback \
  --playback-device hw:0,0 --duration 10 \
  --input playback_48k_stereo_10s.pcm \
  --output-dir speaker_synthetic_01 >speaker_synthetic_01.console.log 2>&1
test_ret=$?
echo "playback_exit=$test_ret"
cat speaker_synthetic_01.console.log
cat speaker_synthetic_01/summary.txt
wc -c speaker_synthetic_01/render_reference.pcm
cmp playback_48k_stereo_10s.pcm speaker_synthetic_01/render_reference.pcm
compare_ret=$?
echo "reference_compare_exit=$compare_ret"
```

每次应满足：

- `playback_exit=0`，`summary.txt` 中 `result=0`、`interrupted=0`。
- `render_accepted_frames=480000`、`playback_xruns=0`；参考大小 1920000 字节。
- `cmp` 无输出，`reference_compare_exit=0`，证明参考与**本次实际输入**逐字节一致。
- 实际听到第 3.1 节各段声音，无非预期的断音或明显破音；素材自身的静音段和单声道留白不算丢音。

本模式不采集，因此 `capture_frames=0`、`capture_raw.pcm` 为空是正常现象。退出码必须紧接程序保存，不能在 `cat` 等命令后才取 `$?`。

上述比较针对恰好 10 秒素材。若换成更长文件，程序只播放前 10 秒，不能直接用整个文件做 `cmp`。软件参考一致但音箱没声音时，先检查路由、线材、电源和音箱输入，不调 AEC。

### 4.4 双工验证：仅音箱发声，设备旁不说话

这是单独播放通过后的双工基础验证，仍默认关闭 AEC。使用已验证播放正常的原版 `playback_48k_stereo_10s.pcm`，不额外衰减；保持音箱和麦克风位置、音箱音量不变，测试中不说话、不触碰板子和线材、不另外播放音乐。确认两方向路由后执行：

```sh
amixer -c 0 cset name='Capture MIC Path' 'Main Mic'
amixer -c 0 cset name='Playback Path' 'HP'
amixer -c 0 cget name='Capture MIC Path'
amixer -c 0 cget name='Playback Path'
./audio_processing_duplex_test --mode duplex \
  --capture-device hw:0,0 --playback-device hw:0,0 \
  --input playback_48k_stereo_10s.pcm --duration 10 \
  --output-dir duplex_synthetic_01 >duplex_synthetic_01.console.log 2>&1
test_ret=$?
echo "duplex_exit=$test_ret"
cat duplex_synthetic_01.console.log
cat duplex_synthetic_01/summary.txt
wc -c duplex_synthetic_01/capture_raw.pcm duplex_synthetic_01/render_reference.pcm
cmp playback_48k_stereo_10s.pcm duplex_synthetic_01/render_reference.pcm
compare_ret=$?
echo "reference_compare_exit=$compare_ret"
```

预期退出码和 `result` 为 0，两方向 XRUN 为 0；参考仍为 480000 帧、1920000 字节，比较退出码为 0；采集文件非空。软件参考中应有原播放内容，麦克风有效声道中应能听到对应音调和扫频。这一步**本来就应该能录到回声**，因为 AEC 关闭。新版额外生成 `capture_aec.pcm`，此时只是选定 MIC 的单声道直通结果。

把 `capture_raw.pcm`、`render_reference.pcm`、`timing.csv`、`summary.txt` 和 console 日志一并归档。电脑用耳机试听有效 MIC 声道，不把录音重新送入设备音箱造成声反馈。采集经过扬声器、空气和麦克风，音量、波形和时延会变化，**不应要求采集文件与参考逐字节相同**。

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
| `capture_aec.pcm` | 新版的单声道处理结果；AEC关闭或无参考时直通，不能只凭文件名认为已消回声；仅播放为空 |
| `timing.csv` | 每次录放的样本起点、调用时间、软件 PTS、状态、延迟、电平及 XRUN |
| `summary.txt` | 模式、格式、采样总数、XRUN、最终工程错误码和观测边界 |

裸 PCM 在 Audacity 导入时选择：Signed 16-bit PCM、Little-endian、实际采样率及相应声道数。用电脑耳机听原始录音，不把它实时送回设备音箱。

CSV 主要字段：

- `direction`：`capture` 或 `render`，同一方向内部有序，跨方向入队顺序不代表硬件先后。
- 新版另有 `processed` 行，与同样 `first_sample_index` 的采集行关联，帧数和 PTS 不变；原始录音声道数与处理后单声道不能混淆。
- `apm_begin_us` / `apm_end_us`：处理接口的实际调用区间；`processing_mode` 为 1 AEC、2 关闭直通、3 无参考直通；0 不适用。不能将调用区间当作 ADC/DAC 时间或内部估计出的 lag。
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

独立工具现已接入 `audioProcessing`，参照第 8 节验证远端单讲、近端单讲、双讲和恢复；正式网关尚未接入。基础底噪问题暂缓，不把开启 NS/AGC 当成 AEC 验收方法。

## 7. 构建与自动化验证记录

### 7.1 构建与自动化验证（2026-11-14）

2026-11-14，在编译虚拟机独立临时目录验证，不覆盖服务器项目工作区：

- GCC 7.5 宿主 Debug 构建，新增目标开启 `-Wall -Wextra -Werror`。
- `audio_playback_timing_null` 通过，覆盖未初始化/空参/准备/运行/关闭状态和查询不改变累计写入量。
- `audio_duplex_cli_contract` 的 6 项测试通过：无设备预检、真实播放模块+null 逐字节归档、真实采集模块+null 长度、非法输入、旧结果保护、设备失败归档。
- RK3568 GCC 9.3 Release 交叉编译通过，两个程序均识别为 ARM aarch64 ELF。
- **未连接开发板执行录放，未播放声音；实际音箱/MIC 验收由用户接好设备后执行。**

### 7.2 单独播放与软件参考实测（2026-11-15）

归档目录：[2026-11-15_playback_validation](results/2026-11-15_playback_validation/)。以下为用户在开发板执行并确认实际听音后的结果，不是 ALSA `null` 测试：

| 项目 | 衰减 12dB 版本 | 原始合成版本 |
|---|---|---|
| 结果目录 | `speaker_minus12db_01` | `speaker_synthetic_01` |
| 格式 | 48kHz / 双声道 / S16_LE | 相同 |
| 已交付播放帧数 | 480000 | 480000 |
| 软件参考字节数 | 1920000 | 1920000 |
| 播放 XRUN | 0 | 0 |
| `result` / `interrupted` | 0 / 0 | 0 / 0 |
| 输入与参考逐字节比较 | 一致 | 一致 |
| 实际音箱听感 | 用户确认正常 | 用户确认正常 |

两次的 `period_frames=960`、`buffer_periods=4`、`playback_start_threshold_periods=2`。仅播放模式的 `capture_frames=0`、空采集文件符合预期。结果中保存了各自的输入 PCM；原始版本另有 `console.log`，衰减版本当次未保存独立 console 日志，不补造记录。

**结论：独立播放路径及成功交付 ALSA 的软件参考内容验证通过，可以进入第 4.4 节双工验证。** 这不证明 mic 已捕获音箱声音，不证明硬件回采或采样级同步，也不代表 AEC 已接入或有效。

## 8. AEC 对照验证（2026-11-17 新版）

### 8.1 当前实现与部署

- 两个方向共用一个处理实例。播放线程在 ALSA 完整接受本块后立即分析参考，不等 MIC 输入；采集线程提取有效 MIC，按 10ms 处理。不会把本次 ref 与本次 MIC 强制配对。
- 默认 AEC3 内部估计延迟，不调用 `set_stream_delay_ms()`；不需要提供 9ms、80ms 或其他猜测值。ALSA 排队量只记录为观测。
- 开关与 reset 使用排他门禁，等待两方向调用结束；不在算法门禁内执行 ALSA 阻塞 IO。XRUN、部分写入、算法或归档失败都令实验失败，不能把部分文件标为合格结果。
- 原始 MIC 全声道保留，处理输出固定单声道，由 `--mic-channel` 选择原始声道，默认 0。关闭AEC时仍输出选定MIC，便于与开启后的结果比较。

在设备专用测试目录部署新程序、原版素材和 APM 运行库后执行：

```sh
export LD_LIBRARY_PATH="$PWD:${LD_LIBRARY_PATH:-}"
./audio_processing_duplex_test --help
./audio_processing_duplex_test --mode duplex --aec on --mic-channel 0 \
  --input playback_48k_stereo_10s.pcm --duration 10 \
  --output-dir aec_preflight_01 --validate-only
test_ret=$?
echo "preflight_exit=$test_ret"
```

预期预检退出0，不访问声卡、不创建目录。素材的原始音量已验证；后续对照保持音箱位置、音量不变。

### 8.2 远端单讲：先关闭，再开启

此处“远端”指设备音箱播放的素材，设备旁保持安静。配置并回读路由：

```sh
amixer -c 0 cset name='Capture MIC Path' 'Main Mic'
amixer -c 0 cset name='Playback Path' 'HP'
amixer -c 0 cget name='Capture MIC Path'
amixer -c 0 cget name='Playback Path'
```

先跑关闭对照，再跑开启；两次均使用新目录，复测时替换后缀和日志名：

```sh
./audio_processing_duplex_test --mode duplex --aec off --mic-channel 0 \
  --capture-device hw:0,0 --playback-device hw:0,0 \
  --input playback_48k_stereo_10s.pcm --duration 10 \
  --output-dir aec_off_01 >aec_off_01.console.log 2>&1
test_ret=$?
echo "aec_off_exit=$test_ret"
cat aec_off_01/summary.txt
cmp playback_48k_stereo_10s.pcm aec_off_01/render_reference.pcm
compare_ret=$?
echo "reference_compare_exit=$compare_ret"

./audio_processing_duplex_test --mode duplex --aec on --mic-channel 0 \
  --capture-device hw:0,0 --playback-device hw:0,0 \
  --input playback_48k_stereo_10s.pcm --duration 10 \
  --output-dir aec_on_01 >aec_on_01.console.log 2>&1
test_ret=$?
echo "aec_on_exit=$test_ret"
cat aec_on_01/summary.txt
cmp playback_48k_stereo_10s.pcm aec_on_01/render_reference.pcm
compare_ret=$?
echo "reference_compare_exit=$compare_ret"
wc -c aec_on_01/capture_raw.pcm aec_on_01/render_reference.pcm aec_on_01/capture_aec.pcm
```

检查退出码、`result`、两方向XRUN和 `processing_errors` 均为0；开启时 `aec_frames`、`render_blocks_processed` 应大于0。启动期少量 `bypass_no_reference_frames` 允许存在，但若整场都直通，不能认为 AEC 工作。`processing_resets` 是包装层显式复位计数，不包含 APM 内部所有调整。

处理后单声道文件应有 `capture_frames * 2` 字节，原始双声道为 `capture_frames * 4` 字节。20ms输出拆块后仍按原采集时长归档，不改变PTS。采集会多留播放排空后的尾声，所以不要求其长度与参考相等。

在电脑／虚拟机用耳机分别试听（不在设备音箱回放录音）：

```sh
ffplay -nodisp -autoexit -f s16le -ar 48000 -ac 2 \
  -af 'pan=mono|c0=c0' aec_on_01/capture_raw.pcm
ffplay -nodisp -autoexit -f s16le -ar 48000 -ac 1 aec_on_01/capture_aec.pcm
```

合成音仅用于确认信号路径和初步变化。**最终还需使用至少10秒正常人声素材，按相同命令替换 `--input` 并换新目录，比较收敛后回声是否下降。** 不能只看整体RMS下降或文件变小就判定通过，也不要求持续底噪被AEC消除。

### 8.3 近端与双讲、异常

- 近端单讲：使用足够时长的静音播放素材跑 `duplex --aec on`，设备旁正常说话；与 `off` 对照，确认近端人声没有明显吞音或失真。不要用“没有参考而旁路”的结果替代已启用AEC时的近端保护测试。
- 双讲：播放人声素材，同时在设备MIC旁说话；检查回声抑制与近端清晰度，两者都要听。
- 每次模式/素材改变使用新目录。发生XRUN或算法错误的实验保留证据，但判失败；停止其他占用声卡的程序后重新测试，不强行接受残缺记录。
- 本轮验证成功后，才把处理接口装配到正式网关采集发布前和对讲播放成功后；这次尚未改动正式运行链路。

### 8.4 自动化验证边界

本轮通过公开C接口确认“旧实现等待采集导致参考处理计数仍为0”的失败，再改为立即处理；CLI先确认旧程序拒绝 `--aec`，再补实现。真实APM宿主契约、回放和ALSA null测试通过，RK3568交叉构建通过。自动化不访问物理声卡，不代表声学效果、实际实时预算或长期时钟漂移已验收。

验证明细：11组公开C接口测试（含16种格式组合、合成80ms线性回声衰减、录放与控制并发），6项离线文件回归，播放时序null测试，以及8项CLI测试全部通过。ASan/UBSan构建下同样通过4个CTest测试项（第三方APM本体未插桩）。ARM64交叉程序另在QEMU 7.2下运行公开C接口测试通过；模拟器结果不能替代开发板实时性能和音箱效果测试。全部验证使用编译服务器独立临时源码镜像，没有覆盖服务器项目工作区或在设备上播放/录音。

## 9. AEC 可观测性与可重复排查（2026-11-20）

本节不调整抑制强度、NS、AGC或外部延迟，也没有接入正式网关。先固定素材、声道、音量和位置，通过 `--diagnostics` 记录算法过程，再用同一批证据区分录放错误、线性相减和后续抑制造成的变化。诊断默认关闭。

### 9.1 从独立APM维护源码准备诊断SDK

真实 APM 2.1 测试发现：`AudioProcessing::Config::echo_canceller.export_linear_aec_output` 只创建输出缓冲，没有把开关传入内部 `EchoCanceller3Config::filter.export_linear_aec_output`。直接开启会在 `BlockFramer::InsertBlockAndExtractSubFrame` 崩溃。现已在独立APM源码中同步单/多声道开关，并加入运行期能力标记和内置残余回声检测器安装入口；没有调整滤波器、延迟或抑制参数。

源码、维护修改和SDK构建脚本统一归APM工程所有，网关不再保存patch或修改第三方源码。维护版本如下：

| 项目 | 固定值 |
|---|---|
| 上游来源 | <https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing> |
| 上游基线 | `846fe90a289f58b7c9303a635142aa2c7caa93e5`（v2.1） |
| 本地维护分支 | `rkmgw/apm-2.1-diagnostics` |
| 当前维护提交 | `141d9b45a542db582a6d4c743568eae477453102` |
| SDK构建脚本 | **APM源码工程**中的 `rkmgw/build_diagnostic_sdk.sh` |

维护分支目前只在编译服务器本地APM仓库中，未推送到远端；不能从官方地址直接检出这个本地维护提交。其他机器应先取得该维护源码版本；不是任意“最新代码”或未经修改的官方v2.1。来源与迁移记录见 [APM源码选型文档](../../../../bussiness/audioProcessing/doc/设计/01_APM源码选型与实施验证过程.md)。

构建脚本直接编译当前维护源码，要求跟踪文件已提交且干净，不拉取或应用补丁，不覆盖已有SDK。工作目录和SDK目录必须是源码树之外互不嵌套的新目录。先配置原有Meson、Ninja、工具链环境；以下全部是可替换的通用路径示例：

```sh
cd /opt/source/RKMediaGateway
export APM_WORK_ROOT=/opt/source/webRTC-APM
export APM_SOURCE="$APM_WORK_ROOT/sources/webrtc-audio-processing-2.1"
export MESON_PYTHON="$APM_WORK_ROOT/tools/python-3.11.10/bin/python3"
export PYTHONPATH="$APM_WORK_ROOT/tools/meson-0.63.3"
export PATH="$APM_WORK_ROOT/tools/ninja-1.11.1.1/ninja/data/bin:$PATH"
export APM_DIAG_SDK=/opt/build/webrtc-apm-diagnostics-sdk

# 工作目录和SDK目录都必须不存在；CROSS_FILE须为已验证的RK3568交叉编译配置。
export CROSS_FILE="$APM_WORK_ROOT/build/rk3568-cross.ini"
git -C "$APM_SOURCE" rev-parse HEAD
# 应为上述维护提交；新版本必须先完成验证并更新依赖记录。
bash "$APM_SOURCE/rkmgw/build_diagnostic_sdk.sh" \
  /opt/build/apm-diagnostics-work "$APM_DIAG_SDK" "$CROSS_FILE"
```

宿主验证时省略最后的 `CROSS_FILE` 参数，并选不同的新目录；不要混用宿主和ARM64 SDK。脚本使用已下载的 Abseil，禁止联网下载。交叉构建所需工具链宿主库路径仍按项目原构建环境设置 `LD_LIBRARY_PATH`。

输出的 `VERSION.txt` 记录实际APM维护提交；`linear_export.sha256` 与实际 `.so.1` 绑定。脚本确认库同时导出线性能力标记和检测器安装入口。网关CMake保留hash校验，运行时保留实际加载库的能力检查，防止 `LD_LIBRARY_PATH` 加载同SONAME旧库。未修复SDK仍可运行不带诊断的原功能；请求诊断则明确失败，不自动降级或冒险打开开关。**只更新程序或只复制标记文件都不够。**

用新 SDK 构建独立测试，以下从项目根目录开始：

```sh
export PROJECT_ROOT="$PWD"
mkdir -p build/audio-diagnostics
cd build/audio-diagnostics
cmake "$PROJECT_ROOT/test/audioProcessing" \
  -DBUILD_TARGET=all -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$PROJECT_ROOT/build/rk3568.cmake" \
  -DRKMGW_APM_ROOT="$APM_DIAG_SDK"
cmake --build . -- -j4
```

部署时将新测试程序和对应 SDK 的 `lib/libwebrtc-audio-processing-2.so.1` 一起复制到设备专用测试目录。`linear_export.sha256` 用于编译期能力核验，不必放到板端；运行库必须与编译产物配套。不要覆盖系统音频库或把第三方库提交到 Git。

### 9.2 设备执行：先预检，再录制三类场景

设备专用目录中准备已验证的人声、静音素材；停止其他占用声卡的程序，显式配置并回读 Mixer。保持音箱/MIC位置及音量固定，不把手机近端声音混入开发板播放参考。

```sh
export LD_LIBRARY_PATH="$PWD:${LD_LIBRARY_PATH:-}"
./audio_processing_duplex_test --help
./audio_processing_duplex_test --mode duplex --aec on --diagnostics --mic-channel 0 \
  --input speech_zh_48k_stereo_30s_gain12db.pcm --duration 30 \
  --output-dir diagnostic_preflight_01 --validate-only
test_ret=$?
echo "preflight_exit=$test_ret"
```

预检只校验CLI/素材，不打开声卡，也不初始化APM；因此运行库诊断能力仍由实际启动时检查。以下是双讲的一轮完整命令，结果目录均须不存在：

```sh
./audio_processing_duplex_test --mode duplex --aec off --diagnostics --mic-channel 0 \
  --input speech_zh_48k_stereo_30s_gain12db.pcm --duration 30 \
  --output-dir diagnostic_doubletalk_off_01 >diagnostic_doubletalk_off_01.console.log 2>&1
test_ret=$?
echo "off_exit=$test_ret"
cat diagnostic_doubletalk_off_01/summary.txt

./audio_processing_duplex_test --mode duplex --aec on --diagnostics --mic-channel 0 \
  --input speech_zh_48k_stereo_30s_gain12db.pcm --duration 30 \
  --output-dir diagnostic_doubletalk_on_01 >diagnostic_doubletalk_on_01.console.log 2>&1
test_ret=$?
echo "on_exit=$test_ret"
cat diagnostic_doubletalk_on_01/summary.txt
```

双讲：前5秒只播放远端人声；约5～25秒你在MIC旁正常说话；最后5秒停止说话。两轮保持距离、音量和近端内容尽量一致，记下实际开始/停止时刻，不用总RMS下降代替近端清晰度。音乐为补充测试，人声与音乐的结论分别记录。

- 远端单讲：使用同一人声素材，全程不在MIC旁说话，目录改为 `diagnostic_far_*`。
- 近端单讲：`--input` 换成 `silence_48k_stereo_30s.pcm`，在MIC旁说话，目录改为 `diagnostic_near_*`。静音参考仍须持续提交，不能用无参考旁路替代。
- 若是排查已复现问题，先只重测对应场景，不需要每轮重做全部基线。每次只改一个因素。

通过运行门槛：退出码、result、interrupted、两方向XRUN、processing_errors均为0。开启组应实际进入AEC。启动收敛、近端吞音、双讲恢复仍需分别听音，结果码0不是声学效果合格。

### 9.3 新增证据及格式

| 文件 | 口径 |
|---|---|
| `capture_linear_16k.f32le` | 16kHz、单声道、归一化float32小端；只写实际有效10ms块，不是S16，也不是48kHz |
| `aec_blocks.csv` | 每10ms一行；记录原采集采样索引、PTS、所属20ms接口调用区间、线性块有效性及16kHz文件位置 |
| `aec_metrics.csv` | 约每秒一行；含观测单调时间、底层快照时间、delay、ERL、ERLE及底层可能不提供的指标 |

原始MIC、参考和最终输出仍然保留。关闭AEC或无参考时，线性块记 `valid=0`、文件位置 `N/A`，不伪造静音。指标缺失写 `N/A`；`sampled_us` 是查询时间，不是声卡采样时刻。指标可能尚未收敛或该版本不提供，不能强求每一项都有数值。

诊断复制进入原有固定256槽队列，由同一写盘线程执行IO；队满或写盘失败使实验失败，不丢诊断后继续报成功。额外复制和算法导出存在开销，仍需看板端处理时间，不能以模拟器代替实时预算。块关联不等于逐样本声学对齐；中间输出还存在算法滤波延迟和带宽差异。

### 9.4 本机／虚拟机分析与试听

把整个结果目录和外部 console 日志取回，在项目根目录执行；只需 Python 3.6+ 标准库，不访问声卡、不修改原文件：

```sh
python3 test/audioProcessing/duplex/analyze_diagnostics.py \
  diagnostic_doubletalk_on_01 --output-dir diagnostic_doubletalk_on_01_analysis
```

参数中的输入路径改成实际结果目录。输出目录必须不存在，复测换新后缀。打开 `report.html` 查看三路电平包络和指标表；`timeline.csv` 按采集块关联原始／线性／最终电平及此前最近的指标。指标列是低频保持值，不是每20ms新测量，必须一起检查 `metrics_timestamp_us`、`native_sampled_us`。

- `raw_mic.wav`：选定MIC单声道，原配置采样率。
- `processed_mic.wav`：最终单声道，原配置采样率。
- `linear_16k.wav`：16kHz线性结果的S16试听版，只有限幅量化，没有归一化；仅全部块有效且连续时生成。有缺口时不拼接成貌似连续的录音。

用电脑耳机、相同播放音量比较，不在设备音箱回放测试录音。原始／最终与16kHz线性结果带宽不同，不能用逐样本相减判断损伤；线性试听不是最终产品音质。

排查分支：原始就断续先查录放；线性阶段近端已受损先查参考及滤波；线性阶段正常但最终近端断续，再查残余回声抑制。上述都只是缩小范围，不仅凭RMS或单个ERLE值直接判根因。

### 9.5 本轮自动化边界

新增测试仍只跨公开C接口及CLI／结果文件：诊断关闭与旁路有效性、逐10ms线性取出、复位不泄漏旧快照、无设备预检、缺失数据N/A、线性映射与跨采样率、旧结果保护。旧运行库即使被LD_LIBRARY_PATH优先加载，也应在声卡初始化前明确拒绝诊断。

本轮已在编译服务器独立镜像完成真实APM宿主回归、ASan/UBSan包装层回归、RK3568交叉构建及ARM64模拟器公开接口回归。未对第三方APM本体做全量sanitizer插桩，未启动开发板播放或录音，正式网关和算法抑制参数未修改。

### 9.6 分层监控与新增数据（2026-11-22）

仍使用第9.2节的 `--diagnostics` 命令，不需要开启新的常驻服务，也没有修改AEC算法参数。三个监控类别是报告视角，不表示都放在算法模块中：

- `audioProcessing/src/debug/AecDiagnostics`：只负责运行库能力、逐10ms线性输出和APM指标；借用当前APM实例，沿用原有采集锁/生命周期门禁，不拥有声卡、不执行文件IO、不另建线程。
- `audioCapture` 中的 `audio_capture_get_timing()`：采集所属线程在read调用外读取一次ALSA状态；`AudioPlayback::getTiming()`继续由播放所属线程读取。两者都把副本交给汇总层，不从写盘线程访问PCM句柄。
- `duplexMonitor`：现有唯一写盘线程汇总设备、性能及包装层事件；不新增业务层全局监控模块。待正式网关也消费这些观测时，再提取公共汇总实现。

新增文件：

| 文件 | 含义与有效性 |
|---|---|
| `capture_timing.csv` | 每个原始采集period一条：状态查询区间、PCM状态、驱动delay/avail、最终buffer容量、状态时间戳及累计XRUN |
| `performance.csv` | 约每秒一条：诊断队列入队深度/高水位、一次包装处理的墙钟/线程CPU耗时，以及实际查询区间内的进程CPU占用 |
| `audio_events.csv` | 已观测到的采集/播放XRUN恢复、包装层参考超时、reset及处理错误计数变化；时间是观测时刻，不保证是事件实际发生时刻 |

开启诊断时，工具显式请求采集侧ALSA `TSTAMP_ENABLE + MONOTONIC`，并回读确认。设备不支持该设置会明确初始化失败，不暗中把其他时钟声明成MONOTONIC。关闭诊断时保留原来的时间戳策略。

必须区分三个时间概念：

1. `capture_pts_us` 是现有采样计数推导的媒体PTS。
2. `query_begin_us/query_end_us` 是应用查询调用的CLOCK_MONOTONIC区间。
3. `status_timestamp_us` 是ALSA状态更新时间；只有独立valid标志有效时才使用，**不是承诺精确的ADC首样本时间戳**。

采集 `delay_us` 是查询时刻设备报告的延迟；刚读出的MIC块已不在该队列里，不能把这个值直接当作MIC块进入APM前的全部等待时间，更不能直接配置为AEC完整路径延迟。PCM非RUNNING、负值或无法安全换算时保留无效状态。

性能口径：

- `processing_wall_us` 包含这次APM包装调用的等待和处理；`processing_cpu_us` 是相应采集线程CPU计时，不包含阻塞read。二者不同，不能用一个替代另一个。
- `process_cpu_one_core_percent` 是整个测试进程的区间CPU占用，按一核100%计，多线程时允许超过100%，不等于AEC CPU或整机CPU。第一次没有差分基线时写N/A，实际采样时间另见 `process_cpu_query_us`。
- `queue_depth_on_submit` 是该记录入队后的归档队列深度，含本条记录；不是ALSA队列、APM内部render队列或对讲网络缓冲。
- 队满时仍明确报错停止，不静默丢弃。`summary.txt` 新增高水位和拒收记录数；拒收记录不等于实际音频帧数，XRUN也不能换算成确切丢帧数。

`analyze_diagnostics.py` 命令不变，新增字段合入 `timeline.csv`。设备状态按采集索引精确关联；低频CPU/队列值保留观测来源时刻，不把保持值伪装成每帧新测量；单次线程CPU耗时只填写在对应处理记录。旧版结果缺少这些文件时显示N/A，仍可分析已有PCM。

**暂不提供假的内部指标：**AEC3内部Render Buffer Events尚无稳定的公开观测，标为不可用；Convergence只观察延迟/ERLE的变化，不自动声明已收敛。包装层超时/reset与底层缓冲事件不是一回事。还没有写入队列的失败记录可能只在console和summary保留错误，不应要求事件CSV覆盖所有错误。

本轮增加了经真实ALSA file/FIFO按20ms供给PCM的宿主CLI测试，验证CPU差分和设备快照，不打开物理声卡；这不是板端实时性或AEC声学效果验收。

### 9.7 启用残余回声检测分数（2026-11-22）

此前 `residual_echo_likelihood` 保留为可选字段，但未安装检测器，显示N/A。本次在 `diagnostics_enabled=1` 时显式安装上游内置 `ResidualEchoDetector`，由同一个APM管理其生命周期和录放分析；普通模式不创建它。检测器只分析，不改变PCM、抑制参数或NS/AGC设置；诊断存在额外CPU开销，需要用现有性能观测评估。

固定2.1 SDK没有公开内置检测器的创建入口，因此在独立APM维护源码中增加安装入口。入口只给当前builder安装内置检测器，引用计数与创建/销毁都由同一SDK和APM管理；不把私有检测器头文件复制进业务模块，也不在项目中重写评分算法。

两处修改及 `rkmgw/build_diagnostic_sdk.sh` 现已一起纳入APM维护提交，网关不再保存或应用两个patch。按第9.1节从维护源码直接构建到**全新工作目录和SDK目录**，重新编译程序，并将对应新库一起部署。只有上一版线性修复的SDK不够；缺少安装入口时初始化明确报不支持，不继续给出N/A假装检测器已启用。未开启诊断的原模式仍可使用原SDK。

命令仍是 `--aec on --diagnostics`，没有额外算法强度参数。成功创建处理实例后，summary显示 `residual_echo_detector=enabled_diagnostics_only`；真实执行AEC时，约每秒把检测器的有限分数写入 `aec_metrics.csv` 的 `residual_echo_likelihood`，分析报告和 `timeline.csv` 原样保留。AEC关闭或没有参考而旁路时仍显示N/A，不能把这些时段当成有效消回声结果；reset清除旧诊断快照。

解释方法：

- 分数通常在0～1，越高表示检测器越怀疑处理后信号仍存在与参考相关的回声。它不是音量、不是dB，0.8也不表示剩余80%回声。
- 先在参考确实有声音、采集有效、没有XRUN的远端单讲中看稳定后的趋势。检测器有预热过程，开始时低分或0不等于已无回声。
- 持续高分、录音中可辨的残余回声以及ERLE变化一起出现，才构成进一步排查的线索；不定义未经场景验证的通用阈值，更不自动宣称“回声过大”。
- 双讲、音乐、底噪和低电平会影响统计判断；低分也不能证明近端没有被误伤。近端清晰度仍须单独试听。

本次公开接口测试先确认旧实现的分数无效而失败，再验证内置检测器能提供有限分数，以及reset/无参考/关闭模式不会泄漏旧分数。自动化只验证接入和观测契约，不代替实际声学评分校准。
