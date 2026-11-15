/** @file audio_processing_header_test.c
 * @brief 以 C11 编译公共头文件，防止 APM/C++ 类型泄漏进 C 模块。
 */
#include "audioProcessing.h"

void audio_processing_c_header_probe(AudioProcessingConfig *config)
{
    if (config != NULL)
        config->pcm.sample_rate = 48000;
}
