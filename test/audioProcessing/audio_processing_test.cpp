/** @file audio_processing_test.cpp
 * @brief 通过纯 C 公共接口验证真实 APM 封装，不访问类的私有实现。
 */
#include "audioProcessing.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

/** @brief 构造显式、合法的 48 kHz/20 ms 测试配置。 */
static AudioProcessingConfig test_config(int enabled, int timeout_ms = 1000)
{
    AudioProcessingConfig config = {};
    config.pcm.sample_rate = 48000;
    config.pcm.capture_channels = 1;
    config.pcm.render_channels = 2;
    config.pcm.max_samples_per_channel = 960;
    config.aec.enabled = enabled;
    config.aec.reference_timeout_ms = timeout_ms;
    return config;
}

/** @brief 关闭 AEC 时，独立输出缓冲必须逐采样保持原 PCM 和元数据。 */
static bool bypass_preserves_pcm()
{
    AudioProcessingConfig config = test_config(0);
    AudioProcessingHandle *handle = nullptr;
    std::array<int16_t, 960> original = {};
    std::array<int16_t, 960> actual = {};
    AudioProcessingCaptureInput input = {};
    AudioProcessingPcmOutput output = {};
    MediaResult result = MEDIA_ERR;
    size_t index = 0;
    bool passed = false;

    for (index = 0; index < original.size(); ++index)
        original[index] = static_cast<int16_t>(static_cast<int>(index) - 480);
    input.pcm = {original.data(), 960, 48000, 1, 1234567};
    output.data = actual.data();
    output.capacity_samples = actual.size();
    result = audio_processing_create(&config, &handle);
    if (result == MEDIA_OK) {
        result = audio_processing_process_capture(handle, &input, &output);
        passed = result == MEDIA_OK && actual == original && output.pts_us == 1234567 &&
                 output.sample_rate == 48000 && output.channels == 1 && output.samples_per_channel == 960 &&
                 output.mode == AUDIO_PROCESSING_MODE_BYPASS_DISABLED;
    }
    audio_processing_destroy(handle);
    if (!passed)
        std::fprintf(stderr, "[FAIL] bypass preserves PCM/metadata: result=%d\n", static_cast<int>(result));
    return passed;
}

/** @brief 20 ms 双声道参考应拆成两个 10 ms 块，驱动单声道采集处理。 */
static bool aec_processes_render_blocks()
{
    AudioProcessingConfig config = test_config(1);
    AudioProcessingHandle *handle = nullptr;
    std::array<int16_t, 1920> render = {};
    std::array<int16_t, 960> capture = {};
    std::array<int16_t, 960> actual = {};
    AudioProcessingPcmInput reference = {render.data(), 960, 48000, 2, 20000};
    AudioProcessingCaptureInput input = {{capture.data(), 960, 48000, 1, 80000}};
    AudioProcessingPcmOutput output = {};
    AudioProcessingStats stats = {};
    MediaResult result = MEDIA_ERR;
    bool passed = false;

    output.data = actual.data();
    output.capacity_samples = actual.size();
    result = audio_processing_create(&config, &handle);
    if (result == MEDIA_OK)
        result = audio_processing_submit_render(handle, &reference);
    if (result == MEDIA_OK)
        result = audio_processing_process_capture(handle, &input, &output);
    /* 新参考块暂时未到不应立即旁路，也不能重复统计此前已经处理过的参考。 */
    input.pcm.pts_us = 100000;
    if (result == MEDIA_OK)
        result = audio_processing_process_capture(handle, &input, &output);
    if (result == MEDIA_OK)
        result = audio_processing_get_stats(handle, &stats);
    passed = result == MEDIA_OK && output.mode == AUDIO_PROCESSING_MODE_AEC &&
             output.pts_us == 100000 && output.samples_per_channel == 960 &&
             stats.capture_frames == 2 && stats.aec_frames == 2 &&
             stats.render_blocks_processed == 2;
    audio_processing_destroy(handle);
    if (!passed)
        std::fprintf(stderr, "[FAIL] AEC render/capture: result=%d\n", static_cast<int>(result));
    return passed;
}

/** @brief 测试夹具只管理公共句柄与调用方缓冲，不窥探模块内部。 */
struct TestStream {
    AudioProcessingHandle *handle = nullptr; /* 每个测试独占实例，析构时释放。 */
    std::array<int16_t, 1920> render = {};    /* 48 kHz 双声道 20 ms 上限。 */
    std::array<int16_t, 1920> capture = {};   /* 可用于单声道或双声道。 */
    std::array<int16_t, 1920> actual = {};    /* 与采集存储分离，验证真实输出。 */
    AudioProcessingPcmInput reference = {};
    AudioProcessingCaptureInput input = {};
    AudioProcessingPcmOutput output = {};

    /** @brief 准备明确格式和非零 PCM，创建失败交由测试断言处理。 */
    explicit TestStream(const AudioProcessingConfig &config)
    {
        size_t index = 0;
        for (index = 0; index < capture.size(); ++index) {
            capture[index] = static_cast<int16_t>(static_cast<int>((index * 17) % 3000) - 1500);
            render[index] = static_cast<int16_t>(static_cast<int>((index * 31) % 6000) - 3000);
        }
        reference = {render.data(), config.pcm.sample_rate / 50, config.pcm.sample_rate,
                     config.pcm.render_channels, 20000};
        input = {{capture.data(), config.pcm.sample_rate / 50, config.pcm.sample_rate,
                  config.pcm.capture_channels, 60000}};
        output.data = actual.data();
        output.capacity_samples = actual.size();
        if (audio_processing_create(&config, &handle) != MEDIA_OK)
            std::fprintf(stderr, "[FAIL] test stream creation\n");
    }
    ~TestStream() { audio_processing_destroy(handle); }
    TestStream(const TestStream &) = delete;
    TestStream &operator=(const TestStream &) = delete;
};

/** @brief 输出明确的断言位置；Release 下不会因 NDEBUG 丢失检查。 */
#define REQUIRE(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "[FAIL] %s:%d %s\n", __func__, __LINE__, #condition); \
        return false; \
    } \
} while (0)

/** @brief 逐个修改合法配置，验证非法值被拒绝且不会被填成缺省值。 */
static bool invalid_configuration_is_rejected()
{
    AudioProcessingConfig base = test_config(1);
    AudioProcessingConfig invalid = {};
    AudioProcessingHandle *handle = nullptr;
    int scenario = 0;

    REQUIRE(audio_processing_create(nullptr, &handle) == MEDIA_ERR_INVALID_PARAM && !handle);
    REQUIRE(audio_processing_create(&base, nullptr) == MEDIA_ERR_INVALID_PARAM);
    for (scenario = 0; scenario < 7; ++scenario) {
        invalid = base;
        switch (scenario) {
        case 0: invalid.pcm.sample_rate = 44100; break;
        case 1: invalid.pcm.capture_channels = 0; break;
        case 2: invalid.pcm.render_channels = 3; break;
        case 3: invalid.pcm.max_samples_per_channel = 961; break;
        case 4: invalid.pcm.max_samples_per_channel = 6240; break;
        case 5: invalid.aec.enabled = 2; break;
        default: invalid.aec.reference_timeout_ms = 0; break;
        }
        REQUIRE(audio_processing_create(&invalid, &handle) == MEDIA_ERR_INVALID_CONFIG && !handle);
    }
    audio_processing_destroy(nullptr);
    REQUIRE(audio_processing_reset(nullptr) == MEDIA_ERR_NOT_READY);
    return true;
}

/** @brief 拒绝错误方向格式、非10ms输入和容量不足，失败输出不得标记有效。 */
static bool malformed_frames_are_rejected()
{
    TestStream stream(test_config(1));
    AudioProcessingCaptureInput invalid = stream.input;
    AudioProcessingPcmInput reference = stream.reference;
    AudioProcessingStats stats = {};

    REQUIRE(stream.handle);
    invalid.pcm.samples_per_channel = 959;
    REQUIRE(audio_processing_process_capture(stream.handle, &invalid, &stream.output) == MEDIA_ERR_INVALID_PARAM);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_INVALID);
    invalid = stream.input;
    invalid.pcm.sample_rate = 16000;
    REQUIRE(audio_processing_process_capture(stream.handle, &invalid, &stream.output) == MEDIA_ERR_INVALID_PARAM);
    reference.channels = 1;
    REQUIRE(audio_processing_submit_render(stream.handle, &reference) == MEDIA_ERR_INVALID_PARAM);
    reference = stream.reference;
    reference.data = nullptr;
    REQUIRE(audio_processing_submit_render(stream.handle, &reference) == MEDIA_ERR_INVALID_PARAM);
    stream.output.capacity_samples = 959;
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_ERR_INVALID_PARAM);
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK && stats.capture_frames == 0);
    REQUIRE(audio_processing_set_aec_enabled(stream.handle, -1) == MEDIA_ERR_INVALID_PARAM);
    REQUIRE(audio_processing_get_config(stream.handle, nullptr) == MEDIA_ERR_INVALID_PARAM);
    REQUIRE(audio_processing_get_stats(stream.handle, nullptr) == MEDIA_ERR_INVALID_PARAM);
    return true;
}

/** @brief 缺参考/关闭时逐采样直通；切换及重置后必须重新提交参考，统计保持累计。 */
static bool switching_and_reset_clear_reference()
{
    TestStream stream(test_config(1));
    AudioProcessingStats stats = {};
    AudioProcessingConfig current = {};

    REQUIRE(stream.handle);
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE);
    REQUIRE(std::equal(stream.capture.begin(), stream.capture.begin() + 960, stream.actual.begin()));
    REQUIRE(audio_processing_submit_render(stream.handle, &stream.reference) == MEDIA_OK);
    REQUIRE(audio_processing_reset(stream.handle) == MEDIA_OK);
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE);
    REQUIRE(audio_processing_set_aec_enabled(stream.handle, 0) == MEDIA_OK);
    REQUIRE(audio_processing_submit_render(stream.handle, &stream.reference) == MEDIA_OK);
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_BYPASS_DISABLED);
    REQUIRE(audio_processing_set_aec_enabled(stream.handle, 1) == MEDIA_OK);
    REQUIRE(audio_processing_set_aec_enabled(stream.handle, 1) == MEDIA_OK);
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE);
    REQUIRE(audio_processing_get_config(stream.handle, &current) == MEDIA_OK && current.aec.enabled == 1);
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK);
    REQUIRE(stats.resets == 3 && stats.capture_frames == 4);
    REQUIRE(stats.render_blocks_processed == 2);
    /* 原地输出也是明确支持的契约，不能因为 input/output 重合而破坏数据。 */
    stream.output.data = stream.capture.data();
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.capture[0] == -1500 && stream.output.pts_us == stream.input.pcm.pts_us);
    return true;
}

/** @brief 参考过期只计一次，新参考到来前排他复位，禁止复用旧周期。 */
static bool reference_timeout_requires_fresh_history()
{
    AudioProcessingConfig config = test_config(1, 200);
    AudioProcessingStats stats = {};
    TestStream stream(config);
    REQUIRE(stream.handle);
    REQUIRE(audio_processing_submit_render(stream.handle, &stream.reference) == MEDIA_OK);
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK);
    REQUIRE(stats.render_blocks_processed == 2 && stats.resets == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE);
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK);
    REQUIRE(stats.reference_timeout_events == 1 && stats.resets == 0);
    REQUIRE(audio_processing_submit_render(stream.handle, &stream.reference) == MEDIA_OK);
    REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
    REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_AEC);
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK && stats.resets == 1);
    return true;
}

/** @brief 返回指定格式的完整配置，便于测试夹具直接在函数开头初始化。 */
static AudioProcessingConfig format_config(int rate, int capture_channels, int render_channels)
{
    AudioProcessingConfig config = test_config(1);
    config.pcm.sample_rate = rate;
    config.pcm.capture_channels = capture_channels;
    config.pcm.render_channels = render_channels;
    config.pcm.max_samples_per_channel = rate / 50;
    return config;
}

/** @brief 一个格式连续执行 20 帧，检查真实 APM 调用次数与输出布局。 */
static bool one_format_uses_real_apm(int rate, int capture_channels, int render_channels)
{
    TestStream stream(format_config(rate, capture_channels, render_channels));
    AudioProcessingStats stats = {};
    int frame = 0;
    REQUIRE(stream.handle);
    for (frame = 0; frame < 20; ++frame) {
        REQUIRE(audio_processing_submit_render(stream.handle, &stream.reference) == MEDIA_OK);
        /* 输入返回后立即覆盖，模块不得继续借用播放线程的原缓冲。 */
        stream.render.fill(0);
        REQUIRE(audio_processing_process_capture(stream.handle, &stream.input, &stream.output) == MEDIA_OK);
        REQUIRE(stream.output.mode == AUDIO_PROCESSING_MODE_AEC && stream.output.channels == capture_channels &&
                stream.output.samples_per_channel == rate / 50 && stream.output.pts_us == 60000);
    }
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK);
    REQUIRE(stats.aec_frames == 20 && stats.render_blocks_processed == 40 && stats.processing_errors == 0);
    return true;
}

/** @brief 实际调用 APM 覆盖四档采样率、采集/参考单/双声道的 16 个组合。 */
static bool format_matrix_uses_real_apm()
{
    const std::array<int, 4> rates = {8000, 16000, 32000, 48000};
    int rate = 0;
    int capture_channels = 0;
    int render_channels = 0;
    size_t index = 0;

    for (index = 0; index < rates.size(); ++index) {
        rate = rates[index];
        for (capture_channels = 1; capture_channels <= 2; ++capture_channels) {
            for (render_channels = 1; render_channels <= 2; ++render_channels) {
                REQUIRE(one_format_uses_real_apm(rate, capture_channels, render_channels));
            }
        }
    }
    return true;
}

/** @brief 10/20/120 ms 输入必须统一分块，不能只在固定 20 ms 情况下工作。 */
static bool variable_frame_lengths_preserve_metadata()
{
    AudioProcessingConfig config = format_config(48000, 2, 2);
    AudioProcessingHandle *handle = nullptr;
    std::array<int16_t, 11520> samples = {};
    const std::array<int, 3> lengths = {480, 960, 5760};
    AudioProcessingPcmInput reference = {samples.data(), 0, 48000, 2, 123};
    AudioProcessingCaptureInput input = {{samples.data(), 0, 48000, 2, 456}};
    AudioProcessingPcmOutput output = {};
    AudioProcessingStats stats = {};
    size_t index = 0;
    bool passed = true;

    config.pcm.max_samples_per_channel = 5760;
    output.data = samples.data();
    output.capacity_samples = samples.size();
    REQUIRE(audio_processing_create(&config, &handle) == MEDIA_OK);
    for (index = 0; index < lengths.size(); ++index) {
        reference.samples_per_channel = lengths[index];
        input.pcm.samples_per_channel = lengths[index];
        if (audio_processing_submit_render(handle, &reference) != MEDIA_OK ||
            audio_processing_process_capture(handle, &input, &output) != MEDIA_OK ||
            output.samples_per_channel != lengths[index] || output.pts_us != 456 ||
            output.mode != AUDIO_PROCESSING_MODE_AEC)
            passed = false;
    }
    if (audio_processing_get_stats(handle, &stats) != MEDIA_OK || stats.aec_frames != 3 ||
        stats.render_blocks_processed != 15 || stats.capture_samples_per_channel != 7200)
        passed = false;
    audio_processing_destroy(handle);
    REQUIRE(passed);
    return true;
}

/** @brief 两个实例不能共享参考、开关或统计，播放提交与采集/查询并发不得死锁。 */
static bool instances_and_threads_are_isolated()
{
    TestStream stream(test_config(1));
    TestStream other(test_config(1));
    AudioProcessingStats stats = {};
    std::atomic<int> failures(0);
    int index = 0;
    std::thread render_thread = {};
    std::thread control_thread = {};

    REQUIRE(stream.handle && other.handle);
    render_thread = std::thread([&]() {
        int iteration = 0;
        for (iteration = 0; iteration < 100; ++iteration) {
            if (audio_processing_submit_render(stream.handle, &stream.reference) != MEDIA_OK)
                ++failures;
            std::this_thread::yield();
        }
    });
    control_thread = std::thread([&]() {
        int iteration = 0;
        for (iteration = 0; iteration < 20; ++iteration) {
            if (audio_processing_set_aec_enabled(stream.handle, iteration % 2) != MEDIA_OK ||
                audio_processing_reset(stream.handle) != MEDIA_OK)
                ++failures;
            std::this_thread::yield();
        }
    });
    /* 启动线程后不提前 REQUIRE 返回，保证无论结果如何都会 join。 */
    for (index = 0; index < 100; ++index) {
        if (audio_processing_process_capture(stream.handle, &stream.input, &stream.output) != MEDIA_OK ||
            audio_processing_get_stats(stream.handle, &stats) != MEDIA_OK)
            ++failures;
    }
    render_thread.join();
    control_thread.join();
    REQUIRE(failures.load() == 0);
    REQUIRE(audio_processing_process_capture(other.handle, &other.input, &other.output) == MEDIA_OK);
    REQUIRE(other.output.mode == AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE);
    REQUIRE(audio_processing_get_stats(other.handle, &stats) == MEDIA_OK && stats.render_frames == 0);
    return true;
}

/** @brief 即使尚无 MIC 输入，提交成功的参考也必须立即被处理，而不是等采集来搬运。 */
static bool render_is_processed_without_capture()
{
    TestStream stream(test_config(1));
    AudioProcessingStats stats = {};
    const auto original = stream.render;

    REQUIRE(stream.handle);
    REQUIRE(audio_processing_submit_render(stream.handle, &stream.reference) == MEDIA_OK);
    REQUIRE(audio_processing_get_stats(stream.handle, &stats) == MEDIA_OK);
    REQUIRE(stats.capture_frames == 0 && stats.render_blocks_processed == 2);
    REQUIRE(stream.render == original);
    return true;
}

/** @brief 确定性合成80ms线性回声：不提供外部延迟，收敛后能量应明显低于原始回声。 */
static bool internal_estimator_reduces_synthetic_echo()
{
    AudioProcessingConfig config = format_config(16000, 1, 2);
    AudioProcessingHandle *handle = nullptr;
    std::array<std::array<int16_t, 320>, 4> history = {};
    std::array<int16_t, 640> render = {};
    std::array<int16_t, 320> mic = {};
    std::array<int16_t, 320> actual = {};
    AudioProcessingPcmInput reference = {render.data(), 320, 16000, 2, 0};
    AudioProcessingCaptureInput input = {{mic.data(), 320, 16000, 1, 0}};
    AudioProcessingPcmOutput output = {actual.data(), actual.size(), 0, 0, 0, 0, AUDIO_PROCESSING_MODE_INVALID};
    uint32_t random = 1234567;
    double before = 0.0;
    double after = 0.0;
    bool passed = true;
    int frame = 0;
    size_t sample = 0;
    int16_t value = 0;

    REQUIRE(audio_processing_create(&config, &handle) == MEDIA_OK);
    for (frame = 0; frame < 300 && passed; ++frame) {
        for (sample = 0; sample < mic.size(); ++sample) {
            mic[sample] = static_cast<int16_t>(history[frame % 4][sample] / 2);
            random = random * 1664525U + 1013904223U;
            value = static_cast<int16_t>(static_cast<int>((random >> 16) % 16000U) - 8000);
            history[frame % 4][sample] = value;
            render[sample * 2] = value;
            render[sample * 2 + 1] = value;
        }
        reference.pts_us = static_cast<uint64_t>(frame) * 20000;
        input.pcm.pts_us = reference.pts_us;
        passed = audio_processing_submit_render(handle, &reference) == MEDIA_OK &&
                 audio_processing_process_capture(handle, &input, &output) == MEDIA_OK;
        if (frame >= 100 && passed) {
            for (sample = 0; sample < mic.size(); ++sample) {
                before += static_cast<double>(mic[sample]) * mic[sample];
                after += static_cast<double>(actual[sample]) * actual[sample];
            }
        }
    }
    audio_processing_destroy(handle);
    REQUIRE(passed && before > 0.0 && after < before * 0.5);
    return true;
}

/** @brief 旁路诊断不得把旧中间音频或缺失指标伪装为有效算法证据。 */
static bool diagnostics_bypass_is_explicit()
{
    AudioProcessingConfig config = test_config(0);
    AudioProcessingHandle *handle = nullptr;
    AudioProcessingDiagnostics diagnostics = {};
    std::array<int16_t, 960> mic = {};
    std::array<int16_t, 960> actual = {};
    AudioProcessingCaptureInput input = {{mic.data(), 960, 48000, 1, 90000}};
    AudioProcessingPcmOutput output = {actual.data(), actual.size(), 0, 0, 0, 0, AUDIO_PROCESSING_MODE_INVALID};
    MediaResult result = MEDIA_ERR;
    bool passed = false;

    config.diagnostics_enabled = 1;
    diagnostics.blocks[0].valid = 1;
    diagnostics.metrics.erle.valid = 1;
    result = audio_processing_create(&config, &handle);
    if (result == MEDIA_OK)
        result = audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics);
    passed = result == MEDIA_OK && actual == mic && diagnostics.block_count == 2 &&
             diagnostics.blocks[0].valid == 0 && diagnostics.blocks[1].valid == 0 &&
             diagnostics.metrics.erle.valid == 0 && diagnostics.metrics.sampled_us == 0;
    audio_processing_destroy(handle);
    REQUIRE(passed);
    return true;
}

/** @brief 真实APM每个10ms输出都可取出，控制复位后不能泄漏旧诊断。 */
static bool diagnostics_export_all_blocks()
{
    AudioProcessingConfig config = test_config(1);
    AudioProcessingHandle *handle = nullptr;
    AudioProcessingDiagnostics diagnostics = {};
    std::array<int16_t, 1920> render = {};
    std::array<int16_t, 960> mic = {};
    std::array<int16_t, 960> actual = {};
    AudioProcessingPcmInput reference = {render.data(), 960, 48000, 2, 0};
    AudioProcessingCaptureInput input = {{mic.data(), 960, 48000, 1, 123000}};
    AudioProcessingPcmOutput output = {actual.data(), actual.size(), 0, 0, 0, 0, AUDIO_PROCESSING_MODE_INVALID};
    MediaResult result = MEDIA_ERR;
    bool passed = false;
    size_t index = 0;
    double energy = 0.0;

    config.diagnostics_enabled = 1;
    for (index = 0; index < mic.size(); ++index) mic[index] = (index % 43 < 20) ? 1000 : -1000;
    result = audio_processing_create(&config, &handle);
    if (result == MEDIA_OK) result = audio_processing_submit_render(handle, &reference);
    if (result == MEDIA_OK)
        result = audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics);
    passed = result == MEDIA_OK && diagnostics.block_count == 2 &&
             diagnostics.blocks[0].valid == 1 && diagnostics.blocks[1].valid == 1 &&
             diagnostics.metrics.sampled_us > 0 && output.pts_us == 123000;
    for (index = 0; index < 160 && passed; ++index) {
        passed = std::isfinite(diagnostics.blocks[0].samples[index]) &&
                 std::isfinite(diagnostics.blocks[1].samples[index]);
        energy += diagnostics.blocks[0].samples[index] * diagnostics.blocks[0].samples[index];
    }
    passed = passed && energy > 0.0;
    if (passed) passed = audio_processing_reset(handle) == MEDIA_OK &&
        audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics) == MEDIA_OK &&
        diagnostics.metrics.sampled_us == 0 && diagnostics.blocks[0].valid == 0;
    audio_processing_destroy(handle);
    REQUIRE(passed);
    return true;
}

/** @brief 四种采样率及120ms上限都按10ms导出，不能越界或丢掉前面的块。 */
static bool diagnostics_support_rate_and_length_limits()
{
    const int rates[] = {8000,16000,32000,48000};
    AudioProcessingConfig config = {};
    AudioProcessingHandle *handle = nullptr;
    AudioProcessingDiagnostics diagnostics = {};
    std::array<int16_t, 11520> render = {};
    std::array<int16_t, 5760> mic = {};
    std::array<int16_t, 5760> actual = {};
    AudioProcessingPcmInput reference = {};
    AudioProcessingCaptureInput input = {};
    AudioProcessingPcmOutput output = {};
    bool passed = true;
    int rate = 0;
    int block = 0;
    size_t index = 0;
    for (index = 0; index < 4 && passed; ++index) {
        rate = rates[index];
        config = test_config(1);
        config.diagnostics_enabled = 1;
        config.pcm.sample_rate = rate;
        config.pcm.max_samples_per_channel = rate * 12 / 100;
        reference = {render.data(), config.pcm.max_samples_per_channel, rate, 2, 0};
        input.pcm = {mic.data(), config.pcm.max_samples_per_channel, rate, 1, 60000};
        output = {actual.data(), actual.size(), 0, 0, 0, 0, AUDIO_PROCESSING_MODE_INVALID};
        passed = audio_processing_create(&config, &handle) == MEDIA_OK &&
                 audio_processing_submit_render(handle, &reference) == MEDIA_OK &&
                 audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics) == MEDIA_OK &&
                 diagnostics.block_count == 12 && output.pts_us == 60000;
        for (block = 0; block < 12 && passed; ++block) passed = diagnostics.blocks[block].valid == 1;
        audio_processing_destroy(handle);
        handle = nullptr;
    }
    REQUIRE(passed);
    return true;
}

/** @brief 诊断模式必须安装真实检测器，返回有限的0到1分数；旁路不能沿用旧分数。 */
static bool residual_echo_detector_reports_and_clears_score()
{
    AudioProcessingConfig config = test_config(1);
    AudioProcessingHandle *handle = nullptr;
    AudioProcessingDiagnostics diagnostics = {};
    std::array<int16_t, 1920> render = {};
    std::array<int16_t, 960> mic = {};
    std::array<int16_t, 960> actual = {};
    AudioProcessingPcmInput reference = {render.data(), 960, 48000, 2, 0};
    AudioProcessingCaptureInput input = {{mic.data(), 960, 48000, 1, 0}};
    AudioProcessingPcmOutput output = {actual.data(), actual.size(), 0, 0, 0, 0, AUDIO_PROCESSING_MODE_INVALID};
    MediaResult result = MEDIA_ERR;
    bool passed = false;
    size_t index = 0;

    config.diagnostics_enabled = 1;
    for (index = 0; index < mic.size(); ++index) {
        mic[index] = static_cast<int16_t>(index % 47 * 100 - 2300);
        render[index * 2] = mic[index];
        render[index * 2 + 1] = mic[index];
    }
    result = audio_processing_create(&config, &handle);
    if (result == MEDIA_OK) result = audio_processing_submit_render(handle, &reference);
    if (result == MEDIA_OK)
        result = audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics);
    passed = result == MEDIA_OK && diagnostics.metrics.residual_echo.valid == 1 &&
        std::isfinite(diagnostics.metrics.residual_echo.value) &&
        diagnostics.metrics.residual_echo.value >= 0.0 && diagnostics.metrics.residual_echo.value <= 1.0;
    if (passed) passed = audio_processing_reset(handle) == MEDIA_OK &&
        audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics) == MEDIA_OK &&
        output.mode == AUDIO_PROCESSING_MODE_BYPASS_NO_REFERENCE && diagnostics.metrics.residual_echo.valid == 0;
    if (passed) passed = audio_processing_submit_render(handle, &reference) == MEDIA_OK &&
        audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics) == MEDIA_OK &&
        diagnostics.metrics.residual_echo.valid == 1;
    if (passed) passed = audio_processing_set_aec_enabled(handle, 0) == MEDIA_OK &&
        audio_processing_process_capture_diagnostics(handle, &input, &output, &diagnostics) == MEDIA_OK &&
        diagnostics.metrics.residual_echo.valid == 0 && diagnostics.metrics.sampled_us == 0;
    audio_processing_destroy(handle);
    REQUIRE(passed);
    return true;
}

/** @brief 返回非零代表公共接口契约测试失败，不能被 NDEBUG 禁用。 */
int main()
{
    struct TestCase { const char *name; bool (*run)(); };
    const TestCase tests[] = {
        {"residual echo detector/score and bypass", residual_echo_detector_reports_and_clears_score},
        {"diagnostics/bypass validity", diagnostics_bypass_is_explicit},
        {"diagnostics/linear blocks and reset", diagnostics_export_all_blocks},
        {"diagnostics/rates and 120ms limit", diagnostics_support_rate_and_length_limits},
        {"immediate render without capture", render_is_processed_without_capture},
        {"internal delay/synthetic echo reduction", internal_estimator_reduces_synthetic_echo},
        {"disabled bypass", bypass_preserves_pcm},
        {"20 ms AEC blocks", aec_processes_render_blocks},
        {"strict configuration", invalid_configuration_is_rejected},
        {"strict PCM validation", malformed_frames_are_rejected},
        {"switch/reset/in-place", switching_and_reset_clear_reference},
        {"reference timeout/restart", reference_timeout_requires_fresh_history},
        {"16-format real APM matrix", format_matrix_uses_real_apm},
        {"10/20/120 ms and AEC in-place", variable_frame_lengths_preserve_metadata},
        {"independent instances/concurrency", instances_and_threads_are_isolated}
    };
    size_t index = 0;
    for (index = 0; index < sizeof(tests) / sizeof(tests[0]); ++index) {
        if (!tests[index].run())
            return EXIT_FAILURE;
        std::printf("[OK] %s\n", tests[index].name);
    }
    std::printf("[OK] audio processing contracts passed; acoustic quality NOT validated\n");
    return EXIT_SUCCESS;
}
