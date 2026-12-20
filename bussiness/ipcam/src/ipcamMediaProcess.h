#ifndef IPCAM_PROCESS_H
#define IPCAM_PROCESS_H

#include "ipcamInternal.h"

#include "audioFrameSource.h"
#include "mediaFrameSource.h"

#ifdef __cplusplus
extern "C" {
#endif

int ipcam_reset_encoder(IpCam *ctx, int stream_idx);
int ipcam_process_stream(IpCam *ctx,
                                 IpCamRunState *state,
                                 const MediaFrame *frame,
                                 int stream_idx);
int ipcam_process_audio_group(IpCam *ctx,
                                      const AudioFrame *frame,
                                      AudioEncoderRuntimeGroupId group_id);

#ifdef __cplusplus
}
#endif

#endif
