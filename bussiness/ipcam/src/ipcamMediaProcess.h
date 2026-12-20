#ifndef IPCAM_PROCESS_H
#define IPCAM_PROCESS_H

#include "ipcam.h"

#include "audioFrameSource.h"
#include "mediaFrameSource.h"

#ifdef __cplusplus
extern "C" {
#endif

int ipcam_reset_encoder(IpCamCtx *ctx, int stream_idx);
int ipcam_process_stream(IpCamCtx *ctx,
                                 IpCamRunState *state,
                                 const MediaFrame *frame,
                                 int stream_idx);
int ipcam_process_audio_group(IpCamCtx *ctx,
                                      const AudioFrame *frame,
                                      AudioEncoderRuntimeGroupId group_id);

#ifdef __cplusplus
}
#endif

#endif
