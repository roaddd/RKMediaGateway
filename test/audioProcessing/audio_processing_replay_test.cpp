/**
 * @file audio_processing_replay_test.cpp
 * @brief 成对 S16_LE PCM 离线回放：播放参考与麦克风输入只来自文件，不操作声卡。
 *
 * 用法：audio_processing_replay_test capture.pcm render.pcm output.pcm
 *       sample_rate capture_channels render_channels path_delay_ms aec_enabled
 * 每次输入 20 ms，模块内部拆为 10 ms；两文件必须等时长且无不足 20 ms 的尾数据。
 * 本程序不验证 ALSA 延迟、声学参考同步或真实回声抑制效果。
 */
#include "audioProcessing.h"
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
using Processor = std::unique_ptr<AudioProcessingHandle, decltype(&audio_processing_destroy)>;

/** @brief 只接受完整十进制整数，拒绝空串、尾部垃圾和溢出。 */
bool parse_integer(const char *text, int *value)
{
    char *end = nullptr;
    long parsed = 0;
    errno = 0;
    parsed = std::strtol(text, &end, 10);
    if (!text[0] || end == text || *end || errno != 0 || parsed < INT_MIN || parsed > INT_MAX) {
        std::fprintf(stderr, "[ERROR] invalid integer: %s\n", text);
        return false;
    }
    *value = static_cast<int>(parsed);
    return true;
}

/** @brief 明确填写所有模块配置；合法范围交给模块统一校验，不复制第二套规则。 */
MediaResult parse_configuration(char **argv, AudioProcessingConfig *config, int *delay_ms)
{
    if (!parse_integer(argv[4], &config->pcm.sample_rate) ||
        !parse_integer(argv[5], &config->pcm.capture_channels) ||
        !parse_integer(argv[6], &config->pcm.render_channels) ||
        !parse_integer(argv[7], delay_ms) || !parse_integer(argv[8], &config->aec.enabled))
        return MEDIA_ERR_INVALID_PARAM;
    if (*delay_ms < 0 || *delay_ms > 500) {
        std::fprintf(stderr, "[ERROR] path_delay_ms must be between 0 and 500\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    config->pcm.max_samples_per_channel = config->pcm.sample_rate / 50;
    config->aec.render_queue_capacity_blocks = 8;
    config->aec.reference_timeout_ms = 1000;
    return MEDIA_OK;
}

/** @brief 一次完整帧、文件正常结束及读取失败三种结果不能混为一谈。 */
enum class ReadResult { Frame, End, Error };

/** @brief 读取恰好一帧；不足一帧直接报错，不静默丢弃、补零或循环播放。 */
ReadResult read_frame(FILE *file, int16_t *samples, size_t sample_count, const char *name)
{
    size_t expected_bytes = sample_count * sizeof(int16_t);
    size_t actual_bytes = std::fread(samples, 1, expected_bytes, file);
    if (std::ferror(file)) {
        std::fprintf(stderr, "[ERROR] read %s failed: %s\n", name, std::strerror(errno));
        return ReadResult::Error;
    }
    if (actual_bytes == 0)
        return ReadResult::End;
    if (actual_bytes != expected_bytes) {
        std::fprintf(stderr, "[ERROR] %s has partial 20 ms frame: bytes=%zu expected=%zu\n",
                     name, actual_bytes, expected_bytes);
        return ReadResult::Error;
    }
    return ReadResult::Frame;
}

/** @brief 对等时长的两路文件逐帧调用公共接口；输出采样数和媒体时间戳不得发生变化。 */
MediaResult replay_frames(AudioProcessingHandle *processor, const AudioProcessingConfig &config, int delay_ms,
                          FILE *capture_file, FILE *render_file, FILE *output_file)
{
    std::array<int16_t, 1920> capture = {};
    std::array<int16_t, 1920> render = {};
    std::array<int16_t, 1920> processed = {};
    int frame_samples = config.pcm.max_samples_per_channel;
    size_t capture_count = static_cast<size_t>(frame_samples) * config.pcm.capture_channels;
    size_t render_count = static_cast<size_t>(frame_samples) * config.pcm.render_channels;
    uint64_t frames = 0;
    AudioProcessingPcmInput reference = {render.data(), frame_samples, config.pcm.sample_rate, config.pcm.render_channels, 0};
    AudioProcessingCaptureInput input = {{capture.data(), frame_samples, config.pcm.sample_rate, config.pcm.capture_channels, 0}, delay_ms};
    AudioProcessingPcmOutput output = {};
    ReadResult capture_read = ReadResult::Error;
    ReadResult render_read = ReadResult::Error;
    MediaResult result = MEDIA_ERR;

    output.data = processed.data();
    output.capacity_samples = processed.size();
    while (true) {
        capture_read = read_frame(capture_file, capture.data(), capture_count, "capture");
        render_read = read_frame(render_file, render.data(), render_count, "render");
        if (capture_read == ReadResult::Error || render_read == ReadResult::Error)
            return MEDIA_ERR;
        if (capture_read == ReadResult::End && render_read == ReadResult::End)
            break;
        if (capture_read != render_read) {
            std::fprintf(stderr, "[ERROR] capture/render durations differ at frame=%llu\n",
                         static_cast<unsigned long long>(frames));
            return MEDIA_ERR_INVALID_PARAM;
        }
        /* 离线输入本身已配对：PTS 仅由采样推进，不能用文件读写耗时当作声学延迟。 */
        reference.pts_us = frames * 20000;
        input.pcm.pts_us = reference.pts_us;
        result = audio_processing_submit_render(processor, &reference);
        if (result != MEDIA_OK)
            return result;
        result = audio_processing_process_capture(processor, &input, &output);
        if (result != MEDIA_OK)
            return result;
        if (output.samples_per_channel != frame_samples || output.pts_us != input.pcm.pts_us ||
            output.channels != config.pcm.capture_channels || output.sample_rate != config.pcm.sample_rate) {
            std::fprintf(stderr, "[ERROR] processing changed PCM layout or PTS\n");
            return MEDIA_ERR;
        }
        if (std::fwrite(processed.data(), sizeof(int16_t), capture_count, output_file) != capture_count) {
            std::fprintf(stderr, "[ERROR] write output failed: %s\n", std::strerror(errno));
            return MEDIA_ERR;
        }
        ++frames;
    }
    if (frames == 0 || std::fflush(output_file) != 0) {
        std::fprintf(stderr, "[ERROR] empty input or output flush failed\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

/** @brief 汇总离线调用统计；算法耗时不等同于真实设备音频链路延迟。 */
MediaResult print_statistics(AudioProcessingHandle *processor)
{
    AudioProcessingStats stats = {};
    MediaResult result = audio_processing_get_stats(processor, &stats);
    double average_us = 0.0;
    if (result != MEDIA_OK)
        return result;
    if (stats.capture_frames)
        average_us = static_cast<double>(stats.capture_process_total_us) / stats.capture_frames;
    std::printf("[OK] capture_frames=%llu aec_frames=%llu samples_per_channel=%llu "
                "reference_blocks=%llu errors=%llu avg_us=%.1f max_us=%llu\n",
                static_cast<unsigned long long>(stats.capture_frames),
                static_cast<unsigned long long>(stats.aec_frames),
                static_cast<unsigned long long>(stats.capture_samples_per_channel),
                static_cast<unsigned long long>(stats.render_blocks_processed),
                static_cast<unsigned long long>(stats.processing_errors), average_us,
                static_cast<unsigned long long>(stats.capture_process_max_us));
    return MEDIA_OK;
}
} // namespace

/** @brief 解析显式参数，安全打开文件并执行离线回放；任何失败均返回非零。 */
int main(int argc, char **argv)
{
    AudioProcessingConfig config = {};
    AudioProcessingHandle *created = nullptr;
    Processor processor(nullptr, audio_processing_destroy);
    File capture(nullptr, std::fclose);
    File render(nullptr, std::fclose);
    File output(nullptr, std::fclose);
    int delay_ms = 0;
    MediaResult result = MEDIA_ERR;

    if (argc != 9) {
        std::fprintf(stderr, "[ERROR] usage: %s capture.pcm render.pcm output.pcm "
                     "sample_rate capture_channels render_channels path_delay_ms aec_enabled\n", argv[0]);
        return EXIT_FAILURE;
    }
    result = parse_configuration(argv, &config, &delay_ms);
    if (result != MEDIA_OK)
        return EXIT_FAILURE;
    result = audio_processing_create(&config, &created);
    if (result != MEDIA_OK)
        return EXIT_FAILURE;
    processor.reset(created);
    capture.reset(std::fopen(argv[1], "rb"));
    render.reset(std::fopen(argv[2], "rb"));
    if (!capture || !render) {
        std::fprintf(stderr, "[ERROR] cannot open capture/render file: %s\n", std::strerror(errno));
        return EXIT_FAILURE;
    }
    /* C11 的 x 标志要求独占创建：已有录音及硬链接均不能被意外覆盖。 */
    output.reset(std::fopen(argv[3], "wbx"));
    if (!output) {
        std::fprintf(stderr, "[ERROR] cannot create NEW output file %s: %s\n", argv[3], std::strerror(errno));
        return EXIT_FAILURE;
    }
    result = replay_frames(processor.get(), config, delay_ms, capture.get(), render.get(), output.get());
    if (result != MEDIA_OK) {
        std::fprintf(stderr, "[ERROR] replay failed: result=%d; output may be partial\n", static_cast<int>(result));
        return EXIT_FAILURE;
    }
    return print_statistics(processor.get()) == MEDIA_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
