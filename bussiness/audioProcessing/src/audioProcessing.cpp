/**
 * @file audioProcessing.cpp
 * @brief 音频处理纯 C 接口，隐藏 C++/APM 类型并阻止异常越过 C 调用边界。
 */
#include "audioProcessing.h"
#include "audioProcessor.h"
#include "logger.h"
#include <exception>
#include <memory>
#include <new>

struct AudioProcessingHandle {
    rkmedia::AudioProcessor processor{}; /* 一个物理声学链路的完整状态。 */
};

namespace {
/** @brief 将底层分配/锁等 C++ 异常转换为可判断的公共错误码。 */
template <typename Operation>
MediaResult guarded_call(const char *name, Operation operation) noexcept
{
    try {
        return operation();
    } catch (const std::bad_alloc &) {
        LOG_ERROR("audio processing %s allocation failed", name);
        return MEDIA_ERR_NO_MEMORY;
    } catch (const std::exception &error) {
        LOG_ERROR("audio processing %s exception: %s", name, error.what());
        return MEDIA_ERR;
    } catch (...) {
        LOG_ERROR("audio processing %s unknown exception", name);
        return MEDIA_ERR;
    }
}
}

/** @description: 创建句柄，只有内部初始化完整成功后才将所有权交给调用方。 */
extern "C" MediaResult audio_processing_create(const AudioProcessingConfig *config, AudioProcessingHandle **handle)
{
    if (!handle) {
        LOG_ERROR("audio processing create: output handle is NULL");
        return MEDIA_ERR_INVALID_PARAM;
    }
    *handle = nullptr;
    return guarded_call("create", [&]() {
        std::unique_ptr<AudioProcessingHandle> created(new AudioProcessingHandle());
        MediaResult result = created->processor.init(config);
        if (result == MEDIA_OK)
            *handle = created.release();
        return result;
    });
}

/** @description: 释放句柄及所有缓存；调用方负责提前结束其他线程的访问。 */
extern "C" void audio_processing_destroy(AudioProcessingHandle *handle)
{
    delete handle;
}

/** @description: 验证 C 句柄并在异常隔离范围内接收播放参考。 */
extern "C" MediaResult audio_processing_submit_render(AudioProcessingHandle *handle, const AudioProcessingPcmInput *input)
{
    if (!handle) {
        LOG_ERROR("audio processing submit render: handle is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return guarded_call("submit render", [&]() { return handle->processor.submitRender(input); });
}

/** @description: 将公共采集请求交给采集处理方向，不向 C 调用方泄漏异常。 */
extern "C" MediaResult audio_processing_process_capture(AudioProcessingHandle *handle,
                                                         const AudioProcessingCaptureInput *input,
                                                         AudioProcessingPcmOutput *output)
{
    if (!handle) {
        LOG_ERROR("audio processing capture: handle is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return guarded_call("capture", [&]() { return handle->processor.processCapture(input, output); });
}

/** @description: 在C异常隔离边界调用单次采集及诊断，不重复处理输入，不执行文件IO。 */
extern "C" MediaResult audio_processing_process_capture_diagnostics(AudioProcessingHandle *handle,
    const AudioProcessingCaptureInput *input, AudioProcessingPcmOutput *output,
    AudioProcessingDiagnostics *diagnostics)
{
    if (!handle || !diagnostics) {
        LOG_ERROR("audio processing diagnostics: handle/output is NULL");
        return handle ? MEDIA_ERR_INVALID_PARAM : MEDIA_ERR_NOT_READY;
    }
    return guarded_call("capture diagnostics", [&]() {
        return handle->processor.processCapture(input, output, diagnostics);
    });
}

/** @description: 校验句柄后执行开关变更，非法状态通过 MediaResult 返回。 */
extern "C" MediaResult audio_processing_set_aec_enabled(AudioProcessingHandle *handle, int enabled)
{
    if (!handle) {
        LOG_ERROR("audio processing set enabled: handle is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return guarded_call("set enabled", [&]() { return handle->processor.setAecEnabled(enabled); });
}

/** @description: 显式通知流中断，清除算法历史及参考缓存而保留累计统计。 */
extern "C" MediaResult audio_processing_reset(AudioProcessingHandle *handle)
{
    if (!handle) {
        LOG_ERROR("audio processing reset: handle is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return guarded_call("reset", [&]() { return handle->processor.reset(); });
}

/** @description: 获取不暴露内部可变存储的配置副本。 */
extern "C" MediaResult audio_processing_get_config(const AudioProcessingHandle *handle, AudioProcessingConfig *config)
{
    if (!handle) {
        LOG_ERROR("audio processing get config: handle is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return guarded_call("get config", [&]() { return handle->processor.getConfig(config); });
}

/** @description: 获取两个处理方向的一致统计副本，不直接返回内部计数器地址。 */
extern "C" MediaResult audio_processing_get_stats(const AudioProcessingHandle *handle, AudioProcessingStats *stats)
{
    if (!handle) {
        LOG_ERROR("audio processing get stats: handle is NULL");
        return MEDIA_ERR_NOT_READY;
    }
    return guarded_call("get stats", [&]() { return handle->processor.getStats(stats); });
}
