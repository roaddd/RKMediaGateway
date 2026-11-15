/**
 * @file audioProcessor.h
 * @brief PCM 处理内部类：封装 APM、参考队列与状态，不参与协议或编码器管理。
 */
#ifndef RKMEDIA_AUDIO_PROCESSOR_INTERNAL_H
#define RKMEDIA_AUDIO_PROCESSOR_INTERNAL_H

#include "audioProcessing.h"
#include <api/audio/audio_processing.h>
#include <array>
#include <mutex>
#include <vector>

namespace rkmedia {

/** @brief 一个物理声学链路的处理状态；C 接口负责隔离异常和第三方类型。 */
class AudioProcessor {
public:
    AudioProcessor() = default;
    ~AudioProcessor() = default;

    /** @brief 严格校验配置，预分配参考队列并创建 AEC3；不打开声卡。 */
    MediaResult init(const AudioProcessingConfig *config);
    /** @brief 只复制参考；调用后原始播放缓冲可立即复用。 */
    MediaResult submitRender(const AudioProcessingPcmInput *input);
    /** @brief 串行处理一个采集帧，输出由调用方持有。 */
    MediaResult processCapture(const AudioProcessingCaptureInput *input, AudioProcessingPcmOutput *output);
    /** @brief 改变开关时重置状态，避免旧参考进入新的启用周期。 */
    MediaResult setAecEnabled(int enabled);
    /** @brief 清除参考与滤波历史，保留累计统计。 */
    MediaResult reset();
    /** @brief 在处理锁保护下复制配置。 */
    MediaResult getConfig(AudioProcessingConfig *config) const;
    /** @brief 按固定锁顺序获取两个方向一致的统计。 */
    MediaResult getStats(AudioProcessingStats *stats) const;

private:
    /** @brief 一个完整的 10 ms 参考块；只使用配置声道数对应的有效采样。 */
    struct RenderBlock {
        std::array<int16_t, 960> samples = {}; /* 48 kHz 双声道 10 ms 的最大交错数据量。 */
    };

    /** @brief 检查格式、时长和容量；不纠正配置。 */
    static MediaResult validateConfig(const AudioProcessingConfig *config);
    /** @brief 校验一帧 PCM 与指定方向的固定格式和长度约束。 */
    MediaResult validateFrame(const AudioProcessingPcmInput *input, int expected_channels) const;
    /** @brief 创建并初始化 APM，NS/AGC 保持关闭。 */
    MediaResult initializeBackend();
    /** @brief 重置 APM，底层失败时记错误日志和计数。 */
    MediaResult resetBackend();
    /** @brief 持有参考锁时清空队列和参考有效性，并累计被丢弃块数。 */
    void clearReferenceLocked();
    /** @brief 快照参考队列并处理超时/溢出；调用时持有处理锁，返回可消费块数及参考有效性。 */
    MediaResult prepareReference(size_t *block_count, bool *available);
    /** @brief 向 APM 提交参考快照，再逐 10 ms 原地处理采集缓冲。 */
    MediaResult processBlocks(size_t render_blocks, const AudioProcessingCaptureInput &input, int16_t *output);
    /** @brief 记录底层失败并使旧参考失效；下一次有效参考处理前重置算法。 */
    MediaResult backendFailure(const char *operation, int error);
    /** @brief 成功输出统一填写元数据并累计统计；调用时必须持有处理锁。 */
    MediaResult finishCapture(const AudioProcessingCaptureInput &input, AudioProcessingPcmOutput *output,
                              AudioProcessingMode mode, uint64_t started_us);

    /* 处理方向：独占 APM 及 capture/reset/config 统计；锁顺序始终先处理锁、后参考锁。 */
    mutable std::mutex processing_mutex_{};        /* 序列化采集处理、控制操作和快照。 */
    rtc::scoped_refptr<webrtc::AudioProcessing> processor_ = nullptr; /* 仅处理方向调用第三方库。 */
    std::vector<RenderBlock> render_batch_;        /* 预分配的参考消费快照，避免 APM 执行时占用参考锁。 */
    bool initialized_ = false;                    /* 创建成功后为 true，销毁要求调用方先停线程。 */

    /* 参考方向：只保护队列、有效性与 render 计数，不在此锁下执行 APM。 */
    mutable std::mutex render_mutex_{};             /* 保护下列环形队列状态和 render 统计字段。 */
    std::vector<RenderBlock> render_queue_;       /* 固定容量的 10 ms PCM 环形队列。 */
    size_t render_head_ = 0;                       /* 队列最旧块下标。 */
    size_t render_count_ = 0;                      /* 当前待消费块数。 */
    uint64_t last_render_submit_us_ = 0;           /* 最近一次有效参考提交的本机单调时间。 */
    bool reference_seen_ = false;                  /* 当前处理周期是否收到过参考。 */
    bool reference_reset_pending_ = false;         /* 参考溢出后由采集线程执行 APM 重置。 */

    /* 共享描述：格式在 init 后不变；aec.enabled 变更同时持有两把锁。 */
    AudioProcessingConfig config_ = {};            /* 严格校验后的配置，未做默认值填充。 */
    AudioProcessingStats stats_ = {};              /* capture 字段由处理锁保护，render 字段由参考锁保护。 */

    AudioProcessor(const AudioProcessor &) = delete;
    AudioProcessor &operator=(const AudioProcessor &) = delete;
};
} // namespace rkmedia
#endif
