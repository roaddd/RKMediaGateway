/**
 * @file fmp4Muxer.c
 * @brief 把 Annex-B H.264/H.265 和 AAC 样本封装为 fragmented MP4。
 * @details 当前录像文件的顶层布局。从上往下是 box 的写入顺序，box 大小可变。
 *
 * @verbatim
 * +---------------------------------------------------------------+
 * |                             ftyp                              |
 * +---------------------------------------------------------------+
 * |      moov (track descriptions and decoder configuration)      |
 * +---------------------------------------------------------------+
 * |                            moof #1                            |
 * +---------------------------------------------------------------+
 * |                            mdat #1                            |
 * +---------------------------------------------------------------+
 * |                            moof #2                            |
 * +---------------------------------------------------------------+
 * |                            mdat #2                            |
 * +---------------------------------------------------------------+
 * |                              ...                              |
 * +---------------------------------------------------------------+
 * @endverbatim
 *
 * moov 描述轨道和解码配置，avcC 内的 SPS/PPS 在这里写入。
 * moof 描述一批样本的时间和位置，对应的 H.264/AAC 样本字节写入 mdat。
 * 下文位图按 RFC 的方式从最左边的高位标为 0，多字节整数使用大端序。
 * 有冒号的行代表变长内容，图示不引入对齐填充。
 */
#include "fmp4Muxer.h"
#include "recordLog.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* box 头使用固定缓冲区，样本负载直接写入文件。 */
typedef struct {
    uint8_t bytes[32768]; /* 当前初始化段或 fragment 的头部缓冲。 */
    size_t size;          /* 已写入缓冲区的字节数。 */
    int failed;          /* 锁存溢出状态，调用方据此放弃整组头部。 */
} BoxWriter;

/** @brief 向有界 box 缓冲追加数据，溢出后标记整组 header 无效。 */
static void write_bytes(BoxWriter *w, const void *data, size_t len)
{
    if (len > sizeof(w->bytes) - w->size)
    {
        w->failed = 1;
        return;
    }
    memcpy(w->bytes + w->size, data, len);
    w->size += len;
}

/** @brief 写入 box 规范中的保留字节或空表字段。 */
static void zeros(BoxWriter *w, size_t len)
{
    static const uint8_t zero[32];
    while (len >= sizeof(zero))
    {
        write_bytes(w, zero, sizeof(zero));
        len -= sizeof(zero);
    }
    write_bytes(w, zero, len);
}

/** @brief 写入 16 位大端字段，调用方负责检查字段取值范围。 */
static void put16(BoxWriter *w, uint32_t value)
{
    uint8_t bytes[] = {value >> 8, value};
    write_bytes(w, bytes, sizeof(bytes));
}

/** @brief 将 32 位字段写入现有地址，用于 box 长度和数据偏移回填。 */
static void store32(uint8_t *data, uint32_t value)
{
    data[0] = value >> 24;
    data[1] = value >> 16;
    data[2] = value >> 8;
    data[3] = value;
}

/** @brief 追加 32 位大端字段。 */
static void put32(BoxWriter *w, uint32_t value)
{
    uint8_t bytes[4];
    store32(bytes, value);
    write_bytes(w, bytes, sizeof(bytes));
}

/**
 * @brief 开始一个 box，返回待回填长度字段的偏移。
 * @details 本模块写入的普通 box 头由 Size 和 Type 组成。
 *
 * @verbatim
 *  0               1               2               3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                             Size                              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                         Type (FourCC)                         |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |    Version    |                     Flags                     |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * @endverbatim
 *
 * Size 包含 box 头，由 end_box() 在写完该 box 后回填。普通 box 在 Type
 * 之后直接写 payload。使用 FullBox 的地方才追加第三行的 Version 和 Flags。
 */
static size_t box(BoxWriter *w, const char *type)
{
    size_t start = w->size;
    put32(w, 0);
    write_bytes(w, type, 4);
    return start;
}

/** @brief 用当前写入位置回填 box 长度，长度包含头部。 */
static void end_box(BoxWriter *w, size_t start)
{
    if (!w->failed)
        store32(w->bytes + start, (uint32_t)(w->size - start));
}

/** @brief 写入 mvhd/tkhd 使用的单位变换矩阵。 */
static void matrix(BoxWriter *w)
{
    put32(w, 0x10000);
    zeros(w, 12);
    put32(w, 0x10000);
    zeros(w, 12);
    put32(w, 0x40000000);
}

/** @brief 找到三字节或四字节 Annex-B 起始码中共同的 00 00 01 后缀。 */
static size_t start_code(const uint8_t *src, size_t pos, size_t size)
{
    for (; pos + 2 < size; ++pos)
    {
        if (!src[pos] && !src[pos + 1] && src[pos + 2] == 1)
            return pos;
    }
    return size;
}

/**
 * @details Annex-B 使用 00 00 01 或 00 00 00 01 作为 NAL 起始码。
 * 转换后的 MP4 视频样本重复下面的结构，每个 NAL 写一个长度前缀。
 *
 * @verbatim
 *  0               1               2               3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                        NAL Unit Length                        |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * :               NAL Unit (Header and Payload) ...               :
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * @endverbatim
 *
 * Length 统计紧随其后的一个 NAL，包含它的 NAL 头。
 * out_size 统计整个样本，包括所有 NAL 长度前缀。样本之后直接写入 mdat。
 * SPS/PPS 单独保存到 avc 参数中，开文件时由 sample_description() 写入 avcC。
 */
int fmp4_avc_sample(const uint8_t *src, size_t size, Fmp4AvcConfig *avc,
                    uint8_t **out, uint32_t *out_size, int *idr)
{
    if (!out || !out_size || !idr)
    {
        LOG_ERROR("record: missing result pointer for Annex-B conversion");
        errno = EINVAL;
        return -1;
    }

    size_t used = 0;
    int has_slice = 0;
    uint8_t *data;

    *out = NULL;
    *out_size = 0;
    *idr = 0;
    if (!src || !size || !avc)
    {
        LOG_ERROR("record: missing Annex-B input or AVC configuration (bytes=%zu)", size);
        errno = EINVAL;
        return -1;
    }
    if (size > UINT32_MAX / 2)
    {
        LOG_ERROR("record: Annex-B sample exceeds AVCC conversion limit (bytes=%zu)", size);
        errno = EOVERFLOW;
        return -1;
    }
    size_t marker = start_code(src, 0, size);
    if (marker == size)
    {
        LOG_ERROR("record: Annex-B sample is missing a start code (bytes=%zu)", size);
        errno = EINVAL;
        return -1;
    }
    data = malloc(size * 2);
    if (!data)
    {
        RECORD_LOG_ERRNO("allocate AVCC sample buffer", "H.264");
        return -1;
    }
    while (marker < size)
    {
        size_t start = marker + 3;
        size_t end;
        size_t len;
        unsigned type;
        /* 起始码搜索以三字节后缀为准，清掉前一 NAL 末尾及四字节起始码多出的零。 */
        marker = start_code(src, start, size);
        end = marker;
        while (end > start && src[end - 1] == 0)
            --end;
        len = end - start;
        if (!len)
            continue;
        /*
         * H.264 NAL 第一个字节（起始码之后）：
         *
         *  0
         *  0 1 2 3 4 5 6 7
         * +-+-+-+-+-+-+-+-+
         * |F|NRI|  Type   |
         * +-+-+-+-+-+-+-+-+
         *
         * F 为 forbidden_zero_bit，NRI 为 nal_ref_idc。
         * Type 取低 5 位。5 = IDR slice，7 = SPS，8 = PPS。
         */
        type = src[start] & 31;
        /* SPS/PPS 更新参数集缓存，最终由 avcC 描述，不写进媒体样本。 */
        if (type == 7 || type == 8)
        {
            if (len > sizeof(avc->sps) || (type == 7 && len < 4))
            {
                LOG_ERROR("record: invalid H.264 parameter set (NAL type=%u, bytes=%zu)", type, len);
                free(data);
                errno = EINVAL;
                return -1;
            }
            if (type == 7)
            {
                memcpy(avc->sps, src + start, len);
                avc->sps_size = len;
            }
            else
            {
                memcpy(avc->pps, src + start, len);
                avc->pps_size = len;
            }
            continue;
        }
        if (type == 5)
            *idr = 1;
        if (type >= 1 && type <= 5)
            has_slice = 1;
        /* AVCC 样本以四字节大端长度替换 Annex-B 起始码。 */
        store32(data + used, (uint32_t)len);
        memcpy(data + used + 4, src + start, len);
        used += 4 + len;
    }
    /* 仅有参数集或辅助 NAL 时保留解析结果，不生成没有图像的样本。 */
    if (!has_slice)
    {
        free(data);
        return 0;
    }
    *out = data;
    *out_size = (uint32_t)used;
    return 0;
}

/**
 * @brief 写入视频样本描述 avc1/avcC、hvc1/hvcC 或音频描述 mp4a/esds。
 * @param w box 头部缓冲。
 * @param audio 非零时生成 AAC 描述。
 * @param width 视频宽度，单位像素。
 * @param height 视频高度，单位像素。
 * @param avc H.264 参数集，音频或 HEVC 分支不使用。
 * @param hvcc HEVC 解码配置记录；NULL 表示没有 HEVC 轨道。
 * @param hvcc_size HEVC 解码配置记录的有效字节数。
 */
static void sample_description(BoxWriter *w, int audio, unsigned width, unsigned height,
                               const Fmp4AvcConfig *avc, const uint8_t *hvcc, size_t hvcc_size)
{
    size_t desc = box(w, "stsd");
    put32(w, 0);
    put32(w, 1);
    size_t sample = box(w, audio ? "mp4a" : (hvcc ? "hvc1" : "avc1"));
    zeros(w, 6);
    put16(w, 1);
    if (audio)
    {
        /*
         * esds 内是 MPEG-4 描述符。十六进制 tag 03、04、05、06
         * 分别标记 ES、解码器配置、解码器专用配置和 SL 配置。
         * tag 05 中的 AudioSpecificConfig = 0x11 0x88。
         *
         *  0               1
         *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * | AOT = 2 | SFI=3 | CC=1  |GA=0 |
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         *
         * AOT 为 audioObjectType（AAC-LC）。SFI 为 samplingFrequencyIndex（48 kHz）。
         * CC 为 channelConfiguration（单声道）。GA 为三个 AAC 配置标志，均为 0。
         * 每帧包含 1024 个采样，mdat 中写入 raw AAC。
         */
        static const uint8_t esds[] = {
            3, 25, 0, 2, 0, 4, 17, 0x40, 0x15, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 5, 2, 0x11, 0x88, 6, 1, 2
        };
        zeros(w, 8);
        put16(w, 1);
        put16(w, 16);
        put32(w, 0);
        put32(w, 48000U << 16);
        size_t config = box(w, "esds");
        put32(w, 0);
        write_bytes(w, esds, sizeof(esds));
        end_box(w, config);
    }
    else
    {
        /*
         * avc1 内的 avcC payload，即 AVCDecoderConfigurationRecord。
         * 本实现写一个 SPS 和一个 PPS，布局从 avcC 的 8 字节 box 头之后开始。
         *
         *  0               1               2               3
         *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |  Version = 1  |  AVC Profile  | Compatibility |   AVC Level   |
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * | Reserved  |L-1| Res | SPS Cnt |          SPS Length           |
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * :                  SPS NAL Unit (variable) ...                  :
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |   PPS Count   |          PPS Length           |  PPS NAL ...  |
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * :           PPS NAL Unit (continued, if present) ...            :
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         *
         * Version 对应 configurationVersion。Profile、Compatibility 和 Level
         * 取自 SPS NAL 头后面的三个字节。
         * Reserved 和 Res 保留位全部为 1。L-1 是 lengthSizeMinusOne，值为 3。
         * SPS Cnt 和 PPS Count 都为 1。两种参数集各用 16 位长度，长度包含 NAL 头。
         * L-1 + 1 得到 mdat 样本中每个 NAL 的前缀宽度，即 4 字节。
         */
        static const uint8_t avcc_header[] = {0xff, 0xe1}; /* 四字节 NAL 长度，一个 SPS。 */
        zeros(w, 16);
        put16(w, width);
        put16(w, height);
        put32(w, 72U << 16);
        put32(w, 72U << 16);
        put32(w, 0);
        put16(w, 1);
        zeros(w, 32);
        put16(w, 24);
        put16(w, 0xffff);
        if (hvcc)
        {
            /* hvc1 要求解码参数集全部由样本描述携带，mdat 不再重复。 */
            size_t config = box(w, "hvcC");
            write_bytes(w, hvcc, hvcc_size);
            end_box(w, config);
            end_box(w, sample);
            end_box(w, desc);
            return;
        }
        size_t config = box(w, "avcC");
        uint8_t one = 1;
        write_bytes(w, &one, 1);
        write_bytes(w, avc->sps + 1, 3); /* profile、兼容位、level。 */
        write_bytes(w, avcc_header, sizeof(avcc_header));
        put16(w, (uint32_t)avc->sps_size);
        write_bytes(w, avc->sps, avc->sps_size);
        write_bytes(w, &one, 1);
        put16(w, (uint32_t)avc->pps_size);
        write_bytes(w, avc->pps, avc->pps_size);
        if (avc->sps[1] == 100)
        {
            /*
             * profile_idc == 100 时追加 4 字节扩展 0xfd 0xf8 0xf8 0x00。
             *
             *  0               1               2               3
             *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
             * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
             * | Reserved  |CF |Reserved |Luma |Reserved |  C  |  SPS Ext Cnt  |
             * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
             *
             * 保留位全为 1。CF 为 chroma_format，值 1 表示 4:2:0。
             * Luma 和 C 为亮度和色度的 bit_depth_minus8，值均为 0，表示 8-bit。
             * SPS Ext Cnt 为 SPS 扩展的个数，此处为 0。
             */
            static const uint8_t extension[] = {0xfd, 0xf8, 0xf8, 0};
            write_bytes(w, extension, sizeof(extension));
        }
        end_box(w, config);
    }
    end_box(w, sample);
    end_box(w, desc);
}

/**
 * @brief 写入单条音频或视频轨道的初始化描述。
 * @param w 初始化段的 box 写入器。
 * @param audio 非零时写 AAC 轨。
 * @param width 视频宽度，单位像素。
 * @param height 视频高度，单位像素。
 * @param avc AVC 参数集，仅用于 AVC 视频轨。
 * @param hvcc HEVC 解码配置记录，仅用于 HEVC 视频轨。
 * @param hvcc_size HEVC 解码配置记录字节数。
 * @details 分片模式的初始样本表为空。每个 fragment 提供对应样本位置和时长。
 */
static void track(BoxWriter *w, int audio, unsigned width, unsigned height,
                  const Fmp4AvcConfig *avc, const uint8_t *hvcc, size_t hvcc_size)
{
    size_t trak = box(w, "trak");
    size_t tkhd = box(w, "tkhd");
    put32(w, 7);
    zeros(w, 8);
    put32(w, audio ? 2 : 1); /* 固定 track ID，与 trex 和 tfhd 对应。 */
    zeros(w, 20);
    put16(w, audio ? 0x100 : 0);
    put16(w, 0);
    matrix(w);
    put32(w, audio ? 0 : width << 16);
    put32(w, audio ? 0 : height << 16);
    end_box(w, tkhd);

    size_t mdia = box(w, "mdia");
    size_t mdhd = box(w, "mdhd");
    zeros(w, 12);
    put32(w, audio ? 48000 : 90000);
    put32(w, 0);
    put16(w, 0x55c4); /* und */
    put16(w, 0);
    end_box(w, mdhd);
    size_t hdlr = box(w, "hdlr");
    zeros(w, 8);
    write_bytes(w, audio ? "soun" : "vide", 4);
    zeros(w, 13);
    end_box(w, hdlr);

    size_t minf = box(w, "minf");
    size_t header = box(w, audio ? "smhd" : "vmhd");
    put32(w, audio ? 0 : 1);
    zeros(w, audio ? 4 : 8);
    end_box(w, header);
    size_t dinf = box(w, "dinf");
    size_t dref = box(w, "dref");
    put32(w, 0);
    put32(w, 1);
    size_t url = box(w, "url ");
    put32(w, 1);
    end_box(w, url);
    end_box(w, dref);
    end_box(w, dinf);
    size_t stbl = box(w, "stbl");
    sample_description(w, audio, width, height, avc, hvcc, hvcc_size);
    /* 分片中的样本由各自的 trun 索引，初始化段保留必要的空样本表。 */
    const char *tables[] = {"stts", "stsc", "stsz", "stco"};
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); ++i)
    {
        size_t table = box(w, tables[i]);
        zeros(w, i == 2 ? 12 : 8);
        end_box(w, table);
    }
    end_box(w, stbl);
    end_box(w, minf);
    end_box(w, mdia);
    end_box(w, trak);
}

/**
 * @details 初始化段从 ftyp 开始，其后的 moov 保存影片和轨道描述。
 *
 * @verbatim
 *  0               1               2               3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                             Size                              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                          Type = ftyp                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                          Major Brand                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                         Minor Version                         |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * :            Compatible Brands (FourCC entries) ...             :
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * @endverbatim
 *
 * moov 包含 mvhd、视频 trak、可选音频 trak 和 mvex。各 trak 的 tkhd
 * 和 mvex 下的 trex 用 track_ID 关联。视频 ID 为 1，音频 ID 为 2。
 * 轨道时间基准位于 mdia/mdhd，视频为 90000，音频为 48000。
 * 视频解码配置位于 stsd/avc1/avcC 或 stsd/hvc1/hvcC，音频配置位于 stsd/mp4a/esds。
 * 样本位置与每个样本的时长随 fragment 写入 trun。
 * @param file 调用方已打开的目标文件。
 * @param width 视频宽度，单位像素。
 * @param height 视频高度，单位像素。
 * @param audio 非零时写 AAC 轨。
 * @param avc AVC 参数集；与 hevc 二选一。
 * @param hevc HEVC 参数集；与 avc 二选一。
 * @return 成功为 0，配置、封装或写入失败为 -1。
 */
int fmp4_write_init(FILE *file, unsigned width, unsigned height, int audio,
                    const Fmp4AvcConfig *avc, const MediaHevcConfig *hevc)
{
    if (!file || (!!avc == !!hevc) || !width || width > UINT16_MAX || !height || height > UINT16_MAX)
    {
        LOG_ERROR("record: invalid MP4 init inputs (file=%p, avc=%p, hevc=%p, size=%ux%u)",
                  (void *)file, (const void *)avc, (const void *)hevc, width, height);
        errno = EINVAL;
        return -1;
    }
    if (avc && (avc->sps_size < 4 || avc->sps_size > sizeof(avc->sps) ||
        !avc->pps_size || avc->pps_size > sizeof(avc->pps)))
    {
        LOG_ERROR("record: invalid AVC parameter set lengths for MP4 init (SPS=%zu, PPS=%zu)",
                  avc->sps_size, avc->pps_size);
        errno = EINVAL;
        return -1;
    }
    uint8_t hvcc[MEDIA_HEVC_CONFIG_MAX];
    size_t hvcc_size = 0;
    if (hevc && media_hevc_write_config(hevc, hvcc, sizeof(hvcc), &hvcc_size) != 0)
    {
        LOG_ERROR("record: invalid HEVC VPS/SPS/PPS for MP4 init");
        errno = EINVAL;
        return -1;
    }

    BoxWriter w = {0};
    size_t ftyp = box(&w, "ftyp");
    write_bytes(&w, "iso6", 4);
    put32(&w, 1);
    write_bytes(&w, "iso6isommp41", 12);
    end_box(&w, ftyp);
    size_t moov = box(&w, "moov");
    size_t mvhd = box(&w, "mvhd");
    zeros(&w, 12);
    put32(&w, 1000);
    put32(&w, 0);
    put32(&w, 0x10000);
    put16(&w, 0x100);
    zeros(&w, 10);
    matrix(&w);
    zeros(&w, 24);
    put32(&w, audio ? 3 : 2);
    end_box(&w, mvhd);
    track(&w, 0, width, height, avc, hevc ? hvcc : NULL, hvcc_size);
    if (audio)
        track(&w, 1, width, height, NULL, NULL, 0);
    /* 每轨 trex 声明默认样本描述索引，实际时长和大小在 trun 中写入。 */
    size_t mvex = box(&w, "mvex");
    for (uint32_t id = 1; id <= (audio ? 2U : 1U); ++id)
    {
        size_t trex = box(&w, "trex");
        put32(&w, 0);
        put32(&w, id);
        put32(&w, 1);
        zeros(&w, 12);
        end_box(&w, trex);
    }
    end_box(&w, mvex);
    end_box(&w, moov);
    if (w.failed)
    {
        errno = EOVERFLOW;
        RECORD_LOG_ERRNO("build MP4 init boxes", "ftyp/moov");
        return -1;
    }
    if (fwrite(w.bytes, 1, w.size, file) != w.size)
    {
        RECORD_LOG_ERRNO("write MP4 init boxes", "ftyp/moov");
        return -1;
    }
    return 0;
}

/** @brief 汇总轨道样本的负载字节数，供 mdat 大小和偏移计算复用。 */
static uint64_t track_bytes(const Fmp4Track *track)
{
    uint64_t sum = 0;
    for (size_t i = 0; i < track->count; ++i)
        sum += track->samples[i].size;
    return sum;
}

/**
 * @brief 写入轨道的 traf，记录解码时间和各样本字段。
 * @details 每条非空轨道在 traf 中依次写入 tfhd、tfdt 和 trun。
 *
 * @verbatim
 * tfhd
 *  0               1               2               3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                             Size                              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                          Type = tfhd                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |  Version = 0  |               Flags = 0x020000                |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                           Track ID                            |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *
 * tfdt
 *  0               1               2               3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                             Size                              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                          Type = tfdt                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |  Version = 1  |                   Flags = 0                   |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |             Base Media Decode Time, High 32 Bits              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |              Base Media Decode Time, Low 32 Bits              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *
 * trun
 *  0               1               2               3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                             Size                              |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                          Type = trun                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |  Version = 0  |               Flags = 0x000701                |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                         Sample Count                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                     Data Offset (signed)                      |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                        Sample Duration                        |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                          Sample Size                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                         Sample Flags                          |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * :      Repeat these three fields for remaining samples ...      :
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * @endverbatim
 *
 * tfhd 的 0x020000 表示 default-base-is-moof，因此 Data Offset 相对 moof 起点。
 * tfdt 使用 version 1 记录首样本的 64 位 DTS，单位来自本轨 mdhd.timescale。
 * trun 的 0x000701 包含 Data Offset（0x000001）及每样本的
 * Duration（0x000100）、Size（0x000200）和 Flags（0x000400）。
 * 本实现未设置 0x000800，因此省略每样本的显示时间偏移（PTS - DTS）。
 * @param w 正在构造 moof 的缓冲。
 * @param track 当前轨道描述。
 * @param id 与初始化段一致的轨道 ID。
 * @return trun 中待回填 data_offset 字段的位置。
 */
static size_t track_header(BoxWriter *w, const Fmp4Track *track, uint32_t id)
{
    size_t traf = box(w, "traf");
    size_t tfhd = box(w, "tfhd");
    put32(w, 0x020000); /* default-base-is-moof */
    put32(w, id);
    end_box(w, tfhd);
    size_t tfdt = box(w, "tfdt");
    put32(w, 0x01000000); /* tfdt version 1 使用 64 位基准解码时间。 */
    put32(w, (uint32_t)(track->decode_time >> 32));
    put32(w, (uint32_t)track->decode_time);
    end_box(w, tfdt);
    size_t trun = box(w, "trun");
    put32(w, 0x000701); /* data offset, duration, size, sample flags */
    put32(w, (uint32_t)track->count);
    size_t offset = w->size; /* 等 moof 大小确定后回填 data_offset。 */
    put32(w, 0);
    for (size_t i = 0; i < track->count; ++i)
    {
        const Fmp4Sample *s = &track->samples[i];
        put32(w, s->duration);
        put32(w, s->size);
        /*
         * 32 位 Sample Flags 中本实现使用的字段。
         *
         *  0               1               2               3
         *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |   Zero    |DO |    Zero     |N|   Degradation Priority = 0    |
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         *
         * DO 是 sample_depends_on，N 是 sample_is_non_sync_sample。
         * 0x02000000 表示 DO=2、N=0，用于 AAC 和视频 IDR。
         * 0x01010000 表示 DO=1、N=1，用于其余视频样本。
         */
        put32(w, id == 2 || s->keyframe ? 0x02000000 : 0x01010000);
    }
    end_box(w, trun);
    end_box(w, traf);
    return offset;
}

/** @brief 在读取定长样本数组前校验轨道和样本数。 */
static int valid_tracks(const Fmp4Track *video, const Fmp4Track *audio)
{
    if (!video || !audio)
    {
        LOG_ERROR("record: missing video or audio track descriptor for MP4 fragment");
        errno = EINVAL;
        return 0;
    }
    if (video->count > FMP4_MAX_SAMPLES || audio->count > FMP4_MAX_SAMPLES || (!video->count && !audio->count))
    {
        LOG_ERROR("record: invalid MP4 fragment sample counts (video=%zu, audio=%zu, max per track=%d)",
                  video->count, audio->count, FMP4_MAX_SAMPLES);
        errno = EINVAL;
        return 0;
    }
    return 1;
}

uint64_t fmp4_fragment_size(const Fmp4Track *video, const Fmp4Track *audio)
{
    if (!valid_tracks(video, audio))
        return 0;
    /*
     * 固定开销 32B = moof 头 8B + mfhd 16B + mdat 头 8B。
     * 每条非空轨的开销为 64B = traf 头 8B + tfhd 16B + tfdt 20B + trun 固定部分 20B。
     * trun 中每个样本还占 12B，样本负载另计入 mdat。
     */
    uint64_t size = 32;
    if (video->count)
        size += 64 + 12 * video->count + track_bytes(video);
    if (audio->count)
        size += 64 + 12 * audio->count + track_bytes(audio);
    return size;
}

/**
 * @details fragment 的文件顺序如下。Box 和样本的宽度随内容变化。
 *
 * @verbatim
 * +---------------------------------------------------------------+
 * |            moof: mfhd + traf(video) + traf(audio)             |
 * +---------------------------------------------------------------+
 * |                     mdat header (8 bytes)                     |
 * +---------------------------------------------------------------+
 * |                 Video samples, if present ...                 |
 * +---------------------------------------------------------------+
 * |                 Audio samples, if present ...                 |
 * +---------------------------------------------------------------+
 * @endverbatim
 *
 * mfhd 记录分片序号。仅为非空轨道写入 traf。
 * 播放器从 trun 的 Data Offset 定位首个样本，再累加 Sample Size 切出后续样本。
 */
int fmp4_write_fragment(FILE *file, uint32_t sequence, const Fmp4Track *video, const Fmp4Track *audio)
{
    if (!file)
    {
        LOG_ERROR("record: missing output file for MP4 fragment %" PRIu32, sequence);
        errno = EINVAL;
        return -1;
    }
    if (!valid_tracks(video, audio))
        return -1;

    BoxWriter w = {0};
    uint64_t video_size = track_bytes(video);
    uint64_t mdat_size = 8 + video_size + track_bytes(audio);
    const Fmp4Track *tracks[] = {video, audio};
    size_t moof = box(&w, "moof");
    size_t mfhd = box(&w, "mfhd");
    put32(&w, 0);
    put32(&w, sequence);
    end_box(&w, mfhd);
    size_t vo = video->count ? track_header(&w, video, 1) : 0;
    size_t ao = audio->count ? track_header(&w, audio, 2) : 0;
    end_box(&w, moof);
    if (w.failed || mdat_size + w.size > INT32_MAX)
    {
        LOG_ERROR("record: fragment %" PRIu32 " exceeds MP4 box limits (header=%zu, mdat=%" PRIu64 ")",
                  sequence, w.size, mdat_size);
        errno = EOVERFLOW;
        return -1;
    }
    /*
     * 此处 w.size 就是完整 moof 的长度。两个 trun.data_offset 都从 moof 起点计。
     * 视频偏移为 moof_size + 8，音频偏移还要加上视频样本总字节数。
     * 纯音频 fragment 的 video_size 为 0，音频紧跟 8 字节 mdat 头。
     */
    if (vo)
        store32(w.bytes + vo, (uint32_t)(w.size + 8));
    if (ao)
        store32(w.bytes + ao, (uint32_t)(w.size + 8 + video_size));
    put32(&w, (uint32_t)mdat_size);
    write_bytes(&w, "mdat", 4);
    if (w.failed)
    {
        errno = EOVERFLOW;
        RECORD_LOG_ERRNO("build MP4 fragment header", "moof/mdat");
        return -1;
    }
    if (fwrite(w.bytes, 1, w.size, file) != w.size)
    {
        RECORD_LOG_ERRNO("write MP4 fragment header", "moof/mdat");
        return -1;
    }
    /* 逐个写样本，内存占用与片段负载大小解耦。 */
    for (size_t t = 0; t < 2; ++t)
    {
        for (size_t i = 0; i < tracks[t]->count; ++i)
        {
            const Fmp4Sample *s = &tracks[t]->samples[i];
            if (!s->data || !s->size)
            {
                LOG_ERROR("record: missing payload for MP4 fragment %" PRIu32 " %s sample %zu (bytes=%" PRIu32 ")",
                          sequence, t == 0 ? "video" : "audio", i, s->size);
                errno = EINVAL;
                return -1;
            }
            if (fwrite(s->data, 1, s->size, file) != s->size)
            {
                int error = errno;
                LOG_ERROR("record: write MP4 fragment %" PRIu32 " %s sample %zu (%" PRIu32
                          " bytes) failed (errno=%d, %s)", sequence, t == 0 ? "video" : "audio",
                          i, s->size, error, strerror(error));
                errno = error;
                return -1;
            }
        }
    }
    return 0;
}
