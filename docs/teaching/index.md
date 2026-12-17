# Skedaddle 分课教程 · 总索引

> 本目录是 [`../teaching-plan.md`](../teaching-plan.md) 的**逐课展开版**：每一课单独成文件，统一按
> **① 教学目的 → ② 功能构成 → ③ 怎么实现 → ④ 与其他功能的联系** 四段式详述，并附课堂演示 / 练习 / 验收。
> 所有代码事实均来自 `src/` 真实源码：**第 7 课已于 2026-11-12 按当前源码重贴**；
> 其余各课的「完整体逐字」代码块是 2026-11-07 的教学基线快照（第 3 课 §5 为
> 2026-11-17 回源版），之后新增/改动的模块见文末「源码演进索引」（已更新至
> 2026-12-17），遇到行号对不上时一律以 `src/` 为准。
>
> **两段式实现顺序（2026-11-06 起）**：**先核心代码（第 0–14 课），最后跨平台代码（第 15–17 课）**。
> 核心段是平台无关的 C 核心与其工程化配套，段内按程序运行流程排；跨平台段是平台抽象层
> （`utils/plat`）、Qt 桌面前端（`ui_qt`）、Android 原生 JNI App（`android/`）三个"换壳不换核心"的落点，
> 统一放到最后实现 —— 核心一旦跑通，换壳不该再动核心一行。
> 分类标签写在每篇讲义 H1 下方（`> 分类：核心代码 / 跨平台代码`），由
> [`scripts/check_tutorial_tracks.py`](../../scripts/check_tutorial_tracks.py) 守一致性。
>
> **编号约定（与 `tutorial/` 对齐）**：讲义与 `tutorial/NN_xxx` 小程序**同号对应**——
> `00_overview` ↔ `tutorial/00_minimal`（概念总览 / 最小框架动手热身），
> `01_coords` ↔ `tutorial/01_coords`，……，`11_gates` ↔ `tutorial/11_gates`，
> `12_capstone` ↔ `tutorial/12_capstone`，`13_datum` ↔ `tutorial/13_datum`，
> `14_i18n` ↔ `tutorial/14_i18n`，`15_platform` ↔ `tutorial/15_platform`，
> `16_qt` ↔ `tutorial/16_qt`。读源码式讲义看"为什么这么写"，配套小程序看"怎么跑起来"。
> **第 17 课是唯一例外**：以真实 `android/` 产品工程为配套（需 NDK / Gradle），不提供 `tutorial/17_android` 小程序。
>
> **演化链（2026-11-06 新增，第 3 份资料）**：讲义是「最终源码导读」、`tutorial/NN_*` 是「可独立编译的单课小程序」，
> 两者都**不是**同一份代码逐步长大。要看「从最小框架开始 → 逐课累加 → 最后对上 `src/`」，走
> [`tutorial/mini/README.md`](../../tutorial/mini/README.md)：18 个连续快照 + 17 个相邻 diff，
> 末课 [`MAP.md`](../../tutorial/mini/MAP.md) 给 `mini/ ↔ src/` 逐模块合流对照。
> 「只增不减」由 [`scripts/check_mini_chain.py`](../../scripts/check_mini_chain.py) 逐行验收。

**课程总览与程序运行流程图见 [`00_overview.md`](00_overview.md)（第 0 课）——建议从这里开始读。**

## 课程表（先核心代码，最后跨平台；编号 00–17）

| 文件 | 课次 | 分类 | 主题 | 配套 `tutorial/` |
|---|---|---|---|---|
| [00_overview.md](00_overview.md) | 0 | 核心代码 | 课程总览与程序运行流程（含运行流程图） | `00_minimal` |
| [01_coords.md](01_coords.md) | 1 | 核心代码 | 坐标系与大地基准 | `01_coords` |
| [02_pbf.md](02_pbf.md) | 2 | 核心代码 | PBF 流式解析 | `02_pbf` |
| [03_binary.md](03_binary.md) | 3 | 核心代码 | 自描述二进制与图集 | `03_binary` |
| [04_graph.md](04_graph.md) | 4 | 核心代码 | 建图：PBF→路网 | `04_graph` |
| [05_viewport.md](05_viewport.md) | 5 | 核心代码 | 视口、投影与瓦片键 | `05_viewport` |
| [06_raster.md](06_raster.md) | 6 | 核心代码 | 软件光栅与性能旋钮 | `06_raster` |
| [07_pipeline.md](07_pipeline.md) | 7 | 核心代码 | 渲染管线编排（含标注层：缓存 / 分级 / 字形 / 显示开关） | `07_pipeline` |
| [08_search.md](08_search.md) | 8 | 核心代码 | 地名搜索 | `08_search` |
| [09_routing.md](09_routing.md) | 9 | 核心代码 | 跨省路由算法 | `09_routing` |
| [10_navvoice.md](10_navvoice.md) | 10 | 核心代码 | 导航层与语音 | `10_navvoice` |
| [11_gates.md](11_gates.md) | 11 | 核心代码 | 架构纪律与验收门禁 | `11_gates` |
| [12_capstone.md](12_capstone.md) | 12 | 核心代码 | 综合项目（改一个点 + 加一条判据） | `12_capstone` |
| [13_datum.md](13_datum.md) | 13 | 核心代码 | 坐标系基准（datum）：为什么只换椭球等于没转换 | `13_datum` |
| [14_i18n.md](14_i18n.md) | 14 | 核心代码 | 极简多语言（i18n）：为什么中文是 msgid 是安全的 | `14_i18n` |
| [15_platform.md](15_platform.md) | 15 | 跨平台代码 | 平台抽象层 | `15_platform` |
| [16_qt.md](16_qt.md) | 16 | 跨平台代码 | Qt 前端与边界（含无边框窗口、Qt5/Qt6 兼容） | `16_qt` |
| [17_android.md](17_android.md) | 17 | 跨平台代码 | Android 原生 JNI App：把同一个 C 核心搬进手机 | `android/ 真实工程（无 `tutorial/` 小程序）` |

> 表中第 0–14 课为**核心代码**、第 15–17 课为**跨平台代码**；这就是本教程的实现顺序。
> 运行流程图（第 0 课 §③）描述的是"程序怎么跑"，课程表描述的是"人怎么把它实现出来"，
> 两者刻意不同：Qt 入口在运行时是第一环，在实现时是最后一段。

## 阅读建议

- **实现顺序 = 课程表顺序**：先核心代码 00–14（底座 → 数据生产 → 每帧渲染 → 用户交互 → 门禁 / 综合 / 进阶专题），
  **最后**跨平台 15–17（平台抽象层 → Qt 桌面前端 → Android App）。
- 每课的"④ 与其他功能的联系"标了上游 / 下游，对照第 0 课的流程图一起读，能串起完整链路。
- 每课都可在 `tutorial/NN_xxx/` 找到同号、可独立编译运行的小程序（第 17 课除外），建议"先读源码讲义、再跑小程序"。
- 第 17 课是「第二个前端」：与 `16_qt` 并列，C 核心一行未改；动手环节就是 `android/` 工程的编译与部署，命令见 [`../android.md`](../android.md)。
- 环境搭建与构建命令见 [`../teaching-plan.md`](../teaching-plan.md) 的「一、环境搭建」。
- **讲义里的「完整体，逐字」代码块**：第 16 课 `main_window.*` 与第 11 课内嵌 `regress.sh` 由
  [`scripts/regen_tutorial_blocks.py`](../../scripts/regen_tutorial_blocks.py) 从当前源码生成（改完源码跑一次，
  用 `--check` 确认没有过期副本）；**其余各课是手工维护**，第 7 课已于 2026-11-12 回源重贴
  （`paint_frame` / 白描边两个逐字块 + 全篇行号 + 新增「源码演进补记」），其他课改动源码后须回源核对。
- 改完讲义编号 / 分类，跑 `python3 scripts/check_tutorial_tracks.py` 确认两段式分类与编号一致；跑 `bash scripts/check_doc_numbers.sh` 确认 H1 编号与文件名一致。
- **源码改了要回源同步手工讲义**：`python3 scripts/check_teaching_sync.py` 守第 7 课两个「完整体逐字」块、功能构成表的行号区间与「源码演进补记」；`--self-test` 用 3 类注入破坏证明它能失败。与演化链门禁一样未接 `regress.sh`。
- **要看代码怎么一课课长大**：`tutorial/mini/` 是第 3 份资料（18 个连续快照，每步都能编译跑出 BMP）；
  改完 `_parts/` 跑 `python3 scripts/regen_mini_chain.py` 重新生成，再用 `python3 scripts/check_mini_chain.py`
  验收累加不变量（含 `--self-test` 的 5 类负向对照）。该门禁与 `check_tutorial_tracks.py` 一样未接进 `regress.sh`。

## 源码演进索引（2026-11-10 / 11-11 / 11-15 / 11-16 / 11-17 / 11-18~12-17）

> 讲义主线定稿于 2026-11-07。以下提交给 `src/` 带来的新模块，按
> 「功能 → 真实源码 → 相关课次」列出；这些课次正文仍以 11-07 基线讲原理，
> 想看当前实现请直接跳到对应文件。第 7 课 §六 有展开说明。

- **渲染分带并行（11-10）**：`src/render/band.{c,h}`、`paint.c` 的
  `paint_areas_banded` / `paint_lines_banded` / `paint_roads_banded`、环境变量
  `SKEDADDLE_BANDS` → 第 6 课、第 7 课 §六.1。
- **标注命令列表并行（11-10）**：`labels.c` 的 `LabelCmd` / `lcmd_push` / `label_task` /
  `label_flush`，`font.c` 的 `font_warm_text` / `font_vbox` → 第 7 课 §6.4、§六.2。
- **面要素 LOD 设置项（11-10）**：`paint_set_area_dot_px()`、settings 的 `lod_area` → 第 6 课、第 7 课 §六.1。
- **POI 四件套（11-10）**：`poi_source` / `sub` 列 / `poi_radius_for_zoom()` /
  `products/poi_ext.csv` → 第 7 课 §6.5、§六.3，第 8 课。
- **路线偏好与 ETA 接口（11-11）**：`src/route/cost.c` 的 `edge_cost_pref()`、
  `navsim_set_eta_calibrator()` → 第 9 课。
- **门牌级搜索（11-11）**：`tools/places_build.c` 的 `kind 14`、`search_normalize_addr()` → 第 8 课。
- **测速告警（11-11）**：独立 `alarm` 表、`label_cache_query_alarms()`、`voice_*_ex()` → 第 10 课、第 7 课 §六.4。
- **车头朝上（11-11）**：`map_view.c` 四个投影接口 + `paint_nav_car()`、
  `tools/mapview_selftest.c`、`--rot=<度>` → 第 5 课、第 7 课 §六.4。
- **外部 POI / 新地图可检索（11-11）**：`search_add_external()`、`tests/xintu.osm.pbf` → 第 8 课。
- **验收口径（11-11/12）**：`scripts/regress.sh` 新增 5 条用例并支持 `SKEDADDLE_BUILD_DIR`
  → 第 11 课（内嵌全文已由生成器同步；旧的「87/0」不再代表当前用例集）。
- **2026-11-15 生产化修复批次**：二进制加载器语义校验（`namepool.c` / `mapset.c` / `lmtable.c` / `revidx.c`）、
  `Router`/`MapSet` 生命周期与算路期间冻结 `mapset_set_view`（`window.c`）、Windows 路径与 `SkDir`
  （`cost.c` / `window.c`）、`maxspeed` mph/knots 与省 slug（`road_tags.c` / `coverage.c`）、
  Android 清单 id 白名单与 APK sha256（`Manifests.java` / `UpdateChecker.java`）。
  C 教程落点：第 3、4、9、11、15、16 课；Rust 对照见 `tutorial/rust/README.md` §七。
- **2026-11-16 显示层防漏批次**：PBF 解码产物字节账 `pbfmap_live_bytes()` 与
  `dmap_worker` 让出 / `mapset_free` / `src_close` 三处"没人 free"出口、
  `src_unload` 返回值契约与 `unload_pending` 推迟卸载、算路请求 `NavReq` 快照化
  （`window.c` / `route.c`）、Android `AtomicCommit` 原子提交与实收字节数校验
  （`Downloader.java`）、Qt 下载窗三态 `RegionState`。
  落点：第 3 课（两条补记）、第 9 课（Router 独占补记）、第 11 课（判据 5/6）、
  第 16 课 §3.11、第 17 课。
- **2026-11-17 上机复审批次**：`pbfmap_decode_ex()` 协作式中止（每 blob 检查）与
  `mapset_free()` 的 -1 契约（超时不释放）、`dmap_quit` 改 `volatile`、
  `src_open_files` 防御分支改回 -1、`nav_worker` 途经点 malloc 判空（`window.c`）、
  `QNetworkRequest::setTransferTimeout` 的 Qt 5.15 版本门（`applyTransferTimeout`）、
  `ChunkUpdater.readAll` 流式读。
  落点：第 3 课（补记 + §5–§9 回源重贴）、第 9 课（生命周期补记）、
  第 16 课 §3.11、第 17 课。

### 2026-11-18 ~ 12-17：.nm 单文件化 + 显示层异步 + 导航健壮性

> 11-18 之后进入了「.nm 单文件图集」「显示层后台异步化」「双 worker 并行解码」
> 「轨迹/路线感知预取」四条主线，共 80+ 提交。核心数据结构 `MapSrc`/`MapSet`
> 与第 3 课 §5 的「完整体逐字」快照（2026-11-17 回源版）已显著分叉——
> **读源码时一律以 `src/map/mapset.h` 当前定义为准**，讲义快照仅作教学基线。

- **.nm 单文件化（11-18 ~ 12-07）**：把多省目录（nodes.bin/edges.bin/… 二十几个
  文件）打包成单文件 `<省名>.nm`。新增 `src/map/nm_read.{c,h}`（解压 / TOC /
  按需 pread）、`tools/skedaddle_nm_pack.c`（目录→.nm）；`.nm` 内含
  routing / disp / contour / address 四段，routing 段 zstd 压缩（212MB→53MB）、
  大 rev.bin 走 ZSTD_DStream 流式解压（峰值 212MB→64KB）、整文件 mmap 改按需
  pread（峰值 360MB→230MB）。`MapSrc.nm` 非空即 .nm 模式（目录模式作 fallback）。
  `.nm v3` 加第 4 段 address（内嵌 sqlite 地名库），`mapset_addr_image()` 懒合并
  全国镜像、`mapset_addr_open_image()` sqlite3_deserialize 只读连接。
  落点：第 3 课（§5 快照失效，见该课补记）、第 4 课（nodes v4 拆 osm_ids.bin）、
  第 8 课（内嵌地名库）。

- **显示层后台异步化（12-11 ~ 12-13）**：首次交互（滚轮/缩放）后置
  `async_display=1`，视口新进省的 `src_load_display` 不再在主线程同步解压，
  改由 `dmap_worker` 异步消费 `.nm` disp 段；首帧/离屏审计仍走同步路径不变更
  既有基线。`.nm` disp 段解压接 abort 钩子（步骤间检查，`src_load_display_nm`
  签名加 `nm_abort_fn`）。
  落点：第 3 课（后台解码线程段已从单 worker 变双 worker）、第 7 课（显示层
  「解码中 NN%」占位）。

- **双 worker 并行解码 + 时序修复（12-13 ~ 12-17）**：
  - 解码槽位从单槽（`job_prov` 单 int）扩成双槽数组 `job_prov[MS_WORKER_CAP]`
    （`MS_WORKER_CAP=2`），配套 `job_done/job_done_prov/job_ok/job_kind/job_active/
    job_result/job_nm` 全部数组化；`job_active[]` 防双 worker 抢同一槽。
  - `dmap_stopped` 从 bool 改计数器（每 worker 退出 +1，`mapset_free` 等
    `== MS_WORKER_CAP`，避免第一个 worker 退出后第二个还在 `memfile_finish`
    时提前释放引发 UAF）。
  - worker 锁内拷贝省份身份字段（`s->nm` / `s->name` / `s->nodes` / `s->osm_ids`）
    到局部变量再出锁，避免主线程 `src_close` 释放 `s->nm` 后悬垂引用。
  - `unload_pending` 在 PBF 异步省解码路径漏设（`acb44bc`）；
    NM 解压超时 30s 兜底 + 拖动状态复位（`452d9f2`）；
    nav OOM 路径锁死（`0446470`）。
  落点：第 3 课 §5 快照与 dmap_worker 段。

- **轨迹 / 路线感知预取（12-13）**：`MapSet` 新增 `traj_latlon[32]` / `traj_ms[32]`
  环形缓冲（`MS_TRAJ_CAP=16`），`set_view_prefetch` 记录每帧视口中心 + 时间戳，
  取最近 4 帧拟合速度向量（度/ms），把速度换算成「屏/ms」补偿进 ahead
  （每 0.001 屏/ms 加 0.5 屏前方，钳 0.5~3.0）；无方向时自动从速度向量
  反推 heading 调本函数自身递归。新增 `mapset_set_route_samples()`（`MS_ROUTE_SAMPLES=32`）
  沿路线每 N km 一个采样点，`set_view_prefetch` 把这些点 ±0.2° bbox 合并进展开视口，
  让前方路网提前进解码队列。
  落点：第 5 课（视口/预取）、第 9 课（沿路线预取）、第 10 课（导航期预取）。

- **自适应 tile 范围（12-13）**：`MapSrc` 新增 `data_bbox[4]` + `data_bbox_valid`，
  `src_open_files` 从 `tiles.bin` 扫描实际有边数据的外接矩形（e7），`set_view`
  用它代替省地理 bbox 做相交判定，避免省界山区/海域空 tile 被误判「盖到了」。
  落点：第 3 课 §5（`MapSrc` 新字段）、第 5 课（视口相交判定）。

- **渲染细节分级（12-13 / 11-27）**：按视口跨度分三档——
  视口跨度 >200km 世界底图（省界轮廓 / 灰色底图，关铁路水系线）、
  50~200km 中等（主干路 + 面要素）、<50km 城区细节（支路 + 路名 + POI）；
  `paint.c` 的 `paint_frame` 按 km 跨度选档；低 zoom 灰色/蓝色交叉线铺满全屏
  的老问题（`ea93b68`，z<14 不画铁路/水系线）。
  落点：第 6 课（性能旋钮）、第 7 课（细节分级）。

- **线要素名称标注（11-27）**：水系 / 铁路 / 步行道线要素接入路名标注管线，
  与道路名共用 `labels.c` 的 bbox 跨度比 + zoom 差判据；门牌（kind 14）从
  「只进搜索永不画」放开为 z17+ 可显示。
  落点：第 7 课 §6.4（标注层）、第 8 课（门牌级搜索）。

- **按移动方向预取 + 无图区直达下载（11-25 前后）**：`MapPrefetch` 三参数
  （ahead/behind/side）替代旧「四周各扩 50%」对称边距，`window.c` /
  `main_window.cpp` 把拖动方向 / 车速喂给 `mapset_set_view_prefetch`；
  浏览到无图区直开 Qt 下载窗并预选省。
  落点：第 5 课、第 16 课（Qt 边界）。

- **GNSS 自动探测（11-25 ~ 11-27）**：启动时 60s 重探兜底（最多 3 轮）自动探测
  串口 / 蓝牙 SPP GPS 源；GSV 按 PRN 号段反推多星座着色。
  落点：第 10 课（导航层 / 语音之外的输入侧）。

- **国际基准 11 个 + i18n（11-26）**：新增 ITRF2020 / ETRS89 / NAD83(2011) /
  JGD2000 / JGD2011 / OSGB36 / GDA2020 / SIRGAS2000 / AFREF / GDM2000 /
  CGCS2000(2025 历元) 及中文名；坐标系收进「设置」菜单。
  落点：第 13 课（datum）、第 14 课（i18n）。

- **Peak / 交付工程化（11-24 ~ 12-15）**：Piper TTS C++ 嵌入源码
  （piper.cpp/hpp + json.hpp, MIT）+ CMake 可选编译骨架（有依赖时编译，
  否则回退 subprocess）；ARM64 Piper TTS 部署脚本；workbench 加第 5 个 Tab
  「打包成 .nm」。
  落点：第 10 课（语音）、第 16 课（Qt 前端）。

- **判据升级（12-17）**：`tools/dmap_selftest.c` 泄漏检查从 NOTE 改硬断言
  （`fcff294`）——之前是「打印 warning 但照样过」，现在 `pbfmap_live_bytes()`
  不归零直接 `DMAP-FAIL`。
  落点：第 11 课（判据口径）。
