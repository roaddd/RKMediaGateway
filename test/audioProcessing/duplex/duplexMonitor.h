/** @file duplexMonitor.h
 * @brief 双工链路观测汇总：消费所属模块的自有快照，不访问设备/APM/队列内部对象。
 */
#ifndef RKMGW_DUPLEX_MONITOR_H
#define RKMGW_DUPLEX_MONITOR_H
#include "audioProcessing.h"
#include <cstdio>
#include <string>
namespace rkmedia_test {
struct DuplexRecord;
/** @brief 由现有唯一写盘线程调用，不另建监控线程，不在算法内执行IO。 */
class DuplexMonitor {
public:
    /**
     * @description: 在已独占的新目录中创建汇总文件，不启动线程或打开声卡。
     * @param directory 已存在的新实验目录；所有目标文件必须不存在。
     * @return MEDIA_OK成功；失败打印错误，随后必须close回收部分资源。
     */
    MediaResult open(const std::string &directory);
    /**
     * @description: 唯一写盘线程消费所属模块的快照，未开启时无操作成功。
     * @param record 自有录放/处理记录；不借用设备、队列或APM内部指针。
     * @return MEDIA_OK成功；写盘失败打印错误，调用方须使整次实验失败。
     */
    MediaResult write(const DuplexRecord &record);
    /**
     * @description: 所有生产者和写盘线程结束后关闭文件，可重复调用。
     * @return MEDIA_OK全部落盘；否则打印flush/close错误并返回MEDIA_ERR。
     */
    MediaResult close();
private:
    /** @brief 保存同一次采集设备状态，保留时钟种类及各字段有效性。 */
    MediaResult writeCapture(const DuplexRecord &record);
    /** @brief 约每秒采样进程CPU并保存已有队列快照；不把进程CPU当作AEC CPU。 */
    MediaResult writePerformance(const DuplexRecord &record);
    /** @brief 累计计数改变时记录观测事件，不声明AEC3内部事件或已收敛。 */
    MediaResult writeEvents(const DuplexRecord &record);
    /** @brief 事件时间是观测时刻，value为累计计数，不是丢失音频帧数。 */
    MediaResult event(uint64_t observed_us, const char *name, uint64_t value);

    /* 文件仅由原有写盘线程访问，open/close位于线程启动前/退出后。 */
    FILE *capture_ = nullptr; /* capture_timing.csv，每个采集period的查询快照。 */
    FILE *performance_ = nullptr; /* performance.csv，队列与CPU口径明确区分。 */
    FILE *events_ = nullptr; /* audio_events.csv，仅记录已观测到的包装层/设备事件。 */

    /* 下列节流和差分状态也只由唯一写盘线程更新，不新增锁。 */
    uint64_t last_record_us_ = 0; /* 最近归档性能的接口完成时间，仅用于节流。 */
    uint64_t last_cpu_wall_us_ = 0; /* 实际CPU查询的单调时钟，与record时间分开。 */
    uint64_t last_process_cpu_us_ = 0; /* 上次进程累计CPU，按一核100%计算，允许超过100%。 */
    uint64_t capture_xruns_ = 0; /* 上次观测到的采集恢复次数。 */
    uint64_t playback_xruns_ = 0; /* 上次观测到的播放恢复次数。 */
    AudioProcessingStats wrapper_ = {}; /* 上次观测到的包装层计数，不冒充内部render缓冲事件。 */
};
}
#endif
