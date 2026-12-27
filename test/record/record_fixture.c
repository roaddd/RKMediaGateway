#define _POSIX_C_SOURCE 200809L
#include "record.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/** @brief 把主机生成的音视频访问单元送入生产录像接口。 */
int main(int argc, char **argv)
{
    if (argc != 5 && argc != 6)
        return 2;
    FILE *input = fopen(argv[1], "rb");
    if (!input)
        return 2;
    const char *codec_name = getenv("RKMEDIA_RECORD_FIXTURE_CODEC");
    const MediaCodecType video_codec = codec_name && strcmp(codec_name, "hevc") == 0 ?
                                       MEDIA_CODEC_H265 : MEDIA_CODEC_H264;
    RecordConfig config = {
        .directory = argv[2],
        .mount_point = argc == 6 ? argv[5] : NULL,
        .stream = "main",
        .width = 160,
        .height = 120,
        .fps = 10,
        .audio_group = 1,
        .video_codec = video_codec,
        .segment_seconds = 2,
        .retry_interval_ms = 1000,
        .queue_max_bytes = 4194304,
        .max_total_bytes = strtoull(argv[3], NULL, 10)
    };
    RecordModule *record = record_create(&config);
    int result = record ? 0 : 1;
    long delay_ms = strtol(argv[4], NULL, 10);
    char kind;
    size_t size;
    uint64_t pts;
    while (!result && fscanf(input, "%c %" SCNu64 " %zu", &kind, &pts, &size) == 3)
    {
        if (fgetc(input) != '\n' || size == 0 || size > 1048576)
        {
            result = 1;
            break;
        }
        uint8_t *data = malloc(size);
        MediaPacket packet = {0};
        if (!data || fread(data, 1, size, input) != size ||
            media_buffer_create_copy(data, size, &packet.buffer) != 0)
        {
            free(data);
            result = 1;
            break;
        }
        free(data);
        packet.pts_us = pts;
        packet.dts_us = pts;
        packet.frame_type = kind == 'V' ? MEDIA_FRAME_TYPE_VIDEO : MEDIA_FRAME_TYPE_AUDIO;
        packet.codec = kind == 'V' ? video_codec : MEDIA_CODEC_AAC;
        RecordEnqueueResult enqueue_result =
            kind == 'V' ? record_enqueue_video(record, 0, &packet) : record_enqueue_audio(record, 1, &packet);
        media_packet_reset(&packet);
        if (enqueue_result != RECORD_ENQUEUE_ACCEPTED)
            result = 1;
        if (delay_ms)
        {
            struct timespec delay = {0, delay_ms * 1000000};
            nanosleep(&delay, NULL);
        }
    }
    record_destroy(record);
    fclose(input);
    return result;
}
