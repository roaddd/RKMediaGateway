/** @file mediaHevc.h
 *  @brief HEVC Annex-B 访问单元与解码配置的公共接口。
 */
#ifndef RKMEDIA_HEVC_H
#define RKMEDIA_HEVC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MEDIA_HEVC_IDR_W_RADL = 19,
    MEDIA_HEVC_IDR_N_LP = 20,
    MEDIA_HEVC_VPS = 32,
    MEDIA_HEVC_SPS = 33,
    MEDIA_HEVC_PPS = 34,
    MEDIA_HEVC_AUD = 35,
    MEDIA_HEVC_PARAMETER_SET_MAX = 4096,
    MEDIA_HEVC_CONFIG_MAX = 23 + 3 * (5 + MEDIA_HEVC_PARAMETER_SET_MAX)
};

typedef struct {
    const uint8_t *data; /* 借用输入缓冲，指向不带起始码的两个字节 NAL 头。 */
    size_t size;        /* NAL 头与负载的合计字节数。 */
    unsigned type;      /* HEVC nal_unit_type。 */
} MediaHevcNal;

typedef struct {
    size_t size;                            /* 有效参数集字节数，零表示尚未接收。 */
    uint8_t data[MEDIA_HEVC_PARAMETER_SET_MAX]; /* 包含 NAL 头，不含 Annex-B 起始码。 */
} MediaHevcParameterSet;

/** RK3568 MPP 每个编码实例使用一组 VPS/SPS/PPS，按 NAL 类型 32 至 34 存储。 */
typedef struct {
    MediaHevcParameterSet sets[3];
} MediaHevcConfig;

/** 从 offset=0 开始遍历一个 Annex-B 访问单元；返回 1（NAL）、0（结束）或 -1（格式错误）。 */
int media_hevc_next_nal(const uint8_t *data, size_t size, size_t *offset, MediaHevcNal *nal);

/** 检查完整访问单元是否包含可用于重连和切片的 IDR。 */
int media_hevc_has_idr(const uint8_t *data, size_t size);

/** 缓存单个 VPS/SPS/PPS；返回 1（变化）、0（无需更新）或 -1（超出缓存）。 */
int media_hevc_update_config(MediaHevcConfig *config, const MediaHevcNal *nal);

/** 判断是否已具备三类参数集。 */
int media_hevc_config_ready(const MediaHevcConfig *config);

/** 将 AU 转成四字节长度前缀样本，移除参数集、AUD；无 VCL 时返回零长度。 */
int media_hevc_make_sample(const uint8_t *data, size_t size, MediaHevcConfig *config,
                            uint8_t *output, size_t capacity, size_t *length,
                            int *idr, int *config_changed);

/** 写出 ISO/IEC 14496-15 HEVCDecoderConfigurationRecord 的有效负载，NAL 长度字段为四字节。 */
int media_hevc_write_config(const MediaHevcConfig *config, uint8_t *output, size_t capacity,
                            size_t *length);

#ifdef __cplusplus
}
#endif
#endif
