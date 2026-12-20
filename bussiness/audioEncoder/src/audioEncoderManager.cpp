/**
 * @file audioEncoderManager.cpp
 * @brief 管理去重编码组的资源、PCM 适配及编码调用。
 */
#include "audioEncoderManager.h"

#include "audioEncoderInternal.h"
#include "logger.h"

#include <functional>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rkmedia {
namespace {

/**
 * @description: 归一化后的音频编码参数键。
 *
 * Key 只保存会影响编码器实例、PCM 输入选择或编码结果的字段，不包含配置名称、
 * 输出协议等路由信息。
 */
struct AudioEncoderKey {
    MediaCodecType codec;
    int sample_rate;
    int encoder_channels;
    int max_samples_per_frame;
    int capture_channel_index;
    int bitrate;
    AudioEncoderAacObjectType aac_object_type;
    int complexity;
    int enable_vbr;
    int enable_fec;
    int enable_dtx;
    int packet_loss_percent;
    AudioEncoderOpusApplication opus_application;
    int max_packet_bytes;

    AudioEncoderKey();
    bool operator==(const AudioEncoderKey &other) const;
};

/** @description: AudioEncoderKey 的 unordered_map 哈希计算器。 */
struct AudioEncoderKeyHash {
    size_t operator()(const AudioEncoderKey &key) const;
};

void hashCombine(size_t *seed, int value)
{
    size_t value_hash = 0;

    if (!seed)
        return;
    value_hash = std::hash<int>()(value);
    *seed ^= value_hash + static_cast<size_t>(0x9e3779b9U) + (*seed << 6) + (*seed >> 2);
}

AudioEncoderKey::AudioEncoderKey()
    : codec(MEDIA_CODEC_NONE),
      sample_rate(0),
      encoder_channels(0),
      max_samples_per_frame(0),
      capture_channel_index(0),
      bitrate(0),
      aac_object_type(AUDIO_ENCODER_AAC_OBJECT_TYPE_INVALID),
      complexity(0),
      enable_vbr(0),
      enable_fec(0),
      enable_dtx(0),
      packet_loss_percent(0),
      opus_application(AUDIO_ENCODER_OPUS_APPLICATION_INVALID),
      max_packet_bytes(0)
{
}

bool AudioEncoderKey::operator==(const AudioEncoderKey &other) const
{
    return codec == other.codec &&
           sample_rate == other.sample_rate &&
           encoder_channels == other.encoder_channels &&
           max_samples_per_frame == other.max_samples_per_frame &&
           capture_channel_index == other.capture_channel_index &&
           bitrate == other.bitrate &&
           aac_object_type == other.aac_object_type &&
           complexity == other.complexity &&
           enable_vbr == other.enable_vbr &&
           enable_fec == other.enable_fec &&
           enable_dtx == other.enable_dtx &&
           packet_loss_percent == other.packet_loss_percent &&
           opus_application == other.opus_application &&
           max_packet_bytes == other.max_packet_bytes;
}

size_t AudioEncoderKeyHash::operator()(const AudioEncoderKey &key) const
{
    size_t seed = 0;

    hashCombine(&seed, static_cast<int>(key.codec));
    hashCombine(&seed, key.sample_rate);
    hashCombine(&seed, key.encoder_channels);
    hashCombine(&seed, key.max_samples_per_frame);
    hashCombine(&seed, key.capture_channel_index);
    hashCombine(&seed, key.bitrate);
    hashCombine(&seed, static_cast<int>(key.aac_object_type));
    hashCombine(&seed, key.complexity);
    hashCombine(&seed, key.enable_vbr);
    hashCombine(&seed, key.enable_fec);
    hashCombine(&seed, key.enable_dtx);
    hashCombine(&seed, key.packet_loss_percent);
    hashCombine(&seed, static_cast<int>(key.opus_application));
    hashCombine(&seed, key.max_packet_bytes);
    return seed;
}

/** @brief 从已归一化的编码参数提取参与编码组去重的有效字段。 */
AudioEncoderKey makeAudioEncoderKey(const AudioEncoderConfig &normalized)
{
    AudioEncoderKey result;

    result.codec = normalized.codec;
    result.sample_rate = normalized.sample_rate;
    result.encoder_channels = normalized.encoder_channels;
    result.max_samples_per_frame = normalized.max_samples_per_frame;
    result.capture_channel_index = normalized.capture_channel_index;
    if (normalized.codec == MEDIA_CODEC_AAC) {
        result.bitrate = normalized.aac.bitrate;
        result.aac_object_type = normalized.aac.object_type;
    } else if (normalized.codec == MEDIA_CODEC_OPUS) {
        result.bitrate = normalized.opus.bitrate;
        result.complexity = normalized.opus.complexity;
        result.enable_vbr = normalized.opus.enable_vbr;
        result.enable_fec = normalized.opus.enable_fec;
        result.enable_dtx = normalized.opus.enable_dtx;
        result.packet_loss_percent = normalized.opus.packet_loss_percent;
        result.opus_application = normalized.opus.application;
        result.max_packet_bytes = normalized.opus.max_packet_bytes;
    }
    return result;
}

} // namespace

/**
 * @description: Manager 私有实现，隐藏 STL 容器和编码器实例所有权。
 */
class AudioEncoderManager::Impl {
public:
    struct Group {
        AudioEncoderGroupId id;
        AudioEncoderConfig config;
        std::unique_ptr<AudioEncoder> encoder;
        std::vector<int16_t> pcm_buffer;

        Group(AudioEncoderGroupId group_id,
              const AudioEncoderConfig &group_config,
              std::unique_ptr<AudioEncoder> group_encoder)
            : id(group_id),
              config(group_config),
              encoder(std::move(group_encoder)),
              pcm_buffer()
        {
        }
    };

    typedef std::unordered_map<AudioEncoderKey,
                               AudioEncoderGroupId,
                               AudioEncoderKeyHash> KeyToGroupMap;

    KeyToGroupMap key_to_group;
    std::vector<std::unique_ptr<Group> > groups;
};

AudioEncoderManager::AudioEncoderManager()
    : impl_(new (std::nothrow) Impl())
{
    if (!impl_)
        LOG_ERROR("AudioEncoderManager construct failed: allocate implementation");
}

AudioEncoderManager::~AudioEncoderManager()
{
    clear();
}

/**
 * @description: 归一化配置并按 AudioEncoderKey 查重；仅首次出现的 Key 创建编码器。
 */
int AudioEncoderManager::registerGroup(const AudioEncoderConfig &config,
                                       AudioEncoderGroupRegistration *registration)
{
    AudioEncoderConfig normalized;
    Impl::KeyToGroupMap::iterator existing = Impl::KeyToGroupMap::iterator();
    std::unique_ptr<AudioEncoder> encoder_instance;
    std::unique_ptr<Impl::Group> group;
    std::pair<Impl::KeyToGroupMap::iterator, bool> insert_result;
    AudioEncoderGroupId group_id = kInvalidAudioEncoderGroupId;
    size_t old_group_count = 0;
    bool group_pushed = false;

    if (!registration) {
        LOG_ERROR("AudioEncoderManager registerGroup failed: registration is NULL codec=%d", config.codec);
        return -1;
    }
    *registration = AudioEncoderGroupRegistration();
    if (!impl_) {
        LOG_ERROR("AudioEncoderManager registerGroup failed: implementation is NULL codec=%d", config.codec);
        return -1;
    }
    if (normalizeAudioEncoderConfig(config, &normalized) != 0) {
        LOG_ERROR("AudioEncoderManager registerGroup failed: normalize codec=%d", config.codec);
        return -1;
    }
    const AudioEncoderKey key = makeAudioEncoderKey(normalized);

    existing = impl_->key_to_group.find(key);
    if (existing != impl_->key_to_group.end()) {
        registration->group_id = existing->second;
        registration->reused = true;
        LOG_INFO("audio encoder group reused: group_id=%llu codec=%d rate=%d channels=%d",
                 static_cast<unsigned long long>(registration->group_id),
                 normalized.codec,
                 normalized.sample_rate,
                 normalized.encoder_channels);
        return 0;
    }

    encoder_instance = createAudioEncoder(normalized);
    if (!encoder_instance) {
        LOG_ERROR("AudioEncoderManager registerGroup failed: create encoder codec=%d rate=%d channels=%d",
                  normalized.codec,
                  normalized.sample_rate,
                  normalized.encoder_channels);
        return -1;
    }

    group_id = static_cast<AudioEncoderGroupId>(impl_->groups.size()) + 1;
    group.reset(new (std::nothrow) Impl::Group(group_id,
                                               normalized,
                                               std::move(encoder_instance)));
    if (!group) {
        LOG_ERROR("AudioEncoderManager registerGroup failed: allocate group id=%llu codec=%d",
                  static_cast<unsigned long long>(group_id),
                  normalized.codec);
        return -1;
    }

    /* 两个容器必须作为一个逻辑事务更新，任一步异常都回退新加入的编码组。 */
    old_group_count = impl_->groups.size();
    try {
        impl_->groups.push_back(std::move(group));
        group_pushed = true;
        insert_result = impl_->key_to_group.insert(std::make_pair(key, group_id));
    } catch (const std::bad_alloc &) {
        if (group_pushed && impl_->groups.size() > old_group_count)
            impl_->groups.pop_back();
        LOG_ERROR("AudioEncoderManager registerGroup failed: container allocation group_id=%llu codec=%d",
                  static_cast<unsigned long long>(group_id),
                  normalized.codec);
        return -1;
    }

    if (!insert_result.second) {
        impl_->groups.pop_back();
        registration->group_id = insert_result.first->second;
        registration->reused = true;
        LOG_INFO("audio encoder group reused after insert: group_id=%llu codec=%d",
                 static_cast<unsigned long long>(registration->group_id),
                 normalized.codec);
        return 0;
    }

    registration->group_id = group_id;
    registration->reused = false;
    LOG_INFO("audio encoder group created: group_id=%llu codec=%d rate=%d channels=%d unique_groups=%zu",
             static_cast<unsigned long long>(group_id),
             normalized.codec,
             normalized.sample_rate,
             normalized.encoder_channels,
             impl_->groups.size());
    return 0;
}

size_t AudioEncoderManager::groupCount() const
{
    if (!impl_) {
        LOG_ERROR("AudioEncoderManager groupCount failed: implementation is NULL");
        return 0;
    }
    return impl_->groups.size();
}

AudioEncoder *AudioEncoderManager::encoder(AudioEncoderGroupId group_id)
{
    size_t index = 0;

    if (!impl_) {
        LOG_ERROR("AudioEncoderManager encoder failed: implementation is NULL group_id=%llu",
                  static_cast<unsigned long long>(group_id));
        return NULL;
    }
    if (group_id == kInvalidAudioEncoderGroupId || group_id > impl_->groups.size()) {
        LOG_ERROR("AudioEncoderManager encoder failed: invalid group_id=%llu group_count=%zu",
                  static_cast<unsigned long long>(group_id),
                  impl_->groups.size());
        return NULL;
    }
    index = static_cast<size_t>(group_id - 1);
    if (!impl_->groups[index] || !impl_->groups[index]->encoder) {
        LOG_ERROR("AudioEncoderManager encoder failed: group unavailable group_id=%llu",
                  static_cast<unsigned long long>(group_id));
        return NULL;
    }
    return impl_->groups[index]->encoder.get();
}

const AudioEncoderConfig *AudioEncoderManager::config(AudioEncoderGroupId group_id) const
{
    size_t index = 0;

    if (!impl_) {
        LOG_ERROR("AudioEncoderManager config failed: implementation is NULL group_id=%llu",
                  static_cast<unsigned long long>(group_id));
        return NULL;
    }
    if (group_id == kInvalidAudioEncoderGroupId || group_id > impl_->groups.size()) {
        LOG_ERROR("AudioEncoderManager config failed: invalid group_id=%llu group_count=%zu",
                  static_cast<unsigned long long>(group_id),
                  impl_->groups.size());
        return NULL;
    }
    index = static_cast<size_t>(group_id - 1);
    if (!impl_->groups[index]) {
        LOG_ERROR("AudioEncoderManager config failed: group unavailable group_id=%llu",
                  static_cast<unsigned long long>(group_id));
        return NULL;
    }
    return &impl_->groups[index]->config;
}

int AudioEncoderManager::groupAt(size_t index,
                                 AudioEncoderGroupId *group_id,
                                 const AudioEncoderConfig **group_config) const
{
    if (!group_id || !group_config) {
        LOG_ERROR("AudioEncoderManager groupAt failed: invalid output index=%zu group_id=%p config=%p",
                  index,
                  static_cast<void *>(group_id),
                  static_cast<const void *>(group_config));
        return -1;
    }
    *group_id = kInvalidAudioEncoderGroupId;
    *group_config = NULL;
    if (!impl_) {
        LOG_ERROR("AudioEncoderManager groupAt failed: implementation is NULL index=%zu", index);
        return -1;
    }
    if (index >= impl_->groups.size() || !impl_->groups[index]) {
        LOG_ERROR("AudioEncoderManager groupAt failed: invalid index=%zu group_count=%zu",
                  index,
                  impl_->groups.size());
        return -1;
    }
    *group_id = impl_->groups[index]->id;
    *group_config = &impl_->groups[index]->config;
    return 0;
}

/**
 * @description: 在管理器内部完成采集 PCM 到目标编码 PCM 的同步适配和编码。
 */
int AudioEncoderManager::encode(AudioEncoderGroupId group_id,
                                const AudioEncoderPcmInput &input,
                                AudioEncoderOutput *output)
{
    Impl::Group *group = NULL;
    const int16_t *encoder_pcm = NULL;
    size_t group_index = 0;
    size_t output_sample_count = 0;
    int64_t sample_sum = 0;
    int rate_ratio = 0;
    int encoder_samples = 0;
    int source_channel = 0;
    int output_channel = 0;
    int sample_index = 0;
    int ratio_index = 0;

    /* 第一步：清空输出并校验原始 PCM 的地址、采样数、采样率及声道数。 */
    if (output)
        *output = AudioEncoderOutput();
    if (!impl_ || !input.data || input.samples_per_channel <= 0 || input.sample_rate <= 0 ||
        input.channels <= 0 || !output) {
        LOG_ERROR("AudioEncoderManager encode failed: impl=%p pcm=%p samples=%d rate=%d channels=%d output=%p",
                  static_cast<void *>(impl_.get()),
                  static_cast<const void *>(input.data),
                  input.samples_per_channel,
                  input.sample_rate,
                  input.channels,
                  static_cast<void *>(output));
        return -1;
    }

    /* 第二步：根据稳定的运行时 ID 找到去重后的编码组及其目标编码参数。 */
    if (group_id == kInvalidAudioEncoderGroupId || group_id > impl_->groups.size()) {
        LOG_ERROR("AudioEncoderManager encode failed: invalid group_id=%llu group_count=%zu",
                  static_cast<unsigned long long>(group_id),
                  impl_->groups.size());
        return -1;
    }
    group_index = static_cast<size_t>(group_id - 1);
    group = impl_->groups[group_index].get();
    if (!group || !group->encoder) {
        LOG_ERROR("AudioEncoderManager encode failed: group unavailable group_id=%llu",
                  static_cast<unsigned long long>(group_id));
        return -1;
    }

    /*
     * 第三步：计算采集采样率到编码采样率的整数降采样比例。
     * 当前不支持升采样和非整数倍变采样，单次输入采样数也必须能被比例整除。
     */
    if (input.sample_rate < group->config.sample_rate ||
        input.sample_rate % group->config.sample_rate != 0) {
        LOG_ERROR("AudioEncoderManager encode failed: unsupported rate conversion group_id=%llu input_rate=%d encoder_rate=%d",
                  static_cast<unsigned long long>(group_id),
                  input.sample_rate,
                  group->config.sample_rate);
        return -1;
    }
    rate_ratio = input.sample_rate / group->config.sample_rate;
    if (rate_ratio <= 0 || input.samples_per_channel % rate_ratio != 0) {
        LOG_ERROR("AudioEncoderManager encode failed: unaligned samples group_id=%llu samples=%d ratio=%d",
                  static_cast<unsigned long long>(group_id),
                  input.samples_per_channel,
                  rate_ratio);
        return -1;
    }

    /*
     * 第四步：确定声道适配方式。目标为单声道时选择 capture_channel_index；
     * 目标为多声道时要求采集声道数完全一致，不在这里执行混音或声道扩展。
     */
    if (group->config.encoder_channels == 1) {
        if (group->config.capture_channel_index < 0 ||
            group->config.capture_channel_index >= input.channels) {
            LOG_ERROR("AudioEncoderManager encode failed: invalid input channel group_id=%llu selected=%d capture_channels=%d",
                      static_cast<unsigned long long>(group_id),
                      group->config.capture_channel_index,
                      input.channels);
            return -1;
        }
    } else if (group->config.encoder_channels != input.channels) {
        LOG_ERROR("AudioEncoderManager encode failed: unsupported channel conversion group_id=%llu capture=%d encoder=%d",
                  static_cast<unsigned long long>(group_id),
                  input.channels,
                  group->config.encoder_channels);
        return -1;
    }

    encoder_samples = input.samples_per_channel / rate_ratio;

    /* 第五步：采样率和声道均一致时直接引用输入 PCM，避免分配和复制。 */
    if (rate_ratio == 1 && group->config.encoder_channels == input.channels) {
        encoder_pcm = input.data;
    } else {
        /*
         * 需要声道选择或降采样时，复用编码组私有缓冲区保存转换结果。
         * 每个运行时编码组只由当前音频 worker 串行调用，因此该缓冲区无需加锁。
         */
        output_sample_count = static_cast<size_t>(encoder_samples) *
                              static_cast<size_t>(group->config.encoder_channels);
        try {
            group->pcm_buffer.resize(output_sample_count);
        } catch (const std::bad_alloc &) {
            LOG_ERROR("AudioEncoderManager encode failed: resize PCM group_id=%llu samples=%zu",
                      static_cast<unsigned long long>(group_id),
                      output_sample_count);
            return -1;
        }

        /*
         * 整数倍降采样时，对每个目标样本覆盖的输入样本做平均。
         * 这同时完成基础低通处理，避免直接抽取每第 N 个样本产生明显混叠。
        */
        for (sample_index = 0; sample_index < encoder_samples; ++sample_index) {
            for (output_channel = 0;
                 output_channel < group->config.encoder_channels;
                 ++output_channel) {
                if (group->config.encoder_channels == 1) {
                    /* 单声道编码：读取配置指定的一个采集声道。 */
                    source_channel = group->config.capture_channel_index;
                } else {
                    /* 多声道编码：输入和输出声道数相同，按声道下标原样映射。 */
                    source_channel = output_channel;
                }
                sample_sum = 0;
                for (ratio_index = 0; ratio_index < rate_ratio; ++ratio_index) {
                    sample_sum += input.data[((sample_index * rate_ratio) + ratio_index) * input.channels + source_channel];
                }
                group->pcm_buffer[static_cast<size_t>(sample_index) * static_cast<size_t>(group->config.encoder_channels) + static_cast<size_t>(output_channel)] =
                    static_cast<int16_t>(sample_sum / rate_ratio);
            }
        }
        encoder_pcm = group->pcm_buffer.data();
    }

    /* 第六步：将适配后的 PCM 同步送入具体编码器，输出数据由编码器实例持有。 */
    if (group->encoder->encode(encoder_pcm, encoder_samples, input.pts_us, output) != 0) {
        LOG_ERROR("AudioEncoderManager encode failed: codec group_id=%llu samples=%d rate=%d channels=%d",
                  static_cast<unsigned long long>(group_id),
                  encoder_samples,
                  group->config.sample_rate,
                  group->config.encoder_channels);
        return -1;
    }
    return 0;
}

int AudioEncoderManager::drain(AudioEncoderGroupId group_id, AudioEncoderOutput *output)
{
    AudioEncoder *instance = encoder(group_id);
    return instance ? instance->drain(output) : -1;
}

int AudioEncoderManager::resetAfterGap(AudioEncoderGroupId group_id)
{
    AudioEncoder *instance = encoder(group_id);
    return instance ? instance->resetAfterGap() : -1;
}

void AudioEncoderManager::clear()
{
    if (!impl_)
        return;
    impl_->key_to_group.clear();
    impl_->groups.clear();
}

} // namespace rkmedia
