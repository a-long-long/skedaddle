/* plat_piper_cpp.h — C 接口封装 Piper C++ API。
 *
 * 设计：plat.c（C 文件）不直接调 piper.hpp（C++），通过这个 C wrapper 隔离。
 * 编译时根据 SK_PIPER_CPP_AVAILABLE 决定是否真用 C++，否则返回失败回退 subprocess。
 */
#ifndef SK_PIPER_CPP_H
#define SK_PIPER_CPP_H

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化：加载模型 + espeak-ng-data。返回 0 成功。
 * model_path: zh_CN.onnx 路径（其同目录应有 .json config）
 * espeak_data_path: espeak-ng-data 目录（可为 NULL，用内置默认） */
int sk_piper_cpp_init(const char *model_path, const char *espeak_data_path);

/* 合成文本到 WAV 文件。返回 0 成功。 */
int sk_piper_cpp_speak_to_wav(const char *text, const char *wav_path);

/* 释放资源。 */
void sk_piper_cpp_shutdown(void);

/* 是否已初始化（用于 plat.c 判断走 C++ 还是 subprocess） */
int sk_piper_cpp_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* SK_PIPER_CPP_H */
