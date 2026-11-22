/** @file duplexOptions.cpp
 * @brief 录放工具的无设备预检，拒绝错误格式和覆盖旧结果。
 */
#include "duplexOptions.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sys/stat.h>

namespace rkmedia_test {

/** @brief 严格读取十进制整数，不接受空串、小数或尾随字符。 */
static MediaResult parseInteger(const char *text, int minimum, int maximum, int *value)
{
    char *end = NULL;
    long parsed = 0;

    errno = 0;
    parsed = std::strtol(text, &end, 10);
    if (text[0] == '\0' || errno != 0 || *end != '\0' || parsed < minimum || parsed > maximum) {
        std::fprintf(stderr, "[ERROR] invalid integer '%s': expected %d..%d\n", text, minimum, maximum);
        return MEDIA_ERR_INVALID_PARAM;
    }
    *value = static_cast<int>(parsed);
    return MEDIA_OK;
}

/** @brief 检查裸 PCM 是否覆盖测试时长；不读取整个文件到内存。 */
static MediaResult validateInput(const DuplexOptions &options)
{
    struct stat status = {};
    uint64_t bytes = 0;
    uint64_t block_bytes = 0;
    uint64_t required_bytes = 0;
    unsigned char signature[4] = {};
    FILE *file = NULL;
    size_t read_count = 0;
    int close_result = 0;

    if (options.mode == DuplexMode::Capture) {
        return MEDIA_OK;
    }
    if (options.input.empty() || stat(options.input.c_str(), &status) != 0 || !S_ISREG(status.st_mode)) {
        std::fprintf(stderr, "[ERROR] --input must be a readable regular raw PCM file\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    bytes = static_cast<uint64_t>(status.st_size);
    block_bytes = static_cast<uint64_t>(options.sample_rate / 50) * options.playback_channels * 2;
    required_bytes = static_cast<uint64_t>(options.sample_rate) * options.playback_channels * 2 *
                     options.duration_seconds;
    if (bytes < required_bytes || bytes % block_bytes != 0) {
        std::fprintf(stderr, "[ERROR] raw PCM length=%llu required>=%llu, must contain whole 20ms blocks\n",
                     static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(required_bytes));
        return MEDIA_ERR_INVALID_PARAM;
    }
    file = std::fopen(options.input.c_str(), "rb");
    if (file == NULL) {
        std::fprintf(stderr, "[ERROR] open input: %s\n", std::strerror(errno));
        return MEDIA_ERR;
    }
    read_count = std::fread(signature, 1, sizeof(signature), file);
    close_result = std::fclose(file);
    if (read_count != sizeof(signature) || close_result != 0) {
        std::fprintf(stderr, "[ERROR] read/close input failed\n");
        return MEDIA_ERR;
    }
    if (std::memcmp(signature, "RIFF", 4) == 0 || std::memcmp(signature, "RF64", 4) == 0 ||
        std::memcmp(signature, "OggS", 4) == 0) {
        std::fprintf(stderr, "[ERROR] input looks like a container; convert to raw S16_LE PCM first\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    return MEDIA_OK;
}

/** @brief 输出可直接执行的帮助，区分AEC关闭直通与内部延迟估计模式。 */
void printUsage()
{
    std::puts("audio_processing_duplex_test --output-dir NEW_DIR [options]\n"
              "  --mode duplex|capture|playback     default duplex\n"
              "  --aec on|off                     default off; AEC3 internal delay estimator\n"
              "  --diagnostics                    export AEC metrics and 16kHz mono float linear output\n"
              "  --mic-channel N                  0-based valid MIC channel, default 0; output mono\n"
              "  --input FILE                      raw interleaved S16_LE; required for playback\n"
              "  --duration SECONDS                1..300, default 10; no file looping\n"
              "  --rate HZ                         8000/16000/32000/48000, default 48000\n"
              "  --capture-channels N              1 or 2, default 2\n"
              "  --playback-channels N             1 or 2, default 2\n"
              "  --capture-device PCM              default hw:0,0\n"
              "  --playback-device PCM             default hw:0,0\n"
              "  --validate-only                   no device access or output creation\n"
              "  --help                            display this help\n"
              "20ms period, 4 buffer periods, playback starts at 2 periods.\n"
              "Duplex captures until playback drain + 200ms. Configure mixer routes first.\n"
              "Reference means ALSA-accepted PCM, NOT verified physical speaker output.");
    std::puts("Diagnostics require the patched APM 2.1 SDK/runtime; validation-only does not initialize APM.");
}

/** @brief 配置、摘要和终端使用同一模式名称。 */
const char *modeName(DuplexMode mode)
{
    if (mode == DuplexMode::Capture) return "capture";
    if (mode == DuplexMode::Playback) return "playback";
    return "duplex";
}

MediaResult parseOptions(int argc, char **argv, DuplexOptions *options)
{
    std::set<std::string> seen = {};
    std::string key = {};
    std::string value = {};
    struct stat status = {};
    std::string parent = {};
    size_t slash = std::string::npos;
    MediaResult result = MEDIA_OK;
    int index = 1;

    if (options == NULL) {
        std::fprintf(stderr, "[ERROR] options output is NULL\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    for (; index < argc; ++index) {
        key = argv[index];
        if (!seen.insert(key).second) {
            std::fprintf(stderr, "[ERROR] repeated option: %s\n", key.c_str());
            return MEDIA_ERR_INVALID_PARAM;
        }
        if (key == "--help") { options->help = true; continue; }
        if (key == "--validate-only") { options->validate_only = true; continue; }
        if (key == "--diagnostics") { options->diagnostics = true; continue; }
        if (index + 1 >= argc) {
            std::fprintf(stderr, "[ERROR] missing option value: %s\n", key.c_str());
            return MEDIA_ERR_INVALID_PARAM;
        }
        value = argv[++index];
        if (key == "--input") options->input = value;
        else if (key == "--output-dir") options->output_dir = value;
        else if (key == "--capture-device") options->capture_device = value;
        else if (key == "--playback-device") options->playback_device = value;
        else if (key == "--duration") result = parseInteger(value.c_str(), 1, 300, &options->duration_seconds);
        else if (key == "--rate") result = parseInteger(value.c_str(), 8000, 48000, &options->sample_rate);
        else if (key == "--capture-channels") result = parseInteger(value.c_str(), 1, 2, &options->capture_channels);
        else if (key == "--playback-channels") result = parseInteger(value.c_str(), 1, 2, &options->playback_channels);
        else if (key == "--mic-channel") result = parseInteger(value.c_str(), 0, 1, &options->mic_channel);
        else if (key == "--aec") {
            if (value == "on") options->aec_enabled = true;
            else if (value == "off") options->aec_enabled = false;
            else result = MEDIA_ERR_INVALID_PARAM;
        }
        else if (key == "--mode") {
            if (value == "duplex") options->mode = DuplexMode::Duplex;
            else if (value == "capture") options->mode = DuplexMode::Capture;
            else if (value == "playback") options->mode = DuplexMode::Playback;
            else result = MEDIA_ERR_INVALID_PARAM;
        } else {
            std::fprintf(stderr, "[ERROR] unknown option: %s\n", key.c_str());
            return MEDIA_ERR_INVALID_PARAM;
        }
        if (result != MEDIA_OK || value.empty()) {
            std::fprintf(stderr, "[ERROR] invalid option: %s=%s\n", key.c_str(), value.c_str());
            return MEDIA_ERR_INVALID_PARAM;
        }
    }
    if (options->help) return MEDIA_OK;
    if (options->mic_channel >= options->capture_channels ||
        (options->mode == DuplexMode::Playback && (options->aec_enabled || options->diagnostics))) {
        std::fprintf(stderr, "[ERROR] invalid MIC channel or AEC/diagnostics requested without capture\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (options->sample_rate != 8000 && options->sample_rate != 16000 &&
        options->sample_rate != 32000 && options->sample_rate != 48000) {
        std::fprintf(stderr, "[ERROR] unsupported sample rate\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    /* 预检不创建目录。真正执行时再原子 mkdir，避免校验与创建之间覆盖旧实验。 */
    slash = options->output_dir.find_last_of('/');
    parent = slash == std::string::npos ? "." : options->output_dir.substr(0, slash);
    if (parent.empty()) parent = "/";
    errno = 0;
    if (options->output_dir.empty() || lstat(options->output_dir.c_str(), &status) == 0 || errno != ENOENT) {
        std::fprintf(stderr, "[ERROR] --output-dir must not exist (including symbolic links)\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    if (stat(parent.c_str(), &status) != 0 || !S_ISDIR(status.st_mode)) {
        std::fprintf(stderr, "[ERROR] output parent directory does not exist\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    return validateInput(*options);
}
} // namespace rkmedia_test
