#include "audioCapture.h"

#include "logger.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <alsa/asoundlib.h>

static uint64_t audio_capture_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/**
 * @description: 设置并回读校验枚举型 ALSA Mixer 采集路由。
 * @param {AudioCaptureMixerConfig *} config 需要应用的 Mixer 控件和值。
 * @return {int} 0 表示设置及回读成功，-1 表示失败。
 */
static int audio_capture_configure_mixer(const AudioCaptureMixerConfig *config) {
    snd_mixer_t *mixer = NULL;
    snd_mixer_elem_t *element = NULL;
    snd_mixer_selem_id_t *element_id = NULL;
    const char *operation = "open";
    char item_name[128] = {0};
    int item_count = 0;
    int item_index = 0;
    unsigned int target_index = 0;
    unsigned int actual_index = 0;
    int target_found = 0;
    int result = -1;
    int ret = 0;
    int close_ret = 0;

    if (!config || !config->card_name || !config->control_name || !config->value_name) {
        LOG_ERROR("audio_capture_configure_mixer failed: invalid config=%p card=%p control=%p value=%p",
                  (const void *)config,
                  config ? (const void *)config->card_name : NULL,
                  config ? (const void *)config->control_name : NULL,
                  config ? (const void *)config->value_name : NULL);
        return -1;
    }

    /*
     * Mixer 句柄只在初始化阶段短暂存在。采集线程后续只操作 PCM，
     * 因而不会把控制卡生命周期或锁引入实时采集路径。
     */
    operation = "open";
    ret = snd_mixer_open(&mixer, 0);
    if (ret < 0) goto alsa_failed;

    operation = "attach";
    ret = snd_mixer_attach(mixer, config->card_name);
    if (ret < 0) goto alsa_failed;

    operation = "register simple elements";
    ret = snd_mixer_selem_register(mixer, NULL, NULL);
    if (ret < 0) goto alsa_failed;

    operation = "load controls";
    ret = snd_mixer_load(mixer);
    if (ret < 0) goto alsa_failed;

    /* 按控件名称和 index=0 定位 amixer 中显示的枚举型 Simple Mixer 控件。 */
    snd_mixer_selem_id_alloca(&element_id);
    snd_mixer_selem_id_set_index(element_id, 0);
    snd_mixer_selem_id_set_name(element_id, config->control_name);
    element = snd_mixer_find_selem(mixer, element_id);
    if (!element) {
        LOG_ERROR("audio_capture_configure_mixer failed: control not found card=%s control=%s",
                  config->card_name,
                  config->control_name);
        goto cleanup;
    }
    if (!snd_mixer_selem_is_enumerated(element)) {
        LOG_ERROR("audio_capture_configure_mixer failed: control is not enumerated card=%s control=%s",
                  config->card_name,
                  config->control_name);
        goto cleanup;
    }

    /* 枚举控件的每个 item，按名称寻找配置要求的输入路径。 */
    item_count = snd_mixer_selem_get_enum_items(element);
    if (item_count <= 0) {
        LOG_ERROR("audio_capture_configure_mixer failed: control has no enum items card=%s control=%s items=%d",
                  config->card_name,
                  config->control_name,
                  item_count);
        goto cleanup;
    }
    for (item_index = 0; item_index < item_count; ++item_index) {
        memset(item_name, 0, sizeof(item_name));
        operation = "get enum item name";
        ret = snd_mixer_selem_get_enum_item_name(element,
                                                  (unsigned int)item_index,
                                                  sizeof(item_name),
                                                  item_name);
        if (ret < 0) goto alsa_failed;
        if (strcmp(item_name, config->value_name) == 0) {
            target_index = (unsigned int)item_index;
            target_found = 1;
            break;
        }
    }
    if (!target_found) {
        LOG_ERROR("audio_capture_configure_mixer failed: value not found card=%s control=%s value=%s items=%d",
                  config->card_name,
                  config->control_name,
                  config->value_name,
                  item_count);
        goto cleanup;
    }

    /* Simple Mixer 的单值枚举控件使用 FRONT_LEFT 作为第一个逻辑通道。 */
    operation = "set enum item";
    ret = snd_mixer_selem_set_enum_item(element,
                                        SND_MIXER_SCHN_FRONT_LEFT,
                                        target_index);
    if (ret < 0) goto alsa_failed;

    /*
     * 设置成功并不直接等价于硬件路由已经符合预期，因此立即读取同一控件。
     * 只有回读 item 与目标 item 一致，才允许继续打开采集 PCM。
     */
    operation = "read back enum item";
    ret = snd_mixer_selem_get_enum_item(element,
                                        SND_MIXER_SCHN_FRONT_LEFT,
                                        &actual_index);
    if (ret < 0) goto alsa_failed;
    if (actual_index != target_index) {
        LOG_ERROR("audio_capture_configure_mixer failed: readback mismatch card=%s control=%s expected=%s expected_index=%u actual_index=%u",
                  config->card_name,
                  config->control_name,
                  config->value_name,
                  target_index,
                  actual_index);
        goto cleanup;
    }

    LOG_INFO("audio capture mixer configured: card=%s control=%s value=%s index=%u",
             config->card_name,
             config->control_name,
             config->value_name,
             target_index);
    result = 0;
    goto cleanup;

alsa_failed:
    LOG_ERROR("audio_capture_configure_mixer failed: operation=%s card=%s control=%s value=%s err=%s",
              operation,
              config->card_name,
              config->control_name,
              config->value_name,
              snd_strerror(ret));

cleanup:
    if (mixer) {
        close_ret = snd_mixer_close(mixer);
        if (close_ret < 0) {
            LOG_ERROR("audio_capture_configure_mixer failed: close card=%s err=%s",
                      config->card_name,
                      snd_strerror(close_ret));
            result = -1;
        }
    }
    return result;
}

/**
 * @description: 校验音频采集配置；本函数不会填充默认值或修改调用方参数。
 * @param {AudioCaptureConfig *} config 待校验的完整音频采集配置。
 * @return {int} 0 表示配置合法，-1 表示配置不完整或包含当前模块不支持的值。
 */
static int audio_capture_validate_config(const AudioCaptureConfig *config) {
    if (!config) {
        LOG_ERROR("audio_capture_validate_config failed: config is NULL");
        return -1;
    }
    if (config->timestamps_enabled != 0 && config->timestamps_enabled != 1) {
        LOG_ERROR("audio capture invalid timestamps_enabled=%d", config->timestamps_enabled);
        return -1;
    }
    if (!config->device_name || config->device_name[0] == '\0') {
        LOG_ERROR("audio_capture_validate_config failed: device_name is empty");
        return -1;
    }
    if (config->sample_rate <= 0) {
        LOG_ERROR("audio_capture_validate_config failed: sample_rate must be positive, actual=%d",
                  config->sample_rate);
        return -1;
    }
    if (config->channels != 1 && config->channels != 2) {
        LOG_ERROR("audio_capture_validate_config failed: unsupported channel count=%d, expected=1 or 2",
                  config->channels);
        return -1;
    }
    if (config->format != AUDIO_SAMPLE_FORMAT_S16LE) {
        LOG_ERROR("audio_capture_validate_config failed: unsupported sample format=%d",
                  config->format);
        return -1;
    }
    if (config->period_frames <= 0) {
        LOG_ERROR("audio_capture_validate_config failed: period_frames must be positive, actual=%d",
                  config->period_frames);
        return -1;
    }
    if (config->buffer_periods < 2) {
        LOG_ERROR("audio_capture_validate_config failed: buffer_periods must be at least 2, actual=%d",
                  config->buffer_periods);
        return -1;
    }
    if (config->mixer.enabled != 0 && config->mixer.enabled != 1) {
        LOG_ERROR("audio_capture_validate_config failed: mixer enabled must be 0 or 1, actual=%d",
                  config->mixer.enabled);
        return -1;
    }
    if (config->mixer.enabled &&
        (!config->mixer.card_name || config->mixer.card_name[0] == '\0' ||
         !config->mixer.control_name || config->mixer.control_name[0] == '\0' ||
         !config->mixer.value_name || config->mixer.value_name[0] == '\0')) {
        LOG_ERROR("audio_capture_validate_config failed: enabled mixer requires non-empty card/control/value");
        return -1;
    }
    return 0;
}

/* 当前只支持 S16LE；独立成函数是为了后续扩展 S24/S32 时不碰调用方。 */
static int audio_capture_bytes_per_sample(AudioSampleFormat format) {
    if (format == AUDIO_SAMPLE_FORMAT_S16LE) {
        return 2;
    }
    return 0;
}

/* 将项目内部格式枚举映射到 ALSA 格式枚举。 */
static snd_pcm_format_t audio_capture_to_alsa_format(AudioSampleFormat format) {
    if (format == AUDIO_SAMPLE_FORMAT_S16LE) {
        return SND_PCM_FORMAT_S16_LE;
    }
    return SND_PCM_FORMAT_UNKNOWN;
}

/*
 * ALSA 实时采集最常见故障是 xrun/suspend。
 * 这里在底层完成恢复，上层 audioFrameSource 只看到“成功帧”或“不可恢复失败”。
 */
static int audio_capture_recover(AudioCaptureCtx *ctx, int err) {
    snd_pcm_t *pcm;
    snd_pcm_state_t state_before_recover;
    const char *state_name;
    uint64_t xrun_count;
    int ret;

    if (!ctx || !ctx->pcm_handle) {
        LOG_ERROR("audio_capture_recover failed: invalid ctx=%p pcm=%p",
                  (void *)ctx,
                  ctx ? ctx->pcm_handle : NULL);
        return -1;
    }
    pcm = (snd_pcm_t *)ctx->pcm_handle;

    if (err == -EPIPE) {
        /*
         * 必须在 prepare() 之前读取状态；prepare() 成功后状态会变成 PREPARED，
         * 再查询就看不到触发本次恢复时的 XRUN 状态了。
         */
        state_before_recover = snd_pcm_state(pcm);
        state_name = snd_pcm_state_name(state_before_recover);
        xrun_count = __atomic_add_fetch(&ctx->xrun_count, 1, __ATOMIC_RELAXED);
        LOG_WARN("audio capture xrun detected: state_before_recover=%s(%d) xrun_count=%llu",
                 state_name ? state_name : "UNKNOWN",
                 (int)state_before_recover,
                 (unsigned long long)xrun_count);
        ret = snd_pcm_prepare(pcm);
        if (ret < 0) {
            LOG_ERROR("audio_capture_recover failed: xrun prepare %s", snd_strerror(ret));
            return -1;
        }
        /* xrun 期间可能丢失未知数量的采样，下一帧重新用单调时钟建立 PTS 锚点。 */
        ctx->pts_initialized = 0;
        ctx->last_capture_done_us = 0;
        return 0;
    }
    if (err == -ESTRPIPE) {
        do {
            ret = snd_pcm_resume(pcm);
        } while (ret == -EAGAIN);

        if (ret < 0) {
            ret = snd_pcm_prepare(pcm);
            if (ret < 0) {
                LOG_ERROR("audio_capture_recover failed: suspend prepare %s", snd_strerror(ret));
                return -1;
            }
        }
        /* suspend 持续时间不属于连续 PCM 时间线，恢复后不能沿用旧锚点。 */
        ctx->pts_initialized = 0;
        ctx->last_capture_done_us = 0;
        return 0;
    }
    if (err == -EAGAIN) {
        return 0;
    }

    LOG_ERROR("audio_capture_recover failed: unrecoverable read error %s", snd_strerror(err));
    return -1;
}

/*
 * 初始化采集设备。
 * 性能策略：period_buffer 在这里一次性分配，后续 read_frame 热路径不做 malloc/free。
 */
int audio_capture_init(AudioCaptureCtx *ctx, const AudioCaptureConfig *config) {
    AudioCaptureConfig requested_config;
    int bytes_per_sample;
    size_t period_buffer_size;

    if (!ctx) {
        LOG_ERROR("audio_capture_init failed: ctx is NULL");
        return -1;
    }
    memset(ctx, 0, sizeof(*ctx));

    if (audio_capture_validate_config(config) != 0) {
        LOG_ERROR("audio_capture_init failed: invalid config");
        return -1;
    }
    requested_config = *config;
    /* 获取每个声道的一个采样点占多少字节 */
    bytes_per_sample = audio_capture_bytes_per_sample(requested_config.format);
    if (bytes_per_sample <= 0) {
        LOG_ERROR("audio_capture_init failed: bytes_per_sample format=%d", requested_config.format);
        return -1;
    }
    /*
     * 这里只先保存与数据布局有关的信息。用户态 period_buffer 必须等 ALSA 完成
     * _near 参数协商后再分配，因为驱动返回的实际 period 可能大于请求值。
     */
    ctx->bytes_per_sample = bytes_per_sample;
    ctx->frame_bytes = requested_config.channels * bytes_per_sample;
    ctx->config = requested_config;

    /*
     * PCM 采集只会搬运当前硬件路由提供的数据，本身不会自动选择麦克风。
     * 因此必须在 snd_pcm_open() 之前应用并回读 Mixer 路由，避免设备启动后
     * Capture MIC Path 仍为 MIC OFF，造成“RTP 正常发送但浏览器听不到声音”。
     */
    if (requested_config.mixer.enabled &&
        audio_capture_configure_mixer(&requested_config.mixer) != 0) {
        LOG_ERROR("audio_capture_init failed: configure mixer card=%s control=%s value=%s",
                  requested_config.mixer.card_name,
                  requested_config.mixer.control_name,
                  requested_config.mixer.value_name);
        audio_capture_deinit(ctx);
        return -1;
    }

    {
        snd_pcm_t *pcm = NULL;
        snd_pcm_hw_params_t *hw_params = NULL;
        snd_pcm_sw_params_t *sw_params = NULL;
        snd_pcm_tstamp_t timestamp_mode = SND_PCM_TSTAMP_NONE;
        snd_pcm_tstamp_type_t timestamp_type = SND_PCM_TSTAMP_TYPE_GETTIMEOFDAY;
        snd_pcm_uframes_t period_frames = (snd_pcm_uframes_t)requested_config.period_frames;
        snd_pcm_uframes_t buffer_frames = (snd_pcm_uframes_t)requested_config.period_frames *
                                          (snd_pcm_uframes_t)requested_config.buffer_periods;
        unsigned int rate = (unsigned int)requested_config.sample_rate;
        snd_pcm_format_t alsa_format = audio_capture_to_alsa_format(requested_config.format);
        int dir = 0;
        int ret;

        /*
         * 1. 打开阻塞式采集 PCM。
         * 最后一个参数为 0，snd_pcm_readi() 在请求的数据尚未准备好时会阻塞等待。
         */
        ret = snd_pcm_open(&pcm, requested_config.device_name, SND_PCM_STREAM_CAPTURE, 0);
        if (ret < 0) {
            LOG_ERROR("audio_capture_init failed: open device=%s err=%s",
                      requested_config.device_name,
                      snd_strerror(ret));
            audio_capture_deinit(ctx);
            return -1;
        }
        ctx->pcm_handle = pcm;

        /*
         * 2. 配置 hw_params：定义 PCM 数据格式和 ALSA 环形缓冲区布局。
         * hw_params_any() 先取得设备支持的完整参数空间；后续每设置一项，ALSA
         * 都会继续收窄其余参数的可选范围，最后由 snd_pcm_hw_params() 提交。
         */
        snd_pcm_hw_params_alloca(&hw_params);
        ret = snd_pcm_hw_params_any(pcm, hw_params);
        if (ret < 0) goto alsa_failed;
        /* 交错布局：同一采样时刻的各声道数据连续存放，例如 L,R,L,R...。 */
        ret = snd_pcm_hw_params_set_access(pcm, hw_params, SND_PCM_ACCESS_RW_INTERLEAVED);
        if (ret < 0) goto alsa_failed;
        /* 当前项目只支持有符号 16-bit little-endian PCM。 */
        ret = snd_pcm_hw_params_set_format(pcm, hw_params, alsa_format);
        if (ret < 0) goto alsa_failed;
        /* 一个 PCM frame 同时包含所有声道各一个 sample。 */
        ret = snd_pcm_hw_params_set_channels(pcm, hw_params, (unsigned int)requested_config.channels);
        if (ret < 0) goto alsa_failed;
        /* _near 允许驱动选择最接近的采样率，并通过 rate 返回实际值。 */
        ret = snd_pcm_hw_params_set_rate_near(pcm, hw_params, &rate, &dir);
        if (ret < 0) goto alsa_failed;
        /*
         * 一个 period 包含 period_frames 个 PCM frame。它通常影响驱动中断/搬运
         * 粒度，但不等同于 snd_pcm_readi() 每次必须读取的数量。
         * 例如 48kHz/960 frames 和 8kHz/160 frames 都对应 20ms。
         * _near 会把 period_frames 回写为驱动当时能接受的最接近值。
         */
        ret = snd_pcm_hw_params_set_period_size_near(pcm, hw_params, &period_frames, &dir);
        if (ret < 0) goto alsa_failed;
        /*
         * buffer_frames 是 ALSA 内核/驱动 PCM 环形缓冲区的总容量，不是本文件中
         * malloc 的用户态 period_buffer。请求值为 period_frames * buffer_periods；
         * 驱动持续向该环形缓冲写入，应用通过 readi() 从中消费数据。
         */
        ret = snd_pcm_hw_params_set_buffer_size_near(pcm, hw_params, &buffer_frames);
        if (ret < 0) goto alsa_failed;
        /* 提交唯一的硬件配置；成功后 PCM 已具备进入 PREPARED 状态的条件。 */
        ret = snd_pcm_hw_params(pcm, hw_params);
        if (ret < 0) goto alsa_failed;

        /*
         * 3. 重新读取最终协商值。
         * 后设置的 buffer 约束仍可能影响 period，不能只相信前面 _near 返回的
         * 中间值；后续缓存分配、读取长度和 Opus 帧长都必须使用最终值。
         */
        ret = snd_pcm_hw_params_get_rate(hw_params, &rate, &dir);
        if (ret < 0) goto alsa_failed;
        ret = snd_pcm_hw_params_get_period_size(hw_params, &period_frames, &dir);
        if (ret < 0) goto alsa_failed;
        ret = snd_pcm_hw_params_get_buffer_size(hw_params, &buffer_frames);
        if (ret < 0) goto alsa_failed;

        ctx->config.sample_rate = (int)rate;
        ctx->config.period_frames = (int)period_frames;
        ctx->buffer_frames = (uint64_t)buffer_frames;

        /*
         * 4. 按“实际 period × 声道数 × 每 sample 字节数”分配用户态缓存。
         * read_frame() 会把一个完整 period 填入这里，再把该内存借给上层使用。
         */
        period_buffer_size = (size_t)period_frames * requested_config.channels * bytes_per_sample;
        ctx->period_buffer = (uint8_t *)malloc(period_buffer_size);
        if (!ctx->period_buffer) {
            LOG_ERROR("audio_capture_init failed: period buffer alloc size=%zu", period_buffer_size);
            audio_capture_deinit(ctx);
            return -1;
        }
        ctx->period_buffer_size = period_buffer_size;

        /*
         * 5. 配置 sw_params：不改变格式、period 或 buffer 容量，只控制运行策略。
         * current() 以 ALSA 默认软件参数为起点，修改后再由 snd_pcm_sw_params()
         * 一次性提交。
         */
        snd_pcm_sw_params_alloca(&sw_params);
        ret = snd_pcm_sw_params_current(pcm, sw_params);
        if (ret < 0) goto alsa_failed;
        /* 仅显式诊断请求启用状态时钟；不把默认NONE或未知时钟的数值冒充MONOTONIC。 */
        if (requested_config.timestamps_enabled) {
            ret = snd_pcm_sw_params_set_tstamp_mode(pcm, sw_params, SND_PCM_TSTAMP_ENABLE);
            if (ret < 0) goto alsa_failed;
            ret = snd_pcm_sw_params_set_tstamp_type(pcm, sw_params, SND_PCM_TSTAMP_TYPE_MONOTONIC);
            if (ret < 0) goto alsa_failed;
        }
        /*
         * capture 的 start_threshold 表示自动启动门槛：readi() 请求的帧数达到
         * 该值时，PCM 可从 PREPARED 自动进入 RUNNING。设为 1 表示任何有效读取
         * 都可启动采集；即使 xrun 恢复后只需补读不足一个 period，也不会因为
         * 请求帧数小于启动门槛而停留在 PREPARED。它不控制正常运行时的唤醒量。
         */
        ret = snd_pcm_sw_params_set_start_threshold(pcm, sw_params, 1);
        if (ret < 0) goto alsa_failed;
        /*
         * avail_min 表示至少有多少帧可读时，把 PCM 视为 ready 并唤醒等待者。
         * 设成一个 period，使正常唤醒粒度与上层一次编码的 PCM 粒度一致；它
         * 不会强制 readi() 每次读取一个 period，也不会改变硬件 period_size。
         */
        ret = snd_pcm_sw_params_set_avail_min(pcm, sw_params, period_frames);
        if (ret < 0) goto alsa_failed;
        /* 应用软件运行策略。sw_params 不会重新分配前面的 ALSA 环形缓冲区。 */
        ret = snd_pcm_sw_params(pcm, sw_params);
        if (ret < 0) goto alsa_failed;
        if (requested_config.timestamps_enabled) {
            /* 回读确认实际时钟，不能仅凭setter成功就把未知时钟声明为MONOTONIC。 */
            ret = snd_pcm_sw_params_current(pcm, sw_params);
            if (ret < 0) goto alsa_failed;
            ret = snd_pcm_sw_params_get_tstamp_mode(sw_params, &timestamp_mode);
            if (ret < 0) goto alsa_failed;
            ret = snd_pcm_sw_params_get_tstamp_type(sw_params, &timestamp_type);
            if (ret < 0) goto alsa_failed;
            if (timestamp_mode != SND_PCM_TSTAMP_ENABLE || timestamp_type != SND_PCM_TSTAMP_TYPE_MONOTONIC) {
                LOG_ERROR("audio capture MONOTONIC timestamp setting was not honored");
                ret = -EINVAL;
                goto alsa_failed;
            }
        }

        /*
         * 6. 将 PCM 置为 PREPARED。第一次满足 start_threshold 的 readi() 会使其
         * 自动进入 RUNNING；发生 capture overrun 后也通过 prepare() 回到该状态。
         */
        ret = snd_pcm_prepare(pcm);
        if (ret < 0) goto alsa_failed;

        ctx->initialized = 1;
        printf("[AUDIO] capture ready device=%s rate=%d channels=%d period_frames=%d buffer_frames=%lu requested_buffer_periods=%d\n",
               ctx->config.device_name,
               ctx->config.sample_rate,
               ctx->config.channels,
               ctx->config.period_frames,
               (unsigned long)buffer_frames,
               ctx->config.buffer_periods);
        return 0;

alsa_failed:
        LOG_ERROR("audio_capture_init failed: configure device=%s err=%s",
                  requested_config.device_name,
                  snd_strerror(ret));
        audio_capture_deinit(ctx);
        return -1;
    }
}

/*
 * 读取一个完整 period。
 * 即使 ALSA 单次 readi 返回短读，也会循环补齐，保证上层拿到固定采样数的音频帧。
 */
int audio_capture_read_frame(AudioCaptureCtx *ctx, AudioCaptureFrame *frame) {
    snd_pcm_t *pcm;
    snd_pcm_sframes_t got;
    int frames_read = 0;
    uint64_t start_us;
    uint64_t end_us;
    uint64_t frame_duration_us;

    if (!ctx || !ctx->initialized || !ctx->pcm_handle || !frame) {
        LOG_ERROR("audio_capture_read_frame failed: invalid args ctx=%p initialized=%d pcm=%p frame=%p",
                  (void *)ctx,
                  ctx ? ctx->initialized : 0,
                  ctx ? ctx->pcm_handle : NULL,
                  (void *)frame);
        return -1;
    }
    pcm = (snd_pcm_t *)ctx->pcm_handle;
    memset(frame, 0, sizeof(*frame));

    start_us = audio_capture_now_us();
    while (frames_read < ctx->config.period_frames) {
        uint8_t *dst = ctx->period_buffer + (size_t)frames_read * ctx->frame_bytes;
        int frames_left = ctx->config.period_frames - frames_read;

        got = snd_pcm_readi(pcm, dst, (snd_pcm_uframes_t)frames_left);
        if (got < 0) {
            /*
             * 负数表示 ALSA 错误码而不是读取帧数。常见情况包括：
             * -EPIPE：采集缓冲区 overrun，PCM 已进入 XRUN 状态；
             * -ESTRPIPE：设备被系统挂起；
             * -EAGAIN：暂时没有可读数据。
             * recover() 会按错误类型恢复或要求重试，无法恢复时才返回失败。
             */
            if (audio_capture_recover(ctx, (int)got) != 0) {
                LOG_ERROR("audio_capture_read_frame failed: recover got=%ld", (long)got);
                return -1;
            }
            continue;
        }
        if (got == 0) {
            /*
             * 0 表示本次没有搬运任何 PCM 帧，不是 EOF。阻塞模式下很少出现，
             * 但仍保持 frames_read 不变并重试，不能把未填满的 period 交给上层。
             */
            continue;
        }
        /* 正数是实际读取帧数；下一轮将据此前移 dst 并缩小 frames_left。 */
        frames_read += (int)got;
    }
    end_us = audio_capture_now_us();

    ctx->frame_id++;
    frame->data = ctx->period_buffer;
    frame->size = (size_t)frames_read * ctx->frame_bytes;
    frame->frame_id = ctx->frame_id;
    frame->sample_rate = ctx->config.sample_rate;
    frame->channels = ctx->config.channels;
    frame->format = ctx->config.format;
    frame->samples_per_channel = frames_read;
    frame->read_us = end_us - start_us;
    frame->capture_call_us = frame->read_us;
    frame->xrun_count = ctx->xrun_count;
    frame->capture_done_us = end_us;
    frame->capture_interval_us = ctx->last_capture_done_us > 0 &&
                                 end_us >= ctx->last_capture_done_us
                                     ? end_us - ctx->last_capture_done_us
                                     : 0;
    ctx->last_capture_done_us = end_us;
    /*
     * 第一帧用 read 返回时刻减去本帧时长，建立当前连续采集段的 PTS 锚点。
     * 后续帧必须按“累计采样数 / 实际采样率”推导 PTS，不能再次使用 read
     * 返回时刻：当 ALSA buffer 中积累了多个 period 时，连续 readi() 可能在几
     * 毫秒内返回，从而把两个实际相隔一个 period 的音频帧标成几乎相同的 PTS。
     *
     * 使用累计采样数统一计算，而不是每帧累加截断后的微秒增量，还可以避免
     * 44100Hz 等采样率不能整除 1000000 时产生长期累计误差。
     */
    frame_duration_us = (uint64_t)frames_read * 1000000ULL /
                        (uint64_t)ctx->config.sample_rate;
    if (!ctx->pts_initialized) {
        ctx->pts_anchor_us = end_us >= frame_duration_us
                                 ? end_us - frame_duration_us
                                 : 0;
        ctx->pts_frames = 0;
        ctx->pts_initialized = 1;
    }
    frame->pts_us = ctx->pts_anchor_us +
                    ctx->pts_frames * 1000000ULL /
                        (uint64_t)ctx->config.sample_rate;
    ctx->pts_frames += (uint64_t)frames_read;
    return 0;
}

/** @description: 所属采集线程只读查询设备状态；不恢复XRUN，不修改采集PTS。 */
MediaResult audio_capture_get_timing(const AudioCaptureCtx *ctx, AudioCaptureTiming *timing) {
    snd_pcm_status_t *status = NULL;
    snd_pcm_state_t state = SND_PCM_STATE_OPEN;
    snd_htimestamp_t timestamp = {0};
    struct timespec clock_time = {0};
    int ret = 0;

    if (!timing) {
        LOG_ERROR("audio capture get timing: output is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    memset(timing, 0, sizeof(*timing));
    if (!ctx || !ctx->initialized || !ctx->pcm_handle || ctx->config.sample_rate <= 0) {
        LOG_ERROR("audio capture get timing: not initialized");
        return MEDIA_ERR_NOT_READY;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &clock_time) != 0) {
        LOG_ERROR("audio capture get timing: clock failed: %s", strerror(errno));
        return MEDIA_ERR;
    }
    timing->query_begin_us = (uint64_t)clock_time.tv_sec * 1000000ULL + clock_time.tv_nsec / 1000;
    snd_pcm_status_alloca(&status);
    ret = snd_pcm_status((snd_pcm_t *)ctx->pcm_handle, status);
    if (ret < 0) {
        LOG_ERROR("audio capture get timing: PCM status failed: %s", snd_strerror(ret));
        return MEDIA_ERR;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &clock_time) != 0) {
        LOG_ERROR("audio capture get timing: clock failed: %s", strerror(errno));
        return MEDIA_ERR;
    }
    timing->query_end_us = (uint64_t)clock_time.tv_sec * 1000000ULL + clock_time.tv_nsec / 1000;
    state = snd_pcm_status_get_state(status);
    switch (state) {
    case SND_PCM_STATE_PREPARED: timing->state = AUDIO_CAPTURE_PCM_PREPARED; break;
    case SND_PCM_STATE_RUNNING: timing->state = AUDIO_CAPTURE_PCM_RUNNING; break;
    case SND_PCM_STATE_XRUN: timing->state = AUDIO_CAPTURE_PCM_XRUN; break;
    case SND_PCM_STATE_SUSPENDED: timing->state = AUDIO_CAPTURE_PCM_SUSPENDED; break;
    case SND_PCM_STATE_DRAINING: timing->state = AUDIO_CAPTURE_PCM_DRAINING; break;
    default: timing->state = AUDIO_CAPTURE_PCM_OTHER; break;
    }
    /* 此处是查询时刻仍在驱动中的延迟，不是刚返回给应用的整帧ADC年龄。 */
    timing->delay_frames = (int64_t)snd_pcm_status_get_delay(status);
    timing->delay_valid = state == SND_PCM_STATE_RUNNING && timing->delay_frames >= 0 &&
                          timing->delay_frames <= INT64_MAX / 1000000;
    if (timing->delay_valid)
        timing->delay_us = timing->delay_frames * 1000000 / ctx->config.sample_rate;
    timing->available_frames = (uint64_t)snd_pcm_status_get_avail(status);
    timing->buffer_frames = ctx->buffer_frames;
    timing->xruns = audio_capture_get_xrun_count(ctx);
    snd_pcm_status_get_htstamp(status, &timestamp);
    timing->timestamp_valid = ctx->config.timestamps_enabled && state == SND_PCM_STATE_RUNNING &&
        timestamp.tv_sec >= 0 && timestamp.tv_nsec >= 0 && timestamp.tv_nsec < 1000000000 &&
        (timestamp.tv_sec != 0 || timestamp.tv_nsec != 0);
    if (timing->timestamp_valid)
        timing->status_timestamp_us = (uint64_t)timestamp.tv_sec * 1000000ULL + timestamp.tv_nsec / 1000;
    return MEDIA_OK;
}

/* 调试线程可与采集线程并发读取，使用 relaxed 即可保证计数值本身不发生数据竞争。 */
uint64_t audio_capture_get_xrun_count(const AudioCaptureCtx *ctx) {
    if (!ctx) {
        return 0;
    }
    return __atomic_load_n(&ctx->xrun_count, __ATOMIC_RELAXED);
}

/* 释放采集设备和周期缓冲；允许重复调用。 */
void audio_capture_deinit(AudioCaptureCtx *ctx) {
    if (!ctx) {
        return;
    }

    if (ctx->pcm_handle) {
        snd_pcm_drop((snd_pcm_t *)ctx->pcm_handle);
        snd_pcm_close((snd_pcm_t *)ctx->pcm_handle);
        ctx->pcm_handle = NULL;
    }
    free(ctx->period_buffer);
    memset(ctx, 0, sizeof(*ctx));
}
