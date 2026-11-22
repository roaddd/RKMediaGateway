/** @file aecDiagnostics.cpp
 * @brief 封装APM诊断细节，不把设备监控、文件格式或抑制策略放入算法主流程。
 */
#include "aecDiagnostics.h"
#include "logger.h"
#include <api/audio/audio_processing.h>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
namespace {
/** @brief 同一steady_clock时间域，仅用于查询节流，不冒充硬件采样时刻。 */
uint64_t nowUs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
/** @brief 缺失及非有限指标保留无效状态，不以0替代未知。 */
template <typename Value>
AudioProcessingMetric copyMetric(const std::optional<Value> &value)
{
    AudioProcessingMetric copied = {};
    if (value && std::isfinite(static_cast<double>(*value))) {
        copied.valid = 1;
        copied.value = static_cast<double>(*value);
    }
    return copied;
}
}
namespace rkmedia {
MediaResult AecDiagnostics::validate(const AudioProcessingConfig &config)
{
    using LinearExportVersion = int (*)();
    LinearExportVersion version = nullptr;
    if ((config.diagnostics_enabled != 0 && config.diagnostics_enabled != 1) ||
        (config.diagnostics_enabled && config.pcm.capture_channels != 1)) {
        LOG_ERROR("audio processing diagnostics requires enabled=0/1 and mono MIC");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (!config.diagnostics_enabled) return MEDIA_OK;
#if !RKMGW_APM_LINEAR_EXPORT_SAFE
    LOG_ERROR("audio processing diagnostics requires diagnostic-capable APM SDK and matching linear_export.sha256");
    return MEDIA_ERR_UNSUPPORTED;
#endif
    /* 编译时标记不能保证LD_LIBRARY_PATH选择了同一运行库，启用前还须验证实际库。 */
    version = reinterpret_cast<LinearExportVersion>(dlsym(RTLD_DEFAULT, "rkmgw_apm_linear_export_version"));
    if (!version || version() != 1) {
        LOG_ERROR("audio processing diagnostics: loaded APM runtime lacks linear export fix");
        return MEDIA_ERR_UNSUPPORTED;
    }
    return MEDIA_OK;
}
MediaResult AecDiagnostics::attachResidualEchoDetector(webrtc::AudioProcessingBuilder &builder) const
{
    using AttachDetector = int (*)(webrtc::AudioProcessingBuilder *);
    AttachDetector attach = reinterpret_cast<AttachDetector>(
        dlsym(RTLD_DEFAULT, "rkmgw_apm_attach_residual_echo_detector_v1"));
    int result = 0;
    if (!attach) {
        LOG_ERROR("audio processing diagnostics: loaded APM runtime lacks residual echo detector factory");
        return MEDIA_ERR_UNSUPPORTED;
    }
    /* 私有检测器由同一SDK创建/引用计数，避免借用私有头或跨库手动管理原始指针。 */
    result = attach(&builder);
    if (result != 0) {
        LOG_ERROR("audio processing diagnostics: attach residual echo detector failed result=%d", result);
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}
void AecDiagnostics::copyLinearBlock(webrtc::AudioProcessing &processor, size_t index,
                                   AudioProcessingDiagnostics &diagnostics) const
{
    std::array<float, 160> linear = {};
    diagnostics.blocks[index].valid = processor.GetLinearAecOutput(
        rtc::ArrayView<std::array<float, 160>>(&linear, 1)) ? 1 : 0;
    if (diagnostics.blocks[index].valid)
        std::memcpy(diagnostics.blocks[index].samples, linear.data(), sizeof(linear));
}
void AecDiagnostics::sampleMetrics(webrtc::AudioProcessing &processor, AudioProcessingDiagnostics &diagnostics)
{
    uint64_t now_us = nowUs();
    webrtc::AudioProcessingStats native = {};
    if (metrics_.sampled_us == 0 || now_us - metrics_.sampled_us >= 1000000) {
        native = processor.GetStatistics();
        metrics_ = {};
        metrics_.delay_ms = copyMetric(native.delay_ms);
        metrics_.erl = copyMetric(native.echo_return_loss);
        metrics_.erle = copyMetric(native.echo_return_loss_enhancement);
        metrics_.residual_echo = copyMetric(native.residual_echo_likelihood);
        metrics_.divergent = copyMetric(native.divergent_filter_fraction);
        metrics_.sampled_us = nowUs();
    }
    diagnostics.metrics = metrics_;
}
void AecDiagnostics::reset()
{
    metrics_ = {};
}
}
