# vendor/piper/CMakeLists.txt
#
# 嵌入 Piper TTS C++ 源码（MIT 许可证）。
#
# 依赖（需要用户/部署侧提供，不随 repo 分发）：
#   - onnxruntime_cxx_api.h + libonnxruntime.so/dll
#   - piper-phonemize（二选一）：
#       * 预编译/安装库：PIPER_PHONEMIZE_ROOT/include + lib
#       * 源码编译：PIPER_PHONEMIZE_SRC 指向 piper-phonemize 的 src/
#   - espeak-ng（C 库）
#   - spdlog + fmt（源码编译 piper-phonemize 时显式链接 fmt）
#   - utf8cpp（可选，UTF8CPP_ROOT 指向安装根）
#
# 需要的环境变量（也可在 CMake 命令行 -D 指定）：
#   ONNXRUNTIME_ROOT       onnxruntime 安装根（include/ + lib/）
#   PIPER_PHONEMIZE_ROOT   piper-phonemize 安装根（include/piper-phonemize/）
#   PIPER_PHONEMIZE_SRC    piper-phonemize 源码根（含 phoneme_ids.cpp）
#   ESPEAK_NG_ROOT         espeak-ng 安装根（可选，通常系统目录）
#   FMT_ROOT               fmt 安装根（可选，源码模式下链接）
#   UTF8CPP_ROOT           utf8cpp 安装根（可选）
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

# piper-phonemize 源码模式：显式指定，或安装根下自带 src/。
set(PIPER_PHONEMIZE_SRC "" CACHE PATH "piper-phonemize source root (contains phoneme_ids.cpp)")
if(NOT PIPER_PHONEMIZE_SRC AND DEFINED ENV{PIPER_PHONEMIZE_SRC})
    set(PIPER_PHONEMIZE_SRC "$ENV{PIPER_PHONEMIZE_SRC}")
endif()
# 支持两种布局：根目录直接含 .cpp，或根目录下 src/ 含 .cpp
if(PIPER_PHONEMIZE_SRC AND EXISTS "${PIPER_PHONEMIZE_SRC}/src/phoneme_ids.cpp" AND NOT EXISTS "${PIPER_PHONEMIZE_SRC}/phoneme_ids.cpp")
    set(PIPER_PHONEMIZE_SRC "${PIPER_PHONEMIZE_SRC}/src")
endif()
if(NOT PIPER_PHONEMIZE_SRC AND PIPER_PHONEMIZE_ROOT AND
   EXISTS "${PIPER_PHONEMIZE_ROOT}/src/phoneme_ids.cpp")
    set(PIPER_PHONEMIZE_SRC "${PIPER_PHONEMIZE_ROOT}/src")
endif()

set(SK_PIPER_PHONEMIZE_SRC_FILES "")
if(PIPER_PHONEMIZE_SRC AND EXISTS "${PIPER_PHONEMIZE_SRC}/phoneme_ids.cpp")
    list(APPEND SK_PIPER_PHONEMIZE_SRC_FILES
        "${PIPER_PHONEMIZE_SRC}/phoneme_ids.cpp"
        "${PIPER_PHONEMIZE_SRC}/phonemize.cpp"
        "${PIPER_PHONEMIZE_SRC}/shared.cpp"
        "${PIPER_PHONEMIZE_SRC}/tashkeel.cpp")
endif()

if(NOT DEFINED ESPEAK_NG_ROOT AND DEFINED ENV{ESPEAK_NG_ROOT})
    set(ESPEAK_NG_ROOT "$ENV{ESPEAK_NG_ROOT}")
endif()
if(NOT DEFINED FMT_ROOT AND DEFINED ENV{FMT_ROOT})
    set(FMT_ROOT "$ENV{FMT_ROOT}")
endif()
if(NOT DEFINED UTF8CPP_ROOT AND DEFINED ENV{UTF8CPP_ROOT})
    set(UTF8CPP_ROOT "$ENV{UTF8CPP_ROOT}")
endif()

# 依赖都齐了才建库
if(ONNXRUNTIME_ROOT AND PIPER_PHONEMIZE_ROOT AND
   EXISTS "${ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h" AND
   EXISTS "${PIPER_PHONEMIZE_ROOT}/include/piper-phonemize/phonemize.hpp")

    message(STATUS "[piper] 嵌入 C++ 源码模式（ONNXRUNTIME_ROOT=${ONNXRUNTIME_ROOT}）")

    add_library(sk_piper_cpp STATIC
        ${CMAKE_CURRENT_LIST_DIR}/src/cpp/piper.cpp
        ${CMAKE_CURRENT_LIST_DIR}/plat_piper_cpp.cpp
        ${SK_PIPER_PHONEMIZE_SRC_FILES}
    )

    target_include_directories(sk_piper_cpp PUBLIC
        ${CMAKE_CURRENT_LIST_DIR}/src/cpp
        ${CMAKE_CURRENT_LIST_DIR}/..              # for plat_piper_cpp.h
        ${ONNXRUNTIME_ROOT}/include
        ${CMAKE_CURRENT_LIST_DIR}/../piper_deps/pphonemize_include  # 源码统一头文件
    )
    if(PIPER_PHONEMIZE_SRC)
        # 源码模式：.cpp 用 "phoneme_ids.hpp"（不带前缀），需要源码目录
        target_include_directories(sk_piper_cpp PUBLIC ${PIPER_PHONEMIZE_SRC})
    endif()
    if(UTF8CPP_ROOT)
        target_include_directories(sk_piper_cpp PUBLIC ${UTF8CPP_ROOT}/include)
    endif()
    # msys2 路径兜底：utf8cpp 头文件在 include/utf8cpp/ 下
    if(EXISTS "D:/msys64/ucrt64/include/utf8cpp/utf8/checked.h")
        target_include_directories(sk_piper_cpp PUBLIC "D:/msys64/ucrt64/include/utf8cpp")
    endif()

    # 链接 onnxruntime（C API，C++ header 封装）
    find_library(ONNXRUNTIME_LIB
        NAMES onnxruntime
        PATHS "${ONNXRUNTIME_ROOT}/lib" "${ONNXRUNTIME_ROOT}/lib64"
        NO_DEFAULT_PATH)

    # espeak-ng 是 piper 的硬依赖；预编译库可能已传递链接，这里仍显式找一次。
    find_library(ESPEAK_NG_LIB
        NAMES espeak-ng
        PATHS "${ESPEAK_NG_ROOT}/lib" "${ESPEAK_NG_ROOT}/lib64"
              "D:/msys64/ucrt64/lib")

    if(SK_PIPER_PHONEMIZE_SRC_FILES)
        # 源码模式：fmt/spdlog 用 header-only，不需要链接库
        target_link_libraries(sk_piper_cpp PUBLIC
            ${ONNXRUNTIME_LIB}
            ${ESPEAK_NG_LIB}
        )
    else()
        # 预编译模式：优先用 piper-phonemize 安装库（ARM64 部署脚本走这条路）。
        find_library(PIPER_PHONEMIZE_LIB
            NAMES piper_phonemize
            PATHS "${PIPER_PHONEMIZE_ROOT}/lib" "${PIPER_PHONEMIZE_ROOT}/lib64"
            NO_DEFAULT_PATH)
        target_link_libraries(sk_piper_cpp PUBLIC
            ${ONNXRUNTIME_LIB}
            ${PIPER_PHONEMIZE_LIB}
            ${ESPEAK_NG_LIB}
        )
    endif()

    # 定义 SK_PIPER_CPP_AVAILABLE，plat.c 据此选择走 C++ API 还是 subprocess
    target_compile_definitions(sk_piper_cpp PUBLIC
        SK_PIPER_CPP_AVAILABLE=1
        FMT_HEADER_ONLY=1          # fmt 用 header-only，避免链接库符号不匹配
        SPDLOG_HEADER_ONLY=1      # spdlog 也用 header-only
        PIPERPHONEMIZE_EXPORT=     # 静态库：禁用 dllexport（否则导出/导入符号不匹配）
    )
    # MinGW 静态库（espeak-ng）与 LTO 不兼容，禁用 LTO
    set_target_properties(sk_piper_cpp PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)

else()
    message(STATUS "[piper] 未找到 onnxruntime/piper-phonemize，使用 subprocess 模式（外部 piper.exe）")
endif()
