/** @file duplexSession.cpp
 * @brief 真实 ALSA 录放验证，复用业务采集/播放模块，不接入正式网关或 APM。
 */
#include "duplexOptions.h"
#include "duplexRecorder.h"
#include "audioCapture.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <exception>
#include <thread>
#include <vector>

namespace rkmedia_test {
namespace {

volatile std::sig_atomic_t interrupted = 0; /* 信号处理器仅置位，不调用日志、锁或 ALSA。 */

/** @brief SIGINT/SIGTERM 只请求停止，清理由原运行线程完成。 */
void handleSignal(int signal)
{
    (void)signal;
    interrupted = 1;
}

/** @brief 统一使用本机稳态时钟记录调用时间，不冒充硬件时间戳。 */
uint64_t nowUs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

/** @brief 一个实验拥有全部设备及工作线程，异常路径也先停线程再释放资源。 */
class DuplexSession {
public:
    explicit DuplexSession(const DuplexOptions &options) : options_(options) {}
    ~DuplexSession();
    /** @brief 初始化、运行、检查并归档；退出码不代替声学质量人工验收。 */
    MediaResult execute();

private:
    /** @brief 打开真实设备并校验实际格式；不悄悄修改采样率或周期。 */
    MediaResult initialize();
    /** @brief 预读将播放的全部素材，避免输入文件 IO 阻塞播放实时路径。 */
    MediaResult loadPlayback();
    /** @brief 播放线程：只归档 ALSA 已接收的 PCM 前缀，检测不连续后停止。 */
    void playbackMain();
    /** @brief 采集主线程：保存所有声道，双工时额外录到排空播放后 200ms。 */
    MediaResult captureMain();
    /** @brief 保留首个失败原因并通知另一个方向在下一次 IO 边界停止。 */
    void fail(MediaResult result, const char *operation);
    /** @brief 保存解释 PCM/CSV 必需的格式、计数和最终结果。 */
    MediaResult writeSummary();

    /* 实验资源；设备只由所属音频线程操作，主线程在 join 后关闭播放设备。 */
    const DuplexOptions &options_;
    rkmedia::AudioPlayback playback_ = {};
    AudioCaptureCtx capture_ = {};
    DuplexRecorder recorder_ = {};
    std::vector<int16_t> source_ = {}; /* 最多约 55MiB（48k 双声道 300s），运行前一次分配。 */
    std::thread playback_thread_ = {};

    /* 跨线程状态；没有按 PTS 配对，也不声称两个 PCM 同一次硬件 trigger。 */
    std::atomic<int> result_{MEDIA_OK};
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> playback_done_us_{0};

    /* 各自所属线程更新；join 后主线程读取，不在运行中做不安全的统计快照。 */
    uint64_t capture_frames_ = 0;
    uint64_t render_frames_ = 0;
    uint64_t capture_xruns_ = 0;
    uint64_t playback_xruns_ = 0;
    uint64_t run_begin_us_ = 0;
    uint64_t run_end_us_ = 0;
    bool output_opened_ = false;
};

DuplexSession::~DuplexSession()
{
    stop_.store(true);
    if (playback_thread_.joinable()) playback_thread_.join();
    recorder_.finish();
    playback_.deinit();
    audio_capture_deinit(&capture_);
}

void DuplexSession::fail(MediaResult result, const char *operation)
{
    int expected = MEDIA_OK;

    result_.compare_exchange_strong(expected, result);
    stop_.store(true);
    std::fprintf(stderr, "[ERROR] %s failed: result=%d\n", operation, result);
}

MediaResult DuplexSession::loadPlayback()
{
    FILE *input = NULL;
    size_t count = static_cast<size_t>(options_.sample_rate) * options_.playback_channels * options_.duration_seconds;
    size_t actual = 0;
    int close_result = 0;

    if (options_.mode == DuplexMode::Capture) return MEDIA_OK;
    source_.resize(count);
    input = std::fopen(options_.input.c_str(), "rb");
    if (input == NULL) {
        std::fprintf(stderr, "[ERROR] open playback PCM failed\n");
        return MEDIA_ERR;
    }
    actual = std::fread(source_.data(), sizeof(int16_t), count, input);
    close_result = std::fclose(input);
    if (actual != count || close_result != 0) {
        std::fprintf(stderr, "[ERROR] playback PCM read failed or changed after preflight\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

MediaResult DuplexSession::initialize()
{
    rkmedia::AudioPlaybackConfig playback_config = {
        options_.playback_device.c_str(), options_.sample_rate, options_.playback_channels,
        rkmedia::AUDIO_PLAYBACK_SAMPLE_FORMAT_S16_LE, options_.sample_rate / 50, 4, 2
    };
    rkmedia::AudioPlaybackConfig actual_playback = {};
    AudioCaptureConfig capture_config = {};
    MediaResult result = MEDIA_OK;

    result = loadPlayback();
    if (result != MEDIA_OK) return result;
    result = recorder_.open(options_);
    if (result != MEDIA_OK) return result;
    output_opened_ = true;
    if (options_.mode != DuplexMode::Capture) {
        result = playback_.init(&playback_config);
        if (result != MEDIA_OK) return result;
        result = playback_.getConfig(&actual_playback);
        if (result != MEDIA_OK) return result;
        if (actual_playback.period_frames != options_.sample_rate / 50) {
            std::fprintf(stderr, "[ERROR] playback changed the requested 20ms period\n");
            return MEDIA_ERR_UNSUPPORTED;
        }
    }
    if (options_.mode != DuplexMode::Playback) {
        capture_config.device_name = options_.capture_device.c_str();
        capture_config.sample_rate = options_.sample_rate;
        capture_config.channels = options_.capture_channels;
        capture_config.format = AUDIO_SAMPLE_FORMAT_S16LE;
        capture_config.period_frames = options_.sample_rate / 50;
        capture_config.buffer_periods = 4;
        /* 不隐藏修改 Mixer，避免试验覆盖运行中配置；README 明确设置和回读命令。 */
        capture_config.mixer.enabled = 0;
        if (audio_capture_init(&capture_, &capture_config) != 0) {
            std::fprintf(stderr, "[ERROR] initialize capture failed\n");
            return MEDIA_ERR;
        }
        if (capture_.config.sample_rate != options_.sample_rate ||
            capture_.config.period_frames != options_.sample_rate / 50) {
            std::fprintf(stderr, "[ERROR] capture changed requested sample rate or 20ms period\n");
            return MEDIA_ERR_UNSUPPORTED;
        }
    }
    return MEDIA_OK;
}

void DuplexSession::playbackMain()
{
    DuplexRecord record = {};
    rkmedia::AudioPlaybackStats stats = {};
    MediaResult write_result = MEDIA_OK;
    MediaResult result = MEDIA_OK;
    size_t offset = 0;
    size_t frames = static_cast<size_t>(options_.sample_rate / 50);
    size_t step = frames * options_.playback_channels;
    uint64_t previous_total = 0;
    uint64_t accepted = 0;

    try {
        for (; offset < source_.size() && !stop_.load() && !interrupted; offset += step) {
            record = {};
            record.render = true;
            record.channels = options_.playback_channels;
            record.first_sample_index = render_frames_;
            record.call_begin_us = nowUs();
            write_result = playback_.write(source_.data() + offset, frames);
            record.call_end_us = nowUs();
            result = playback_.getStats(&stats);
            if (result != MEDIA_OK) { fail(result, "playback stats"); break; }
            accepted = stats.written_frames - previous_total;
            previous_total = stats.written_frames;
            if (accepted > frames) { fail(MEDIA_ERR, "invalid accepted frame count"); break; }
            record.frames = static_cast<int>(accepted);
            record.xruns = stats.xrun_count;
            playback_xruns_ = stats.xrun_count;
            result = playback_.getTiming(&record.playback);
            /* 先保留已经成功交付的前缀，再报告写入/查询错误，不能归档尚未提交的尾部。 */
            std::memcpy(record.samples.data(), source_.data() + offset,
                        static_cast<size_t>(accepted) * options_.playback_channels * sizeof(int16_t));
            render_frames_ += accepted;
            if (recorder_.submit(record) != MEDIA_OK) { fail(MEDIA_ERR, "archive playback"); break; }
            if (write_result != MEDIA_OK) { fail(write_result, "playback write"); break; }
            if (result != MEDIA_OK) { fail(result, "playback timing"); break; }
            if (playback_xruns_ != 0 || record.playback.state == rkmedia::AUDIO_PLAYBACK_STATE_XRUN ||
                record.playback.state == rkmedia::AUDIO_PLAYBACK_STATE_SUSPENDED) {
                fail(MEDIA_ERR, "playback discontinuity"); break;
            }
            if ((record.playback.state != rkmedia::AUDIO_PLAYBACK_STATE_PREPARED &&
                 record.playback.state != rkmedia::AUDIO_PLAYBACK_STATE_RUNNING) ||
                (record.playback.state == rkmedia::AUDIO_PLAYBACK_STATE_RUNNING && !record.playback.delay_valid)) {
                fail(MEDIA_ERR, "unexpected playback timing state"); break;
            }
        }
        /* 完整正常结束才排空；中断/错误直接交给 deinit 丢弃尾部，不无限等待 drain。 */
        if (!stop_.load() && !interrupted) {
            result = playback_.drain();
            if (result != MEDIA_OK) fail(result, "playback drain");
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "[ERROR] playback thread exception: %s\n", error.what());
        fail(MEDIA_ERR, "playback exception");
    }
    playback_done_us_.store(nowUs());
}

MediaResult DuplexSession::captureMain()
{
    AudioCaptureFrame frame = {};
    DuplexRecord record = {};
    MediaResult result = MEDIA_OK;
    uint64_t target_frames = static_cast<uint64_t>(options_.sample_rate) * options_.duration_seconds;
    uint64_t done = 0;
    uint64_t deadline = run_begin_us_ + static_cast<uint64_t>(options_.duration_seconds + 10) * 1000000ULL;

    while (!stop_.load() && !interrupted) {
        record = {};
        record.call_begin_us = nowUs();
        if (audio_capture_read_frame(&capture_, &frame) != 0) {
            std::fprintf(stderr, "[ERROR] read capture frame failed\n");
            return MEDIA_ERR;
        }
        record.call_end_us = nowUs();
        if (frame.channels != options_.capture_channels || frame.sample_rate != options_.sample_rate ||
            frame.samples_per_channel != options_.sample_rate / 50 ||
            frame.size != static_cast<size_t>(frame.samples_per_channel * frame.channels) * sizeof(int16_t) ||
            frame.size > record.samples.size() * sizeof(int16_t)) {
            std::fprintf(stderr, "[ERROR] capture returned unexpected PCM format\n");
            return MEDIA_ERR;
        }
        record.first_sample_index = capture_frames_;
        record.frames = frame.samples_per_channel;
        record.channels = frame.channels;
        record.pts_us = frame.pts_us;
        record.interval_us = frame.capture_interval_us;
        record.xruns = frame.xrun_count;
        capture_xruns_ = frame.xrun_count;
        /* 立即复制借用的 period 缓冲，后续 read 不会修改已经入队的录音。 */
        std::memcpy(record.samples.data(), frame.data, frame.size);
        result = recorder_.submit(record);
        if (result != MEDIA_OK) return result;
        capture_frames_ += static_cast<uint64_t>(frame.samples_per_channel);
        if (capture_xruns_ != 0) {
            std::fprintf(stderr, "[ERROR] capture XRUN: sample timeline is discontinuous\n");
            return MEDIA_ERR;
        }
        if (options_.mode == DuplexMode::Capture && capture_frames_ >= target_frames) break;
        done = playback_done_us_.load();
        if (options_.mode == DuplexMode::Duplex && done != 0 && record.call_end_us >= done + 200000ULL) break;
        if (record.call_end_us > deadline) {
            std::fprintf(stderr, "[ERROR] capture exceeded expected playback window\n");
            return MEDIA_ERR_TIMEOUT;
        }
    }
    return MEDIA_OK;
}

MediaResult DuplexSession::writeSummary()
{
    FILE *file = NULL;
    std::string path = options_.output_dir + "/summary.txt";
    int printed = 0;
    int closed = 0;

    if (!output_opened_) return MEDIA_OK;
    file = std::fopen(path.c_str(), "wx");
    if (file == NULL) {
        std::fprintf(stderr, "[ERROR] create summary failed\n");
        return MEDIA_ERR;
    }
    printed = std::fprintf(file,
        "mode=%s\naec=off\nformat=S16_LE_interleaved\nsample_rate=%d\ncapture_channels=%d\n"
        "playback_channels=%d\nrequested_duration_seconds=%d\nperiod_frames=%d\nbuffer_periods=4\n"
        "playback_start_threshold_periods=2\nrun_begin_us=%llu\nrun_end_us=%llu\n"
        "capture_frames=%llu\nrender_accepted_frames=%llu\ncapture_xruns=%llu\nplayback_xruns=%llu\n"
        "interrupted=%d\nresult=%d\n"
        "reference=ALSA_accepted_PCM_not_physical_loopback\n"
        "capture_pts=software_sample_counter_not_hardware_ADC_timestamp\n"
        "start=independent_playback_and_capture_not_atomic_hardware_trigger\n"
        "quality=manual_inspection_required_even_when_result_is_zero\n",
        modeName(options_.mode), options_.sample_rate, options_.capture_channels, options_.playback_channels,
        options_.duration_seconds, options_.sample_rate / 50,
        static_cast<unsigned long long>(run_begin_us_), static_cast<unsigned long long>(run_end_us_),
        static_cast<unsigned long long>(capture_frames_), static_cast<unsigned long long>(render_frames_),
        static_cast<unsigned long long>(capture_xruns_), static_cast<unsigned long long>(playback_xruns_),
        interrupted ? 1 : 0, result_.load());
    closed = std::fclose(file);
    if (printed < 0 || closed != 0) {
        std::fprintf(stderr, "[ERROR] write/close summary failed\n");
        return MEDIA_ERR;
    }
    return MEDIA_OK;
}

MediaResult DuplexSession::execute()
{
    MediaResult result = MEDIA_OK;

    /* 先完成素材预读、独占结果目录和实际格式校验；失败时不启动任何音频线程。 */
    result = initialize();
    if (result != MEDIA_OK) fail(result, "initialize experiment");
    else {
        run_begin_us_ = nowUs();
        /* 双工只让播放独立运行，采集留在调用线程；两者不共用 read/write 的阻塞点。 */
        if (options_.mode == DuplexMode::Duplex) {
            playback_thread_ = std::thread(&DuplexSession::playbackMain, this);
            result = captureMain();
            if (result != MEDIA_OK) fail(result, "capture");
        } else if (options_.mode == DuplexMode::Capture) {
            result = captureMain();
            if (result != MEDIA_OK) fail(result, "capture");
        } else playbackMain();
    }
    if (interrupted) fail(MEDIA_ERR_STOPPED, "interrupted experiment");
    /* 停止生产之后再排空录音队列，避免文件已关闭但生产者还在提交参考。 */
    if (playback_thread_.joinable()) playback_thread_.join();
    if (interrupted && result_.load() == MEDIA_OK) fail(MEDIA_ERR_STOPPED, "interrupted experiment");
    run_end_us_ = nowUs();
    result = playback_.deinit();
    if (result != MEDIA_OK) fail(result, "close playback");
    audio_capture_deinit(&capture_);
    result = recorder_.finish();
    if (result != MEDIA_OK) fail(result, "finish recording");
    result = writeSummary();
    if (result != MEDIA_OK) fail(result, "summary");
    std::printf("[INFO] captured_frames=%llu render_accepted_frames=%llu capture_xruns=%llu playback_xruns=%llu\n",
        static_cast<unsigned long long>(capture_frames_), static_cast<unsigned long long>(render_frames_),
        static_cast<unsigned long long>(capture_xruns_), static_cast<unsigned long long>(playback_xruns_));
    return static_cast<MediaResult>(result_.load());
}
} // namespace

MediaResult runDuplexTest(const DuplexOptions &options)
{
    DuplexSession session(options);
    void (*old_int)(int) = std::signal(SIGINT, handleSignal);
    void (*old_term)(int) = std::signal(SIGTERM, handleSignal);
    MediaResult result = MEDIA_OK;

    interrupted = 0;
    try { result = session.execute(); }
    catch (...) {
        std::signal(SIGINT, old_int);
        std::signal(SIGTERM, old_term);
        throw;
    }
    std::signal(SIGINT, old_int);
    std::signal(SIGTERM, old_term);
    return result;
}
} // namespace rkmedia_test
