/** @file fmp4Muxer.h
 *  @brief 录像线程使用的 fMP4 封装接口及样本描述。
 */
#ifndef RKIPCAM_FMP4_MUXER_H
#define RKIPCAM_FMP4_MUXER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "mediaHevc.h"

/** @brief 每条音视频轨道分别使用的容量上限，单位为样本。
 *
 * 录像输入队列和 fragment 封装缓存各自使用此上限。一个视频访问单元或一帧 AAC 各算一个样本。
 */
#define FMP4_MAX_SAMPLES 512

/** @brief 内存中的 SPS/PPS 缓存，由样本描述写入函数序列化为 avcC box。 */
typedef struct {
    uint8_t sps[512];
    uint8_t pps[512];
    size_t sps_size;          /**< SPS NAL 字节数，0 表示尚未取得。 */
    size_t pps_size;          /**< PPS NAL 字节数，0 表示尚未取得。 */
} Fmp4AvcConfig;

/** @brief 一个待写媒体样本的内存描述，封装器分别写入 trun 和 mdat。 */
typedef struct {
    const uint8_t *data;      /**< mdat 样本；视频 NAL 使用长度前缀，音频为 raw AAC。调用方持有所有权。 */
    uint32_t size;           /**< trun.sample_size，视频样本包含每个 NAL 的长度前缀。 */
    uint32_t duration;       /**< trun.sample_duration，采用所属轨道的 timescale。 */
    int keyframe;            /**< 视频的同步标志，供封装器设置 trun.sample_flags。 */
} Fmp4Sample;

typedef struct {
    Fmp4Sample samples[FMP4_MAX_SAMPLES];
    size_t count;
    uint64_t decode_time;    /**< 本 fragment 首个样本的 DTS，采用所属轨道的 timescale。 */
} Fmp4Track;

/**
 * @brief 解析 H.264 访问单元并更新参数集缓存。
 * @param src Annex-B 输入数据。
 * @param size 输入字节数。
 * @param[in,out] avc 跨包保存的 SPS/PPS，供 fmp4_write_init() 构造 avcC。
 * @param[out] out 待写入 mdat 的 AVCC 样本，NAL 前缀结构见 fmp4Muxer.c 的位图。
 * 样本内存由调用方释放。
 * @param[out] out_size 样本字节数，只有参数集或辅助 NAL 时为零。
 * @param[out] idr 样本包含 IDR 时为 1。
 * @return 0 表示已解析，-1 表示格式、参数集长度或分配失败。
 */
int fmp4_avc_sample(const uint8_t *src, size_t size, Fmp4AvcConfig *avc,
                    uint8_t **out, uint32_t *out_size, int *idr);
/**
 * @brief 用已解析的参数集写独立文件的 ftyp/moov。
 * @param file 已打开的目标文件。
 * @param width 视频宽度，单位像素。
 * @param height 视频高度，单位像素。
 * @param audio 非零时声明 48 kHz 单声道 AAC-LC 轨道。
 * @param avc H.264 参数集；使用 HEVC 时传 NULL。
 * @param hevc HEVC 参数集；使用 H.264 时传 NULL。
 * @return 0 表示完整写入 stdio，-1 表示构造或写入失败。
 */
int fmp4_write_init(FILE *file, unsigned width, unsigned height, int audio,
                    const Fmp4AvcConfig *avc, const MediaHevcConfig *hevc);
/**
 * @brief 计算待写 moof/mdat 的完整字节数，供存储配额检查。
 * @param video 视频轨样本。
 * @param audio 音频轨样本。
 * @return 头部与样本负载合计的字节数，轨道参数非法时返回 0。
 */
uint64_t fmp4_fragment_size(const Fmp4Track *video, const Fmp4Track *audio);
/**
 * @brief 写入一组 moof/mdat，调用方负责刷新和同步。
 * @param file 已打开并写好初始化段的文件。
 * @param sequence 写入 mfhd 的片段序号。
 * @param video 视频轨，count 为零时省略此轨。
 * @param audio 音频轨，count 为零时省略此轨。
 * @return 0 表示完整写入 stdio，-1 表示失败，文件尾部可能不完整。
 */
int fmp4_write_fragment(FILE *file, uint32_t sequence,
                        const Fmp4Track *video, const Fmp4Track *audio);

#endif
