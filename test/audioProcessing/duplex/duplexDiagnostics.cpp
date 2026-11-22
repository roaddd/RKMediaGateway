/** @file duplexDiagnostics.cpp
 * @brief 线性中间输出与算法指标归档，IO只发生在已有异步写盘线程。
 */
#include "duplexDiagnostics.h"
#include "duplexRecorder.h"
#include <cmath>

namespace rkmedia_test {
/** @brief 仅实际存在的有限值写入数值，其余统一为N/A。 */
static void formatMetric(const AudioProcessingMetric &metric, char *buffer, size_t size)
{
    if (metric.valid && std::isfinite(metric.value)) std::snprintf(buffer, size, "%.6f", metric.value);
    else std::snprintf(buffer, size, "N/A");
}

MediaResult DuplexDiagnostics::open(const std::string &directory)
{
    linear_ = std::fopen((directory + "/capture_linear_16k.f32le").c_str(), "wbx");
    blocks_ = std::fopen((directory + "/aec_blocks.csv").c_str(), "wx");
    metrics_ = std::fopen((directory + "/aec_metrics.csv").c_str(), "wx");
    if (!linear_ || !blocks_ || !metrics_) {
        std::fprintf(stderr, "[ERROR] open AEC diagnostic files failed\n");
        return MEDIA_ERR;
    }
    if (std::fprintf(blocks_, "capture_first_sample,capture_pts_us,block_index,processing_mode,"
        "apm_begin_us,apm_end_us,linear_valid,linear_first_sample,linear_frames\n") < 0 ||
        std::fprintf(metrics_, "timestamp_us,capture_first_sample,processing_mode,native_sampled_us,"
        "delay_ms,erl_db,erle_db,residual_echo_likelihood,divergent_fraction\n") < 0) {
        std::fprintf(stderr, "[ERROR] write AEC diagnostic headers failed\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

MediaResult DuplexDiagnostics::write(const DuplexRecord &record)
{
    int index = 0;
    int sample = 0;
    int frames_per_block = record.frames / 2; /* 工具固定20ms，每条记录含两个10ms块。 */
    int printed = 0;
    bool valid = false;
    char position[32] = {};
    if (!record.has_diagnostics) return MEDIA_OK;
    if (!linear_ || !blocks_ || !metrics_ || record.diagnostics.block_count != 2) {
        std::fprintf(stderr, "[ERROR] invalid AEC diagnostic record or closed files\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    for (index = 0; index < record.diagnostics.block_count; ++index) {
        valid = record.diagnostics.blocks[index].valid != 0;
        std::snprintf(position, sizeof(position), "N/A");
        if (valid) {
            /* 先校验整块再写，非有限数据会使实验失败，不能当作静音保存。 */
            for (sample = 0; sample < 160; ++sample) {
                if (!std::isfinite(record.diagnostics.blocks[index].samples[sample])) {
                    std::fprintf(stderr, "[ERROR] non-finite linear AEC sample\n");
                    return MEDIA_ERR;
                }
            }
            if (std::fwrite(record.diagnostics.blocks[index].samples, sizeof(float), 160, linear_) != 160) {
                std::fprintf(stderr, "[ERROR] write linear AEC audio failed\n");
                return MEDIA_ERR;
            }
            std::snprintf(position, sizeof(position), "%llu", static_cast<unsigned long long>(linear_samples_));
            linear_samples_ += 160;
        }
        /* 采集索引是原采样率，linear位置是16kHz；调用区间属于整次20ms接口，不是块硬件时刻。 */
        printed = std::fprintf(blocks_, "%llu,%llu,%d,%d,%llu,%llu,%d,%s,%d\n",
            static_cast<unsigned long long>(record.first_sample_index + index * frames_per_block),
            static_cast<unsigned long long>(record.pts_us + index * 10000ULL), index, record.processing_mode,
            static_cast<unsigned long long>(record.apm_begin_us), static_cast<unsigned long long>(record.apm_end_us),
            valid ? 1 : 0, position, valid ? 160 : 0);
        if (printed < 0) {
            std::fprintf(stderr, "[ERROR] write AEC block mapping failed\n");
            return MEDIA_ERR;
        }
    }
    return writeMetrics(record);
}

MediaResult DuplexDiagnostics::writeMetrics(const DuplexRecord &record)
{
    const AudioProcessingMetrics &metrics = record.diagnostics.metrics;
    char values[5][40] = {};
    char sampled[32] = {};
    int printed = 0;
    if (last_metrics_us_ && record.apm_end_us - last_metrics_us_ < 1000000) return MEDIA_OK;
    formatMetric(metrics.delay_ms, values[0], sizeof(values[0]));
    formatMetric(metrics.erl, values[1], sizeof(values[1]));
    formatMetric(metrics.erle, values[2], sizeof(values[2]));
    formatMetric(metrics.residual_echo, values[3], sizeof(values[3]));
    formatMetric(metrics.divergent, values[4], sizeof(values[4]));
    if (metrics.sampled_us) std::snprintf(sampled, sizeof(sampled), "%llu", static_cast<unsigned long long>(metrics.sampled_us));
    else std::snprintf(sampled, sizeof(sampled), "N/A");
    printed = std::fprintf(metrics_, "%llu,%llu,%d,%s,%s,%s,%s,%s,%s\n",
        static_cast<unsigned long long>(record.apm_end_us), static_cast<unsigned long long>(record.first_sample_index),
        record.processing_mode, sampled, values[0], values[1], values[2], values[3], values[4]);
    if (printed < 0) {
        std::fprintf(stderr, "[ERROR] write AEC metrics failed\n");
        return MEDIA_ERR;
    }
    last_metrics_us_ = record.apm_end_us;
    return MEDIA_OK;
}

MediaResult DuplexDiagnostics::close()
{
    FILE **files[3] = {&linear_, &blocks_, &metrics_};
    MediaResult result = MEDIA_OK;
    size_t index = 0;
    for (index = 0; index < 3; ++index) {
        if (*files[index]) {
            if (std::fclose(*files[index]) != 0) {
                std::fprintf(stderr, "[ERROR] close/flush AEC diagnostics failed\n");
                result = MEDIA_ERR;
            }
            *files[index] = nullptr;
        }
    }
    return result;
}
}
