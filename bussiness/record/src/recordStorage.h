/** @file recordStorage.h
 *  @brief 录像线程使用的目录、容量和文件发布接口。
 */
#ifndef RKIPCAM_RECORD_STORAGE_H
#define RKIPCAM_RECORD_STORAGE_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    const char *directory;    /**< 由录像实例借用的目录路径。 */
    const char *mount_point;  /**< 由录像实例借用的挂载点。 */
    uint64_t quota;          /**< 目录占用配额，单位字节，0 表示不限。 */
    uint64_t reserve;        /**< 文件系统预留空间，单位字节。 */
    uint64_t bytes;          /**< 录像文件的计账字节数。 */
    uint64_t deleted;        /**< 已回收文件数。 */
    uint64_t recovered;      /**< 已恢复的临时文件数。 */
    int root_fd;             /**< 持有单写者锁的目录描述符，-1 表示未打开。 */
    int day_fd;              /**< 活动文件所在日期目录的描述符，-1 表示未打开。 */
    char current[256];       /**< 活动临时文件名，相对于日期目录。 */
} RecordStorage;

/**
 * @brief 打开录像目录并持锁，恢复临时片段后重新计账。
 * @param[in,out] storage 已配置路径和容量限制的实例。
 * @return 0 表示可用，-1 表示无法打开、加锁或完成扫描。
 */
int record_storage_start(RecordStorage *storage);
/**
 * @brief 关闭录像目录并释放独占锁。
 * @param[in,out] storage 已关闭活动文件的存储实例。
 */
void record_storage_stop(RecordStorage *storage);
/**
 * @brief 检查当前挂载和余量，按需删除最旧的已发布录像。
 * @param[in,out] storage 已打开目录的存储实例。
 * @param next 下一次提交所需的字节数。
 * @return 0 表示满足配额和介质余量，-1 表示检查或回收失败。
 */
int record_storage_reserve(RecordStorage *storage, uint64_t next);
/**
 * @brief 独占创建新片段的临时文件并保留其日期目录。
 * @param[in,out] storage 已打开目录且没有活动文件的存储实例。
 * @param stream 文件名中的码流名称。
 * @return 成功时返回交给 close 的文件流，失败时返回 NULL。
 */
FILE *record_storage_open(RecordStorage *storage, const char *stream);
/**
 * @brief 关闭文件并按要求发布，返回前释放文件流和日期目录描述符。
 * @param[in,out] storage 持有此文件所在日期目录的实例。
 * @param file record_storage_open 返回的活动文件流。
 * @param publish 非零时同步文件并将临时文件重命名为 MP4。
 * @return 0 表示完成，-1 表示刷新、同步、关闭或发布失败。
 */
int record_storage_close(RecordStorage *storage, FILE *file, int publish);

#endif
