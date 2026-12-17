#ifndef SKEDADDLE_MAPSET_H
#define SKEDADDLE_MAPSET_H

#include "map/binfmt.h"
#include "map/pbfmap.h"
#include "map/namepool.h"   /* NamePool / name_pool_open·close：省名池与车道名池（PLAN.md §53 R1 下沉至此） */
#include "map/nm_read.h"    /* NmMap：.nm 单文件格式句柄 */
#include "utils/plat.h"     /* SkMutex：后台解码线程的锁 */

/* 多省图集：一次加载 products/graph 下的所有省，渲染时按 bbox 裁剪。
 *
 * 为什么按省分片而不是把 8 省合成一张 CSR：跨文件去重需要 5000 万级
 * osmid→全局下标的外排序，而且路由合并是阶段 8 的事；先让"看到跨省
 * 连续的地图"成立，显示层各省独立 mmap、独立裁剪就够了。相邻省
 * （北京/河北）边界上同一条 OSM way 会两边各画一次，完全重合、
 * 软渲染无 alpha 叠加，视觉无差异。
 *
 * 加载端校验也在这里做（此前欠着）：每个省的 nodes/edges 过
 * nmbin_check（magic/版本/尺寸自洽），不过的省跳过并警告——
 * 宁可少一个省，也不要静默画错图。
 */

/* P3：disp.idx 里的单个显示 tile 解压缓存。
 * 以前每次视口相交 tile 集合变化，都把集合内**所有** tile 重新 zstd 解压；
 * 平移一格就重解几十 MB。这里按 (c,r) 缓存已解出的记录区（不含
 * NAVMBIN 头），LRU 淘汰，重建拼接缓冲时直接 memcpy + 重基 ref_off。 */
typedef struct {
    int32_t   c, r;
    uint64_t  used;        /* LRU 时间戳，越大越新 */
    uint8_t  *areas;       /* na * SK_AREA_BYTES，可为 NULL */
    uint8_t  *lines;       /* nl * SK_LINE_BYTES，可为 NULL */
    uint8_t  *poly;        /* np * 4，可为 NULL */
    uint32_t  na, nl, np;
    size_t    bytes;       /* 该条缓存占用的总字节数 */
} MapDispTile;

typedef struct {
    char      name[64];      /* 目录名（省名） */
    char      dir[4096];     /* 省目录绝对路径：派生文件（rev.bin 等）要按它找 */
    NMBinFile nodes, edges;
    NMBinFile osm_ids;                  /* v4：osm_id 独立文件（可选，旧版无则从 nodes 内嵌读） */
    NMBinFile restrictions;             /* 转向限制（可选，阶段 8 路由用） */
    int       has_restr;
    NMBinFile lines, areas, polyrefs;   /* 显示层三要素缓冲：disp tile 拼接或 PBF
                                         * 解码的手 malloc 缓冲（mapped=0），
                                         * 不再从整省 nmbin 打开 */
    int       has_features;             /* 显示层已就绪（disp tile 拼接或 PBF
                                         * 解码完毕）才为 1 */
    /* ---- 等高线（SRTM 生成，可选）----
     * 三件套与 lines/areas 平级：contours.bin（记录，类 lines）+ contour_polyrefs.bin
     * （u32 顶点下标序列）+ contour_pts.bin（独立顶点池 lat/lon e7）。
     * 不进 OSM 导入管线，由 skedaddle_gen_contours 直接产出；与 disp tile 无关（整省一份）。 */
    NMBinFile contours, contour_polyrefs, contour_pts;
    int       has_contours;             /* 三者齐备才为 1 */
    int32_t  *contour_bbox;            /* 等高线缓存（paint_contours 懒填，nc*4 个 i32） */
    /* ★ 显示层的"来源"：0 = 从 disp tile 拼接（默认）；1 = 从 PBF 运行时解码。
     * 两种模式下 lines/areas/polyrefs 的内容**逐字节相同**（8 省实测），
     * 所以渲染端不区分，只看 has_features。整省三件套的 nmbin 读取已断根。 */
    int       dmap_from_pbf;
    int       pbf_display_mode;  /* 1 = 本省走 PBF 显示层（默认走 disp tile 拼接） */
    PbfMap    dmap;                     /* 从 PBF 解码出的显示层（内存缓冲） */
    uint64_t  dmap_used;                /* LRU 时间戳（越大越新） */
    int       dmap_inflight;  /* 后台解码进行中：src_unload 不得卸 nodes 映射 */
    int       unload_pending; /* 视口已离开但解码在途：src_unload 被推迟，解码结束
                               * 后由 mapset_publish_display 补卸（2026-11-16）。
                               * ★ 只有它被置 1 时 loaded 才允许与"文件还没关"共存：
                               *   loaded=1 表示"文件确实还映射着"，与 dmap_inflight
                               *   无关；旧代码在这里把 loaded 置 0 才引出重复 mmap。 */
    int       dmap_failed;    /* 该省 PBF 解码失败：重载前不再重试 */
    int       dmap_progress;  /* 0..100，后台解码实时进度（dmap_inflight/排队期间有效） */
    NMBinFile tiles, edgelist;          /* 空间索引（可选） */
    int       has_tiles;
    /* 轻量探针：只解压 tiles.bin（不含 edgelist），启动时就用它判断某省
     * 在当前视口/查询点附近到底有没有边，避免 bbox 重叠就把整省 routing
     * 解开。tiles.bin 很小（北京 29KB / 河北 274KB），常驻可接受。
     * has_tiles_probe=0 时所有判定退回 bbox（旧行为）。 */
    NMBinFile tiles_probe;
    int       has_tiles_probe;
    /* 自适应 tile（2026-12-13）：从 tiles.bin 扫描实际有边数据的 tile，
     * 计算出有数据范围的外接矩形（e7）。用这个代替省地理 bbox 做相交判定，
     * 避免省界山区/海域的空 tile 区域被误判为"盖到了"。
     * data_bbox_valid=0 时退回 s->bbox（旧行为）。 */
    int32_t   data_bbox[4];
    int       data_bbox_valid;
    int       loaded;       /* 兼容旧判断 = display_loaded || routing_loaded。
                             * 新代码请用下面两个细分标志：
                             * - display_loaded：浏览渲染所需的 nodes/edges/
                             *   tiles/edgelist/names/disp 已就绪；
                             * - routing_loaded：算路附加段（restrictions/lanes/
                             *   rev 等）也已就绪。
                             * 卸载只清标志、保留 name/dir/bbox/dup_of，省份下标恒定。 */
    int       display_loaded;
    int       routing_loaded;
    int       dup_of;       /* >=0：本省数据被 srcs[dup_of] 完全包含（同一份
                             * OSM 数据被多边形裁切时的常见结果，实测
                             * 北京/天津 ⊂ 河北 100%）。路由缝合时跳过本省的
                             * 副本——留着只会让每个路口被展开两次。
                             * 渲染不受影响（那边有按 OSM id 的去重）。 */
    int32_t   bbox[4];      /* e7: lat0 lon0 lat1 lon1，来自 manifest；
                             * 旧目录没有 manifest 时置为全域（不做裁剪） */
    NamePool  np;           /* 该省的路名池（names.bin） */
    NMBinFile lanes;        /* 每条边的车道转向串 id（lanes.bin，可选） */
    NamePool  lnp;          /* 车道转向串池（lane_names.bin，可选） */
    int       has_lanes;    /* lanes.bin + lane_names.bin 齐备 */
    int32_t  *area_bbox;    /* 面缓存（paint_areas 懒填，na*4 个 i32） */
    int32_t  *line_bbox;    /* 线缓存（paint_lines 懒填，nl*4 个 i32）。
                             * 线要素没有 tile 索引，缺了它每帧要白投影 10 万条线
                             * 的全部顶点——实测占 z14 一帧的 75%。 */

    /* ---- 显示层分 tile（运行时按需加载，只 mmap 视口内 tile）----
     * has_disp_tiles：本省有 disp.idx（抽取期已切好）。有则**不走**整省
     * nmbin 解码（该读取路径已断根）/pbf 解码，改为按视口把相交 tile
     * 拼接进 areas/lines/polyrefs。
     * 拼接缓冲 dareas/dlines/dpoly 是手 malloc 的（NMBinFile.mapped=0，
     * nmbin_close 只置空不释放），卸载时由 src_unload/close 负责 free。 */
    int       has_disp_tiles;
    /* .nm 模式下 disp.idx 解压一次常驻：原来每帧 set_view 都 fopen+zstd
     * 解压这段文本，低配机器拖动时 CPU 全耗在这。目录模式仍逐帧读文件。 */
    char     *disp_idx_text;
    size_t    disp_idx_len;
    int64_t   disp_tile_e7, disp_lat0, disp_lon0;  /* 网格参数（e7） */
    int       disp_ncols, disp_nrows;
    uint8_t  *dareas, *dlines, *dpoly;   /* 拼接缓冲（手动 malloc/free） */
    size_t    dea, del, depo;             /* 三个缓冲当前字节数 */
    int64_t   disp_sig;      /* 上次拼接的 tile 集合签名，避免每帧重建 */
    /* P3：已解压 tile 的 LRU 缓存。视口每次新增/移出 tile 时，拼接缓冲
     * 仍要重建，但 tile 的 zstd 解压只做一次；平移回来的 tile 直接命中。
     * 上限按字节计（默认 32MB/省，可用 SKEDADDLE_DTILE_CACHE_MB 覆盖）。 */
    MapDispTile *dtiles;
    int         n_dtiles, cap_dtiles;
    size_t      dtiles_bytes, dtiles_cap;
    uint64_t    dtile_clock;

    /* ---- .nm 单文件模式（2a-2）----
     * s->nm != NULL 时，本省从 <省名>.nm 加载（routing 内存块所有权已转移
     * 给下面的 NMBinFile，disp tile 通过 nm_disp_decompress() 按需解压）。
     * s->dir 仍然是 .nm 文件所在的目录（disp.idx / t_X_Y.* 等查找路径）。 */
    NmMap    *nm;             /* nm_open() 句柄；NULL = 目录模式 */
    /* 2e：.nm 模式下预解压的 rev.bin（路由反向索引用）。
     * .data == NULL = 未解压（目录模式或 .nm 里没 rev.bin）。
     * 所有权：首次反向搜索时整块转移给 RevIdx；mapped=1 的 mmap 由 rev_free
     * munmap，malloc 缓冲由 rev_free free。 */
    NmFile    nm_rev_file;
} MapSrc;

typedef struct {
    MapSrc *srcs;
    int     n, cap;
    int32_t bbox[4];       /* 全体省份的并集（e7） */
    /* .nm 按省 lazy：Router 存活期间把 routing 钉住，set_view 见到
     * routing_refs>0 就不卸载，保证跨省 A* 不会读到 loaded=0 的省。
     * Router 销毁后 refs 归零，浏览时恢复"只加载视口内省份"。
     * 不在每个算路请求上另加 pin：pending 请求会被合并，按请求计数会漏。 */
    int     routing_refs;
    /* 交互期由 paint_frame 置位：set_view 不卸载已加载省份，避免跨边界
     * 来回拖动时反复 zstd 解压 nodes/edges/rev。静止帧自动清零。 */
    int     interacting;
    /* 高内存机器保留已加载省份：为 1 时视口离开也不 src_unload。48G 机器
     * 没必要按“只留视口省”省内存，保留后省界来回拖动不再重复解压。
     * 默认 0；app_init 按物理内存和 SKEDADDLE_KEEP_MAPS 设置。 */
    int     keep_loaded;
    SkMutex *routing_mtx;      /* 保护 routing_refs（主线程 set_view vs 算路线程 pin/unpin） */
    /* ---- PBF 显示层按需解码 + LRU ----
     * pbf_dir：各省原始 PBF 所在目录（形如 sources/，内含 <省名>.osm.pbf）。
     * 为空则禁用 PBF 模式（显示层改由 disp tile 拼接提供）。 */
    char    pbf_dir[4096];
    int     dmap_lru_cap;  /* 同时驻留几个省的解码结果（默认 3） */
    uint64_t dmap_clock;   /* LRU 时钟（单调递增） */
    /* 最近一次 set_view 的**展开后**视口（e7，已含 50% 边距）。
     * 用途：publish 时判断"解码期间视口是不是已经离开该省"，好兑现
     * src_unload 被推迟的那次卸载（2026-11-16）。0 表示还没设过视口。 */
    int32_t view_last[4];

    /* ---- 后台解码线程（避免同步解码阻塞渲染 0.6~4.4s）----
     * 双 worker 并行解码（2026-12-13）；主线程每帧 publish 已完成的结果、
     * 并 dispatch 新任务。所有字段都受 dmap_mtx 保护。 */
#define MS_WORKER_CAP 2
    SkMutex  *dmap_mtx;         /* 保护下面的任务槽；NULL 则退回同步解码 */
    volatile int dmap_quit;     /* 置 1 让 worker 退出；解码钩子跨线程无锁读 */
    int       dmap_stopped;     /* 已退出的 worker 数（free 时等 == MS_WORKER_CAP） */
    int       dmap_worker_started;
    /* 双槽位：每个 worker 独立消费一个槽位 */
    int       job_prov[MS_WORKER_CAP];      /* 正在解码的省下标；-1 = 空闲 */
    int       job_done[MS_WORKER_CAP];      /* 有结果待发布 */
    int       job_done_prov[MS_WORKER_CAP]; /* 待发布结果属于哪个省 */
    int       job_ok[MS_WORKER_CAP];        /* 1 成功 / 0 失败 */
    int       job_kind[MS_WORKER_CAP];      /* 0=空闲 1=PBF 2=.nm 显示层 */
    int       job_active[MS_WORKER_CAP];    /* worker 已认领正在解码（防双 worker 抢同一槽） */
    PbfMap    job_result[MS_WORKER_CAP];     /* PBF 解码产物 */
    MapSrc    job_nm[MS_WORKER_CAP];         /* .nm 显示层产物 */
    /* .nm 显示层异步化（2026-12-11）：首次交互（滚轮/缩放）后置 1。
     * 此后视口新进省的 src_load_display 不再在主线程同步解压，而是交给
     * dmap_worker；地图先出已就绪的省，其余省在后台逐个补齐。
     * 首帧/离屏审计仍走同步路径（async_display=0），不改变既有基线。 */
    int       async_display;

    /* ---- 内嵌地名库（.nm 第 4 段 address，2026-12-07）----
     * 各省 .nm 的 address 段是一份同 schema 的 sqlite 子库（place/gram/alarm，
     * id 全局唯一）。懒合并成一份全国镜像（sqlite3_serialize 的文件字节），
     * 调用方 mapset_addr_open_image() 各自 deserialize 出独立连接（标注 +
     * 搜索各一条，与 sidecar 双连接约定一致）。NULL = 无 .nm 或无 address 段
     * （回落 sidecar products/places_auto.db）。归 mapset_free 释放。 */
    uint8_t  *addr_img;
    uint32_t  addr_img_len;

    /* ---- 轨迹感知预取（2026-12-13）----
     * 记录最近 N 帧视口中心（e7）+ 时间戳，拟合速度向量，
     * 按速度动态调整前方预取距离——速度越快，前方预取越远。
     * 无轨迹（静止/首帧）时退回静态 ahead=1.0。 */
#define MS_TRAJ_CAP 16
    int32_t   traj_latlon[MS_TRAJ_CAP * 2];  /* [lat0,lon0, lat1,lon1, ...] e7 */
    uint64_t  traj_ms[MS_TRAJ_CAP];           /* 每帧时间戳 */
    int       traj_n;                          /* 有效帧数（环形） */
    int       traj_head;                       /* 环形写指针 */

    /* ---- 沿路线预取（2026-12-13）----
     * 调用方设置当前路线的采样点（每隔 N km 一个），
     * set_view_prefetch 时把这些点的 bbox 合并进展开视口。 */
#define MS_ROUTE_SAMPLES 32
    int32_t   route_samp[MS_ROUTE_SAMPLES * 2];  /* [lat,lon] e7 */
    int       route_n;                             /* 有效采样点数 */
} MapSet;

/* graph_dir 可以是单个省目录（含 nodes.bin），也可以是父目录
 * （扫描所有含 manifest.txt 的子目录，跳过 *.tmp.* 与隐藏目录）。
 * 返回 0 = 至少加载了一个省；-1 = 一个都没有。 */
int  mapset_load(MapSet *ms, const char *graph_dir);
/* 释放图集。返回 0 = 已全部释放并清零；-1 = 后台解码未能在等待上限内停下，
 * 此时**什么都没释放、结构体保持原样**（worker 还在读 srcs/nodes，
 * 强行 free 是 UAF），调用方应稍后重试或干脆放弃（进程退出路径）。
 * 2026-11-17 起：worker 解码带协作式中止钩子，正常几百 ms 内就停；
 * 本函数不再出现"等满 10 秒照样 free"的悬垂路径。 */
int  mapset_free(MapSet *ms);

/* 视口驱动的按需加载：只保留与 vb（e7 的 [lat0,lon0,lat1,lon1]）相交（含边距）的
 * 省份打开，其余卸载。省份下标恒定（槽位 = 省 id），迭代函数跳过 !loaded，因此
 * 路由/转向里写进结果的 prov 下标始终有效，不会因重排而悬垂。
 *
 * 若 ms->pbf_dir 非空，则**显示层**（lines/areas/polyrefs）改为从 PBF
 * 运行时解码：视口进省才解码，滚出则按 LRU 淘汰（驻留上限 ms->dmap_lru_cap）。
 * 解码结果与 disp tile 拼接**逐字节相同**（8 省实测）⇒ 渲染结果一致。
 * ⚠️ 解码在**后台线程**异步进行（dmap_worker），主线程不阻塞；解码完成前
 * 该省 has_features=0、渲染自然跳过（空白），就绪后下一帧经 publish 挂上。
 * 实时进度见 mapset_dmap_progress / 渲染端的"解码中 NN%"占位。 */
void mapset_set_view(MapSet *ms, const int32_t vb[4]);

/* ---- 方向性预取（2026-11-29）----
 * 在 vb 基础上按移动方向做**非对称**扩展：前方多读、后方少读，侧向保底。
 * 三个比例都相对"视口高度"（纬向跨度）折算成地面距离：
 *   ahead  前方（沿 dir_deg）额外扩展的屏数
 *   behind 后方（逆 dir_deg）扩展的屏数
 *   side   侧向（垂直 dir_deg）扩展的屏数
 * dir_deg < 0 或 ahead<=0 时退化为旧的对称边距（side 同时用于经纬两轴）。
 * 只影响"哪些省/瓦片被提前打开"，不改变渲染裁剪口径。 */
typedef struct {
    double dir_deg;   /* 0=北，顺时针；<0 = 无有效方向 */
    double ahead;
    double behind;
    double side;
} MapPrefetch;

void mapset_set_view_prefetch(MapSet *ms, const int32_t vb[4],
                              const MapPrefetch *pf);

/* 纯函数：按方向算扩展后的 bbox（e7）。mapset_set_view_prefetch 内部也走它，
 * 自检工具可以直接测"前方边距确实比后方大"，不用起图集。 */
void mapset_prefetch_bbox(const int32_t vb[4], const MapPrefetch *pf,
                          int32_t out[4]);

/* 设置沿路线预取的采样点（e7 坐标数组，n ≤ MS_ROUTE_SAMPLES）。
 * 传 n=0 清除。set_view_prefetch 会把这些点的 bbox 合并进展开视口。 */
void mapset_set_route_samples(MapSet *ms, const int32_t *latlon, int n);

/* 按省下标确保该省显示层已加载（浏览/coverage 只需要 nodes/edges/tiles/
 * edgelist/names，不需要 rev/restrictions/lanes）。交互期不触发同步加载。 */
void mapset_ensure_display_loaded(MapSet *ms, int prov);

/* 按省下标确保该省算路数据已加载（maneuver/snap 访问特定省前调用，
 * 会补齐显示层 + rev/restrictions/lanes）。 */
void mapset_ensure_loaded(MapSet *ms, int prov);

/* .nm 按省 lazy：首次算路前把所有省 routing 解开（跨省 A* 需要所有省同时
 * 可读）。调用方必须已持有 routing 引用计数；本函数只负责解压/重复省检测。 */
void mapset_preload_all(MapSet *ms);

/* routing 引用计数：Router 创建/算路请求在飞时 +1，销毁/请求结束时 -1。
 * >0 时 set_view 不卸载任何省；归零后恢复浏览期按视口卸载。 */
void mapset_routing_pin(MapSet *ms);
void mapset_routing_unpin(MapSet *ms);

/* 设置 PBF 显示层模式：pbf_dir 形如 "sources"（内含 <省名>.osm.pbf）。
 * 返回 0 = 成功；-1 = 目录不可用（调用方应继续用 disp tile 模式）。 */
int  mapset_enable_pbf_display(MapSet *ms, const char *pbf_dir, int lru_cap);

/* 确保某省的显示层已从 PBF 解码（供后台线程调用）。
 * 返回 0 = 已就绪；-1 = 失败（该省没有 PBF 或解码出错）。 */
int  mapset_ensure_display(MapSet *ms, int prov);

/* 取某省后台解码进度（0..100）。无在途/未启用时返回 0。
 * 读受 dmap_mtx 保护（与 worker 的进度回调串行）。 */
int  mapset_dmap_progress(const MapSet *ms, int prov);

/* 供状态栏/日志用的汇总：总节点数、总边数 */
void mapset_totals(const MapSet *ms, uint64_t *nodes, uint64_t *edges);

/* 车道转向指示（turn:lanes）：按 (省, 省内边下标) 取该边的车道串，
 * 形如 "left|through|right"（按行进方向排列）。返回 NULL = 无车道信息
 * （该省没有 lanes.bin，或这条边本来就没打 turn:lanes）。字符串属于该省
 * 的池，生命周期同 MapSrc（省份被卸载后失效）。 */
const char *mapset_edge_lanes(const MapSet *ms, int prov, uint32_t edge);

/* ---------------------------------------------------------------------------
 * 内嵌地名库（.nm 第 4 段 address）
 *
 * mapset_addr_image：懒合并全部已加载省的 address 子库 → 全国镜像
 *   （完整 sqlite 文件字节，malloc，归 MapSet 持有）。无 address 段返回 NULL。
 *   合并规则：schema 一致 + id 全局唯一 ⇒ INSERT OR IGNORE，省界边际重叠
 *   的重复行天然去重。
 * mapset_addr_open_image：镜像 → 一条只读连接（sqlite3_deserialize）。
 *   调用方 sqlite3_close。sqlite < 3.36 返回 NULL（调用方回落 sidecar）。
 * ------------------------------------------------------------------------- */
const uint8_t *mapset_addr_image(MapSet *ms, uint32_t *out_len);
void          *mapset_addr_open_image(const uint8_t *img, uint32_t len);

/* 该坐标属于哪个省（用于显示）。被完全包含的小省优先：北京 ⊂ 河北，
   路由实际走的是 hebei 那份数据，但显示在北京市内就该说 beijing。
   fallback 是调用方已知的下标（比如路径点所在的省），找不到更具体的就返回它。 */
int mapset_detail_prov(const MapSet *ms, int32_t lat_e7, int32_t lon_e7,
                       int fallback);

/* ---------------------------------------------------------------------------
 * 按 tile 跨省查询（阶段 8 跨省路由的地基）
 *
 * 对每个盖住 (tx,ty) 这个 Z14 瓦片的省，遍历其空间索引里的
 * {from 节点, CSR 边下标} 对，逐条回调。这正是 OsmAnd
 * RoutePlanner::loadTileHeader（RoutePlanner.cpp:250-293）做的事——
 * 它遍历所有 source 收集覆盖该 tile 的 subsection，我们遍历所有省
 * 收集该 tile 的边。路由展开时以 coord_key_e7(节点坐标) 为主键，
 * 同一坐标上来自不同省的分段自然合成一个图节点。
 *
 * 返回回调被调用的总次数；没有索引的省跳过。
 * ------------------------------------------------------------------------- */
typedef void (*MapsetTileFn)(const MapSrc *s, uint32_t from_node, uint32_t edge_idx, void *ud);
int  mapset_query_tile(const MapSet *ms, int tx, int ty, MapsetTileFn fn, void *ud);

/* 某省在 Z14 tile (tx,ty) 是否有边：1=有，0=没有，-1=该省还没有索引
 * （未加载且无探针，调用方应退回 bbox/ensure_loaded 旧逻辑）。 */
int  mapset_prov_tile_state(const MapSet *ms, int prov, int tx, int ty);



#endif
