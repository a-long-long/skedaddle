cmake_minimum_required(VERSION 3.13)
project(skedaddle C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -O2 -g")
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -O2 -g")

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# ---------------------------------------------------------------------------
# LTO（链接期优化）：实测 8 省 1280x800 第二帧 z9 132→125、z11 62→60、
# z13 45→44 ms，四档缩放逐像素 0 差异（PLAN.md §30）。
# ★ -O3 和 -march=native 都实测没有额外收益（z9 仍是 125），只留 LTO。
# ---------------------------------------------------------------------------
include(CheckIPOSupported)
check_ipo_supported(RESULT SK_IPO_OK OUTPUT SK_IPO_ERR)
if(SK_IPO_OK)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    message(STATUS "LTO 已开启（-flto）")
else()
    message(STATUS "LTO 不可用，按普通 -O2 构建：${SK_IPO_ERR}")
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# 依赖（方案2 架构约束：skedaddle_core 不链 SDL）。
# SDL 现仅出现在去 SDL 化门禁对照体 skedaddle_blend_equiv / skedaddle_clip_equiv（合法链 SDL2）。
# skedaddle_qt 只链 skedaddle_core + Qt Widgets；离屏出图走 src/ui/offscreen_shot.c（零 SDL）。
# （单头文件、零外部库），于是"核心零 SDL"完全可行。SDL2_ttf 已彻底移除。
# ---------------------------------------------------------------------------
macro(sk_require_pc var mod)
    pkg_check_modules(${var} REQUIRED ${mod})
    if(NOT ${var}_FOUND)
        message(FATAL_ERROR
            "${mod} 未找到。请先执行：source ${CMAKE_SOURCE_DIR}/env.sh 再重新 cmake。")
    endif()
endmacro()

# SDL2 只用于去 SDL 化门禁的两个对照工具，核心/Qt 前端并不链接它。
# 因此这里必须是**可选**依赖：缺 SDL2 时跳过对照工具，而不是让整个项目配置失败。
pkg_check_modules(SDL2 QUIET sdl2)
sk_require_pc(ZLIB       zlib)
sk_require_pc(SQLITE3    sqlite3)
sk_require_pc(PROTOC     libprotobuf-c)
sk_require_pc(ZSTD       libzstd)

# libprotobuf-c.pc 里写的是 prefix=/usr，但头文件只装到了 ~/.local/usr/include，
# 所以 pkg-config 给的 Cflags 是错的。这里自己找一次真实头文件位置：HINTS 优先、
# 默认路径兜底（曾经写成 NO_DEFAULT_PATH 只认 ~/.local，换机器直接 FATAL）。
find_path(PROTOC_REAL_INCLUDE_DIR
    NAMES protobuf-c/protobuf-c.h
    HINTS $ENV{HOME}/.local/usr/include ${PROTOC_INCLUDE_DIRS} /usr/local/include)
if(NOT PROTOC_REAL_INCLUDE_DIR)
    message(FATAL_ERROR "找不到 protobuf-c/protobuf-c.h（pkg-config 的 Cflags 指向的目录不存在）")
endif()
message(STATUS "protobuf-c hdr ${PROTOC_REAL_INCLUDE_DIR}")

# 链接也必须指到 ~/.local 那份 1.3.1（系统 /usr/lib/<arch> 里有一份 2019 年的
# 1.0.0，只有 .so.1 无 .so；头 1.3.1 库 1.0.0 能编过、一跑就废）。HINTS 把
# ~/.local 排前面（顺序即优先级），既钉死本机版本，又不阻断标准安装位置。
# 多架构子目录用 CMAKE_LIBRARY_ARCHITECTURE（CMake 按工具链自动推导）而非写死。
find_library(PROTOC_LIB NAMES protobuf-c libprotobuf-c
    HINTS $ENV{HOME}/.local/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE} $ENV{HOME}/.local/usr/lib
          ${PROTOC_LIBRARY_DIRS} /usr/local/lib)
if(NOT PROTOC_LIB)
    message(FATAL_ERROR "找不到 libprotobuf-c.so（本机在 ~/.local/usr/lib/<多架构三元组>，先 source env.sh）")
endif()
message(STATUS "protobuf-c lib ${PROTOC_LIB}")

# protobuf-c 代码生成：Linux 用 protoc-c；Windows/MSYS2 的 protoc-c 实为
# protoc-gen-c 插件，必须走 `protoc --plugin=protoc-gen-c=...`。
if(WIN32)
    find_program(PROTOC        protoc REQUIRED)
    find_program(PROTOC_GEN_C NAMES protoc-gen-c protoc-gen-c.exe REQUIRED)
    message(STATUS "protoc         ${PROTOC}")
    message(STATUS "protoc-gen-c   ${PROTOC_GEN_C}")
else()
    find_program(PROTOC_C NAMES protoc-c REQUIRED)
    if(NOT PROTOC_C)
        message(FATAL_ERROR "protoc-c 未找到（本机在 ~/.local/usr/bin）。请先 source ${CMAKE_SOURCE_DIR}/env.sh")
    endif()
    message(STATUS "protoc-c       ${PROTOC_C}")
endif()

if(SDL2_FOUND)
    message(STATUS "sdl2          ${SDL2_VERSION}")
else()
    message(STATUS "sdl2          未找到（跳过 SDL 等价性对照工具）")
endif()
message(STATUS "protobuf-c    ${PROTOC_VERSION}")
message(STATUS "protoc-c      ${PROTOC_C}")

# ---------------------------------------------------------------------------
# protobuf-c 代码生成
# ---------------------------------------------------------------------------
set(GEN_DIR ${CMAKE_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${GEN_DIR})
set(PROTO_SRCS ${GEN_DIR}/osmformat.pb-c.c ${GEN_DIR}/fileformat.pb-c.c)
set(PROTO_HDRS ${GEN_DIR}/osmformat.pb-c.h ${GEN_DIR}/fileformat.pb-c.h)
# 生成源由 add_custom_command 产出，必须显式标记 GENERATED，否则 add_library
# 在配置期因文件尚不存在而拒绝创建目标。
set_source_files_properties(${PROTO_SRCS} ${PROTO_HDRS} PROPERTIES GENERATED TRUE)

if(WIN32)
    add_custom_command(
        OUTPUT ${PROTO_SRCS} ${PROTO_HDRS}
        COMMAND ${PROTOC} --plugin=protoc-gen-c=${PROTOC_GEN_C} --c_out=${GEN_DIR}
                -I ${CMAKE_SOURCE_DIR}/proto
                ${CMAKE_SOURCE_DIR}/proto/osmformat.proto
                ${CMAKE_SOURCE_DIR}/proto/fileformat.proto
        DEPENDS ${CMAKE_SOURCE_DIR}/proto/osmformat.proto
                ${CMAKE_SOURCE_DIR}/proto/fileformat.proto
        COMMENT "Generating protobuf-c bindings (Windows: protoc + plugin)"
        VERBATIM)
else()
    add_custom_command(
        OUTPUT ${PROTO_SRCS} ${PROTO_HDRS}
        COMMAND ${PROTOC_C} --c_out=${GEN_DIR} -I ${CMAKE_SOURCE_DIR}/proto
                ${CMAKE_SOURCE_DIR}/proto/osmformat.proto
                ${CMAKE_SOURCE_DIR}/proto/fileformat.proto
        DEPENDS ${CMAKE_SOURCE_DIR}/proto/osmformat.proto
                ${CMAKE_SOURCE_DIR}/proto/fileformat.proto
        COMMENT "Generating protobuf-c bindings for OSM PBF schema"
        VERBATIM)
endif()

# ---------------------------------------------------------------------------
# 核心库 + 阶段 1 叶子库（ARCH_ASSESSMENT.md §4，字面补全拆分）
#   src/utils 内的 4 个模块拆成独立 STATIC 库：
#     skedaddle_plat / skedaddle_strpool（纯叶子，零内部依赖）
#     skedaddle_geo（唯一下探：datum → i18n，见下） skedaddle_mem（仅依赖 skedaddle_plat：mem → plat）
#   加 skedaddle_pbf（src/pbf/*）与 skedaddle_i18n（src/i18n/*，纯叶子）共 6 个叶子库，
#   全部链进 skedaddle_core 的 PUBLIC 接口；24 个 exe 继续只链 skedaddle_core
#   （本阶段不改它们的 target_link_libraries）。
#   依赖：i18n 纯叶子；mem → plat；geo → i18n；其余零内部依赖，拆库零破环风险。
# ---------------------------------------------------------------------------
set(PBF_SRCS
    src/pbf/pbf_stream.c
    src/pbf/pbf_block.c
    ${PROTO_SRCS}
    ${PROTO_HDRS})

# 阶段 2：把核心剩余模块提升为独立 STATIC 库（ARCH_ASSESSMENT.md §4 DAG）。
#   map → pbf, utils        route → map, utils
#   search → utils          render → map, route, search, settings, utils
#   ui → map, render, route, search, settings, utils
# ★ 2026-10-28 R2：原先 render/chrome.c + render/audit.c 住在 render 库里，因要读
#   App 全量定义而反向引用 ui/window.h ⇒ render↔ui 是真实的符号级环。现在这两个
#   文件已移到 ui/（git mv，历史保留）：render 退化为纯光栅层（零 ui 依赖），
#   ui → render 仍是既有正确方向 ⇒ 符号级环消除（见 PLAN.md §53）。
#   ⇒ 下面所有链接都**不再需要** -Wl,--start-group：模块依赖已是纯 DAG，
#     链接器单趟就能按拓扑序解析全部符号（实测：去掉 start-group 后全量
#     链接零 undefined reference，且出图逐字节一致）。
#     保留 start-group 反而会**掩盖**将来新引入的环——链接器多轮扫描会
#     悄悄补上，边界形同虚设。故已移除；R3 的分层门禁负责防回流。
set(MAP_SRCS
    src/map/road_tags.c
    src/map/binfmt.c
    src/map/graph_build.c
    src/map/pbfmap.c
    src/map/mapset.c
    src/map/namepool.c
    src/map/autobuild.c
    src/map/coverage.c
    src/map/map_view.c
    src/map/nm_read.c
    src/map/tileidx.c
    src/map/gpx.c)
set(ROUTE_SRCS
    src/route/st.c
    src/route/sew.c
    src/route/restr.c
    src/route/cost.c
    src/route/profile.c
    src/route/lmdist.c
    src/route/result.c
    src/route/route.c
    src/route/lmtable.c
    src/route/revidx.c
    src/route/maneuver.c
    src/route/navsim.c
    src/route/voice.c)
set(SEARCH_SRCS
    src/search/search.c
    src/search/addr.c
    src/search/history.c)
set(RENDER_SRCS
    src/render/paint.c
    src/render/paint_terrain.c
    src/render/raster.c
    src/render/band.c
    src/render/navdraw.c
    src/render/font.c
    src/render/labels.c
    src/render/reference_map.c
    src/render/world_basemap.c
    src/render/trackdraw.c)
set(UI_SRCS
    src/ui/window.c
    src/ui/overlay.c
    src/ui/voice_wire.c
    src/ui/offscreen_shot.c
    src/ui/chrome.c
    src/ui/audit.c)

# 阶段 1 叶子库：把 src/utils 按模块拆成 4 个独立 STATIC 库（字面补全阶段1）。
# 依赖关系：mem → plat；geo / strpool / plat 为纯叶子（零内部依赖）。
# 每个叶子库都 PUBLIC 暴露 ${CMAKE_SOURCE_DIR}/src 作为包含根，使消费者可用
# "utils/xxx.h"；并各自携带平台系统库（m / psapi），保证可独立复用。

# 平台相关链接（每个叶子库各自挂，不再聚合到单个 skedaddle_utils）：
#   Unix 需要 -lm（geo 等数学函数）；Windows 的 GetProcessMemoryInfo 在 psapi.dll。
if(UNIX)
    set(SK_LEAF_SYS_LIBS m)
elseif(WIN32)
    set(SK_LEAF_SYS_LIBS psapi)
else()
    set(SK_LEAF_SYS_LIBS "")
endif()

# 叶子库 1：skedaddle_plat（src/utils/plat.c，纯叶子）
# ★ plat.c 内的线程/互斥（sk_thread_create / SkMutex）用 pthread 实现，故 -pthread
#   由本库统一承载（"平台差异只在 plat.c"），所有经 sk_link_tool 链 plat 的目标自动带上。
#   原先漏挂，导致本机 Linux 链接 skedaddle_tts_selftest 等目标时报 pthread_create 未定义
#   （Windows/MinGW 不需要显式 -pthread，副机自测未踩到）。
add_library(skedaddle_plat STATIC src/utils/plat.c)
target_include_directories(skedaddle_plat PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_plat PUBLIC ${SK_LEAF_SYS_LIBS} Threads::Threads)
if(WIN32)
    target_compile_options(skedaddle_plat PUBLIC -Wno-format)
endif()

# ---- Piper TTS C++ 嵌入（可选）----
# 设置 ONNXRUNTIME_ROOT / PIPER_PHONEMIZE_ROOT 环境变量后启用；
# 否则 plat.c 自动回退 subprocess 模式（外部 piper.exe）。
set(SK_PIPER_DIR ${CMAKE_SOURCE_DIR}/vendor/piper)
if(EXISTS ${SK_PIPER_DIR}/CMakeLists.txt)
    include(${SK_PIPER_DIR}/CMakeLists.txt)
    if(TARGET sk_piper_cpp)
        target_link_libraries(skedaddle_plat PUBLIC sk_piper_cpp)
        target_include_directories(skedaddle_plat PUBLIC ${SK_PIPER_DIR})
    endif()
endif()

# 叶子库 2：skedaddle_geo（src/utils/geo.c + datum.c）
#   ★ 唯一下探：datum.c 用 i18n_tr 本地化基准名 ⇒ 依赖 skedaddle_i18n（纯叶子），
#     不构成环；分层门禁 scripts/check_layers.sh 已按真实方向钉住 utils → i18n。
add_library(skedaddle_geo STATIC src/utils/geo.c src/utils/datum.c)
target_include_directories(skedaddle_geo PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_geo PUBLIC ${SK_LEAF_SYS_LIBS} skedaddle_i18n)

# 叶子库：skedaddle_i18n（极简多语言：以中文为原文，查表出英文，缺译回退中文）
add_library(skedaddle_i18n STATIC src/i18n/i18n.c)
target_include_directories(skedaddle_i18n PUBLIC ${CMAKE_SOURCE_DIR}/src)
if(WIN32)
    target_compile_options(skedaddle_geo PUBLIC -Wno-format)
endif()

# 叶子库 3：skedaddle_strpool（src/utils/strpool.c，纯叶子）
add_library(skedaddle_strpool STATIC src/utils/strpool.c)
target_include_directories(skedaddle_strpool PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_strpool PUBLIC ${SK_LEAF_SYS_LIBS})
if(WIN32)
    target_compile_options(skedaddle_strpool PUBLIC -Wno-format)
endif()

# 叶子库 4b：skedaddle_units（src/utils/units.c，纯叶子，零内部依赖）
#   2026-11-12 单位制：距离/速度格式化的唯一实现。放在 utils 叶子层，
#   route / ui / ui_qt 都能 include 而不形成反向依赖（check_layers.sh 会守）。
add_library(skedaddle_units STATIC src/utils/units.c)
target_include_directories(skedaddle_units PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_units PUBLIC ${SK_LEAF_SYS_LIBS})
if(WIN32)
    target_compile_options(skedaddle_units PUBLIC -Wno-format)
endif()

# 叶子库 4c：skedaddle_sha256（src/utils/sha256.c，纯叶子，零内部依赖）
#   2026-11-12 O2：NMBIN 内容摘要。放 utils 叶子层，map/binfmt.c 可 include
#   而不形成反向依赖；Android JNI 也能直接用，不引入 OpenSSL 运行时。
add_library(skedaddle_sha256 STATIC src/utils/sha256.c)
target_include_directories(skedaddle_sha256 PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_sha256 PUBLIC ${SK_LEAF_SYS_LIBS})
if(WIN32)
    target_compile_options(skedaddle_sha256 PUBLIC -Wno-format)
endif()

# 叶子库 4：skedaddle_mem（src/utils/mem.c，依赖 plat）
add_library(skedaddle_mem STATIC src/utils/mem.c)
target_include_directories(skedaddle_mem PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_mem PUBLIC skedaddle_plat ${SK_LEAF_SYS_LIBS})
if(WIN32)
    target_compile_options(skedaddle_mem PUBLIC -Wno-format)
endif()

# 叶子库 5：skedaddle_pbf（src/pbf/*，零内部依赖）
#   PBF 解码依赖 zlib（解压）与 protobuf-c（schema），生成头在 GEN_DIR。
add_library(skedaddle_pbf STATIC ${PBF_SRCS})
target_include_directories(skedaddle_pbf PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS}
    ${PROTOC_REAL_INCLUDE_DIR})
target_link_libraries(skedaddle_pbf PUBLIC ${ZLIB_LIBRARIES} ${PROTOC_LIB})
if(WIN32)
    target_compile_options(skedaddle_pbf PUBLIC -Wno-format)
endif()

# 阶段 2 模块库（DAG 顺序，见上方 MODULE_SRCS 注释；聚合层 skedaddle_core 见下方）。
# 每个模块库 PUBLIC 暴露 ${CMAKE_SOURCE_DIR}/src 含入根（消费者可用 "map/xxx.h"），
# 并链入自身的模块依赖。第三方库（z/sqlite3/protoc/m）统一由下方 skedaddle_core 聚合层
# 承载，模块库本身只表达"模块↔模块"依赖，便于独立复用。

# skedaddle_map：pbf + 全部叶子库
# gpx.c 真正调用 sqlite3_*（tracks.db 用户数据）⇒ 与 skedaddle_search 同样把
# sqlite3 收进本模块库，保证 gpx 系列工具只链 skedaddle_map 也能解析数据库符号。
add_library(skedaddle_map STATIC ${MAP_SRCS})
target_include_directories(skedaddle_map PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS} ${PROTOC_REAL_INCLUDE_DIR}
    ${ZSTD_INCLUDE_DIRS})
target_link_libraries(skedaddle_map PUBLIC
    skedaddle_pbf skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem
    skedaddle_sha256
    ${SQLITE3_LIBRARIES} ${ZSTD_LIBRARIES})

# skedaddle_search：仅叶子库（search→utils）。search.c 真正调用 sqlite3_*，
# 故把 sqlite3 收进本模块库，保证 search 系列工具（skedaddle_search_cli/skedaddle_places_build）
# 只链 skedaddle_search 也能解析数据库符号（模块可独立复用，不必拖整库）。
add_library(skedaddle_search STATIC ${SEARCH_SRCS})
target_include_directories(skedaddle_search PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS} ${PROTOC_REAL_INCLUDE_DIR})
target_link_libraries(skedaddle_search PUBLIC
    skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem
    ${SQLITE3_LIBRARIES})

# skedaddle_route：map + 叶子库
add_library(skedaddle_route STATIC ${ROUTE_SRCS})
target_include_directories(skedaddle_route PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS} ${PROTOC_REAL_INCLUDE_DIR})
target_link_libraries(skedaddle_route PUBLIC
    skedaddle_map skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem
    skedaddle_units skedaddle_sha256)

# skedaddle_render：map + route + search + settings + 叶子库
#   ★ 2026-10-28 R2 起 render 零 ui 依赖（chrome/audit 已移到 ui），
#     符号级环消除 ⇒ 无需再靠 start-group 消解，也不再隐式依赖 ui。
add_library(skedaddle_render STATIC ${RENDER_SRCS})
target_include_directories(skedaddle_render PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS} ${PROTOC_REAL_INCLUDE_DIR})
target_link_libraries(skedaddle_render PUBLIC
    skedaddle_map skedaddle_route skedaddle_search skedaddle_settings
    skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem)

# skedaddle_ui：render + route + search + map + 叶子库
add_library(skedaddle_ui STATIC ${UI_SRCS})
target_include_directories(skedaddle_ui PUBLIC
    ${CMAKE_SOURCE_DIR}/src ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS} ${PROTOC_REAL_INCLUDE_DIR})
target_link_libraries(skedaddle_ui PUBLIC
    skedaddle_render skedaddle_route skedaddle_search skedaddle_map skedaddle_settings
    skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem skedaddle_i18n)

# skedaddle_settings：完整设置系统（极简 INI 存读 + 设置清单），依赖仅 plat。
add_library(skedaddle_settings STATIC src/settings/settings.c)
target_include_directories(skedaddle_settings PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(skedaddle_settings PUBLIC skedaddle_plat)

# skedaddle_core：聚合层（方案2 架构边界的对外门面）。
#   ★ 仅含一个无副作用的锚点符号（src/core_anchor.c），不含业务 .c；
#     把 5 个模块库 + 5 个叶子库 + 第三方库聚合成一个链接面，
#     使 24 个 exe / skedaddle 等无需改动即可继续链接 skedaddle_core。
#   ★ 核心零 SDL：聚合层连 SDL 的 include 都不给；SDL 仅 skedaddle_blend_equiv / skedaddle_clip_equiv 合法链。
add_library(skedaddle_core STATIC src/core_anchor.c)

# ★ 核心不含 SDL：连 include 路径都不给。理由见上面"依赖"一节的架构约束。
#   谁需要 SDL（去 SDL 化门禁对照体）自己去直接链 SDL2。
target_include_directories(skedaddle_core PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${GEN_DIR}
    ${ZLIB_INCLUDE_DIRS}
    ${SQLITE3_INCLUDE_DIRS}
    ${PROTOC_INCLUDE_DIRS}
    ${PROTOC_REAL_INCLUDE_DIR})


# 平台相关链接：libm 只有类 Unix 有；Windows 的 GetProcessMemoryInfo 在 psapi.dll。
# 注意：必须并入同一次 target_link_libraries 调用。本机 CMake 3.22.1 对"同一目标的
# 第二次 target_link_libraries（且包在 if() 内）"会误报 target not built by this project，
# 故用配置期变量在这里一次性决定平台库，再在下方单次调用里展开。
if(UNIX)
    set(SKEDADDLE_CORE_SYS_LIBS m)
elseif(WIN32)
    set(SKEDADDLE_CORE_SYS_LIBS psapi)
else()
    set(SKEDADDLE_CORE_SYS_LIBS "")
endif()

# ★ 2026-10-28 R2：模块依赖已是纯 DAG（render 零 ui 依赖，符号级环消除），
#   链接器单趟即可按拓扑序解析全部符号 ⇒ 不再需要 -Wl,--start-group。
#   ★ 刻意保留"单趟链接"这项约束：start-group 会让链接器多轮扫描，把将来
#     新引入的符号级环**悄悄补上** ⇒ 边界形同虚设。R3 的分层门禁负责防回流。
target_link_libraries(skedaddle_core PUBLIC
    skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui skedaddle_settings
    skedaddle_pbf skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem skedaddle_units skedaddle_sha256
    ${ZLIB_LIBRARIES} ${SQLITE3_LIBRARIES} ${PROTOC_LIB} ${SKEDADDLE_CORE_SYS_LIBS})



# Windows（MSVC）需要这两个宏：_CRT_SECURE_NO_WARNINGS 关掉 POSIX 名字的"不安全"
# 警告（fopen/snprintf 我们是故意用的），_USE_MATH_DEFINES 放 M_PI。
# ★ 核心/Qt 不包含 SDL 头，因此不再给它们挂 SDL_MAIN_HANDLED；
#   仅两个 SDL 等价性对照目标在自己的 target 上定义该宏。
if(MSVC)
    target_compile_definitions(skedaddle_core PUBLIC
        _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
endif()
if(WIN32)
    # MinGW-w64 的 printf 格式检查把 %z / %ll 当成非法（ms_printf 原型），但这些
    # 是合法 C99，在 glibc/Linux 下零警告。此处仅抑制该工具链误报，不改变语义。
    target_compile_options(skedaddle_core PUBLIC -Wno-format)

# 阶段 2：同样的 Windows 编译选项/宏也要套到五个模块库上（skedaddle_core 已不含业务 .c，
# 真正的编译单元在模块库里）。叶子库（skedaddle_pbf/geo/...）已在各自定义处挂过 -Wno-format。
set(SK_ALL_MOD_LIBS
    skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui skedaddle_settings skedaddle_core)
if(MSVC)
    foreach(t ${SK_ALL_MOD_LIBS})
        target_compile_definitions(${t} PUBLIC
            _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
    endforeach()
endif()
if(WIN32)
    foreach(t ${SK_ALL_MOD_LIBS})
        target_compile_options(${t} PUBLIC -Wno-format)
    endforeach()
endif()

    # ★★ Windows(MSYS2) 必须走编译启动器，否则 gcc 会静默失败。
    # 现象：ninja 在 Windows 上通过 cmd.exe 执行编译命令，cmd.exe 里 gcc/g++ 退出码
    # 1 且 stderr 一个字都没有——看起来像"代码编译不过"，其实代码完全没问题。
    # 原因：cmd.exe 里没有 MSYS 运行时，MSYS 的路径转换层不生效，gcc 派生 cc1plus
    # 时传下去的 PATH 是 Windows 形式，子进程拿不到正确环境 ⇒ 启动即死、且不报错。
    # 解决：scripts/build_launcher.bat 把每次编译转到 MSYS2 的 sh 里跑，并由
    # scripts/cc_retry.sh 处理 Defender 实时防护可能误杀 cc1plus（stderr 为空 ⇒ 重试）。
    # 详见 scripts/build_win.sh 顶部的完整证据链。
    #
    # ★ 为什么用 target 属性而不是 CMAKE_C_COMPILER_LAUNCHER：
    #   后者是初始化变量，只在首次 configure 时生效 ⇒ 已有 build/ 的机器改了也不会
    #   生效（实测：设了但 ninja 生成的命令里根本没有它）。target 属性在生成阶段
    #   生效，对已有 cache 同样管用。
    set(SK_COMPILER_LAUNCHER "${CMAKE_SOURCE_DIR}/scripts/build_launcher.bat")
    # 若编译器本身已是包装脚本（cc_wrap/cxx_wrap），再套 build_launcher 会把 .bat
    # 嵌进 sh 里执行而失败（双包装）。此时启动器冗余，直接关掉。
    if(CMAKE_C_COMPILER MATCHES "cc_wrap" OR CMAKE_CXX_COMPILER MATCHES "cxx_wrap")
        set(SK_COMPILER_LAUNCHER "")
    endif()
    if(EXISTS "${SK_COMPILER_LAUNCHER}")
        message(STATUS "编译启动器  ${SK_COMPILER_LAUNCHER}（绕开 cmd.exe 下的 gcc 静默失败）")
    else()
        message(WARNING "找不到编译启动器 ${SK_COMPILER_LAUNCHER}；"
                        "在 Windows 上 gcc 可能静默失败（退出码 1、无输出）")
    endif()
endif()

# ---------------------------------------------------------------------------
# 阶段 2（续）：24 个 exe 改为只链所需模块库。
#   每个工具只链它真正用到的模块库（map/route/search/render/ui 的子集），
#   叶子库（pbf/geo/strpool/plat/mem）与第三方库（z/sqlite3/protoc/m）统一在
#   sk_link_tool 内补齐。
#   ★ 2026-10-28 R2：原先因 render↔ui 符号级环，所有项目库必须包在
#     -Wl,--start-group … -Wl,--end-group 里让链接器多轮扫描消解。环消除后
#     这个包裹已无必要（且会掩盖新引入的环），故 MSVC / GNU 两分支合并为一份。
#   这样每个 exe 的链接面被裁剪到最小，且依赖方向被链接器强制（偷偷反向依赖会
#   立刻 undefined-reference），符合 ARCH_ASSESSMENT.md §4 阶段2 的验收目标。
# ---------------------------------------------------------------------------
function(sk_link_tool tgt)
    target_link_libraries(${tgt} PRIVATE
        ${ARGN}
        skedaddle_pbf skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem skedaddle_units skedaddle_sha256
        ${ZLIB_LIBRARIES} ${SQLITE3_LIBRARIES} ${PROTOC_LIB} ${SK_LEAF_SYS_LIBS})
endfunction()

# ---------------------------------------------------------------------------
# 命令行工具（GUI 无法无头验证，逻辑一律做成可断言的 CLI）
# ---------------------------------------------------------------------------
add_executable(skedaddle_pbf_info tools/pbf_info.c)
sk_link_tool(skedaddle_pbf_info)

# 等高线生成工具：从 SRTM .hgt 瓦片生成 contours/contour_polyrefs/contour_pts 三件套。
# 零外部依赖（无 GDAL），直接读原始大端 int16 .hgt。
add_executable(skedaddle_gen_contours tools/gen_contours.c)
sk_link_tool(skedaddle_gen_contours skedaddle_map)
# 地形栅格生成工具：从 SRTM .hgt 生成 hillshade(山体阴影)/slope(坡度) 灰度栅格。
# Zevenbergen-Thorne 3x3 差分算坡度坡向，纯 CPU，无需 GPU。产物为 .terr 裸栅格。
add_executable(skedaddle_gen_terrain tools/gen_terrain.c)
target_link_libraries(skedaddle_gen_terrain PRIVATE m)
# 等高线「加载 + 绘制」判据：用生产 nmbin_open / paint_contours 数非背景像素。
# 与 scripts/contour_chain_check.py 配合，合成 DEM 即可验完整链路，无需真实 SRTM。
add_executable(skedaddle_contour_render_check tools/contour_render_check.c)
sk_link_tool(skedaddle_contour_render_check skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)


# PBF 按需解码显示层的等价性校验（"只留 PBF"方案的门禁）
add_executable(skedaddle_pbfmap_check tools/pbfmap_check.c)
sk_link_tool(skedaddle_pbfmap_check skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# via=way 转向限制形态探针（调研用）
add_executable(skedaddle_restr_probe tools/restr_probe.c)
sk_link_tool(skedaddle_restr_probe)

# nm_open() 读取端验证
add_executable(skedaddle_nm_read_test tools/nm_read_test.c)
sk_link_tool(skedaddle_nm_read_test skedaddle_map)

add_executable(skedaddle_mapset_nm_test tools/mapset_nm_test.c)
sk_link_tool(skedaddle_mapset_nm_test skedaddle_map skedaddle_route skedaddle_search skedaddle_render)

add_executable(skedaddle_graph_extract tools/graph_extract.c)
sk_link_tool(skedaddle_graph_extract skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

add_executable(skedaddle_graph_check tools/graph_check.c)
sk_link_tool(skedaddle_graph_check skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

add_executable(skedaddle_tag_stats tools/tag_stats.c)
sk_link_tool(skedaddle_tag_stats)

# ---------------------------------------------------------------------------
# SDL 适配层（skedaddle_sdl / window_sdl.c / skedaddle 可执行）已于 #88 彻底移除：
# 彻底 Qt 化后，交互前端是 skedaddle，离屏像素审计走 C 核心缓冲（chrome.c，
# a.qt_ui=0 把 chrome 画进缓冲、零 SDL）。本机不再构建任何 SDL GUI 二进制。
# 仅 skedaddle_blend_equiv / skedaddle_clip_equiv 仍合法链 SDL2（去 SDL 化门禁用的对照体）。
# ---------------------------------------------------------------------------

# 主程序（GUI）：原 skedaddle (SDL) 已移除，交互前端统一为 skedaddle（见下方 Qt 段）。

# Qt 前端（可选）：找到 Qt6 或 Qt5 的 Widgets 就多编一个 skedaddle。
#   同一份源码同时兼容 Qt5/Qt6：无 Q_OBJECT/信号槽，故无需 moc；事件坐标统一用
#   position()/angleDelta()。配置时给 -DCMAKE_PREFIX_PATH=<Qt前缀> 指定版本，
#   找不到则跳过本目标，不影响其余全部产物。
#   真实卫星源（天顶图数据）依赖 Qt Positioning（QGeoSatelliteInfoSource），可选：
#   找不到（本机 mingw_64 不带）则编译期宏 HAVE_QT_POSITIONING 不定义，天顶图
#   自动退化为确定性模拟星座兜底——功能始终可用、可演示。
set(QT "")
set(HAVE_QT_POSITIONING 0)
set(SKEDADDLE_POSITIONING_LIB "")
set(HAVE_QT_SERIALPORT 0)
set(SKEDADDLE_SERIALPORT_LIB "")
find_package(Qt6 COMPONENTS Widgets Network QUIET)
if(Qt6Widgets_FOUND)
    set(QT Qt6)
    find_package(Qt6 COMPONENTS Positioning QUIET)
    if(Qt6Positioning_FOUND)
        set(HAVE_QT_POSITIONING 1)
        set(SKEDADDLE_POSITIONING_LIB Qt6::Positioning)
    endif()
    find_package(Qt6 COMPONENTS SerialPort QUIET)
    if(Qt6SerialPort_FOUND)
        set(HAVE_QT_SERIALPORT 1)
        set(SKEDADDLE_SERIALPORT_LIB Qt6::SerialPort)
    endif()
else()
    find_package(Qt5 COMPONENTS Widgets Network QUIET)
    if(Qt5Widgets_FOUND)
        set(QT Qt5)
        find_package(Qt5 COMPONENTS Positioning QUIET)
        if(Qt5Positioning_FOUND)
            set(HAVE_QT_POSITIONING 1)
            set(SKEDADDLE_POSITIONING_LIB Qt5::Positioning)
        endif()
        find_package(Qt5 COMPONENTS SerialPort QUIET)
        if(Qt5SerialPort_FOUND)
            set(HAVE_QT_SERIALPORT 1)
            set(SKEDADDLE_SERIALPORT_LIB Qt5::SerialPort)
        endif()
    endif()
endif()
if(QT)
    message(STATUS "Qt 前端: 启用 (${QT} ${${QT}Widgets_VERSION})"
            " | Qt Positioning: ${HAVE_QT_POSITIONING}")
    set(SK_QT_SOURCES
        src/ui_qt/qt_main.cpp
        src/ui_qt/map_canvas.cpp
        src/ui_qt/qt_font.cpp
# 无头 UI 自检（--ui-test）：runUiSelfTest 从 main_window.cpp 拆出（2026-11-12），
# 只被 --ui-test 路径调用；共享 trc() 收进 qt_trc.h。
        src/ui_qt/main_window_uitest.cpp
# 离屏渲染：src/ui/offscreen_shot.c（offscreen_shot_main，零 SDL，纯内存缓冲 +
# 内建 24 位 BMP 写出）。该通道作为 skedaddle --shot-offscreen 的单一可信源。
# #88 后 map_shot 壳已删除，regress 直接吃 skedaddle --shot-offscreen
# （见 scripts/regress.sh 的 shot()/app_route/gpx_render/ovl_shot）。
        src/ui_qt/qt_icons.cpp
        src/ui_qt/main_window.cpp
# 搜索浮层（buildSearchOverlay/showSearch/hideSearch/doSearch/commitHit/closeSearch）
# 与轨迹面板（toggleTrackPanel/refreshTrackPanel/importGpx/exportGpx/...）
# 与菜单系统（buildMenus/clearMenus/rebuildGridCtx/坐标系/网格类型）
# 与右栏按钮（buildRightCol：放大/缩小/定位/昼夜/坐标网/轨迹/途经点/卫星/外部信号/主菜单）
# 与外部信号接入（toggleExtSignal/connectExt/applyExtSignal/showExtSignalDialog）
# 与浮层透明度（trackPanelStyle/applyOverlayAlpha/showOverlayAlphaDialog）
# 与途经点面板（toggleViaPanel/refreshViaPanel/viaPanelPos/Size/Visible）
# 从 main_window.cpp 拆出（2026-12-06）：仍在 MainWindow 类里，只是实现分文件。
        src/ui_qt/main_window_search.cpp
        src/ui_qt/main_window_track.cpp
        src/ui_qt/main_window_menus.cpp
        src/ui_qt/main_window_rightcol.cpp
        src/ui_qt/main_window_ext_signal.cpp
        src/ui_qt/main_window_overlay.cpp
        src/ui_qt/main_window_via.cpp
        # download_dialog.cpp 已迁到 src/workbench/（skedaddle_workbench.exe 专用）
        src/ui_qt/skyplot_draw.cpp
        src/ui_qt/satellite_model.cpp
        src/ui_qt/satellite_source.cpp
        src/ui_qt/nmea_parser.cpp
        src/ui_qt/nmea_source.cpp
        src/ui_qt/gps_auto_detector.cpp)
    # 门禁版（控制台子系统）：regress/自检要解析 stdout，终端必须保留 ——
    # 任何 Windows 双击弹终端的问题都不许靠改这个目标解决。
    add_executable(skedaddle ${SK_QT_SOURCES})
    # 用户版（2026-11-13）：GUI 子系统（WIN32 ⇒ -mwindows），双击不弹终端。
    # 与 skedaddle 同源码，仅入口子系统不同；它的 stdout 不可见，
    # 所以 regress.sh 与全部自检一律吃门禁版，发布包（build_release.sh）吃这个。
    if(WIN32)
        # 用户版：双击不弹终端。★ 不用 WIN32 关键字：它会把 Qt6 的
        # EntryPointPrivate（GUI 版 WinMain）拉进来，实测（2026-11-13，
        # MinGW 16 + LTO）其引用的 CRT 数据导入 __imp___argc 无法解析，
        # 链接必败；关 LTO 又会撞上本工程 -fno-fat-lto-objects 的 IR-only
        # 对象。改用手工 -mwindows：子系统换成 windows，Qt 仍走 console 的
        # EntryPointMinimum，WinMain 由 MinGW 运行时的默认桩提供（内部调 main）。
        add_executable(skedaddlegui ${SK_QT_SOURCES})
        target_link_options(skedaddlegui PRIVATE -mwindows)
        set(SK_QT_TARGETS skedaddle skedaddlegui)
    else()
        set(SK_QT_TARGETS skedaddle)
    endif()
    # 应用图标：作为 Qt 资源嵌入二进制（资源路径 :/app_icon.png），由
    # qt_main.cpp 的 QApplication::setWindowIcon 挂到所有窗口/任务栏。
    # Qt5/Qt6 各自提供对应的资源编译宏，这里按 QT 实测选择。
    set(SKEDADDLE_QT_QRC ${CMAKE_CURRENT_SOURCE_DIR}/src/ui_qt/resources.qrc)
    if(QT STREQUAL "Qt6")
        qt_add_resources(SKEDADDLE_QT_RC_GEN ${SKEDADDLE_QT_QRC})
    else()
        qt5_add_resources(SKEDADDLE_QT_RC_GEN ${SKEDADDLE_QT_QRC})
    endif()
    foreach(SK_QT_TGT ${SK_QT_TARGETS})
    target_sources(${SK_QT_TGT} PRIVATE ${SKEDADDLE_QT_RC_GEN})
    # 直接链各子模块库（与 sk_link_tool 同款）：CMake 展开成相对路径
    # libskedaddle_*.a（链接器 cwd=build 可找到），绕开 skedaddle_core 空壳
    # （skedaddle_core 仅含 core_anchor.c，未聚合子模块，且 CMake 会把它
    #  展开成 -lskedaddle_core 而缺 -L build，导致链接失败）。
    target_link_libraries(${SK_QT_TGT} PRIVATE
        skedaddle_pbf skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem skedaddle_units skedaddle_sha256
        skedaddle_map skedaddle_search skedaddle_route skedaddle_render skedaddle_ui skedaddle_settings skedaddle_i18n
        ${ZLIB_LIBRARIES} ${SQLITE3_LIBRARIES} ${PROTOC_LIB} ${SK_LEAF_SYS_LIBS}
        ${QT}::Widgets ${QT}::Network Threads::Threads)
    # skedaddle 直接引用 src/ 下的头（ui/window.h、i18n/i18n.h、utils/* 等），
    # 需要源码根在 include 路径。历史上该路径靠 skedaddle_core 的传递 + 旧 .obj
    # 缓存"恰好能编"，reconfigure 后全量重编才暴露缺失——这里显式补上。
    target_include_directories(${SK_QT_TGT} PRIVATE ${CMAKE_SOURCE_DIR}/src)

    # 真实卫星源：平台定位后端（HAVE_QT_POSITIONING 编译期宏 + 链 Positioning）。
    # 本机 mingw_64 不带 Positioning ⇒ 宏不定义 ⇒ 整段编译降级为模拟星座兜底。
    if(HAVE_QT_POSITIONING)
        target_compile_definitions(${SK_QT_TGT} PRIVATE HAVE_QT_POSITIONING=1)
        target_link_libraries(${SK_QT_TGT} PRIVATE ${SKEDADDLE_POSITIONING_LIB})
    endif()
    # 串口（可选）：本机构建未带 SerialPort ⇒ 宏不定义 ⇒ nmea_source 的串口分支
    # 编译降级为"不支持串口"提示（TCP/UDP 仍可用）。
    if(HAVE_QT_SERIALPORT)
        target_compile_definitions(${SK_QT_TGT} PRIVATE HAVE_QT_SERIALPORT=1)
        target_link_libraries(${SK_QT_TGT} PRIVATE ${SKEDADDLE_SERIALPORT_LIB})
    endif()

    # 语言包：拷贝到构建目录与 exe 同级的 lang/
    # （运行时 i18n 按 exe 目录下的 lang/<code>.xml 加载，文件缺失则回退内置 TR[]）
    add_custom_command(TARGET ${SK_QT_TGT} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${SK_QT_TGT}>/lang"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/lang/en.xml"
                "$<TARGET_FILE_DIR:${SK_QT_TGT}>/lang/en.xml"
        COMMENT "拷贝英文语言包 lang/en.xml")
    endforeach()

    message(STATUS "Qt 前端: 启用 (${QT} ${${QT}Widgets_VERSION})")

    # ---- skedaddle_workbench（地图生产工作台）----
    # 独立 Qt 程序：把"下载 pbf → 转 nmbin → 生成等高线/地形栅格"的生产流水线
    # 从 skedaddle 本体迁出。skedaddle.exe 只负责加载已生产好的产物，不再内嵌
    # 下载对话框。详见 .trae/specs/workbench/spec.md。
    #
    # Task 1 阶段：只链接 Qt::Widgets（最小骨架）；后续 Task 加 download_dialog.cpp
    # 时再按需追加 Network 等模块。
    add_executable(skedaddle_workbench
        src/workbench/workbench_main.cpp
        src/workbench/workbench_window.cpp
        src/workbench/download_dialog.cpp)
    target_include_directories(skedaddle_workbench PRIVATE ${CMAKE_SOURCE_DIR}/src)
    # WorkbenchWindow 用了 Q_OBJECT ⇒ 必须开 AUTOMOC 跑 MOC（skedaddle 本体
    # 故意不用 Q_OBJECT 才不需要；workbench 后续要用信号槽，直接开）。
    set_target_properties(skedaddle_workbench PROPERTIES AUTOMOC ON)
    target_link_libraries(skedaddle_workbench PRIVATE
        ${QT}::Widgets ${QT}::Network Threads::Threads skedaddle_i18n)

    # 卫星天顶图单元自检（独立可执行）：模型数据合理 + 天顶图确实渲染出内容。
    # 不依赖整 App，编译期宏 HAVE_QT_POSITIONING 同样控制卫星源分支。
    add_executable(skedaddle_satellite_selftest
        tools/satellite_selftest.cpp
        src/ui_qt/skyplot_draw.cpp
        src/ui_qt/satellite_model.cpp
        src/ui_qt/satellite_source.cpp)
    target_include_directories(skedaddle_satellite_selftest PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(skedaddle_satellite_selftest PRIVATE
        ${QT}::Widgets Threads::Threads)
    if(HAVE_QT_POSITIONING)
        target_compile_definitions(skedaddle_satellite_selftest PRIVATE HAVE_QT_POSITIONING=1)
        target_link_libraries(skedaddle_satellite_selftest PRIVATE ${SKEDADDLE_POSITIONING_LIB})
    endif()

    # NMEA 解析单元自检（独立可执行，纯 C++，不依赖整 App / Qt）：验证外部信号
    # 接入的解析核心（定位/海拔/速度航向/校验和/星座映射/卫星计数与在用/缺方位回退）。
    # 与 satellite_selftest 同套路，但零 Qt 依赖，可脱离 GUI 环境验证数据链。
    add_executable(skedaddle_nmea_selftest
        tools/nmea_selftest.cpp
        src/ui_qt/nmea_parser.cpp)
    target_include_directories(skedaddle_nmea_selftest PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_compile_features(skedaddle_nmea_selftest PRIVATE cxx_std_17)
else()
    message(STATUS "Qt 前端: 未找到 Qt6/Qt5 Widgets，跳过 skedaddle")
endif()


# 光栅 alpha 混色与 SDL 软渲染器的逐像素等价性（去 SDL 化的门禁）。
# 没有 SDL2 时整组跳过；核心构建不依赖它。
if(SDL2_FOUND)
    add_executable(skedaddle_blend_equiv tools/blend_equiv.c)
    target_include_directories(skedaddle_blend_equiv PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_directories(skedaddle_blend_equiv PRIVATE ${SDL2_LIBRARY_DIRS})
    sk_link_tool(skedaddle_blend_equiv skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)
    target_link_libraries(skedaddle_blend_equiv PRIVATE ${SDL2_LIBRARIES} Threads::Threads)
    target_compile_definitions(skedaddle_blend_equiv PRIVATE SDL_MAIN_HANDLED)

    # 线段裁剪与 SDL_IntersectRectAndLine 的等价性（去 SDL 化的门禁）。
    add_executable(skedaddle_clip_equiv tools/clip_equiv.c)
    target_include_directories(skedaddle_clip_equiv PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_directories(skedaddle_clip_equiv PRIVATE ${SDL2_LIBRARY_DIRS})
    sk_link_tool(skedaddle_clip_equiv skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)
    target_link_libraries(skedaddle_clip_equiv PRIVATE ${SDL2_LIBRARIES} Threads::Threads)
    target_compile_definitions(skedaddle_clip_equiv PRIVATE SDL_MAIN_HANDLED)
else()
    message(STATUS "SDL2 未找到：跳过 skedaddle_blend_equiv / skedaddle_clip_equiv")
endif()

# 架构门禁：核心与 Qt 前端零 SDL 符号（正反双向）。
add_executable(skedaddle_core_no_sdl tools/core_no_sdl.c)
sk_link_tool(skedaddle_core_no_sdl)

# 跨省接边验证（阶段 8 坐标键路由的前提）
add_executable(skedaddle_tile_xcheck tools/tile_xcheck.c)
sk_link_tool(skedaddle_tile_xcheck skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 瓦片下标 查表版 vs 精确版 的逐点等价性验收
add_executable(skedaddle_tile_selftest tools/tile_selftest.c)
sk_link_tool(skedaddle_tile_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 优先队列自验收（--expect-fail 是负向对照）
add_executable(skedaddle_heap_selftest tools/heap_selftest.c)
sk_link_tool(skedaddle_heap_selftest skedaddle_route)

# 路线计算（跨省 A*，坐标键接边）
add_executable(skedaddle_route_cli tools/route_cli.c tools/tool_common.c)
sk_link_tool(skedaddle_route_cli skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 地标距离：一对多 Dijkstra（PLAN.md §48）
add_executable(skedaddle_lmdist_cli tools/lmdist_cli.c tools/tool_common.c)
sk_link_tool(skedaddle_lmdist_cli skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 地标下界表 lm.bin 的构建（网格聚合，PLAN.md §49.6）
add_executable(skedaddle_lmbuild_cli tools/lmbuild_cli.c tools/tool_common.c)
sk_link_tool(skedaddle_lmbuild_cli skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 反向入边索引 rev.bin 的生成与逐元素自验收（--verify）
add_executable(skedaddle_revbuild_cli tools/revbuild_cli.c)
sk_link_tool(skedaddle_revbuild_cli skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 模拟定位 / 偏航 / 剩余 ETA 的无头验收（阶段 9 导航层）
add_executable(skedaddle_navsim_cli tools/navsim_cli.c tools/tool_common.c)
sk_link_tool(skedaddle_navsim_cli skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# via=way 两段转向限制的 A/B 对照验收（阶段 8 补）
add_executable(skedaddle_restr_ab tools/restr_ab.c tools/tool_common.c)
sk_link_tool(skedaddle_restr_ab skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 地名 / POI 搜索的无头验收（阶段 7）
add_executable(skedaddle_search_cli tools/search_cli.c tools/tool_common.c)
sk_link_tool(skedaddle_search_cli skedaddle_search)

# 地名 / POI 库生成器（2026-09-23 补）
add_executable(skedaddle_places_build tools/places_build.c)
sk_link_tool(skedaddle_places_build skedaddle_search)

# 无地图区域检测（GUI 提示条的无头验收）
add_executable(skedaddle_coverage_cli tools/coverage_cli.c tools/tool_common.c)
sk_link_tool(skedaddle_coverage_cli skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 平台抽象层（utils/plat.h）的全接口自验收（正反双向）。
add_executable(skedaddle_plat_selftest tools/plat_selftest.c)
sk_link_tool(skedaddle_plat_selftest)
add_executable(skedaddle_tts_selftest tools/tts_selftest.c)
sk_link_tool(skedaddle_tts_selftest)
# 语音播报策略（抄自 OsmAnd）：分级提前量 / 话术模板 / 播报节奏。
add_executable(skedaddle_voice_selftest tools/voice_selftest.c)
sk_link_tool(skedaddle_voice_selftest skedaddle_route skedaddle_map skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem)
# 语音播报**端到端**自测：走生产路径（navsim → navsim_next_maneuver →
# **ui/voice_wire.c 的 nav_voice_frame** → sk_tts_speak），
# 验证"接线"本身（距离口径、告警基准、播报顺序、冷却、收尾语）——单函数自测抓不到这些。
# ★ 必须链 skedaddle_ui：接线的**唯一实现**在 src/ui/voice_wire.c 里，
#   链接它才能证明"自测跑的就是生产代码"（原先这里只链 route，自测只好复刻一遍接线
#   ⇒ 接线坏掉时判据假绿，负向对照第 8 项就是这么被抓住的）。
add_executable(skedaddle_voice_e2e tools/voice_e2e.c)
sk_link_tool(skedaddle_voice_e2e skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 2026-11-12 L2：单位制 / 出行方式 profile 的确定性自测（各带负向对照注入模式）。
# ★ 链 skedaddle_route 是为了跑**生产包装** fmt_distance / voice_spoken_distance
#   与 cost.c:edge_cost，而不是在自测里复刻一份实现（复刻会让接线坏掉时判据假绿）。
add_executable(skedaddle_units_selftest tools/units_selftest.c)
sk_link_tool(skedaddle_units_selftest skedaddle_route skedaddle_map skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem)

# O1：期望 schema 一致性判据（含界内 offset 错位的负向注入）
add_executable(skedaddle_nmbin_schema_selftest tools/nmbin_schema_selftest.c)
sk_link_tool(skedaddle_nmbin_schema_selftest skedaddle_map)

# .nm 单文件打包器（v3：routing/disp/contour/address 四段 + header CRC +
# nm_index.txt 清单；--places 从全国地名库抽省子库进 address 段 ⇒ 链 sqlite3）
add_executable(skedaddle_nm_pack tools/nm_pack.c)
target_include_directories(skedaddle_nm_pack PRIVATE
    ${ZSTD_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS})
target_link_libraries(skedaddle_nm_pack PRIVATE
    ${ZSTD_LIBRARIES} ${SQLITE3_LIBRARIES})

# O2：内容摘要全链判据（标准向量 + 翻字节/截断/换哈希负向注入）
add_executable(skedaddle_nmbin_verify tools/nmbin_verify.c)
sk_link_tool(skedaddle_nmbin_verify skedaddle_map)

# 图集级旁路产物自愈：地名库 / 地标表 / 块表，故障注入与正常态都靠计数断言。
# 只链 skedaddle_map（autobuild.c 所在库），不加载 mapset，跑得快。
add_executable(skedaddle_autobuild_sidecar_selftest tools/autobuild_sidecar_selftest.c)
sk_link_tool(skedaddle_autobuild_sidecar_selftest skedaddle_map)
add_executable(skedaddle_profile_selftest tools/profile_selftest.c)
sk_link_tool(skedaddle_profile_selftest skedaddle_route skedaddle_map skedaddle_geo skedaddle_strpool skedaddle_plat skedaddle_mem)
# 地址层（结构化拆分 + 逆地理编码）与最近地点历史：同样各带负向注入模式。
add_executable(skedaddle_addr_selftest tools/addr_selftest.c)
sk_link_tool(skedaddle_addr_selftest skedaddle_search)
add_executable(skedaddle_history_selftest tools/history_selftest.c)
sk_link_tool(skedaddle_history_selftest skedaddle_search)
# 旋转视图（车头朝上）坐标链：投影/反投影互逆、四角 bbox、缩放锚点、拖动、
# fit_bbox、车标像素。★ 必须链 render（paint_nav_car 在 navdraw.c）。
add_executable(skedaddle_mapview_selftest tools/mapview_selftest.c)
sk_link_tool(skedaddle_mapview_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)
# 方向性预取 bbox：无方向时与旧对称边距一致；朝北/东/南/西时前方边距
# 必须是反方向的 2 倍（ahead=1.0, behind=0.25, side=0.5）；全球视野不溢出。
add_executable(skedaddle_prefetch_selftest tools/prefetch_selftest.c)
sk_link_tool(skedaddle_prefetch_selftest skedaddle_map)
add_executable(skedaddle_alts_selftest tools/alts_selftest.c tools/tool_common.c)
sk_link_tool(skedaddle_alts_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 车道转向指示（turn:lanes）数据链路验收：mapset 加载 lanes.bin 并能按 (省,边)
# 取出合法车道串。
add_executable(skedaddle_lane_selftest tools/lane_selftest.c)
sk_link_tool(skedaddle_lane_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# PBF 显示层后台异步解码验收：set_view 不阻塞主线程 + 进度回调生效 + 解码完成。
add_executable(skedaddle_dmap_selftest tools/dmap_selftest.c)
sk_link_tool(skedaddle_dmap_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

add_executable(skedaddle_disp_tile_selftest tools/disp_tile_selftest.c)
sk_link_tool(skedaddle_disp_tile_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

add_executable(skedaddle_disp_runtime_selftest tools/disp_runtime_selftest.c)
sk_link_tool(skedaddle_disp_runtime_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

add_executable(skedaddle_gpx_selftest tools/gpx_selftest.c)
sk_link_tool(skedaddle_gpx_selftest skedaddle_map skedaddle_geo skedaddle_plat)

# 坐标系（大地基准）自测：WGS84/CGCS2000/北京54/西安80 的枚举/往返/位移合理性 + 负向对照。
add_executable(skedaddle_datum_selftest tools/datum_selftest.c)
sk_link_tool(skedaddle_datum_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 字体契约验收：内置 Noto 字体集是否真能加载并出字形。
add_executable(skedaddle_font_selftest tools/font_selftest.c)
sk_link_tool(skedaddle_font_selftest skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 设置持久化模块自测：默认值/存读往返/reset/env覆盖/损坏文件健壮性。
add_executable(skedaddle_settings_selftest tools/settings_selftest.c)
sk_link_tool(skedaddle_settings_selftest skedaddle_settings)

# 50/100/200km 细节分级：header-only 策略表的档位/道路/候选数判据 + 负向对照
add_executable(skedaddle_detail_policy_selftest tools/detail_policy_selftest.c)
sk_link_tool(skedaddle_detail_policy_selftest)

# 字体诊断探针：中文变方框（tofu）时定位是"没有字形"还是"有字形但画不出"。
add_executable(skedaddle_font_probe tools/font_probe.c)
sk_link_tool(skedaddle_font_probe skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# 字体链的中文覆盖断言：地图文字（stb_truetype）与 Qt 控件文字共用这条候选链。
add_executable(skedaddle_font_cjk_check tools/font_cjk_check.c)
sk_link_tool(skedaddle_font_cjk_check skedaddle_map skedaddle_route skedaddle_search skedaddle_render skedaddle_ui)

# ---------------------------------------------------------------------------
# Windows(MSYS2)：给所有目标挂编译启动器。
# 必须在所有 target 都定义完之后做（target 属性只能在 target 存在时设置）。
# 用 get_property 拿全部 target 名，逐个设 C/CXX_COMPILER_LAUNCHER。
# ---------------------------------------------------------------------------
if(WIN32 AND SK_COMPILER_LAUNCHER AND EXISTS "${SK_COMPILER_LAUNCHER}")
    get_property(SK_ALL_TARGETS DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(t ${SK_ALL_TARGETS})
        set_target_properties(${t} PROPERTIES
            C_COMPILER_LAUNCHER   "${SK_COMPILER_LAUNCHER}"
            CXX_COMPILER_LAUNCHER "${SK_COMPILER_LAUNCHER}")
    endforeach()
    list(LENGTH SK_ALL_TARGETS SK_NT)
    message(STATUS "编译启动器已挂到全部 ${SK_NT} 个目标")
endif()
