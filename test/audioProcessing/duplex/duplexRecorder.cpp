/** @file duplexRecorder.cpp
 * @brief 录音证据归档；文件错误和队满使实验失败，不将不完整数据标为通过。
 */
#include "duplexRecorder.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <sys/stat.h>

namespace rkmedia_test {

/** @brief 即使外部初始化失败，也关闭已创建文件，不删除诊断证据。 */
DuplexRecorder::~DuplexRecorder()
{
    finish();
}

MediaResult DuplexRecorder::open(const DuplexOptions &options)
{
    std::string directory = options.output_dir;
    MediaResult diagnostic_result = MEDIA_OK;

    if (mkdir(directory.c_str(), 0700) != 0) {
        std::fprintf(stderr, "[ERROR] create new output directory failed: %s\n", std::strerror(errno));
        return MEDIA_ERR;
    }
    /* 新目录以外不创建文件；即使失败也保留部分结果，禁止重跑时覆盖。 */
    capture_file_ = std::fopen((directory + "/capture_raw.pcm").c_str(), "wbx");
    render_file_ = std::fopen((directory + "/render_reference.pcm").c_str(), "wbx");
    processed_file_ = std::fopen((directory + "/capture_aec.pcm").c_str(), "wbx");
    timeline_file_ = std::fopen((directory + "/timing.csv").c_str(), "wx");
    if (capture_file_ == NULL || render_file_ == NULL || processed_file_ == NULL || timeline_file_ == NULL) {
        std::fprintf(stderr, "[ERROR] open recording files failed: %s\n", std::strerror(errno));
        result_.store(MEDIA_ERR);
        return MEDIA_ERR;
    }
    if (std::fprintf(timeline_file_, "direction,first_sample_index,frames,channels,call_begin_us,call_end_us,"
        "capture_pts_us,capture_interval_us,xruns,query_begin_us,query_end_us,playback_state,delay_valid,"
        "delay_frames,delay_us,available_frames,buffer_frames,start_threshold_frames,accepted_total,"
        "ch0_peak,ch0_rms,ch0_near_rail,ch0_zero,ch1_peak,ch1_rms,ch1_near_rail,ch1_zero,"
        "apm_begin_us,apm_end_us,processing_mode\n") < 0) {
        std::fprintf(stderr, "[ERROR] write CSV header failed\n");
        result_.store(MEDIA_ERR);
        return MEDIA_ERR;
    }
    if (options.diagnostics) {
        diagnostic_result = diagnostics_.open(directory);
        if (diagnostic_result != MEDIA_OK) { result_.store(diagnostic_result); return diagnostic_result; }
        diagnostic_result = monitor_.open(directory);
        if (diagnostic_result != MEDIA_OK) { result_.store(diagnostic_result); return diagnostic_result; }
    }
    queue_.resize(256);
    writer_ = std::thread(&DuplexRecorder::workerMain, this);
    return MEDIA_OK;
}

MediaResult DuplexRecorder::submit(const DuplexRecord &record)
{
    size_t slot_index = 0;
    std::lock_guard<std::mutex> lock(queue_mutex_);

    if (result_.load() != MEDIA_OK) {
        std::fprintf(stderr, "[ERROR] recording writer has failed\n");
        return static_cast<MediaResult>(result_.load());
    }
    if (closing_ || queue_.empty() || (record.render && record.processed) || record.frames < 0 || record.channels < 1 || record.channels > 2 ||
        static_cast<size_t>(record.frames) * record.channels > record.samples.size()) {
        std::fprintf(stderr, "[ERROR] invalid recording or closed writer\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (count_ == queue_.size()) {
        ++rejected_records_;
        std::fprintf(stderr, "[ERROR] recording queue full; storage cannot keep up, baseline invalid\n");
        result_.store(MEDIA_ERR_FULL);
        return MEDIA_ERR_FULL;
    }
    slot_index = (head_ + count_) % queue_.size();
    queue_[slot_index] = record;
    ++count_;
    high_watermark_ = std::max(high_watermark_, static_cast<uint64_t>(count_));
    queue_[slot_index].queue_depth_on_submit = count_;
    queue_[slot_index].queue_high_watermark = high_watermark_;
    available_.notify_one();
    return MEDIA_OK;
}

void DuplexRecorder::workerMain()
{
    DuplexRecord record = {};
    MediaResult result = MEDIA_OK;
    std::unique_lock<std::mutex> lock(queue_mutex_, std::defer_lock);

    while (true) {
        lock.lock();
        available_.wait(lock, [this] { return count_ != 0 || closing_; });
        if (count_ == 0 && closing_) { lock.unlock(); break; }
        record = queue_[head_];
        head_ = (head_ + 1) % queue_.size();
        --count_;
        lock.unlock();
        /* 不持队列锁做慢 IO。第一次文件错误后仍消费队列，但不伪造剩余文件内容。 */
        if (result == MEDIA_OK) {
            result = writeRecord(record);
            if (result != MEDIA_OK) result_.store(result);
        }
    }
}

MediaResult DuplexRecorder::writeRecord(const DuplexRecord &record)
{
    FILE *pcm = record.processed ? processed_file_ : (record.render ? render_file_ : capture_file_);
    const rkmedia::AudioPlaybackTiming &timing = record.playback;
    uint64_t rail[2] = {};
    uint64_t zeros[2] = {};
    double squares[2] = {};
    double rms[2] = {};
    int peak[2] = {};
    int frame = 0;
    int channel = 0;
    int value = 0;
    size_t total = static_cast<size_t>(record.frames) * record.channels;
    int result = 0;

    if (std::fwrite(record.samples.data(), sizeof(int16_t), total, pcm) != total) {
        std::fprintf(stderr, "[ERROR] write raw PCM failed: %s\n", std::strerror(errno));
        return MEDIA_ERR;
    }
    for (; frame < record.frames; ++frame) {
        for (channel = 0; channel < record.channels; ++channel) {
            value = record.samples[static_cast<size_t>(frame) * record.channels + channel];
            peak[channel] = std::max(peak[channel], std::abs(value));
            squares[channel] += static_cast<double>(value) * value;
            if (std::abs(value) >= 32760) ++rail[channel];
            if (value == 0) ++zeros[channel];
        }
    }
    for (channel = 0; channel < record.channels; ++channel) {
        if (record.frames > 0) rms[channel] = std::sqrt(squares[channel] / record.frames);
    }
    result = std::fprintf(timeline_file_, "%s,%llu,%d,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%d,%d,"
        "%lld,%lld,%llu,%llu,%llu,%llu,%d,%.3f,%llu,%llu,%d,%.3f,%llu,%llu,%llu,%llu,%d\n",
        record.processed ? "processed" : (record.render ? "render" : "capture"), static_cast<unsigned long long>(record.first_sample_index),
        record.frames, record.channels, static_cast<unsigned long long>(record.call_begin_us),
        static_cast<unsigned long long>(record.call_end_us), static_cast<unsigned long long>(record.pts_us),
        static_cast<unsigned long long>(record.interval_us), static_cast<unsigned long long>(record.xruns),
        static_cast<unsigned long long>(timing.query_begin_us), static_cast<unsigned long long>(timing.query_end_us),
        static_cast<int>(timing.state), timing.delay_valid ? 1 : 0, static_cast<long long>(timing.delay_frames),
        static_cast<long long>(timing.delay_us), static_cast<unsigned long long>(timing.available_frames),
        static_cast<unsigned long long>(timing.buffer_frames), static_cast<unsigned long long>(timing.start_threshold_frames),
        static_cast<unsigned long long>(timing.written_frames), peak[0], rms[0],
        static_cast<unsigned long long>(rail[0]), static_cast<unsigned long long>(zeros[0]), peak[1], rms[1],
        static_cast<unsigned long long>(rail[1]), static_cast<unsigned long long>(zeros[1]),
        static_cast<unsigned long long>(record.apm_begin_us), static_cast<unsigned long long>(record.apm_end_us),
        record.processing_mode);
    if (result < 0) {
        std::fprintf(stderr, "[ERROR] write timing CSV failed\n");
        return MEDIA_ERR;
    }
    if (monitor_.write(record) != MEDIA_OK) return MEDIA_ERR;
    return diagnostics_.write(record);
}

MediaResult DuplexRecorder::finish()
{
    std::unique_lock<std::mutex> lock(queue_mutex_);
    FILE **files[4] = {&capture_file_, &render_file_, &timeline_file_, &processed_file_};
    size_t index = 0;
    MediaResult diagnostic_result = MEDIA_OK;

    closing_ = true;
    available_.notify_one();
    lock.unlock();
    if (writer_.joinable()) writer_.join();
    diagnostic_result = diagnostics_.close();
    if (diagnostic_result != MEDIA_OK) result_.store(diagnostic_result);
    diagnostic_result = monitor_.close();
    if (diagnostic_result != MEDIA_OK) result_.store(diagnostic_result);
    for (; index < 4; ++index) {
        if (*files[index] != NULL) {
            if (std::fclose(*files[index]) != 0) {
                std::fprintf(stderr, "[ERROR] flush/close recording file failed: %s\n", std::strerror(errno));
                result_.store(MEDIA_ERR);
            }
            *files[index] = NULL;
        }
    }
    return static_cast<MediaResult>(result_.load());
}
} // namespace rkmedia_test
