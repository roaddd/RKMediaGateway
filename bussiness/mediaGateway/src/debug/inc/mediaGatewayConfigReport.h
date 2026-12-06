/**
 * @file mediaGatewayConfigReport.h
 * @brief 网关内部配置报告格式化接口；不读取运行时资源或凭据。
 */
#ifndef MEDIA_GATEWAY_CONFIG_REPORT_H
#define MEDIA_GATEWAY_CONFIG_REPORT_H

#include <stddef.h>
#include "mediaGateway.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 将有效配置输出为分区报告；不输出密码、Token 或含凭据的 URL。
 * @param[in] config 已完成配置准备的只读配置。
 * @param[out] output 接收以零字符结尾的文本，不附加 ANSI 颜色码。
 * @param capacity output 的容量，包含末尾零字符；必须大于零。
 * @return MEDIA_OK 成功，MEDIA_ERR_INVALID_PARAM 参数非法，MEDIA_ERR_FULL 输出被截断。
 */
MediaResult media_gateway_debug_format_config(const MediaGatewayConfig *config, char *output, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
