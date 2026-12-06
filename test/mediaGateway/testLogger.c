/**
 * @file testLogger.c
 * @brief 离线配置测试的标准错误日志后端，不依赖生产日志库。
 */
#include "logger.h"

#include <stdarg.h>
#include <stdio.h>

/** @brief 仅显示错误，使预期配置拒绝和意外失败都有可定位的原因。 */
void log_write(LogLevel level, const char *file, const char *function, int line, const char *format, ...)
{
    va_list args; /* 由 va_start 初始化。 */

    (void)file;
    (void)function;
    (void)line;
    if (level < LOG_LEVEL_ERROR)
        return;
    va_start(args, format);
    fputs("[CONFIG_TEST_ERROR] ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
}
