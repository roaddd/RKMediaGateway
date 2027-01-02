/**
 * @file ipcam.c
 * @brief IpCam 生命周期管理、主循环调度和对外句柄接口实现。
 *
 * 资源初始化由 ipcamSetup.c 负责，运行期控制事务由 ipcamControl.c 负责。
 */

#include "ipcamInternal.h"
#include "ipcamSetup.h"
#include "record.h"
#include "imageProcess.h"
#include "ipcamControl.h"
#include "ipcamManagement.h"
#include "ipcamClock.h"
#include "ipcamCapabilityAdapter.h"
#include "ipcamMetrics.h"
#include "ipcamPipeline.h"
#include "ipcamPolicy.h"
#include "ipcamMediaProcess.h"
#include "ipcamStats.h"
#include "ipcamConfig.h"
#include "ipcamDebug.h"
#include "videoFrameRate.h"

#include "audioFrameSource.h"
#include "mediaControlMessage.h"
#include "mediaFrameSource.h"

#include "commonDef.h"

#include "logger.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

static void ipcam_cleanup(IpCam *ctx);

















/* 视频 RTP pacer 暂停使用；恢复时同步去掉策略计算和 RTSP 发送点的 #if 0。 */
#if 0



#endif




/**
 * @description: 获取单调时钟时间戳，单位微秒。
 */
uint64_t ipcam_get_now_us(void)
{
    struct timespec ts = {0};

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}


















































/**
 * @description: 初始化 ipcam 上下文和所有长期持有的资源。
 */
static int ipcam_initialize(IpCam *ctx, const IpCamConfig *config)
{
    if (!ctx)
    {
        LOG_ERROR("ctx is NULL");
        return -1;
    }
    if (init_ipcam_base(ctx, config) != 0)
    {
        LOG_ERROR("init ipcam base");
        return -1;
    }
    /* 在调试和退出线程启动前创建通知 fd，释放时先回收所有通知方。 */
    ctx->control_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ctx->control_event_fd < 0)
    {
        LOG_ERROR("ipcam_create failed: control eventfd errno=%d(%s)", errno, strerror(errno));
        goto fail;
    }
    ctx->control_event_ready = 1;
    /* 初始化ISP控制 */
    if (init_ipcam_isp(ctx) != 0)
    {
        LOG_ERROR("init ipcam ISP");
        goto fail;
    }
    if (init_ipcam_captures(ctx) != 0)
    {
        LOG_ERROR("init ipcam captures");
        goto fail;
    }
    if (configure_ipcam_sensor_fps(ctx) != MEDIA_OK)
    {
        LOG_ERROR("init ipcam sensor fps");
        goto fail;
    }
    if (init_ipcam_video_encoders(ctx) != 0)
    {
        LOG_ERROR("init ipcam video encoders");
        goto fail;
    }
    /* 初始化音频采集设备和音频编码器 */
    if (init_ipcam_audio(ctx) != 0)
    {
        LOG_ERROR("init ipcam audio");
        goto fail;
    }
    if (init_ipcam_audio_talkback(ctx) != 0)
    {
        LOG_ERROR("init ipcam audio talkback");
        goto fail;
    }
    if (init_ipcam_outputs(ctx) != 0)
    {
        LOG_ERROR("init ipcam outputs");
        goto fail;
    }
    if (init_ipcam_record(ctx) != 0)
    {
        LOG_ERROR("init ipcam record");
        goto fail;
    }

    if (init_ipcam_runtime_stats(ctx) != MEDIA_OK)
    {
        LOG_ERROR("ipcam_create failed: init runtime stats");
        goto fail;
    }
    ipcam_publish_fps_status(ctx, 0, 0);

    /* 图像服务可独立失效，视频和录像资源继续由原链路管理。 */
    ctx->image_process = image_process_create(ctx->config.video.stream_count);
    if (!ctx->image_process)
        LOG_WARN("init ipcam image process failed");

    /* 初始化调试命令 */
    if (ipcam_debug_register_debug_commands(ctx) != 0)
        LOG_WARN("warning: register shell commands failed");
    return 0;

fail:
    LOG_ERROR("rollback: deinit partially initialized resources");
    ipcam_cleanup(ctx);
    return -1;
}

/**
 * @description: 启动 run 生命周期内的视频采集帧源。
 */
static int start_run_frame_sources(IpCam *ctx, IpCamRunResources *res)
{
    int source_idx = 0;

    for (source_idx = 0; source_idx < ctx->config.input.capture_source_count; ++source_idx)
    {
        if (!ctx->video.captures[source_idx].ready)
            continue;
        if (media_frame_source_init(&res->frame_sources[source_idx],
                                    &ctx->video.captures[source_idx].capture,
                                    ctx->config.input.capture_sources[source_idx].name,
                                    ctx->config.system.runtime.capture_retry_ms,
                                    ctx->config.system.runtime.max_consecutive_failures,
                                    source_idx,
                                    &res->result_queue) != 0)
        {
            LOG_ERROR("ipcam_run failed: init frame source source=%d", source_idx);
            return -1;
        }
        res->frame_source_inited[source_idx] = 1;
        if (media_frame_source_start(&res->frame_sources[source_idx]) != 0)
        {
            LOG_ERROR("ipcam_run failed: start frame source source=%d", source_idx);
            return -1;
        }
        res->frame_source_started[source_idx] = 1;
    }
    return 0;
}

/**
 * @description: 启动 run 生命周期内的音频采集帧源。
 */
static int start_run_audio_source(IpCam *ctx, IpCamRunResources *res)
{
    if (ctx->config.audio.source.enabled && ctx->audio.capture_ready)
    {
        if (audio_frame_source_init(&res->audio_source,
                                    &ctx->audio.capture,
                                    ctx->config.audio.source.runtime.source_slots,
                                    ctx->config.audio.source.runtime.retry_ms,
                                    ctx->config.audio.source.runtime.max_consecutive_failures) != 0)
        {
            LOG_ERROR("ipcam_run failed: init audio frame source");
            return -1;
        }
        res->audio_source_inited = 1;
        if (audio_frame_source_start(&res->audio_source) != 0)
        {
            LOG_ERROR("ipcam_run failed: start audio frame source");
            return -1;
        }
    }
    return 0;
}





























void ipcam_notify_control(IpCam *ctx)
{
    uint64_t count = 1;
    ssize_t written = 0;

    if (!ctx || !ctx->control_event_ready)
        return;

    do
    {
        written = write(ctx->control_event_fd, &count, sizeof(count));
    } while (written < 0 && errno == EINTR);
    /* 计数器已满时 fd 仍然可读，已排队的唤醒足以让主循环处理状态。 */
    if (written < 0 && errno != EAGAIN)
        LOG_ERROR("ipcam_notify_control failed: errno=%d(%s)", errno, strerror(errno));
}

/** @brief 适配结果队列的通知回调，采集和编码线程共用同一个通知 fd。 */
static void notify_ipcam_result(void *user_data)
{
    ipcam_notify_control(user_data);
}

/**
 * @brief 等待控制结果、手动命令、停止请求或下一次定期检查。
 * @details 首次进入时采集统计已经到期。后续每 100 ms 刷新一次；
 *          亮度评估和失败重试存在更早的截止时间时，
 *          提前唤醒；启用网络策略时保留原有评估节奏，避免改变连续命中确认时间。
 */
static int wait_for_ipcam_control(const IpCam *ctx,
                                    const IpCamRunResources *res)
{
    struct pollfd fd = { .fd = ctx->control_event_fd, .events = POLLIN };
    uint64_t now_us = ipcam_get_now_us();
    uint64_t deadline_us = now_us;
    uint64_t retry_us = res->video_control_transition.retry_after_ts_us;
    const IpCamLightFpsPolicyConfig *light = &ctx->config.policy.light_fps;
    int timeout_ms = 0;
    int ret = 0;
    uint64_t count = 0;
    ssize_t received = 0;

    if (res->last_capture_stats_refresh_us != 0)
        deadline_us = res->last_capture_stats_refresh_us + IPCAM_CAPTURE_STATS_REFRESH_INTERVAL_US;
    if (retry_us > now_us && retry_us < deadline_us)
        deadline_us = retry_us;
    if (light->enabled && !ctx->policy.light_fps.manual_override &&
        light->timing.evaluate_interval_ms > 0)
    {
        uint64_t evaluate_us = ctx->policy.light_fps.last_evaluate_ts_us +
                               (uint64_t)light->timing.evaluate_interval_ms * 1000ULL;
        if (evaluate_us < deadline_us)
            deadline_us = evaluate_us;
    }
    if (ctx->config.policy.network_encode.enabled &&
        deadline_us > now_us + (uint64_t)IPCAM_NETWORK_CONTROL_POLL_MS * 1000ULL)
        deadline_us = now_us + (uint64_t)IPCAM_NETWORK_CONTROL_POLL_MS * 1000ULL;

    /* 信号打断 poll 时，继续等原来的截止时间。 */
    do
    {
        now_us = ipcam_get_now_us();
        timeout_ms = deadline_us > now_us ? (int)((deadline_us - now_us + 999ULL) / 1000ULL) : 0;
        ret = poll(&fd, 1, timeout_ms);
    } while (ret < 0 && errno == EINTR);
    if (ret == 0)
        return 0;
    if (ret < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))
    {
        LOG_ERROR("wait_for_ipcam_control failed: poll ret=%d revents=0x%x errno=%d",
                  ret, fd.revents, ret < 0 ? errno : 0);
        return -1;
    }

    /* 返回后由主循环处理队列和已提交的状态。新通知留给下一次等待。 */
    do
    {
        received = read(fd.fd, &count, sizeof(count));
    } while (received < 0 && errno == EINTR);
    if (received < 0 && errno != EAGAIN)
    {
        LOG_ERROR("wait_for_ipcam_control failed: eventfd read errno=%d(%s)", errno, strerror(errno));
        return -1;
    }
    return 0;
}

/**
 * @description: 清理 run 生命周期内创建的短期资源。
 */
static void cleanup_run_resources(IpCam *ctx, IpCamRunResources *res)
{
    int source_idx = 0;

    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    /* 第一步：停止帧源并发送停止通知，唤醒直接等待帧源的音视频编码线程。 */
    if (res->audio_source_inited)
        audio_frame_source_stop(&res->audio_source);
    for (source_idx = 0; source_idx < IPCAM_MAX_CAPTURE_SOURCES; ++source_idx)
    {
        if (res->frame_source_inited[source_idx])
            media_frame_source_stop(&res->frame_sources[source_idx]);
    }
    /* 第二步：消费者退出后释放其持有的帧引用和控制 eventfd。 */
    ipcam_pipeline_join_workers(&res->pipeline);
    ipcam_pipeline_deinit(&res->pipeline);
    /* 帧源和消费者均已停止，此时保存的退出快照不会再发生变化。 */
    if (refresh_capture_source_stats(ctx, res, 1) != MEDIA_OK)
        LOG_ERROR("cleanup_run_resources failed: refresh final capture source stats");
    /* 第三步：编码线程不再 poll 帧源 fd 后，才能安全关闭 fd 并销毁视频帧槽。 */
    for (source_idx = 0; source_idx < IPCAM_MAX_CAPTURE_SOURCES; ++source_idx)
    {
        if (res->frame_source_inited[source_idx])
            media_frame_source_deinit(&res->frame_sources[source_idx]);
    }
    /* 编码线程退出后才能销毁 AudioFrameSource 的 slot、锁和条件变量。 */
    if (res->audio_source_inited)
        audio_frame_source_deinit(&res->audio_source);
    if (res->result_queue_inited)
    {
        thread_message_queue_deinit(&res->result_queue);
        res->result_queue_inited = 0;
    }
}

/**
 * @description: 启动 ipcam 运行循环，负责采集帧分发和 worker 生命周期管理。
 */
int ipcam_run(IpCam *ctx)
{
    IpCamRunResources res = {0};
    int ret = 0;

    if (!ctx || !ipcam_is_running(ctx))
    {
        LOG_ERROR("ipcam_run failed: invalid ctx or not running");
        return -1;
    }

    res.video_control_transition.next_request_id = 0;

    /* 初始化所有 worker 共用的执行结果队列 */
    if (thread_message_queue_init(&res.result_queue,
                                  IPCAM_RESULT_QUEUE_CAPACITY) != MEDIA_OK)
    {
        LOG_ERROR("ipcam_run failed: init result queue");
        ret = -1;
        goto out;
    }
    res.result_queue_inited = 1;
    res.result_queue.notify_push = notify_ipcam_result;
    res.result_queue.notify_push_data = ctx;

    /*
     * 先启动音频帧源，再启动直接等待它的音频编码 worker。
     * AudioFrameSource 自己就是 FIFO，不再经由 ipcam 主循环搬运到第二级队列。
     */
    if (start_run_audio_source(ctx, &res) != 0)
    {
        LOG_ERROR("ipcam_run failed: start audio frame source");
        ret = -1;
        goto out;
    }

    /* 先启动视频帧源，使 pipeline 初始化时可以绑定有效的 frame eventfd。 */
    if (start_run_frame_sources(ctx, &res) != 0)
    {
        LOG_ERROR("ipcam_run failed: start video frame sources");
        ret = -1;
        goto out;
    }

    /* 初始化各路流的编码 pipeline、帧源引用和控制命令队列。 */
    if (ipcam_pipeline_init(&res.pipeline,
                                    ctx,
                                    &res.result_queue,
                                    res.frame_sources,
                                    res.audio_source_inited ? &res.audio_source : NULL) != 0)
    {
        LOG_ERROR("ipcam_run failed: init pipeline");
        ret = -1;
        goto out;
    }
    /* 启动所有的视频编码线程和音频编码线程 */
    if (ipcam_pipeline_start_workers(&res.pipeline) != 0)
    {
        LOG_ERROR("ipcam_run failed: start pipeline workers");
        ret = -1;
        goto out;
    }
    ipcam_publish_fps_status(ctx, 1, 0);
    while (ipcam_is_running(ctx))
    {
        ret = wait_for_ipcam_control(ctx, &res);
        if (ret != 0)
            break;

        /* 停止通知唤醒主循环后直接进入清理。 */
        if (!ipcam_is_running(ctx))
            break;

        ret = process_ipcam_control_and_stats(ctx, &res);
        if (ret != 0)
            break;
    }
    /* worker 可能在主循环阻塞时标记失败并请求退出，退出前读取其失败状态。 */
    if (ipcam_pipeline_get_ret(&res.pipeline) != 0)
        ret = -1;

out:
    ipcam_publish_fps_status(ctx, 0, 0);
    image_process_stop(ctx->image_process);
    cleanup_run_resources(ctx, &res);
    return ret;
}

/**
 * @brief 原子查询网关主循环是否仍在运行。
 * @param[in] ctx 网关上下文。
 * @return 正在运行返回1，ctx为空或已经停止返回0。
 */
int ipcam_is_running(const IpCam *ctx)
{
    if (!ctx)
        return 0;
    return __atomic_load_n(&ctx->running, __ATOMIC_ACQUIRE) != 0;
}

/** @brief 获取已归一化的设备标识和实际选中的 WebRTC 逻辑码流。 */
void ipcam_get_webrtc_identity(const IpCam *ctx, const char **device_id, const char **stream_id)
{
    int selected = ctx->config.output.webrtc_video.selected_stream_index;

    *device_id = ctx->config.output.webrtc_shared.cloud.device_id;
    *stream_id = selected >= 0 && selected < ctx->config.video.stream_count
        ? ctx->config.video.streams[selected].webrtc.signaling.stream_id : "";
}

/**
 * @description: 请求 ipcam 运行循环退出。
 */
void ipcam_request_stop(IpCam *ctx)
{
    if (!ctx)
        return;
    /* 先发布停止状态再唤醒主循环，资源由既定清理链路统一释放。 */
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    image_process_stop(ctx->image_process);
    ipcam_notify_control(ctx);
}

/**
 * @description: 释放 ipcam 初始化阶段持有的全部资源。
 */
static void ipcam_cleanup(IpCam *ctx)
{
    int i = 0;
    MediaResult talkback_result = MEDIA_OK;

    if (!ctx)
        return;

    image_process_destroy(ctx->image_process);
    ctx->image_process = NULL;
    deinit_ipcam_outputs(ctx);

    talkback_result = audio_talkback_deinit();
    if (talkback_result != MEDIA_OK)
    {
        LOG_ERROR("ipcam deinit: audio talkback deinit failed result=%d",
                  talkback_result);
    }

    /* ipcam_run 已回收编码 worker，录像可以排空最后一段共享包。 */
    record_destroy(ctx->record);
    ctx->record = NULL;
    if (ctx->audio.encoder_manager)
    {
        audio_encoder_manager_destroy(ctx->audio.encoder_manager);
        ctx->audio.encoder_manager = NULL;
        ctx->audio.encoder_ready = 0;
    }
    if (ctx->audio.capture_ready)
    {
        audio_capture_deinit(&ctx->audio.capture);
        ctx->audio.capture_ready = 0;
    }
    /*
     * ipcam_run() 已等待所有编码 worker 退出。此处先销毁 MPP 上下文，确保
     * RKVENC 不再引用任何采集 DMA-BUF，然后才能进入后面的 V4L2 资源释放阶段。
     */
    for (i = 0; i < IPCAM_MAX_STREAMS; ++i)
    {
        if (ctx->video.streams[i].encoder_ready)
        {
            mpp_encoder_deinit(&ctx->video.streams[i].encoder);
            ctx->video.streams[i].encoder_ready = 0;
        }
        free(ctx->video.streams[i].scaled_frame_cache);
        ctx->video.streams[i].scaled_frame_cache = NULL;
        ctx->video.streams[i].scaled_frame_cache_size = 0;
    }
    /* MPP 已完全停止后，v4l2_capture_deinit() 才会关闭导出的 DMA-BUF fd。 */
    for (i = 0; i < IPCAM_MAX_CAPTURE_SOURCES; ++i)
    {
        if (ctx->video.captures[i].ready)
        {
            v4l2_capture_deinit(&ctx->video.captures[i].capture);
            ctx->video.captures[i].ready = 0;
        }
    }
    if (ctx->video.isp_ready || ctx->video.isp.initialized || ctx->video.isp.status_lock_ready)
    {
        isp_controller_deinit(&ctx->video.isp);
        ctx->video.isp_ready = 0;
    }
    if (ctx->metrics.lock_ready)
    {
        pthread_mutex_destroy(&ctx->metrics.lock);
        ctx->metrics.lock_ready = 0;
    }
    if (ctx->control_event_ready)
    {
        close(ctx->control_event_fd);
        ctx->control_event_ready = 0;
    }
    memset(&ctx->config, 0, sizeof(ctx->config));
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
}


/**
 * @brief 分配上下文并完成全部长生命周期资源初始化。
 */
IpCam *ipcam_create(const IpCamConfig *config)
{
    IpCam *ctx = NULL;

    if (!config)
    {
        LOG_ERROR("ipcam_create failed: config is NULL");
        return NULL;
    }
    ctx = (IpCam *)calloc(1, sizeof(*ctx));
    if (!ctx)
    {
        LOG_ERROR("ipcam_create failed: allocate context failed");
        return NULL;
    }
    if (ipcam_initialize(ctx, config) != 0)
    {
        LOG_ERROR("ipcam_create failed: initialize resources");
        free(ctx);
        return NULL;
    }
    return ctx;
}

/**
 * @brief 释放资源并销毁上下文句柄。
 */
void ipcam_destroy(IpCam *ctx)
{
    if (!ctx)
        return;
    ipcam_cleanup(ctx);
    free(ctx);
}
