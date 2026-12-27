#include "mppEncoder.h"
#include "mediaHevc.h"
#include "commonDef.h"
#include "logger.h"
#include "mpp_meta.h"
#include "rk_mpi_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inttypes.h>
#include <time.h>

#define MPP_ALIGN(x, a) (((x) + (a)-1) & ~((a)-1))
#define MPP_ENCODE_PACKET_POLL_TIMEOUT_MS 100
#define MPP_ENCODE_PACKET_POLL_INTERVAL_US 1000

static int clamp_int(int value, int min_value, int max_value) {
    if (value < min_value)
        return min_value;
    if (value > max_value)
        return max_value;
    return value;
}

/**
 * @description: 输出 MPP 接口错误日志
 * @param {const char *} msg
 * @param {MPP_RET} ret
 * @return {static void}
 */
static void mpp_log_error(const char *msg, MPP_RET ret) {
    LOG_ERROR("%s: ret=%d", msg, ret);
}

/**
 * @brief 根据 SDK 的帧内元数据判定 H.264 关键帧。
 * @param packet SDK 编码输出包。
 * @return 已标记帧内编码时为 1，否则为 0。
 */
static int avc_packet_is_keyframe(MppPacket packet)
{
    RK_S32 intra = 0;
    MppMeta meta = mpp_packet_get_meta(packet);
    return meta && mpp_meta_get_s32(meta, KEY_OUTPUT_INTRA, &intra) == MPP_OK && intra != 0;
}

/**
 * @description: 确保编码输出缓存空间足够
 * @param {MppEncoderCtx *} enc
 * @param {size_t} need_size
 * @return {static int}
 */
static int ensure_packet_cache(MppEncoderCtx *enc, size_t need_size) {
    // 输出码流长度会波动，按需扩容缓存，避免每帧都 malloc/free。
    if (enc->output.packet_cache_size >= need_size) {
        return 0;
    }

    uint8_t *new_buf = (uint8_t *)realloc(enc->output.packet_cache, need_size);
    if (!new_buf) {
        LOG_ERROR("ensure_packet_cache failed: realloc need=%zu", need_size);
        return -1;
    }

    enc->output.packet_cache = new_buf;
    enc->output.packet_cache_size = need_size;
    return 0;
}

/**
 * @brief 同步读取 SDK 提供的 HEVC 参数集。
 * @param enc 已完成 SET_CFG、尚未提交首帧的编码实例。
 * @return 三种参数集均有效时为 0，SDK 调用或解析失败为 -1。
 */
static int cache_mpp_hevc_header(MppEncoderCtx *enc)
{
    uint8_t data[MEDIA_HEVC_CONFIG_MAX];
    MppPacket packet = NULL;
    MPP_RET ret = mpp_packet_init(&packet, data, sizeof(data));
    if (ret != MPP_OK) {
        mpp_log_error("MPP HEVC header packet initialization failed", ret);
        return -1;
    }
    mpp_packet_set_length(packet, 0);
    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_GET_HDR_SYNC, packet);
    size_t size = mpp_packet_get_length(packet);
    const uint8_t *start = mpp_packet_get_pos(packet);
    int parsed = -1;
    if (ret == MPP_OK && start && size > 0 && size <= sizeof(data)) {
        size_t offset = 0;
        MediaHevcNal nal;
        while ((parsed = media_hevc_next_nal(start, size, &offset, &nal)) > 0) {
            if (media_hevc_update_config(&enc->output.hevc, &nal) < 0) {
                parsed = -1;
                break;
            }
        }
    }
    mpp_packet_deinit(&packet);
    if (parsed != 0 || !media_hevc_config_ready(&enc->output.hevc)) {
        LOG_ERROR("MPP HEVC header query failed ret=%d bytes=%zu", ret, size);
        return -1;
    }
    return 0;
}

/**
 * @brief 将缓存的 VPS、SPS、PPS 按 Annex-B 顺序写入调用方缓冲。
 * @param enc 已初始化的 HEVC 编码实例。
 * @param data 输出缓冲。
 * @param capacity 输出缓冲容量。
 * @param[out] length 成功时写入的字节数。
 * @return 成功为 0，缓存未就绪、参数错误或容量不足为 -1。
 */
int mpp_encoder_get_hevc_header(const MppEncoderCtx *enc, uint8_t *data, size_t capacity, size_t *length)
{
    if (!enc || enc->codec != MEDIA_CODEC_H265 || !data || !length ||
        !media_hevc_config_ready(&enc->output.hevc)) {
        LOG_ERROR("MPP HEVC header export requires a valid cache and output buffer");
        return -1;
    }
    static const uint8_t start_code[] = {0, 0, 0, 1};
    size_t offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const MediaHevcParameterSet *set = &enc->output.hevc.sets[i];
        if (sizeof(start_code) + set->size > capacity - offset) {
            LOG_ERROR("MPP HEVC header output too small capacity=%zu written=%zu set=%u bytes=%zu",
                      capacity, offset, i, set->size);
            return -1;
        }
        memcpy(data + offset, start_code, sizeof(start_code));
        offset += sizeof(start_code);
        memcpy(data + offset, set->data, set->size);
        offset += set->size;
    }
    *length = offset;
    return 0;
}

/**
 * @brief 将 SDK 输出保存到稳定缓存，两种 NV12 输入模式共用此路径。
 * @details SDK 的 GET_HDR_SYNC 可能令紧随其后的 IDR 省略内嵌头。此处将完整参数集放回
 * IDR，并保留前导 AUD 作为访问单元的首个 NAL，保证输出和录像可从同一个包恢复。
 * @param enc 持有参数集及稳定输出缓存的编码实例。
 * @param packet 用于读取 AVC 关键帧标记的 SDK 包。
 * @param data 借用的编码包字节。
 * @param size 编码包字节数。
 * @param[out] keyframe 可选的关键帧输出标志。
 * @param[out] copied 最终缓存长度，包括补齐的参数集。
 * @return 成功为 0，解析、容量或分配失败为 -1。
 */
static int copy_encoded_packet(MppEncoderCtx *enc, MppPacket packet, const uint8_t *data,
                               size_t size, int *keyframe, size_t *copied)
{
    size_t header_size = 0;   /* 为保持 IDR 独立可解码而额外插入的字节数。 */
    size_t insert_offset = 0; /* 保留前导 AUD 后的插入位置，无 AUD 时从包首插入。 */
    int idr = 0;
    if (enc->codec == MEDIA_CODEC_H265) {
        size_t offset = 0;
        MediaHevcNal nal, sets[3] = {{0}};
        unsigned mask = 0;
        int parsed;
        while (offset < size) {
            int first = offset == 0;
            parsed = media_hevc_next_nal(data, size, &offset, &nal);
            if (parsed <= 0)
                return -1;
            if (first && nal.type == MEDIA_HEVC_AUD)
                insert_offset = offset;
            if (nal.type >= MEDIA_HEVC_VPS && nal.type <= MEDIA_HEVC_PPS) {
                unsigned slot = nal.type - MEDIA_HEVC_VPS;
                if (nal.size < 3 || nal.size > MEDIA_HEVC_PARAMETER_SET_MAX) {
                    LOG_ERROR("MPP HEVC invalid parameter set type=%u bytes=%zu", nal.type, nal.size);
                    return -1;
                }
                sets[slot] = nal;
                mask |= 1u << slot;
            }
            idr |= nal.type == MEDIA_HEVC_IDR_W_RADL || nal.type == MEDIA_HEVC_IDR_N_LP;
        }
        /* 只在完整访问单元解析成功后更新参数集，避免损坏的包改变缓存。 */
        for (unsigned i = 0; i < 3; ++i) {
            if (sets[i].data && media_hevc_update_config(&enc->output.hevc, &sets[i]) < 0)
                return -1;
        }
        /* 三个位分别表示 VPS、SPS、PPS。缺失任一时补齐整组，确保依赖顺序。 */
        const unsigned all_parameter_sets = (1u << 3) - 1;
        if (idr && mask != all_parameter_sets) {
            for (unsigned i = 0; i < 3; ++i)
                header_size += 4 + enc->output.hevc.sets[i].size;
        }
    } else if (keyframe) {
        idr = avc_packet_is_keyframe(packet);
    }
    if (header_size > SIZE_MAX - size) {
        LOG_ERROR("MPP video packet size overflow data=%zu header=%zu", size, header_size);
        return -1;
    }
    if (ensure_packet_cache(enc, size + header_size) != 0)
        return -1;
    uint8_t *output = enc->output.packet_cache;
    if (header_size) {
        if (mpp_encoder_get_hevc_header(enc, output + insert_offset, header_size, &header_size) != 0)
            return -1;
        memcpy(output, data, insert_offset);
    } else {
        insert_offset = 0;
    }
    memcpy(output + insert_offset + header_size, data + insert_offset, size - insert_offset);
    if (keyframe)
        *keyframe = idr;
    *copied = size + header_size;
    return 0;
}

/**
 * @description: 获取当前单调时钟时间，单位微秒
 * @return {static uint64_t}
 */
static uint64_t get_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/**
 * @description: 将 NV12 数据拷贝到 MPP 输入缓冲区
 * @param {MppEncoderCtx *} enc
 * @param {uint8_t *} dst
 * @param {const uint8_t *} src
 * @return {static void}
 */
static void copy_nv12_to_mpp_buffer(MppEncoderCtx *enc, uint8_t *dst, const uint8_t *src) {
    size_t y_src_stride = (size_t)enc->input.width;
    size_t uv_src_stride = (size_t)enc->input.width;
    size_t y_dst_stride = (size_t)enc->input.hor_stride;
    size_t uv_dst_stride = (size_t)enc->input.hor_stride;

    const uint8_t *src_y = src;
    const uint8_t *src_uv = src + (size_t)enc->input.width * enc->input.height;
    uint8_t *dst_y = dst;
    uint8_t *dst_uv = dst + (size_t)enc->input.hor_stride * enc->input.ver_stride;

    // 先清空整块缓冲，避免未覆盖到的对齐区域出现脏数据。
    memset(dst, 0, (size_t)enc->input.hor_stride * enc->input.ver_stride * 3 / 2);

    for (int h = 0; h < enc->input.height; ++h) {
        memcpy(dst_y + (size_t)h * y_dst_stride, src_y + (size_t)h * y_src_stride, y_src_stride);
    }

    for (int h = 0; h < enc->input.height / 2; ++h) {
        memcpy(dst_uv + (size_t)h * uv_dst_stride, src_uv + (size_t)h * uv_src_stride, uv_src_stride);
    }
}

/**
 * @description: 初始化 MPP 编码器
 * @param {MppEncoderCtx *} enc
 * @param {int} width
 * @param {int} height
 * @param {int} fps
 * @param {int} bitrate
 * @param {int} gop
 * @param {const MppEncoderOptions *} options
 * @return {int}
 */
int mpp_encoder_init(MppEncoderCtx *enc, int width, int height, int fps, int bitrate, int gop, const MppEncoderOptions *options) {
    MppEncoderRcMode rc_mode = (options && options->rc_mode >= 0) ? options->rc_mode : MPP_ENCODER_RC_MODE_CBR;
    MppEncoderH264Profile h264_profile = (options && options->h264_profile > 0)
                                             ? options->h264_profile
                                             : MPP_ENCODER_H264_PROFILE_HIGH;
    MppEncoderH264Level h264_level = (options && options->h264_level > 0)
                                         ? options->h264_level
                                         : MPP_ENCODER_H264_LEVEL_40;
    MppEncoderCabacMode h264_cabac_en = (options && options->h264_cabac_en >= 0)
                                            ? options->h264_cabac_en
                                            : MPP_ENCODER_CABAC_ENABLED;

    if (!enc || width <= 0 || height <= 0 || fps <= 0 || bitrate <= 0 || gop <= 0) {
        LOG_ERROR("mpp_encoder_init failed: invalid params enc=%p size=%dx%d fps=%d bitrate=%d gop=%d",
                  (void *)enc,
                  width,
                  height,
                  fps,
                  bitrate,
                  gop);
        return -1;
    }
    if (rc_mode >= MPP_ENCODER_RC_MODE_BUTT) {
        LOG_WARN("mpp_encoder_init: invalid rc_mode=%d, fallback to CBR", rc_mode);
        rc_mode = MPP_ENCODER_RC_MODE_CBR;
    }

    MediaCodecType codec = options ? options->codec : MEDIA_CODEC_NONE;
    if (codec == MEDIA_CODEC_NONE)
        codec = MEDIA_CODEC_H264;
    if (codec != MEDIA_CODEC_H264 && codec != MEDIA_CODEC_H265) {
        LOG_ERROR("mpp_encoder_init: unsupported codec=%d", codec);
        return -1;
    }
    const MppCodingType coding = codec == MEDIA_CODEC_H265 ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC;
    memset(enc, 0, sizeof(*enc));
    enc->codec = codec;
    enc->input.width = width;
    enc->input.height = height;
    enc->input.hor_stride = (options && options->input_hor_stride > 0) ? options->input_hor_stride : MPP_ALIGN(width, 16);
    enc->input.ver_stride = (options && options->input_ver_stride > 0) ? options->input_ver_stride : MPP_ALIGN(height, 16);
    if (enc->input.hor_stride < width || enc->input.ver_stride < height) {
        LOG_ERROR("mpp_encoder_init failed: invalid input stride size=%dx%d stride=%dx%d",
                  width,
                  height,
                  enc->input.hor_stride,
                  enc->input.ver_stride);
        return -1;
    }
    enc->rc.fps = fps;
    enc->rc.bitrate = bitrate;
    enc->rc.gop = gop;
    enc->rc.rc_mode = rc_mode;
    if (options) {
        enc->qp.base.qp_init = options->qp_init;
        enc->qp.base.qp_min = options->qp_min;
        enc->qp.base.qp_max = options->qp_max;
        enc->qp.base.qp_min_i = options->qp_min_i;
        enc->qp.base.qp_max_i = options->qp_max_i;
        enc->qp.base.qp_max_step = options->qp_max_step;
    }
    enc->qp.current.qp_init = enc->qp.base.qp_init;
    enc->qp.current.qp_min = enc->qp.base.qp_min;
    enc->qp.current.qp_max = enc->qp.base.qp_max;
    enc->qp.current.qp_min_i = enc->qp.base.qp_min_i;
    enc->qp.current.qp_max_i = enc->qp.base.qp_max_i;
    enc->qp.current.qp_max_step = enc->qp.base.qp_max_step;
    enc->runtime.pts = 0;

    // 1) 每个 MPP 上下文固定一种编码，主、子码流可以各自选择。
    MPP_RET ret = mpp_create(&enc->mpp.ctx, &enc->mpp.mpi);
    if (ret != MPP_OK) {
        mpp_log_error("mpp_create failed", ret);
        return -1;
    }

    ret = mpp_init(enc->mpp.ctx, MPP_CTX_ENC, coding);
    if (ret != MPP_OK) {
        mpp_log_error("mpp_init failed", ret);
        mpp_destroy(enc->mpp.ctx);
        enc->mpp.ctx = NULL;
        return -1;
    }

    // 2) 从 SDK 默认值应用共用的输入、码控参数，再设置各编码的 SPS 参数。
    mpp_enc_cfg_init(&enc->mpp.cfg);
    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_GET_CFG, enc->mpp.cfg);
    if (ret != MPP_OK) {
        mpp_log_error("MPP_ENC_GET_CFG failed", ret);
        mpp_encoder_deinit(enc);
        return -1;
    }

    mpp_enc_cfg_set_s32(enc->mpp.cfg, "prep:width", enc->input.width);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "prep:height", enc->input.height);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "prep:hor_stride", enc->input.hor_stride);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "prep:ver_stride", enc->input.ver_stride);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "prep:format", MPP_FMT_YUV420SP); /* 图像色彩空间格式以及内存排布方式 */
    /* Rate Control(RC) 模块 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:mode", enc->rc.rc_mode); /* 码率控制模式 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:gop", enc->rc.gop); /*两个I帧之间的间隔 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_flex", 0); /* 输入帧率是否可变, fps_in_flex=0 表示固定输入帧率 */

    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_num", enc->rc.fps); /* 输入帧率分数值的分子部分，默认值为30 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_denorm", 1); /* 输入帧率分数值的分母部分，默认值为1 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_flex", 0); /* 输出帧率是否可变的标志位，默认为0,fps_out_flex=0 表示固定输出帧率 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_num", enc->rc.fps); /* 输出帧率分数值的分子部分，默认值为30 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_denorm", 1); /* 输出帧率分数值的分母部分，默认值为1 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_target", enc->rc.bitrate); /* 定码率(CBR)模式下的目标码率 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_max", enc->rc.bitrate * 17 / 16); /* 变码率(VBR)和自适应码率模式(AVBR)下的最高码率 */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_min", enc->rc.bitrate * 15 / 16); /* 变码率(VBR)和自适应码率模式(AVBR)下的最低码率 */

    if (options) {
        if (enc->qp.current.qp_init > 0) {
            mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_init", enc->qp.current.qp_init); /* 初始QP值 */
        }
        if (enc->qp.current.qp_min > 0) {
            mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_min", enc->qp.current.qp_min); /* P、B帧的最小QP值 */
        }
        if (enc->qp.current.qp_max > 0) {
            mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max", enc->qp.current.qp_max); /* P、B帧的最大QP值 */
        }
        if (enc->qp.current.qp_min_i > 0) {
            mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_min_i", enc->qp.current.qp_min_i); /* I帧的最小QP值 */
        }
        if (enc->qp.current.qp_max_i > 0) {
            mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max_i", enc->qp.current.qp_max_i); /* I帧的最大QP值 */
        }
        if (enc->qp.current.qp_max_step > 0) {
            mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max_step", enc->qp.current.qp_max_step);
        }
    }
    ret = mpp_enc_cfg_set_s32(enc->mpp.cfg, "codec:type", coding);
    if (ret != MPP_OK) {
        mpp_log_error("MPP codec:type failed", ret);
        mpp_encoder_deinit(enc);
        return -1;
    }
    if (codec == MEDIA_CODEC_H265) {
        /* SDK 的 HEVC 输出已经使用 Annex-B。拒绝缺少 HEVC 配置键的 SDK。 */
        int profile = options->h265_profile ? options->h265_profile : 1;
        int level = options->h265_level ? options->h265_level : 123;
        ret = mpp_enc_cfg_set_s32(enc->mpp.cfg, "h265:profile", profile);
        if (ret == MPP_OK)
            ret = mpp_enc_cfg_set_s32(enc->mpp.cfg, "h265:level", level);
        if (ret != MPP_OK) {
            mpp_log_error("MPP HEVC profile/level setup failed", ret);
            mpp_encoder_deinit(enc);
            return -1;
        }
    } else {
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "h264:stream_type", 0); /* Annex-B */
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "h264:profile", h264_profile);
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "h264:level", h264_level);
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "h264:cabac_en", h264_cabac_en);
    }

    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_CFG, enc->mpp.cfg);
    if (ret != MPP_OK) {
        mpp_log_error("MPP_ENC_SET_CFG failed", ret);
        mpp_encoder_deinit(enc);
        return -1;
    }

    // 每个 IDR 前输出参数集（HEVC 还包含 VPS），便于中途加入和断线恢复。
    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_HEADER_MODE, &header_mode);
    if (ret != MPP_OK) {
        mpp_log_error("MPP_ENC_SET_HEADER_MODE failed", ret);
        mpp_encoder_deinit(enc);
        return -1;
    }
    if (codec == MEDIA_CODEC_H265 && cache_mpp_hevc_header(enc) != 0) {
        mpp_encoder_deinit(enc);
        return -1;
    }

    // 3) 申请输入帧缓冲。优先 DRM，失败回退 ION（兼容不同系统配置）。
    ret = mpp_buffer_group_get_internal(&enc->input.frame_group, MPP_BUFFER_TYPE_DRM);
    if (ret != MPP_OK) {
        ret = mpp_buffer_group_get_internal(&enc->input.frame_group, MPP_BUFFER_TYPE_ION);
        if (ret != MPP_OK) {
            mpp_log_error("mpp_buffer_group_get_internal failed", ret);
            mpp_encoder_deinit(enc);
            return -1;
        }
    }

    size_t frame_size = (size_t)enc->input.hor_stride * enc->input.ver_stride * 3 / 2;
    ret = mpp_buffer_get(enc->input.frame_group, &enc->input.frame_buffer, frame_size);
    if (ret != MPP_OK) {
        mpp_log_error("mpp_buffer_get failed", ret);
        mpp_encoder_deinit(enc);
        return -1;
    }

    // 4) 初始化 MppFrame 元数据，后续每帧只更新数据和 pts 即可。
    ret = mpp_frame_init(&enc->input.frame);
    if (ret != MPP_OK) {
        mpp_log_error("mpp_frame_init failed", ret);
        mpp_encoder_deinit(enc);
        return -1;
    }

    mpp_frame_set_width(enc->input.frame, enc->input.width);
    mpp_frame_set_height(enc->input.frame, enc->input.height);
    mpp_frame_set_hor_stride(enc->input.frame, enc->input.hor_stride);
    mpp_frame_set_ver_stride(enc->input.frame, enc->input.ver_stride);
    mpp_frame_set_fmt(enc->input.frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(enc->input.frame, enc->input.frame_buffer);

    printf("[INFO] mpp encoder input format: fmt=%d width=%d height=%d hor_stride=%d ver_stride=%d frame_size=%zu\n",
           MPP_FMT_YUV420SP,
           enc->input.width,
           enc->input.height,
           enc->input.hor_stride,
           enc->input.ver_stride,
           frame_size);
    printf("[INFO] mpp encoder init success: %dx%d fps=%d bitrate=%d gop=%d\n",
           enc->input.width, enc->input.height, enc->rc.fps, enc->rc.bitrate, enc->rc.gop);
    return 0;
}

/**
 * @description: 编码一帧原始图像为 H.264 或 HEVC Annex-B 访问单元。
 * @param {MppEncoderCtx *} enc
 * @param {const uint8_t *} nv12_data
 * @param {size_t} nv12_len
 * @param {uint64_t} frame_id
 * @param {uint8_t **} encoded_data
 * @param {size_t *} encoded_size
 * @param {int *} is_key_frame
 * @param {uint64_t *} encode_start_ts_us
 * @param {uint64_t *} encode_done_ts_us
 * @return {int}
 */
int mpp_encoder_encode_frame(MppEncoderCtx *enc,
                             const uint8_t *nv12_data,
                             size_t nv12_len,
                             uint64_t frame_id,
                             uint8_t **encoded_data,
                             size_t *encoded_size,
                             int *is_key_frame,
                             uint64_t *encode_start_ts_us,
                             uint64_t *encode_done_ts_us,
                             MppEncoderTiming *timing) {
    uint64_t total_start_us = get_now_us();
    uint64_t stage_start_us;
    uint64_t stage_end_us;

    if (timing) {
        memset(timing, 0, sizeof(*timing));
    }

    if (!enc || !enc->mpp.ctx || !nv12_data || !encoded_data || !encoded_size) {
        LOG_ERROR("mpp_encoder_encode_frame failed: invalid args enc=%p ctx=%p nv12=%p encoded_data=%p encoded_size=%p",
                  (void *)enc,
                  enc ? (void *)enc->mpp.ctx : NULL,
                  (const void *)nv12_data,
                  (void *)encoded_data,
                  (void *)encoded_size);
        return -1;
    }

    // 采集侧通常给紧凑 NV12（width*height*1.5），这里按有效图像大小做校验。
    size_t valid_nv12_size = (size_t)enc->input.width * enc->input.height * 3 / 2;
    if (nv12_len < valid_nv12_size) {
        LOG_ERROR("mpp_encoder_encode_frame failed: input NV12 len too small got=%zu need=%zu",
                  nv12_len,
                  valid_nv12_size);
        return -1;
    }

    void *frame_ptr = mpp_buffer_get_ptr(enc->input.frame_buffer);
    if (!frame_ptr) {
        LOG_ERROR("mpp_encoder_encode_frame failed: mpp_buffer_get_ptr");
        return -1;
    }

    /*
     * copy 输入路径的上游 nv12_data 是紧凑排布：
     * - Y 平面每行只有 width 字节；
     * - UV 平面紧跟在 width * height 后面；
     * - 行尾和高度方向都没有 MPP 对齐后产生的 padding。
     *
     * MPP 编码器初始化时给 MppFrame 配置的是 enc->input.hor_stride / enc->input.ver_stride，
     * 输入 buffer 也按这个 stride 大小申请。若直接把紧凑 NV12 当成带 stride 的
     * MPP 输入，UV 起始位置和每行步进都会与 MPP 的解释方式不一致。因此 copy 路径
     * 必须逐行把有效像素搬到带 stride 的 MPP 内部 buffer，同时把对齐区域清零。
     *
     * DMA-BUF 零拷贝路径不会经过这里。它不再生成一份重新排布后的 MPP 输入副本，
     * 而是让 MPP 直接读取外部 DMA-BUF；外部 buffer 的实际排布必须已经与
     * MppFrame 上配置的格式和 stride 一致。
     */
    stage_start_us = get_now_us();
    copy_nv12_to_mpp_buffer(enc, (uint8_t *)frame_ptr, nv12_data);
    stage_end_us = get_now_us();
    if (timing) {
        timing->encoder_input_buffer_copy_us = stage_end_us - stage_start_us;
    }

    // 投喂一帧并拉取对应编码包（部分情况下可能暂时取不到 packet）。
    // 低延时思路：
    // 周期性强制 IDR，确保播放器不会长时间“等关键帧”，
    // 尤其是客户端中途接入或网络抖动后的恢复速度会明显更快。
    if (enc->rc.gop > 0 && enc->runtime.pts > 0 && (enc->runtime.pts % enc->rc.gop) == 0) {
        if (mpp_encoder_request_idr(enc) != 0) {
            LOG_WARN("mpp_encoder_encode_frame: periodic IDR request failed");
        }
    }


    if (encode_start_ts_us) {
        *encode_start_ts_us = get_now_us();;
    }
    // printf("[TRACE] frame=%" PRIu64 " step=before_encode_put_frame ts_us=%" PRIu64 "\n",
    //        frame_id, ts);


    /* 这里是设置该帧的PTS吗，为啥每次加一呢，PTS不是显示时间吗 */
    /*
     * MPP 输入帧 PTS 只用于编码器内部标记输入顺序。
     * 当前这里使用 0、1、2... 的递增帧序号，不是微秒时间戳，也不直接传给 RTSP 播放端。
     */
    mpp_frame_set_pts(enc->input.frame, enc->runtime.pts++);
    stage_start_us = get_now_us();
    MPP_RET ret = enc->mpp.mpi->encode_put_frame(enc->mpp.ctx, enc->input.frame);
    stage_end_us = get_now_us();
    if (timing) {
        // 这里消耗13ms？
        timing->encoder_submit_frame_call_us = stage_end_us - stage_start_us;
    }
    if (ret != MPP_OK) {
        mpp_log_error("encode_put_frame failed", ret);
        return -1;
    }

    MppPacket packet = NULL;
    {
        int poll_ms = 0;
        stage_start_us = get_now_us();
        ret = enc->mpp.mpi->encode_get_packet(enc->mpp.ctx, &packet);
        while (ret == MPP_OK && !packet && poll_ms < MPP_ENCODE_PACKET_POLL_TIMEOUT_MS) {
            usleep((useconds_t)MPP_ENCODE_PACKET_POLL_INTERVAL_US);
            poll_ms++;
            ret = enc->mpp.mpi->encode_get_packet(enc->mpp.ctx, &packet);
        }
        stage_end_us = get_now_us();
    }
    if (timing) {
        timing->encoder_poll_packet_call_us = stage_end_us - stage_start_us;
    }
    {
        uint64_t ts = get_now_us();
        if (encode_done_ts_us) {
            *encode_done_ts_us = ts;
        }
        // printf("[TRACE] frame=%" PRIu64 " step=after_encode_get_packet ts_us=%" PRIu64 " ret=%d has_packet=%d\n",
        //        frame_id, ts, ret, packet ? 1 : 0);
    }
    if (ret != MPP_OK) {
        mpp_log_error("encode_get_packet failed", ret);
        return -1;
    }

    if (!packet) {
        // 编码器还未产出数据（例如缓存阶段），不是硬错误。
        LOG_WARN("mpp encode poll timeout frame=%" PRIu64 ", dropping frame", frame_id);
        *encoded_data = NULL;
        *encoded_size = 0;
        if (is_key_frame) {
            *is_key_frame = 0;
        }
        if (timing) {
            timing->encode_frame_total_us = get_now_us() - total_start_us;
        }
        return 0;
    }

    size_t packet_len = (size_t)mpp_packet_get_length(packet);
    void *packet_pos = mpp_packet_get_pos(packet);
    if (!packet_pos || packet_len == 0) {
        mpp_packet_deinit(&packet);
        *encoded_data = NULL;
        *encoded_size = 0;
        if (is_key_frame) {
            *is_key_frame = 0;
        }
        return 0;
    }

    stage_start_us = get_now_us();
    if (copy_encoded_packet(enc, packet, packet_pos, packet_len, is_key_frame, encoded_size) != 0) {
        LOG_ERROR("mpp_encoder_encode_frame failed: copy packet len=%zu", packet_len);
        mpp_packet_deinit(&packet);
        return -1;
    }

    stage_end_us = get_now_us();
    if (timing) {
        timing->encoder_packet_copy_us = stage_end_us - stage_start_us;
    }
    *encoded_data = enc->output.packet_cache;

    mpp_packet_deinit(&packet);
    if (timing) {
        timing->encode_frame_total_us = get_now_us() - total_start_us; // 包括输入拷贝、编码处理、输出拷贝的整帧耗时
    }
    return 0;
}

/**
 * @description: 使用外部 DMA-BUF 作为 MPP NV12 输入，输出本编码实例的 Annex-B 访问单元。
 *
 * 逻辑说明：
 * 1. 校验外部 DMA-BUF 至少能覆盖当前 MPP frame 按 stride 计算出的输入尺寸。
 * 2. 通过 MPP_BUFFER_TYPE_EXT_DMA 把上游导出的 fd 包装成 MppBuffer。
 * 3. 临时把该外部 MppBuffer 绑定到复用的 enc->input.frame，复用编码宽高、格式和 stride 元数据。
 * 4. 提交 frame 并立即轮询本帧输出 packet，输出包仍拷贝到 encoder packet_cache，
 *    让上层拿到的码流指针在 MPP packet 释放后继续有效。
 * 5. 编码完成后恢复 enc->input.frame 的内部 copy-path buffer，释放本次导入的 MppBuffer。
 *
 * stride 前提：
 * - copy 路径会把紧凑 NV12 重排到 enc->input.hor_stride / enc->input.ver_stride 对应的 MPP 输入 buffer；
 * - DMA-BUF 路径为保持零拷贝，不能在本函数内再做这次重排；
 * - MPP 会按照 enc->input.frame 当前配置的 MPP_FMT_YUV420SP、hor_stride、ver_stride
 *   去解释外部 DMA-BUF，所以导入的 V4L2 DMA-BUF 内存布局必须满足这些元数据；
 * - 若采集驱动给出的 bytesperline/plane layout 与 MPP stride 不一致，正确做法是
 *   在采集格式协商、RGA 等硬件转换环节统一布局，或回退 copy 路径，不能仅靠 fd 导入。
 *
 * @param {MppEncoderCtx *} enc MPP 编码器上下文。
 * @param {int} dmabuf_fd 上游导出的 DMA-BUF fd。
 * @param {size_t} dmabuf_size 外部 DMA-BUF 的完整容量。
 * @param {uint64_t} frame_id 当前采集帧号，仅用于错误日志和链路定位。
 * @param {uint8_t **} encoded_data Annex-B 缓存地址，由编码器持有，下次编码可覆盖。
 * @param {size_t *} encoded_size 输出访问单元的字节数。
 * @param {int *} is_key_frame 输出是否关键帧；可传 NULL。
 * @param {uint64_t *} encode_start_ts_us 输出提交编码前的单调时钟时间；可传 NULL。
 * @param {uint64_t *} encode_done_ts_us 输出取包完成后的单调时钟时间；可传 NULL。
 * @param {MppEncoderTiming *} timing 输出当前帧编码阶段耗时；可传 NULL。
 * @return {int} 0 成功，-1 失败。
 */
int mpp_encoder_encode_dmabuf(MppEncoderCtx *enc,
                              int dmabuf_fd,
                              size_t dmabuf_size,
                              uint64_t frame_id,
                              uint8_t **encoded_data,
                              size_t *encoded_size,
                              int *is_key_frame,
                              uint64_t *encode_start_ts_us,
                              uint64_t *encode_done_ts_us,
                              MppEncoderTiming *timing) {
    uint64_t total_start_us = get_now_us();
    uint64_t stage_start_us;
    uint64_t stage_end_us;
    size_t frame_size;
    MppBufferInfo buffer_info;
    MppBuffer imported_buffer = NULL;
    MppPacket packet = NULL;
    MPP_RET ret;

    if (timing) memset(timing, 0, sizeof(*timing));
    if (!enc || !enc->mpp.ctx || dmabuf_fd < 0 || !encoded_data || !encoded_size) {
        LOG_ERROR("mpp_encoder_encode_dmabuf failed: invalid args enc=%p ctx=%p fd=%d",
                  (void *)enc,
                  enc ? (void *)enc->mpp.ctx : NULL,
                  dmabuf_fd);
        return -1;
    }
    /*
     * 这里按 MPP frame 的 stride 计算可读输入范围，而不是按 width * height。
     * 零拷贝下 MPP 将直接按 stride 从外部 fd 读数据；容量不足时继续导入会导致
     * MPP 访问超出 buffer 的有效范围。
     */
    frame_size = (size_t)enc->input.hor_stride * enc->input.ver_stride * 3 / 2;
    if (dmabuf_size < frame_size) {
        LOG_ERROR("mpp_encoder_encode_dmabuf failed: buffer too small got=%zu need=%zu", dmabuf_size, frame_size);
        if (timing) timing->encode_frame_total_us = get_now_us() - total_start_us;
        return -1;
    }

    /*
     * 把 V4L2 等上游导出的 DMA-BUF fd 包装成 MppBuffer。
     * 这里没有 mpp_buffer_get() 申请新的输入 buffer，也没有 memcpy 原始 NV12；
     * imported_buffer 只是让 MPP 认识并引用外部物理 buffer。
     */
    memset(&buffer_info, 0, sizeof(buffer_info));
    buffer_info.type = MPP_BUFFER_TYPE_EXT_DMA;
    buffer_info.fd = dmabuf_fd;
    buffer_info.size = dmabuf_size;
    stage_start_us = get_now_us();
    ret = mpp_buffer_import(&imported_buffer, &buffer_info);
    stage_end_us = get_now_us();
    if (timing) {
        timing->encoder_input_buffer_import_us = stage_end_us - stage_start_us;
    }
    if (ret != MPP_OK || !imported_buffer) {
        mpp_log_error("mpp_buffer_import external dmabuf failed", ret);
        if (timing) timing->encode_frame_total_us = get_now_us() - total_start_us;
        return -1;
    }
    /*
     * enc->input.frame 在 init 时已设置 width/height/format/stride。这里仅把本帧
     * 使用的 buffer 从内部 copy-path frame_buffer 暂时切换成外部 DMA-BUF。
     */
    mpp_frame_set_buffer(enc->input.frame, imported_buffer);

    /* 保持与 copy 编码路径一致的周期性 IDR 策略。 */
    if (enc->rc.gop > 0 && enc->runtime.pts > 0 && (enc->runtime.pts % enc->rc.gop) == 0) {
        if (mpp_encoder_request_idr(enc) != 0)
            LOG_WARN("mpp_encoder_encode_dmabuf: periodic IDR request failed");
    }
    if (encode_start_ts_us) *encode_start_ts_us = get_now_us();
    /*
     * MPP 输入帧 PTS 只用于编码器内部标记输入顺序。
     * 当前这里使用 0、1、2... 的递增帧序号，不是微秒时间戳，也不直接传给 RTSP 播放端。
     */
    mpp_frame_set_pts(enc->input.frame, enc->runtime.pts++);
    /* 提交外部 DMA-BUF frame；该阶段不再统计 encoder_input_buffer_copy_us。 */
    stage_start_us = get_now_us();
    ret = enc->mpp.mpi->encode_put_frame(enc->mpp.ctx, enc->input.frame);
    stage_end_us = get_now_us();
    if (timing) timing->encoder_submit_frame_call_us = stage_end_us - stage_start_us;
    if (ret != MPP_OK) {
        mpp_log_error("encode_put_frame dmabuf failed", ret);
        goto fail;
    }

    /* 拉取编码包，轮询等待硬件完成本帧编码，避免过早释放外部 DMA-BUF。 */
    {
        int poll_ms = 0;
        stage_start_us = get_now_us();
        ret = enc->mpp.mpi->encode_get_packet(enc->mpp.ctx, &packet);
        while (ret == MPP_OK && !packet && poll_ms < MPP_ENCODE_PACKET_POLL_TIMEOUT_MS) {
            usleep((useconds_t)MPP_ENCODE_PACKET_POLL_INTERVAL_US);
            poll_ms++;
            ret = enc->mpp.mpi->encode_get_packet(enc->mpp.ctx, &packet);
        }
        stage_end_us = get_now_us();
    }
    if (timing) timing->encoder_poll_packet_call_us = stage_end_us - stage_start_us;
    if (encode_done_ts_us) *encode_done_ts_us = get_now_us();
    if (ret != MPP_OK) {
        mpp_log_error("encode_get_packet dmabuf failed", ret);
        goto fail;
    }
    if (!packet) {
        LOG_WARN("mpp encode dmabuf poll timeout frame=%" PRIu64 ", dropping frame", frame_id);
        *encoded_data = NULL;
        *encoded_size = 0;
        if (is_key_frame) *is_key_frame = 0;
        if (timing) timing->encode_frame_total_us = get_now_us() - total_start_us;
        mpp_frame_set_buffer(enc->input.frame, enc->input.frame_buffer);
        mpp_buffer_put(imported_buffer);
        return 0;
    }

    {
        size_t packet_len = (size_t)mpp_packet_get_length(packet);
        void *packet_pos = mpp_packet_get_pos(packet);
        if (!packet_pos || packet_len == 0) {
            *encoded_data = NULL;
            *encoded_size = 0;
            if (is_key_frame) *is_key_frame = 0;
            goto done;
        }
        /*
         * packet 由 MPP 管理，函数返回前会 deinit。把编码后的码流拷到
         * enc->output.packet_cache，保证 encoded_data 返回给上层后仍有效。
         * 这不是原始 NV12 输入帧拷贝，不影响 V4L2 -> MPP 的零拷贝目标。
         */
        stage_start_us = get_now_us();
        if (copy_encoded_packet(enc, packet, packet_pos, packet_len, is_key_frame, encoded_size) != 0)
            goto fail;
        stage_end_us = get_now_us();
        if (timing) timing->encoder_packet_copy_us = stage_end_us - stage_start_us;
        *encoded_data = enc->output.packet_cache;
    }

done:
    if (packet) mpp_packet_deinit(&packet);
    if (timing) timing->encode_frame_total_us = get_now_us() - total_start_us;
    /* 恢复 copy 路径内部 buffer，避免下一次 copy 编码继续引用本次外部 fd。 */
    mpp_frame_set_buffer(enc->input.frame, enc->input.frame_buffer);
    mpp_buffer_put(imported_buffer);
    return 0;

fail:
    if (packet) mpp_packet_deinit(&packet);
    mpp_frame_set_buffer(enc->input.frame, enc->input.frame_buffer);
    mpp_buffer_put(imported_buffer);
    if (timing) timing->encode_frame_total_us = get_now_us() - total_start_us;
    LOG_ERROR("mpp_encoder_encode_dmabuf failed frame=%" PRIu64, frame_id);
    return -1;
}

int mpp_encoder_request_idr(MppEncoderCtx *enc) {
    MPP_RET ret;
    if (!enc || !enc->mpp.ctx || !enc->mpp.mpi) {
        LOG_ERROR("mpp_encoder_request_idr failed: invalid args enc=%p ctx=%p mpi=%p",
                  (void *)enc,
                  enc ? (void *)enc->mpp.ctx : NULL,
                  enc ? (void *)enc->mpp.mpi : NULL);
        return -1;
    }
    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_IDR_FRAME, NULL);
    if (ret != MPP_OK) {
        mpp_log_error("MPP_ENC_SET_IDR_FRAME failed", ret);
        return -1;
    }
    return 0;
}

int mpp_encoder_set_bitrate(MppEncoderCtx *enc, int bitrate) {
    MPP_RET ret;

    /*
     * 动态码率更新必须依赖已初始化的 MPP 编码上下文和 cfg。
     * 这里不重新创建编码器，只更新 RC 码率字段并重新 SET_CFG，适合低照度等运行时策略联动。
     */
    if (!enc || !enc->mpp.ctx || !enc->mpp.mpi || !enc->mpp.cfg || bitrate <= 0) {
        LOG_ERROR("mpp_encoder_set_bitrate failed: invalid args enc=%p bitrate=%d",
                  (void *)enc,
                  bitrate);
        return -1;
    }

    if (enc->rc.bitrate == bitrate)
        return 0;

    /*
     * 与初始化阶段保持同一组 bps_target/bps_max/bps_min 比例：
     * target 是 CBR 目标码率，max/min 给 VBR/AVBR 或 RC 内部波动留下轻微余量。
     */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_target", bitrate);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_max", bitrate * 17 / 16);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_min", bitrate * 15 / 16);

    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_CFG, enc->mpp.cfg);
    if (ret != MPP_OK) {
        mpp_log_error("mpp_encoder_set_bitrate MPP_ENC_SET_CFG failed", ret);
        return -1;
    }

    /* SET_CFG 成功后再更新缓存值，保证 enc->rc.bitrate 始终代表编码器当前生效码率。 */
    LOG_INFO("mpp encoder bitrate updated: old=%d new=%d", enc->rc.bitrate, bitrate);
    enc->rc.bitrate = bitrate;
    return 0;
}

int mpp_encoder_set_fps(MppEncoderCtx *enc, int fps)
{
    MPP_RET ret;

    if (!enc || !enc->mpp.ctx || !enc->mpp.mpi || !enc->mpp.cfg || fps <= 0)
    {
        LOG_ERROR("mpp_encoder_set_fps failed: invalid args enc=%p fps=%d", (void *)enc, fps);
        return -1;
    }
    if (enc->rc.fps == fps)
        return 0;

    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_num", fps);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_num", fps);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_denorm", 1);
    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_CFG, enc->mpp.cfg);
    if (ret != MPP_OK)
    {
        mpp_log_error("mpp_encoder_set_fps MPP_ENC_SET_CFG failed", ret);
        return -1;
    }

    LOG_WARN("mpp encoder fps updated: old=%d new=%d", enc->rc.fps, fps);
    enc->rc.fps = fps;
    return 0;
}

/*
 * 运行时应用完整视频编码档位。
 * 动态 setFps 会调用该接口一次性同步 fps、码率、GOP、RC 和 QP 参数，
 * 避免编码器进入“60fps 但仍使用 30fps 码率/GOP”的中间状态。
 */
/*
 * 查询编码器当前缓存的运行参数。
 * enc->rc 和 enc->qp.current 在 MPP 初始化或 MPP_ENC_SET_CFG 成功后更新，
 * 因此这里返回的是编码器模块认为已经生效的当前目标参数。
 */
int mpp_encoder_get_video_encode_params(MppEncoderCtx *enc, MediaVideoEncodeParams *params)
{
    if (!enc || !params)
    {
        LOG_ERROR("mpp_encoder_get_video_encode_params failed: enc=%p params=%p",
                  (void *)enc,
                  (void *)params);
        return MEDIA_ERR_INVALID_PARAM;
    }

    memset(params, 0, sizeof(*params));
    params->fps = enc->rc.fps;
    params->bitrate = enc->rc.bitrate;
    params->gop = enc->rc.gop;
    params->rc_mode = enc->rc.rc_mode;
    params->qp_init = enc->qp.current.qp_init;
    params->qp_min = enc->qp.current.qp_min;
    params->qp_max = enc->qp.current.qp_max;
    params->qp_min_i = enc->qp.current.qp_min_i;
    params->qp_max_i = enc->qp.current.qp_max_i;
    params->qp_max_step = enc->qp.current.qp_max_step;
    return MEDIA_OK;
}

/*
 * 从 MPP 配置对象读取 s32 字段。
 * 读取失败时输出错误日志，调用方据此放弃本次实时查询结果，避免打印半套参数误导调试。
 */
static int mpp_encoder_read_cfg_s32(MppEncCfg cfg, const char *name, int *value)
{
    MPP_RET ret = MPP_OK;
    RK_S32 mpp_value = 0;

    if (!cfg || !name || !value)
    {
        LOG_ERROR("mpp_encoder_read_cfg_s32 failed: cfg=%p name=%p value=%p",
                  (void *)cfg,
                  (const void *)name,
                  (void *)value);
        return MEDIA_ERR_INVALID_PARAM;
    }

    *value = -1;
    ret = mpp_enc_cfg_get_s32(cfg, name, &mpp_value);
    if (ret != MPP_OK)
    {
        return MEDIA_ERR;
    }

    *value = (int)mpp_value;
    return MEDIA_OK;
}

/*
 * 从 MPP 编码器实时查询当前配置。
 * 该接口先执行 MPP_ENC_GET_CFG，再读取 MppEncCfg 中的关键字段。
 */
int mpp_encoder_query_realtime_params(MppEncoderCtx *enc, MppEncoderRealtimeParams *params)
{
    MPP_RET ret = MPP_OK;
    int read_ret = MEDIA_OK;
    const char *failed_key = NULL;

    if (!enc || !params || !enc->mpp.ctx || !enc->mpp.mpi || !enc->mpp.cfg)
    {
        LOG_ERROR("mpp_encoder_query_realtime_params failed: enc=%p params=%p",
                  (void *)enc,
                  (void *)params);
        return MEDIA_ERR_INVALID_PARAM;
    }

    memset(params, 0, sizeof(*params));

    /*
     * 这里主动从 MPP 拉取当前配置，区别于 enc->rc/enc->qp.current 缓存值。
     * 用于确认 MPP 内部配置对象是否和业务层缓存一致。
     */
    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_GET_CFG, enc->mpp.cfg);
    params->get_cfg_mpp_ret = (int)ret;
    if (ret != MPP_OK)
    {
        mpp_log_error("mpp_encoder_query_realtime_params MPP_ENC_GET_CFG failed", ret);
        return MEDIA_ERR;
    }

#define READ_MPP_CFG_INT(key, field)                                      \
    do {                                                                  \
        failed_key = key;                                                 \
        read_ret = mpp_encoder_read_cfg_s32(enc->mpp.cfg, key, &params->field); \
        if (read_ret != MEDIA_OK)                                         \
        {                                                                 \
            params->read_fail_count++;                                    \
            if (params->first_failed_key[0] == '\0')                      \
            {                                                             \
                snprintf(params->first_failed_key,                        \
                         sizeof(params->first_failed_key),                \
                         "%s",                                           \
                         failed_key);                                     \
            }                                                             \
        }                                                                 \
    } while (0)

    READ_MPP_CFG_INT("prep:width", prep_width);
    READ_MPP_CFG_INT("prep:height", prep_height);
    READ_MPP_CFG_INT("prep:hor_stride", prep_hor_stride);
    READ_MPP_CFG_INT("prep:ver_stride", prep_ver_stride);
    READ_MPP_CFG_INT("rc:mode", rc_mode);
    READ_MPP_CFG_INT("rc:gop", rc_gop);
    READ_MPP_CFG_INT("rc:fps_in_num", fps_in_num);
    READ_MPP_CFG_INT("rc:fps_in_denorm", fps_in_denorm);
    READ_MPP_CFG_INT("rc:fps_out_num", fps_out_num);
    READ_MPP_CFG_INT("rc:fps_out_denorm", fps_out_denorm);
    READ_MPP_CFG_INT("rc:bps_target", bps_target);
    READ_MPP_CFG_INT("rc:bps_max", bps_max);
    READ_MPP_CFG_INT("rc:bps_min", bps_min);
    READ_MPP_CFG_INT("rc:qp_init", qp_init);
    READ_MPP_CFG_INT("rc:qp_min", qp_min);
    READ_MPP_CFG_INT("rc:qp_max", qp_max);
    READ_MPP_CFG_INT("rc:qp_min_i", qp_min_i);
    READ_MPP_CFG_INT("rc:qp_max_i", qp_max_i);
    READ_MPP_CFG_INT("rc:qp_max_step", qp_max_step);
    params->codec = enc->codec;
    if (enc->codec == MEDIA_CODEC_H265) {
        READ_MPP_CFG_INT("h265:profile", h265_profile);
        READ_MPP_CFG_INT("h265:level", h265_level);
    } else {
        READ_MPP_CFG_INT("h264:profile", h264_profile);
        READ_MPP_CFG_INT("h264:level", h264_level);
        READ_MPP_CFG_INT("h264:cabac_en", h264_cabac_en);
    }

#undef READ_MPP_CFG_INT

    return MEDIA_OK;
}

int mpp_encoder_apply_video_encode_params(MppEncoderCtx *enc, const MediaVideoEncodeParams *params)
{
    MPP_RET ret;
    int rc_mode;

    /* 运行参数必须包含可执行的 fps/bitrate/gop，缺失时不能下发到 MPP。 */
    if (!enc || !params || !enc->mpp.ctx || !enc->mpp.mpi || !enc->mpp.cfg ||
        params->fps <= 0 || params->bitrate <= 0 || params->gop <= 0)
    {
        LOG_ERROR("mpp_encoder_apply_video_encode_params failed: enc=%p params=%p fps=%d bitrate=%d gop=%d",
                  (void *)enc,
                  (const void *)params,
                  params ? params->fps : -1,
                  params ? params->bitrate : -1,
                  params ? params->gop : -1);
        return -1;
    }

    /* rc_mode 非法时继承当前编码器模式，避免配置文件缺项导致 MPP 拒绝参数。 */
    rc_mode = params->rc_mode;
    if (rc_mode < 0 || rc_mode >= MPP_ENCODER_RC_MODE_BUTT)
        rc_mode = enc->rc.rc_mode;

    /*
     * 所有 RC 相关参数先写入同一个 cfg，再通过一次 MPP_ENC_SET_CFG 生效，
     * 让运行期切换尽量保持原子性。
     */
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:mode", rc_mode);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:gop", params->gop);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_num", params->fps);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_num", params->fps);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:fps_out_denorm", 1);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_target", params->bitrate);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_max", params->bitrate * 17 / 16);
    mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:bps_min", params->bitrate * 15 / 16);

    /* QP 字段允许为 0 表示“不覆盖”，便于部分档位只调整 fps/码率/GOP。 */
    if (params->qp_init > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_init", params->qp_init);
    if (params->qp_min > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_min", params->qp_min);
    if (params->qp_max > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max", params->qp_max);
    if (params->qp_min_i > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_min_i", params->qp_min_i);
    if (params->qp_max_i > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max_i", params->qp_max_i);
    if (params->qp_max_step > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max_step", params->qp_max_step);

    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_CFG, enc->mpp.cfg);
    if (ret != MPP_OK)
    {
        mpp_log_error("mpp_encoder_apply_video_encode_params MPP_ENC_SET_CFG failed", ret);
        return -1;
    }

    /* 只有 MPP 接受新配置后才更新本地缓存，保证日志和运行态配置一致。 */
    LOG_WARN("mpp encoder params updated: fps %d->%d bitrate %d->%d gop %d->%d rc %d->%d",
             enc->rc.fps,
             params->fps,
             enc->rc.bitrate,
             params->bitrate,
             enc->rc.gop,
             params->gop,
             enc->rc.rc_mode,
             rc_mode);
    enc->rc.fps = params->fps;
    enc->rc.bitrate = params->bitrate;
    enc->rc.gop = params->gop;
    enc->rc.rc_mode = (MppEncoderRcMode)rc_mode;
    if (params->qp_init > 0)
        enc->qp.current.qp_init = params->qp_init;
    if (params->qp_min > 0)
        enc->qp.current.qp_min = params->qp_min;
    if (params->qp_max > 0)
        enc->qp.current.qp_max = params->qp_max;
    if (params->qp_min_i > 0)
        enc->qp.current.qp_min_i = params->qp_min_i;
    if (params->qp_max_i > 0)
        enc->qp.current.qp_max_i = params->qp_max_i;
    if (params->qp_max_step > 0)
        enc->qp.current.qp_max_step = params->qp_max_step;
    return 0;
}

int mpp_encoder_set_qp_delta(MppEncoderCtx *enc, int qp_delta) {
    int target_qp_init;
    int target_qp_min;
    int target_qp_max;
    int target_qp_min_i;
    int target_qp_max_i;
    MPP_RET ret;

    /*
     * FIXQP 模式下码率目标不会主导输出大小，低光画质补偿应改 QP 参数。
     * 这里始终以初始化参数为基线计算，退出低光时传 qp_delta=0 即可恢复原配置。
     */
    if (!enc || !enc->mpp.ctx || !enc->mpp.mpi || !enc->mpp.cfg) {
        LOG_ERROR("mpp_encoder_set_qp_delta failed: invalid args enc=%p", (void *)enc);
        return -1;
    }

    target_qp_init = enc->qp.base.qp_init > 0 ? clamp_int(enc->qp.base.qp_init + qp_delta, 1, 51) : 0;
    target_qp_min = enc->qp.base.qp_min > 0 ? clamp_int(enc->qp.base.qp_min + qp_delta, 1, 51) : 0;
    target_qp_max = enc->qp.base.qp_max > 0 ? clamp_int(enc->qp.base.qp_max + qp_delta, 1, 51) : 0;
    target_qp_min_i = enc->qp.base.qp_min_i > 0 ? clamp_int(enc->qp.base.qp_min_i + qp_delta, 1, 51) : 0;
    target_qp_max_i = enc->qp.base.qp_max_i > 0 ? clamp_int(enc->qp.base.qp_max_i + qp_delta, 1, 51) : 0;

    if (target_qp_min > 0 && target_qp_max > 0 && target_qp_min > target_qp_max)
        target_qp_min = target_qp_max;
    if (target_qp_min_i > 0 && target_qp_max_i > 0 && target_qp_min_i > target_qp_max_i)
        target_qp_min_i = target_qp_max_i;

    if (enc->qp.current.qp_init == target_qp_init &&
        enc->qp.current.qp_min == target_qp_min &&
        enc->qp.current.qp_max == target_qp_max &&
        enc->qp.current.qp_min_i == target_qp_min_i &&
        enc->qp.current.qp_max_i == target_qp_max_i)
    {
        return 0;
    }

    if (target_qp_init > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_init", target_qp_init);
    if (target_qp_min > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_min", target_qp_min);
    if (target_qp_max > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max", target_qp_max);
    if (target_qp_min_i > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_min_i", target_qp_min_i);
    if (target_qp_max_i > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max_i", target_qp_max_i);
    if (enc->qp.base.qp_max_step > 0)
        mpp_enc_cfg_set_s32(enc->mpp.cfg, "rc:qp_max_step", enc->qp.base.qp_max_step);

    ret = enc->mpp.mpi->control(enc->mpp.ctx, MPP_ENC_SET_CFG, enc->mpp.cfg);
    if (ret != MPP_OK) {
        mpp_log_error("mpp_encoder_set_qp_delta MPP_ENC_SET_CFG failed", ret);
        return -1;
    }

    LOG_INFO("mpp encoder qp params updated: delta=%d qp_init=%d qp_min=%d qp_max=%d qp_min_i=%d qp_max_i=%d",
             qp_delta,
             target_qp_init,
             target_qp_min,
             target_qp_max,
             target_qp_min_i,
             target_qp_max_i);
    enc->qp.current.qp_init = target_qp_init;
    enc->qp.current.qp_min = target_qp_min;
    enc->qp.current.qp_max = target_qp_max;
    enc->qp.current.qp_min_i = target_qp_min_i;
    enc->qp.current.qp_max_i = target_qp_max_i;
    enc->qp.current.qp_max_step = enc->qp.base.qp_max_step;
    return 0;
}

/**
 * @description: 释放 MPP 编码器资源
 * @param {MppEncoderCtx *} enc
 * @return {void}
 */
void mpp_encoder_deinit(MppEncoderCtx *enc) {
    if (!enc) {
        return;
    }

    // 释放顺序按依赖关系逆序进行，避免悬挂引用。
    if (enc->input.frame) {
        mpp_frame_deinit(&enc->input.frame);
    }

    if (enc->input.frame_buffer) {
        mpp_buffer_put(enc->input.frame_buffer);
        enc->input.frame_buffer = NULL;
    }

    if (enc->input.frame_group) {
        mpp_buffer_group_put(enc->input.frame_group);
        enc->input.frame_group = NULL;
    }

    if (enc->mpp.cfg) {
        mpp_enc_cfg_deinit(enc->mpp.cfg);
        enc->mpp.cfg = NULL;
    }

    if (enc->mpp.ctx) {
        mpp_destroy(enc->mpp.ctx);
        enc->mpp.ctx = NULL;
    }

    if (enc->output.packet_cache) {
        free(enc->output.packet_cache);
        enc->output.packet_cache = NULL;
    }
    enc->output.packet_cache_size = 0;
}
