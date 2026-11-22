# audioProcessing 模块详细设计

## 2026-11-22 SDK维护职责迁移

APM线性输出修复、残余回声检测器安装入口及SDK构建脚本已归入独立APM源码仓库的 `rkmgw/apm-2.1-diagnostics` 分支，维护提交为 `141d9b45a542db582a6d4c743568eae477453102`。网关不再保存或应用第三方patch；依赖只通过SDK文件、版本说明和能力检查交付。上游地址、基线及本地维护分支未发布的限制见 [源码选型文档](01_APM源码选型与实施验证过程.md)，实际构建命令见双工README第9.1节。

本次仅调整源码和构建流程的归属；诊断Interface、开关、处理锁、线性输出和残余检测行为不变。历史章节中的“补丁重建”描述仅记录发现问题时的验证过程，不再是当前部署步骤。

## 2026-11-22 残余回声检测接入

诊断模式在APM创建前通过SDK显式入口给builder安装上游内置 `ResidualEchoDetector`。`AecDiagnostics` 隐藏该能力探测和安装细节，检测器随同APM管理；业务模块不接触其私有头文件或原始引用计数，不改变AEC处理参数。普通模式不安装。运行库没有新入口时明确初始化失败，不能仅保留字段而没有实际检测来源。

现有 `residual_echo` 映射真实的可选检测分数，并由已有CSV及分析报告导出；旁路及reset仍遵循无效/清旧快照契约。分数不是残余回声功率或质量阈值，不单独用于判断“回声过大”或AEC验收。部署及使用见双工README第9.7节。

## 2026-11-22 诊断职责拆分

`src/debug/aecDiagnostics.h/.cpp` 集中封装APM能力校验、逐块线性输出和低频可选指标。`AudioProcessor` 继续拥有APM、流状态及全部锁，诊断对象不创建APM、不增加线程或锁。采集在原有锁/门禁下调用诊断，控制在排他门禁下清理快照；ALSA、队列、CPU、CSV不依赖或进入该内部模块。

设备只读查询由各设备所属模块提供，双工工具的 `DuplexMonitor` 消费其自有快照并在已有写盘线程归档。采集状态时间戳、应用单调查询时间、媒体PTS和AEC估计延迟分别保留含义；不假定ADC首样本精确时间。CPU区分进程区间占用和单次包装调用线程耗时，队列明确指归档队列，XRUN/拒收不推导丢帧数。内部render缓冲事件及“已收敛”布尔量没有真实来源时不伪造。完整格式见双工README第9.6节。

## 2026-11-20 诊断扩展

默认关闭的 `diagnostics_enabled` 及单次 `audio_processing_process_capture_diagnostics` 在普通采集入口之外提供诊断；两个入口共用同一采集方向锁，不得为同一PCM各调用一次。当前诊断只接受选定后的单声道MIC，普通模式的单双声道能力不变。

诊断从每次10ms `ProcessStream` 后立即复制16kHz归一化float线性输出；一次调用最多12块，返回固定自有数据，不借用第三方缓冲。采集方向约每秒查询一次可选算法指标，各字段有独立valid标志。旁路时不导出旧块或旧快照，reset清除快照。指标不是声学质量验收，也不把无效字段当0。

独立双工工具把诊断副本送入已有有界写盘队列，由 `DuplexDiagnostics` 负责文件格式和采样位置映射，不在算法模块执行IO，不新增录放线程。`aec_blocks.csv` 保留无效块，线性文件只包含有效块；原采样率、16kHz文件位置、媒体PTS、接口单调时间分别定义。分析工具按显式映射关联，不猜测声学逐样本对齐。完整部署、格式及命令见 [双工README第9节](../../../../test/audioProcessing/duplex/README.md)。

真实2.1依赖测试暴露公开导出开关未传递到AEC3的问题，直接启用会崩溃。本轮以固定源码补丁传递单/多声道开关，增加运行时能力标记，不调整AEC参数。SDK在独立副本重建；CMake检查与库hash绑定的标记，实际运行时再检查加载库，旧SDK保持非诊断功能可用，但诊断请求明确返回不支持。

## 现行设计：2026-11-17 双向及时输入与内部延迟估计

本节对应最新实现。后面的原章节及旧图保留为2026-11-08历史设计记录，不再代表当前队列、线程与延迟接口。

- **参考方向**：`submit_render` 在本次调用中，逐10ms将PCM副本交给 `ProcessReverseStream`，返回后不再借用输入。没有等待MIC的包装层参考队列；APM内部历史缓存仍然存在。
- **采集方向**：`process_capture` 独立分块调用 `ProcessStream`，输入输出的声道、帧数和媒体PTS保持一致。单独双工工具在调用前选出有效MIC，原始录音不变。
- **延迟**：保持默认AEC3内部延迟估计，不调用 `set_stream_delay_ms`。已移除 `path_delay_ms` 和参考队列容量配置，未知不冒充0；不公开外部估计模式。ALSA状态与APM调用时间是诊断观测，不能把文件位置差或队列尾部delay当作算法真值。
- **锁职责**：render/capture各有方向锁，方向锁先于生命周期门禁；数据操作共享门禁，reset和开关操作排他。状态锁最后获取，只保护计数和有效性，不持有它执行APM、等待门禁或操作声卡。固定参考副本只在render方向使用。
- **失效恢复**：参考超时只记一次并转为无参考直通；新参考到来前排他复位。算法失败标记待复位，不返回有效输出。显式reset用于设备重开、XRUN等事件。销毁前调用方必须停止两方向。
- **统计**：保留实际处理参考块数、三种采集输出、耗时、错误、超时和包装层reset计数；删除包装层排队/溢出计数。此处reset计数不包含AEC3内部所有历史调整。
- **独立工具**：成功完整写入后及时提交实际PCM参考；原始全声道写入 `capture_raw.pcm`，处理后的有效MIC单声道写入 `capture_aec.pcm`。关闭AEC同样保存单声道直通，格式及模式记录于summary。timing记录处理接口调用区间，不冒充硬件ADC/DAC时间。NS和AGC保持关闭。

测试只跨公开C接口及CLI/结果文件。真实APM宿主接口和回放、ALSA null测试与RK3568交叉构建已验证；不代表真实声学消回声、实时预算或长期时钟漂移已验收。正式网关暂未接入，步骤见 `test/audioProcessing/duplex/README.md` 第8节。

## 历史设计记录（以下为旧版，仅用于追溯）

## 1. 设计目标与实现范围

本文对应当前 `bussiness/audioProcessing` 代码，源码来源和构建过程见 [APM 源码选型与实施验证过程](01_APM源码选型与实施验证过程.md)。

模块把播放参考 PCM 和麦克风 PCM 交给 AEC3，返回采样数、声道布局、采样率及 PTS 不变的采集处理结果。AEC 关闭或没有有效参考时，明确逐采样直通。

当前已实现独立模块和合成/离线测试；尚未接入 ALSA 回调、AudioTalkback、公共音频 worker 或正式网关配置。

### 1.1 职责

- 严格校验配置与每帧输入，拒绝非法参数，不归一化。
- 管理 APM 生命周期、有界参考队列、10 ms 分块和算法串行调用。
- 明确缓冲所有权、旁路条件、开关/重置及错误返回。
- 提供一致的配置和统计快照，隐藏第三方类型与 C++ 异常。

### 1.2 不承担的职责

- 不打开或配置 ALSA，不执行采集、播放、重采样、声道选择或混音。
- 不解析 Opus/RTP，不管理 WebRTC 会话、说话人或网络抖动缓冲。
- 不管理音频编码组，不进行协议路由，不修改媒体 PTS。
- 不自动测量声学延迟，不自动修正两路时钟漂移。
- 不创建处理线程；调用方提供有序的参考与采集调用。
- 当前只启用 AEC，不启用 NS、AGC。

## 2. 模块关系与文件职责

![audioProcessing 模块关系](drawio/audioProcessing模块关系.svg)

图源：[audioProcessing模块关系.drawio](drawio/audioProcessing模块关系.drawio)。

图中表示当前调用和存储关系，不表示模块会创建图示对象对应的工作线程。当前调用方是独立测试；正式网关接入位置见第 13 节。

```text
bussiness/audioProcessing/
├── inc/
│   └── audioProcessing.h          # 唯一公共 Interface，纯 C
├── src/
│   ├── audioProcessing.cpp        # C 入口、不透明句柄、异常隔离
│   ├── audioProcessor.h          # 内部 AudioProcessor 类及分组状态
│   └── audioProcessor.cpp        # 参考缓存、状态机和 APM 调用
├── CMakeLists.txt
└── doc/设计/
```

### 2.1 为什么保留一个内部 C++ 类

`AudioProcessor` 集中管理 APM、参考队列、两把锁和累计统计，避免让调用方处理这些关联状态。公共 C Interface 不暴露 `webrtc::AudioProcessing`、`rtc::scoped_refptr`、STL 容器或锁。

`AudioProcessingHandle` 内部直接持有一个 `AudioProcessor`，没有再套一层 Pimpl，也没有为尚不存在的多个算法实现建立抽象继承体系。`extern "C"` 负责 C 链接约定；第三方类型隔离由公共头和私有实现的划分保证。

### 2.2 实例边界

一个实例对应一套实际播放/采集声学链路，不对应一个编码组、协议或浏览会话。

目前模块不是全局单例：不同实例有独立的参考、算法和统计，便于测试隔离，也不会把两套物理设备误接到同一算法状态中。正式网关若只有一套声卡，只需由上层持有一个实例。

## 3. 公共数据模型与参数约束

公共类型完整定义见 [audioProcessing.h](../../inc/audioProcessing.h)。

### 3.1 配置

| 结构/字段 | 含义及限制 |
|---|---|
| `pcm.sample_rate` | 两方向公共采样率，8000/16000/32000/48000 Hz |
| `pcm.capture_channels` | 采集及处理输出声道数，1 或 2 |
| `pcm.render_channels` | 播放参考声道数，1 或 2，允许不同于采集方向 |
| `pcm.max_samples_per_channel` | 单次每声道采样上限，10 ms 整数倍，范围 10～120 ms |
| `aec.enabled` | 只接受 0 或 1 |
| `aec.render_queue_capacity_blocks` | 10 ms 块数；至少容纳一次最大输入，最多 100 块 |
| `aec.reference_timeout_ms` | 最近参考提交后的有效期限，20～5000 ms，使用单调时钟 |

所有成员必须显式填写。模块没有填缺省值的 normalize 阶段。运行期只支持改变 AEC 开关；改变采样率、声道或缓存参数需要重建实例。

双声道 PCM 不等于有两只麦克风。如果硬件只在一个数字声道上有信号，本模块不会自行选择有声通道或把两通道平均；这属于调用方的采集布局和编码输入策略。

### 3.2 输入与输出

| 类型 | 用途 | 存储约定 |
|---|---|---|
| `AudioProcessingPcmInput` | 指针、每声道采样数、采样率、声道、PTS | 交错 S16_LE；当前调用期间借用 |
| `AudioProcessingCaptureInput` | 采集 PCM，加 `path_delay_ms` | 延迟 0～500 ms，由调用方提供 |
| `AudioProcessingPcmOutput` | 调用方输出存储、容量及成功后的元数据/mode | `capacity_samples` 为全部声道的 `int16_t` 总数，不是字节数 |

两方向每次调用长度均须为 10 ms 整数倍且不超过配置上限。输出允许与采集输入指针相同；独立输出时也保证填入有效 PCM。播放原缓冲只在参考提交调用期间使用，返回后可复用。

48 kHz 示例：

```text
10 ms：480 个采样/声道；双声道为 960 个 int16_t，即 1920 字节。
20 ms：960 个采样/声道；双声道为 1920 个 int16_t，即 3840 字节。

一帧 20 ms 双声道 PCM：
  块 0 = samples[0..959]      # 前 10 ms，含 L/R 交错采样
  块 1 = samples[960..1919]   # 后 10 ms，含 L/R 交错采样
```

## 4. 公共操作与生命周期

| Interface | 行为 |
|---|---|
| `audio_processing_create` | 校验配置、预分配队列/快照、初始化 APM，全部成功后发布句柄 |
| `audio_processing_destroy` | 销毁状态及缓存；NULL 无操作；调用前须停止并发访问 |
| `audio_processing_submit_render` | 校验并复制实际播放 PCM；关闭时只统计有效提交，不入队 |
| `audio_processing_process_capture` | 校验、准备输出、消费参考、执行 AEC 或明确直通 |
| `audio_processing_set_aec_enabled` | 状态变化时清参考并重置；重复设置当前值不操作 |
| `audio_processing_reset` | 清参考和算法历史，保留配置及累计统计 |
| `audio_processing_get_config` | 返回配置副本，包括当前 AEC 开关 |
| `audio_processing_get_stats` | 返回两个方向一致的统计快照 |

典型生命周期是“创建 → 两方向有序提交/查询 → 必要时切换或重置 → 停止所有调用 → 销毁”。销毁不是可与其他接口并发的取消操作。

### 4.1 初始化算法

`initializeBackend()` 预先创建 AEC3：

- `echo_canceller.enabled=true`，`mobile_mode=false`；
- `noise_suppression.enabled=false`；
- `gain_controller1.enabled=false`、`gain_controller2.enabled=false`；
- 多声道处理开关分别按采集和参考声道配置；
- 明确设置两方向的 `StreamConfig`，采集输出布局与采集输入相同。

即使公共 `aec.enabled=0`，内部对象仍预先初始化；公共开关控制包装层是否调用算法。这样关闭时不会误依赖 APM 的独立输出复制行为，重新启用时也有明确的状态重置语义。

当前保留 AEC 默认的相关预处理，包括默认的 `enforce_high_pass_filtering=true`，所以“没有启用 NS/AGC”不等于“AEC 模式下完全没有高通等信号变化”。关闭模式由本模块直接复制，不经过这些处理。

## 5. 播放参考提交过程

`submitRender()` 按以下顺序执行：

1. 获取 `render_mutex_`，校验数据指针、格式和长度。
2. 累计 `render_frames`；若 AEC 关闭，返回成功但不缓存参考。
3. 计算输入包含的 10 ms 块数。
4. 如空间不足，丢弃足够的最旧块，累计丢块/溢出统计，并标记下一次采集需要重置算法。
5. 按播放顺序复制每个块到环形队列，更新队列长度和累计入队块数。
6. 更新最近参考提交的单调时间及 `reference_seen_`，释放锁并返回。

队列通过 `render_head_` 和 `render_count_` 表示有效范围。单次最大输入不会大于队列容量，因为创建时已检查这个约束。

容量为 4 块的例子：

```text
原队列：R0 R1 R2 R3
新输入：R4 R5
需要空间：2 块
丢弃：R0 R1
新队列：R2 R3 R4 R5
动作：overflow_events += 1，dropped_blocks += 2，标记待重置。
```

保留最新参考是为了限制积压，不代表算法能无感跨过丢失参考。下一次采集会先重置，再处理新的参考快照。告警在首次及每累计 100 次溢出时打印，避免持续溢出刷屏；计数则记录每一次事件。

## 6. 采集处理过程

### 6.1 正常处理时序

![audioProcessing 处理时序](drawio/audioProcessing处理时序.svg)
图中队列与 APM 是调用对象，不是模块创建的独立线程；调用方代表外部播放和采集方向。

图示为启用 AEC、参考有效的 20 ms 正常流程。超时/溢出/错误恢复按第 8 节处理；正常帧不会每次调用 `Initialize()`。

### 6.2 `processCapture()` 主流程

1. 记录单调开始时间，再获取 `processing_mutex_`；因此成功耗时包含处理锁等待。
2. 清理待输出元数据并检查初始化状态、请求、延迟、PCM 格式和输出容量。
3. 用 `memmove` 将完整采集输入复制到调用方输出，原地调用也成立。
4. 如 AEC 关闭，直接完成 `BYPASS_DISABLED` 输出。
5. 调用 `prepareReference()`，处理超时/待重置并取得参考快照。
6. 如参考无效，完成 `BYPASS_NO_REFERENCE` 输出。
7. 调用 `processBlocks()`：先处理本次全部参考快照，再逐块处理本帧采集输出。
8. 仅全部成功时填写元数据、mode 及成功处理统计。

这里先复制 PCM 再进行条件分支，是为了让独立输出和原地输出拥有同一套确定的契约，不能把底层“返回成功”当作“必定写了 dest”。

### 6.3 取走参考快照

`prepareReference()` 在已有处理锁基础上，短暂获取参考锁：

- 在锁内读取当前单调时间，避免并发提交使 `last_render_submit_us_` 比早先取的当前时间还晚，造成无符号减法下溢。
- 判断是否过期，记录是否需要重置。
- 按环形队列顺序复制到预分配的 `render_batch_`。
- 清空逻辑队列长度，取走待重置标记，然后释放参考锁。
- 如需重置，再在参考锁之外调用 APM `Initialize()`。

复制快照的目的不是零拷贝，而是不让参考提交线程等待整个算法执行过程。队列已取走、但算法仍在使用的那一批数据，由 `render_batch_` 单独持有。

### 6.4 调用 APM

`processBlocks()` 在处理锁下调用：

```text
for 本次参考快照中的每个 10 ms 块：
    ProcessReverseStream(参考块原地输入/输出)

for 当前采集帧中的每个 10 ms 块：
    set_stream_delay_ms(path_delay_ms)
    ProcessStream(调用方输出中的采集块，原地输入/输出)
```

一帧 20 ms 输入拆为两个 10 ms 块，不改变总采样数或交错声道布局。参考长度和本帧采集长度不要求块数一一相等，也不是按两个输入的 PTS 配对。

## 7. 两把锁与状态所有权

| 状态 | 主要保护机制 |
|---|---|
| APM 对象、`render_batch_`、初始化状态 | `processing_mutex_` |
| capture/AEC/旁路/耗时、重置与算法错误统计 | `processing_mutex_` |
| 环形队列、head/count、参考提交时间、参考有效和待重置标记 | `render_mutex_` |
| 参考提交、入队、丢弃和溢出统计 | `render_mutex_` |
| 已处理参考块计数 | 由处理线程在 `processing_mutex_` 下更新 |
| `config_.aec.enabled` | 写入时同时持有两把锁；参考侧读参考锁，采集/控制侧读处理锁 |
| 配置格式和容量 | 创建成功后不变 |
| 完整统计快照 | 同时持有两把锁读取 |

需要两把锁时，顺序固定为 `processing_mutex_ → render_mutex_`，不得反向。参考提交只取参考锁，不调用 APM；所有 APM 操作由采集/控制方向持处理锁串行执行。

“内部串行”不表示任意线程提交同一流都能自动保持媒体顺序。多个采集线程同时调用会竞争处理锁，先后顺序取决于调度；调用方必须保持同一流有序。

这种设计是有锁、有界复制，不是 lock-free，也不承诺参考提交绝不会等待锁。需要通过真实实时负载测试确认调度影响。

## 8. 处理模式与恢复状态

### 8.1 成功输出模式

| 条件 | mode | PCM 行为 |
|---|---|---|
| AEC 关闭 | `BYPASS_DISABLED` | 逐采样直通 |
| 尚未收到参考 | `BYPASS_NO_REFERENCE` | 逐采样直通 |
| 最近参考已超时 | `BYPASS_NO_REFERENCE` | 清旧历史后逐采样直通 |
| 已有有效参考，包含暂时没有新块的情况 | `AEC` | 调用 APM，不保证逐采样相同 |

暂时没新参考块不等于从未有参考：APM 可继续使用已分析的历史，直到包装层判定参考超时。模块不重复喂旧块冒充新播放，不凭空补静音。实际播放静音时，上层应提交真实静音 PCM。

`AEC` 仅表示本次进入了处理路径，不是“本帧已经消除了多少回声”的质量指标。

### 8.2 超时、控制和异常事件

| 事件 | 状态处理 | 统计/后续行为 |
|---|---|---|
| `now - last_submit > timeout_ms × 1000` | 清队列、时间及参考有效性，重置算法 | 首次过期累计一次 timeout；无新参考时不逐帧重复记 |
| 参考队列溢出 | 丢最旧参考，保留最新，标记待重置 | 下一次采集先重置，再处理快照 |
| AEC 开关变化 | 清旧参考、更新开关、重置算法 | 累计统计保留；重新启用需重新提交参考 |
| 重复设置当前开关 | 不清队列，不重置 | 无操作成功 |
| 显式 `reset` | 清参考和算法历史 | 保留配置及累计统计 |
| 参考/延迟设置/采集算法调用失败 | 清排队参考并标记待重置 | 当前调用报错，下次采集在处理前恢复算法状态 |
| APM 重置失败 | `initialized_=false` | 后续采集和控制不再正常处理，应销毁并重建实例 |

实际播放中断、ALSA XRUN 或说话人切换由上层明确调用 reset；不能把“最终会等到参考超时”当作完整中断处理。

## 9. PTS、参考新鲜度与路径延迟不能混用

### 9.1 PTS

采集 PTS 原样继承到输出，不叠加算法耗时。参考输入虽然也有 PTS 字段，但当前 `RenderBlock` 只保存 PCM，不保存/比较参考 PTS。因此本模块尚未实现基于 PTS 的两路精确匹配或漂移修正。

### 9.2 单调时间

`last_render_submit_us_` 只用于判断最近是否有新参考提交；`steady_clock` 避免系统时间校准引起跳变。它不是实际扬声器发声时刻，也不能直接与网络 RTP PTS 相减。

参考超时阈值是包装层失效策略，不是扬声器到麦克风的物理延迟。

### 9.3 `path_delay_ms`

调用方提供的值直接传给 APM，没有在模块中自动测量或归一化。固定版本 APM 头文件用下列关系描述本地设备路径：

```text
delay = (t_render - t_analyze) + (t_process - t_capture)

t_analyze：参考帧送进 ProcessReverseStream 的时刻。
t_render ：同帧第一个采样实际由硬件播放的时刻。
t_capture：对应采集帧第一个采样被硬件采集的时刻。
t_process：该采集帧送进 ProcessStream 的时刻。
```

不能直接用网络 RTT、函数调用的先后间隔、配置的 period 或 buffer 总容量代替。包装层参考队列会影响送进 APM 的时刻；实际接入时需结合播放排队、采集积压、参考快照时序等测量，示例中的 `40 ms` 不是实测结论。

## 10. 内存所有权和容量

| 数据 | 谁持有 | 有效期 |
|---|---|---|
| 参考提交输入 | 调用方 | submit 调用期间，随后可复用 |
| 参考环形队列 | `AudioProcessor` | 直到取走、溢出或清除 |
| 参考消费快照 | `AudioProcessor` | 处理锁保护下供 APM 使用，可与下一批入队并存 |
| 采集输入 | 调用方 | 当前调用期间；原地处理时同一存储会被修改 |
| 处理输出 | 调用方 | 由调用方决定，不是下一次调用会失效的内部视图 |
| APM 及其内部状态 | `AudioProcessor` | 实例生命周期 |

每个 `RenderBlock` 固定预留 960 个 `int16_t`，即 1920 字节，足够 48 kHz 双声道的 10 ms。队列和快照各预分配 C 个块，PCM 存储约为 `2 × C × 1920` 字节：C=8 时为 30 KiB，C=100 时为 375 KiB，不包含 APM 和容器控制开销。

包装层稳态不逐帧申请这些缓存，但 APM 自身初始化、重置和内部行为不包含在这个保证内。该模块明确进行了 PCM 复制，不能称为端到端零拷贝；后续编码包的 `MediaBuffer` 引用计数扇出是另一阶段的所有权机制。

## 11. 错误返回与统计口径

### 11.1 错误

| 错误类别 | 返回约定 |
|---|---|
| 空参数、格式/长度/容量/延迟非法 | `MEDIA_ERR_INVALID_PARAM` |
| 初始化配置不合法 | `MEDIA_ERR_INVALID_CONFIG` |
| 空句柄或采集/控制时未就绪 | `MEDIA_ERR_NOT_READY` |
| APM 创建失败或捕获分配异常 | `MEDIA_ERR_NO_MEMORY` |
| 底层算法失败或其他已捕获异常 | `MEDIA_ERR` |

错误在发现处打印日志。C 入口的 `guarded_call` 将 C++ 异常转换为 `MediaResult`，不让异常越过 C 调用界面；创建失败时不发布半初始化句柄。

**调用方必须先判断返回值，只有 `MEDIA_OK` 时输出有效。**内部处理类会清理待输出元数据，但空句柄在 C 入口就会返回，不能依赖任何残留 mode 判成功。算法中途失败可能已经改变部分输出；尤其原地调用时，若上层需要重试原始 PCM，应提前保留副本，不能继续编码失败结果。

### 11.2 统计

- `capture_frames` 是成功调用次数，不是 10 ms 块数；20 ms 一次调用也只计一帧。
- `capture_samples_per_channel` 累计每声道采样数，不乘声道数。
- `aec_frames`、两类 bypass 帧数表示本次成功调用采用的模式。
- `render_frames` 包含关闭时通过校验但被忽略的提交；`render_blocks_queued` 才表示实际入队的 10 ms 块。
- `render_blocks_processed` 表示成功交给 APM 的参考块；`render_queued_blocks` 是查询瞬间尚未取走的队列长度，不含正在处理的快照。
- `render_blocks_dropped` 统计队列因溢出、控制或过期被清除的块，不是完整的失败帧对账指标；已取走快照中途遇到算法错误时，不能仅靠几项计数强行推导守恒等式。
- `processing_errors` 针对初始化之后的底层调用失败，不等于所有非法参数返回次数。
- `resets` 只计成功重置；reset 和切换开关不清零历史计数。
- 成功处理耗时从获取处理锁之前计到输出完成，含锁等待、复制和算法，不含 ALSA、网络和编码；失败调用不进入成功耗时累计。

参考入队后被消费不等于音频已经从硬件播放，以上计数不能替代真实声学时序证据。

## 12. 构建和验证设计

### 12.1 构建边界

`audio_processing` 为内部静态库，私有链接 `rkmgw_apm` 导入的真实 `.so.1` 及 pthread。APM、Abseil 头和平台宏只供实现使用；C 调用方只需公共头和 `commonDef.h`。

内部实现要求 C++17，公共头可由 C11 编译。SDK 默认为 `thirdparty/webrtc-apm`，可显式通过 `RKMGW_APM_ROOT` 更换；不能把 ARM64 SDK 用于 x86 宿主运行。

模块和自有测试启用 `-Wall -Wextra -Werror`，第三方头作为系统头；CMake 使用兼容项目最低 3.10 的 imported target 属性写法。

当前只在 `all` 或两个音频处理测试目标下加入测试子目录，不把模块链接进生产网关。运行程序由目标板执行，不能在 x86 编译机直接运行交叉编译产物。

### 12.2 测试边界及覆盖

测试走公共 C Interface 和真实 APM，不依赖类私有成员。测试日志后端直接写 stderr，避免重定向网关输出。

| 契约测试组 | 核对内容 |
|---|---|
| disabled bypass | 独立输出逐采样直通，布局及 PTS 保持 |
| 20 ms AEC blocks | 参考分块、正常处理；短期无新参考也不立即旁路或重复统计参考 |
| strict configuration | 非法配置直接拒绝，句柄不泄漏 |
| strict PCM validation | 格式、长度、容量及延迟错误 |
| switch/reset/in-place | 清旧参考、累计统计和原地旁路 |
| overflow/timeout | 缓存有界、待重置和超时只计一次 |
| 16-format matrix | 8/16/32/48 kHz，采集/参考单/双声道的 16 个组合 |
| 10/20/120 ms | 可变调用长度和 AEC 原地处理 |
| instances/concurrency | 实例隔离、并发提交/采集/查询及有界队列 |

文件工具另有 6 项回归：关闭时逐字节一致、开启时采样数不变、拒绝不完整尾帧、拒绝时长不一致、禁止覆盖已有输出、拒绝非法开关。

9 组契约与 6 项文件回归已在板端通过；非法输入的 ERROR、溢出用例的 WARN 属于预期测试行为。没有宣称已完成底层故障注入、全部竞态证明或真实声学验收。

运行命令及证据见 [测试 README](../../../../test/audioProcessing/README.md) 和 [板端验证记录](../../../../test/audioProcessing/results/validation.txt)。

## 13. 正式网关后续接入约定

以下是接入位置约定，**不是当前已经实现的调用链**：

```text
播放方向：解码/PLC/FEC → 最终声道与软件音量处理 → 实际播放参考提交 + ALSA Playback
采集方向：ALSA Capture → AudioFrameSource → audioProcessing 一次处理
         → AudioEncoderManager 多编码组 → 输出协议
```

参考应来自最终实际播放布局，而不是压缩包、未执行的播放计划或尚在网络抖动缓冲中的帧。正式集成还需明确短写、XRUN、播放停止、说话人切换与参考提交之间的先后关系，不能简单在每次计划写声卡前无条件提交整帧。

所有编码组共用同一份处理后 PCM；不按协议各建一套 AEC，不因 AAC/Opus 参数相同或不同而改变算法实例边界。本轮不增加 raw/voice 两种 PCM 路由。

后续须完成真实数据录音、延迟测量、单讲/双讲、时钟漂移和完整网关负载验证。独立模块测试通过只是这些工作的基础，不替代产品级验收。

## 14. 图源与导出约定

- `drawio/audioProcessing模块关系.drawio` → `drawio/audioProcessing模块关系.svg`
- `drawio/audioProcessing处理时序.drawio` → `drawio/audioProcessing处理时序.svg`

在 draw.io 中导出 SVG，保持目录和基本文件名不变，本文的相对图片引用就会自动生效。本文不嵌入个人本机绝对路径，也不要求把 SVG 放到额外图片目录。
