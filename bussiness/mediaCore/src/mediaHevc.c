#include "mediaHevc.h"
#include "logger.h"

#include <string.h>

/**
 * @brief 从指定位置查找 Annex-B 起始码的 00 00 01 后缀。
 * @param data 输入字节缓冲。
 * @param size 输入字节数。
 * @param offset 查找起点。
 * @return 后缀的偏移，找不到时返回 size。
 */
static size_t find_start(const uint8_t *data, size_t size, size_t offset)
{
    for (size_t i = offset; i < size && size - i >= 3; ++i) {
        if (!data[i] && !data[i + 1] && data[i + 2] == 1)
            return i;
    }
    return size;
}

/**
 * @brief 读取完整 Annex-B 访问单元中的下一个 NAL。
 * @param data 由调用方持有的访问单元。
 * @param size 输入字节数。
 * @param[in,out] offset 首次置零，成功后指向下个起始码或缓冲末尾。
 * @param[out] nal 不带起始码的借用视图。
 * @return 1 表示取得 NAL，0 表示遍历结束，-1 表示格式或参数错误。
 */
int media_hevc_next_nal(const uint8_t *data, size_t size, size_t *offset, MediaHevcNal *nal)
{
    if (!data || !offset || !nal || *offset > size) {
        LOG_ERROR("HEVC Annex-B reader invalid arguments size=%zu", size);
        return -1;
    }
    if (*offset == size)
        return 0;
    const size_t prefix = find_start(data, size, *offset);
    for (size_t i = *offset; i < prefix; ++i) {
        if (data[i]) {
            LOG_ERROR("HEVC Annex-B unexpected byte before start code offset=%zu", i);
            return -1;
        }
    }
    if (prefix == size) {
        LOG_ERROR("HEVC Annex-B start code missing offset=%zu size=%zu", *offset, size);
        return -1;
    }
    const size_t start = prefix + 3;
    *offset = find_start(data, size, start);
    size_t end = *offset;
    /* 剔除 Annex-B 的尾零和下一条四字节起始码的首个零。 */
    while (end > start && !data[end - 1])
        --end;
    /* forbidden_zero_bit 为零，nuh_temporal_id_plus1 不得为零。 */
    if (end - start < 2 || (data[start] & 0x80) || !(data[start + 1] & 7)) {
        LOG_ERROR("HEVC Annex-B invalid NAL header offset=%zu bytes=%zu", start, end - start);
        return -1;
    }
    nal->data = data + start;
    nal->size = end - start;
    nal->type = (data[start] >> 1) & 0x3f;
    return 1;
}

/**
 * @brief 检查完整访问单元是否包含 IDR_W_RADL 或 IDR_N_LP。
 * @param data Annex-B 访问单元。
 * @param size 输入字节数。
 * @return 合法访问单元含 IDR 时返回 1，否则返回 0。解析失败由 NAL 遍历器记录。
 */
int media_hevc_has_idr(const uint8_t *data, size_t size)
{
    size_t offset = 0;
    MediaHevcNal nal;
    int result;
    int idr = 0;
    while ((result = media_hevc_next_nal(data, size, &offset, &nal)) > 0) {
        if (nal.type == MEDIA_HEVC_IDR_W_RADL || nal.type == MEDIA_HEVC_IDR_N_LP)
            idr = 1;
    }
    return result == 0 && idr;
}

/**
 * @brief 缓存一条 VPS/SPS/PPS 的完整字节，供静态解码配置和 IDR 使用。
 * @param[in,out] config 跨访问单元保存的参数集。
 * @param nal 借用的 NAL 视图，数据包含两字节 NAL 头。
 * @return 1 表示更新，0 表示相同或非参数集，-1 表示参数非法或容量不足。
 */
int media_hevc_update_config(MediaHevcConfig *config, const MediaHevcNal *nal)
{
    if (!config || !nal || !nal->data) {
        LOG_ERROR("HEVC parameter set cache received null arguments");
        return -1;
    }
    if (nal->type < MEDIA_HEVC_VPS || nal->type > MEDIA_HEVC_PPS)
        return 0;
    MediaHevcParameterSet *set = &config->sets[nal->type - MEDIA_HEVC_VPS];
    if (nal->size < 3 || nal->size > sizeof(set->data)) {
        LOG_ERROR("HEVC invalid parameter set type=%u bytes=%zu capacity=%zu",
                  nal->type, nal->size, sizeof(set->data));
        return -1;
    }
    if (set->size == nal->size && memcmp(set->data, nal->data, nal->size) == 0)
        return 0;
    /* 清空尾部，方便录像以完整配置快照比较是否需要重新切片。 */
    memset(set->data, 0, sizeof(set->data));
    memcpy(set->data, nal->data, nal->size);
    set->size = nal->size;
    return 1;
}

/**
 * @brief 检查 VPS、SPS、PPS 是否均已收到且长度在缓存范围内。
 * @param config 当前参数集快照，允许为空。
 * @return 参数集齐备时为 1，等待参数集或输入为空时为 0。
 */
int media_hevc_config_ready(const MediaHevcConfig *config)
{
    if (!config)
        return 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (config->sets[i].size < 3 || config->sets[i].size > MEDIA_HEVC_PARAMETER_SET_MAX)
            return 0;
    }
    return 1;
}

/**
 * @brief 将 Annex-B 访问单元转换为容器使用的四字节长度前缀样本。
 * @param data 输入访问单元。
 * @param size 输入字节数。
 * @param[in,out] config 参数集缓存；完整访问单元解析成功后才提交更新。
 * @param output 调用方提供的不重叠样本缓冲。
 * @param capacity 样本缓冲容量。
 * @param[out] length 样本字节数，无视频编码片时为零。
 * @param[out] idr 存在 IDR 时置 1。
 * @param[out] config_changed 参数集内容变化时置 1。
 * @return 成功为 0，格式或容量错误为 -1；失败时输出值不可用。
 */
int media_hevc_make_sample(const uint8_t *data, size_t size, MediaHevcConfig *config,
                            uint8_t *output, size_t capacity, size_t *length,
                            int *idr, int *config_changed)
{
    if (!data || !size || !config || !output || !length || !idr || !config_changed) {
        LOG_ERROR("HEVC sample conversion invalid arguments size=%zu capacity=%zu", size, capacity);
        return -1;
    }
    size_t offset = 0, written = 0;
    MediaHevcNal nal, parameter_sets[3] = {{0}};
    int result, has_vcl = 0;
    *idr = 0;
    *config_changed = 0;
    while ((result = media_hevc_next_nal(data, size, &offset, &nal)) > 0) {
        if (nal.type >= MEDIA_HEVC_VPS && nal.type <= MEDIA_HEVC_PPS) {
            /* 解析完整 AU 之后再提交参数集，避免截断包污染后续 IDR 的配置。 */
            if (nal.size < 3 || nal.size > MEDIA_HEVC_PARAMETER_SET_MAX) {
                LOG_ERROR("HEVC sample contains invalid parameter set type=%u size=%zu", nal.type, nal.size);
                return -1;
            }
            parameter_sets[nal.type - MEDIA_HEVC_VPS] = nal;
            continue;
        }
        if (nal.type == MEDIA_HEVC_AUD)
            continue;
        if (nal.size > UINT32_MAX || capacity - written < 4 || nal.size > capacity - written - 4) {
            LOG_ERROR("HEVC sample exceeds output capacity nal=%zu written=%zu capacity=%zu",
                      nal.size, written, capacity);
            return -1;
        }
        output[written++] = (uint8_t)(nal.size >> 24);
        output[written++] = (uint8_t)(nal.size >> 16);
        output[written++] = (uint8_t)(nal.size >> 8);
        output[written++] = (uint8_t)nal.size;
        memcpy(output + written, nal.data, nal.size);
        written += nal.size;
        has_vcl |= nal.type < MEDIA_HEVC_VPS;
        *idr |= nal.type == MEDIA_HEVC_IDR_W_RADL || nal.type == MEDIA_HEVC_IDR_N_LP;
    }
    if (result < 0)
        return -1;
    for (unsigned i = 0; i < 3; ++i) {
        if (parameter_sets[i].data)
            *config_changed |= media_hevc_update_config(config, &parameter_sets[i]);
    }
    /* 仅含 SEI 等辅助 NAL 时没有可写入时间轴的视频样本。 */
    *length = has_vcl ? written : 0;
    return 0;
}

typedef struct {
    const uint8_t *data; /* SPS 的 RBSP，已剔除防竞争字节。 */
    size_t bits;        /* RBSP 总位数。 */
    size_t position;    /* 当前位下标。 */
    int failed;         /* 位流截断，后续读取保持失败。 */
} HevcBits;

/**
 * @brief 以从高位到低位的顺序读取固定宽度的 SPS 字段。
 * @param[in,out] bits 位游标及截断标志。
 * @param count 读取位数，范围为 0 到 32。
 * @return 读取值；截断时置失败标志并返回 0。
 */
static unsigned read_bits(HevcBits *bits, unsigned count)
{
    unsigned value = 0;
    if (count > bits->bits - bits->position) {
        bits->failed = 1;
        return 0;
    }
    while (count--) {
        size_t bit = bits->position++;
        value = (value << 1) | ((bits->data[bit / 8] >> (7 - bit % 8)) & 1);
    }
    return value;
}

/**
 * @brief 跳过固定长度的 SPS 字段。
 * @param[in,out] bits 位游标；超出缓冲时记录截断。
 * @param count 跳过的位数。
 */
static void skip_bits(HevcBits *bits, size_t count)
{
    if (count > bits->bits - bits->position)
        bits->failed = 1;
    else
        bits->position += count;
}

/**
 * @brief 读取无符号 Exp-Golomb 字段。
 * @param[in,out] bits 位游标及溢出、截断标志。
 * @return 解码值；调用方须检查 bits->failed 才能使用该值。
 */
static unsigned read_ue(HevcBits *bits)
{
    unsigned zeros = 0;
    while (!bits->failed && !read_bits(bits, 1)) {
        if (++zeros >= 32) {
            bits->failed = 1;
            return 0;
        }
    }
    return ((1u << zeros) - 1u) + read_bits(bits, zeros);
}

/**
 * @brief 从 SPS 提取 hvcC 所需的 profile、tier、level、色度和位深。
 * @param sps 已校验长度的 SPS，包含两字节 NAL 头。
 * @param output 至少 23 字节的 hvcC 固定头区域。
 * @return 解析成功为 0，SPS 截断或字段非法为 -1，由序列化入口统一记录。
 */
static int write_sps_fields(const MediaHevcParameterSet *sps, uint8_t *output)
{
    uint8_t rbsp[MEDIA_HEVC_PARAMETER_SET_MAX];
    size_t length = 0;     /* 剔除防竞争字节后的有效 RBSP 字节数。 */
    unsigned zeros = 0;    /* 识别 00 00 03 所需的连续零计数。 */
    for (size_t i = 2; i < sps->size; ++i) {
        uint8_t byte = sps->data[i];
        if (zeros == 2 && byte == 3) {
            zeros = 0;
            continue;
        }
        rbsp[length++] = byte;
        zeros = byte ? 0 : zeros + 1;
    }
    /* 1 字节 SPS 前缀后紧跟 12 字节 general profile_tier_level。 */
    if (length < 13)
        return -1;
    unsigned sublayers = (rbsp[0] >> 1) & 7;
    if (sublayers > 6)
        return -1;
    memcpy(output + 1, rbsp + 1, 12);
    HevcBits bits = {rbsp, length * 8, 13 * 8, 0};
    /* 每个子层依次有 profile_present 和 level_present 两位。未使用槽是保留位。 */
    unsigned sublayer_flags[6];
    for (unsigned i = 0; i < sublayers; ++i)
        sublayer_flags[i] = read_bits(&bits, 2);
    if (sublayers)
        skip_bits(&bits, 2 * (8 - sublayers));
    for (unsigned i = 0; i < sublayers; ++i) {
        if (sublayer_flags[i] & 2)
            skip_bits(&bits, 88); /* sub_layer_profile_* 及约束字段。 */
        if (sublayer_flags[i] & 1)
            skip_bits(&bits, 8); /* sub_layer_level_idc。 */
    }
    read_ue(&bits); /* sps_seq_parameter_set_id */
    unsigned chroma = read_ue(&bits);
    if (chroma == 3)
        read_bits(&bits, 1); /* separate_colour_plane_flag */
    read_ue(&bits); /* pic_width_in_luma_samples */
    read_ue(&bits); /* pic_height_in_luma_samples */
    if (read_bits(&bits, 1)) {
        for (unsigned i = 0; i < 4; ++i)
            read_ue(&bits); /* conformance window offsets */
    }
    unsigned luma = read_ue(&bits);
    unsigned chroma_depth = read_ue(&bits);
    if (bits.failed || chroma > 3 || luma > 7 || chroma_depth > 7)
        return -1;
    output[16] = (uint8_t)(0xfc | chroma);
    output[17] = (uint8_t)(0xf8 | luma);
    output[18] = (uint8_t)(0xf8 | chroma_depth);
    output[21] = (uint8_t)(((sublayers + 1) << 3) | ((rbsp[0] & 1) << 2) | 3);
    return 0;
}

/**
 * @brief 序列化 RTMP 和 MP4 共用的 HEVCDecoderConfigurationRecord。
 * @param config 已收齐的 VPS、SPS、PPS。
 * @param output 解码配置记录的输出缓冲。
 * @param capacity 输出缓冲容量。
 * @param[out] length 成功时写入的字节数。
 * @return 成功为 0，参数集无效、缓冲不足或 SPS 无法解析时为 -1。
 */
int media_hevc_write_config(const MediaHevcConfig *config, uint8_t *output, size_t capacity,
                            size_t *length)
{
    if (!config || !output || !length || !media_hevc_config_ready(config)) {
        LOG_ERROR("HEVC decoder configuration requires three valid parameter sets and an output buffer");
        return -1;
    }
    size_t needed = 23;
    for (unsigned i = 0; i < 3; ++i)
        needed += 5 + config->sets[i].size;
    if (capacity < needed) {
        LOG_ERROR("HEVC decoder configuration buffer too small needed=%zu capacity=%zu", needed, capacity);
        return -1;
    }
    memset(output, 0, 23);
    output[0] = 1;    /* configurationVersion */
    output[13] = 0xf0; /* min_spatial_segmentation_idc 未指定 */
    output[15] = 0xfc; /* parallelismType 未指定 */
    output[22] = 3;    /* 三个完整的参数集数组 */
    if (write_sps_fields(&config->sets[MEDIA_HEVC_SPS - MEDIA_HEVC_VPS], output) != 0) {
        LOG_ERROR("HEVC decoder configuration failed to parse SPS fields");
        return -1;
    }
    size_t offset = 23;
    for (unsigned i = 0; i < 3; ++i) {
        const MediaHevcParameterSet *set = &config->sets[i];
        output[offset++] = (uint8_t)(0x80 | (MEDIA_HEVC_VPS + i));
        output[offset++] = 0;
        output[offset++] = 1; /* 当前数组仅含一个参数集。 */
        output[offset++] = (uint8_t)(set->size >> 8);
        output[offset++] = (uint8_t)set->size;
        memcpy(output + offset, set->data, set->size);
        offset += set->size;
    }
    *length = offset;
    return 0;
}
