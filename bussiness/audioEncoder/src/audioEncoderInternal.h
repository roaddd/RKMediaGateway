/**
 * @file audioEncoderInternal.h
 * @brief 具体编码器适配器使用的 C++ 接口。
 */
#ifndef __AUDIO_ENCODER_INTERNAL_H__
#define __AUDIO_ENCODER_INTERNAL_H__

#include "audioEncoderConfig.h"

#include <memory>

namespace rkmedia {

/** @description: 音频编码器统一 C++ 接口。 */
class AudioEncoder {
public:
    virtual ~AudioEncoder() {}

    /** @description: 返回该实例实际输出的编码格式。 */
    virtual MediaCodecType codec() const = 0;

    /** @description: 返回初始化后实际使用的 PCM 输入采样率。 */
    virtual int sampleRate() const = 0;

    /** @description: 返回初始化后实际使用的 PCM 输入通道数。 */
    virtual int channels() const = 0;

    /** @description: 编码一帧交错排列的 PCM S16LE 数据。 */
    virtual int encode(const int16_t *pcm,
                       int samples_per_channel,
                       uint64_t pts_us,
                       AudioEncoderOutput *output) = 0;

    /** @description: 提取缓冲中的完整编码包，调用方先将输出清零。 */
    virtual int drain(AudioEncoderOutput *) { return 0; }

    /**
     * @brief 跳过一段 PCM 后，在送入新的 PCM 之前重置编码器。
     * @details AAC 清空暂停前未编码的 PCM 和 FDK 的内部状态，
     *          恢复后用第一批 PCM 的采集时间重新确定输出时间戳。
     * @return 默认返回 0 并保留当前状态。AAC 重置失败时返回 -1。
     */
    virtual int resetAfterGap() { return 0; }

protected:
    AudioEncoder() {}

private:
    AudioEncoder(const AudioEncoder &);
    AudioEncoder &operator=(const AudioEncoder &);
};

/** @description: 根据归一化后的参数创建具体音频编码器实例。 */
std::unique_ptr<AudioEncoder> createAudioEncoder(const AudioEncoderConfig &config);

} // namespace rkmedia

#endif
