/**
 * @file playback_timing_test.cpp
 * @brief 通过公开接口验证播放时序快照；使用 ALSA null，不访问物理音箱。
 */
#include "audioPlayback.h"

#include <cstdio>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "[ERROR] line=%d check failed: %s\n", __LINE__, #condition); return 1; \
} } while (0)

/** @brief 验证生命周期、快照有效性和查询不改变累计写入量。 */
int main()
{
    rkmedia::AudioPlayback playback = {};
    rkmedia::AudioPlaybackTiming timing = {};
    rkmedia::AudioPlaybackStats before = {};
    rkmedia::AudioPlaybackStats after = {};
    rkmedia::AudioPlaybackConfig config = {
        "null", 48000, 2, rkmedia::AUDIO_PLAYBACK_SAMPLE_FORMAT_S16_LE, 960, 4, 2
    };
    int16_t samples[3840] = {};

    CHECK(playback.getTiming(NULL) == MEDIA_ERR_INVALID_PARAM);
    timing.query_end_us = 123;
    CHECK(playback.getTiming(&timing) == MEDIA_ERR_NOT_READY);
    CHECK(timing.query_end_us == 0 && !timing.delay_valid);
    CHECK(playback.init(&config) == MEDIA_OK);
    CHECK(playback.getTiming(&timing) == MEDIA_OK);
    CHECK(timing.state == rkmedia::AUDIO_PLAYBACK_STATE_PREPARED);
    CHECK(!timing.delay_valid);
    CHECK(timing.query_end_us >= timing.query_begin_us && timing.query_begin_us > 0);
    CHECK(timing.buffer_frames >= 1920 && timing.start_threshold_frames == 1920);

    CHECK(playback.write(samples, 1920) == MEDIA_OK);
    CHECK(playback.getStats(&before) == MEDIA_OK);
    CHECK(playback.getTiming(&timing) == MEDIA_OK);
    CHECK(timing.state == rkmedia::AUDIO_PLAYBACK_STATE_RUNNING);
    CHECK(timing.delay_valid && timing.delay_frames >= 0);
    CHECK(timing.written_frames == 1920 && timing.xrun_count == 0);
    CHECK(playback.getStats(&after) == MEDIA_OK);
    CHECK(before.written_frames == after.written_frames && before.xrun_count == after.xrun_count);
    CHECK(playback.deinit() == MEDIA_OK);
    CHECK(playback.getTiming(&timing) == MEDIA_ERR_NOT_READY);
    CHECK(!timing.delay_valid && timing.query_end_us == 0);
    std::puts("[OK] playback timing public interface passed (ALSA null; not acoustic validation)");
    return 0;
}
