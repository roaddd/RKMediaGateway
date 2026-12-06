/**
 * @file mediaGatewayConfig.h
 * @brief 网关内部配置准备接口；供生命周期初始化与离线配置回归共用。
 */
#ifndef MEDIA_GATEWAY_CONFIG_H
#define MEDIA_GATEWAY_CONFIG_H

#include "mediaGateway.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 校验原始配置、填充现有缺省参数，并产生协议输出的有效绑定。
 * @param[out] prepared 接收完整有效配置，可与 source 指向同一对象。
 * @param[in] source 待准备配置；字符串必须在网关使用期间保持有效。
 * @return MEDIA_OK 成功；非零表示配置非法，失败后的 prepared 不得用于初始化。
 * @note 本函数不访问硬件或网络，也不创建线程；不会修改独立的 source 对象。
 */
MediaResult media_gateway_prepare_config(MediaGatewayConfig *prepared, const MediaGatewayConfig *source);

#ifdef __cplusplus
}
#endif
#endif
