# vendor/piper/CMakeLists.txt
#
# 嵌入 Piper TTS C++ 源码（MIT 许可证）。
#
# 依赖（需要用户/部署侧提供，不随 repo 分发）：
#   - onnxruntime_cxx_api.h + libonnxruntime.so/dll
#   - piper-phonemize/phoneme_ids.hpp, phonemize.hpp, tashkeel.hpp
#   - espeak-ng
#
# 用法（主 CMakeLists.txt）：
#   set(SK_PIPER_DIR ${CMAKE_SOURCE_DIR}/vendor/piper)
#   find_package(ONNXRuntime QUIET)   # 或手动指定
#   include(${SK_PIPER_DIR}/CMakeLists.txt)
#   if(TARGET sk_piper_cpp)
#       target_link_libraries(skedaddle_plat PUBLIC sk_piper_cpp)
#   endif()
#
# 没有依赖时不定义 sk_piper_cpp 目标，plat.c 自动回退 subprocess 模式。

# 需要的环境变量：
#   ONNXRUNTIME_ROOT    onnxruntime 安装根（include/ + lib/）
#   PIPER_PHONEMIZE_ROOT  piper-phonemize 安装根（include/piper-phonemize/）
#   ESPEAK_NG_ROOT      espeak-ng 安装根（可选，通常系统目录）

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
    )

    target_include_directories(sk_piper_cpp PUBLIC
        ${CMAKE_CURRENT_LIST_DIR}/src/cpp
        ${CMAKE_CURRENT_LIST_DIR}/..              # for plat_piper_cpp.h
        ${ONNXRUNTIME_ROOT}/include
        ${PIPER_PHONEMIZE_ROOT}/include
    )

    # 链接 onnxruntime + espeak-ng + piper_phonemize
    find_library(ONNXRUNTIME_LIB
        NAMES onnxruntime
        PATHS "${ONNXRUNTIME_ROOT}/lib" "${ONNXRUNTIME_ROOT}/lib64"
        NO_DEFAULT_PATH)

    find_library(PIPER_PHONEMIZE_LIB
        NAMES piper_phonemize
        PATHS "${PIPER_PHONEMIZE_ROOT}/lib" "${PIPER_PHONEMIZE_ROOT}/lib64"
        NO_DEFAULT_PATH)

    target_link_libraries(sk_piper_cpp PUBLIC
        ${ONNXRUNTIME_LIB}
        ${PIPER_PHONEMIZE_LIB}
    )

    # 定义 SK_PIPER_CPP_AVAILABLE，plat.c 据此选择走 C++ API 还是 subprocess
    target_compile_definitions(sk_piper_cpp PUBLIC SK_PIPER_CPP_AVAILABLE=1)

else()
    message(STATUS "[piper] 未找到 onnxruntime/piper-phonemize，使用 subprocess 模式（外部 piper.exe）")
endif()
