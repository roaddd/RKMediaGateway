/** @file duplexOptions.h
 * @brief 独立录放工具的配置与预检；不依赖 APM、ALSA 或网关配置。
 */
#ifndef RKMGW_DUPLEX_OPTIONS_H
#define RKMGW_DUPLEX_OPTIONS_H

#include "commonDef.h"
#include <cstdint>
#include <string>

namespace rkmedia_test {

/** @brief 独立录放模式，AEC可选，不连接正式网关。 */
enum class DuplexMode { Duplex, Capture, Playback };

/** @brief 命令行配置；默认值仅由工具提供，不修改业务模块的参数校验策略。 */
struct DuplexOptions {
    DuplexMode mode = DuplexMode::Duplex; /* 默认同时录放，非同一次硬件 trigger。 */
    std::string input;                  /* 已完成声道转换和音量处理的交错 S16_LE 裸 PCM。 */
    std::string output_dir;             /* 必须不存在；父目录须存在，避免覆盖旧实验。 */
    std::string capture_device = "hw:0,0";  /* 直接采集硬件，不隐式选择有声通道。 */
    std::string playback_device = "hw:0,0"; /* 直接播放硬件；路由通过 amixer 显式设置。 */
    int sample_rate = 48000;            /* 两方向共同采样率。 */
    int capture_channels = 2;           /* 原始采集所有配置声道，包括静音声道。 */
    int playback_channels = 2;          /* 输入文件与实际播放参考的声道数。 */
    int duration_seconds = 10;          /* 播放/单独采集时长，1～300 秒，不循环补齐素材。 */
    int mic_channel = 0;                /* 从原始采集提取的有效MIC声道，0起始；处理后固定单声道。 */
    bool aec_enabled = false;            /* 默认直通对照，开启后只启用AEC，不启用NS/AGC。 */
    bool diagnostics = false;           /* 显式导出算法指标及16kHz线性中间输出，不改变NS/AGC设置。 */
    bool validate_only = false;        /* 只校验参数和文件，不打开设备、不创建输出。 */
    bool help = false;                 /* 打印用法后正常退出。 */
};

/**
 * @description: 解析并严格校验命令行、PCM 长度、容器误用和输出目录。
 * @param argc/argv main 原始参数；不接受重复选项或未知选项。
 * @param options 输出有效配置。
 * @return MEDIA_OK 成功；失败时打印错误并返回工程错误码。
 */
MediaResult parseOptions(int argc, char **argv, DuplexOptions *options);

/** @brief 打印参数说明；不会播放或访问声卡。 */
void printUsage();

/** @brief 返回稳定的模式名称，供日志和结果文件使用。 */
const char *modeName(DuplexMode mode);

/** @brief 用真实 Capture/Playback/APM 完成本地对照实验，不访问正式网关。 */
MediaResult runDuplexTest(const DuplexOptions &options);

} // namespace rkmedia_test
#endif
