/**
 * @file gateway_config_test.cpp
 * @brief 通过完整配置准备接口验证 WebRTC 输出绑定，不启动硬件或网络。
 */
#include "defValue.h"
#include "mediaGatewayConfig.h"

#include <cstdio>
#include <cstring>

/** @brief 高清档准备结束后只能启用主码流，且调用者的原始配置保持不变。 */
static int test_hd_binding(const char *path)
{
    MediaGatewayConfig source = {};
    MediaGatewayConfig prepared = {};
    int result = MEDIA_OK;

    result = def_value_init(path);
    if (result != MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] cannot load test configuration\n");
        return 1;
    }
    def_value_get_media_gateway_config(&source);
    source.output.webrtc_video.active_profile = MEDIA_GATEWAY_WEBRTC_QUALITY_HD;

    /* 必须走初始化使用的完整流程，不能只测试早期的档位解析函数。 */
    result = media_gateway_prepare_config(&prepared, &source);
    if (result != MEDIA_OK || prepared.output.webrtc_video.selected_stream_index != 0 ||
        !prepared.video.streams[0].enable_webrtc || prepared.video.streams[1].enable_webrtc)
    {
        std::fprintf(stderr, "[FAIL] HD binding lost after configuration preparation: result=%d selected=%d main=%d sub=%d\n",
                     result, prepared.output.webrtc_video.selected_stream_index,
                     prepared.video.streams[0].enable_webrtc, prepared.video.streams[1].enable_webrtc);
        return 1;
    }
    if (source.video.streams[0].enable_webrtc || source.video.streams[1].enable_webrtc)
    {
        std::fprintf(stderr, "[FAIL] configuration preparation changed caller input\n");
        return 1;
    }
    std::puts("[PASS] HD binding survives complete configuration preparation");
    return 0;
}

/** @brief 流畅档切换后只启用子码流，重复准备或原地准备不改变结果。 */
static int test_smooth_binding(const char *path)
{
    MediaGatewayConfig source = {};
    MediaGatewayConfig prepared = {};
    int result = MEDIA_OK;

    if (def_value_init(path) != MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] cannot load smooth test configuration\n");
        return 1;
    }
    def_value_get_media_gateway_config(&source);
    source.output.webrtc_video.active_profile = MEDIA_GATEWAY_WEBRTC_QUALITY_SMOOTH;
    std::snprintf(source.video.streams[1].webrtc.name, sizeof(source.video.streams[1].webrtc.name), "custom-sub-output");
    source.video.streams[0].enable_webrtc = 1; /* 模拟上一档位留下的旧派生标志。 */
    result = media_gateway_prepare_config(&prepared, &source);
    if (result != MEDIA_OK || prepared.output.webrtc_video.selected_stream_index != 1 ||
        prepared.video.streams[0].enable_webrtc || !prepared.video.streams[1].enable_webrtc ||
        std::strcmp(prepared.video.streams[1].webrtc.name, "custom-sub-output") != 0)
    {
        std::fprintf(stderr, "[FAIL] smooth profile did not exclusively bind sub stream\n");
        return 1;
    }
    result = media_gateway_prepare_config(&prepared, &prepared);
    if (result != MEDIA_OK || prepared.output.webrtc_video.selected_stream_index != 1 ||
        prepared.video.streams[0].enable_webrtc || !prepared.video.streams[1].enable_webrtc ||
        std::strcmp(prepared.video.streams[1].webrtc.name, "custom-sub-output") != 0)
    {
        std::fprintf(stderr, "[FAIL] in-place preparation changed smooth binding: result=%d selected=%d main=%d sub=%d\n",
                     result, prepared.output.webrtc_video.selected_stream_index,
                     prepared.video.streams[0].enable_webrtc, prepared.video.streams[1].enable_webrtc);
        return 1;
    }
    std::puts("[PASS] smooth binding survives repeated and in-place preparation");
    return 0;
}

/** @brief 总开关关闭时必须清理全部旧派生标志，不创建任何 WebRTC 输出。 */
static int test_disabled_binding(const char *path)
{
    MediaGatewayConfig source = {};
    MediaGatewayConfig prepared = {};

    if (def_value_init(path) != MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] cannot load disabled test configuration\n");
        return 1;
    }
    def_value_get_media_gateway_config(&source);
    source.output.switches.enable_webrtc = 0;
    source.video.streams[0].enable_webrtc = 1;
    source.video.streams[1].enable_webrtc = 1;
    if (media_gateway_prepare_config(&prepared, &source) != MEDIA_OK ||
        prepared.output.webrtc_video.selected_stream_index != -1 ||
        prepared.video.streams[0].enable_webrtc || prepared.video.streams[1].enable_webrtc)
    {
        std::fprintf(stderr, "[FAIL] disabled WebRTC retained stale bindings\n");
        return 1;
    }
    std::puts("[PASS] disabled WebRTC clears all derived stream bindings");
    return 0;
}

/** @brief 物理流名称与逻辑入口可以不同，但两个质量档位必须共用逻辑入口。 */
static int test_invalid_logical_id(const char *path)
{
    MediaGatewayConfig source = {};
    MediaGatewayConfig prepared = {};

    if (def_value_init(path) != MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] cannot load invalid-ID test configuration\n");
        return 1;
    }
    def_value_get_media_gateway_config(&source);
    std::snprintf(source.video.streams[1].webrtc.signaling.stream_id,
                  sizeof(source.video.streams[1].webrtc.signaling.stream_id), "different-entry");
    if (media_gateway_prepare_config(&prepared, &source) == MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] different logical IDs were accepted for one quality entry\n");
        return 1;
    }
    std::puts("[PASS] invalid logical stream binding is rejected before resource creation");
    return 0;
}

/** @brief 执行配置准备回归测试；失败直接返回非零，Release 下也保留断言。 */
int main(int argc, char **argv)
{
    int failures = 0;

    if (argc != 2)
    {
        std::fprintf(stderr, "usage: gateway_config_test CONFIG.toml\n");
        return 2;
    }
    failures += test_hd_binding(argv[1]);
    failures += test_smooth_binding(argv[1]);
    failures += test_disabled_binding(argv[1]);
    failures += test_invalid_logical_id(argv[1]);
    return failures ? 1 : 0;
}
