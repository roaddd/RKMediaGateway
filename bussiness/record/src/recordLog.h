#ifndef RECORD_LOG_H
#define RECORD_LOG_H

#include "logger.h"

#include <errno.h>
#include <string.h>

/** @brief 记录失败的系统操作，保留调用方用于错误处理的 errno。 */
#define RECORD_LOG_ERRNO(operation, target)                                    \
    do                                                                        \
    {                                                                         \
        int saved_errno = errno;                                              \
        LOG_ERROR("record: %s failed for %s (errno=%d, %s)",                    \
                  (operation), (target), saved_errno, strerror(saved_errno));  \
        errno = saved_errno;                                                  \
    } while (0)

#endif
