/** @file duplexRecorder.h
 * @brief 有界异步录音落盘，避免逐 period 文件写入阻塞音频所属线程。
 */
#ifndef RKMGW_DUPLEX_RECORDER_H
#define RKMGW_DUPLEX_RECORDER_H

#include "duplexOptions.h"
#include "audioPlayback.h"
#include "audioProcessing.h"
#include "duplexDiagnostics.h"
#include "duplexMonitor.h"
#include "audioCapture.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace rkmedia_test {

/** @brief 一次完整/部分音频交付及其原始观测；最多支持 48kHz 双声道 20ms。 */
struct DuplexRecord {
    bool render = false;             /* true：ALSA 接收的播放参考；false：麦克风原始采集。 */
    bool processed = false;          /* true：提取有效MIC后经过处理模块的单声道输出；与render互斥。 */
    uint64_t apm_begin_us = 0;        /* 处理接口调用前的单调时间，不是声卡采样时刻。 */
    uint64_t apm_end_us = 0;          /* 处理接口返回时刻，含分块、锁和算法耗时。 */
    int processing_mode = 0;         /* AudioProcessingMode，区分真正AEC与关闭/无参考直通。 */
    bool has_diagnostics = false;    /* 仅处理后记录携带诊断；由同一写盘线程归档。 */
    AudioProcessingDiagnostics diagnostics = {}; /* 自有逐10ms中间音频及指标，不借用处理线程存储。 */
    AudioProcessingStats processing_stats = {}; /* 包装层计数，不能冒充AEC3内部缓冲事件。 */
    uint64_t processing_stats_us = 0; /* 包装层计数查询完成时刻，事件只能声明在此时被观测到。 */
    bool has_capture_timing = false; /* 采集所属线程已完成状态查询，只有原始采集记录归档一次。 */
    AudioCaptureTiming capture = {}; /* 同一次ALSA状态快照，不由写盘线程访问设备。 */
    bool processing_cpu_valid = false; /* 当前调用的线程CPU测量有效，不等于整个进程CPU占用。 */
    uint64_t processing_cpu_us = 0; /* APM包装接口内消耗的线程CPU时间，不含阻塞采集。 */
    uint64_t queue_depth_on_submit = 0; /* 此记录入队后的诊断队列深度，含本条记录。 */
    uint64_t queue_high_watermark = 0; /* 同一锁内读取的诊断队列历史最大深度。 */
    uint64_t first_sample_index = 0;  /* 此方向已归档采样的累计起点，单位每声道帧。 */
    uint64_t call_begin_us = 0;       /* read/write 之前的本机单调时钟。 */
    uint64_t call_end_us = 0;         /* read/write 返回时刻，不是硬件采样时刻。 */
    uint64_t pts_us = 0;              /* 仅采集有效，来自模块的样本计数推导时间。 */
    uint64_t interval_us = 0;         /* 相邻采集完成时刻之差，不冒充硬件采样间隔。 */
    uint64_t xruns = 0;              /* 该方向累计的 XRUN 恢复次数。 */
    int frames = 0;                  /* 有效 PCM 帧数；失败的短写只记录已交付前缀。 */
    int channels = 0;                /* 此方向交错 PCM 声道数。 */
    rkmedia::AudioPlaybackTiming playback = {}; /* 仅播放记录有效；其他方向字段清零。 */
    std::array<int16_t, 1920> samples = {}; /* 自有副本，调用方原缓冲可立即复用。 */
};

/**
 * @brief 单个实验的录音与时间线写入器。
 * submit 只持短锁复制到固定队列，写盘线程才执行文件 IO 和电平计算。
 */
class DuplexRecorder {
public:
    DuplexRecorder() = default;
    ~DuplexRecorder();

    /**
     * @description: 原子创建新实验目录及文件，预分配队列后启动写盘线程。
     * @param options 已校验的实验配置；output_dir 必须不存在。
     * @return MEDIA_OK 成功；否则打印错误并保留已创建的部分文件，旧结果永不覆盖。
     */
    MediaResult open(const DuplexOptions &options);
    /**
     * @description: 持短锁复制记录，绝不等待队列空位或在调用线程写盘。
     * @param record 有效 PCM 前缀及其观测字段，返回后调用方可立即复用。
     * @return MEDIA_OK 已入队；队满返回 MEDIA_ERR_FULL，非法/已关闭或写盘失败明确报错。
     */
    MediaResult submit(const DuplexRecord &record);
    /**
     * @description: 停止接收、排空队列、join 并检查 flush/close；允许重复调用。
     * @return MEDIA_OK 完整落盘；否则返回保存的写盘/队满/关闭错误。
     * @note 必须先停止所有音频生产者；不能与 submit 并发销毁对象。
     */
    MediaResult finish();
    /** @brief 生产者及写盘线程均结束后读取队列拒收总数，不能换算成实际音频丢帧。 */
    uint64_t rejectedRecords() const { return rejected_records_; }
    /** @brief 生产者停止后读取归档队列最高深度。 */
    uint64_t queueHighWatermark() const { return high_watermark_; }

private:
    /** @brief 顺序写入两个 PCM 文件及共用 CSV，直到关闭且队列排空。 */
    void workerMain();
    /** @brief 写入一条记录，计算每声道峰值/RMS/近满幅数和全零数。 */
    MediaResult writeRecord(const DuplexRecord &record);

    /* 仅 open/finish 和文件写入线程访问；销毁前先 join。 */
    FILE *capture_file_ = NULL;       /* capture_raw.pcm，原始所有采集声道。 */
    FILE *render_file_ = NULL;        /* render_reference.pcm，成功交付 ALSA 的前缀。 */
    FILE *processed_file_ = NULL;     /* capture_aec.pcm，单声道；关闭AEC时为选定MIC逐样本直通。 */
    FILE *timeline_file_ = NULL;      /* timing.csv，分别记录调用与播放状态。 */
    DuplexDiagnostics diagnostics_{}; /* 可选诊断归档，只有唯一写盘线程调用write。 */
    DuplexMonitor monitor_{};        /* 汇总设备、性能、包装层事件，不访问ALSA或APM内部对象。 */
    std::thread writer_ = {};        /* 唯一写盘线程。 */
    std::atomic<int> result_{MEDIA_OK}; /* 文件错误向音频生产者传播。 */

    /* queue_mutex_ 保护以下队列索引、停止标志和队列存储。 */
    std::mutex queue_mutex_ = {};     /* 保护有界队列，不覆盖文件 IO。 */
    std::condition_variable available_ = {}; /* 队列出现记录或关闭时唤醒写盘线程。 */
    std::vector<DuplexRecord> queue_ = {}; /* 初始化时分配 256 个槽，不逐块申请内存。 */
    size_t head_ = 0;                /* 下一条待消费记录的槽位。 */
    size_t count_ = 0;               /* 当前排队记录数，不含已出队的写盘记录。 */
    bool closing_ = false;           /* 不再接受新记录；已入队的记录仍会排空。 */
    uint64_t high_watermark_ = 0;     /* queue_mutex_保护，停止生产后可直接读取。 */
    uint64_t rejected_records_ = 0;   /* 队满拒收记录数；当前策略报错停止，不静默丢音频。 */
};
} // namespace rkmedia_test
#endif
