#ifndef IPCAM_STATS_H
#define IPCAM_STATS_H

#include "ipcam.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void ipcam_log_throughput_if_due(IpCamCtx *ctx);

#ifdef __cplusplus
}
#endif

#endif
