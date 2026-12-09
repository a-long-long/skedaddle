/* plat_piper_cpp.cpp — 把 piper C++ API 包成 C 接口。
 * 仅在 SK_PIPER_CPP_AVAILABLE 时编译（CMakeLists.txt 决定）。 */
#include "plat_piper_cpp.h"

#ifdef SK_PIPER_CPP_AVAILABLE

#include "piper.hpp"
#include <iostream>
#include <fstream>
#include <cstring>

static piper::PiperConfig g_config;
static piper::Voice g_voice;
static bool g_initialized = false;
static std::optional<piper::SpeakerId> g_speakerId;

extern "C" int sk_piper_cpp_init(const char *model_path, const char *espeak_data_path)
{
    if (g_initialized) return 0;
    try {
        if (espeak_data_path) {
            g_config.eSpeakDataPath = espeak_data_path;
        }
        piper::initialize(g_config);

        std::string modelConfigPath = std::string(model_path) + ".json";
        bool useCuda = false;
        piper::loadVoice(g_config, model_path, modelConfigPath, g_voice, g_speakerId, useCuda);
        g_initialized = true;
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "[piper_cpp] init failed: " << e.what() << std::endl;
        return -1;
    }
}

extern "C" int sk_piper_cpp_speak_to_wav(const char *text, const char *wav_path)
{
    if (!g_initialized) return -1;
    try {
        std::ofstream audioFile(wav_path, std::ios::binary);
        if (!audioFile.is_open()) return -1;
        piper::SynthesisResult result;
        piper::textToWavFile(g_config, g_voice, text, audioFile, result);
        audioFile.close();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "[piper_cpp] speak failed: " << e.what() << std::endl;
        return -1;
    }
}

extern "C" void sk_piper_cpp_shutdown(void)
{
    if (g_initialized) {
        piper::terminate(g_config);
        g_initialized = false;
    }
}

extern "C" int sk_piper_cpp_ready(void)
{
    return g_initialized ? 1 : 0;
}

#else  /* !SK_PIPER_CPP_AVAILABLE */

/* 没编译进 C++ 时，所有接口返回失败 → plat.c 自动回退 subprocess */
extern "C" int sk_piper_cpp_init(const char *, const char *) { return -1; }
extern "C" int sk_piper_cpp_speak_to_wav(const char *, const char *) { return -1; }
extern "C" void sk_piper_cpp_shutdown(void) {}
extern "C" int sk_piper_cpp_ready(void) { return 0; }

#endif
