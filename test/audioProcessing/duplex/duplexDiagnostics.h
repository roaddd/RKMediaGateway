/** @file duplexDiagnostics.h
 * @brief 诊断文件格式及采样映射，隔离于录放和算法；只由已有写盘线程执行IO。
 */
#ifndef RKMGW_DUPLEX_DIAGNOSTICS_H
#define RKMGW_DUPLEX_DIAGNOSTICS_H
#include "commonDef.h"
#include <cstdint>
#include <cstdio>
#include <string>
namespace rkmedia_test {
struct DuplexRecord;
/** @brief 有限数量文件和计数，不创建额外线程、不保留整场音频。 */
class DuplexDiagnostics {
public:
    /**
     * @description: 在录音器已独占创建的新目录中打开诊断文件，不创建线程。
     * @param directory 已存在的新实验目录，内部文件必须不存在。
     * @return MEDIA_OK 成功；失败报错，调用close回收已打开文件并保留证据。
     */
    MediaResult open(const std::string &directory);
    /**
     * @description: 在唯一写盘线程归档逐块映射和低频指标，缺失数据只记N/A。
     * @param record 自有PCM和诊断副本；has_diagnostics=false时无操作成功。
     * @return MEDIA_OK 成功；非法块或写盘错误时报错，使整次实验失败。
     */
    MediaResult write(const DuplexRecord &record);
    /**
     * @description: 生产者及写盘线程退出后关闭全部文件，可重复调用。
     * @return MEDIA_OK 完整落盘；flush/close失败时打印错误并返回MEDIA_ERR。
     */
    MediaResult close();
private:
    /** @brief 指标每秒归档一次；查询快照时间与文件记录时间分别保存。 */
    MediaResult writeMetrics(const DuplexRecord &record);
    FILE *linear_ = nullptr; /* 16kHz单声道归一化float32小端，只包含实际有效块。 */
    FILE *blocks_ = nullptr; /* aec_blocks.csv，将实际文件位置映射到原采集块，保留不可用块。 */
    FILE *metrics_ = nullptr; /* aec_metrics.csv，可选指标以N/A表示不可用。 */
    uint64_t linear_samples_ = 0; /* 已写入16kHz文件的采样数，与原始48kHz索引不可混用。 */
    uint64_t last_metrics_us_ = 0; /* 最近归档记录的单调时间，不是ADC/DAC时间。 */
};
}
#endif
