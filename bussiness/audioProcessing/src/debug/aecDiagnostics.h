/** @file aecDiagnostics.h
 * @brief APM内部诊断：能力校验、逐块线性输出及低频指标；不访问ALSA、队列或文件。
 */
#ifndef RKMGW_AEC_DIAGNOSTICS_H
#define RKMGW_AEC_DIAGNOSTICS_H
#include "audioProcessing.h"
namespace webrtc { class AudioProcessing; class AudioProcessingBuilder; }
namespace rkmedia {
/** @brief 借用当前算法实例，不拥有APM、不创建线程；锁与生命周期由AudioProcessor管理。 */
class AecDiagnostics {
public:
    /**
     * @description: 校验诊断配置及实际运行库能力，不创建或修改算法。
     * @param config 已完成基础PCM参数校验的非空配置。
     * @return MEDIA_OK 可用/未启用；否则打印错误并返回配置或不支持错误。
     */
    static MediaResult validate(const AudioProcessingConfig &config);
    /**
     * @description: 在创建APM前显式安装SDK内置ResidualEchoDetector，只分析不修改音频。
     * @param builder 当前初始化使用的builder；检测器所有权随后由APM接管，不创建额外线程。
     * @return MEDIA_OK安装成功；运行库缺少创建能力或安装失败时打印错误，不伪造分数。
     * @note 仅diagnostics_enabled时调用，不把第三方私有检测器头文件带入项目。
     */
    MediaResult attachResidualEchoDetector(webrtc::AudioProcessingBuilder &builder) const;
    /**
     * @description: 在当前10ms采集处理之后立即复制线性中间输出。
     * @param processor 当前实例，调用方持采集锁和生命周期共享门禁。
     * @param index 已校验的块编号，范围0到11。
     * @param diagnostics 调用方自有诊断存储；底层无输出时将块标为无效，不补音频。
     */
    void copyLinearBlock(webrtc::AudioProcessing &processor, size_t index,
                         AudioProcessingDiagnostics &diagnostics) const;
    /**
     * @description: 采集方向约每秒查询一次APM指标，并返回缓存快照，不执行IO。
     * @param processor 当前实例；调用方持采集锁及共享门禁，且确实执行了AEC。
     * @param diagnostics 接收可选指标；各valid标志独立，sampled_us不代表ADC/DAC时刻。
     */
    void sampleMetrics(webrtc::AudioProcessing &processor, AudioProcessingDiagnostics &diagnostics);
    /** @brief 在排他生命周期门禁内清除旧周期快照，不重置或调用APM。 */
    void reset();
private:
    /* 采集锁保护查询和复制；控制方向仅在排他门禁下清理，没有额外嵌套锁。 */
    AudioProcessingMetrics metrics_ = {}; /* 最近实际查询结果，不负责判断算法是否已经收敛。 */
};
}
#endif
