/**
 * @file apm_smoke_test.cpp
 * @brief APM/AEC3 的 ARM64 依赖、接口与生命周期最小验证。
 *
 * 仅使用确定性的合成 PCM，不打开 ALSA，不连接 WebRTC，也不代表真实声学
 * 回声消除验收通过。依次验证关闭算法的直通、48 kHz 单/双声道 AEC3、
 * 16 kHz 单声道 AEC3，并在每个用例中重置一次处理状态。
 */
#include <api/audio/audio_processing.h>
#include <api/audio/audio_processing_statistics.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>

namespace {

constexpr std::size_t kMaximumSamples = 960; /* 48 kHz、10 ms、双声道的采样总数。 */
constexpr std::size_t kMaximumDelaySamples = 1920; /* 48 kHz 下模拟 40 ms 的单声道延迟。 */
constexpr std::size_t kFrameCount = 1000; /* 每个用例处理 10 秒时长的 PCM，按离线速度运行。 */
constexpr int kDelayMs = 40; /* 合成回声延迟，不代表实际 RK809/ALSA 的测量结果。 */

/** @brief 一个固定的 PCM 格式与 AEC 开关组合。 */
struct SmokeCase {
    const char *name;      /* 终端统计中的用例名称。 */
    int sample_rate;      /* 输入、输出与参考流采样率，单位 Hz。 */
    std::size_t channels; /* 每路 PCM 的交错声道数，本测试输入输出布局相同。 */
    bool enable_aec;      /* true 验证 AEC3，false 验证全部处理关闭时的直通。 */
};

/**
 * @brief 验证一个用例的创建、PCM 处理、状态重置与释放。
 * @param test_case 采样率、声道与 AEC 配置。
 * @return 所有接口调用及直通校验通过时返回 true；失败时先打印具体错误。
 */
bool run_case(const SmokeCase &test_case)
{
    rtc::scoped_refptr<webrtc::AudioProcessing> processor = nullptr;
    webrtc::AudioProcessing::Config config = {};
    webrtc::AudioProcessing::Config actual_config = {};
    webrtc::ProcessingConfig streams = {};
    webrtc::StreamConfig format(test_case.sample_rate, test_case.channels);
    std::array<std::int16_t, kMaximumSamples> render = {};
    std::array<std::int16_t, kMaximumSamples> render_output = {};
    std::array<std::int16_t, kMaximumSamples> capture = {};
    std::array<std::int16_t, kMaximumSamples> processed = {};
    std::array<std::int16_t, kMaximumDelaySamples> history = {};
    std::chrono::steady_clock::time_point started = {};
    std::chrono::steady_clock::time_point finished = {};
    std::size_t samples_per_channel = format.num_frames();
    std::size_t delay_samples = static_cast<std::size_t>(test_case.sample_rate * kDelayMs / 1000);
    std::size_t frame_index = 0;
    std::size_t sample_index = 0;
    std::size_t channel_index = 0;
    std::size_t history_index = 0;
    std::size_t output_index = 0;
    std::uint32_t random_state = 0x3156A92BU;
    std::int16_t reference_sample = 0;
    std::int16_t near_sample = 0;
    std::int16_t capture_sample = 0;
    std::uint64_t total_us = 0;
    std::uint64_t maximum_us = 0;
    std::uint64_t elapsed_us = 0;
    int result = 0;

    if (format.num_samples() > render.size() || delay_samples == 0 ||
        delay_samples > history.size()) {
        std::fprintf(stderr, "[ERROR] case=%s unsupported buffer layout\n", test_case.name);
        return false;
    }

    /* 只启用非 mobile AEC（上游该版本使用 AEC3），不混入 NS、AGC 或隐藏的高通。 */
    config.echo_canceller.enabled = test_case.enable_aec;
    config.echo_canceller.mobile_mode = false;
    config.echo_canceller.enforce_high_pass_filtering = false;
    config.high_pass_filter.enabled = false;
    config.noise_suppression.enabled = false;
    config.gain_controller1.enabled = false;
    config.gain_controller2.enabled = false;
    config.pipeline.multi_channel_capture = test_case.channels > 1;
    config.pipeline.multi_channel_render = test_case.channels > 1;
    processor = webrtc::AudioProcessingBuilder().SetConfig(config).Create();
    if (!processor) {
        std::fprintf(stderr, "[ERROR] case=%s create APM returned null\n", test_case.name);
        return false;
    }

    streams.input_stream() = format;
    streams.output_stream() = format;
    streams.reverse_input_stream() = format;
    streams.reverse_output_stream() = format;
    result = processor->Initialize(streams);
    if (result != webrtc::AudioProcessing::kNoError) {
        std::fprintf(stderr, "[ERROR] case=%s initialize result=%d\n", test_case.name, result);
        return false;
    }
    actual_config = processor->GetConfig();
    if (actual_config.echo_canceller.enabled != test_case.enable_aec ||
        actual_config.echo_canceller.mobile_mode || actual_config.noise_suppression.enabled ||
        actual_config.gain_controller1.enabled || actual_config.gain_controller2.enabled) {
        std::fprintf(stderr, "[ERROR] case=%s APM configuration readback mismatch\n", test_case.name);
        return false;
    }

    std::printf("[INFO] case=%s rate=%d channels=%zu frame_samples=%zu aec=%d ns=0 agc=0\n",
                test_case.name, test_case.sample_rate, test_case.channels,
                samples_per_channel, test_case.enable_aec ? 1 : 0);
    for (frame_index = 0; frame_index < kFrameCount; ++frame_index) {
        /* 构造有界、可复现的参考和采集信号；此处不设消回声质量通过阈值。 */
        for (sample_index = 0; sample_index < samples_per_channel; ++sample_index) {
            random_state ^= random_state << 13;
            random_state ^= random_state >> 17;
            random_state ^= random_state << 5;
            reference_sample = static_cast<std::int16_t>(static_cast<int>(random_state & 8191U) - 4096);
            near_sample = static_cast<std::int16_t>(static_cast<int>((frame_index * samples_per_channel + sample_index) % 512) - 256);
            capture_sample = static_cast<std::int16_t>(history[history_index] / 2 + near_sample);
            history[history_index] = reference_sample;
            history_index = (history_index + 1) % delay_samples;
            for (channel_index = 0; channel_index < test_case.channels; ++channel_index) {
                output_index = sample_index * test_case.channels + channel_index;
                render[output_index] = reference_sample;
                capture[output_index] = capture_sample;
            }
        }

        /* 中途重置同一实例，验证初始化后仍能按相同 PCM 格式继续处理。 */
        if (frame_index == kFrameCount / 2) {
            result = processor->Initialize(streams);
            if (result != webrtc::AudioProcessing::kNoError) {
                std::fprintf(stderr, "[ERROR] case=%s reset result=%d\n", test_case.name, result);
                return false;
            }
        }
        /*
         * 此版本的 S16 接口在无活动处理时可能不写独立 dest；使用受支持的原地
         * 调用，输入副本即为无处理时的有效输出，避免把未写缓冲误认为 PCM 损伤。
         * 原始 capture 保留用于下方逐采样直通校验，不降低回归检查强度。
         */
        render_output = render;
        processed = capture;
        started = std::chrono::steady_clock::now();
        result = processor->ProcessReverseStream(render_output.data(), format, format, render_output.data());
        if (result != webrtc::AudioProcessing::kNoError) {
            std::fprintf(stderr, "[ERROR] case=%s render frame=%zu result=%d\n", test_case.name, frame_index, result);
            return false;
        }
        if (test_case.enable_aec) {
            result = processor->set_stream_delay_ms(kDelayMs);
            if (result != webrtc::AudioProcessing::kNoError) {
                std::fprintf(stderr, "[ERROR] case=%s set delay result=%d\n", test_case.name, result);
                return false;
            }
        }
        result = processor->ProcessStream(processed.data(), format, format, processed.data());
        if (result != webrtc::AudioProcessing::kNoError) {
            std::fprintf(stderr, "[ERROR] case=%s capture frame=%zu result=%d\n", test_case.name, frame_index, result);
            return false;
        }
        finished = std::chrono::steady_clock::now();
        elapsed_us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(finished - started).count());
        total_us += elapsed_us;
        if (elapsed_us > maximum_us)
            maximum_us = elapsed_us;

        /* 关闭全部处理时应保持采样内容不变，避免误把默认增益等处理带入测试。 */
        if (!test_case.enable_aec) {
            for (sample_index = 0; sample_index < format.num_samples(); ++sample_index) {
                if (capture[sample_index] != processed[sample_index]) {
                    std::fprintf(stderr, "[ERROR] case=%s bypass changed PCM frame=%zu sample=%zu\n",
                                 test_case.name, frame_index, sample_index);
                    return false;
                }
            }
        }
    }
    processor = nullptr;
    std::printf("[OK] case=%s processed_frames=%zu resets=1 failures=0 avg_us=%.1f max_us=%llu\n",
                test_case.name, kFrameCount, static_cast<double>(total_us) / kFrameCount,
                static_cast<unsigned long long>(maximum_us));
    return true;
}

} // namespace

/** @brief 逐项执行依赖验证；任意接口失败立即打印原因并返回非零退出码。 */
int main()
{
    const std::array<SmokeCase, 4> cases = {{
        {"bypass_48k_mono", 48000, 1, false},
        {"aec3_48k_mono", 48000, 1, true},
        {"aec3_48k_stereo", 48000, 2, true},
        {"aec3_16k_mono", 16000, 1, true}
    }};
    std::size_t case_index = 0;

    if (std::setvbuf(stdout, nullptr, _IONBF, 0) != 0) {
        std::fprintf(stderr, "[ERROR] APM smoke configure stdout failed\n");
        return EXIT_FAILURE;
    }
    std::printf("[INFO] APM dependency smoke test: version=2.1 commit=846fe90a289f58b7c9303a635142aa2c7caa93e5\n");
    try {
        for (case_index = 0; case_index < cases.size(); ++case_index) {
            if (!run_case(cases[case_index]))
                return EXIT_FAILURE;
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "[ERROR] APM smoke exception: %s\n", error.what());
        return EXIT_FAILURE;
    } catch (...) {
        std::fprintf(stderr, "[ERROR] APM smoke unknown exception\n");
        return EXIT_FAILURE;
    }
    std::printf("[OK] APM dependency smoke test passed; real acoustic AEC quality is NOT validated\n");
    return EXIT_SUCCESS;
}
