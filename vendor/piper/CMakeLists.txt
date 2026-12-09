# vendor/piper/CMakeLists.txt
#
# 嵌入 Piper TTS C++ 源码（MIT 许可证）。
#
# 依赖（需要用户/部署侧提供，不随 repo 分发）：
#   - onnxruntime_cxx_api.h + libonnxruntime.dll/lib
#   - piper-phonemize 头文件（header-only，不需要链接库）
#   - espeak-ng（C 库，msys2: mingw-w64-ucrt-x86_64-espeak-ng）
#   - spdlog + fmt（msys2: mingw-w64-ucrt-x86_64-spdlog）
#   - utfcpp（msys2: mingw-w64-ucrt-x86_64-utf8cpp）
#
# 没有依赖时不定义 sk_piper_cpp 目标，plat.c 自动回退 subprocess 模式。

if(NOT DEFINED ONNXRUNTIME_ROOT)
    if(DEFINED ENV{ONNXRUNTIME_ROOT})
        set(ONNXRUNTIME_ROOT "$ENV{ONNXRUNTIME_ROOT}")
    endif()
endif()

if(NOT DEFINED PIPER_PHONEMIZE_ROOT)
    if(DEFINED ENV{PIPER_PHONEMIZE_ROOT})
        set(PIPER_PHONEMIZE_ROOT "$ENV{PIPER_PHONEMIZE_ROOT}")
    endif()
endif()

# 依赖都齐了才建库
if(ONNXRUNTIME_ROOT AND PIPER_PHONEMIZE_ROOT AND
   EXISTS "${ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h" AND
   EXISTS "${PIPER_PHONEMIZE_ROOT}/include/piper-phonemize/phonemize.hpp")

    message(STATUS "[piper] 嵌入 C++ 源码模式（ONNXRUNTIME_ROOT=${ONNXRUNTIME_ROOT}）")

    add_library(sk_piper_cpp STATIC
        ${CMAKE_CURRENT_LIST_DIR}/src/cpp/piper.cpp
        ${CMAKE_CURRENT_LIST_DIR}/plat_piper_cpp.cpp
        # piper-phonemize 实现源码（从 rhasspy/piper-phonemize clone）
        E:/piper-phonemize-src/src/phoneme_ids.cpp
        E:/piper-phonemize-src/src/phonemize.cpp
        E:/piper-phonemize-src/src/shared.cpp
        E:/piper-phonemize-src/src/tashkeel.cpp
    )

    target_include_directories(sk_piper_cpp PUBLIC
        ${CMAKE_CURRENT_LIST_DIR}/src/cpp
        ${CMAKE_CURRENT_LIST_DIR}/..              # for plat_piper_cpp.h
        ${ONNXRUNTIME_ROOT}/include
        ${PIPER_PHONEMIZE_ROOT}/include            # piper-phonemize 头文件（统一版本）
        D:/msys64/ucrt64/include/utf8cpp          # Google UTF8-CPP
    )

    # 链接 onnxruntime（C API，C++ header 封装）
    find_library(ONNXRUNTIME_LIB
        NAMES onnxruntime
        PATHS "${ONNXRUNTIME_ROOT}/lib" "${ONNXRUNTIME_ROOT}/lib64"
        NO_DEFAULT_PATH)

    # 链接 espeak-ng（msys2 MinGW 版，C 库兼容）
    find_library(ESPEAK_NG_LIB
        NAMES espeak-ng
        PATHS "D:/msys64/ucrt64/lib"
        NO_DEFAULT_PATH)

    # 链接 fmt（spdlog 依赖的格式化库）
    find_library(FMT_LIB
        NAMES fmt
        PATHS "D:/msys64/ucrt64/lib"
        NO_DEFAULT_PATH)

    target_link_libraries(sk_piper_cpp PUBLIC
        ${ONNXRUNTIME_LIB}
        ${ESPEAK_NG_LIB}
        ${FMT_LIB}
    )

    # 定义 SK_PIPER_CPP_AVAILABLE，plat.c 据此选择走 C++ API 还是 subprocess
    target_compile_definitions(sk_piper_cpp PUBLIC SK_PIPER_CPP_AVAILABLE=1)

else()
    message(STATUS "[piper] 未找到 onnxruntime/piper-phonemize，使用 subprocess 模式（外部 piper.exe）")
endif()
