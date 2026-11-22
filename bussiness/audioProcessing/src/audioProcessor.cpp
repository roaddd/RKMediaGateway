/**
 * @file audioProcessor.cpp
 * @brief 公共 PCM 的 AEC 处理实现，设备采集和协议路由不属于本模块职责。
 */
#include "audioProcessor.h"
#include "logger.h"
#include <chrono>
#include <cstring>

namespace {
/** @brief 返回本机单调时间，仅用于缓存有效性与耗时，不能与 RTP PTS 相减。 */
uint64_t processing_now_us()
{/*  */
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

}

namespace rkmedia {

/** @description: 检查所有显式配置，非法值只报错，不修改调用方数据。 */
MediaResult AudioProcessor::validateConfig(const AudioProcessingConfig *config)
{
    int block_samples = 0;
    if (!config) {
        LOG_ERROR("audio processing config is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (config->pcm.sample_rate != 8000 && config->pcm.sample_rate != 16000 &&
        config->pcm.sample_rate != 32000 && config->pcm.sample_rate != 48000) {
        LOG_ERROR("audio processing invalid sample rate=%d", config->pcm.sample_rate);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    block_samples = config->pcm.sample_rate / 100;
    if ((config->pcm.capture_channels != 1 && config->pcm.capture_channels != 2) ||
        (config->pcm.render_channels != 1 && config->pcm.render_channels != 2)) {
        LOG_ERROR("audio processing invalid channels capture=%d render=%d", config->pcm.capture_channels, config->pcm.render_channels);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if (config->pcm.max_samples_per_channel < block_samples ||
        config->pcm.max_samples_per_channel > block_samples * 12 ||
        config->pcm.max_samples_per_channel % block_samples != 0) {
        LOG_ERROR("audio processing invalid max samples=%d block=%d", config->pcm.max_samples_per_channel, block_samples);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    if ((config->aec.enabled != 0 && config->aec.enabled != 1) ||
        config->aec.reference_timeout_ms < 20 || config->aec.reference_timeout_ms > 5000) {
        LOG_ERROR("audio processing invalid AEC config enabled=%d timeout=%d", config->aec.enabled,
                  config->aec.reference_timeout_ms);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return AecDiagnostics::validate(*config);
}

/** @description: 按输入方向检查 PCM 布局、最大长度及 10 ms 整数倍要求。 */
MediaResult AudioProcessor::validateFrame(const AudioProcessingPcmInput *input, int expected_channels) const
{
    int block_samples = config_.pcm.sample_rate / 100;
    if (!input || !input->data || input->sample_rate != config_.pcm.sample_rate ||
        input->channels != expected_channels || input->samples_per_channel <= 0 ||
        input->samples_per_channel > config_.pcm.max_samples_per_channel ||
        input->samples_per_channel % block_samples != 0) {
        LOG_ERROR("audio processing invalid PCM input=%p rate=%d channels=%d samples=%d expected_channels=%d",
                  static_cast<const void *>(input), input ? input->sample_rate : 0,
                  input ? input->channels : 0, input ? input->samples_per_channel : 0, expected_channels);
        return MEDIA_ERR_INVALID_PARAM;
    }
    return MEDIA_OK;
}

/** @description: 创建 AEC3 并固定两路 S16 格式，第三方错误在此转换为 MediaResult。 */
MediaResult AudioProcessor::initializeBackend()
{
    webrtc::AudioProcessing::Config settings = {};
    webrtc::ProcessingConfig streams = {};
    webrtc::AudioProcessingBuilder builder = {};
    MediaResult diagnostic_result = MEDIA_OK;
    int result = 0;

    /* 预先创建 AEC3，关闭时由模块直接直通，避免把“未写 dest”误认为有效结果。 */
    settings.echo_canceller.enabled = true;
    settings.echo_canceller.mobile_mode = false;
    settings.echo_canceller.export_linear_aec_output = config_.diagnostics_enabled != 0;
    settings.noise_suppression.enabled = false;
    settings.gain_controller1.enabled = false;
    settings.gain_controller2.enabled = false;
    settings.pipeline.multi_channel_capture = config_.pcm.capture_channels > 1;
    settings.pipeline.multi_channel_render = config_.pcm.render_channels > 1;
    if (config_.diagnostics_enabled) {
        diagnostic_result = diagnostics_.attachResidualEchoDetector(builder);
        if (diagnostic_result != MEDIA_OK) return diagnostic_result;
    }
    processor_ = builder.SetConfig(settings).Create();
    if (!processor_) {
        LOG_ERROR("audio processing APM create returned NULL");
        return MEDIA_ERR_NO_MEMORY;
    }
    streams.input_stream() = webrtc::StreamConfig(config_.pcm.sample_rate, config_.pcm.capture_channels);
    streams.output_stream() = streams.input_stream();
    streams.reverse_input_stream() = webrtc::StreamConfig(config_.pcm.sample_rate, config_.pcm.render_channels);
    streams.reverse_output_stream() = streams.reverse_input_stream();
    result = processor_->Initialize(streams);
    if (result != webrtc::AudioProcessing::kNoError) {
        LOG_ERROR("audio processing APM initialize failed: result=%d", result);
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

/** @description: 校验并初始化算法；不分配等待采集的参考队列。 */
MediaResult AudioProcessor::init(const AudioProcessingConfig *config)
{
    MediaResult result = validateConfig(config);
    if (result != MEDIA_OK) return result;
    config_ = *config;
    result = initializeBackend();
    if (result != MEDIA_OK) return result;
    initialized_ = true;
    return MEDIA_OK;
}

/** @description: 在短状态锁中填写成功结果和累计耗时；保持输入 PTS。 */
MediaResult AudioProcessor::finishCapture(const AudioProcessingCaptureInput &input, AudioProcessingPcmOutput *output,
                                         AudioProcessingMode mode, uint64_t started_us)
{
    uint64_t elapsed_us = processing_now_us() - started_us;
    std::lock_guard<std::mutex> state(state_mutex_);
    output->samples_per_channel = input.pcm.samples_per_channel;
    output->sample_rate = input.pcm.sample_rate;
    output->channels = input.pcm.channels;
    output->pts_us = input.pcm.pts_us;
    output->mode = mode;
    ++stats_.capture_frames;
    stats_.capture_samples_per_channel += static_cast<uint64_t>(input.pcm.samples_per_channel);
    if (mode == AUDIO_PROCESSING_MODE_AEC) ++stats_.aec_frames;
    else if (mode == AUDIO_PROCESSING_MODE_BYPASS_DISABLED) ++stats_.bypass_disabled_frames;
    else ++stats_.bypass_no_reference_frames;
    stats_.capture_process_total_us += elapsed_us;
    if (elapsed_us > stats_.capture_process_max_us) stats_.capture_process_max_us = elapsed_us;
    return MEDIA_OK;
}

/**
 * @description: 验证采集输入并逐10ms调用 APM；参考由播放方向独立输入。
 * @param input 完整采集 PCM，不接受外部延迟；output 为调用方自有缓冲。
 * @return MEDIA_OK 输出有效；其他结果均使输出 mode 保持 INVALID。
 */
MediaResult AudioProcessor::processCapture(const AudioProcessingCaptureInput *input, AudioProcessingPcmOutput *output,
                                          AudioProcessingDiagnostics *diagnostics)
{
    uint64_t started_us = processing_now_us();
    std::lock_guard<std::mutex> direction(capture_mutex_);
    std::shared_lock<std::shared_mutex> lifecycle(lifecycle_mutex_);
    MediaResult result = MEDIA_OK;
    bool available = false;
    uint64_t now_us = 0;
    size_t total = 0;
    size_t offset = 0;
    size_t step = 0;
    int error = 0;
    webrtc::StreamConfig format(config_.pcm.sample_rate, config_.pcm.capture_channels);

    if (diagnostics) *diagnostics = {};
    if (output) {
        output->mode = AUDIO_PROCESSING_MODE_INVALID;
        output->samples_per_channel = 0;
        output->sample_rate = 0;
        output->channels = 0;
        output->pts_us = 0;
    }
    if (!initialized_) {
        LOG_ERROR("audio processing capture before initialization");
        return MEDIA_ERR_NOT_READY;
    }
    if (!input || !output || !output->data) {
        LOG_ERROR("audio processing capture invalid input/output");
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (diagnostics && !config_.diagnostics_enabled) {
        LOG_ERROR("audio processing diagnostic capture was not enabled in config");
        return MEDIA_ERR_INVALID_CONFIG;
    }
    result = validateFrame(&input->pcm, config_.pcm.capture_channels);
    if (result != MEDIA_OK) return result;
    total = static_cast<size_t>(input->pcm.samples_per_channel) * input->pcm.channels;
    if (output->capacity_samples < total) {
        LOG_ERROR("audio processing output capacity=%zu required=%zu", output->capacity_samples, total);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (diagnostics) diagnostics->block_count = input->pcm.samples_per_channel / (config_.pcm.sample_rate / 100);
    std::memmove(output->data, input->pcm.data, total * sizeof(int16_t));
    if (!config_.aec.enabled)
        return finishCapture(*input, output, AUDIO_PROCESSING_MODE_BYPASS_DISABLED, started_us);
    {
        std::lock_guard<std::mutex> state(state_mutex_);
        now_us = processing_now_us();
        /* 没有新块不立即失效；保留APM历史消除排队播放和声学尾声。 */
        if (reference_seen_ && !render_active_ && now_us - last_render_submit_us_ >
                static_cast<uint64_t>(config_.aec.reference_timeout_ms) * 1000) {
            clearReferenceLocked();
            reset_pending_ = true;
            ++stats_.reference_timeout_events;
        }
        available = reference_seen_ && !reset_pending_;
    }
    if (!available)
        return finishCapture(*input, output, AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE, started_us);

    /* 未调用 set_stream_delay_ms；默认 AEC3 内部估计，不用0冒充未知延迟。 */
    step = static_cast<size_t>(config_.pcm.sample_rate / 100) * input->pcm.channels;
    for (offset = 0; offset < total; offset += step) {
        error = processor_->ProcessStream(output->data + offset, format, format, output->data + offset);
        if (error != webrtc::AudioProcessing::kNoError) return backendFailure("capture", error);
        /*
         * APM接口只提供最近一次ProcessStream产生的10ms线性输出。
         * 每处理完一块立即复制到diagnostics.blocks，保存本次输入的全部中间结果；
         * 若等整个循环结束后才读取，将无法补取之前各块的输出。
         */
        if (diagnostics) diagnostics_.copyLinearBlock(*processor_, offset / step, *diagnostics);
    }
    if (diagnostics) diagnostics_.sampleMetrics(*processor_, *diagnostics);
    return finishCapture(*input, output, AUDIO_PROCESSING_MODE_AEC, started_us);
}


/**
 * @description: 播放方向及时、同步分析参考；不在内部等待下一次 MIC 输入。
 * @param input 最终成功交付播放的完整 PCM；借用仅持续到本函数返回。
 * @return MEDIA_OK 已处理或明确忽略；错误标记待复位，不继续沿用不可信参考。
 */
MediaResult AudioProcessor::submitRender(const AudioProcessingPcmInput *input)
{
    std::lock_guard<std::mutex> direction(render_mutex_);
    std::shared_lock<std::shared_mutex> lifecycle(lifecycle_mutex_);
    std::unique_lock<std::shared_mutex> control(lifecycle_mutex_, std::defer_lock);
    MediaResult result = MEDIA_OK;
    bool pending = false;
    size_t total = 0;
    size_t step = 0;
    size_t offset = 0;
    int error = 0;
    webrtc::StreamConfig format(config_.pcm.sample_rate, config_.pcm.render_channels);

    if (!initialized_) {
        LOG_ERROR("audio processing reference before initialization");
        return MEDIA_ERR_NOT_READY;
    }
    result = validateFrame(input, config_.pcm.render_channels);
    if (result != MEDIA_OK) return result;
    {
        std::lock_guard<std::mutex> state(state_mutex_);
        ++stats_.render_frames;
        pending = reset_pending_;
    }
    if (!config_.aec.enabled) return MEDIA_OK;
    if (pending) {
        /* 共享门禁不能升级；先释放，再排他等待另一个方向退出，避免自锁。 */
        lifecycle.unlock();
        control.lock();
        result = resetBackend();
        control.unlock();
        lifecycle.lock();
        if (result != MEDIA_OK) return result;
        /* 控制线程可能在门禁切换期间关闭AEC。 */
        if (!config_.aec.enabled) return MEDIA_OK;
    }
    {
        std::lock_guard<std::mutex> state(state_mutex_);
        render_active_ = true;
    }
    total = static_cast<size_t>(input->samples_per_channel) * input->channels;
    step = static_cast<size_t>(config_.pcm.sample_rate / 100) * input->channels;
    for (offset = 0; offset < total; offset += step) {
        /* APM 的 reverse 接口可写输出；只在固定副本上执行，不能修改实际播放内容。 */
        std::memcpy(render_scratch_.data(), input->data + offset, step * sizeof(int16_t));
        error = processor_->ProcessReverseStream(render_scratch_.data(), format, format, render_scratch_.data());
        if (error != webrtc::AudioProcessing::kNoError) return backendFailure("render", error);
        {
            std::lock_guard<std::mutex> state(state_mutex_);
            ++stats_.render_blocks_processed;
        }
    }
    {
        std::lock_guard<std::mutex> state(state_mutex_);
        last_render_submit_us_ = processing_now_us();
        reference_seen_ = !reset_pending_;
        render_active_ = false;
    }
    return MEDIA_OK;
}

/** @description: 状态锁下失效参考；只复位标记，不并发操作APM历史。 */
void AudioProcessor::clearReferenceLocked()
{
    reference_seen_ = false;
    last_render_submit_us_ = 0;
}

/** @description: 算法调用失败时记录错误；后续参考恢复前必须排他重置。 */
MediaResult AudioProcessor::backendFailure(const char *operation, int error)
{
    std::lock_guard<std::mutex> state(state_mutex_);
    ++stats_.processing_errors;
    clearReferenceLocked();
    render_active_ = false;
    reset_pending_ = true;
    LOG_ERROR("audio processing APM %s failed: result=%d", operation, error);
    return MEDIA_ERR;
}

/** @description: 调用方持排他生命周期门禁，确保两方向都不在算法调用中。 */
MediaResult AudioProcessor::resetBackend()
{
    int error = processor_->Initialize();
    std::lock_guard<std::mutex> state(state_mutex_);
    diagnostics_.reset();
    clearReferenceLocked();
    reset_pending_ = false;
    render_active_ = false;
    if (error != webrtc::AudioProcessing::kNoError) {
        initialized_ = false;
        ++stats_.processing_errors;
        LOG_ERROR("audio processing APM reset failed: result=%d", error);
        return MEDIA_ERR;
    }
    ++stats_.resets;
    return MEDIA_OK;
}

/** @description: 开关改变时等待两方向处理完成，然后清除旧周期历史。 */
MediaResult AudioProcessor::setAecEnabled(int enabled)
{
    std::unique_lock<std::shared_mutex> lifecycle(lifecycle_mutex_);
    if (enabled != 0 && enabled != 1) {
        LOG_ERROR("audio processing invalid enabled=%d", enabled);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (!initialized_) {
        LOG_ERROR("audio processing switch before initialization");
        return MEDIA_ERR_NOT_READY;
    }
    if (config_.aec.enabled == enabled) return MEDIA_OK;
    config_.aec.enabled = enabled;
    return resetBackend();
}

/** @description: 设备不连续事件由上层显式通知，排他重置但保留累计计数。 */
MediaResult AudioProcessor::reset()
{
    std::unique_lock<std::shared_mutex> lifecycle(lifecycle_mutex_);
    if (!initialized_) {
        LOG_ERROR("audio processing reset before initialization");
        return MEDIA_ERR_NOT_READY;
    }
    return resetBackend();
}

/** @description: 返回配置副本，不向调用方暴露内部可变对象。 */
MediaResult AudioProcessor::getConfig(AudioProcessingConfig *config) const
{
    std::shared_lock<std::shared_mutex> lifecycle(lifecycle_mutex_);
    if (!config) {
        LOG_ERROR("audio processing get config: output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *config = config_;
    return MEDIA_OK;
}

/** @description: 短状态锁下返回一致统计，不阻塞方向锁或操作APM。 */
MediaResult AudioProcessor::getStats(AudioProcessingStats *stats) const
{
    std::lock_guard<std::mutex> state(state_mutex_);
    if (!stats) {
        LOG_ERROR("audio processing get stats: output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *stats = stats_;
    return MEDIA_OK;
}
} // namespace rkmedia
