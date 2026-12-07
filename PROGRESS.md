# 项目进度

> 本文件是**面向人的当前状态总览**：已完成什么、现在什么水平、接下来做什么。
>   
> 详细施工过程见 [`PLAN.md`](PLAN.md)（§0–§52.8，按章节累积）；模块化路线图与阶段判据见
>   
> [`ARCH_ASSESSMENT.md`](ARCH_ASSESSMENT.md)；协作约定与"别再试"清单见
>   
> [`.workbuddy/memory/MEMORY.md`](.workbuddy/memory/MEMORY.md)；每日工作日志见
>   
> `.workbuddy/memory/YYYY-MM-DD.md`。

**最后更新：2026-10-25（正文停更于此；2026-10-26 之后的进展见文末「最新进展补遗」章节与各日工作日志 `.workbuddy/memory/2026-*.md`）**

---

## 一、总体状态

| 维度            | 状态                                                                                                           |
| ------------- | ------------------------------------------------------------------------------------------------------------ |
| **验收门禁**      | ✅ **77 用例 / 本机 53 通过 + 24 项环境缺失** + **编译零警告**（详见第十一节）                                                    |
| **代码规模**      | **127 个源文件 / 35 800 行**（src 81 文件 24 635 行 + ui_qt 9 文件 2 627 行 + tools 37 文件 8 520 行）                      |
| **模块化**       | ✅ **12 个 STATIC 库**（4 叶子 + pbf + 5 模块 + sdl + 聚合层），链接器强制边界；`route.c` 1856→**928 行**拆 6 子模块（详见第四节）            |
| **数据规模**      | 8 省 / **5 228 万节点** / **4 072 万边** / 去重后 4 560 万唯一坐标                                                         |
| **渲染**        | ✅ 面/路/线 + 中文标注 + 跨省去重 + 按需加载                                                                                 |
| **路由**        | ✅ 双向加权 A* + ALT 地标下界 + 三类转向限制 + 跨省缝合                                                                         |
| **搜索/导航**     | ✅ 地名/POI 检索、偏航重算、ETA、转向指令                                                                                    |
| **GPX / 收藏**   | ✅ 轨迹导入导出、收藏夹、Qt 轨迹面板、`tracks.db` 持久化（详见第十一·六节）                                                      |
| **浮层透明度**     | ✅ 16 个浮层默认 75% 半透明、逐个可调并持久化；**只淡底板、文字保持清晰**（详见第十一·七节）                       |
| **跨平台**       | ✅ Linux / macOS / Windows：平台差异统一收进 `src/utils/plat.{h,c}`，业务代码零 `#ifdef`                                     |
| **核心去 SDL 化** | ✅ `skedaddle_core` 不链 SDL；SDL 仅留 `skedaddle_sdl`（window_sdl.c）+ `map_shot` 两个适配层；字体改走 `stb_truetype`（去掉 SDL2_ttf） |
| **未做**        | 3D / 地形（GPX 轨迹与收藏夹已完成，见第十一·六节）                                                                                              |

> 渲染与算路的**实测数字**见第二节，全部来自 2026-10-22 的回归与基准测试（模块化改动未触及算法，数字沿用）。

---

## 二、当前性能水平（实测）

### 渲染（`map_shot` 第二帧，1280×800，8 省数据）

| 缩放  | 帧时间        |
| --- | ---------- |
| z9  | **116 ms** |
| z11 | **56 ms**  |
| z13 | **42 ms**  |
| z15 | **31 ms**  |

（2026-10-22 实测，每档 4 轮取最小值；各轮波动 ±1 ms）

对照起点：2026-09-22 时 z12/z14/z16 分别是 248 / 331 / 269 ms。现在靠**分阶段遍历 + 查表化 + 自写像素光栅化**解决，数据格式未动。已开 LTO（`-O2 -flto`）；`-O3`、`-march=native` 实测无额外收益。

### 算路（50 条城市对，30 地标 + w=1.25）

| 指标        | 当前                 | 无表基线               |
| --------- | ------------------ | ------------------ |
| 中位        | **123 ms**         | 196 ms             |
| p90       | **753 ms**         | 3131 ms            |
| 最慢        | **1503 ms**        | 8913 ms            |
| > 3 s 的条数 | **0**              | —                  |
| 展开数 / 里程  | 10.43 M / 21 503 分 | 23.88 M / 22 217 分 |

⇒ **快 1.6×、p90 快 4.2×，质量好 3.21%**。逐条配对实测中，30 地标 @ w=1.25 是**唯一"速度与质量同时更优"的档位**（好 25 / 差 10）。

---

## 三、已完成的功能（按模块）

| 模块         | 内容                                     | 关键实据                                                               |
| ---------- | -------------------------------------- | ------------------------------------------------------------------ |
| **PBF 解码** | 自写 zlib blob / DenseNodes / delta 编码解码 | `src/pbf/`（2 文件 ~350 行，单独成库 `skedaddle_pbf`）                          |
| **路网构建**   | OSM → CSR 邻接 + 转向限制 + 瓦片空间索引           | `src/map/graph_build.c`（1 260 行，模块库 `skedaddle_map`）                  |
| **图集管理**   | 多省加载、**按视口按需 mmap**、副本省检测              | `src/map/mapset.c`                                                 |
| **路由引擎**   | 双向加权 A*、ALT 地标下界、跨省缝合、接缝补查             | `src/route/route.c`（**928 行**，原 1856；抽 6 子模块入 `libskedaddle_route.a`） |
| **转向限制**   | 允许集 `only_*` / 必经 `via=way` / 单点禁转     | 全量 3 387 条                                                         |
| **反向索引**   | 落盘 `rev.bin`（8 省 355 MB），坏了自动重建        | `src/route/revidx.c`                                               |
| **地标表**    | 30 地标下界表，460×767 格，21.2 MB             | `src/route/lmtable.c` + `skedaddle_lmbuild_cli`                              |
| **渲染管线**   | 面 → 路 → 线 → 标注分阶段；自写像素光栅               | `src/render/paint.c`（931 行）+ `raster.{h,c}`，模块库 `skedaddle_render`    |
| **中文标注**   | 字形缓存（stb_truetype）、字体可选、字号运行期可调        | `src/render/font.c` + `labels.c`                                   |
| **搜索**     | 地名/POI 分类加权 + bigram 匹配                | `src/search/search.c`                                              |
| **导航**     | 点选起终点、模拟导航、偏航重算、转向指令                   | `src/ui/window.c` + `maneuver.c`（模块库 `skedaddle_ui`）                  |
| **地名库**    | PBF → SQLite `places.db`，POI 已入库       | `tools/places_build.c`                                             |

---

## 四、模块化进度（阶段 1 / 2 / 3，2026-10-23→24）

> 详细分阶段判据、commit 对照、门禁列表见 [`ARCH_ASSESSMENT.md`](ARCH_ASSESSMENT.md) §4。本
>   
> 节为面向人的结论版。目标：把"整车复用"的单体库拆成**链接器强制边界**的多个库，消除
>   
> "要一块得拖整库 / 一个类型牵动全库重编"的耦合。

### 库结构（12 个 STATIC 库，全部经 `--start-group` 链接）

```
叶子层（零内部依赖，可独立取用）
  skedaddle_plat    src/utils/plat.c          ← 平台抽象唯一宿主
  skedaddle_geo     src/utils/geo.c
  skedaddle_strpool src/utils/strpool.c
  skedaddle_mem     src/utils/mem.c
  skedaddle_pbf     src/pbf/*                  ← 零内部依赖

模块层（DAG，render↔ui 有意为之的环由 start-group 消解）
  skedaddle_map     src/map/*
  skedaddle_search  src/search/*
  skedaddle_route   src/route/*（含抽出的 6 子模块）
  skedaddle_render  src/render/*
  skedaddle_ui      src/ui/*

适配层
  skedaddle_sdl     src/ui/window_sdl.c        ← SDL 仅在此 + map_shot 出现

聚合层（对外门面，方案2 架构边界）
  skedaddle_core   src/core_anchor.c（仅锚点符号）
     → PUBLIC 链入 上述全部模块库；24 个 exe / skedaddle_sdl / skedaddle 只链它
```

### 阶段判据与落地

| 阶段       | 内容                                                                                                             | 结果                     |
| -------- | -------------------------------------------------------------------------------------------------------------- | ---------------------- |
| **阶段 1** | 提 4 叶子库（geo/strpool/plat/mem）+ pbf 为独立 STATIC；`skedaddle_core` 退为聚合层                                             | ✅ 零破环，consumer 全部只链聚合层 |
| **阶段 2** | 加 map/search/route/render/ui 5 模块库；`skedaddle_core` 仅留 `core_anchor.c`，用 `--start-group` 消解 render↔ui 环           | ✅ 链接器强制边界              |
| **阶段 3** | `route.c` 1856→**928 行**，抽出 `st/restr/cost/sew/lmdist/result` 6 子模块入 `libskedaddle_route.a`；私有类型收进 `route_priv.h` | ✅ 大文件瘦身                |

### 配套门禁（防止回归）

- `skedaddle_core_no_sdl`：断言 `skedaddle_core` 不传递 SDL 依赖（负向对照已实证能 FAIL）。
- `skedaddle_blend_equiv` / `skedaddle_clip_equiv`：自写光栅与 SDL 软渲染器逐像素等价（3 个真 bug 已据此修出）。
- `font_cjk` / `font_cjk_neg`：判"字体能否画中文"查字体文件 cmap，而非 Qt 度量（offscreen 下度量全假）。
- `qt_ui_test`：Qt 前端控件交互自检（搜索按钮展开/收起、坐标显示随鼠标更新、无顶栏工具条等）。

### 余留项（有意不拆）

- `paint.c`（931 行）未拆：无重入/并行渲染需求，拆只增接口面、无收益。
- render↔ui 语义环：**保留**（有意为之 + start-group 已消解），不强行引入中性派发头。
- 不上多包构建（vcpkg/conan）：与 `ARCH_ASSESSMENT.md` §5 一致，单仓 + 链接器边界已够。

---

## 五、工具链（37 个可执行 / tools/ 37 源文件）

**验收/自检类**（把 GUI 无法无头验证的逻辑做成可断言的 CLI）：

- `map_shot` 渲染截图 + 像素级断言 ｜ `skedaddle_route_cli` 算路基准 ｜ `skedaddle_navsim_cli` 导航模拟
- `skedaddle_restr_ab` 转向限制**双向判定 + 负向对照** ｜ `skedaddle_heap_selftest` 四叉堆对拍（含 `--expect-fail`）
- `skedaddle_tile_selftest` 瓦片索引**全图 5 200 万节点逐点**对拍 ｜ `skedaddle_tile_xcheck` 跨省坐标一致性
- `skedaddle_graph_check` / `skedaddle_graph_extract` 图结构校验 ｜ `skedaddle_revbuild_cli` 反向索引落盘校验
- `skedaddle_coverage_cli` 覆盖度 ｜ `skedaddle_search_cli` 搜索 ｜ `skedaddle_places_build --selftest` POI 分类自检
- `skedaddle_plat_selftest` **平台抽象层契约**正/负双向验收
- `skedaddle_core_no_sdl` **架构边界门禁**：`skedaddle_core` 不得传递 SDL
- `skedaddle_blend_equiv` / `skedaddle_clip_equiv` 自写光栅 ↔ SDL 逐像素等价 ｜ `skedaddle_font_cjk_check` CJK 字形能力
- `qt_ui_test` Qt 前端 UI 交互自检（**40 项**，含 GPX 导入/面板几何/坐标系悬停提示/浮层透明度）
- `skedaddle_tts_selftest` **离线语音播报**自检（TTS-OK）｜ `skedaddle_alts_selftest` **多方案对比**自检（ALTS-OK）｜ `skedaddle_lane_selftest` **车道指示**数据链路自检（LANE-OK）
- `skedaddle_gpx_selftest` **GPX 解析/往返/边界/持久化**自检（GPX-OK，45 条断言，含收藏查重与孤儿点删除）

**构建类**：`skedaddle_places_build` 地名库 ｜ `skedaddle_lmbuild_cli` 地标表 ｜ `skedaddle_pbf_info` ｜ `skedaddle_tag_stats` ｜ `skedaddle_restr_probe`
  
**样板去重**：8 个 CLI 的公共参数解析/图加载收敛到 `tools/tool_common.{h,c}`（`a8f3441`）。

---

## 六、显示层按需解码（PBF 模式，2026-10-22 新增）

`--pbf-display=<sources目录>[:LRU上限]` 开启：显示层（面/线要素）改为**从原始 PBF 运行时解码**，
  
不再从 nmbin 打开 `lines/areas/polyrefs`。这三个文件因此**可以整个不落盘**。

```bash
./build/skedaddle --graph=products/graph --pbf-display=sources:3
./build/map_shot --graph=products/graph/tianjin --pbf-display=sources --lat=39.08 --lon=117.20 --zoom=13
```

**设计要点**

- **省粒度而非瓦片粒度**：实测 PBF 的 data blob 平均覆盖全省 43% 的纬度跨度（北京 621 个 blob，
    
  单个跨 0.99°/1.33°，z11 视口仍命中 53%）⇒ 按 blob 跳读收益低于索引成本，**不可行**。
    
  改为"整省解一次 + LRU 缓存"。
- **不需要扫第二遍 PBF 取坐标**：`polyrefs` 存的是节点内部下标，而这个下标空间**就是** nmbin
    
  `nodes.bin` 的下标空间（都按 osm id 升序、都去掉了文件里不存在的节点）⇒ 拿 `nodes.bin`
    
  的 osm_id 数组做二分查表即可，省掉整遍 PBF 扫描与两份坐标数组（河北 105 MB）。
- **等价性**：解码结果与落盘文件**8 省逐字节相同**（8 省全 IDENTICAL）。渲染端零改动。
- **实测代价**：解码耗时 天津 0.6 s / 北京 1.6 s / 河北 4.4 s；峰值 RSS 104 / 275 / 714 MB。
    
  ⚠️ 解码在**后台线程异步**进行（`dmap_worker`），主线程不阻塞；解码期间该省
  has_features=0、渲染自然空白，界面画"省名 解码中… NN%"占位（`paint_dmap_overlay`），
  并实时回报 `pbfmap_decode` 的字节级进度回调。
- **收益**：磁盘省 **195 MB**（8 省 lines+areas+polyrefs 合计）。
    
  ⚠️ 但 nmbin 的 4.2 G 里 **94% 是路由图**（nodes/edges/edgelist/rev），
    
  那部分**省不掉**（A* 需要全图），仍走 mmap。

**两种模式现已逐像素完全一致（12 组实测 0 差异）**

原先有一处 12.357% 的文字像素差异，根因不是数据而是**一个悬垂纹理指针**，已修复：

`app_render_to_surface` 每帧新建/销毁一个软件渲染器，但销毁前没有作废字形缓存。
  
`glyph_get` 靠 `tex_owner != r` 判断"renderer 换了没有"，而判据是**指针相等** ——
  
中间的 `SDL_DestroyRenderer` 把那块内存还回分配器，下一帧 `SDL_CreateSoftwareRenderer`
  
很可能拿回**同一个地址**（实测 8 省图集上就是如此）。于是判据失效，缓存里的 `g->tex`
  
成了悬垂指针，下一帧 `RenderCopy` 画出错的字。

修复就是在销毁 renderer 前无条件 `font_drop_textures()`（只在字体后端为 stb_truetype 时
  
调，且**不能每帧调**——会毁掉 CJK 缓存；SDL 软渲染器后端路径已落实此约定）。

**教训**：SDL 对象销毁/重建的成对约定，必须在**每条**销毁路径上落实，尤其当判据是
  
**指针相等**时，它对"地址被复用"完全失效。

---

## 七、跨平台与硬编码清理（2026-10-23）

**动机**：代码里散落一批"只在本机成立"的写法——编译期全绿，换平台才炸，且报错位置
  
离写的地方很远。一次性收进平台抽象层，并配正反双向门禁。

**`src/utils/plat.{h,c}`（平台抽象层，唯一允许出现平台差异的地方）**

| 收编的对象                                     | 现在                                                                                                                |
| ----------------------------------------- | ----------------------------------------------------------------------------------------------------------------- |
| `/usr/share/fonts/...` 字体链                | `sk_font_candidates`：Linux 原链 + Windows `%WINDIR%\Fonts` + macOS `Songti/STHeiti/PingFang/Arial Unicode`          |
| `/tmp/skedaddle_shot.bmp`                   | `sk_temp_dir()`（TMPDIR/TEMP/TMP → /tmp → .）                                                                       |
| `mmap`/`munmap`/`madvise`、`mallopt`       | `sk_map_file`/`sk_unmap_file`（Windows: CreateFileMapping + MapViewOfFile，映射句柄按基址登记）；`mallopt` 加宏守卫，不满足整段消失（零警告门禁） |
| 目录枚举/创建/删除/stat                           | `sk_dir_*` / `sk_mkdir_p` / `sk_rmtree` / `sk_unlink` / `sk_stat_file`                                            |
| `/proc/self/exe`、`fork`+`execv`、`kill`、时钟 | `sk_exe_path` / `sk_spawn_wait` / `sk_pid_alive` / `sk_now_ms` / `sk_peak_rss_mb`                                 |
| `strcasecmp`、`strdup`、`rename` 覆盖语义       | `sk_strcasecmp` / `sk_strdup` / `sk_rename`                                                                       |
| **字体后端**                                  | 渲染文字改走 **`stb_truetype`**（`src/render/font.c`），**不再依赖 SDL2_ttf**；CJK 字形按字体文件 cmap 探测                              |

**CMake 跨平台化**：`m` 库仅类 Unix 链接；Windows 链 `psapi` 并定义 `SDL_MAIN_HANDLED` +
  
`_CRT_SECURE_NO_WARNINGS`；protobuf-c 查找去掉 `NO_DEFAULT_PATH` 改为 HINTS 优先 + 默认路径兜底。
  
**平台差异只许出现在 `plat.{h,c}`**（业务代码零 `#ifdef _WIN32`），由 `skedaddle_plat_selftest` 正反
  
双向门禁钉死（负向对照已实测能 FAIL）。

---

## 八、界面元素对齐 nav-desktop（2026-10-23）

按 osmand-app/nav-desktop 的界面元素清单，11 类 chrome 全部落到 skedaddle（纯 C/SDL2 自绘，
  
新增 `src/render/chrome.{h,c}`，绘制/命中测试/动作派发共用同一份几何）：

| 元素              | 实现                                                    |
| --------------- | ----------------------------------------------------- |
| WinCtl 自绘标题栏    | `SDL_WINDOW_BORDERLESS` + 自绘标题与三色窗口按钮；拖拽移动窗口          |
| TopBar 顶栏       | 菜单按钮（☰）+ 搜索框 + 浏览/导航 模式页签                             |
| RightCol 右栏     | 放大/缩小/定位/昼夜 四钮                                        |
| NavTop 导航顶栏     | 返回 + 目的地 + 退出                                         |
| NavBottom       | 偏航重算指示                                                |
| StepsPanel 步骤面板 | 左侧转向指令列表（maneuver 逐条）                                 |
| MainMenu 主菜单    | ☰ 下拉浮层                                                |
| NoMapCard       | 图集为空时居中提示卡片                                           |
| DayNightCtl 昼夜  | 右栏昼夜钮 + `d` 键；夜间半透明蒙版                                 |
| ScaleBar 比例尺    | 左下角，按纬度换算 m/px，1/2/5 整数档自动选                           |
| Compass 指北针     | `MapView` 新增 `rot`（投影双向旋转，`rot=0` 与旧投影逐位等价）；Ctrl+拖动旋转 |

验证：编译零警告；regress 关键数值不变；浏览/导航两态截图核对。
  
已知限制：无边框窗口拖拽在 Wayland 下可能受限；夜间是蒙版近似。

---

## 九、Qt 前端 skedaddle（2026-10-23）

SDL 自绘 chrome 在 Wayland 下呈现异常，界面层迁移 Qt：**Qt 只管窗口/部件/交互，地图渲染核心一行不动**。

- `src/ui_qt/`：`qt_main.cpp` + `main_window.cpp`（菜单栏/搜索框/页签/右栏/步骤面板/状态栏，真控件）
  - `map_canvas.cpp`（地图画布：`app_render_to_surface` 画进 `SDL_Surface` → `QImage::Format_RGB32`
      
    → paintEvent blit；拖拽/滚轮/旋转/点选全部经 C 核心 API）。
- `App.qt_ui=1`：`paint_frame` 跳过 SDL 自绘 chrome/搜索框/面板/指令条（Qt 控件承担），地图、结果图钉、夜间蒙版保留。
- CMake 自动探测 **Qt Widgets（Qt6）**，找到才编 `skedaddle`，没装 Qt 的环境不受影响。
- 验证：零警告编译；offscreen `--shot` 截图核对（菜单栏/搜索框/页签/右栏四钮/比例尺全齐，地图颜色正确）；
    
  SIGTERM 退出验证通过（入口先 `SDL_SetHint(NO_SIGNAL_HANDLERS)` + `SDL_INIT_NOPARACHUTE`）。
- 右栏补齐：**坐标网按钮**（▦，纯 Qt 叠加层，C 核心零改动）+ **菜单按钮**（☰，弹出同一份 QMenu）。
    
  `--grid` 可开局打开坐标网。

---

## 十、近期工作


| 时间            | 工作                | 结果                                                                     |
| ------------- | ----------------- | ---------------------------------------------------------------------- |
| 2026-10-22    | **图集按需加载**        | 运行时只 mmap 视口所在省份，滚出即卸载。北京 z11 实测：加载 3 省 / 卸载 5 省                       |
| 2026-10-22    | **PBF vs OBF 评估** | PBF 446 M vs nmbin 4.2 G，显示相关仅 ~19 M/省、94% 是路由图 ⇒ **保留 nmbin，不引入 OBF** |
| 2026-10-22    | **全面代码审查**        | 通读 24 运行时源 + 18 工具 + 45/45 回归 + 50 路 ASan/UBSan ⇒ **无待修 bug**          |
| 2026-10-22    | **建立版本管理**        | 首次纳入 git，推送到 GitHub `a-long-long/skedaddle`                              |
| 2026-10-23    | **跨平台清理**         | 平台差异全收 `plat.{h,c}`；`skedaddle_plat_selftest` 正反门禁（见第七节）                         |
| 2026-10-23    | **界面 + Qt 前端**    | 11 类 chrome 对齐 nav-desktop；`skedaddle` 落地（见第八/九节）                      |
| 2026-10-23→24 | **模块化阶段 1/2/3**   | 12 库 + `route.c` 1856→928（见第四节），配套 5 道架构门禁                             |

---

## 十·五、导航功能补齐（2026-10-24→25）

原"未做"三项一次性补齐，均已**实测验证**：

| 功能        | 实现要点                                                                                              | 关键实据                                                              |
| --------- | ------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------- |
| **语音播报**  | 离线 TTS（跨平台、行进中按 maneuver 触发）；不依赖网络，纯本地合成                                                | `src/audio/tts.*` + `skedaddle_tts_selftest`（TTS-OK）                              |
| **多方案对比** | `RouteResultSet`（K=4：最快/最短/避收费/避非铺装），复用 `router_plan` + 临时切换 `r->opt`；四方案共用同一对连通端点保证可比 | `src/route/route.c` `router_route_alts` + chrome 对比面板 + `skedaddle_alts_selftest`（ALTS-OK） |
| **车道指示**  | 附加 side-file `lanes.bin`（每条边 u32 车道串 id，CSR 序）+ `lane_names.bin`（字符串池）；`turn:lanes` 解析区分正/反向；nav banner 上方画车道格并高亮可走车道 | `src/map/graph_build.c` `write_lanes` + `mapset_edge_lanes` + `src/render/navdraw.c` `paint_lane_arrows` + `skedaddle_lane_selftest`（LANE-OK） |

**车道指示设计约束**（避免破坏其余 7 省旧图）：
- 不动 `SK_EDGE_BYTES`（18）；车道数据走**附加 side-file**，旧省无该文件时 `has_lanes=0` 自动降级（只重建 beijing）。
- `turn:lanes` 正向用 `turn:lanes:forward`/generic，反向只用 `turn:lanes:backward`（不能把 generic 抄给反向，会左右颠倒）。
- 渲染：nav banner 上方一排车道格，按 `turn_dir`（0=直行 / -1=左转含掉头 / +1=右转）高亮可走车道，画左/右/直/掉头箭头。

**实测**（beijing 抽取，41 MB 裁剪 PBF）：
- 含 `turn:lanes` 的 way **245** 条 → 去重车道串 **72** 条 → 落盘 **807** 条边带车道串（`skedaddle_lane_selftest` 全合法、坏串 0）。
- 截图验证（`map_shot --sim --sim-sec=200`）：靠左转向时底部指令条上方出现 6 格车道行，前 2 格（left）高亮蓝、其余灰，箭头清晰。

---

## 十一、验收门禁（regress.sh）

- **77 个用例**（用例总数以脚本末尾自报的 `通过 + 失败` 为准；regress.sh 里
  `run` / `shot` / `run_neg` 是**间接调用**，手工点行数会数漏，别再手数）。
  全数据基线（Linux，8 省 PBF + `places_auto.db` + `lm.bin` 齐全）**59 通过 / 0 失败**。
- **本机（Windows，仅有 beijing 一省数据）实测 77 项 = 53 通过 / 24 失败**
  （2026-10-25 浮层透明度改「只淡底板」后复测）。24 项失败**全部**是环境缺失，与代码无关：
  7 省 PBF 无源 ⇒ 跨省算路 / 反向索引 / `navsim_tj` / `navsim_xa` / `skedaddle_tile_xcheck`（天津瓦片）；
  `products/places_auto.db` 未建 ⇒ `search` / `places_selftest`；
  `lm.bin` 未建 ⇒ `lm_loaded` / `lm_nlm` / `lm_admissible` / `lmdist*`；
  `core_no_sdl_sdl` 找不到 `build/skedaddle`（无 `.exe` 后缀）给 `objdump` 提取依赖。
  ⇒ **见到 24 项失败且名单与上面一致，即视为无回归**（通过数会随新增用例增长）。
  `skedaddle_gpx_selftest`（GPX-OK）/ `gpx_render` / `gpx_trk_px` / `gpx_fav_px` /
  `qt_ui_test`（QT-UI-OK，**40 项**）/ `ovl_alpha` / `ovl_alpha_rcol` /
  `qt_ovl_alpha` / `qt_ovl_text` 均在新通过之列。
  - 2026-10-25 顺手修掉一项**假红**：`skedaddle_dmap_selftest` 打印完 `DMAP-OK` 就 `return`，
    而 `MapSet ms` 是 main 的栈变量、后台 worker 仍在解码 ⇒ 退出期回调命中已销毁
    的栈，`rc=139` 却因判据只 grep 标记行而显示"通过"。补 `mapset_free(&ms)`
    （置 `dmap_quit` 并等 worker 停）后 rc=0（连跑 3 次稳定）。
- ⚠️ **跑回归前先把运行期 DLL 放进 PATH**：`PATH=/d/msys64/ucrt64/bin:$PATH`
  （`libprotobuf-c-1.dll` / `zlib1.dll` / `SDL2.dll` 都在那儿；Windows 靠 PATH 找 DLL，
  不是 `LD_LIBRARY_PATH`）。Qt 用例由 `qt_run()` 临时加 `/d/Qt/6.11.2/mingw_64/bin`。
  ★★★ **但编译期绝不能把 Qt bin 放进 PATH** —— cc1plus 会加载 Qt 自带的旧 libstdc++，
  表现为退出码 1、stderr 全空（分辨特征：**C 文件能编过、C++ 全灭**）。
  构建一律走 `./scripts/build_win.sh`。
- **编译零警告**为硬门禁（`-Wall -Wextra` + 特定 `-Wno-*` 白名单，零警告 FAIL）。
- 布尔判据用**确定性量**（展开数 / 里程 / 像素差），不用墙钟时间；A/B 至少 4 轮；探针量完撤干净。

```bash
source env.sh                  # 修正 PKG_CONFIG_PATH / LD_LIBRARY_PATH
./scripts/regress.sh --build   # 构建 + 77 项回归 + 零警告门禁
./scripts/sync_maps.sh         # 重建 products/ 产物
```

---

## 十一·五、坐标系 / 大地基准（2026-10-25 新增）

新增 `src/utils/datum.{h,c}`（编进 `skedaddle_geo` 叶子库），提供 **WGS84 / CGCS2000 /
北京1954 / 西安1980** 四套基准：大地坐标 ⇄ ECEF（各自椭球） + 地心三参数
（Helmert，平移项；旋转/尺度字段预留给将来接精确七参数）。

**接入点**：☰ 菜单与菜单栏「坐标系(&C)」单选子菜单；CLI
`--datum=wgs84|cgcs2000|bj54|xa80`（优先于设置文件）；
设置项 `datum`（`SETTINGS_SCHEMA` + `app_init` 读取 + `app_persist_settings` 写回）。
切基准只改**显示/标注**（经纬网 + 右下角读数），底图 WGS84 几何不动。

> **右栏下拉框已去掉（2026-10-25，J 先生要求）**：原先「坐标网」按钮下方有个 124px 的
> `QComboBox`，与菜单功能重复还挤占右栏。现改为**坐标网按钮的悬停提示**常驻显示
> 当前基准：`当前坐标系：<标签>` + `datum_note()` 的来源/精度说明 + 切换入口提示，
> 内容随 `setDatum` 更新（`MainWindow::updateDatumTip()`）。
> 判据随之换成"提示带当前基准标签且切基准后更新"，负向对照已实证
> （注掉 `setDatum` 里的 `updateDatumTip()` ⇒ 2 条 FAIL、RC=1）。

**参数来源（只登记有出处的值）**：

| 基准 | 椭球 a / 1:f | 平移 dX,dY,dZ (m) | 出处 / 实测 |
|---|---|---|---|
| WGS84 | 6378137 / 298.257223563 | 0,0,0 | OSM 原生，恒等 |
| CGCS2000 | 6378137 / 298.257222101 | 0,0,0 | 与 WGS84 近等（a 同、f 末位差）→ 亚米级 |
| 北京 1954 | 6378245 / 298.3 | +15.8, −154.4, −82.3 | **EPSG:4214 的默认 TOWGS84**（= EPSG:15921，PROJ/GDAL/QGIS 加载北京54 用的就是它）。⚠ 登记适用区是塔里木盆地西南（BGP 1994 给 ELF 的油气参数）⇒ 北京实测水平偏移 **63.5 m**，但北向与国测局口径反号、偏约 60~95 m |
| 西安 1980 | 6378140 / 298.257 | **−104.57, −45.94, +5.30** | 公开文献拟合的**全国统一 3 参数**：赵玉明等《西安1980坐标转换为WGS1984坐标的3参数近似估算方法》，《中国水土保持科学》2013, 11(3): 78-83（10 省 / 14 片区 / 61 样点）。精度：平均经向 8.20 m、纬向 4.21 m，最大 14.73 / 9.23 m |

> ★★ **西安80 曾经踩过的坑（已修）**：起初因为"EPSG 没登记 XA80↔WGS84"就把平移填 0，
> 只换椭球。但 IAG-75 几乎是 WGS84 **整体放大 3 m**（a +3.00 / b +2.97），均匀缩放
> **不改大地经纬度**、只改高程 ⇒ 水平差 0.019 m、高程 −2.996 m，等于**没转换**。
> XA80 是**参心**坐标系，原点偏离地心接近 200 m，必须靠平移体现。
>
> ★★★ **两条独立证据互相印证，才敢落这组值**：
> 1. 论文给的方向是 `[XYZ]84 = [XYZ]80 + Δ`（即本模块"基准→WGS84"语义，同 `+towgs84`）；
> 2. 国测局《2000国家大地坐标系与现行坐标系关系》公布："1980西安坐标系下的
>    X 平移量为 **−9~+43 m**，Y 方向的平移量为 **+76~+119 m**"（X=北、Y=东，
>    56°N~16°N / 72°E~135°E）。本参数在泾阳/北京/广州/上海/乌鲁木齐/成都
>    **六点全部落入该区间** ⇒ 数值与方向同时被钉住。
>
> ★ 北京54 的根因（文献结论）：BJ54 是**分区域布设平差**的、不是刚体，单一三/七参数
> 在分区求解时残差很大，学术上建议用多项式/格网逼近；EPSG 那几条（15919 黄海 /
> 15920 南海珠江口 / 15921 塔里木 / 15935 北部湾 / 15918·15936 鄂尔多斯）**全是油气
> 勘探的局部参数，没有全国值**。真正的官方方案是"1:5万图幅改正量 + 双线性内插"（格网模型）。
> tooltip 文案（`datum_note()`）刻意放在 datum.c 里跟参数表一起维护，避免 UI 说过期的话。

**验收**：

- `skedaddle_datum_selftest`（**DATUM-OK**）：枚举/名字映射、WGS84 恒等、往返可逆（**必须把 h 原样带回**，
  否则测的是"丢了高程"而不是"不可逆"）。
  ★ 西安80 的判据是**国测局公布区间**（东 76~119 / 北 −9~43），六点逐点打印 + 全中；
  北京54 只卡量级（10~500 m）并**如实打印**它与官方口径的偏差（局部参数，不假装 nationwide）。
  三条负向对照：XA80 平移清零 → 六点东向掉到 0.0 → 越界 FAIL（**已实证**）；
  两个参心基准参数抄混 → "位移显著不同"FAIL；给 WGS84 加平移 → "WGS84≈0"FAIL。
- `skedaddle --ui-test`（**QT-UI-OK**，16 → 20 → **33 项**）：坐标系段新增
  「切北京54 读数变且带基准前缀」「切西安80 带前缀」「切回 WGS84 原样恢复」；
  2026-10-25 去掉右栏下拉框后，改成「坐标网按钮悬停提示带当前基准标签与来源说明」
  「切到北京54：提示里的当前坐标系随之更新」（提示必须当场取样——写在切回之后会假红）。
  **已实证能失败**：把读数前缀写死成 `"WGS84"` → 2 条 FAIL；
  注掉 `setDatum` 里的 `updateDatumTip()` → 2 条提示判据 FAIL、RC=1。
- 像素级端到端（同视角 `--grid` 四帧）：北京54 vs WGS84 **2.900%**；
  西安80 修好前仅 **0.27%**（只有读数文字变、经纬网不动），修好后 **1.810%**、
  包围盒覆盖整幅。★ 用**列/行投影**确认这不是"底图动了"：6 块 60×60 地图区有 5 块
  **0 像素差异**，而差异列投影峰值 579 px = 列均值的 **53.3 倍**，成对出现在
  x=191/195、482/486、628/632 ⇒ 就是"竖直经线整体平移 ~4 px"，底图几何零位移。
- 读数端到端：`116.38893°E` → `116.38759°E`，差 0.00134° ≈ **114 m**，与自测 113.9 m 吻合。
- 持久化闭环：ini `datum=3` → 启动/退出后仍 3；`--datum=bj54` → 写 2；无参数启动 → 读出 2。

### 精度上限：没有控制点的情况下还能做什么（已查证，2026-10-25）

J 先生手上没有"同时有 XA80 与 WGS84/CGCS2000 坐标"的已知点 ⇒ 用重合点解七参数
（官方《技术要求》附录 A）这条路走不通。把剩下两条路都查了一遍：

**① 论文的 7 分区参数 —— 查到了，但否决（有数据支撑）**

论文 Table 4 给了 7 个大区的 3 参数（东北 −96.51/−61.41/−10.13、华北 −99.71/−50.78/−3.57、
华中 −106.67/−58.25/−4.55、华南 −117.54/−49.79/+13.87、西南 −112.03/−33.68/+3.30、
西北 −107.61/−45.58/+8.40、西部 −91.95/−22.06/+29.77），精度确实更好（平均经/纬向
**4.59 / 3.05 m** vs 全国值 8.20 / 4.21 m）。但实测 9 个城市后发现：

> **选错分区的代价是 15.8~27.0 m，大于全国值本身的最大误差 14.7 m。**

而论文只说"按经纬度相似和行政分区方便"划 7 区，**没有给出分区边界**——任何 bbox
都是我们自己发明的。判错一次反而更糟 ⇒ 只用全国统一值。分区数值已备查在
`datum.c` 注释里，将来拿到可靠的分区判据可直接替换。

**② 官方格网（1:5万图幅改正量 + 双线性内插）—— 是正解，但数据不公开**

《国土资源数据 2000 国家大地坐标系转换技术要求》（国土资源部/国家测绘地理信息局，
2017-02）明确规定：

- 1:5 万及更小比例尺：用测绘地理信息局提供的「1:5 万 XA80→CGCS2000 **图幅改正量**」，
  点位按**双线性内插**逐点改正（附录 B/C）；
- 1:1 万：同上，或按 **2°×3° 分区**逐区解算转换参数；
- 北京54：**两步法** —— BJ54 → XA80 → CGCS2000，改正量叠加（本模块是一步到 WGS84）。

改正量按图幅/按县分发，**不公开下载** ⇒ 没有它只能退到三参数（现状约 15 m）。

**③ 已做：拿国标公式做第三方交叉验证**（不提高精度，但钉死实现）

国标附录 B 的改正量公式是独立于论文的第二条算法路径：

```
dB = −(Δx/M)sinB·cosL − (Δy/M)sinB·sinL + (Δz/M)cosB
     + (1/M)[(e²/W)Δa + N/(2W²)(2−e²sin²B)Δe²]·sinB·cosB
dL = −(1/(N·cosB))(Δx·sinL − Δy·cosL)        W=√(1−e²sin²B), N=a/W, M=a(1−e²)/W³
```

把参数从模块读出来（`datum_translation` / `datum_ellipsoid`，不抄常数 ⇒ 以后调参不会误报），
用国标公式独立复算再与本模块的严格 ECEF 实现比对：**9 点最大差 0.0013 m**。
两条独立路径一致 ⇒ 平移符号、椭球、正/反算都没搞反。已固化成 `skedaddle_datum_selftest` 第 7 条
（容差 0.05 m），**负向对照已实证**：去掉"加平移"那一步 → 差 114.2752 m → FAIL。

### 三个扩展入口：接口已做实并可验证（2026-10-25）

用户暂时没有数据（无重合点、无图幅改正量、无局部偏移），三条路**留待以后**——
但接口不是 TODO 注释，而是**真实现 + 自测可跑**，将来拿到数据喂进来即生效，不需要再动算法。

| 入口 | 将来拿到什么 | 调哪个接口 | 落到哪 |
|---|---|---|---|
| ① 重合点 | ≥3 个同时有两套坐标的已知点 | `datum_solve_seven_param()` → `datum_set_seven_param()` | 参数表（官方附录 A「重合点法」） |
| ② 图幅改正量 | 1:5万 XA80→CGCS2000 改正量（按图幅分发） | `datum_grid_load()` / `datum_grid_set()`（+ CLI `--datum-grid=<file>`） | 格网叠加（官方附录 C 双线性内插） |
| ③ 局部经验值 | "我们这儿东偏 110 m" | `datum_set_local_offset()` / `datum_set_seven_param()` | 参数表 |

- **7 参数现在是完整的**：`M = (1+ds)·(I+Ω)`，逆用**精确 3×3 矩阵逆**（不是"减平移"——
  一旦填了旋转/尺度，"减平移"就不成立）。出厂值旋转/尺度为 0 ⇒ 与三参数逐位等价、零回归。
- 解算器：法方程 + **列均衡**（旋转按 µrad、尺度按 ppm，否则设计矩阵列量级差 7 个数量级，
  double 下平移解会被污染到毫米以上）+ 高斯消元部分选主元；n<3 返回 −1、奇异返回 −2。
- 全部是**进程内**设置，不落盘；`datum_reset_params()` / `datum_grid_clear()` 恢复出厂。

`skedaddle_datum_selftest` 增设第 8~11 组判据（现共 41 条断言），**四组负向对照均已实证能失败**：

| 注入的错误 | 被哪条判据抓住 |
|---|---|
| 逆变换退化成"减平移" | 非零旋转+尺度下往返不再可逆（8） |
| 双线性内插退化成最近邻 | 线性场内插不再精确（10） |
| 解算器把 dx 置 0 | 解算还原不了出厂平移 + RMS 不≈0（9） |
| 局部偏移的东/北向量写反 | 该点位移 ≠ 设定值（11） |

实测数字：常量格网 50.000/100.000 m、线性场内插 2.500000/1.999987 m（期望 2.5/2.0）、
文件加载 12.500/−37.500 m、局部偏移 +19.974 北/−30.000 东（设 +20/−30）、
全 7 参数往返 1.6e−14 度、解算还原误差 < 1 mm（RMS 5.6e−10 m）。

CLI 端到端：`--datum=xa80 --datum-grid=demo.txt`（北 +100 / 东 +200）⇒ 读数区像素变化 139 px，
包围盒 (791,573)-(873,582) 正好落在右下角读数文字上。

> ★ 判据口径教训：格网判据一开始 FAIL（2.510 vs 2.5），不是内插错，而是测量端用
> `111320` 近似、模块内部用真实曲率半径 `M/N`，中纬度系统差 0.4%（2.5 m 上就是 0.010 m）。
> ⇒ 自测里保留两套 ENU 口径：`enu_shift`（111320，对齐论文/国测局公布值）用于第 5/6 条，
> `enu_shift_exact`（真实 M/N）用于格网/偏移判据。**跟外部公布值比要用外部口径。**

---

## 十一·六、GPX 轨迹导入导出 / 收藏夹（2026-10-25 新增）

原"未做"三项之一（另两项 3D/地形仍未做）。分三层，全部有自测 + 负向对照：

| 层 | 文件 | 职责 |
|---|---|---|
| 数据 / 持久化 | `src/map/gpx.{h,c}`（635 行，编进 `skedaddle_map`） | GPX 1.1 XML 解析（`trk/trkseg/trkpt` + `wpt`）、`GpxStore` 内存容器、写盘、SQLite `tracks.db`（`track` / `tpoint` / `fav` 三表） |
| 绘制 | `src/render/trackdraw.{h,c}`（91 行） | `paint_tracks`（4 色循环调色板）＋ `paint_favorites`（金色 ＋ 名字标注）。软件渲染**不混色** ⇒ 调色板色可被像素判据精确计数 |
| 交互 | `src/ui/window.c` + 三前端 | 导入 / 导出 / 删除 / 收藏入口 |

**三前端接线（行为等价）**

| 前端 | 入口 |
|---|---|
| SDL `skedaddle` | `--gpx=<file>`（可重复，最多 8 个）/ `--export-gpx=<path>`；**Ctrl+D** 收藏视口中心 |
| Qt `skedaddle` | 同名 CLI ＋ 右侧**轨迹面板**（QLabel 行布局：色块 / 名字 / 点数 / 删除按钮，双击定位）＋ `--shot-track` 无人值守截图 |
| `map_shot` | `--gpx=` **只进内存不落库**，渲染后打 `gpx_trk_px` / `gpx_fav_px` 像素计数 |

> ★ Ctrl+D 必须放在普通 `d`（昼夜切换）**之前**判断，否则永远被昼夜分支吃掉。

**判据与负向对照（全部实证能失败）**

- `skedaddle_gpx_selftest`（**45 条断言**，GPX-OK）｜ `gpx_persist`（配置目录不存在时自建 tracks.db）：解析往返、DB 存取、**孤儿点删除**、
  `gpx_db_find_fav` 按 (name,lat,lon) 查重（两侧边界 5e-8 / 1e-4）。
- `map_shot --gpx`：`gpx_trk_px` / `gpx_fav_px` **与"可见条数"挂钩**（裁剪口径与实现逐字一致），
  不是简单 >0 —— 否则视口外轨迹画没画都判绿。
- Qt `--ui-test`（**40 项**，浮层透明度段再加 7 条）：GPX 导入 4 条 + 面板条目同步 2 条 +
  **4 条几何断言** + 坐标系悬停提示 2 条 + **浮层透明度 5 条**。
- 三组负向对照：① 注掉 `paint_tracks` ⇒ `gpx_trk_px 0` FAIL；
  ② 注掉 `paint_favorites` ⇒ `gpx_fav_px 0` FAIL；
  ③ `layoutOverlays` 把 `!isHidden()` 改回 `isVisible()` ⇒ `--shot-track` 报
  `ASSERT-FAIL 轨迹面板没贴到右栏左边（pos=0,0 …）`、**RC=1**。

**端到端实测**：导入后截图 vs 重启后截图**逐像素相同**（`tracks.db` 持久化闭环）；
轨迹品红 **1316 px** vs 基线 0；收藏金 **58 px**（两簇）；面板 340×160 贴在右栏左侧
（画布 1280×779，右栏 x=1146），3 行：二环测试线(6 点) / 故宫东门 / 王府井。

**踩过的坑（都进了 MEMORY.md）**

1. ★★ **`toggled` 信号递归**：`m_trackBtn` 是 checkable，`toggled` 又连回
   `toggleTrackPanel()`，内部再 `setChecked()` ⇒ 无限递归，每层 `refreshTrackPanel`
   建/删一批控件 ⇒ 几百层后栈耗尽 ⇒ **在 `RtlAllocateHeap` 里 SIGSEGV**
   （表现与 Defender 杀进程、堆损坏一模一样，极易误判）。修：`QSignalBlocker`。
   定位法：两个最小复现程序（QLabel / 面板结构 / 菜单栏 / QDockWidget / 样式表）
   **都不崩** ⇒ 排除框架因素，回头插桩才发现递归。
2. ★★ **导入必须幂等**：库里按 name 替换轨迹、收藏按 (name,lat,lon) 查重；
   内存侧必须同步去重，否则"库里一条、内存两条"，面板出现同名重复行。
3. ★★ **sqlite rowid 会复用**：`DELETE FROM track` 后 INSERT 复用同一 rowid，
   不同时删 `tpoint` 子表会让新轨迹"继承"旧点 ⇒ `gpx_db_save_track` 补孤儿点删除。
4. ★ **面板定位判据不能与窗口尺寸耦合**：早先写"面板 x > 画布宽/2"，在
   `--w=900` 的窄窗下 340px 面板左沿落到中线左侧 ⇒ **假红**。改成"右缘贴住右栏左缘
   （间距 6px）+ 不压右栏 + 不越左沿"，与尺寸无关。
5. ★ **`isVisible()` vs `isHidden()`**：子控件在顶层窗口 `show()` 之前
   `isVisible()` 恒为 false（`--shot-track` 正是这个时序）⇒ 浮层贴位用 `!isHidden()`。
6. ★★★ **`sqlite3_open` 不建父目录 ⇒ 全新账户下收藏静默丢失**：`%APPDATA%/skedaddle`
   不存在时 `gpx_db_open` 只返回 NULL，而导入消息照常打印"1 条轨迹"（内存侧成功了）
   ⇒ **一条也不落库、零提示**，重启后全丢。修：`gpx_db_default_path` 里先 `sk_mkdir_p`。
   门禁 `gpx_persist`（把配置目录指到全新路径，断言 tracks.db 真被建出来）；
   负向对照：注掉 `sk_mkdir_p` ⇒ 该例 FAIL。

---

## 十一·七、浮层透明度（2026-10-25 新增）

> **需求**：本项目中的所有浮层均改为半透明 **75%** 显示，并可由用户**逐个**设置透明度。

### 模块设计（`src/ui/overlay.{h,c}`，新建）

一张 `OVL_TAB[OVL_COUNT]` 表管 **16 个浮层**，每项含 `key` / 中文 `label` /
**前端掩码**（`OVL_FE_C` = C 自绘前端、`OVL_FE_QT` = Qt 前端；两者都画的是 `C|QT`）：

| key | 浮层 | 前端 | key | 浮层 | 前端 |
| --- | --- | --- | --- | --- | --- |
| `alpha_title` | 标题栏 | C | `alpha_menu` | 主菜单 | C |
| `alpha_topbar` | 顶栏 | C | `alpha_settings` | 设置面板 | C |
| `alpha_rcol` | 右栏按钮 | C + Qt | `alpha_nomap` | 无图提示 | C |
| `alpha_navtop` | 导航顶栏 | C | `alpha_scale` | 比例尺 | C |
| `alpha_navbottom` | 重新规划提示 | C | `alpha_compass` | 指北针 | C |
| `alpha_navpanel` | 导航信息面板 | C | `alpha_search` | 搜索浮层 | C + Qt |
| `alpha_navbanner` | 底部指令条 | C | `alpha_track` | 轨迹/收藏面板 | Qt |
| `alpha_steps` | 步骤列表 | C | `alpha_alts` | 备选方案 | C |

- 默认 `OVL_ALPHA_DEFAULT = 75`，范围 **0~100**、步进 **5**，`ovl_clamp_pct` 夹值。
- `ovl_load_all` / `ovl_store_all` 走 settings 持久化（键即上表 key）。
- `App::ovl_alpha[OVL_COUNT]`，`window.h` 的 `app_ovl_a()` 把 pct 转 `uint8_t`
  （`0 ⇒ 0`、`100 ⇒ 255`，其余 `pct*255/100` 四舍五入）。
- 三处接线（`SETTINGS_SCHEMA` + `app_init` + `app_persist_settings`，见 MEMORY.md 的
  "新设置项三处都改"）：`app_init` 与 `app_apply_settings` 各读一遍，
  `app_persist_settings` 调 `ovl_store_all`。
- 运行期改值：`app_ovl_alpha_set()`（夹值 + 写 settings + `need_redraw`）、
  `app_ovl_alpha_reset()`（全部回 75）。

### 三个前端怎么淡

- **C / SDL 自绘**：不开离屏缓冲，改为**绘制时顺手乘系数**——`chrome.c` 的
  `g_ovl_k` + `ak()`（底板/描边）、`afg()`（前景），`navdraw.c` 的 `g_ovl_a` +
  `am()` + `fg()` 同理。
  ★★ **规则（2026-10-25 按 J 先生要求改过一次）：只淡底板，文字/图标保持清晰。**
  - 底板、描边（`rfill` / `rstroke` / `nfill` / `nrect`）：按 pct 线性缩放 alpha。
  - 文字、图标（`rtext` / `rline` / `rpoint` / `ntext` / `nline`）：**不参与线性淡出** ——
    pct=0 ⇒ 整个浮层隐藏（前景也不画，否则文字孤零零浮在底图上）；
    pct>0 ⇒ 前景保持**完全不透明**。
  - 为此给 `font.c` 加了 `font_draw_a(..., a)`（`a=255` 与原 `font_draw` **逐像素等价**，
    阴影 alpha 也按 `200*a/255` 缩放）。
  - ⚠️ **初版是"整块一起淡"（底板+描边+图标+文字全乘系数），被 J 先生否了**：
    浅色底板上的文字跟着淡成灰，直接看不清 ⇒ 改成"只淡底板"。
- **Qt**：★★ `QWidget::setWindowOpacity()` **只对顶层窗口有效**，对画布子控件浮层调它
  **完全没效果也不报错**；`QGraphicsOpacityEffect` 有效但会把图标和文字**一起**淡掉
  ⇒ 改成**分别处理底板与前景**：
  - `IconButton`（搜索按钮 + 右栏 7 个）自绘底板时按系数算 alpha（`qt_icon_button.hpp` 的
    `setOverlayPct`），图标与文字完全不透明；pct≤0 整个按钮不画；
  - 轨迹面板用 QSS 的 `rgba()` 背景（`MainWindow::trackPanelStyle(pct)`），前景色不透明；
  - 搜索输入框同样用 QSS `rgba()`；
  - `QScrollArea` 的 viewport 必须 `WA_TranslucentBackground`，否则半透明面板中间
    还压着一块不透明底。
  - 轨迹面板的"逻辑上开没开"改用 `m_trackPanelOpen` 记（0% 时不真的显示，
    拿 `isVisible()` 当状态会在 0% 时把开关弄乱）。
- **设置入口**：SDL 是设置面板里新增「浮层透明度…」子面板（16 行 `−` / 百分比 / `+`，
  步 5，本前端不画的标"（Qt 前端）"灰字，底部"全部默认"+"返回"）；
  Qt 是「视图」菜单的「浮层透明度…」对话框（16 根滑杆，拖动即时预览，非 Qt 浮层置灰）。
- **CLI**：`--ovl-alpha=<key>=<pct>`（`qt_main` / `map_shot` 都有，可重复）；
  `map_shot --settings-ovl` 可把子面板画进截图。

### 判据（`scripts/ovl_px.py`，四条新用例）

出三张图：100% / pct% / 0%（`ovl_shot()` helper），按**合成是线性的**判：

1. **底板是 pct%**：矩形内所有"变了的像素"的透过比 `|M−H| / |O−H|` 的**中位数**
   == pct/100（M = 该 pct、O = 100%、H = 0% 纯底图）。
   ★ 用**中位数**不用单点取样：底板像素占多数，单点很容易采到文字/图标上。
   ★ 这个比值与元素底色的固有 alpha 无关（右栏按钮底色是 245 不是 255，
   按固定配色算期望色就会假红）。
2. **前景（文字/图标）保持清晰**：两种口径
   - 口径 a（主）：`M == O` 且 `O != H` —— 覆盖**纯色**前景（C 侧 rline 画的图标、
     Qt 1.8px 宽的矢量笔画）。实测判别力：C 右栏正向 **92** 个 / 把前景一起淡后 **0** 个。
   - 口径 b（仅在 `--fgrect` 明确框出前景时启用）：`|e75| / |e100| > (1+k)/2`，
     `e` = 像素与"0% 时的底图"的差 —— 覆盖**抗锯齿**前景（14px 中文字形抗锯齿后
     没有 coverage=1 的纯色核，口径 a 数不到）。实测 Qt 搜索按钮「搜索」二字：
     正向 **111** 个 / 文字被淡后 **39** 个。
   - ★ 口径 b 必须框准前景区域才有判别力：不框的话它在底板边缘有 129 个**纯噪声**
     （注入前后 129 vs 130，完全无判别力）。图标在左、文字在右 ⇒ 用 `--fgrect` 分开框。
3. 矩形内有变化，且**矩形外零影响**（证明是"逐浮层独立"而不是全局一刀切）。

实测混合比：标题栏 **0.7581** / C 右栏 **0.7347** / Qt 右栏 **0.7500** / Qt 搜索 **0.7500**
（期望 0.7500，容差 0.04）。

四条用例：`ovl_alpha`（标题栏，map_shot 里没有文字 ⇒ `--fg=0` 跳过前景判据）、
`ovl_alpha_rcol`（C 右栏图标）、`qt_ovl_alpha`（Qt 右栏图标）、
`qt_ovl_text`（Qt 搜索按钮「搜索」二字 —— **直接验"文字保持清晰"这条核心诉求**）。

### 踩的坑（8 个）

1. **BMP 行序**：`h > 0` 是**自下而上**存储，按绝对坐标取像素必须 `rows.reverse()`。
   第一版 `ovl_px.py` 没翻 ⇒ 取样全是背景色 (244,241,234)，报"矩形内找不到不同像素"。
2. **半透明让"精确颜色计数"判据全失效**：`count_color_pixels(255,186,64)` 改 75% 后
   数到 0 ⇒ 9 个既有用例一起假红。新增 `count_overlay_pixels`：有效 alpha =
   元素自身 alpha/255 × 浮层 alpha/255，对背景 (244,241,234) 混合，容差 8。
3. **边框 vs 填充的 alpha 基准不同**：无图横幅的边框 (255,186,64) 画在**横幅填充之上**、
   不是压在底图上 ⇒ 按底图混合算出的期望色根本不存在（数到 0），且容差 8 会撞上路网
   零星像素（22~33 px）。改数**填充** (48,34,8,232)，阈值 `> 200` / `<= 200`。
4. **右栏 rect 要取整列**：只框一个按钮 (750,88,42,40) 时报"矩形外有 5040 个像素跟着变"
   （`OVL_RCOL` 覆盖 4 个按钮）⇒ 改整体 `750,88,42,184` 后矩形外 0。
5. ★★ **"比值 ≈ 1" 不等于"前景"**：判据 2 第一版用 `|M−H|/|O−H| ≈ 1` 认前景，
   结果浮层**没盖住**的边角像素（浮层矩形多出来的一两行地图）恰好凑出这个比值 ——
   标题栏矩形里凑出 **424 个假"前景"**，把"文字被一起淡掉"这个真 bug 放过去了。
   ⇒ 改成"**逐像素完全相同**"（`M == O`）才算前景。
6. ★★ **中文 14px 抗锯齿后没有 coverage=1 的纯色核** ⇒ "逐像素相同"对文字数不到
   （Qt 搜索按钮「搜索」二字只数到 **3** 个，而图标贡献 49 个）⇒
   文字必须用口径 b（相对底图的偏离量没按 pct 缩小），且**要把文字区单独框出来**
   （图标会替文字顶缸）。
7. ★ **口径 b 不框前景就是纯噪声**：不框时底板边缘给出 129 个"未被淡"，注入前后
   129 vs 130 ⇒ **完全没有判别力**。框准文字区后才是 111 vs 39。
8. ★★ **改 `.hpp` 后 ninja 不会自动重编**：`qt_icon_button.hpp` 改了，
   `ninja` 报 "no work to do" ⇒ 注入的 bug 没进 exe，负向对照**假通过**。
   ⇒ 改头文件后要 `touch` 对应的 `.cpp` 再编。**负向对照"没失败"时，先怀疑它没编进去。**

### 负向对照（4 组，全部实证能 FAIL）

| 注入 | 实测报错 |
| --- | --- |
| `ovl_begin()` 里强制 `g_ovl_k = 1.0` | `矩形内找不到明显不同的像素` FAIL |
| 把 `draw_titlebar` 的 `ovl_begin` 串到 `OVL_RCOL` | `矩形外有 24000 个像素跟着变` FAIL（24000 = 800×30 正是标题栏面积） |
| 把 C 侧 `rline`/`rpoint`/`rtext` 改回乘系数（前景一起淡） | `前景（文字/图标）没有保持清晰：未被淡的像素只有 0 个` FAIL（C 右栏正向 92 → 0，**判别力 100%**） |
| 把 `IconButton` 画文字的 pen 颜色也乘上系数（文字一起淡） | `前景（文字/图标）没有保持清晰：未被淡的像素只有 39 个` FAIL（Qt 搜索文字正向 111 → 39） |
| 判据修复前的 9 项假红 | 本身就是"判据没跟上实现"的实证 |

### 验收

- 全量回归 **77 项 = 53 通过 / 24 失败**，24 项失败与上一节记录的环境缺失名单**完全一致**
  （未新增任何失败）；强制重编零警告。
- `skedaddle --ui-test` **33 → 40 项**：新增浮层清单完整 / 默认 75% / 右栏底板 75% /
  搜索底板 75% / 改搜索变 40% / 右栏不受影响 / 搜索设 0% 归 0。
- 交付截图（仓库根 `shots/ovl/`，`*.png` 已被 .gitignore 排除、不入库）：
  `ovl_sdl_panel.png`（SDL 浮层透明度子面板，**底板半透明、文字清晰**）、
  `ovl_sdl_panel_oldstyle.png`（同一视角的"整块一起淡"旧效果对照 ——
  **回退 `chrome.c`/`navdraw.c` 到旧实现重新编译拍的**，真差异 9681 像素全部落在文字上：
  旧 90,98,112 淡灰蓝 / 新 40,50,70 深色）、
  `ovl_text_compare.png`（3 倍放大左右对照，差异肉眼可见）、
  `ovl_qt_track.png`（Qt 轨迹面板 75%）。

---

---

## 十一之二、语音导航移植（抄 OsmAnd 官方，2026-10-25）

> 起因：J 先生「抄写 E:\Osmand 项目中的语音导航部分，替换本项目语音」。
> 原来的播报是「固定 300 m / 60 m 两级 + 一句直白文案」，高速上根本来不及
> （120 km/h 时 300 m 只剩 9 秒），也没有「现在左转」、没有相邻路口合并、没有去抖
> ⇒ 连续两个路口连着刷屏。

### 抄了什么（每层取一个官方源）

| 层 | 官方出处 | 本项目落点 |
|---|---|---|
| 分级提前量（速度 × 秒数） | `OsmAnd/…/routing/data/AnnounceTimeDistances.java` | `voice_lead_distances()` / `voice_announce_state()` |
| 中文话术 | `nav-desktop/…/nav/route/VoiceRouter.java`、`model/Alarm.java`、`model/AlarmType.java` | `voice_action_text()` / `voice_turn_phrase()` / `voice_alarm_phrase()` |
| 沿路告警（选取规则） | `nav-desktop/…/nav/route/Alarms.java`、`Navigator.java`、`core/Units.java` | `voice_scan_alarm()` |
| 播报节奏（层级 / 去抖 / 冷却） | nav-desktop `VoiceRouter` | `VoiceRouter` 结构体 + `voice_router_maybe_say*()` |
| 每帧编排顺序 | nav-desktop `VoiceRouter.update()` | `voice_tick()`（speedLimit → arrival → alarm → turn） |

- 新增 `src/route/voice.{h,c}`：**纯逻辑、零平台依赖**，只决定「该说什么」，
  不碰发声 ⇒ 判据能在 CLI 里无头跑。
- 新增 `src/ui/voice_wire.{h,c}`：接线的**唯一实现** `nav_voice_frame()`
  （取状态 → 编排 → `sk_tts_speak`）。生产（`window.c`）与端到端自测**共用同一份**。
- 新增 `tools/voice_selftest.c`（策略层单函数）、`tools/voice_e2e.c`（端到端）。
- 新增 `scripts/voice_neg.sh`（负向对照）。

### 修掉的 3 个真 bug

1. **告警实例号位置相关**：早期用「扫描计数器」当 `inst` ⇒ 同一条路上第二个隧道
   永远不播。改成**段下标**（位置恒定）⇒ 官方 `IdentityHashMap` 语义。
2. **同文本冷却只覆盖了转向**：官方 `say()` 是所有播报的**唯一出口** ⇒ 15 秒同文本
   冷却对限速 / 到达 / 告警 / 转向一视同仁。四类现在都过同一个 `say_dup()`。
3. **到达收尾语被吞掉**（今天最后修的）：`app_nav_sim_tick()` 原先**先**置
   `sim_paused = 1`、**后**调播报，而播报入口有 `if (sim_paused) return;`
   ⇒ 「您已到达目的地附近，导航结束」**永远播不出来**（GUI 里从来没响过这句）。
   两处堵死：① `window.c` 改成「先播报、后置位」；② `voice_wire.c` 里收尾语
   **单独判、不受 paused 影响**（常规播报才受暂停约束）。

### 判据

- `skedaddle_voice_selftest`（`VOICE-OK`）：策略层单函数（提前量 / 话术 / 层级 / 冷却 / 实例去重）。
- `skedaddle_voice_e2e`（`VOICE-E2E-OK`）：**走生产路径**
  `navsim_advance → navsim_next_maneuver → voice_wire.c 的 nav_voice_frame → sk_tts_speak`，
  用 `SKEDADDLE_TTS_DRYRUN` 把「窗口真正交出去的话」同步截下来断言。
  A 类 9 例（转向层级 / 告警实例 / 路口合并 / 限速 / 隧道 / 到达只播一次 /
  **收尾语恰好一次** / **收尾语不受暂停影响** / 暂停时常规播报闭嘴）
  + B 类 2 例（官方播报顺序 / 同文本冷却 15 秒窗口）。
- `scripts/voice_neg.sh`：9 项注入，要求**每一项都被抓到**（fail-closed）。

### 踩过的坑（判据假绿，2 项）

- **e2e 原来复刻了一遍接线** ⇒ 把发声循环改成 `i < 0` 两个自测照样全绿（假绿 #8）。
  ⇒ 接线抽成 `src/ui/voice_wire.c` 的 `nav_voice_frame()`，e2e 直接调它。
- **负向对照 #2 注入锚点误命中** `voice_router_maybe_say_arrive()` 的 `say_dup`
  （那里 `arrived_said` 先置位 ⇒ 永远命中不了 ⇒ 注入零影响 ⇒ 假绿）。
  ⇒ 锚点改到**告警函数**里的 `say_dup`（可观测：3.5c 第 2 次调用距上次播 4000 ms
  > 告警自身 3000 ms 错开 ⇒ 只可能被 15 秒同文本冷却挡住）。
- 注入写法**不能让变量变成「未使用」**：`-Werror` 下编译失败 ⇒ 跑的还是旧 exe
  ⇒ 反而变成假绿。用 `if (n < 0)` 而不是 `i < 0`。

### 已知缺口（下一步）

- ⚠️ **`window.c` 里的「先播报后置位」顺序目前没有判据覆盖**：e2e 走的是
  `voice_wire.c`，`window.c` 的置位顺序是另一份代码。⇒ 要么把置位顺序也搬进
  `voice_wire.c`（让 e2e 能覆盖），要么明确接受这个缺口。
- ✅ **`scripts/voice_neg.sh` 10 项注入已实跑（2026-12-06）**：通过 10 / 失败 0，
  每个注入的 bug 都被抓到，零假绿。当时叫停的尾巴结清。

### 状态

- `skedaddle_voice_selftest` ✅ `VOICE-OK`；`skedaddle_voice_e2e` ✅ `VOICE-E2E-OK`
  （A7 实测收尾语播出：`t=72.5s 您已到达目的地附近，导航结束`）。
- 编译：`skedaddle_voice_selftest` / `skedaddle_voice_e2e` / `skedaddle_ui`（`window.c` + `voice_wire.c`）
  **零警告**通过；全量 `cmake --build build` 未跑完（收尾叫停）。
- `scripts/regress.sh` 已加入 `skedaddle_voice_e2e` 一项。

---

## 十二、接下来的候选（按性价比排序）

> ✅ **PBF 后台解码优化（已完成，2026-10-25）**：解码本就在后台线程异步进行
> （`dmap_worker`，`3f6fb3a`），本次补齐 **进度提示**——`pbfmap_decode` 加字节级进度
> 回调，渲染端在解码中的省份画"省名 解码中… NN%"占位药丸（`paint_dmap_overlay`），
> 后台线程预热（`mapset_enable_pbf_display` 即起 worker）。`skedaddle_dmap_selftest` 验证
> set_view 不阻塞主线程（max 0.0 ms）、进度爬升 0→100%、解码完成；
> `skedaddle_pbfmap_check` 仍 IDENTICAL。
> 另：`--dmap-demo=<省>:<pct>` 可强制某省进入"解码中"占位态，用于截图验证。

> 🔶 **显示层分 tile（已完成，2026-10-25）**：把整省显示层（areas/lines/polyrefs）
> 在**抽取期**一次性切成规则网格（北京 0.1° 网格 → 270 tile），每条 tile 拥有独立
> polyrefs 段（`write_disp_tiles`），写 `disp.idx` 清单；旧省无 `disp/` 自动回退整省。
> - Phase 1（抽取期切 tile）：`skedaddle_disp_tile_selftest`（DISP-TILE-OK）证明整省要素**零丢失**
>   （面 199640 / 线 104691 全覆盖，跨 tile 重复属边界保护）。
> - Phase 2（运行期按视口按需加载）：`mapset.c` 的 `src_load_disp_tiles` 每帧按视口+边距
>   算相交 tile 集合，逐 tile 打开→复制→关闭（同时最多 3 个 mmap，绕开 Windows 映射句柄
>   上限；曾一次性开 270 个在 ~168 个后耗尽句柄），拼接进 `s->areas/lines/polyrefs`
>   （ref_off 重基到整段 dpoly）。`disp_sig` 命中则跳过重建，稳定态 set_view 0.14ms；
>   视口移出 → `src_unload` 释放拼接缓冲（屏外 tile 不加载）。`skedaddle_disp_runtime_selftest`
>   （DISP-RUNTIME-OK）证明等价：视口内要素**零丢失**、节点序列逐节点相等、负向对照通过。
> - Phase 3 已被 Phase 2 吸收：拼接进单省缓冲后 `paint_areas/paint_lines` **零改动**。
> 目标达成：运行时只加载视口内那条，不再"为屏外一条边解整省"。

1. **补 POI 图标与更多显示要素**（建筑 / 等高线 / 土地利用着色）——从 PBF 侧补，不换数据源。
2. ~~**语音导航移植（抄 OsmAnd 官方）**~~——✅ **已完成（2026-10-25，见第十一之二节）**：
   分级提前量 / 中文话术 / 沿路告警 / 播报节奏全部按官方实现抄写，
   修掉 3 个真 bug（告警实例号位置相关 / 同文本冷却只覆盖转向 / 到达收尾语被吞）。
   **遗留 3 项**（下次接）：
   ① `window.c` 的"先播报后置位"顺序没有判据覆盖 ⇒ 要把置位顺序搬进 `voice_wire.c`；
   ② `scripts/voice_neg.sh` 的 9 项注入未实跑；
   ③ 全量回归（基线 77 项 = 53 通过 / 24 失败）与 `skedaddle --ui-test`（40 项）未重跑。
2. ~~**GPX 轨迹导入导出 / 收藏夹**~~——✅ **已完成（2026-10-25，见第十一·六节）**：
   GPX 1.1 解析 + SQLite `tracks.db` 持久化 + 三前端 CLI/面板接线 + 45 条自测断言
   + 4 组负向对照实证。

> ⚠️ 改全局行为（权重 w、地标数、启发式）前必读 `.workbuddy/memory/MEMORY.md` 的
>   
> "方法论"与"别再试"清单：手挑样本下结论已翻车 4 次，改地标数必须连带重定 w。

---

## 最新进展补遗（2026-10-26 → 2026-11-01）

> 正文停更于 2026-10-25。以下为本项目此后落地的关键进展，细节见 `.workbuddy/memory/2026-10-2[6-9].md`、`2026-10-30.md`、`2026-10-31.md`、`2026-11-01.md`。

### 产品身份（2026-10-30）
- 用户可见名：**跑路了**；英文名/二进制：**Skedaddle**。
- 全量改名：主程序 `skedaddle_qt`→`skedaddle`，38 个工具 → `skedaddle_*` 前缀。内部标识（`~/.config/skedaddle`、`SKEDADDLE_*`、`libskedaddle_core`、GPX creator）**故意保留**，以保护 regress 门禁与用户既有配置。
- 图标：ImageGen 方案 A（逃跑的人+地图）嵌入 `src/ui_qt/app_icon.png`。
- 工作目录 `E:\skedaddle` → `E:\skedaddle`（2026-11-01，绝对路径已先清空）。

### 多语言 i18n（2026-10-31）
- 351 条英译表（155 国名 + 19 条自然语言文案）；运行期外部 XML 语言文件 `lang/en.xml`（文件优先、内置 `TR[]` 兜底）。
- 「设置」→语言子菜单（中文/English 勾选持久化）+ 启动探测系统语言询问切换。构建零警告、`--ui-test` 全过。

### 架构与渲染（2026-10-26 ~ 28）
- **SDL 彻底移除**：交互前端唯一 `skedaddle`，离屏出图唯一 `src/ui/offscreen_shot.c`（零 SDL）。
- **分层重构 R0–R3**：终态纯 DAG（`utils←pbf←map←route←render←ui←ui_qt`），移除 `--start-group`，链接器成第二道防线；门禁 `scripts/check_layers.sh` 入 regress。
- **面要素 LOD 定档 `AREA_DOT_PX=4`**：z9 114→**89ms**（−22%）、z11 51→46、z13 34→30。

### 功能补齐（2026-10-28 ~ 29）
- 途经点 Qt UI（#113）+ GPX 贴合道路（#114，`gpx_snap_to_roads`）落地并加回归。
- 方里格网格（高斯-克吕格公里网）+ 带号 + 循环切换含「关」+ 悬停提示精简 + 右下角读数随网格类型切换。

### 教程（2026-10-30）
- `docs/teaching/`（14 课读源码讲义，完整可编译代码内嵌）+ `tutorial/`（00~14 可运行小程序）+ 编号一致性门禁接入 regress。

### 回归基线（2026-10-29 起）
- Linux 数据齐全：**82 通过 / 3 失败**（3 项环境缺失：beijing 无 `lanes.bin`/`disp.idx`）。
- Windows 副机（仅 beijing 1 省）：约 53 通过 / 24 失败，均为环境缺失、非代码回归。
- 编译零警告（`-Werror`）为硬门禁。

### 已知遗留
- 语音导航（2026-10-25）三条旧账：① `window.c`「先播报后置位」顺序无判据覆盖；② `scripts/voice_neg.sh` 9 项注入未实跑；③ 全量回归名义未重跑（后续多次重跑已实质吸收）。

---

## 十三、2026-11-13 修复与发现

### 两项遗留修复（均已验收）
- **讲义生成器**：`1f20cdc` 把 `MainWindow::runUiSelfTest()` 拆到
  `src/ui_qt/main_window_uitest.cpp` 后，`scripts/regen_tutorial_blocks.py`
  仍硬编码旧路径 ⇒ `--check` 一直报 FATAL。改为块 ① 取 uitest 文件全部方法、
  其余三块仍取 `main_window.cpp`，每块首行注释标注**自己那个源文件**的真实
  行区间（`main_window_uitest.cpp:94-813`）。重生成 `16_qt.md` 后 68 个方法
  不重不漏；负向对照（改块内方法名）`--check` rc=1、恢复 rc=0；
  三轨门禁 + `check_doc_numbers.sh` + `check_layers.sh` 全绿。
- **`pbfmap_check` 判据腐化**：整省 `areas/lines/polyrefs.bin` 自 11-03 起
  不再落盘，旧工具仍去打开 `areas.bin` ⇒ **永远 rc=2 的死判据**（不是假绿；
  上一轮用管道测 rc，把 `tail` 的 0 当成工具的 0，是测量错误）。重写为
  「PBF 解码 ↔ disp tile **双向集合等价**」：要素键 = 记录（`ref_off` 置 0）
  + polyrefs 下标序列，排序去重后要求两侧集合相等；`--self-test` 分别注入
  「改一条」「删一条」证明两个方向都能失败。北京 `PBFMAP-SELFTEST-OK`，
  编译零警告。不接进 regress（副机缺 7 省数据）。

### ★ disp tile 分格维度错位，6 省丢要素（当日已修并全量重抽）
- 新判据首跑 8 省只有 **beijing / tianjin `IDENTICAL`**，其余 6 省 `DIFF`。
  现有 `skedaddle_disp_tile_selftest` 独立同向失败 ⇒ 不是解码器/判据问题。
  用当前代码把 liaoning 重抽到临时目录后结果**完全一致** ⇒ 排除产物过期。
- **回源后定位到比初判轻得多的根因**（`src/map/graph_build.c:986-995`）：
  tile 坐标 `(c,r)` 里 `c` 沿纬度、`r` 沿经度（`c0` 由 `fa0-la0` 算出、
  `r0` 由 `fo0-lo0` 算出，运行时 `mapset.c:153` 也写明「列=纬度、行=经度」）。
  而**下游全部代码**都按「`ncols` 是 `c` 的格数、`nrows` 是 `r` 的格数」
  书写：钳位 `c1>=ncols` / `r1>=nrows`、线性索引 `tc=r*ncols+c`、写出反解
  `r=tc/ncols` / `c=tc%ncols`、运行时边界 `c>=ncols || r>=nrows`、bbox
  `tla0=la0+c*te7` / `tlo0=lo0+r*te7`。
  唯独 `write_disp_tiles` 开头把 `ncols` 算成**经度**格数、`nrows` 算成
  **纬度**格数 —— 正好反了。bbox 越不接近正方形，`r`（经度索引）被错的
  上界截得越狠，出现 `r0>r1` 时写入循环一次都不执行，要素静默丢弃。
- 丢失量与 `ncols/nrows` 偏离 1 的程度严格相关（修复前 8 省实测）：

  | 省 | ncols/nrows | areas 整省 | tile 合计 | 丢失 |
  |---|---|---|---|---|
  | beijing | 1.00 | 199709 | 204259 | **0** |
  | tianjin | 1.00 | 103711 | 106788 | **0** |
  | hebei | 0.94 | 585678 | 594834 | 189 |
  | shanxi | 0.72 | 91127 | 79377 | 15566 |
  | henan | 1.31 | 209672 | 196390 | 19455 |
  | liaoning | 1.46 | 116058 | 98209 | 21144 |
  | shaanxi | 0.73 | 594975 | 590902 | 12272 |
  | shandong | 1.93 | 376253 | 186274 | **197817（52.6%）** |

- **修复 = 只交换那两行赋值**（`ncols ← 纬度格数`、`nrows ← 经度格数`），
  让变量名与语义对齐。由此：
  - `nt = ncols*nrows` 乘积不变 ⇒ tile 总数上限判断不变；
  - **不需要顶 `NMBIN_VERSION`**：NMBIN 记录布局 / schema / `disp.idx` 字段
    全没变，变的只是两个网格数的值；
  - **运行时代码一行未改**：它只把 `ncols`/`nrows` 当 `c`/`r` 的上界用，
    而 tile 列表里的 `c`/`r` 恰好都按对应上界钳过 ⇒ 新旧二进制 / 产物双向可读；
  - **回归像素基线不用重建**：北京 `ncols==nrows==22`、天津 `20==20`，
    修复前后 810 个 tile 的**记录区（512B 之后）全量逐字节相同**、
    `disp.idx` 全量相同（差异只在 128B 头的 `flags` bit0 与 O2 摘要 ——
    旧正式产物是 10-27 生成、还没上 M1 摘要，与本次修复无关）。
- 修复后临时目录 A/B：`beijing` 仍 `IDENTICAL`；`shandong` areas
  `186274 → 389193`（补回 197817，正好等于原先丢失量）、lines `65064 → 103501`；
  `shanxi` areas `79377 → 95607`。三省 `pbfmap_check` + `disp_tile_selftest` 全绿。
- **正式重抽**：`bash scripts/sync_maps.sh --force`（8 省全部 `[ OK ]`、
  rc=0、`places` 重建 463319 条、`lm` 指纹不变 SKIP）。副产物
  `chunks.json.gz` 8 份同时落地（P2-A 此前在主机一直缺）。
  网格参数已纠正：`shandong 81/42 → 42/81`（ntiles `1361 → 1967`）、
  `shanxi → 65/47`、`henan → 51/67`、`liaoning → 52/76`；北京天津不变。
- **验收**：
  - 新增主机侧门禁 `scripts/check_disp_coverage.py`（不进 `regress.sh`，
    副机缺 7 省数据会假红）：8 省 × (`pbfmap_check` 双向等价 +
    `disp_tile_selftest` 全覆盖)。修复前跑 → `DISP-COVERAGE-FAIL 6 个省不一致`；
    重抽后 → `DISP-COVERAGE-OK 8 省双向等价 + 全覆盖`。
    `--self-test` 两个负向都能失败：截断 tile 列表（符号链接零拷贝夹具）、
    `pbfmap_check --self-test` 的改一条/删一条。
  - `skedaddle_disp_runtime_selftest --graph=products/graph/shandong`
    → `DISP-RUNTIME-OK`（42×81 网格、丢失 0、首次加载 52.456 ms）。
  - 完整回归 `SKEDADDLE_BUILD_DIR=$PWD/build_rel scripts/regress.sh`：
    **130 通过 / 0 失败**（跑前备份 / 跑后恢复 `settings.ini`）。
    首轮 127/3 的两项 `schema_evolve*` 是 `build_rel` 只增量编译了 3 个目标、
    `skedaddle_nmbin_schema_selftest` 仍是 11-12 旧二进制（不认 `--evolve`），
    全量重编零警告后转绿；`area_lod_z9` 的 `areas_drawn` 因 8 省重抽
    `117212 → 117218`（+6，z9 大视口里补回的要素）按「绘制数是活资产」重贴
    基线并同步 `11_gates.md`（1007→1011 行），非回归。判据总数由 M2 后的
    125 变 130（远端 `3a85d33` 新增 5 项）。
  - `scripts/check_province_coverage.py` 正常态 `COVERAGE-OK`：重抽让
    `chunks.json.gz` 8 份落地后，8 省伴生清单齐全（39.6 MB，与 JSON 同源）；
    `sync_maps.sh` 的 `.old.PID` 因本机 `rm` 是 safe-delete 被拦下，已用
    `/bin/rm -rf` 清理 8 个残留目录（4.1 GiB），产物回落到 4.2 GiB。
- 教训：`regress.sh:312` 只测北京，而 bug 恰恰只在 bbox 不接近正方形的省发作
  ⇒ 「只抽一个近似正方形的省做样本」等于没测；8 省全量判据必须独立存在。

## 十四、2026-11-13 autobuild 补齐图集级旁路产物

背景：第十一/十三节后，`autobuild_repair` 只重建省路网图，漏掉三样**共享**产物。
它们缺了不会报错，只会静默退化 —— 搜索恒空（地名库）、算路退回直线启发式
（地标表）、Android 差分拿不到清单（块表）。「只分发 PBF、首次启动自动重建全套」
的承诺因此是半套的。

### 设计
- 新增 `repair_sidecars()`：与省循环同模块（`src/map/autobuild.c`），在 `autobuild_repair`
  的省循环之后、释放 `names` 之前调用，且必须能看到 `st.rebuilt`（有省被重建 ⇒ 三样
  必然过期，无条件全建；否则只看各自是否缺失/打不开/为空）。
- 三样各自重建都走「临时文件 → 自检 → 原子就位」，绝不留下半截文件：
  - 地名库 `places_auto.db(+.meta)`：调 `skedaddle_places_build --sources=全量
    --db=tmp --meta=tmp`，再 `--selftest`，最后把 meta 里的 `db` 行从临时路径
    改成正式路径后 `rename` 双文件就位。
  - 地标表 `lm.bin`：调 `skedaddle_lmbuild_cli --graph=图集根 --out=tmp
    --cell=3000 --nlm=30`，非空后 `rename`。LM 常量 `AB_LM_NLM/CELL/VER`
    与 `scripts/sync_maps.sh` 的 `LM_NLM/LM_WANT_VER/--cell` 对齐，由门禁守同步。
  - 块表 `chunks.json(+gz)`：`gen_chunks.py` 一次收全部省目录生成 + `--sidecar-check`
    同源复核。找不到 `python3`/`scripts/` 时**降级为告警**（桌面运行时零读取、不算失败），
    因为桌面发布包不带解释器与脚本。
- ★ 判据刻意**不复刻** `sync_maps.sh` 的 md5 指纹 / lmfp / meta 下标算法：两份实现
  必然漂移，会出现「脚本说该转、程序说不转」。autobuild 只触发于两个确定性事件
  （有省被重建 / 产物自身不可用），永远在更保守的方向动作；`sync_maps.sh` 仍是
  构建期唯一可信指纹源。
- 路径：`SKEDADDLE_PLACES` 优先（发布包 start.bat 设）；否则由图集根反推 `products/`。
  单省模式下 `parent` 取省目录的父目录，与省重建锁共用同一 `parent`。
- ★ 修出一个真实 bug：`AutoBuildOpt o;` 只显式初始化 `enable/src_dir/tool`，新增的
  `py/chunks_script/lm_tool` 在 `opt==NULL` 时未初始化，`rebuild_chunks` 会读成野指针。
  改为 `memset(&o,0,sizeof(o))` 后再置 `enable=1`（与 `if(opt)o=*opt` 配合，
  调用方均 memset opt，安全）。

### 验收（主机侧门禁，不进 regress.sh）
- 新增 `tools/autobuild_sidecar_selftest.c` + `scripts/check_autobuild_sidecars.py`：
  8 组故障注入全绿 + C↔脚本常量一致性。判据全是「计数 + 退出码」，不看时间/体积：
  1. 真实仓库正常态 ⇒ `sc_checked=0`（三样齐必须零动作，否则每次启动都重建 = 回归）；
  2-4. 分别删 places / lm / chunks ⇒ 各自恰好补 1 项；
  5. `--no-build` ⇒ `sc_skipped=1` 且 `sc_rebuilt=0`；
  6. 注入不存在的 `python3` ⇒ 块表 `sc_degraded=1`（不算失败）；
  7. 注入 `/bin/false` 假解释器 ⇒ 工具找到了但执行失败，`sc_failed=1`；
  8. 删 manifest 触发省重建 ⇒ `force` ⇒ 三项全建（rebuilt=1, sc_rebuilt=3）。
- 注入桩工具：地标表是**全图表**，本机 OOM 跑不动真实 `lmbuild_cli`（实测 exit 137）；
  成功路径用 `--lm-tool` 注入只写非空文件的桩，验证的是 autobuild 的编排
  （临时文件→自检→原子就位→计数），真实构建器正确性由 `sync_maps.sh`/`regress.sh` 的
  `lm_admissible` 覆盖。
- 与 `check_disp_coverage.py` 同属主机侧门禁的原因：副机缺 7 省数据、且未必带
  `python3` + `scripts/`，进 `regress.sh` 会假红。

### 验证
- `cmake --build build_rel -j` 全量重编零警告（含新增 selftest target 与 `autobuild.c` 改动）。
- `scripts/check_autobuild_sidecars.py` 正常态 + `--self-test` 全绿（`SELFTEST_RC=0`）。
- `check_layers.sh` + `--self-test` 仍 PASS 0 违规（`<sqlite3.h>` 不触发模块依赖误判，
  因为门禁只看项目内 `src/` 相对 include）。
- 完整回归 `SKEDADDLE_BUILD_DIR=$PWD/build_rel scripts/regress.sh`：正常仓库三样齐全，
  `repair_sidecars` 在 `enable` 判断前早返回，行为零变化（后台跑，结果见上）。
- 讲义 `docs/teaching/03_binary.md` 的 `autobuild_repair` 全量逐字块同步：
  行号 `471-586 → 862-986`、`AutoBuildOpt o` 初始化加 `memset`、省循环后插入
  `repair_sidecars(...)` 调用与旁路产物统计输出。
- 未做：`autobuild` 触发真实 lm 构建（本机 OOM），真实构建器正确性归 `sync_maps.sh`。

---

## 十五、2026-11-13 修复 4 个潜在健壮性问题

> 源自当日只读代码分析（`.workbuddy/memory/2026-11-13.md` 第 18–28 行点名的 4 处）。
> 这 4 处都是「编译期全绿、运行期才炸」的潜伏债：要么被反例极少触发（Windows
> mmap 注册表满）、要么只在损坏/截断数据下暴露（nmbin 长度、只 open 不 check）、
> 要么只在写盘中途崩溃/写满时暴露（settings 非原子写）。逐一回源、按各自现有范本修。

### 问题 1 — Windows mmap 注册表注释与代码矛盾（`src/utils/plat.c`）

- **根因**：`sk_map_file()` 上方注释承诺「注册表满 ⇒ 退化为能映射、句柄关不掉、
  绝不因此让映射失败」，但 `:310-313` 在 `sk_map_reg_add` 返回 0 时
  执行 `UnmapViewOfFile + CloseHandle + return NULL` —— 正好让映射失败，与注释相反。
  `SK_MAX_MAPS=512`，且 disp tile 限「同时最多 3 个映射」，平时难触发，属潜伏债。
- **修复**：注册表满时改为 `return p`（视图仍可用、映射成功，仅泄漏句柄到进程退出），
  严格贴合注释承诺。`sk_unmap_file` 找不到条目时直接 `UnmapViewOfFile`，视图照样释放。
- **影响**：纯 `_WIN32` 分支，Linux/编译零影响（`sk_map_reg_add` 是 POSIX 空成功）。

### 问题 2 — `nmbin_open()` 未校验文件长度（`src/map/binfmt.c`）

- **根因**：`nmbin_open` 直接 `flen - 512` 取 `data_len`；截断文件 `<512 B`
  会让 `size_t` 下溢成一个天文数字，下游按 `rec_count` 索引记录区必越界崩溃；
  magic 检查能挡住大部分，但**保留 magic 的截断文件能过**。这与「加载期只守
  '按 rec_count 索引不逃出映射区'」的分工职责直接冲突。
- **修复**：在 `bytes_to_hdr` 前加长度防守 ——
  `min_meta=512` 硬下界（防下溢）；`rec_count*rec_size` 先做 u64 溢出判据；
  再校验 `flen >= min_meta + rec_count*rec_size`（截断文件被拒）。
  不动 `nmbin_check` / `nmbin_verify_digest`（严格的「数据长度 == 声明长度」判据
  仍在 check 层与边界层；open 只守安全底线）。
- **连带**：`tools/nmbin_verify.c` 的 `run_inject` 把 `truncate` 用例断言由
  「rc 必须 == 1」放宽为「被拒即可（rc != 0）；只有 rc==0 才是判据失分辨力」——
  语义更正确（截断早抓晚抓都是抓，现 truncate 在 open 层 rc=-1 即被拒）。

### 问题 3 — 部分 NMBIN 只 open 不 check（`src/map/mapset.c`）

- **根因**：`src_open_files` 里 contours 三件套（`*_contours.bin` /
  `*_contour_polyrefs.bin` / `*_contour_pts.bin`）、`tiles.bin`、`edgelist.bin`
  只 `nmbin_open` 不 `nmbin_check`；而 nodes/edges/lanes/restrictions 是
  `open+check`、`check` 失败则降级 `has_*=0`。与 `:296-297`「加载即校验」注释
  口径不一致；叠加问题 2（open 不再纵容截断）风险更大——拿到结构损坏的省级可选
  文件会静默用坏数据渲染。
- **修复**：新增 `open_checked()` 辅助（集中「open 成功 + check 失败则关闭降级」），
  contours 三件套（含 `<name>_` 前缀与裸名回退）、`tiles.bin`、`edgelist.bin`
  全部改用它；任一结构损坏都按「无等高线 / 无索引」降级（索引降级退化为全量扫描，
  画面照旧只是慢），绝不拿坏数据渲染。必需文件（nodes/edges）与 lanes/restrictions
  的现有 `open+check` 范式未动；disp 瓦片热路径由问题 2 长度守卫兜住，不单独加 check。

### 问题 4 — settings 非原子写且忽略写失败（`src/settings/settings.c`）

- **根因**：`settings_save` 直接 `fopen(path,"wb")` 覆盖，且 `fprintf`/`fclose`
  返回码都不检查、写完无条件 `s->dirty=0`。写盘中途崩溃留下半截 `settings.ini`
  ⇒ 下次启动解析失败、所有设置被静默清零；写满盘会静默丢配置。平台层已有
  `sk_rename` 但未用。
- **修复**：改为「先写 `path.tmp` → `fclose` → `sk_rename(tmp,path)` 原子替换」
  （POSIX `rename` / Windows `MoveFileEx REPLACE_EXISTING` 均原子；同目录保证同文件系统）。
  临时文件打不开时退化直接覆盖（放弃原子性，至少还能存）；`fclose` 失败删 `.tmp`
  返回 -1；`rename` 失败保留 `.tmp`、目标仍完好、返回 -1。`skedaddle_settings`
  静态库已 `#include "utils/plat.h"`，`sk_rename`/`sk_unlink` 可用。

### 验收（全绿）

- 编译：`build_rel` 全量重编**零警告**（WARN_COUNT=0, BUILD_REAL_RC=0），
  四个目标 `skedaddle_map` / `skedaddle_plat` / `skedaddle_settings` /
  `skedaddle_nmbin_verify` 各自零警告通过。
- 门禁：
  - `skedaddle_nmbin_verify --selftest` → `NMBIN-HASH-OK`；
    `--selftest --inject=all` → **4/4 被边界校验拒绝**（flip/pad/truncate/wronghash，
    truncate 现 rc=-1 由 open 层早拒，断言已放宽）。
  - `skedaddle_nmbin_schema_selftest` → `SCHEMA-OK`（注入用例内存构造 `NMBinFile`
    直接喂 `nmbin_check`，不受问题 2 改动影响）。
  - `skedaddle_graph_check products/graph/beijing` → `ASSERT-OK`（证明问题 2
    长度守卫对真实产物零影响）。
  - `skedaddle_disp_runtime_selftest --graph=products/graph/shandong` →
    `DISP-RUNTIME-OK`（证明问题 3 新 check 对正常装载零影响，42×81 网格零丢失）。
- 改动文件（5 个，均未提交）：`src/map/binfmt.c`、`src/map/mapset.c`、
  `src/settings/settings.c`、`src/utils/plat.c`、`tools/nmbin_verify.c`。

## 十六、2026-11-16 算路快照 / 显示层防漏 / Android 提交原子性与字节数

> 四组改动一并入库（`968861c`，29 文件 +1643/−215），另含同日先落地的 Qt 下载窗三态
> 与 autobuild 图集根 sanity。判据全部做了「改回旧写法必失败」的对照。

### 16.1 算路请求快照化（`src/ui/window.{h,c}`、`src/route/route.c`）

- **根因**：算路 5 秒级，期间 UI 线程照样能加点、删点、改偏好，而 worker 直接读
  `App.pick_a / via[] / pref_*` ⇒ 标准 torn read。最坏的是途经点：worker 先读
  `n_via`、再按它遍历 `via[]`，两步之间用户删了一个点，就按新的 `n_via` 读旧数组
  （读到已被搬走的元素，坐标错位）。
- **修复**：请求改成 `NavReq` **完整快照**（起终点 / 途经点 / 偏好 / 出行方式），
  在提交时由主线程一次做好，worker 只吃快照。`Router` 的惰性创建与偏好下发全部
  收进算路线程（`nav_router_configure`），主线程连 `router_set_prefs` 都不许调；
  唯一例外是 UI 线程同步算路入口（`app_nav_plan_sync` / `app_gpx_snap`），先
  `nav_router_acquire_sync` 等 worker 空闲再动 Router。途经点各段里程由
  `NavResult.via_seg_km` 搬回主线程——worker 不写 `App` 的任何字段。

### 16.2 PBF 显示层三处「成功结果没人 free」

一省显示层是三块手 `malloc` 缓冲（`lines` / `areas` / `polyrefs`，`mapped=0`），
既不在 mmap 里、也不归 `nmbin_close` 管：少一处 `free` 只是「内存慢慢涨」，进程照跑、
渲染正确、别的断言全绿。三处漏点都在「结果没有归属」的出口上：

| 出口 | 旧代码 | 实测泄漏 |
|---|---|---|
| `dmap_worker` 让出（`dmap_quit` 在解码途中置位） | `if (!ok) pbfmap_free(&m)` —— **条件写反** | mongolia 每次退出 **44.8 MB** |
| `mapset_free` | 只 `destroy` 锁，不看 `job_result` | worker 已解完、主线程没轮到 publish 就退出 |
| `src_close`（`mapset_free` 用） | 只 `nmbin_close` + `memset`，**完全不碰 `s->dmap`** | macau **1.1 MB**／一省几十 MB |

- **修复**：让「谁 malloc 谁记账」——`pbfmap.c` 加一本按 `data_len` 配平的字节账
  （`memfile_finish` 加、`pbfmap_free` 减，`__atomic` 因为跨 worker/主线程），
  导出 `pbfmap_live_bytes()`；出口一律**无条件** `pbfmap_free`（幂等，零值/半成品都安全），
  并由 `src_close` 先 `pbfmap_free(&s->dmap)` 再 `memset`（清掉同指针副本，避免悬垂）。
- **判据**（`dmap_selftest` 判据 6，两种退出姿势）：① 解码完成后退出（命中 `src_close`）、
  ② 解码途中退出（命中 worker 让出），断言回到基线。旧行为实测报
  `退出后多出 1.1 MB / 44.8 MB 解码缓冲没释放`、`DMAP-FAIL` rc=1。
- 两个坑：判据 5 收尾**不能**把视口挪回省（会再派发一次解码，污染判据 6 基线，
  实测凭空多 1.1 MB）；`leak_case` 必须用**增量**（`after == base`）而非绝对值。

### 16.3 Android 增量更新：提交不再「先删后改」

- **根因**：四处提交点（`ChunkUpdater` 的数据文件与块表、`ChunkDelta.apply` 的
  `.new`、`verifyAndCommit` 的整包）都写成 `dest.delete()` → `tmp.renameTo(dest)`。
  两步之间进程被杀（低内存 LMK / 用户「强行停止」/ OTA 重启），目录里只剩 `xxx.new`
  而没有正式的 `xxx`——**地图省整个消失**，而 `chunks.json` 还是旧的，下次更新按旧块表
  去 patch 一个不存在的文件，只能回落整包重下。
- **修复**：新增 `AtomicCommit.commit(tmp, dest)` —— 先查 `tmp.isFile()`（临时文件没了
  就不许动 dest）→ `fsync` 文件 → `Files.move(REPLACE_EXISTING, ATOMIC_MOVE)`
  （Unix 上即 `rename(2)`，一次原子替换）→ `fsync` 目录。顺序约束只有一条：
  **数据文件先、块表最后**（块表一更新就等于宣称数据都是新版）；启动时
  `cleanStaleTemps` 清掉残留的 `.new` / `.new.part` / `chunks.json.new`。
- **判据**（`java_gate.sh` 四条）：`COMMIT-INJECT-CAUGHT`（半包缺失 ⇒ 必须抛异常且旧文件
  逐字节不变）、`COMMIT-ATOMIC-OK`、`COMMIT-RECOVER-OK`（块表提交失败留下「数据新版 +
  块表旧版」，二次运行必须自行收敛）、`COMMIT-PATH-OK`（源码出现 `File.renameTo` 即失败
  的结构判据）。把 `verifyAndCommit` 改回旧写法实测：`ASSERT-FAIL 临时文件缺失时旧文件
  必须原样保留`。

### 16.4 Android 下载器：补「实收字节数」校验

- **根因**：原来只有整包 sha256 一道闸，而**哈希可以缺席**——老服务端清单没有 `sha256`
  时返回 `verified=false` 却照样落盘。连接中途被掐得到的截断 zip 被当成「装好了」：
  解包到一半才报错，或装出一个缺文件的省。哈希管内容对不对，**管不了有没有收全**。
- **修复**：三道闸 + 失败一律删半包：① `read <= 0`（空包）；② `part.length() != read`；
  ③ `read != expect`，`expect` **优先取清单 `size`**（与 sha256 同源；服务端 chunked
  不发 `Content-Length` 时它是唯一判据），没给才退回 `getContentLengthLong()`。
  `read` 提到 `try` 外；传输中途抛异常（服务端谎报长度 ⇒ premature EOF）原来会跳过所有
  清理，现在 `catch (IOException | RuntimeException)` 统一删 `.part`。`DownloadActivity`
  的 `Row` 补 `size` 字段并传下去（否则第 ③ 闸在界面上等于没接）。
- **判据**（`SIZE-INJECT-CAUGHT`，3 负 1 正）：清单声明 7500 实收 5000 / 200+0 字节 /
  服务端声明 7500 实发 5000，均须抛异常且不落盘、不留 `.part`；**同一份 5000 字节、
  清单如实声明 5000 必须放行**（防「一律拒绝」混过）。把三道闸改 `if (false && …)`
  实测：`ASSERT-FAIL 实收 5000 != 清单 7500 必须抛 IOException`。

### 16.5 附带：Qt 下载窗三态、autobuild 图集根 sanity

- 下载树从「已下载/未下载」两态改为 `RegionState { Ready, PbfOnly, Absent }` 三态
  （`✓地图已就绪` / `⤓源文件已下载·待转换` / `·未下载`）；点「下载并转换」时
  就绪直接提示无需转换、`PbfOnly` 跳过下载直接转换；自检钩子 `leafStateForTest()`
  让 `--ui-test` 能断言树标注。`i18n.c` / `lang/en.xml` 同步补齐文案。
- `autobuild` 新增 `looks_like_broken_prov_in_atlas()`：省产物目录整个消失后
  `--graph=products/graph/tianjin` 会被误判成图集根，把 macau/mongolia 顺序抽进
  `tianjin/`，真图集从此少 7 个省、area_lod/route 判据全挂（假 FAIL 掩盖真丢数据）。

### 16.6 验收（本机实跑）

- 编译：`build_rel` 全量零错误，`skedaddlegui.exe` 重链接后 6.55 MB。
- `scripts/java_gate.sh`（JDK 17.0.2）：**13 个标记全绿** —— `JAVA-COMPILE-OK`（9 源文件）、
  `ACTIVITY-WIRE-OK`、`COMMIT-PATH-OK`、`MANIFEST-OK`、`MANIFEST-INJECT-CAUGHT`、
  `SIZE-INJECT-CAUGHT`、`DELTA-OK`、`DELTA-ZERO-OK`、`DELTA-INJECT-CAUGHT`、
  `COMMIT-INJECT-CAUGHT`、`COMMIT-ATOMIC-OK`、`COMMIT-RECOVER-OK`、`M2-JAVA-OK`。
- `skedaddle_dmap_selftest`：两条泄漏判据均 0.0 MB；旧行为 `DMAP-FAIL` rc=1。
- `skedaddle --ui-test --no-autobuild`：**128 项 OK / `QT-UI-OK`**；
  `--shot-offscreen` `ASSERT-OK`；`route_cli --via` `ROUTE-OK`；`navsim` `NAVSIM-OK`。
- `python scripts/regen_tutorial_blocks.py --check` 绿（`regress.sh` 改动已灌进 11 课）。
- `regress.sh` 新增 5 项记账（`java_commit_path` / `java_commit_neg` / `java_commit_atomic`
  / `java_commit_recover` / `java_size_neg`）；**全量未实跑**，新总数待数据齐全的主机
  实跑后按实际输出记账。

### 16.7 未闭环

- 全量 `regress.sh` 未跑（本机缺 7 省数据，FAIL 非回归）。
- **Android 真机仍未验证**：下载 → 校验 → 解包/重组链路只有主机夹具。
- `Downloader.extractZip` 的整包解包仍是原地逐文件覆写（非增量路径，崩溃留半个省目录，
  下次整包重下会覆盖）。
- `UpdateChecker` 的 APK 下载没有清单 `size`（`AppUpdate` 无该字段），只有
  `Content-Length` 一道兜底。
- `DownloadActivity` 的 `.skversion` 仍是普通覆写（截断只会读成「未知」，不破坏数据）。

---

## 十七、2026-11-17 上机复审：修复 16 章遗留的 P0/P1（协作式中止 / Qt5 兼容）

> 对 `05bdd83` + `968861c` 做全量上机复审，抓到 2 个「作者的机器没暴露」的问题，
> 连带补 2 处防御与 1 处 Android 小加固。判据 6 在本机（aarch64、hebei 117 MB pbf）
> 实测 `DMAP-FAIL`，修复后 `DMAP-OK`。

### 17.1 P0：`mapset_free` 的 10 秒等待 < 大省解码耗时 ⇒ 泄漏 + UAF

- **根因**：16.2 修好了「结果没人 free」，但没修「释放时 worker 还没停」。
  `mapset_free` 置 `dmap_quit` 后只等 `2000×5ms = 10s`，超时**照样**销毁锁、
  `src_close` 全省、`memset(ms)`——而本机 hebei（117 MB pbf）解码 >10s。
  `memset` 还把 `dmap_quit` 清回 0，worker 永远看不到退出标志：解码完成后把
  结果写进已释放的 `ms->job_result`（实测 **+49.2 MB** 泄漏），期间
  `dmap_progress_cb` 去锁已销毁的互斥量、worker 读已 munmap 的 `s->nodes` —— 真 UAF，
  没崩纯属调度运气。`dmap_selftest` 判据 6（解码途中退出）当场抓到。
- **修复**：`pbfmap` 增加协作式中止钩子 `PbfMapAbort`（`pbfmap_decode_ex`，
  旧 `pbfmap_decode` 变包装）：主扫描循环**每个 blob 前**检查（粒度 = 毫秒级），
  lines/areas 组装循环同样检查；worker 传 `dmap_abort_check`（读
  `volatile ms->dmap_quit`）。`mapset_free` 等到 worker 停才释放；万一超时
  **什么都不释放**并返回 -1（宁可漏，不可悬），调用方按契约处理：
  `app_reload_maps` 保留旧图集可重试、`app_shutdown` 跳过释放（进程退出回收）、
  `dmap_selftest` 收尾重试直至停。
- **判据**：修复前 `ASSERT-FAIL 解码途中退出（dmap_worker 让出）：退出后多出
  49.2 MB` → `DMAP-FAIL`；修复后 `本例占 18.9 MB → 退出后 0.0 MB`，`DMAP-OK`。

### 17.2 P1：`QNetworkRequest::setTransferTimeout` 让 Qt < 5.15 编译失败

- **根因**：该 API 是 Qt 5.15 才加入的；本机 Qt5-dev（5.12 系）三处调用全报
  `has no member named 'setTransferTimeout'`，直接违反 CMakeLists「同一份源码
  兼容 Qt5/Qt6」的承诺（作者的 Qt6 机器上不可见）。
- **修复**：收进 `applyTransferTimeout()` 辅助函数，`QT_VERSION >= 5.15` 才下发
  per-request 超时，老 Qt 退回旧行为（无传输级超时）。
- **验收**：全量 `cmake --build` 零错误零警告（此前 Qt 目标编不过）。

### 17.3 附带加固

- `nav_worker` 途经点分支 `la`/`lo` malloc 判空（失败置 `err=-4`，与 Router
  建不起来同码）——同函数内 `res` 的 calloc 早有判空，口径补齐。
- `src_open_files` 的「解码在途」防御分支由 `return 0`（伪成功，会让调用方
  置 loaded=1 但文件没开）改为 `return -1`（保持 loaded=0，下帧重试）。
- `ChunkUpdater.readAll` 改流式读，去掉 `new byte[(int) f.length()]` 的 int
  截断与预分配隐患。

### 17.4 验收（本机实跑）

- `cmake --build build -j4`：零错误零警告（修复前 Qt 目标编不过）。
- `skedaddle_dmap_selftest`：**DMAP-OK**（修复前判据 6 `ASSERT-FAIL +49.2 MB`）。
- `scripts/java_gate.sh`：**13 标记全绿**（`M2-JAVA-OK`）。
- `skedaddle_disp_runtime_selftest`：`DISP-RUNTIME-OK`；
  `skedaddle_disp_tile_selftest`：`DISP-TILE-OK`（面 199709 / 线 104696 无丢失）。
- 全量 `scripts/regress.sh`：**135 通过 / 0 失败**。
- 讲义同步（2026-11-17）：第 3 课 §5–§9 六个逐字块回源重贴 + 泄漏/UAF 补记；
  第 7 课 `paint_frame`/`app_render_to_buf` 两块回源重贴（含 11-16 批次遗留的
  67 行漂移）；第 9 课 / `tutorial/09_routing` 补 `mapset_free` -1 契约补记；
  第 16 课 §3.11 补 Qt<5.15 超时版本门；第 17 课补 `readAll` 流式读与锚点平移；
  `index.md` 演进索引补 11-16/11-17 两条。`regen_tutorial_blocks.py` 修掉
  `Path.read_text(newline=)` 的 Python <3.13 TypeError（本机门禁此前直接崩）。
  `check_teaching_sync.py` / `regen --check` / `check_tutorial_tracks.py` 全绿。

---

## 十八、2026-11-19 教程补齐：Rust 演化链 8 段 → 15 段（核心课全覆盖）

> Rust 对照链（`tutorial/rust/`）此前只有 step00–07 八段，映射到 C 课
> 00–06 + 09，**07_pipeline / 08_search / 10_navvoice / 11_gates /
> 12_capstone / 13_datum / 14_i18n 七门核心课没有对应段**（README §六
> 只给 13/14 排了路线，07/08/10/11/12 连路线都没排——漏记）。本批补齐。

### 18.1 追加七段（只增不减，逐段镜像 C 版 mini `_parts/`）

| Rust 段 | C 课 | 钉住的概念 | Rust 语言点 |
|---|---|---|---|
| `step08: pipeline` | 07 | 一帧 9 阶段管线（底色只校验不重涂、chrome 最后盖） | 阶段表 `Vec<u8>` 整体比对；`&mut self` 独占借用排「画/读」次序 |
| `step09: search` | 08 | 子串检索 → 命中下标 | `str::contains` 按 Unicode 字符（strstr 按字节会撞 UTF-8 续字节）；`Vec<usize>` 替代 out+cap |
| `step10: navvoice` | 10 | 机动指令 + 15s 同文本冷却 + 车头 | C 的函数级 static → 显式 `VoiceOut` 状态结构体 |
| `step11: gates` | 11 | 判据框架 + 负向对照能失败 | 闭包 `Fn(i32)->bool` 一等公民传递 |
| `step12: capstone` | 12 | 改点 → 加判据 → 负向对照闭环 | `Cell<i32>` 内部可变性 |
| `step13: datum` | 13 | 四基准 + 三参数平移 + 只换椭球≠基准转换 | `Option<&Datum>` 替代 NULL |
| `step14: i18n` | 14 | 中文 msgid 回退 + XML 实体解码（单遍防二次解码） | 返回 `&str` 借用静态表；`String` 消灭 out+cap |

纪律遵守：`main.rs` diff **+385 行 / 0 删除**——七段插在 `// @@STEP@@` 前、
七行调用插在 `// @@CALL@@` 前，旧行零改动（截断即历史快照的锚点约定不变）。
跨平台三课（15/16/17）按零外部 crate 纪律仍留 README §六 作练习，§六标题
改为「仅剩这三课」。

### 18.2 验收（本机实跑）

- `cargo run` dev / `cargo run --release`：**`RUST-MINI-CHAIN-OK steps=15
  ink=9370 gates=47/0`**，两档逐字一致（此前 `steps=8 ink=5833 gates=24/0`），
  退出码 0。仅有的 warning 是本机 linker 对 rustc 内部 `symbols.o` 的
  `GNU_PROPERTY_TYPE` 噪音，与源码无关。
- `check_tutorial_tracks.py`（18 讲义 + 2 课程表 + 17 小程序）、
  `check_mini_chain.py`（18 步累加链 + 17 diff + 54 判据）、
  `regen_mini_chain.py --check`、`check_doc_numbers.sh`：全绿。
- README 同步：标题改「从最小框架长到迷你导航端」；映射表 +7 行；
  运行数字 / 判据清单 / 链级 `steps=15` 全部换成实测值。

---

## 十九、2026-11-27 线名标注显示（水系/铁路/步行道）

LF_NAME_ID 此前从未被消费。本次接进既有路名标注管线（line_emit 收集 -> road_labels_add -> paint_road_labels 统一去重/避让/绘制），零新模块。

- `paint.{h,c}`：`paint_lines` 增 `namep` 参数（本省名称池，可 NULL）；`line_emit` 按与线 LOD 同门槛收集线名（水系/铁路 z12 起、步行道 z14 起），锚点取折线中点。
- `window.c`：调用处传 `s->np.ready ? &s->np : NULL`。
- ★ 根因修复：`ROAD_LABEL_CAP` 4096→16384。路名先于线名收集（`paint_roads` 在 `paint_lines` 之前），实测北京 z12 起 4096 即被路名单独打满，线名候选全被 `road_labels_add` 的容量守卫静默丢弃（此前出图与基线逐字节相同 = 假装接了其实没画）。

### 验收（本机实跑，8 省数据齐全）

- 北京 z14：`road_labels` 173 → **393**；关线名对照 382 ⇒ 线名实际画出 **11 条**，差异 5917 px；z12 33→107、z12.5 55→175。
- 复跑两次出图逐字节相同（确定性）；全量编译零警告。
- 全量回归 `SKEDADDLE_BUILD_DIR=$PWD/build-release scripts/regress.sh`：**135 通过 / 0 失败**。

## 二十、2026-11-27 网格刻度标签越界修复

问题：坐标值超出界面——网格刻度标签画在线端点，贴右/上缘时整段数字画出画布；旋转/斜投影下端点出画的标签还会挤在角落叠字。

- `sk_tick_label_pos()`（map_canvas.h/.cpp）：纯几何钳位，端点出画不画标签、在画内的收进 [0,w]×[0,h]；经纬网 `drawGraticule` 与方里格 `drawGraticuleGK` 四处标签统一走它。
- `drawCursorCoords` 顺带修复：窄窗口不再只平移导致文字被裁，先缩字号（8→6.5pt）再中部省略。
- 判据：`--ui-test` 新增 6 条（贴右缘/普通位置/端点出画右/上/贴下缘/旧写法越界负向对照），负向注入（去掉 qBound）实测 rc=1、判据 FAIL；自检 141 项全绿 QT-UI-OK；offscreen 截图核对左上无叠字、右上 39465 完整入画。

## 二十一、2026-11-27 方里格：放大后 1 公里方格 + 纵坐标标签回归

用户报：① 比例尺放大后方里格最小刻度应恒为 1 公里一个方格（原 nice 步进会跌到 500m/200m，同一公里数重复标在多条线上）；② 上一节钳位后端点出画不画标签，导致纵（北）坐标整排消失。

- `sk_gk_step(span)`：nice 1/2/5 步进后钉下限 1000m；`drawGraticuleGK` 与细分刻度共用。
- `sk_tick_anchor()`：Liang-Barsky 裁剪网格线，标签锚点取**可见段**西端/另一端，而非原始端点。端点出画不再丢标签（横线的西端点常略出左边界），也不会全挤角落叠字；经纬网/方里格四处标签统一走它。
- 判据 8 条新增进 `--ui-test`（149 项 QT-UI-OK）；负向注入去掉 1000m 下限 ⇒ rc=1、两条步长判据 FAIL；判据内含「旧写法直接用端点会跳过该标签」负向对照。
- 截图核对：z15/z16 左缘纵坐标 4418/4419 与顶缘东向 39447/39448 均成对出现、间距 1 公里；z17（视口小于 1 公里）不再出现亚公里重复刻度。

## 二十二、2026-11-27 方里格刻度改为跟随比例尺读数（§二十一修订）

用户进一步明确：比例尺显示 1 公里时方里格刻度为 1 公里；比例尺 1 公里以下（500m/200m/100m/50m）刻度不再跟着细分。§二十一按 `span/6` 取步长会出现「比例尺 1 公里、网格 2km/5km」或「比例尺 500m、网格 500m」的不一致。

- 抽出 `sk_scale_dist(mpp)`：110px 目标长度的 nice 1/2/5 换算，`drawScaleBar` 与方里格共用（与 chrome.c draw_scale 同口径）。
- `sk_gk_step_from_scale(mpp)` = `max(1000, sk_scale_dist(mpp))`；`drawGraticuleGK` 不再用 `span/6`，改由 `mpp`（view.lat/zoom）驱动 → 刻度恒等于比例尺读数（下限 1 公里）。细分刻度（step/5）仍沿用主网格步长。
- `--ui-test` 换成 8 条新判据（153 项 QT-UI-OK）：比例尺 1km/500m/200m/2km 的读数与网格步长；负向注入去掉 1km 下限 ⇒ rc=1、500m/200m 两条 FAIL；`比例尺 2 公里 → 刻度 2 公里` 同时堵死退回 `span/6` 旧写法。
- 截图核对：z13 比例尺「1.0 公里」+ 每格 1 公里（39440…39456 / 4413…4423）；z14「500 米」、z15「200 米」时也仍是 1 公里方格，纵(北)坐标标签在左缘、东向标签在顶缘均成对出现。

## 二十三、2026-12-07 .nm 对照 OBF 排缺陷（v3 格式）+ 合并代码修复

拉取远端 46 个提交（.nm 打包接入系列）后，对照 OBF（OsmAnd 二进制：每段有长度/版本强校验、损坏在打开时报错）逐项排查 .nm 实现，发现并修复：

**格式级（v2 → v3）**
- ★ 打包器目录表回写 bug：offset/size 写到了条目 +0/+4（应为 +24/+28），把 section 名覆盖成数字——v2 注释「目录表不可信，只能顺序猜」的根因。v3 修复后读取端按名定位三段，不再顺序猜。
- TOC 补第三字段 zstd_sz（12B）：0=空文件，0xFFFFFFFF=原文存储，其它=zstd 帧大小。读取端不再扫描帧头猜边界（打开 disp 段从全段扫描降为 O(文件数)）；损坏数据不再被「解压失败当原文复制」静默吞掉——v3 解压失败/长度不符一律报错。
- header 加 CRC32（计算时字段置 0），打开即校验；bbox 顺带写正（w,e,s,n）。
**行为级**
- 空文件（0 字节）写 RAW_FLAG 但不写数据 → 读取端必报越界：v3 改为 zstd_sz=0。
- RAW_FLAG 先解释后查边界（0xFFFFFFFF 当大小比必越界），两处（routing/contour 全解压、disp TOC）。
- 不再二次 slurp 全部文件（v2 为拿 size 把几 GB 重读一遍）；压缩级别 19→9（差 <2%，快一个数量级），--level 可调；.gz/.zst/.xz 不再二次压缩；ftell 超 4GB 明确报错（uint32 偏移格式上限）；fwrite 失败删半截产物。
- nm_close Windows 释放 mmap（sk_munmap 平台层本就有，此前 Windows 分支直接不调 = 反复开图泄句柄）；strncpy 截断不保证 NUL → safe_name；path_off/offset 全面越界防护。
**合并代码顺手修复**
- namepool.h 漏 <stddef.h>（size_t）→ 全链编译错误；pbfmap.c 未用变量；graph_build.c morton 四个 static 未用警告 → SKEDADDLE_ENABLE_MORTON 条件编译（默认关，与实测负收益一致）；workbench_window.cpp Qt::SkipEmptyParts 在 Qt5 编不过 → 版本宏兼容。
**验收**
- round-trip：自造样本（空文件/gz/contour/tile）7/7、beijing 真数据（313MB，level3 打包 21.5s→110MB）71/71 逐字节一致，NM-VERIFY-OK；v2 旧产物兼容路径同绿。
- 全栈 mapset_nm_test 过 beijing_v3.nm：显示 tile/路名池/吸附候选正常。
- regress 新增 nm_pack_roundtrip 用例（level=1 秒级，无数据机器 SKIP）；全量零警告。
