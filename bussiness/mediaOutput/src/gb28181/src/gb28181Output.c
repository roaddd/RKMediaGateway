#include "../inc/gb28181Output.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logger.h"
#include "util.h"
#include "../inc/gb28181Device.h"

/*
 * GB28181 output 的职责：
 * 1. 作为 ipcam 的一个输出通道（MediaOutput）接收编码后的视频包；
 * 2. 将 MediaPacket(H264 Annex-B) 转交给 gb28181Device 模块封装并发送；
 * 3. 管理 gb28181Device 的生命周期与 SIP 事件线程。
 */

typedef struct {
    MediaOutputGb28181Config config;     /* output 配置副本，避免外部临时配置对象失效。 */
    Gb28181DeviceCtx device_ctx;  /* 底层 GB28181 设备模块上下文。 */
    pthread_t sip_thread;         /* 运行 gb28181_device_run() 的线程句柄。 */
    int sip_thread_started;       /* SIP 线程是否已创建成功。 */
    int started;                  /* output 是否已进入启动完成状态。 */
} Gb28181OutputImpl;

/* 字符串兜底：value 为空时返回 fallback。 */
static const char *safe_str(const char *value, const char *fallback) {
    return (value && value[0] != '\0') ? value : fallback;
}

/*
 * 补齐 output 默认配置。
 * 这里的默认值与 gb28181Device 内部默认保持一致，避免两层默认值不一致导致行为偏差。
 */
static void fill_default_config(MediaOutputGb28181Config *dst, const MediaOutputGb28181Config *src) {
    memset(dst, 0, sizeof(*dst));
    if (src) {
        *dst = *src;
    }
    dst->name = safe_str(dst->name, "gb28181");
    dst->server_ip = safe_str(dst->server_ip, "192.168.1.1");
    if (dst->server_port <= 0) dst->server_port = 5060;
    dst->server_domain = safe_str(dst->server_domain, "3402000000");
    dst->server_id = safe_str(dst->server_id, "34020000002000000001");
    dst->device_id = safe_str(dst->device_id, "34020000001320000001");
    dst->device_domain = safe_str(dst->device_domain, dst->server_domain);
    dst->device_password = safe_str(dst->device_password, "12345678");
    dst->bind_ip = safe_str(dst->bind_ip, "0.0.0.0");
    if (dst->local_sip_port <= 0) dst->local_sip_port = 5060;
    dst->sip_contact_ip = safe_str(dst->sip_contact_ip, "127.0.0.1");
    dst->media_ip = safe_str(dst->media_ip, dst->sip_contact_ip);
    if (dst->media_port <= 0) dst->media_port = 30000;
    if (dst->register_expires <= 0) dst->register_expires = 3600;
    if (dst->keepalive_interval_sec <= 0) dst->keepalive_interval_sec = 60;
    if (dst->register_retry_interval_sec <= 0) dst->register_retry_interval_sec = 5;
    dst->device_name = safe_str(dst->device_name, "RK3568 Camera");
    dst->manufacturer = safe_str(dst->manufacturer, "Topeet");
    dst->model = safe_str(dst->model, "RK-IPC");
    dst->firmware = safe_str(dst->firmware, "1.0.0");
    dst->channel_id = safe_str(dst->channel_id, dst->device_id);
    dst->user_agent = safe_str(dst->user_agent, "RK-IPC-GB28181/1.0");
}

/*
 * 将 output 配置转换为 gb28181Device 配置。
 * 强制 external_media_input=1：表示 gb28181Device 不再自己初始化 V4L2/MPP，
 * 而是复用 ipcam 共享编码链路，由本 output 注入 H264。
 */
static void build_device_config(const MediaOutputGb28181Config *src, Gb28181DeviceConfig *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->server_ip = src->server_ip;
    dst->server_port = src->server_port;
    dst->server_id = src->server_id;
    dst->server_domain = src->server_domain;
    dst->device_id = src->device_id;
    dst->device_domain = src->device_domain;
    dst->device_password = src->device_password;
    dst->bind_ip = src->bind_ip;
    dst->local_sip_port = src->local_sip_port;
    dst->sip_contact_ip = src->sip_contact_ip;
    dst->media_ip = src->media_ip;
    dst->media_port = src->media_port;
    dst->register_expires = src->register_expires;
    dst->keepalive_interval_sec = src->keepalive_interval_sec;
    dst->register_retry_interval_sec = src->register_retry_interval_sec;
    dst->device_name = src->device_name;
    dst->manufacturer = src->manufacturer;
    dst->model = src->model;
    dst->firmware = src->firmware;
    dst->channel_id = src->channel_id;
    dst->user_agent = src->user_agent;
    dst->external_media_input = 1;
    dst->video_codec = src->video_codec;
    dst->audio_codec = src->audio_codec;
}

/* SIP 线程入口：阻塞运行 gb28181_device_run() 直到 stop。 */
static void *gb28181_output_sip_loop(void *arg) {
    Gb28181OutputImpl *impl = (Gb28181OutputImpl *)arg;
    if (!impl) {
        return NULL;
    }
    util_set_thread_name("gb-sip");
    gb28181_device_run(&impl->device_ctx);
    return NULL;
}

/*
 * output start：
 * 1. 初始化 gb28181Device；
 * 2. 拉起 SIP 事件线程；
 * 3. 进入 started 状态。
 */
static int gb28181_output_start(MediaOutput *output) {
    Gb28181OutputImpl *impl = (Gb28181OutputImpl *)output->impl;
    Gb28181DeviceConfig device_config;
    if (!impl) {
        LOG_ERROR("gb28181_output_start failed: impl is NULL");
        return -1;
    }
    if (impl->started) {
        return 0;
    }

    build_device_config(&impl->config, &device_config);
    if (gb28181_device_init(&impl->device_ctx, &device_config) != 0) {
        LOG_ERROR("gb28181_output_start failed: gb28181_device_init server=%s:%d device=%s local_sip=%d",
                  impl->config.server_ip ? impl->config.server_ip : "unknown",
                  impl->config.server_port,
                  impl->config.device_id ? impl->config.device_id : "unknown",
                  impl->config.local_sip_port);
        return -1;
    }
    {
        int ret = pthread_create(&impl->sip_thread, NULL, gb28181_output_sip_loop, impl);
        if (ret != 0) {
            LOG_ERROR("gb28181_output_start failed: pthread_create ret=%d", ret);
            gb28181_device_deinit(&impl->device_ctx);
            return -1;
        }
    }

    impl->sip_thread_started = 1;
    impl->started = 1;
    return 0;
}

/*
 * GB28181 的 protocol_ready 状态：SIP/媒体输出模块已经启动，可以接收编码帧。
 * 该状态不表示设备已经注册成功，也不表示平台已经发起 INVITE；具体注册、
 * 会话和媒体发送状态由 gb28181Device 模块独立维护。
 */
static int gb28181_output_connect(MediaOutput *output) {
    Gb28181OutputImpl *impl = (Gb28181OutputImpl *)output->impl;
    if (!impl || !impl->started) {
        LOG_ERROR("gb28181_output_connect failed: started=%d", (impl && impl->started) ? 1 : 0);
        return -1;
    }
    return 0;
}

/*
 * 发送路径：
 * - 仅处理 H264 包；
 * - 将 Annex-B 数据转交 gb28181_device_send_video()；
 * - 实际的 PS 封装与 RTP 分包在 gb28181Device 内部完成。
 */
static int gb28181_output_send_packet(MediaOutput *output, const MediaPacket *packet) {
    Gb28181OutputImpl *impl = (Gb28181OutputImpl *)output->impl;
    if (!impl || !impl->started || !packet || !packet->buffer) {
        LOG_ERROR("gb28181_output_send_packet failed: invalid args started=%d packet=%p buffer=%p",
                  (impl && impl->started) ? 1 : 0,
                  (void *)packet,
                  (void *)(packet ? packet->buffer : NULL));
        return -1;
    }

    if (packet->frame_type == MEDIA_FRAME_TYPE_AUDIO) {
        if (packet->codec != MEDIA_CODEC_G711A && packet->codec != MEDIA_CODEC_G711U)
            return MEDIA_OK;
        if (gb28181_device_send_g711(&impl->device_ctx,
                                     packet->buffer->data,
                                     packet->buffer->size,
                                     packet->codec,
                                     packet->pts_us) != 0) {
            LOG_ERROR("gb28181_output_send_packet failed: send_g711 size=%zu codec=%d pts=%" PRIu64,
                      packet->buffer->size,
                      packet->codec,
                      packet->pts_us);
            return -1;
        }
        return 0;
    }

    if (packet->frame_type != MEDIA_FRAME_TYPE_VIDEO || packet->codec != impl->device_ctx.config.video_codec)
        return MEDIA_OK;
    if (gb28181_device_send_video(&impl->device_ctx,
                                 packet->buffer->data,
                                 packet->buffer->size,
                                 packet->is_key_frame,
                                 packet->pts_us) != 0) {
        LOG_ERROR("gb28181_output_send_packet failed: send_video size=%zu key=%d pts=%" PRIu64,
                  packet->buffer->size,
                  packet->is_key_frame,
                  packet->pts_us);
        return -1;
    }
    return 0;
}

/* disconnect 钩子：当前无额外动作，真正收尾在 stop。 */
static void gb28181_output_disconnect(MediaOutput *output) {
    (void)output;
}

/*
 * output stop：
 * 1. 请求 gb28181Device 停止；
 * 2. 等待 SIP 线程退出；
 * 3. 释放 gb28181Device 资源。
 */
static void gb28181_output_stop(MediaOutput *output) {
    Gb28181OutputImpl *impl = (Gb28181OutputImpl *)output->impl;
    if (!impl) {
        return;
    }

    gb28181_device_stop(&impl->device_ctx);
    if (impl->sip_thread_started) {
        pthread_join(impl->sip_thread, NULL);
        impl->sip_thread_started = 0;
    }
    gb28181_device_deinit(&impl->device_ctx);
    impl->started = 0;
}

/* 查询 GB28181 PS 音频 PES 当前支持封装的编码集合。 */
static int gb28181_output_get_audio_capabilities(const MediaOutput *output,
                                                 MediaOutputAudioCapabilities *capabilities) {
    (void)output;

    if (!capabilities) {
        LOG_ERROR("gb28181_output_get_audio_capabilities failed: capabilities is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    capabilities->codec_mask = MEDIA_OUTPUT_AUDIO_CODEC_MASK(MEDIA_CODEC_G711A) |
                               MEDIA_OUTPUT_AUDIO_CODEC_MASK(MEDIA_CODEC_G711U);
    capabilities->count = 2;
    capabilities->entries[0].codec = MEDIA_CODEC_G711A;
    capabilities->entries[0].sample_rate = 8000;
    capabilities->entries[0].min_channels = 1;
    capabilities->entries[0].max_channels = 1;
    capabilities->entries[1].codec = MEDIA_CODEC_G711U;
    capabilities->entries[1].sample_rate = 8000;
    capabilities->entries[1].min_channels = 1;
    capabilities->entries[1].max_channels = 1;
    return MEDIA_OK;
}

/*
 * 创建并初始化 GB28181 output。
 * 该函数只做对象构建与通用队列初始化，不会真正建立 SIP/RTP 连接。
 */
int media_output_setup_gb28181(MediaOutput *output, const MediaOutputGb28181Config *config) {
    static const MediaOutputVTable vtable = {
        gb28181_output_start,
        gb28181_output_connect,
        gb28181_output_send_packet,
        gb28181_output_disconnect,
        gb28181_output_stop,
        NULL,
        NULL,
        gb28181_output_get_audio_capabilities,
        NULL
    };
    MediaOutputChannelConfig output_config;
    Gb28181OutputImpl *impl = NULL;

    if (!output) {
        LOG_ERROR("media_output_setup_gb28181 failed: output is NULL");
        return -1;
    }

    impl = (Gb28181OutputImpl *)calloc(1, sizeof(*impl));
    if (!impl) {
        LOG_ERROR("media_output_setup_gb28181 failed: impl alloc");
        return -1;
    }
    fill_default_config(&impl->config, config);

    memset(&output_config, 0, sizeof(output_config));
    output_config.name = impl->config.name;
    output_config.queue_capacity = (impl->config.queue_capacity > 0) ? impl->config.queue_capacity : 64;
    output_config.reconnect_interval_ms = 1000;
    /* 点播建立后先等关键帧，确保首批对外发送就是可解码起点。 */
    output_config.drop_until_keyframe_after_reconnect = 1;

    if (media_output_init(output, &output_config, &vtable, impl) != 0) {
        LOG_ERROR("media_output_setup_gb28181 failed: media_output_init name=%s",
                  impl->config.name ? impl->config.name : "unknown");
        free(impl);
        return -1;
    }
    output->type = MEDIA_OUTPUT_TYPE_GB28181;
    return 0;
}

int media_output_gb28181_consume_external_idr_request(MediaOutput *output) {
    Gb28181OutputImpl *impl = NULL;
    if (!output) {
        return 0;
    }
    impl = (Gb28181OutputImpl *)output->impl;
    if (!impl || !impl->started) {
        return 0;
    }
    return gb28181_device_consume_external_idr_request(&impl->device_ctx);
}
