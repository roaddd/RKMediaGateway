#ifndef __MEDIA_GATEWAY_POLICY_H__
#define __MEDIA_GATEWAY_POLICY_H__

#include "mediaGateway.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 按策略评估周期刷新运行期自适应目标。
 * 该函数只计算融合后的目标帧率、编码参数和 pacing rate，不直接操作硬件或输出协议。
 */
void media_gateway_refresh_adaptive_policy_targets_if_due(MediaGatewayCtx *ctx);

#define MEDIA_GATEWAY_ADAPTIVE_REASON_CAPACITY 192 /* 保持现有策略说明最大长度。 */

/**
 * @brief 将已发布的策略决策快照格式化为调试输出和日志共用的说明。
 * @param output 控制线程发布的决策或调用方持有的快照。
 * @param reason 由调用方提供的输出缓冲区。
 * @param capacity 输出缓冲区字节数。
 */
void media_gateway_format_adaptive_reason(const MediaAdaptOutputState *output,
                                          char *reason,
                                          size_t capacity);

#ifdef __cplusplus
}
#endif

#endif
