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
{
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
        config->aec.render_queue_capacity_blocks < config->pcm.max_samples_per_channel / block_samples ||
        config->aec.render_queue_capacity_blocks > 100 ||
        config->aec.reference_timeout_ms < 20 || config->aec.reference_timeout_ms > 5000) {
        LOG_ERROR("audio processing invalid AEC config enabled=%d capacity=%d timeout=%d", config->aec.enabled,
                  config->aec.render_queue_capacity_blocks, config->aec.reference_timeout_ms);
        return MEDIA_ERR_INVALID_CONFIG;
    }
    return MEDIA_OK;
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
    int result = 0;

    /* 预先创建 AEC3，关闭时由模块直接直通，避免把“未写 dest”误认为有效结果。 */
    settings.echo_canceller.enabled = true;
    settings.echo_canceller.mobile_mode = false;
    settings.noise_suppression.enabled = false;
    settings.gain_controller1.enabled = false;
    settings.gain_controller2.enabled = false;
    settings.pipeline.multi_channel_capture = config_.pcm.capture_channels > 1;
    settings.pipeline.multi_channel_render = config_.pcm.render_channels > 1;
    processor_ = webrtc::AudioProcessingBuilder().SetConfig(settings).Create();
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

/** @description: 校验、预分配参考存储并初始化算法；成功前不允许对外发布实例。 */
MediaResult AudioProcessor::init(const AudioProcessingConfig *config)
{
    MediaResult result = validateConfig(config);
    if (result != MEDIA_OK)
        return result;
    config_ = *config;
    render_queue_.resize(static_cast<size_t>(config_.aec.render_queue_capacity_blocks));
    render_batch_.resize(render_queue_.size());
    result = initializeBackend();
    if (result != MEDIA_OK)
        return result;
    initialized_ = true;
    return MEDIA_OK;
}

/** @description: 为成功输出统一写回元数据和累计耗时，避免直通与 AEC 的统计口径不同。 */
MediaResult AudioProcessor::finishCapture(const AudioProcessingCaptureInput &input, AudioProcessingPcmOutput *output,
                                         AudioProcessingMode mode, uint64_t started_us)
{
    uint64_t elapsed_us = processing_now_us() - started_us;
    output->samples_per_channel = input.pcm.samples_per_channel;
    output->sample_rate = input.pcm.sample_rate;
    output->channels = input.pcm.channels;
    output->pts_us = input.pcm.pts_us;
    output->mode = mode;
    ++stats_.capture_frames;
    stats_.capture_samples_per_channel += static_cast<uint64_t>(input.pcm.samples_per_channel);
    if (mode == AUDIO_PROCESSING_MODE_AEC)
        ++stats_.aec_frames;
    else if (mode == AUDIO_PROCESSING_MODE_BYPASS_DISABLED)
        ++stats_.bypass_disabled_frames;
    else
        ++stats_.bypass_no_reference_frames;
    stats_.capture_process_total_us += elapsed_us;
    if (elapsed_us > stats_.capture_process_max_us)
        stats_.capture_process_max_us = elapsed_us;
    return MEDIA_OK;
}

/**
 * @description: 串行验证采集请求、准备确定有效的输出，再根据开关及参考状态决定直通或 AEC。
 * @param input 只读采集视图及本地路径延迟，不能跨流乱序提交。
 * @param output 调用方缓冲；允许原地处理，失败时 mode 保持 INVALID。
 * @return MEDIA_OK 输出有效；其他 MediaResult 表示参数、状态或底层算法错误。
 */
MediaResult AudioProcessor::processCapture(const AudioProcessingCaptureInput *input, AudioProcessingPcmOutput *output)
{
    uint64_t started_us = processing_now_us();
    std::lock_guard<std::mutex> processing_lock(processing_mutex_);
    MediaResult result = MEDIA_ERR;
    size_t total_samples = 0;
    size_t render_blocks = 0;
    bool reference_available = false;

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
    if (!input || !output || !output->data || input->path_delay_ms < 0 || input->path_delay_ms > 500) {
        LOG_ERROR("audio processing capture invalid input/output or path delay");
        return MEDIA_ERR_INVALID_PARAM;
    }
    result = validateFrame(&input->pcm, config_.pcm.capture_channels);
    if (result != MEDIA_OK)
        return result;
    total_samples = static_cast<size_t>(input->pcm.samples_per_channel) * static_cast<size_t>(input->pcm.channels);
    if (output->capacity_samples < total_samples) {
        LOG_ERROR("audio processing output capacity=%zu required=%zu", output->capacity_samples, total_samples);
        return MEDIA_ERR_INVALID_PARAM;
    }
    /* 先复制完整输入，使独立输出或原地调用都拥有确定的 PCM。 */
    std::memmove(output->data, input->pcm.data, total_samples * sizeof(int16_t));
    if (!config_.aec.enabled)
        return finishCapture(*input, output, AUDIO_PROCESSING_MODE_BYPASS_DISABLED, started_us);
    /* 参考锁只用于快照，不让播放提交线程等待 AEC 的计算耗时。 */
    result = prepareReference(&render_blocks, &reference_available);
    if (result != MEDIA_OK)
        return result;
    if (!reference_available)
        return finishCapture(*input, output, AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE, started_us);
    result = processBlocks(render_blocks, *input, output->data);
    if (result != MEDIA_OK)
        return result;
    return finishCapture(*input, output, AUDIO_PROCESSING_MODE_AEC, started_us);
}

/**
 * @description: 校验并复制播放参考；队列满时丢弃最旧块，避免参考延迟无限累积。
 * @param input 借用当前调用期间的实际播放 PCM，返回后原缓冲即可复用。
 * @return MEDIA_OK 已入队或关闭时已忽略；其他值为格式错误。
 */
MediaResult AudioProcessor::submitRender(const AudioProcessingPcmInput *input)
{
    std::lock_guard<std::mutex> render_lock(render_mutex_);
    MediaResult result = validateFrame(input, config_.pcm.render_channels);
    size_t blocks = 0;
    size_t block_samples = 0;
    size_t index = 0;
    size_t tail = 0;
    size_t discarded = 0;

    if (result != MEDIA_OK)
        return result;
    ++stats_.render_frames;
    if (!config_.aec.enabled)
        return MEDIA_OK;
    block_samples = static_cast<size_t>(config_.pcm.sample_rate / 100) * input->channels;
    blocks = static_cast<size_t>(input->samples_per_channel / (config_.pcm.sample_rate / 100));

    /* 一次最大输入不会大于队列容量，必要时先腾出空间，保留最新一段真实参考。 */
    if (render_count_ + blocks > render_queue_.size()) {
        discarded = render_count_ + blocks - render_queue_.size();
        render_head_ = (render_head_ + discarded) % render_queue_.size();
        render_count_ -= discarded;
        stats_.render_blocks_dropped += discarded;
        ++stats_.render_overflow_events;
        reference_reset_pending_ = true;
        if (stats_.render_overflow_events == 1 || stats_.render_overflow_events % 100 == 0)
            LOG_WARN("audio processing reference overflow: events=%llu dropped_blocks=%llu",
                     static_cast<unsigned long long>(stats_.render_overflow_events),
                     static_cast<unsigned long long>(stats_.render_blocks_dropped));
    }
    for (index = 0; index < blocks; ++index) {
        tail = (render_head_ + render_count_) % render_queue_.size();
        std::memcpy(render_queue_[tail].samples.data(), input->data + index * block_samples,
                    block_samples * sizeof(int16_t));
        ++render_count_;
    }
    stats_.render_blocks_queued += blocks;
    last_render_submit_us_ = processing_now_us();
    reference_seen_ = true;
    return MEDIA_OK;
}

/** @description: 在处理锁保护下重置 APM；失败后停止继续使用不确定的算法状态。 */
MediaResult AudioProcessor::resetBackend()
{
    int result = processor_->Initialize();
    if (result != webrtc::AudioProcessing::kNoError) {
        ++stats_.processing_errors;
        initialized_ = false;
        LOG_ERROR("audio processing APM reset failed: result=%d", result);
        return MEDIA_ERR;
    }
    ++stats_.resets;
    return MEDIA_OK;
}

/** @description: 清空参考队列及时间状态；调用方必须持有参考锁。 */
void AudioProcessor::clearReferenceLocked()
{
    stats_.render_blocks_dropped += render_count_;
    render_head_ = 0;
    render_count_ = 0;
    last_render_submit_us_ = 0;
    reference_seen_ = false;
    reference_reset_pending_ = false;
}

/** @description: 取走待消费参考，并将过期/溢出的不连续事件转为处理线程中的算法重置。 */
MediaResult AudioProcessor::prepareReference(size_t *block_count, bool *available)
{
    bool needs_reset = false;
    uint64_t now_us = 0;
    size_t index = 0;

    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        /* 取时必须在锁内，否则并发提交可能使 last_render_submit_us_ 晚于 now，导致无符号下溢。 */
        now_us = processing_now_us();
        needs_reset = reference_reset_pending_;
        if (reference_seen_ && now_us - last_render_submit_us_ >
                static_cast<uint64_t>(config_.aec.reference_timeout_ms) * 1000) {
            clearReferenceLocked();
            ++stats_.reference_timeout_events;
            needs_reset = true;
        }
        *available = reference_seen_;
        *block_count = render_count_;
        for (index = 0; index < render_count_; ++index)
            render_batch_[index] = render_queue_[(render_head_ + index) % render_queue_.size()];
        render_head_ = 0;
        render_count_ = 0;
        reference_reset_pending_ = false;
    }
    /* 没有新块不等于参考失效：APM 可以继续使用此前已分析且尚未超时的参考。 */
    if (needs_reset)
        return resetBackend();
    return MEDIA_OK;
}

/** @description: 记录算法错误并丢弃关联参考，禁止下一帧沿用可能已部分更新的处理历史。 */
MediaResult AudioProcessor::backendFailure(const char *operation, int error)
{
    std::lock_guard<std::mutex> render_lock(render_mutex_);
    ++stats_.processing_errors;
    clearReferenceLocked();
    reference_reset_pending_ = true;
    LOG_ERROR("audio processing APM %s failed: result=%d", operation, error);
    return MEDIA_ERR;
}

/** @description: 按固定 10 ms 粒度调用真实 APM，S16 输入输出使用同一缓冲以保证有效数据。 */
MediaResult AudioProcessor::processBlocks(size_t render_blocks, const AudioProcessingCaptureInput &input, int16_t *output)
{
    webrtc::StreamConfig render_format(config_.pcm.sample_rate, config_.pcm.render_channels);
    webrtc::StreamConfig capture_format(config_.pcm.sample_rate, config_.pcm.capture_channels);
    size_t index = 0;
    /* 本帧包含多少个 10 ms 块 */
    size_t capture_blocks = static_cast<size_t>(input.pcm.samples_per_channel / (config_.pcm.sample_rate / 100));
    /* 相邻块之间跨过的 int16_t 元素数 */
    size_t capture_step = static_cast<size_t>(config_.pcm.sample_rate / 100) * config_.pcm.capture_channels;
    int result = 0;
    int16_t *block = nullptr;

    /* 每个参考块只分析一次，不复制旧参考冒充新播放；两方向格式可有不同声道数。 */
    for (index = 0; index < render_blocks; ++index) {
        block = render_batch_[index].samples.data();
        result = processor_->ProcessReverseStream(block, render_format, render_format, block);
        if (result != webrtc::AudioProcessing::kNoError)
            return backendFailure("render", result);
        ++stats_.render_blocks_processed;
    }
    for (index = 0; index < capture_blocks; ++index) {
        result = processor_->set_stream_delay_ms(input.path_delay_ms);
        if (result != webrtc::AudioProcessing::kNoError)
            return backendFailure("set delay", result);
        block = output + index * capture_step;
        result = processor_->ProcessStream(block, capture_format, capture_format, block);
        if (result != webrtc::AudioProcessing::kNoError)
            return backendFailure("capture", result);
    }
    return MEDIA_OK;
}

/** @description: 串行切换开关，清空旧参考后重置；重复设置当前状态不产生重置。 */
MediaResult AudioProcessor::setAecEnabled(int enabled)
{
    std::lock_guard<std::mutex> processing_lock(processing_mutex_);
    MediaResult result = MEDIA_ERR;

    if (enabled != 0 && enabled != 1) {
        LOG_ERROR("audio processing invalid enabled=%d", enabled);
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (!initialized_) {
        LOG_ERROR("audio processing switch before initialization");
        return MEDIA_ERR_NOT_READY;
    }
    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        if (config_.aec.enabled == enabled)
            return MEDIA_OK;
        clearReferenceLocked();
        config_.aec.enabled = enabled;
    }
    result = resetBackend();
    return result;
}

/** @description: 清空两方向的关联历史，不清除累计统计；用于外部播放/采集不连续事件。 */
MediaResult AudioProcessor::reset()
{
    std::lock_guard<std::mutex> processing_lock(processing_mutex_);
    if (!initialized_) {
        LOG_ERROR("audio processing reset before initialization");
        return MEDIA_ERR_NOT_READY;
    }
    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        clearReferenceLocked();
    }
    return resetBackend();
}
/** @description: 获取完整配置的锁保护快照，便于调用方确认当前开关而非读取内部状态。 */
MediaResult AudioProcessor::getConfig(AudioProcessingConfig *config) const
{
    std::lock_guard<std::mutex> processing_lock(processing_mutex_);
    if (!config) {
        LOG_ERROR("audio processing get config: output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *config = config_;
    return MEDIA_OK;
}
/** @description: 按固定锁顺序汇总两个方向，队列深度取查询瞬间值，其余统计累计不清零。 */
MediaResult AudioProcessor::getStats(AudioProcessingStats *stats) const
{
    std::lock_guard<std::mutex> processing_lock(processing_mutex_);
    std::lock_guard<std::mutex> render_lock(render_mutex_);
    if (!stats) {
        LOG_ERROR("audio processing get stats: output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *stats = stats_;
    stats->render_queued_blocks = render_count_;
    return MEDIA_OK;
}
} // namespace rkmedia
