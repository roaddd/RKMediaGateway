/** @file duplexMonitor.cpp
 * @brief 设备、性能和事件按单调时间归档，未知值使用N/A，不反向控制音频链路。
 */
#include "duplexMonitor.h"
#include "duplexRecorder.h"
#include <ctime>
namespace rkmedia_test {
MediaResult DuplexMonitor::open(const std::string &directory)
{
    capture_ = std::fopen((directory + "/capture_timing.csv").c_str(), "wx");
    performance_ = std::fopen((directory + "/performance.csv").c_str(), "wx");
    events_ = std::fopen((directory + "/audio_events.csv").c_str(), "wx");
    if (!capture_ || !performance_ || !events_) {
        std::fprintf(stderr, "[ERROR] open audio monitor files failed\n");
        return MEDIA_ERR;
    }
    if (std::fprintf(capture_, "capture_first_sample,query_begin_us,query_end_us,state,delay_valid,"
        "delay_frames,delay_us,available_frames,buffer_frames,timestamp_valid,status_timestamp_us,xruns\n") < 0 ||
        std::fprintf(performance_, "timestamp_us,capture_first_sample,process_cpu_valid,process_cpu_one_core_percent,"
        "queue_depth_on_submit,queue_high_watermark,processing_wall_us,processing_cpu_us,process_cpu_query_us\n") < 0 ||
        std::fprintf(events_, "observed_us,event,cumulative_count\n") < 0) {
        std::fprintf(stderr, "[ERROR] write audio monitor headers failed\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}
MediaResult DuplexMonitor::write(const DuplexRecord &record)
{
    MediaResult result = MEDIA_OK;
    if (!capture_) return MEDIA_OK;
    if (!record.render && !record.processed && record.has_capture_timing) result = writeCapture(record);
    if (result == MEDIA_OK) result = writeEvents(record);
    if (result == MEDIA_OK && record.processed) result = writePerformance(record);
    return result;
}
MediaResult DuplexMonitor::writeCapture(const DuplexRecord &record)
{
    const AudioCaptureTiming &timing = record.capture;
    char delay[32] = {};
    char timestamp[32] = {};
    int result = 0;
    if (timing.delay_valid) std::snprintf(delay, sizeof(delay), "%lld", static_cast<long long>(timing.delay_us));
    else std::snprintf(delay, sizeof(delay), "N/A");
    if (timing.timestamp_valid) std::snprintf(timestamp, sizeof(timestamp), "%llu", static_cast<unsigned long long>(timing.status_timestamp_us));
    else std::snprintf(timestamp, sizeof(timestamp), "N/A");
    result = std::fprintf(capture_, "%llu,%llu,%llu,%d,%d,%lld,%s,%llu,%llu,%d,%s,%llu\n",
        static_cast<unsigned long long>(record.first_sample_index),
        static_cast<unsigned long long>(timing.query_begin_us), static_cast<unsigned long long>(timing.query_end_us),
        static_cast<int>(timing.state), timing.delay_valid, static_cast<long long>(timing.delay_frames), delay,
        static_cast<unsigned long long>(timing.available_frames), static_cast<unsigned long long>(timing.buffer_frames),
        timing.timestamp_valid, timestamp, static_cast<unsigned long long>(timing.xruns));
    if (result < 0) {
        std::fprintf(stderr, "[ERROR] write capture timing failed\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}
MediaResult DuplexMonitor::writePerformance(const DuplexRecord &record)
{
    struct timespec wall = {};
    struct timespec process = {};
    uint64_t wall_us = 0;
    uint64_t cpu_us = 0;
    bool clocks_valid = false;
    bool percent_valid = false;
    double percent = 0.0;
    char cpu_percent[40] = {};
    char processing_cpu[32] = {};
    char query_time[32] = {};
    int result = 0;
    if (last_record_us_ && record.apm_end_us - last_record_us_ < 1000000) return MEDIA_OK;
    clocks_valid = clock_gettime(CLOCK_MONOTONIC, &wall) == 0 &&
                   clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &process) == 0;
    if (clocks_valid) {
        wall_us = static_cast<uint64_t>(wall.tv_sec) * 1000000ULL + wall.tv_nsec / 1000;
        cpu_us = static_cast<uint64_t>(process.tv_sec) * 1000000ULL + process.tv_nsec / 1000;
        percent_valid = last_cpu_wall_us_ && wall_us > last_cpu_wall_us_ && cpu_us >= last_process_cpu_us_;
        if (percent_valid) percent = 100.0 * (cpu_us - last_process_cpu_us_) / (wall_us - last_cpu_wall_us_);
    } else std::fprintf(stderr, "[WARN] audio monitor process CPU clock unavailable\n");
    if (percent_valid) std::snprintf(cpu_percent, sizeof(cpu_percent), "%.4f", percent);
    else std::snprintf(cpu_percent, sizeof(cpu_percent), "N/A");
    if (clocks_valid) std::snprintf(query_time, sizeof(query_time), "%llu", static_cast<unsigned long long>(wall_us));
    else std::snprintf(query_time, sizeof(query_time), "N/A");
    if (record.processing_cpu_valid) std::snprintf(processing_cpu, sizeof(processing_cpu), "%llu",
        static_cast<unsigned long long>(record.processing_cpu_us));
    else std::snprintf(processing_cpu, sizeof(processing_cpu), "N/A");
    result = std::fprintf(performance_, "%llu,%llu,%d,%s,%llu,%llu,%llu,%s,%s\n",
        static_cast<unsigned long long>(record.apm_end_us), static_cast<unsigned long long>(record.first_sample_index),
        percent_valid ? 1 : 0, cpu_percent, static_cast<unsigned long long>(record.queue_depth_on_submit),
        static_cast<unsigned long long>(record.queue_high_watermark),
        static_cast<unsigned long long>(record.apm_end_us - record.apm_begin_us), processing_cpu,
        query_time);
    if (result < 0) {
        std::fprintf(stderr, "[ERROR] write audio performance failed\n");
        return MEDIA_ERR;
    }
    last_record_us_ = record.apm_end_us;
    last_cpu_wall_us_ = clocks_valid ? wall_us : 0;
    last_process_cpu_us_ = clocks_valid ? cpu_us : 0;
    return MEDIA_OK;
}
MediaResult DuplexMonitor::event(uint64_t observed_us, const char *name, uint64_t value)
{
    if (std::fprintf(events_, "%llu,%s,%llu\n", static_cast<unsigned long long>(observed_us),
                     name, static_cast<unsigned long long>(value)) < 0) {
        std::fprintf(stderr, "[ERROR] write audio event failed\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}
MediaResult DuplexMonitor::writeEvents(const DuplexRecord &record)
{
    MediaResult result = MEDIA_OK;
    const AudioProcessingStats &current = record.processing_stats;
    uint64_t observed = record.processing_stats_us;
    if (record.render && record.xruns != playback_xruns_) {
        result = event(record.call_end_us, "playback_xrun_recoveries", record.xruns);
        playback_xruns_ = record.xruns;
    } else if (!record.processed && !record.render && record.xruns != capture_xruns_) {
        result = event(record.call_end_us, "capture_xrun_recoveries", record.xruns);
        capture_xruns_ = record.xruns;
    }
    if (!record.has_diagnostics || result != MEDIA_OK) return result;
    if (current.reference_timeout_events != wrapper_.reference_timeout_events)
        result = event(observed, "wrapper_reference_timeout", current.reference_timeout_events);
    if (result == MEDIA_OK && current.resets != wrapper_.resets)
        result = event(observed, "wrapper_reset", current.resets);
    if (result == MEDIA_OK && current.processing_errors != wrapper_.processing_errors)
        result = event(observed, "wrapper_processing_error", current.processing_errors);
    wrapper_ = current;
    return result;
}
MediaResult DuplexMonitor::close()
{
    FILE **files[3] = {&capture_, &performance_, &events_};
    size_t index = 0;
    MediaResult result = MEDIA_OK;
    for (index = 0; index < 3; ++index) {
        if (*files[index]) {
            if (std::fclose(*files[index]) != 0) {
                std::fprintf(stderr, "[ERROR] close/flush audio monitor failed\n");
                result = MEDIA_ERR;
            }
            *files[index] = nullptr;
        }
    }
    return result;
}
}
