/** @file main.cpp
 * @brief 独立 Mic/软件参考/AEC 对照入口，不包含网络与编码器。
 */
#include "duplexOptions.h"

#include <cstdio>
#include <exception>
#include <new>

/** @brief 把工程错误码转换为进程退出码；所有失败保留可见日志。 */
int main(int argc, char **argv)
{
    rkmedia_test::DuplexOptions options = {};
    MediaResult result = MEDIA_OK;

    try {
        result = rkmedia_test::parseOptions(argc, argv, &options);
        if (result != MEDIA_OK) return 1;
        if (options.help) { rkmedia_test::printUsage(); return 0; }
        std::printf("[INFO] mode=%s aec=%s rate=%d capture_channels=%d playback_channels=%d duration=%ds diagnostics=%s\n",
                    rkmedia_test::modeName(options.mode), options.aec_enabled ? "on" : "off", options.sample_rate,
                    options.capture_channels, options.playback_channels, options.duration_seconds,
                    options.diagnostics ? "on" : "off");
        std::fflush(stdout);
        if (options.validate_only) {
            std::puts("[OK] validation only: no audio devices opened, no output created");
            return 0;
        }
        result = rkmedia_test::runDuplexTest(options);
        if (result != MEDIA_OK) {
            std::fprintf(stderr, "[ERROR] recording is NOT a clean baseline: result=%d; keep artifacts for diagnosis\n", result);
            return 1;
        }
    } catch (const std::bad_alloc &) {
        std::fprintf(stderr, "[ERROR] duplex test: memory allocation failed\n");
        return 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "[ERROR] duplex test: %s\n", error.what());
        return 1;
    }
    std::puts("[OK] recording completed; inspect PCM and timing before accepting mic/ref or AEC quality");
    return 0;
}
