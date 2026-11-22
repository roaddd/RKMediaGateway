/**
 * @file audioProcessor.h
 * @brief APM 私有实现：录放独立输入，生命周期门禁协调重置及开关操作。
 */
#ifndef RKMEDIA_AUDIO_PROCESSOR_INTERNAL_H
#define RKMEDIA_AUDIO_PROCESSOR_INTERNAL_H
#include "audioProcessing.h"
#include "debug/aecDiagnostics.h"
#include <api/audio/audio_processing.h>
#include <array>
#include <mutex>
#include <shared_mutex>

namespace rkmedia {
/** @brief 每实例对应一个声学链路，不访问声卡、协议或编码器。 */
class AudioProcessor {
public:
    AudioProcessor() = default;
    /** @brief 严格校验并创建 AEC3；发布句柄前调用。 */
    MediaResult init(const AudioProcessingConfig *config);
    /** @brief 同步分析参考，不等采集到来；返回后不再借用输入。 */
    MediaResult submitRender(const AudioProcessingPcmInput *input);
    /** @brief 内部估计延迟并处理采集，输出归调用方所有。 */
    MediaResult processCapture(const AudioProcessingCaptureInput *input, AudioProcessingPcmOutput *output,
                               AudioProcessingDiagnostics *diagnostics = nullptr);
    /** @brief 等待两方向调用结束后，排他切换开关并复位。 */
    MediaResult setAecEnabled(int enabled);
    /** @brief 排他清除历史，累计统计保留。 */
    MediaResult reset();
    /** @brief 获取门禁保护下的配置副本。 */
    MediaResult getConfig(AudioProcessingConfig *config) const;
    /** @brief 获取短状态锁保护下的统计副本。 */
    MediaResult getStats(AudioProcessingStats *stats) const;
private:
    /** @brief 校验显式参数，不纠正或填充默认值。 */
    static MediaResult validateConfig(const AudioProcessingConfig *config);
    /** @brief 校验方向格式、时长与缓冲上限。 */
    MediaResult validateFrame(const AudioProcessingPcmInput *input, int channels) const;
    /** @brief 初始化原生 AEC3；关闭 NS/AGC，不提供外部延迟。 */
    MediaResult initializeBackend();
    /** @brief 必须持排他门禁；重置算法并累计统计。 */
    MediaResult resetBackend();
    /** @brief 必须持状态锁；失效参考时间状态。 */
    void clearReferenceLocked();
    /** @brief 标记算法错误和待重置状态，不在共享门禁中重置算法。 */
    MediaResult backendFailure(const char *operation, int error);
    /** @brief 填写成功输出与耗时统计，不修改 PTS。 */
    MediaResult finishCapture(const AudioProcessingCaptureInput &input, AudioProcessingPcmOutput *output,
                              AudioProcessingMode mode, uint64_t started_us);

    /* 方向锁在门禁之前获取；同向顺序由调用方保证，两方向使用 APM 原生并发约定。 */
    std::mutex render_mutex_{};          /* 串行参考输入，保护预分配副本。 */
    std::mutex capture_mutex_{};         /* 串行采集及其 stream 操作。 */
    mutable std::shared_mutex lifecycle_mutex_{}; /* 数据共享，控制排他；不用于锁住 ALSA IO。 */
    rtc::scoped_refptr<webrtc::AudioProcessing> processor_ = nullptr; /* 生命周期由门禁保护。 */
    AudioProcessingConfig config_ = {};  /* enabled 仅由排他控制修改，其余配置初始化后不变。 */
    bool initialized_ = false;           /* 在排他门禁内修改，共享门禁内读取。 */
    std::array<int16_t, 960> render_scratch_{}; /* 48k 双声道单个10ms副本，防止APM修改播放数据。 */
    AecDiagnostics diagnostics_{};      /* APM诊断细节；调用沿用采集锁/门禁，不拥有设备或文件。 */

    /* 状态锁最后获取；不持它等待门禁或执行算法。 */
    mutable std::mutex state_mutex_{};   /* 保护下列参考有效性与全部统计。 */
    uint64_t last_render_submit_us_ = 0; /* 最近成功参考完成时刻，不冒充 DAC 时间。 */
    bool reference_seen_ = false;        /* 当前周期是否收到成功参考。 */
    bool render_active_ = false;         /* 参考调用进行中不按旧时间判超时。 */
    bool reset_pending_ = false;         /* 错误/超时后，下次参考前排他复位。 */
    AudioProcessingStats stats_ = {};    /* 累计值不因控制操作清零。 */
    AudioProcessor(const AudioProcessor &) = delete;
    AudioProcessor &operator=(const AudioProcessor &) = delete;
};
}
#endif
