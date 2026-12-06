/**
 * @file gateway_config_report_test.cpp
 * @brief 验证 getConfig 共用报告接口的可读性与敏感信息保护。
 */
#include "defValue.h"
#include "mediaGatewayConfig.h"
#include "mediaGatewayConfigReport.h"

#include <cstdio>
#include <cstring>

/** @brief 报告必须真实换行、显示当前 WebRTC 物理绑定，且不泄露协议凭据。 */
int main(int argc, char **argv)
{
    MediaGatewayConfig source = {};
    MediaGatewayConfig prepared = {};
    char output[32768] = {0};
    char tiny[16] = {0};
    char one_byte[1] = {'x'};
    MediaResult result = MEDIA_OK;
    MediaResult tiny_result = MEDIA_OK;
    MediaResult one_byte_result = MEDIA_OK;

    if ((argc != 2 && argc != 3) || def_value_init(argv[1]) != MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] cannot load report test configuration\n");
        return 1;
    }
    def_value_get_media_gateway_config(&source);
    source.output.webrtc_video.active_profile = MEDIA_GATEWAY_WEBRTC_QUALITY_HD;
    if (media_gateway_prepare_config(&prepared, &source) != MEDIA_OK)
    {
        std::fprintf(stderr, "[FAIL] cannot prepare report test configuration\n");
        return 1;
    }
    /* URL 的用户信息、路径和查询串都可能携带密钥，不能只隐藏 password 字段。 */
    prepared.video.streams[0].rtmp.publish_url = "rtmp://example.invalid/live/private-stream-key?token=query-secret";
    prepared.video.streams[0].rtsp.password = "rtsp-password-secret";
    prepared.video.streams[0].gb28181.device_password = "sip-password-secret";
    std::snprintf(prepared.output.webrtc_shared.cloud.url,
                  sizeof(prepared.output.webrtc_shared.cloud.url),
                  "ws://example.invalid/device?token=cloud-url-secret");
    std::snprintf(prepared.output.webrtc_shared.cloud.token_file,
                  sizeof(prepared.output.webrtc_shared.cloud.token_file), "/private/credential-path-secret");
    result = media_gateway_debug_format_config(&prepared, output, sizeof(output));
    if (result != MEDIA_OK || std::strstr(output, "\\n") || std::strchr(output, '\033'))
    {
        std::fprintf(stderr, "[FAIL] report contains literal newline escapes or terminal control codes\n");
        return 1;
    }
    if (!std::strstr(output, "--------WEBRTC_BINDING--------") ||
        !std::strstr(output, "physical_stream=main") || !std::strstr(output, "logical_stream_id=main"))
    {
        std::fprintf(stderr, "[FAIL] report does not clearly distinguish physical stream and logical stream ID\n");
        return 1;
    }
    if (std::strstr(output, "private-stream-key") || std::strstr(output, "query-secret") ||
        std::strstr(output, "rtsp-password-secret") || std::strstr(output, "sip-password-secret") ||
        std::strstr(output, "cloud-url-secret") || std::strstr(output, "credential-path-secret"))
    {
        std::fprintf(stderr, "[FAIL] report exposed protocol credentials\n");
        return 1;
    }
    if (argc == 3 && std::strcmp(argv[2], "--print") == 0)
        std::fputs(output, stdout);
    /* 将板端曾出现的矛盾状态作为输入，报告必须显式显示异常，而不是假报已启用。 */
    prepared.video.streams[0].enable_webrtc = 0;
    if (media_gateway_debug_format_config(&prepared, output, sizeof(output)) != MEDIA_OK ||
        !std::strstr(output, "binding=INCONSISTENT"))
    {
        std::fprintf(stderr, "[FAIL] report hid inconsistent WebRTC binding\n");
        return 1;
    }
    tiny_result = media_gateway_debug_format_config(&prepared, tiny, sizeof(tiny));
    one_byte_result = media_gateway_debug_format_config(&prepared, one_byte, sizeof(one_byte));
    if (tiny_result != MEDIA_ERR_FULL ||
        tiny[sizeof(tiny) - 1] != '\0' ||
        one_byte_result != MEDIA_ERR_FULL ||
        one_byte[0] != '\0')
    {
        std::fprintf(stderr, "[FAIL] report did not safely reject a truncated output buffer: tiny=%d last=%d single=%d last=%d\n",
                     tiny_result, tiny[sizeof(tiny) - 1], one_byte_result, one_byte[0]);
        return 1;
    }
    if (media_gateway_debug_format_config(nullptr, output, sizeof(output)) != MEDIA_ERR_INVALID_PARAM ||
        media_gateway_debug_format_config(&prepared, nullptr, 0) != MEDIA_ERR_INVALID_PARAM)
    {
        std::fprintf(stderr, "[FAIL] report accepted invalid arguments\n");
        return 1;
    }
    std::puts("[PASS] configuration report is readable and redacts credentials");
    return 0;
}
