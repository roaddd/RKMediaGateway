/** @file audio_processing_test_logger.cpp
 * @brief 测试使用终端日志后端，保留错误可见性且不重定向网关的标准输出。
 */
#include "logger.h"
#include <cstdarg>
#include <cstdio>

/** @brief 测试专用日志落到 stderr，错误路径立即可见，不创建或覆盖网关日志文件。 */
extern "C" void log_write(LogLevel level, const char *file, const char *func, int line, const char *format, ...)
{
    va_list arguments = {};
    const char *labels[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    const char *label = level >= LOG_LEVEL_DEBUG && level <= LOG_LEVEL_ERROR ? labels[level] : "UNKNOWN";
    (void)file;
    (void)line;
    va_start(arguments, format);
    std::fprintf(stderr, "[%s] %s: ", label, func);
    std::vfprintf(stderr, format, arguments);
    std::fprintf(stderr, "\n");
    va_end(arguments);
}
