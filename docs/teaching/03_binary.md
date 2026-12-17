# 第 3 课 · 自描述二进制与图集
> 分类：核心代码

> 模块：`src/map/binfmt.{c,h}`、`src/map/mapset.{c,h}`、`src/map/namepool.{c,h}`、`src/map/coverage.{c,h}`、`src/map/autobuild.{c,h}`、`src/map/road_tags.{c,h}`
> 前置：第 2 课 PBF 解析、内存映射（mmap）概念、C 结构体对齐与字节序常识。

## 一、教学目的

理解"为什么不用 8 字节头+定长记录，而要做自描述格式"，以及多省图集如何按需加载。学完后学生应能：读出一个 `.nmbin` 文件头的 magic 与字段表，手动解析第一个字段的偏移；解释 `dup_of`（北京⊂河北 100%）在渲染与路由中如何被跳过；理解 `namepool` 从 render 下沉到 map 层消除了什么模块倒置；看懂 `mapset_set_view` 的视口驱动加载与 LRU 淘汰；会用 `coverage_locate`/`mapset_coverage` 回答"这里有没有图"；理解 `autobuild_repair` 的启动自愈判据。

## 二、功能构成

| 文件 | 职责 |
|---|---|
| `binfmt.c/h` | `NMBinFile` 自描述格式：magic/版本/字段表/小端定长整型；mmap 打开、结构自检、期望 schema 比对（O1）与记录区 SHA-256 摘要（O2，边界校验） |
| `mapset.c/h` | `MapSrc`/`MapSet`：每省一组 NMBinFile，视口驱动加载/卸载，后台解码线程 |
| `namepool.c/h` | 每省 `names.bin` 解析结果（路名池） |
| `coverage.c/h` | `mapset_coverage`/`coverage_locate`：有没有图、定位到省 |
| `autobuild.c/h` | `autobuild_repair`：源 pbf 还在而产物缺失/损坏时当场重建 |
| `road_tags.c/h` | `RoadTags` 与 `road_tags_parse`：道路分级与通行属性 |

**自描述头**（`binfmt.h:18-81`）：`NMBIN_MAGIC = "NAVMBIN\x01"`、`NMBIN_VERSION = 3u`（注意：旧文档曾误写成 `\x2`/4u，以源码为准）。`NMBinHeader`（128 字节）与 `NMBinField`（24 字节）完整定义见第三节。

**图集句柄**（`mapset.h:22-222`，2026-12-17 行号）：`MapSrc` 含 `nodes/edges/restrictions/lines/areas/polyrefs/tiles/edgelist/lanes/contours` 各一份 `NMBinFile`，及 `bbox[4]`、`dup_of`、`NamePool np`、`SkMutex *dmap_mtx / job_prov[] / job_done[]`（后台解码线程字段，**2026-12-13 起扩成双 worker 槽位数组**）等，完整定义见第三节。注意：`lines/areas/polyrefs` 为旧版"整省三件套"的缓冲，自 2026-11-03 起构建不再产出、也不再从此 nmbin 打开（整省 nmbin 读取路径已彻底断根，products 可整体重建）；该字段现由 disp tile 拼接或 PBF 解码的手 malloc 缓冲填充，运行时显示改由 disp tile 拼接（`mapset.c` 的 tile 加载路径）。新数据目录里整省三件套文件不存在。

> **⚠️ §5 完整体快照已分叉（2026-12-17）**：§5 贴的 `MapSrc`/`MapSet` 完整体是
> 2026-11-17 回源版。11-18 之后源码演进（详见文末「补记：2026-12 批次」）：
> - `MapSrc` 新增 `osm_ids`（v4 拆出）、`contour_bbox`、`tiles_probe`、
>   `data_bbox[4]`/`data_bbox_valid`、`display_loaded`/`routing_loaded`（细分标志）、
>   `disp_idx_text`/`disp_idx_len`、`dtiles` LRU 缓存、`nm`（`.nm` 单文件模式）、
>   `nm_rev_file`；
> - `MapSet` 后台解码线程字段从单槽（`job_prov` 单 int）扩成双槽数组
>   `job_prov[MS_WORKER_CAP]`（`MS_WORKER_CAP=2`），配套 `job_active[]`、
>   `job_nm[]`、`job_kind[]`；`dmap_stopped` 从 bool 改计数器；
>   新增 `routing_refs`/`interacting`/`keep_loaded`/`routing_mtx`、
>   `async_display`、`addr_img`/`addr_img_len`、轨迹预取字段
>   （`traj_latlon[MS_TRAJ_CAP*2]`/`traj_ms[]`/`traj_n`/`traj_head`）、
>   沿路线预取字段（`route_samp[MS_ROUTE_SAMPLES*2]`/`route_n`）。
> 读当前源码时一律以 `src/map/mapset.h` 为准，本节快照仅作教学基线。

## 三、完整实现代码

### 1. 自描述二进制 `NMBinHeader` / `NMBinField`（`binfmt.h:18-106`）

```c
#define NMBIN_MAGIC   "NAVMBIN\x01"
/* v2：restrictions.bin 记录 16→20 字节（新增 RF_PREV_EDGE，支持 via=way 两段限制）。
   旧数据必须重抽——记录变长后按旧长度读会整表错位，宁可让 sync_maps 全量重建。
   v3：edgelist.bin 条目 8 → 28 字节（自带坐标/等级/标志，渲染不再随机访存，
   见下面 SK_XL2_* 的说明）。虽然读取端能按 rec_size 同时认两版、旧目录也能
   正常画（走慢路径），但**混合图集要不得**：一半省 v1、一半省 v2 时文件体积
   和帧时间都不一样而画面完全一样，出了问题没人会想到是版本混装。所以这里
   照例顶版本号，逼 sync_maps / 启动自愈全量重抽。 */
#define NMBIN_VERSION 3u

#define NMBIN_KIND_NODES        1u
#define NMBIN_KIND_EDGES        2u
#define NMBIN_KIND_NAMES        3u
#define NMBIN_KIND_RESTRICTIONS 4u
#define NMBIN_KIND_OSMID        5u
#define NMBIN_KIND_LINES        6u   /* 线要素：步行道/铁路/水系线（不进路由） */
#define NMBIN_KIND_AREAS        7u   /* 面要素：建筑/水面/绿地 */
#define NMBIN_KIND_POLYREFS     8u   /* 线/面引用的节点内部下标（u32 序列） */
#define NMBIN_KIND_EDGELIST    10u   /* {node_idx, edge_idx} 对，按 tile 排序 */
#define NMBIN_KIND_TILES       11u   /* 瓦片目录（渲染空间索引） */
#define NMBIN_KIND_LANES       12u   /* 每条边的车道转向串 id（u32，CSR 边序） */
#define NMBIN_KIND_CONTOURS        13u  /* 等高线记录（类 lines.bin，引用 contour_pts 下标） */
#define NMBIN_KIND_CONTOUR_PTS     14u  /* 等高线独立顶点池（lat/lon e7，8 字节） */
#define NMBIN_KIND_CONTOUR_POLYREFS 15u /* 等高线引用的顶点下标（u32 序列，指向 contour_pts） */

#define NMBIN_MAX_FIELDS 16
#define NMBIN_HDR_BYTES  128
#define NMBIN_FIELD_BYTES 24

/* ---- 内容摘要（O2，2026-11-12）------------------------------------------
 *
 * ★ 头是**手工序列化**的（binfmt.c 的 hdr_to_bytes），不是 C struct 的内存
 *   布局：magic(8)@0 ver(4)@8 kind(4)@12 rec_size(4)@16 rec_count(8)@20
 *   n_fields(4)@28 flags(4)@32 payload_bytes(8)@36 source(32)@44，
 *   之后 @76..127 共 52 字节原本全是 0。摘要区就落在这里，不挪动任何
 *   既有字段 ⇒ 旧读取端按老代码仍能打开新产物。
 *
 * ★★ 摘要只覆盖**记录区**（payload），不含头与字段表：否则摘要会自引用，
 *   且头部元数据（rec_count / flags）在写入时还没定型。写入端在
 *   nmbin_write_records() 里流式喂给 SHA-256，零额外 IO。
 *
 * ★★★ 兼容策略：flags 的 bit0 表示「本文件含摘要」。旧 8 省产物 bit0=0，
 *   nmbin_check 完全跳过摘要相关判据 —— 不顶 NMBIN_VERSION、不逼重抽。
 *   全量哈希只在**边界**（下载完成 / 安装 / nmbin_verify 离线工具）做，
 *   绝不放进加载期：那会强制 mmap 把数 GiB 全部分页读入，破坏按需加载。
 * ------------------------------------------------------------------------- */
#define NMBIN_FLAG_DIGEST     0x00000001u
#define NMBIN_DIGEST_SHA256   1u
#define NMBIN_DIGEST_VER      1u

/* 手工字节流里的偏移（不要照 sizeof/struct 对齐推算）。 */
#define NMBIN_OFF_DIGEST      76    /* 32 字节 sha256(payload) */
#define NMBIN_OFF_DIG_ALGO   108    /* u32，NMBIN_DIGEST_SHA256 */
#define NMBIN_OFF_DIG_VER    112    /* u32，NMBIN_DIGEST_VER */

/* 字段类型 */
#define NMT_I32 1
#define NMT_U32 2
#define NMT_I64 3
#define NMT_U64 4
#define NMT_F32 5
#define NMT_F64 6
#define NMT_U16 7
#define NMT_U8  8

typedef struct {
    char     magic[8];
    uint32_t version;
    uint32_t kind;
    uint32_t rec_size;
    uint64_t rec_count;
    uint32_t n_fields;
    uint32_t flags;
    uint64_t payload_bytes;
    char     source[32];     /* 源文件名（UTF-8，可能截断） */
    /* 原 reserved[44] 结构化；手工序列化写到 @76，见上面的偏移说明。 */
    uint8_t  digest[32];     /* sha256(payload)，仅 flags&DIGEST 时有效 */
    uint32_t digest_algo;    /* NMBIN_DIGEST_SHA256 */
    uint32_t digest_ver;     /* NMBIN_DIGEST_VER */
    uint8_t  reserved[4];
} NMBinHeader;               /* 128 字节 */

typedef struct {
    char     name[16];
    uint16_t offset;
    uint8_t  type;
    uint8_t  width;
    uint8_t  reserved[4];
} NMBinField;                /* 24 字节 */
```

读端结构（`binfmt.h:145-163`）：

```c
/* 读 */
typedef struct {
    NMBinHeader hdr;
    NMBinField  fields[NMBIN_MAX_FIELDS];
    uint8_t    *data;                     /* 记录区（mmap 或 malloc） */
    size_t      data_len;
    size_t      mapped_len;
    int         mapped;
} NMBinFile;

int  nmbin_open(const char *path, NMBinFile *out);   /* 0 成功 */
void nmbin_close(NMBinFile *f);
int  nmbin_check(const NMBinFile *f, char *err, size_t err_cap);  /* 结构自检 */
/* 只跑期望 schema 比对（graph_check 打印、selftest 单项验真用）。
 * 未登记的 (kind, rec_size) 返回 0 且 err 置空。 */
int  nmbin_check_schema(const NMBinFile *f, char *err, size_t err_cap);
/* 边界离线校验：重算 sha256(payload) 与头部摘要比对，见 nmbin_verify 工具。
 * 返回 0=一致，1=不一致，-1=无摘要/打开失败；不算进加载期热路径。 */
int  nmbin_verify_digest(const char *path, char *err, size_t err_cap);
```

### 2. 小端读写助手与 `bytes_to_hdr`（`binfmt.c:19-106`）

```c
void sk_put_u16(uint8_t *p, uint16_t v)
{ p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)(v >> 8); }

void sk_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}

void sk_put_i32(uint8_t *p, int32_t v) { sk_put_u32(p, (uint32_t)v); }

void sk_put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xff);
}

uint16_t sk_get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

uint32_t sk_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int32_t sk_get_i32(const uint8_t *p) { return (int32_t)sk_get_u32(p); }

uint64_t sk_get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* ★ 手工序列化：不要改成 memcpy(&hdr)，见 binfmt.h 顶部关于 @20 与
 * struct 对齐 @24 差异的说明。摘要区落在 @76，既有字段一个都没挪。 */
static void hdr_to_bytes(const NMBinHeader *h, uint8_t *b)
{
    memset(b, 0, NMBIN_HDR_BYTES);
    memcpy(b, h->magic, 8);
    sk_put_u32(b + 8,  h->version);
    sk_put_u32(b + 12, h->kind);
    sk_put_u32(b + 16, h->rec_size);
    sk_put_u64(b + 20, h->rec_count);
    sk_put_u32(b + 28, h->n_fields);
    sk_put_u32(b + 32, h->flags);
    sk_put_u64(b + 36, h->payload_bytes);
    memcpy(b + 44, h->source, 32);
    memcpy(b + NMBIN_OFF_DIGEST, h->digest, 32);
    sk_put_u32(b + NMBIN_OFF_DIG_ALGO, h->digest_algo);
    sk_put_u32(b + NMBIN_OFF_DIG_VER,  h->digest_ver);
}

static void bytes_to_hdr(const uint8_t *b, NMBinHeader *h)
{
    memset(h, 0, sizeof(*h));
    memcpy(h->magic, b, 8);
    h->version       = sk_get_u32(b + 8);
    h->kind          = sk_get_u32(b + 12);
    h->rec_size      = sk_get_u32(b + 16);
    h->rec_count     = sk_get_u64(b + 20);
    h->n_fields      = sk_get_u32(b + 28);
    h->flags         = sk_get_u32(b + 32);
    h->payload_bytes = sk_get_u64(b + 36);
    memcpy(h->source, b + 44, 32);
    h->source[31] = '\0';
    memcpy(h->digest, b + NMBIN_OFF_DIGEST, 32);
    h->digest_algo   = sk_get_u32(b + NMBIN_OFF_DIG_ALGO);
    h->digest_ver    = sk_get_u32(b + NMBIN_OFF_DIG_VER);
}

static void field_to_bytes(const NMBinField *f, uint8_t *b)
{
    memset(b, 0, NMBIN_FIELD_BYTES);
    memcpy(b, f->name, 16);
    sk_put_u16(b + 16, f->offset);
    b[18] = f->type;
    b[19] = f->width;
}

static void bytes_to_field(const uint8_t *b, NMBinField *f)
{
    memset(f, 0, sizeof(*f));
    memcpy(f->name, b, 16);
    f->name[15] = '\0';
    f->offset = sk_get_u16(b + 16);
    f->type   = b[18];
    f->width  = b[19];
}
```

### 3. `nmbin_open` 与 `nmbin_check`（`binfmt.c:361-431`）

`nmbin_open` 用 `sk_mmap_file` 直接映射整个文件，头部校验在 `nmbin_check`：

```c
int nmbin_open(const char *path, NMBinFile *out)
{
    memset(out, 0, sizeof(*out));
    size_t flen = 0;
    void *p = sk_mmap_file(path, &flen);      /* 平台层：mmap / CreateFileMapping */
    if (!p) return -1;

    bytes_to_hdr((const uint8_t *)p, &out->hdr);
    if (memcmp(out->hdr.magic, NMBIN_MAGIC, 8) != 0) { sk_munmap(p, flen); return -1; }
    const uint8_t *fp = (const uint8_t *)p + NMBIN_HDR_BYTES;
    for (uint32_t i = 0; i < out->hdr.n_fields && i < NMBIN_MAX_FIELDS; i++)
        bytes_to_field(fp + i * NMBIN_FIELD_BYTES, &out->fields[i]);

    out->data = (uint8_t *)p + NMBIN_HDR_BYTES + NMBIN_FIELD_BYTES * NMBIN_MAX_FIELDS;
    out->data_len = flen - (NMBIN_HDR_BYTES + NMBIN_FIELD_BYTES * NMBIN_MAX_FIELDS);
    out->mapped_len = flen;
    out->mapped = 1;
    return 0;
}

void nmbin_close(NMBinFile *f)
{
    if (f && f->mapped && f->data) sk_munmap(f->data - (NMBIN_HDR_BYTES + NMBIN_FIELD_BYTES * NMBIN_MAX_FIELDS),
                                             f->mapped_len);
    if (f) { f->data = NULL; f->mapped = 0; }
}

int nmbin_check(const NMBinFile *f, char *err, size_t err_cap)
{
#define ERR(...) do { snprintf(err, err_cap, __VA_ARGS__); return -1; } while (0)
    if (memcmp(f->hdr.magic, NMBIN_MAGIC, 8) != 0) ERR("magic 不对");
    if (f->hdr.version != NMBIN_VERSION) ERR("版本 %u 不支持", f->hdr.version);
    if (f->hdr.rec_size == 0) ERR("rec_size 为 0");
    if (f->hdr.payload_bytes != f->hdr.rec_count * (uint64_t)f->hdr.rec_size)
        ERR("payload_bytes %llu != rec_count %llu × rec_size %u",
            (unsigned long long)f->hdr.payload_bytes,
            (unsigned long long)f->hdr.rec_count, f->hdr.rec_size);
    if (f->data_len != f->hdr.payload_bytes)
        ERR("文件实际记录区 %zu 字节，头部声明 %llu 字节",
            f->data_len, (unsigned long long)f->hdr.payload_bytes);
    if (f->hdr.n_fields > NMBIN_MAX_FIELDS)
        ERR("n_fields %u 超过上限 %u", f->hdr.n_fields, (uint32_t)NMBIN_MAX_FIELDS);
    for (uint32_t i = 0; i < f->hdr.n_fields; i++) {
        const NMBinField *fd = &f->fields[i];
        if ((uint32_t)fd->offset + fd->width > f->hdr.rec_size)
            ERR("字段 %s 越界（offset %u + width %u > rec_size %u）",
                fd->name, fd->offset, fd->width, f->hdr.rec_size);
    }

    /* O1：文件自称的字段表必须与源码编译进去的硬编码 schema 逐项一致。
     * 只在加载期做一次，不进任何每记录循环。 */
    {
        char serr[256];
        if (nmbin_check_schema(f, serr, sizeof(serr)) != 0) ERR("%s", serr);
    }

    /* O2：只验摘要区**自洽**，不算哈希。全量哈希属边界动作，
     * 放在这里会强制 mmap 读满整个文件，破坏按需加载。 */
    if (f->hdr.flags & NMBIN_FLAG_DIGEST) {
        if (f->hdr.digest_algo != NMBIN_DIGEST_SHA256)
            ERR("内容摘要算法 %u 不支持", f->hdr.digest_algo);
        if (f->hdr.digest_ver != NMBIN_DIGEST_VER)
            ERR("内容摘要方案版本 %u 不支持", f->hdr.digest_ver);
        int allzero = 1;
        for (int i = 0; i < 32; i++) if (f->hdr.digest[i]) { allzero = 0; break; }
        if (allzero) ERR("声明含内容摘要，但摘要区全 0");
    }
    err[0] = '\0';
    return 0;
#undef ERR
}
```

写入侧的 `nmbin_create`/`nmbin_add_field`/`nmbin_write_records`/`nmbin_finalize` 实现（含"先写 0 记录数、写完回填"的小技巧）完整如下（`src/map/binfmt.c:272-356`）：

```c
NMBinWriter *nmbin_create(const char *path, uint32_t kind, uint32_t rec_size,
                          const char *source_hint)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return NULL;
    NMBinWriter *w = calloc(1, sizeof(NMBinWriter));
    if (!w) { fclose(fp); return NULL; }
    snprintf(w->path, sizeof(w->path), "%s", path);
    w->fp = fp;
    memcpy(w->hdr.magic, NMBIN_MAGIC, 8);
    w->hdr.version  = NMBIN_VERSION;
    w->hdr.kind     = kind;
    w->hdr.rec_size = rec_size;
    w->hdr.n_fields = 0;
    w->hdr.rec_count = 0;
    sha256_init(&w->sha);
    if (source_hint) snprintf(w->hdr.source, sizeof(w->hdr.source), "%s", source_hint);

    uint8_t hdrb[NMBIN_HDR_BYTES];
    hdr_to_bytes(&w->hdr, hdrb);
    if (fwrite(hdrb, 1, NMBIN_HDR_BYTES, fp) != NMBIN_HDR_BYTES) { fclose(fp); free(w); return NULL; }
    /* 字段表先留白，finalize 时回填（此时还不知道有几个字段） */
    uint8_t zeros[NMBIN_FIELD_BYTES * NMBIN_MAX_FIELDS];
    memset(zeros, 0, sizeof(zeros));
    if (fwrite(zeros, 1, sizeof(zeros), fp) != sizeof(zeros)) { fclose(fp); free(w); return NULL; }
    return w;
}

int nmbin_add_field(NMBinWriter *w, const char *name, uint16_t offset,
                    uint8_t type, uint8_t width)
{
    if (!w || w->hdr.n_fields >= NMBIN_MAX_FIELDS) return -1;
    NMBinField *f = &w->fields[w->hdr.n_fields++];
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->offset = offset; f->type = type; f->width = width;
    return 0;
}

int nmbin_write_records(NMBinWriter *w, const void *recs, uint64_t n)
{
    if (!w || w->failed) return -1;
    if (n == 0) return 0;
    size_t bytes = (size_t)n * w->hdr.rec_size;
    if (fwrite(recs, 1, bytes, w->fp) != bytes) { w->failed = 1; return -1; }
    sha256_update(&w->sha, recs, bytes);  /* 摘要只覆盖记录区 */
    w->recs_written += n;
    return 0;
}

int nmbin_finalize(NMBinWriter *w)
{
    if (!w) return -1;
    if (w->failed) { fclose(w->fp); remove(w->path); free(w); return -1; }

    w->hdr.rec_count = w->recs_written;
    w->hdr.payload_bytes = w->recs_written * (uint64_t)w->hdr.rec_size;
    /* O2：写入完成后定稿摘要。finalize 之后不再允许 write_records。 */
    sha256_final(&w->sha, w->hdr.digest);
    w->hdr.flags        |= NMBIN_FLAG_DIGEST;
    w->hdr.digest_algo   = NMBIN_DIGEST_SHA256;
    w->hdr.digest_ver    = NMBIN_DIGEST_VER;

    if (fseek(w->fp, 0, SEEK_SET) != 0) { fclose(w->fp); free(w); return -1; }
    uint8_t hdrb[NMBIN_HDR_BYTES];
    hdr_to_bytes(&w->hdr, hdrb);
    if (fwrite(hdrb, 1, NMBIN_HDR_BYTES, w->fp) != NMBIN_HDR_BYTES) { fclose(w->fp); free(w); return -1; }

    uint8_t fb[NMBIN_FIELD_BYTES];
    for (uint32_t i = 0; i < NMBIN_MAX_FIELDS; i++) {
        if (i < w->hdr.n_fields) field_to_bytes(&w->fields[i], fb);
        else memset(fb, 0, sizeof(fb));
        if (fwrite(fb, 1, sizeof(fb), w->fp) != sizeof(fb)) { fclose(w->fp); free(w); return -1; }
    }
    fclose(w->fp);
    free(w);
    return 0;
}

void nmbin_abort(NMBinWriter *w)
{
    if (!w) return;
    if (w->fp) fclose(w->fp);
    remove(w->path);
    free(w);
}
```

### 4. NamePool（下沉到 map 层，`namepool.h:19-24`、`namepool.c:24-60`）

```c
typedef struct {
    uint32_t    n;
    uint32_t   *off;      /* n+1，off[id] → blob 内偏移 */
    char       *blob;
    int         ready;
} NamePool;

int name_pool_open(NamePool *np, const char *names_path)
{
    memset(np, 0, sizeof(*np));

    NMBinFile nf;
    if (nmbin_open(names_path, &nf) != 0) return -1;

    const uint8_t *d = nf.data;
    uint32_t cnt = sk_get_u32(d);
    size_t offs_bytes = (size_t)(cnt + 1) * 4;
    if (nf.data_len < 4 + offs_bytes) { nmbin_close(&nf); return -1; }

    np->n = cnt;
    np->off = calloc(cnt + 1, sizeof(uint32_t));
    np->blob = malloc(nf.data_len - 4 - offs_bytes + 1);
    if (!np->off || !np->blob) {
        name_pool_close(np);
        nmbin_close(&nf);
        return -1;
    }
    for (uint32_t i = 0; i <= cnt; i++)
        np->off[i] = sk_get_u32(d + 4 + (size_t)i * 4);
    memcpy(np->blob, d + 4 + offs_bytes, nf.data_len - 4 - offs_bytes);
    np->blob[nf.data_len - 4 - offs_bytes] = '\0';

    nmbin_close(&nf);
    np->ready = 1;
    return 0;
}

void name_pool_close(NamePool *np)
{
    if (!np) return;
    free(np->off);
    free(np->blob);
    memset(np, 0, sizeof(*np));   /* 失败路径的指针都已置空，重复调用安全 */
}
```

### 5. `MapSrc` 全字段与 `MapSet`（`mapset.h:22-222`，2026-11-17 回源版快照；已分叉，见 §二 ⚠️ 注）

```c
typedef struct {
    char      name[64];      /* 目录名（省名） */
    char      dir[4096];     /* 省目录绝对路径：派生文件（rev.bin 等）要按它找 */
    NMBinFile nodes, edges;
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
    int       loaded;       /* 本省份 mmap 是否已打开；mapset_set_view 按需置 1 / 清 0。
                             * 卸载只关文件、保留 name/dir/bbox/dup_of，省份下标恒定 */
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
    int64_t   disp_tile_e7, disp_lat0, disp_lon0;  /* 网格参数（e7） */
    int       disp_ncols, disp_nrows;
    uint8_t  *dareas, *dlines, *dpoly;   /* 拼接缓冲（手动 malloc/free） */
    size_t    dea, del, depo;             /* 三个缓冲当前字节数 */
    int64_t   disp_sig;      /* 上次拼接的 tile 集合签名，避免每帧重建 */
} MapSrc;

typedef struct {
    MapSrc *srcs;
    int     n, cap;
    int32_t bbox[4];       /* 全体省份的并集（e7） */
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
     * 单一 worker 串行解码；主线程每帧 publish 已完成的结果、并 dispatch 新任务。
     * 所有字段都受 dmap_mtx 保护（job_prov / job_done / job_*）。 */
    SkMutex  *dmap_mtx;         /* 保护下面的任务槽；NULL 则退回同步解码 */
    volatile int dmap_quit;     /* 置 1 让 worker 退出；解码钩子跨线程无锁读 */
    int       dmap_stopped;     /* worker 已退出（free 时等待） */
    int       dmap_worker_started;
    int       job_prov;         /* 正在解码的省下标；-1 = 空闲 */
    int       job_done;         /* 有结果待发布 */
    int       job_done_prov;    /* 待发布结果属于哪个省 */
    int       job_ok;           /* 1 成功 / 0 失败 */
    PbfMap    job_result;       /* 解码产物（malloc 缓冲），发布时移交 src */
} MapSet;
```

### 6. `src_open_files`：加载即校验（`mapset.c:323-463`）

```c
static int src_open_files(MapSrc *s)
{
    /* ★ 在途解码 ⇒ worker 正在读 s->nodes：绝不能在这里换映射，也不能拆 pin。
       正常路径走不到这（loaded=1 时调用方不会重开），这是防"绕过 loaded 直调"。
       返回 -1（失败）而不是 0：返回 0 会让调用方把 loaded 置 1，可文件其实
       一个都没开——那才是更深的谎报。返回 -1 则调用方保持 loaded=0，下帧重试，
       状态永远与真实一致（2026-11-17）。真重开时 dmap_inflight 本来就是 0，
       所以这里不再无条件清零它——旧代码的 `dmap_inflight = 0` 会悄悄拆掉
       src_unload 依赖的 pin（2026-11-16）。 */
    if (s->dmap_inflight) return -1;
    s->dmap_failed    = 0;   /* 重载 = 重新尝试解码（清掉失败标记） */
    s->unload_pending = 0;
    char p[4096];
    char err[256];

    /* 必需文件：nodes/edges。加载即校验版本与自洽性——这是此前一直欠着的
     * 加载端防线：此前 app_init 只看 magic，格式升级或半截文件会静默画错图。 */
    snprintf(p, sizeof(p), "%s/nodes.bin", s->dir);
    if (nmbin_open(p, &s->nodes) != 0) {
        fprintf(stderr, "图集: %s 打不开 %s，跳过\n", s->name, p);
        return -1;
    }
    if (nmbin_check(&s->nodes, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s nodes.bin 校验失败（%s），跳过该省\n", s->name, err);
        goto fail;
    }
    snprintf(p, sizeof(p), "%s/edges.bin", s->dir);
    if (nmbin_open(p, &s->edges) != 0) {
        fprintf(stderr, "图集: %s 打不开 %s，跳过\n", s->name, p);
        goto fail;
    }
    if (nmbin_check(&s->edges, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s edges.bin 校验失败（%s），跳过该省\n", s->name, err);
        goto fail;
    }

    /* 转向限制可选：路由用，没有就当省内没有任何禁转 */
    snprintf(p, sizeof(p), "%s/restrictions.bin", s->dir);
    s->has_restr = (nmbin_open(p, &s->restrictions) == 0);
    if (s->has_restr && nmbin_check(&s->restrictions, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s restrictions.bin 校验失败（%s），按无限制处理\n",
                s->name, err);
        nmbin_close(&s->restrictions);
        s->has_restr = 0;
    }

    /* 显示要素来源（has_features 的填充）：
     * ★ PBF 模式（--pbf-display）：不从 nmbin 打开任何整省文件，
     *   改由 mapset_ensure_display 从 PBF 运行时解码后再置 has_features。
     * ★ 有显示层分 tile（disp.idx）的省：不从 nmbin 打开整省三件套，
     *   改为 mapset_set_view 按视口只加载相交 tile 并拼接（见 src_load_disp_tiles）。
     * ★ 整省三件套（lines/areas/polyrefs.bin）自 2026-11-03 起**不再生成**，
     *   也不再从此处 nmbin 打开——其整省 nmbin 读取路径已彻底断根
     *   （products 可整体重建，无需为历史/异常产物保留该分支）。
     *   既无 disp.idx 又非 pbf 模式的省属历史/异常产物，无显示要素。 */
    if (s->pbf_display_mode) {
        s->has_features = 0;      /* 等解码后再置 1 */
    } else if (disp_open(s) == 0) {
        s->has_features = 0;      /* 等 set_view 按视口加载 tile 后再置 1 */
    } else {
        /* 无 disp.idx、非 pbf 模式：该省没有任何显示要素（整省三件套已断根，
         * 不能从这里兜底）。属历史/异常产物，提示重建，但不致命。 */
        s->has_features = 0;
        fprintf(stderr, "图集: %s 无 disp.idx 且非 pbf 模式，无显示要素（需重建该省）\n", s->name);
    }

    /* 等高线（SRTM 生成）可选：三件套齐备才算有。与 features 平级，不依赖 disp tile。
       命名按区域：<name>_contours.bin 等；回退无前缀 contours.bin（旧/测试产物）。
       任一结构损坏（open/check 失败）都按"无等高线"降级，绝不拿坏数据渲染。 */
    s->has_contours = 1;
    char pc[4096], pp[4096], pt[4096];
    snprintf(pc, sizeof(pc), "%s/%s_contours.bin",        s->dir, s->name);
    snprintf(pp, sizeof(pp), "%s/%s_contour_polyrefs.bin", s->dir, s->name);
    snprintf(pt, sizeof(pt), "%s/%s_contour_pts.bin",      s->dir, s->name);
    if (open_checked(pc, &s->contours, err, sizeof(err)) != 0) {
        snprintf(pc, sizeof(pc), "%s/contours.bin", s->dir);
        if (open_checked(pc, &s->contours, err, sizeof(err)) != 0) s->has_contours = 0;
    }
    if (s->has_contours && open_checked(pp, &s->contour_polyrefs, err, sizeof(err)) != 0) {
        snprintf(pp, sizeof(pp), "%s/contour_polyrefs.bin", s->dir);
        if (open_checked(pp, &s->contour_polyrefs, err, sizeof(err)) != 0) s->has_contours = 0;
    }
    if (s->has_contours && open_checked(pt, &s->contour_pts, err, sizeof(err)) != 0) {
        snprintf(pt, sizeof(pt), "%s/contour_pts.bin", s->dir);
        if (open_checked(pt, &s->contour_pts, err, sizeof(err)) != 0) s->has_contours = 0;
    }
    if (s->has_contours)
        fprintf(stderr, "图集: %s 有等高线（%llu 条）\n", s->name,
                (unsigned long long)s->contours.hdr.rec_count);

    /* 空间索引可选：两者齐备才算有；任一结构损坏按"无索引"降级
     * （退化到全量扫描路径，画面照旧、只是慢），不再静默用坏索引。 */
    s->has_tiles = 1;
    snprintf(p, sizeof(p), "%s/tiles.bin", s->dir);
    if (open_checked(p, &s->tiles, err, sizeof(err)) != 0) {
        s->has_tiles = 0;
    } else if (!tiles_index_ok(&s->tiles)) {
        fprintf(stderr, "图集: %s tiles.bin 网格非法，按无索引处理\n", s->name);
        nmbin_close(&s->tiles);
        s->has_tiles = 0;
    }
    if (s->has_tiles) {
        snprintf(p, sizeof(p), "%s/edgelist.bin", s->dir);
        if (open_checked(p, &s->edgelist, err, sizeof(err)) != 0) s->has_tiles = 0;
    }

    /* 路名池可选 */
    snprintf(p, sizeof(p), "%s/names.bin", s->dir);
    if (name_pool_open(&s->np, p) != 0)
        fprintf(stderr, "图集: %s 无路名池（不画路名标注）\n", s->name);

    /* 车道指示可选：lanes.bin + lane_names.bin 齐备才有 */
    s->has_lanes = 1;
    snprintf(p, sizeof(p), "%s/lanes.bin", s->dir);
    if (nmbin_open(p, &s->lanes) != 0 || nmbin_check(&s->lanes, err, sizeof(err)) != 0)
        s->has_lanes = 0;
    if (s->has_lanes) {
        snprintf(p, sizeof(p), "%s/lane_names.bin", s->dir);
        if (name_pool_open(&s->lnp, p) != 0) s->has_lanes = 0;
    }

    /* 视口裁剪用的 bbox。没有 manifest（旧目录）就置全域，宁可多画。 */
    if (manifest_bbox(s->dir, s->bbox) != 0) {
        s->bbox[0] = -900000000; s->bbox[1] = -1800000000;
        s->bbox[2] =  900000000; s->bbox[3] =  1800000000;
    }
    return 0;

fail:
    /* nmbin_close / name_pool_close 对全零结构都是安全空操作，
       逐个 close 一遍即可，不用记录哪些开过 */
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    nmbin_close(&s->restrictions);
    nmbin_close(&s->tiles);
    nmbin_close(&s->edgelist);
    name_pool_close(&s->np);
    nmbin_close(&s->lanes);
    name_pool_close(&s->lnp);
    return -1;
}
```

### 7. `mapset_load` 全量（`mapset.c:735-808`）

```c
int mapset_load(MapSet *ms, const char *graph_dir)
{
    memset(ms, 0, sizeof(*ms));

    /* PBF 显示层后台解码：建锁 + 初始空闲任务槽（job_prov=-1 表示无在途）。 */
    ms->dmap_mtx = sk_mutex_create();
    ms->job_prov = -1;

    /* 单省目录：下面直接有 nodes.bin */
    char p[4096];
    if (sk_path_join(p, sizeof(p), graph_dir, "nodes.bin") == 0 &&
        sk_file_exists(p)) {
        const char *nm = sk_base_name(graph_dir);
        if (mapset_add(ms, graph_dir, nm) != 0) {
            fprintf(stderr, "图集: %s 加载失败\n", graph_dir);
            return -1;
        }
        return 0;
    }

    /* 父目录：扫描含 manifest.txt 的子目录。目录枚举顺序由文件系统决定，
       先收集名字再排序，保证加载顺序（以及日志）可复现。 */
    char **names = NULL;
    int nn = 0, cap = 0;
    SkDir *d = sk_dir_open(graph_dir);
    if (!d) {
        fprintf(stderr, "图集: 既不是省目录也没有 nodes.bin：%s\n", graph_dir);
        return -1;
    }
    const char *de;
    while ((de = sk_dir_next(d)) != NULL) {
        if (de[0] == '.') continue;
        /* 跳过 sync_maps 的过渡目录：.tmp.* 是转换中的半成品，.old.* 是已换下、
           删除失败时留下的旧产物。两者都含 manifest.txt，不排除就会被当成
           一个"省"加载进来 —— 同一份数据装两遍（内存翻倍 + 渲染重复）。 */
        if (strstr(de, ".tmp.")) continue;
        if (strstr(de, ".old.")) continue;
        if (sk_path_join(p, sizeof(p), graph_dir, de) != 0) continue;
        if (!sk_is_dir(p)) continue;
        char mf[4096];
        if (sk_path_join(mf, sizeof(mf), p, "manifest.txt") != 0) continue;
        if (!sk_file_exists(mf)) continue;    /* 没有产物指纹的不算省 */
        if (nn == cap) {
            cap = cap ? cap * 2 : 16;
            char **t = realloc(names, (size_t)cap * sizeof(char *));
            if (!t) break;
            names = t;
        }
        names[nn++] = sk_strdup(de);
    }
    sk_dir_close(d);

    if (nn == 0) {
        fprintf(stderr, "图集: %s 下没有含 manifest.txt 的省目录\n", graph_dir);
        return -1;
    }
    qsort(names, (size_t)nn, sizeof(char *), cmp_str);

    int ok = 0;
    for (int i = 0; i < nn; i++) {
        if (sk_path_join(p, sizeof(p), graph_dir, names[i]) == 0 &&
            mapset_add(ms, p, names[i]) == 0) ok++;
        free(names[i]);
    }
    free(names);

    if (ok == 0) {
        fprintf(stderr, "图集: %s 下一个省都没加载成功\n", graph_dir);
        return -1;
    }
    printf("图集: 共 %d 个省\n", ms->n);
    detect_duplicates(ms);
    return 0;
}
```

### 8. `mapset_set_view` 全量（含 LRU 淘汰，`mapset.c:829-910`）

```c
void mapset_set_view(MapSet *ms, const int32_t vb[4])
{
    if (!ms || ms->n == 0) return;
    mapset_publish_display(ms);   /* 把后台线程已解完的省挂上显示层 */
    /* 边距：视口四周各扩 50%，让即将滚入的相邻省提前打开，也覆盖吸附/导航预览 */
    int32_t m  = (vb[2] - vb[0]) / 2;
    int32_t mn = (vb[3] - vb[1]) / 2;
    int32_t eb[4] = { vb[0] - m, vb[1] - mn, vb[2] + m, vb[3] + mn };
    /* 记下展开视口：publish 在下一帧顶部要看"这省还在不在视口"来决定是否
     * 兑现推迟的卸载（放在循环之前，本帧的 dispatch/LRU 也用得到）。 */
    memcpy(ms->view_last, eb, sizeof(ms->view_last));

    for (int i = 0; i < ms->n; i++) {
        MapSrc *s = &ms->srcs[i];
        int ov = bbox_overlap(s->bbox, eb);
        if (ov && !s->loaded) {
            s->loaded = (src_open_files(s) == 0);
        } else if (ov) {
            /* 视口回来了：取消上一帧记下的"待卸"（那时欠的是别人的账）。 */
            s->unload_pending = 0;
        } else if (s->loaded && !s->unload_pending) {
            /* ★ 只有真的卸掉了才改 loaded（2026-11-16）：解码在途时 src_unload
             *   返回 0，loaded 必须保持 1——文件确实还映射着，谎报 0 会让下一次
             *   视口进省重复 mmap 并拆掉 worker 依赖的 pin。推迟的账由
             *   mapset_publish_display 在解码结束时结算。 */
            if (src_unload(s)) s->loaded = 0;
        }
        /* PBF 显示层：视口进省 ⇒ 后台线程异步解码（见 dmap_worker）。
         * 不再在主线程同步解码（旧逻辑会阻塞渲染 0.6~4.4s）。解码完成前
         * 该省 has_features=0，渲染自然跳过（空白），就绪后下一帧经 publish
         * 挂上、立即显示——也就是"渐进式加载"，零卡顿。
         * ★ pbf_display_mode=1 的省走这条（含原本有 disp tile 的省——PBF
         * 显示层启用时一律由 PBF 提供显示层，不走下方 tile 同步加载；
         * 见 823 处对 !pbf_display_mode 的互斥条件）。 */
        if (ov && ms->pbf_dir[0] && s->pbf_display_mode) {
            if (!s->dmap_from_pbf) {
                mapset_dispatch_display(ms, i);   /* 无任务在途才派发，异步 */
            } else {
                s->dmap_used = ++ms->dmap_clock;  /* 已就绪才刷新 LRU */
            }
        }

        /* 显示层分 tile：视口进省 ⇒ 按视口只加载相交 tile 并拼接进
         * areas/lines/polyrefs（同步、仅 mmap 视口内少量 tile，轻量不卡）。
         * 不进省（!ov）已由 src_unload 释放拼接缓冲。失败不致命：
         * 该省 has_features=0，本帧自然不画显示层。
         * ★ 互斥：pbf_display_mode=1（PBF 显示层启用）时不走 tile——否则同一省
         * 既异步解码 PBF 又同步加载 tile，双路写 s->areas/lines/has_features 会
         * 赛跑（实测 dmap_selftest 偶发 FAIL）。--pbf-display 语义即"用 PBF 不用
         * 预建显示层"，故 tile 路径在此被抑制。 */
        if (ov && s->has_disp_tiles && !s->pbf_display_mode) {
            src_load_disp_tiles(s, eb);
        }
    }

    /* LRU 淘汰：驻留超上限时，把**不在视口内**且最久未用的省显示层丢掉。 */
    if (ms->pbf_dir[0] && ms->dmap_lru_cap > 0) {
        for (;;) {
            int live = 0;
            for (int i = 0; i < ms->n; i++)
                if (ms->srcs[i].dmap_from_pbf) live++;
            if (live <= ms->dmap_lru_cap) break;
            /* 找 LRU 且不在视口内的 */
            int victim = -1;
            uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < ms->n; i++) {
                MapSrc *s = &ms->srcs[i];
                if (!s->dmap_from_pbf) continue;
                if (bbox_overlap(s->bbox, eb)) continue;   /* 视口内，不淘汰 */
                if (s->dmap_used < oldest) { oldest = s->dmap_used; victim = i; }
            }
            if (victim < 0) break;    /* 全在视口内 ⇒ 不淘汰 */
            MapSrc *s = &ms->srcs[victim];
            pbfmap_free(&s->dmap);
            memset(&s->lines, 0, sizeof(s->lines));
            memset(&s->areas, 0, sizeof(s->areas));
            memset(&s->polyrefs, 0, sizeof(s->polyrefs));
            s->has_features = 0;
            s->dmap_from_pbf = 0;
        }
    }
}
```

`bbox_overlap`（`mapset.c:819-822`，四角交集判定）与 `src_unload`（`mapset.c:487-540`，关文件/释放缓存但保留身份）为 `set_view` 的支撑函数，完整代码（`src/map/mapset.c:487-540` 与 `src/map/mapset.c:819-822`）如下：

```c
/* src_unload：关文件/释放缓存但保留身份 */
/* 卸载：关文件 + 释放缓存，但保留身份（name/dir/bbox/dup_of/loaded）。
 * 与 src_close（整体释放，mapset_free 用）不同，这里省份槽位继续存在，
 * 只是文件不再 mmap——下次 set_view 命中视口时 src_open_files 重新打开。
 *
 * 返回 1 = 真的卸了；0 = **推迟**（后台解码正在读 nodes，不能 unmap）。
 *
 * ★ 2026-11-16 修：以前返回 void，调用方（mapset_set_view）不管结果一律
 *   `s->loaded = 0`。于是"解码在途 + 视口离开"时 loaded 与真实状态相反：文件
 *   还映射着，却报"已卸载"。接下去视口一回来就 `src_open_files()` 再开一遍——
 *   nmbin_open 在已打开的映射上重开（旧映射泄漏），并且 src_open_files 里的
 *   `dmap_inflight = 0` 顺手把 pin 拆了；此后任意一次 src_unload 就会在 worker
 *   仍在读 nodes 时 munmap ⇒ 真 UAF。返回值就是契约：调用方只能按它改 loaded。 */
static int src_unload(MapSrc *s)
{
    if (s->dmap_inflight) {
        /* 后台解码中：保留 nodes 映射，解码结束（publish）后补卸。 */
        s->unload_pending = 1;
        return 0;
    }
    s->unload_pending = 0;
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    if (s->has_restr) nmbin_close(&s->restrictions);
    /* ★ PBF 解码出来的显示层是 malloc 缓冲，nmbin_close 只管 mmap，
     * 所以要单独 pbfmap_free（否则泄漏）。 */
    if (s->dmap_from_pbf) {
        pbfmap_free(&s->dmap);
        s->dmap_from_pbf = 0;
    }
    /* ★ 显示层分 tile 的拼接缓冲也是手 malloc（mapped=0），nmbin_close 不会释放，
     * 这里先回收；普通省 has_disp_tiles=0，src_free_disp 是空操作。 */
    src_free_disp(s);
    if (s->has_contours) {
        nmbin_close(&s->contours);
        nmbin_close(&s->contour_polyrefs);
        nmbin_close(&s->contour_pts);
    }
    if (s->has_tiles) {
        nmbin_close(&s->tiles);
        nmbin_close(&s->edgelist);
    }
    name_pool_close(&s->np);
    nmbin_close(&s->lanes);
    name_pool_close(&s->lnp);
    s->has_lanes = 0;
    free(s->area_bbox);
    free(s->line_bbox);
    free(s->contour_bbox);
    memset(&s->nodes, 0, sizeof(s->nodes));
    memset(&s->edges, 0, sizeof(s->edges));
    memset(&s->restrictions, 0, sizeof(s->restrictions));
    memset(&s->lines, 0, sizeof(s->lines));
    memset(&s->areas, 0, sizeof(s->areas));
    memset(&s->polyrefs, 0, sizeof(s->polyrefs));
    memset(&s->tiles, 0, sizeof(s->tiles));
    memset(&s->edgelist, 0, sizeof(s->edgelist));
    memset(&s->np, 0, sizeof(s->np));
    s->has_restr = 0;
    s->has_features = 0;
    s->has_tiles = 0;
    s->area_bbox = NULL;
    s->line_bbox = NULL;
    s->contour_bbox = NULL;
    /* name/dir/bbox/dup_of 保留 */
    return 1;
}

/* bbox_overlap：四角交集判定 */
static int bbox_overlap(const int32_t a[4], const int32_t b[4])
{
    return !(a[2] < b[0] || a[3] < b[1] || a[0] > b[2] || a[1] > b[3]);
}
```

**补记：`src_unload` 提前返回 ≠ 已卸载（2026-11-16 修）**

`src_unload` 有两条出口：真卸（关映射）、**推迟**（`dmap_inflight`，后台正在读
`s->nodes`）。它原来返回 `void`，而调用方 `mapset_set_view` 无条件 `loaded = 0`：

```c
/* 旧代码（错） */
} else if (!ov && s->loaded) {
    src_unload(s);      /* 解码在途时啥也没干就 return */
    s->loaded = 0;      /* 但这里照样宣布"已卸载" */
}
```

`loaded` 是**全局契约**：`mapset_set_view` 用它决定要不要 `src_open_files`，
`mapset_ensure_loaded`（路由/吸附用）、`mapset_edge_lanes`、`mapset_query_tile`
也都直接读它。谎报 0 的后果分两级：

1. 视口回来后 `ov && !s->loaded` 成立 ⇒ 在**已打开的映射**上再 `nmbin_open`
   一遍（旧 mmap 泄漏、base 变）；
2. 更致命：`src_open_files` 开头那句无条件的 `dmap_inflight = 0` 把 pin 拆了，
   此后任意一次 `src_unload` 都会在 worker 仍在读 `nodes` 时 `munmap` ⇒ UAF。

修法（把"是否真卸"变成返回值，并用一本账记推迟）：

| 位置 | 职责 |
|---|---|
| `src_unload()` 返回 `int` | 1 = 真卸；0 = 推迟（置 `unload_pending`） |
| `mapset_set_view` | **只按返回值改 `loaded`**；`ov` 回来时清 `unload_pending`；已推迟的不重复调 |
| `mapset_publish_display` | 解码结束（pin 解除）后，若 `unload_pending` 且视口已不在省内 ⇒ 补卸 |
| `MapSet.view_last[4]` | 记住展开视口，publish 判断"还在不在视口"；由 `set_view` 每帧写入 |
| `src_open_files` | 在途时直接返回 -1（**不动 pin、不重开**；2026-11-17：返回 0 会谎报 loaded，改回 -1 让调用方下帧重试），真重开时才清 `dmap_failed` |

**判据（`dmap_selftest` 判据 5，会失败）**：解码在途时把视口挪到空海域，断言
`loaded == 1` 且 `nodes.data != NULL`；等解码结束后再断言 `loaded == 0` 且
`nodes.data == NULL`。把 `set_view` 临时改回旧写法实测会打印

```
ASSERT-FAIL  解码在途时离省：loaded 被置 0（文件其实还映射着——本次修的 bug）
DMAP-FAIL
```

rc=1 —— 这条判据不是"没崩就算过"。顺带给该工具加了省名参数（缺省自动挑第一个
`sources/` 里真有 pbf 的省），避免数据不全的环境把"缺数据"误报成"代码坏了"。

**补记：解码产物是手 malloc ⇒ 三处"没人 free"的出口（2026-11-16 修）**

一省显示层（`lines`/`areas`/`polyrefs`）是 `memfile_finish()` 里三块 `malloc`，
`mapped=0`。它们**不在 mmap 里**，也不归 `nmbin_close` 管 —— 少一处 `free` 就是
"内存慢慢涨"：进程照跑、渲染正确、别的断言全绿，只有长时间开关窗口才看得出。
三处漏点都在"结果没有归属"的出口上：

| 出口 | 旧代码 | 后果 |
|---|---|---|
| `dmap_worker` 让出（`dmap_quit` 在解码途中置位） | `if (!ok) pbfmap_free(&m)` —— **条件写反** | 失败的半成品被释放（本来也没多少），**成功的**产物没人管：没进 `job_result`（马上退出不 publish）、也没挂到任何 `src`（`src_close` 只清挂上去的）⇒ `mongolia` 实测每次退出漏 **44.8 MB** |
| `mapset_free` | 只 `destroy` 锁，不看 `job_result` | worker 已解完、主线程没轮到 `publish` 就退出 ⇒ 这份待收割产物漏掉 |
| `src_close`（`mapset_free` 用） | 只 `nmbin_close` + `memset`，**完全不碰 `s->dmap`** | 退出时凡已挂上显示层的省，整省漏掉（`macau` 1.1 MB / 一省几十 MB） |

修法：让"谁 malloc 谁记账"，把泄漏变成可断言的条件。`pbfmap.c` 里加一个按
`data_len` 配平的字节账（`memfile_finish` 加、`pbfmap_free` 减，`__atomic` 因为
跨 worker/主线程），出口一律无条件 `pbfmap_free`（幂等，零值/半成品都安全）：

```c
        /* dmap_worker：退出时放弃这次结果 —— 成功失败都要收 */
        if (ms->dmap_quit) {
            pbfmap_free(&m);
            ms->job_prov = -1;
            break;
        }
```

**判据（`dmap_selftest` 判据 6，会失败）**：两种退出姿势各跑一次——① 解码完成后
`mapset_free`（命中 `src_close`）、② 解码途中 `mapset_free`（命中 worker 让出），
断言 `pbfmap_live_bytes()` 回到基线（`== 0`）。把两处 `free` 改回旧写法实测：

```
ASSERT-FAIL  退出前解码已完成（src_close）：退出后多出 1.1 MB 解码缓冲没释放
ASSERT-FAIL  解码途中退出（dmap_worker 让出）：退出后多出 44.8 MB 解码缓冲没释放
DMAP-FAIL
```

注意两个坑：① 判据 5 收尾**不能**把视口挪回省——那会又派发一次解码，判据 6 的
基线就被外层 `MapSet` 的活缓冲污染（实测凭空多 1.1 MB）；② `leak_case` 必须用
**增量**（`after == base`）而不是绝对值，否则任何"还没 free 的合法在途缓冲"都
会误判。

**补记：`mapset_free` 的等待 < 解码耗时 ⇒ 泄漏 + UAF（2026-11-17 修）**



上一条补记修好了"结果没人 free"，但没修"释放时 worker 还没停"。`mapset_free` 置

`dmap_quit` 后只等 10s，超时**照样**销毁锁、`src_close` 全省、`memset(ms)`——而

aarch64 实机 hebei（117 MB pbf）解码 >10s：`memset` 还把 `dmap_quit` 清回 0，worker

永远看不到退出标志，解完后把结果写进已释放的 `ms->job_result`（实测 **+49.2 MB**

泄漏），期间 `dmap_progress_cb` 去锁已销毁的互斥量。修法是**协作式中止**，把"等

整段解码跑完"压缩成"等当前 blob 收尾"：



- `pbfmap.h`/`pbfmap.c` 新增 `PbfMapAbort` 钩子与 `pbfmap_decode_ex()`（旧

  `pbfmap_decode` 变包装）：主扫描循环**每个 blob 前**、lines/areas 组装循环里检查

  `abort_fn()`，中止时内部清干净局部缓冲返回 -1（blob 约百 KB，粒度毫秒级）。

- `dmap_worker` 传 `dmap_abort_check`（读 `volatile ms->dmap_quit`）；`dmap_quit`

  因此改为 `volatile`（钩子在 worker 线程无锁读）。

- `mapset_free` 改返回 `int`：等到 `dmap_stopped` 才释放；万一超时**什么都不释放**

  并返回 -1（宁可漏，不可悬）——调用方按契约处理：`app_reload_maps` 保留旧图集可

  重试、`app_shutdown` 跳过释放（进程退出回收）、`dmap_selftest` 收尾重试直至停。



顺带把 `src_open_files` 的"解码在途"防御分支由 `return 0` 改回 `return -1`：返回 0

会让调用方置 `loaded=1` 而文件其实一个都没开——那才是更深的谎报；返回 -1 保持

`loaded=0` 下帧重试，状态永远与真实一致。



**判据（`dmap_selftest` 判据 6）**：修复前本机实测

`ASSERT-FAIL  解码途中退出（dmap_worker 让出）：退出后多出 49.2 MB 解码缓冲没释放`；

修复后 `本例占 18.9 MB → 退出后 0.0 MB`，`DMAP-OK`。



本节 §5–§9 六个逐字块已按 2026-11-17 源码回源重贴（含 `dmap_quit` 加 `volatile`、

`src_open_files` 返回 -1 两处内容性变化；其余仅行号平移）。

### 9. `dup_of` 检测：`detect_duplicates`（`mapset.c:648-728`）

```c
#define DUP_SAMPLE 1000

static void detect_duplicates(MapSet *ms)
{
    for (int i = 0; i < ms->n; i++) ms->srcs[i].dup_of = -1;

    for (int i = 0; i < ms->n; i++) {
        MapSrc *a = &ms->srcs[i];
        if (!a->has_tiles) continue;
        uint64_t na = a->nodes.hdr.rec_count;
        if (na == 0) continue;
        for (int j = 0; j < ms->n; j++) {
            if (i == j) continue;
            MapSrc *b = &ms->srcs[j];
            if (!b->has_tiles) continue;
            uint64_t nb = b->nodes.hdr.rec_count;
            if (nb < na) continue;
            if (a->bbox[0] < b->bbox[0] || a->bbox[1] < b->bbox[1] ||
                a->bbox[2] > b->bbox[2] || a->bbox[3] > b->bbox[3])
                continue;                       /* bbox 不包含 */

            /* ★ 采样必须从 edgelist 取，不能从 nodes 取：瓦片索引里登记的
               是每条边的 from 节点，只作为 to 出现的节点（单行道终点等）
               根本不在索引里，拿它们采样会把命中率拉到 60% 上下，误判为
               "不包含"。路由真正关心的是有出边的路口，正好是 edgelist。 */
            uint64_t nea = a->edgelist.hdr.rec_count;
            if (nea == 0) continue;
            uint64_t stride = nea / DUP_SAMPLE;
            if (stride == 0) stride = 1;
            uint64_t tested = 0, hit = 0;
            for (uint64_t n = 0; n < nea && tested < DUP_SAMPLE; n += stride) {
                uint64_t ck = xl_from_key(a, n);
                if (ck == ~0ULL) continue;
                int32_t la = coord_key_lat(ck), lo = coord_key_lon(ck);
                double wx, wy;
                sk_mercator((double)la / 1e7, (double)lo / 1e7, &wx, &wy);
                double Z = (double)(1u << SK_TILE_Z);
                int tx = (int)(wx * Z), ty = (int)(wy * Z);
                tested++;
                if (tile_has_coord(b, tx, ty, ck)) hit++;
            }
            if (tested >= 100 && hit * 100 >= tested * 99) {
                a->dup_of = j;
                printf("图集: %s 的数据被 %s 完全包含（抽样 %llu/%llu 命中），"
                       "路由缝合时跳过其副本\n",
                       a->name, b->name,
                       (unsigned long long)hit, (unsigned long long)tested);
                break;
            }
        }
    }
}

static int mapset_add(MapSet *ms, const char *dir, const char *name)
{
    if (ms->n == ms->cap) {
        int ncap = ms->cap ? ms->cap * 2 : 8;
        MapSrc *ns = realloc(ms->srcs, (size_t)ncap * sizeof(MapSrc));
        if (!ns) return -1;
        ms->srcs = ns;
        ms->cap = ncap;
    }
    MapSrc *s = &ms->srcs[ms->n];
    if (src_open(s, dir, name) != 0) return -1;
    s->loaded = 1;

    if (ms->n == 0) {
        memcpy(ms->bbox, s->bbox, sizeof(ms->bbox));
    } else {
        if (s->bbox[0] < ms->bbox[0]) ms->bbox[0] = s->bbox[0];
        if (s->bbox[1] < ms->bbox[1]) ms->bbox[1] = s->bbox[1];
        if (s->bbox[2] > ms->bbox[2]) ms->bbox[2] = s->bbox[2];
        if (s->bbox[3] > ms->bbox[3]) ms->bbox[3] = s->bbox[3];
    }
    ms->n++;
    printf("图集: + %-12s 节点 %-10llu 边 %-10llu\n",
           s->name,
           (unsigned long long)s->nodes.hdr.rec_count,
           (unsigned long long)s->edges.hdr.rec_count);
    return 0;
}
```

### 10. `mapset_coverage` 与 `coverage_locate`（`coverage.c:38-94`、`coverage.c:211-278`）

```c
enum { COV_NONE = 0, COV_BBOX_ONLY = 1, COV_HAS_ROAD = 2, COV_UNKNOWN = -1 };

int mapset_coverage(const MapSet *ms, double lat, double lon, double radius_m,
                    char *prov_out, size_t cap)
{
    if (prov_out && cap) prov_out[0] = '\0';
    if (!ms || ms->n == 0) return COV_NONE;

    int32_t lat_e7 = (int32_t)(lat * 1e7);
    int32_t lon_e7 = (int32_t)(lon * 1e7);

    /* ---- 粗判：落在哪个省的 bbox 内 ---- */
    int hit = -1;
    for (int i = 0; i < ms->n; i++) {
        const MapSrc *s = &ms->srcs[i];
        if (lat_e7 < s->bbox[0] || lon_e7 < s->bbox[1] ||
            lat_e7 > s->bbox[2] || lon_e7 > s->bbox[3])
            continue;
        mapset_ensure_loaded((MapSet *)ms, i);
        if (hit < 0) hit = i;
    }
    if (hit < 0) return COV_NONE;                 /* 一个省的 bbox 都没盖住 */

    int detail = mapset_detail_prov(ms, lat_e7, lon_e7, hit);
    if (detail < 0 || detail >= ms->n) detail = hit;
    if (prov_out && cap) snprintf(prov_out, cap, "%s", ms->srcs[detail].name);

    /* 细判：那附近到底有没有路 */
    int have_index = 0;
    for (int i = 0; i < ms->n; i++)
        if (ms->srcs[i].loaded && ms->srcs[i].has_tiles) { have_index = 1; break; }
    if (!have_index) return COV_UNKNOWN;

    double wx, wy;
    sk_mercator(lat, lon, &wx, &wy);
    double Z = (double)(1u << SK_TILE_Z);
    int cx = (int)(wx * Z), cy = (int)(wy * Z);

    double tile_m = 40075000.0 / Z * cos(lat * 3.14159265358979 / 180.0);
    if (tile_m < 1.0) tile_m = 1.0;
    int r = (int)(radius_m / tile_m);
    if (r < 1) r = 1;
    if (r > 3) r = 3;                             /* 最多 7×7，够了 */

    CovHit h;
    if (tiles_have_edge(ms, cx, cy, r, &h) > 0) {
        if (h.prov >= 0 && h.prov < ms->n && prov_out && cap)
            snprintf(prov_out, cap, "%s", ms->srcs[h.prov].name);
        return COV_HAS_ROAD;
    }
    return COV_BBOX_ONLY;
}

int coverage_locate(const MapSet *ms, double lat, double lon, CovPlace *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->nearest_km = -1.0;
    if (!ms || ms->n == 0) return -1;

    int32_t lat_e7 = (int32_t)(lat * 1e7);
    int32_t lon_e7 = (int32_t)(lon * 1e7);

    /* ---- 落在哪个省的 bbox 里 ---- */
    int hit = -1;
    for (int i = 0; i < ms->n; i++) {
        const MapSrc *s = &ms->srcs[i];
        if (lat_e7 < s->bbox[0] || lon_e7 < s->bbox[1] ||
            lat_e7 > s->bbox[2] || lon_e7 > s->bbox[3])
            continue;
        if (hit < 0) hit = i;
    }

    if (hit >= 0) {
        int detail = mapset_detail_prov(ms, lat_e7, lon_e7, hit);
        if (detail < 0 || detail >= ms->n) detail = hit;
        const char *id = ms->srcs[detail].name;
        const char *cn = prov_cn(id);
        snprintf(out->prov_id, sizeof(out->prov_id), "%s", id);
        snprintf(out->prov,    sizeof(out->prov),    "%s", (cn && *cn) ? cn : id);
        snprintf(out->country, sizeof(out->country), "%s", (cn && *cn) ? "中国" : "");
        out->nearest_km = 0.0;
        snprintf(out->dl_name,  sizeof(out->dl_name),  "%s", id);
        snprintf(out->dl_label, sizeof(out->dl_label), "%s", (cn && *cn) ? cn : id);
        return detail;
    }

    /* ---- 一个 bbox 都没盖住：先用省会表推断"大致是哪个省"，再报距离 ---- */
    double nearest_loaded_km = 1e18;
    for (int i = 0; i < ms->n; i++) {
        double d = bbox_dist_km(ms->srcs[i].bbox, lat_e7, lon_e7);
        if (d < nearest_loaded_km) nearest_loaded_km = d;
    }

    double cap_km = -1.0;
    int ci = nearest_capital(lat, lon, &cap_km);
    if (ci >= 0) {
        out->prov_guessed = 1;
        out->nearest_km   = cap_km;
        snprintf(out->prov_id, sizeof(out->prov_id), "%s", CAPITAL[ci].id);
        snprintf(out->prov,    sizeof(out->prov),    "%s", CAPITAL[ci].cn);
        snprintf(out->dl_name,  sizeof(out->dl_name),  "%s", CAPITAL[ci].id);
        snprintf(out->dl_label, sizeof(out->dl_label), "%s", CAPITAL[ci].cn);
    }
    if (nearest_loaded_km < 1e17)
        out->nearest_loaded_km = nearest_loaded_km;

    /* 国别：只有"离某个已加载省足够近"才敢说中国境内 */
    if (nearest_loaded_km <= COV_INLAND_KM)
        snprintf(out->country, sizeof(out->country), "%s", "中国");

    return -1;
}
```

`CovPlace` 结构与 `coverage_hint`（生成面向用户文案）的实现完整如下（`src/map/coverage.h:35-47` 与 `src/map/coverage.c:280-387`）：

```c
/* coverage.h:35-47 —— CovPlace */
typedef struct {
    char   country[24];            /* "中国"；判断不出来（多半在境外）时为空串 */
    char   prov[COV_PROV_MAX];     /* 中文省名 "河北"；无则空 */
    char   prov_id[COV_PROV_MAX];  /* 拼音目录名 "hebei"（= 已加载省名 / 下载叶子名） */
    char   city[64];               /* 地级市 "廊坊市"；由上层用地名库补（见 label_nearest_admin） */
    char   district[64];           /* 区/县 "广阳区"；同上 */
    int    prov_guessed;           /* 1 = prov 是"按最近省会推断"的，不是 bbox 命中的 */
    double nearest_km;             /* prov_guessed ? 到最近省会的距离 : 到最近已加载省的距离；
                                    * 落在已加载省内为 0，无法算为 -1 */
    double nearest_loaded_km;      /* 到最近**已加载**省 bbox 的距离（判国别用，无实证时为 -1） */
    char   dl_name[COV_PROV_MAX];  /* 建议下载的 Geofabrik 叶子名（如 "hebei"）；无建议为空 */
    char   dl_label[COV_PROV_MAX]; /* 建议下载的显示名（如 "河北"）；无建议为空 */
} CovPlace;
```

```c
/* coverage.c:280-387 —— coverage_hint */
void coverage_hint(const MapSet *ms, double lat, double lon, int cov,
                   const CovPlace *pl, char *out, size_t cap)
{
    if (!out || !cap) return;
    out[0] = '\0';

    /* 已加载的省列出来，让人一眼看出自己手上有什么 */
    char provs[512];
    provs[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < ms->n && used < sizeof(provs) - 32; i++) {
        int n = snprintf(provs + used, sizeof(provs) - used, "%s%s",
                         i ? " " : "", ms->srcs[i].name);
        if (n > 0) used += (size_t)n;
    }

    if (cov == COV_HAS_ROAD) {
        snprintf(out, cap, "有地图数据（%s）。",
                 (pl && pl->prov[0]) ? pl->prov : "—");
        return;
    }

    /* ---- "这是哪儿"：国家 / 省 / 市 / 区，查到几层报几层 ----
     * 用"逐段追加 + 空段跳过"拼，不要写成 %s%s%s 的定长模板：某个字段为空时
     * 会在句尾留下多余空格（实测输出过"中国 河北 。"这种带空格句号）。 */
    char where[224];
    size_t wl = 0;
    where[0] = '\0';
    {
        const char *parts[4] = {
            (pl && pl->country[0])  ? pl->country  : "",
            (pl && pl->prov[0])     ? pl->prov     : "",
            (pl && pl->city[0])     ? pl->city     : "",
            (pl && pl->district[0]) ? pl->district : "",
        };
        for (int i = 0; i < 4; i++) {
            if (!parts[i][0]) continue;
            int n = snprintf(where + wl, sizeof(where) - wl, "%s%s",
                             wl ? " · " : "", parts[i]);
            if (n > 0) wl += (size_t)n;
        }
    }

    const char *country = (pl && pl->country[0]) ? pl->country : "";
    const char *prov    = (pl && pl->prov[0])    ? pl->prov    : "";

    if (pl && pl->nearest_km > 1.0) {
        /* 在已加载省之外。四种说法，各有各的把握程度 —— 不要硬凑成一句：
         *   ① 境内（离已加载省近）且推断出省 ⇒ 直接说省，并注明"推断"
         *   ② 境外/太远但推断出省         ⇒ 报"可能境外"，省只作参考
         *   ③ 无省表可用                 ⇒ 只能说不确定
         */
        const char *how = (pl->prov_guessed && prov[0])
                              ? "（按最近省会推断）" : "";
        if (*country && prov[0])
            snprintf(where, sizeof(where),
                     "%s境内、但该省未下载；大致在 %s%s，距 %.0f km",
                     country, prov, how, pl->nearest_km);
        else if (*country)
            snprintf(where, sizeof(where),
                     "%s境内、但不在已加载的省份里（距最近的省约 %.0f km）",
                     country, pl->nearest_loaded_km);
        else if (prov[0])
            snprintf(where, sizeof(where),
                     "可能在境外（已加载省份之外）；最近的省会参考 %s%s，距 %.0f km",
                     prov, how, pl->nearest_km);
        else
            snprintf(where, sizeof(where), "无法判断（尚未加载任何省份数据）");
    } else if (!where[0]) {
        snprintf(where, sizeof(where), "未知区域");
    }

    const char *what =
        (cov == COV_NONE)      ? "这里没有地图数据" :
        (cov == COV_BBOX_ONLY) ? "这里在数据范围内，但附近没有路网"
                                 "（多半是水域、荒漠或尚未采集）" :
                                 "无法判断（已加载的省都没有空间索引）";

    /* ---- "该怎么办"：COV_NONE 才该下载；COV_BBOX_ONLY 是"数据有了、这块没路"，
     *      此时建议下载**已经加载的省**毫无意义（实测输出过"建议下载：河北"，
     *      而河北明明已加载）。这条分支必须分开写。 ---- */
    char dl[288];
    if (cov == COV_BBOX_ONLY) {
        if (prov[0])
            snprintf(dl, sizeof(dl),
                     "%s的数据已加载，此处确实没有路网（水域/未采集）；"
                     "换个位置或继续浏览即可", prov);
        else
            snprintf(dl, sizeof(dl),
                     "该省数据已加载，此处确实没有路网；换个位置或继续浏览即可");
    } else if (pl && pl->dl_label[0]) {
        snprintf(dl, sizeof(dl),
                 "建议下载：%s（『地图 → 下载全球地图』会直接定位到这一项）",
                 pl->dl_label);
    } else {
        snprintf(dl, sizeof(dl),
                 "建议下载：在『地图 → 下载全球地图』里按国家/省份选择");
    }

    snprintf(out, cap,
             "%s —— %s。\n"
             "位置 %.5f, %.5f    已加载 %d 个省：%s\n"
             "%s\n"
             "（『地图 → 下载全球地图』下载后会自动转换并加载，无需手工跑脚本。）\n"
             "数据来源 Geofabrik https://download.geofabrik.de/ ，"
             "自选范围可用 BBBike https://extract.bbbike.org/ 。",
             what, where, lat, lon, ms->n, provs[0] ? provs : "（无）", dl);
}
```

### 11. `autobuild_repair` 全量（`autobuild.c:862-986`）

```c
int autobuild_repair(const char *graph_dir, const AutoBuildOpt *opt,
                     AutoBuildStat *st_out)
{
    AutoBuildStat st;
    memset(&st, 0, sizeof(st));
    double t0 = now_ms();

    AutoBuildOpt o;
    memset(&o, 0, sizeof(o));   /* opt==NULL 时 py/chunks_script/lm_tool 必须为 0(NULL) */
    o.enable  = 1;
    if (opt) o = *opt;

    char src_dir[4096], tool[4096];
    if (o.src_dir && *o.src_dir) {
        snprintf(src_dir, sizeof(src_dir), "%s", o.src_dir);
    } else if (find_src_dir(src_dir, sizeof(src_dir), graph_dir) != 0) {
        fprintf(stderr, "[自动重建] 探测不到源地图目录（sources/），跳过自检；"
                        "可用 --sources=<目录> 指定。\n");
        goto done;
    }

    char single_name[256] = "";
    int single = is_single_prov(graph_dir, src_dir, single_name, sizeof(single_name));

    char parent[4096];
    if (single) {
        snprintf(parent, sizeof(parent), "%s", graph_dir);
        char *slash = (char *)sk_last_sep(parent);
        if (slash && slash != parent) *slash = '\0';
        else snprintf(parent, sizeof(parent), ".");
    } else {
        snprintf(parent, sizeof(parent), "%s", graph_dir);
    }

    NameList nl = { NULL, 0, 0 };
    if (single) {
        nl_add(&nl, single_name);
    } else {
        list_provs(src_dir, &nl);
        list_existing_provs(graph_dir, &nl);   /* 补上"没有 pbf 的省目录" */
    }
    char **names = nl.v;
    int nn = nl.n;
    if (nn > 1) qsort(names, (size_t)nn, sizeof(char *), cmp_str);

    /* 转换器只在真的要干活时才找，别让正常启动多一次探测开销 */
    int have_tool = 0;
    for (int i = 0; i < nn; i++) {
        const char *name = names[i];
        char pbf[4096], prov_dir[4096], why[256];
        st.checked++;          /* 扫到的每个目录都算检查过，包括"没有原料"的 */

        if (single) {
            size_t gl = strlen(graph_dir);
            if (gl >= sizeof(prov_dir)) continue;
            memcpy(prov_dir, graph_dir, gl + 1);
        }
        else if (sk_path_join(prov_dir, sizeof(prov_dir), graph_dir, name) != 0)
            continue;                        /* 路径过长，跳过这个省 */

        if (find_pbf(src_dir, name, pbf, sizeof(pbf)) != 0) {
            /* 源都没有：只有在产物也不可用时才值得喊一声 */
            if (prov_check(prov_dir, "(无)", why, sizeof(why)) != PV_OK) {
                fprintf(stderr, "[自动重建] %s 产物不可用（%s），但 sources/ 下没有 "
                                "%s.osm.pbf —— 没有原料，无法重建。\n",
                        name, why, name);
                st.nosrc++;
            }
            continue;
        }

        int pv = prov_check(prov_dir, pbf, why, sizeof(why));
        if (pv == PV_OK) { st.ok++; continue; }

        if (!o.enable) {
            fprintf(stderr, "[自动重建] %s 需要重建（%s）。已用 --no-autobuild 关闭"
                            "自动重建，手工执行：\n"
                            "           ./scripts/sync_maps.sh --only=%s\n",
                    name, why, name);
            st.skipped++;
            continue;
        }

        if (!have_tool) {
            if (o.tool && *o.tool) snprintf(tool, sizeof(tool), "%s", o.tool);
            else if (find_tool(tool, sizeof(tool)) != 0) {
                fprintf(stderr, "[自动重建] 找不到 skedaddle_graph_extract，无法自动重建。"
                                "手工执行：./scripts/sync_maps.sh\n");
                st.failed += (nn - i);
                break;
            }
            have_tool = 1;
        }

        fprintf(stderr, "[自动重建] %s 需要重建：%s\n", name, why);
        if (rebuild_one(parent, prov_dir, name, pbf, tool) == 0) st.rebuilt++;
        else st.failed++;
    }

    /* 省循环之后再补图集级旁路产物：必须在 names 释放前调用，且必须能看到
     * st.rebuilt（有省被重建 ⇒ 三样全部重算）。 */
    repair_sidecars(graph_dir, parent, src_dir, single, names, nn, &o, &st);

    for (int i = 0; i < nn; i++) free(names[i]);
    free(names);

done:
    st.elapsed_ms = now_ms() - t0;
    if (st.checked && (st.rebuilt || st.failed || st.nosrc || st.skipped))
        fprintf(stderr,
                "[自动重建] 检查 %d 省：完好 %d、重建 %d、失败 %d、无源 %d、跳过 %d"
                "（%.0f ms）\n",
                st.checked, st.ok, st.rebuilt, st.failed, st.nosrc, st.skipped,
                st.elapsed_ms);
    if (st.sidecars_checked)
        fprintf(stderr,
                "[自动重建] 旁路产物：补齐 %d、失败 %d、跳过 %d、块表降级 %d\n",
                st.sidecars_rebuilt, st.sidecars_failed, st.sidecars_skipped,
                st.sidecars_degraded);
    if (st_out) *st_out = st;
    return 0;
}
```

`prov_check`（五条判据：目录缺失/文件不全/binfmt 校验失败/版本不符/源指纹不符）、`rebuild_one`、`find_tool`/`find_src_dir`/`find_pbf`、`lock_acquire`/`lock_release` 等支撑函数为完整自愈逻辑，完整代码（`src/map/autobuild.c:62-116` 与 `src/map/autobuild.c:175-377`）如下：

```c
/* autobuild.c:62-116 —— 工具/源目录/源 pbf 定位 + 并发锁辅助 */
static int find_tool(char *out, size_t cap)
{
    char exe[4096];
    if (sk_exe_path(exe, sizeof(exe)) == 0) {
        char dir[4096];
        size_t n = strlen(exe);
        if (n < sizeof(dir)) {
            memcpy(dir, exe, n + 1);
            char *slash = (char *)sk_last_sep(dir);
            if (slash) {
                *slash = '\0';
                if (sk_which(dir, "skedaddle_graph_extract", out, cap) == 0) return 0;
                char sub[4096];
                if (sk_path_join(sub, sizeof(sub), dir, "build") == 0 &&
                    sk_which(sub, "skedaddle_graph_extract", out, cap) == 0) return 0;
                char up[4096];
                if (sk_path_join(up, sizeof(up), dir, "..") == 0 &&
                    sk_which(up, "skedaddle_graph_extract", out, cap) == 0) return 0;
            }
        }
    }
    return sk_find_in_path("skedaddle_graph_extract", out, cap);
}

/* sources/ 在哪：从 graph_dir 逐级往上找，最多 6 级 */
static int find_src_dir(char *out, size_t cap, const char *graph_dir)
{
    char cur[4096];
    snprintf(cur, sizeof(cur), "%s", graph_dir);
    size_t n = strlen(cur);
    while (n > 1 && (cur[n - 1] == '/' || cur[n - 1] == '\\')) cur[--n] = '\0';

    for (int i = 0; i < 6; i++) {
        if (sk_path_join(out, cap, cur, "sources") == 0 && sk_is_dir(out)) return 0;
        char *slash = (char *)sk_last_sep(cur);
        if (!slash || slash == cur) break;
        *slash = '\0';
    }
    snprintf(out, cap, "sources");
    return sk_is_dir(out) ? 0 : -1;
}

/* 该省对应的源 pbf（两种后缀都认）。找到返回 0 并填 pbf 路径。 */
static int find_pbf(const char *src_dir, const char *name, char *out, size_t cap)
{
    char base[512];
    int n = snprintf(base, sizeof(base), "%s.osm.pbf", name);
    if (n >= 0 && (size_t)n < sizeof(base) &&
        sk_path_join(out, cap, src_dir, base) == 0 && sk_file_exists(out)) return 0;

    n = snprintf(base, sizeof(base), "%s.pbf", name);
    if (n >= 0 && (size_t)n < sizeof(base) &&
        sk_path_join(out, cap, src_dir, base) == 0 && sk_file_exists(out)) return 0;
    return -1;
}
```

```c
/* autobuild.c:175-377 —— prov_check（五条判据） + 并发锁 + rebuild_one */
static int prov_check(const char *dir, const char *pbf, char *why, size_t cap)
{
    char p[4096];

    /* 1) 产物目录在不在 */
    if (!sk_is_dir(dir)) {
        snprintf(why, cap, "%s", PV_MISSING_TXT);
        return PV_MISSING;
    }
    /* 2) 必需文件齐不齐（与 sync_maps 同一份清单） */
    if (sk_path_join(p, sizeof(p), dir, "manifest.txt") != 0 ||
        !sk_file_exists(p)) {
        snprintf(why, cap, "%s（缺 manifest.txt，上次转换没走完）", PV_INCOMPLETE_TXT);
        return PV_INCOMPLETE;
    }
    static const char *need[] = { "nodes.bin", "edges.bin" };
    for (size_t i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
        if (sk_path_join(p, sizeof(p), dir, need[i]) != 0) {
            snprintf(why, cap, "%s（路径过长）", PV_INCOMPLETE_TXT);
            return PV_INCOMPLETE;
        }
        if (!sk_file_exists(p)) {
            snprintf(why, cap, "%s（缺 %s）", PV_INCOMPLETE_TXT, need[i]);
            return PV_INCOMPLETE;
        }
    }
    /* 3) 二进制自洽性（截断/半截文件在这里现形） */
    if (bin_ok(dir, "nodes.bin", why, cap) != 0) return PV_CORRUPT;
    if (bin_ok(dir, "edges.bin", why, cap) != 0) return PV_CORRUPT;

    /* 4) 格式版本 */
    char v[64];
    if (mani_get(dir, "binfmt_version", v, sizeof(v)) == 0) {
        int ver = atoi(v);
        if (ver > 0 && ver != NMBIN_VERSION) {
            snprintf(why, cap, "二进制格式升级 v%d → v%d", ver, NMBIN_VERSION);
            return PV_STALE;
        }
    }
    /* 5) 源指纹：源 pbf 换了就该重转 */
    uint64_t sb = 0;
    int64_t  sm = 0;
    if (sk_stat_file(pbf, &sb, &sm) != 0) { sb = 0; sm = 0; }
    if (mani_get(dir, "src_bytes", v, sizeof(v)) == 0) {
        uint64_t mb = strtoull(v, NULL, 10);
        if (sb && mb && mb != sb) {
            snprintf(why, cap, "源文件大小变了（%llu → %llu 字节）",
                     (unsigned long long)mb, (unsigned long long)sb);
            return PV_STALE;
        }
    }
    if (mani_get(dir, "src_mtime", v, sizeof(v)) == 0) {
        int64_t mm = strtoll(v, NULL, 10);
        if (sm && mm && mm != sm) {
            snprintf(why, cap, "源文件被换过了（mtime 不同）");
            return PV_STALE;
        }
    }
    why[0] = '\0';
    return PV_OK;
}

/* ------------------------------------------------------------------ */
/* 并发锁：两个实例同时发现缺失时，只有一个去转                            */
/* ------------------------------------------------------------------ */

static void lock_path(char *out, size_t cap, const char *parent, const char *name)
{
    char nm[512];
    int n = snprintf(nm, sizeof(nm), "%s.building", name);
    if (n < 0 || (size_t)n >= sizeof(nm) || sk_path_join(out, cap, parent, nm) != 0)
        out[0] = '\0';
}

static int lock_pid_alive(const char *lp)
{
    FILE *f = fopen(lp, "r");
    if (!f) return 0;
    int pid = 0;
    if (fscanf(f, "%d", &pid) != 1) pid = 0;
    fclose(f);
    return sk_pid_alive(pid);
}

/* 0 = 拿到锁；-1 = 拿不到（超时）。锁里写自己的 pid，便于识别过期锁。 */
static int lock_acquire(const char *parent, const char *name)
{
    char lp[4096];
    lock_path(lp, sizeof(lp), parent, name);
    sk_mkdir_p(parent);

    for (int try = 0; try < 360; try++) {          /* 最多等约 3 分钟 */
        char b[32];
        snprintf(b, sizeof(b), "%d\n", sk_get_pid());
        if (sk_create_exclusive(lp, b) == 0) return 0;
        if (!lock_pid_alive(lp)) {                 /* 上一个人崩了，锁是孤儿 */
            sk_unlink(lp);
            continue;
        }
        if (try == 0)
            fprintf(stderr, "[自动重建] %s 有另一个进程正在转换，等待中…\n", name);
        sk_sleep_ms(500);
    }
    return -1;
}

static void lock_release(const char *parent, const char *name)
{
    char lp[4096];
    lock_path(lp, sizeof(lp), parent, name);
    sk_unlink(lp);
}

/* ------------------------------------------------------------------ */
/* 重建一个省                                                           */
/* ------------------------------------------------------------------ */

static int run_extract(const char *tool, const char *pbf, const char *dir)
{
    /* fork 会把 stdio 缓冲区复制一份，先冲干净（平台层内部也做一次） */
    fflush(NULL);
    char outarg[4224];      /* 路径 buffer(4096) + "--out=" 还有富余 */
    if (snprintf(outarg, sizeof(outarg), "--out=%s", dir) >= (int)sizeof(outarg))
        return -1;
    char *const av[] = { (char *)tool, outarg, (char *)pbf, NULL };
    int code = 0;
    if (sk_spawn_wait(tool, av, &code) != 0) return -1;
    return code == 0 ? 0 : -1;
}

/* 让位目录：prov_dir 同级 + ".old.<pid>"。带 .old. 是刻意的——
   mapset_load 会跳过 .old.* / .tmp.*，不会被当成一个省加载进来。 */
static int aside_path(char *out, size_t cap, const char *prov_dir)
{
    int n = snprintf(out, cap, "%s.old.%d", prov_dir, sk_get_pid());
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* 返回 0 = 重建成功 */
static int rebuild_one(const char *graph_parent, const char *prov_dir,
                       const char *name, const char *pbf, const char *tool)
{
    if (lock_acquire(graph_parent, name) != 0) {
        fprintf(stderr, "[自动重建] %s 等不到转换锁，放弃重建\n", name);
        return -1;
    }

    /* 旧产物先清掉：留着会和转换器新写的文件混在一起（比如更大的 edges.bin
       配上新的 nodes.bin），出来的图是自相矛盾的。删不掉就改名让位 ——
       名字带 .old. 是因为 mapset_load 会跳过 .old.* / .tmp.*，不会被当成
       一个省加载进来（同一份数据装两遍）。 */
    if (sk_is_dir(prov_dir)) {
        char aside[4224];
        if (aside_path(aside, sizeof(aside), prov_dir) != 0) {
            fprintf(stderr, "[自动重建] %s 路径过长，放弃重建\n", name);
            lock_release(graph_parent, name);
            return -1;
        }
        if (sk_rmtree(prov_dir) != 0 && sk_rename(prov_dir, aside) != 0) {
            fprintf(stderr, "[自动重建] %s 旧产物清不掉（%s），放弃重建\n",
                    name, strerror(errno));
            lock_release(graph_parent, name);
            return -1;
        }
    }

    fprintf(stderr, "[自动重建] %s 转换中（%s）…\n", name, pbf);
    double t0 = now_ms();
    int rc = run_extract(tool, pbf, prov_dir);
    double ms = now_ms() - t0;

    if (rc != 0) {
        fprintf(stderr,
                "[自动重建] %s 转换失败（%.1f s）。源 pbf 可能已损坏，建议挪到 "
                "sources/_bad/ 后重试；\n"
                "           也可手工执行：%s --out=%s %s\n",
                name, ms / 1000.0, tool, prov_dir, pbf);
        lock_release(graph_parent, name);
        return -1;
    }

    char why[256] = "";
    int pv = prov_check(prov_dir, pbf, why, sizeof(why));
    if (pv != PV_OK) {
        fprintf(stderr, "[自动重建] %s 转换结束但产物仍不可用：%s\n", name, why);
        lock_release(graph_parent, name);
        return -1;
    }

    char nodes[64] = "-", edges[64] = "-";
    mani_get(prov_dir, "nodes", nodes, sizeof(nodes));
    mani_get(prov_dir, "edges", edges, sizeof(edges));
    fprintf(stderr, "[自动重建] %s 重建完成（%.1f s，节点 %s / 边 %s）\n",
            name, ms / 1000.0, nodes, edges);

    /* 让位的旧目录这时可以清了 */
    char aside[4224];
    if (aside_path(aside, sizeof(aside), prov_dir) == 0 && sk_is_dir(aside))
        sk_rmtree(aside);

    lock_release(graph_parent, name);
    return 0;
}
```

### 12. `RoadTags` 全字段与 `road_tags_parse` 全量（`road_tags.h:49-76`、`road_tags.c:153-276`）

```c
typedef struct {
    uint8_t  road_class;      /* RC_* */
    uint8_t  drivable;        /* 1 = 纳入路网 */
    uint8_t  oneway;          /* 0 双向，1 正向，-1 逆向（存成 2） */
    uint8_t  roundabout;
    uint8_t  bridge;
    uint8_t  tunnel;
    uint8_t  toll;
    uint8_t  ferry;
    uint8_t  unpaved;
    uint8_t  no_access;       /* 禁行 */
    uint16_t speed_kmh;
    uint16_t lanes;
    uint8_t  unknown_value;   /* highway 取值不在表里 */
    uint8_t  whitelisted;     /* 取值在"已知不可通行"白名单里（不报警） */
    uint8_t  show;            /* 1 = 线要素：不进路由，只显示（lines.bin） */
    uint8_t  area_kind;       /* AK_*：闭合 way 可作为面要素（areas.bin） */
    const char *name;         /* 指向 block 的 stringtable，用完即弃 */
    size_t   name_len;
    const char *turn_lanes_fwd;
    size_t   turn_lanes_fwd_len;
    const char *turn_lanes_bwd;
    size_t   turn_lanes_bwd_len;
} RoadTags;

void road_tags_parse(const uint32_t *keys, size_t n_keys,
                     const uint32_t *vals, size_t n_vals,
                     TagStrFn str, void *ud, RoadTags *out)
{
    memset(out, 0, sizeof(*out));
    out->road_class = RC_OTHER;

    const char *hw = NULL;
    const char *name = NULL, *name_zh = NULL;
    const char *oneway = NULL, *junction = NULL, *maxspeed = NULL;
    const char *access = NULL, *motor = NULL, *vehicle = NULL;
    const char *surface = NULL;
    const char *lanes = NULL;
    const char *tl = NULL, *tl_fwd = NULL, *tl_bwd = NULL;
    const char *railway = NULL, *waterway = NULL;
    const char *building = NULL;
    const char *landuse = NULL, *natural = NULL, *leisure = NULL, *amenity = NULL;

    size_t n = n_keys < n_vals ? n_keys : n_vals;
    for (size_t i = 0; i < n; i++) {
        const char *k = str(keys[i], ud);
        const char *v = str(vals[i], ud);
        if (!k || !v) continue;

        if (strcmp(k, "highway") == 0) hw = v;
        else if (strcmp(k, "name") == 0) name = v;
        else if (strcmp(k, "name:zh") == 0 || strcmp(k, "name:zh-Hans") == 0) name_zh = v;
        else if (strcmp(k, "oneway") == 0) oneway = v;
        else if (strcmp(k, "junction") == 0) junction = v;
        else if (strcmp(k, "maxspeed") == 0) maxspeed = v;
        else if (strcmp(k, "access") == 0) access = v;
        else if (strcmp(k, "motor_vehicle") == 0) motor = v;
        else if (strcmp(k, "vehicle") == 0) vehicle = v;
        else if (strcmp(k, "surface") == 0) surface = v;
        else if (strcmp(k, "lanes") == 0) lanes = v;
        else if (strcmp(k, "turn:lanes") == 0) tl = v;
        else if (strcmp(k, "turn:lanes:forward") == 0) tl_fwd = v;
        else if (strcmp(k, "turn:lanes:backward") == 0) tl_bwd = v;
        else if (strcmp(k, "railway") == 0)  railway = v;
        else if (strcmp(k, "waterway") == 0) waterway = v;
        else if (strcmp(k, "building") == 0) building = v;
        else if (strcmp(k, "landuse") == 0)  landuse = v;
        else if (strcmp(k, "natural") == 0)  natural = v;
        else if (strcmp(k, "leisure") == 0)  leisure = v;
        else if (strcmp(k, "amenity") == 0)  amenity = v;
        else if (strcmp(k, "bridge") == 0 && !eq_ci(v, "no")) out->bridge = 1;
        else if (strcmp(k, "tunnel") == 0 && !eq_ci(v, "no")) out->tunnel = 1;
        else if (strcmp(k, "toll") == 0 && !eq_ci(v, "no")) out->toll = 1;
        else if (strcmp(k, "route") == 0 && eq_ci(v, "ferry")) out->ferry = 1;
    }

    if (name_zh && *name_zh) { out->name = name_zh; out->name_len = strlen(name_zh); }
    else if (name && *name)  { out->name = name;    out->name_len = strlen(name); }

    if (tl_fwd && *tl_fwd) { out->turn_lanes_fwd = tl_fwd; out->turn_lanes_fwd_len = strlen(tl_fwd); }
    else if (tl && *tl)    { out->turn_lanes_fwd = tl;     out->turn_lanes_fwd_len = strlen(tl); }
    if (tl_bwd && *tl_bwd) { out->turn_lanes_bwd = tl_bwd; out->turn_lanes_bwd_len = strlen(tl_bwd); }

    if (!hw) {
        if (railway) {
            for (int i = 0; kRailKinds[i]; i++)
                if (eq_ci(railway, kRailKinds[i])) {
                    out->show = 1; out->road_class = RC_RAIL; break;
                }
        } else if (waterway && !eq_ci(waterway, "riverbank")) {
            out->show = 1; out->road_class = RC_WATER;
        }
    } else if (find_hw(hw)) {
        const HwEnt *e = find_hw(hw);
        out->road_class = e->cls;
        out->drivable   = e->drivable;
        out->speed_kmh  = e->speed;
        if (e->cls == RC_PATH) out->show = 1;   /* 步行道：显示但不路由 */
    } else {
        if (getenv("SKEDADDLE_DEBUG")) fprintf(stderr, "DBG unknown highway=%s\n", hw);
        out->unknown_value = 1;
        out->drivable      = 1;
        out->road_class    = RC_OTHER;
        out->speed_kmh     = 30;
        out->whitelisted   = road_tag_value_is_known_nondrivable(hw) ? 1 : 0;
    }

    /* 面要素：与线判定互斥时优先面。 */
    out->area_kind = road_area_kind_from_key("building", building);
    if (out->area_kind == AK_NONE) out->area_kind = road_area_kind_from_key("landuse", landuse);
    if (out->area_kind == AK_NONE) out->area_kind = road_area_kind_from_key("natural", natural);
    if (out->area_kind == AK_NONE) out->area_kind = road_area_kind_from_key("leisure", leisure);
    if (out->area_kind == AK_NONE) out->area_kind = road_area_kind_from_key("amenity", amenity);

    if (oneway) {
        if (eq_ci(oneway, "yes") || eq_ci(oneway, "1") || eq_ci(oneway, "true"))
            out->oneway = 1;
        else if (eq_ci(oneway, "-1") || eq_ci(oneway, "reverse"))
            out->oneway = 2;   /* 逆向 */
    }
    if (junction && eq_ci(junction, "roundabout")) {
        out->roundabout = 1;
        if (!out->oneway) out->oneway = 1;   /* 环岛默认单向 */
    }

    if (maxspeed) {
        int v = atoi(maxspeed);
        if (v > 0 && v < 200) out->speed_kmh = (uint16_t)v;
    }
    if (lanes) {
        int v = atoi(lanes);
        if (v > 0 && v < 32) out->lanes = (uint16_t)v;
    }
    if (surface) {
        static const char *soft[] = { "gravel", "dirt", "sand", "grass", "ground",
                                      "unpaved", "earth", "mud", "cobblestone", NULL };
        for (int i = 0; soft[i]; i++)
            if (eq_ci(surface, soft[i])) { out->unpaved = 1; break; }
    }
    if (access_denied(access) || access_denied(motor) || access_denied(vehicle))
        out->no_access = 1;
}
```

---

### 附：M1 演进补记（2026-11-12，字段表生效 + 内容摘要）

> 配套 `NMBIN-OPTIMIZATION-PLAN-2026-11-12.md` 的 O1/O2。上面五个逐字块已按
> 当前源码回源重贴；这里只讲**为什么**多了这些东西，不重复贴代码。

**O1 · 期望 schema（`nmbin_check_schema`）**：`binfmt.h` 开头写的设计动机是
「丢掉源码也能读」，但实现里 `nmbin_open()` 只把字段表读进 `fields[]`，生产路径
101 处仍是硬编码 `NF_*`/`EF_*`/`XL2_*` 偏移。于是「把 `edges.bin` 字段表 `class`
的 offset 从 14 改成 15」仍在 `rec_size=18` 界内、旧 `nmbin_check` 照样 PASS，
语义却已经错了。现在按 `(kind, rec_size)` 登记写入器实际写入的字段序列（14 种组合），
加载期逐项比对 name/offset/type/width。★ 未登记组合返回 `NULL` 直接跳过，
保证历史 v1 布局与未来新 kind 不误伤；★ 只在加载期比一次，**绝不**把按名查找
放进每条记录的循环——那会撞上「贵的是间接寻址」的实测结论。

**O2 · 内容摘要（`NMBIN_FLAG_DIGEST`）**：头部是手工序列化的，`@76..127` 共
52 字节原本全 0，现划出 32 字节放 `sha256(记录区)` + 算法/方案版本。写入端在
`nmbin_write_records()` 里流式喂给 SHA-256（零额外 IO），`nmbin_finalize()` 定稿。
★★ **全量哈希绝不能放进 `nmbin_check()` 的加载期**：那会强制 mmap 把数 GiB
产物全部分页读入，破坏 `mapset_set_view` 的按需加载；加载期只验摘要区**自洽**，
真正重算放在 `nmbin_verify_digest()` 这个边界工具（下载完成 / 安装 / 离线验收）。
`flags` bit0=0 的旧 8 省产物按「无摘要」跳过，**不顶 `NMBIN_VERSION`、不逼重抽**。

**判据（regress.sh 6 条）**：`SCHEMA-OK`（14 组合夹具 + 8 省真实产物）、
`SCHEMA-INJECT-CAUGHT`（offset/name/width/missing 四种界内错误必须被拒）、
`NMBIN-HASH-OK`（FIPS 三条标准向量 + 写入/校验全链）、
`NMBIN-HASH-INJECT-CAUGHT`（位翻转/半包补齐/截断/错哈希）、
`NMBIN-LEGACY-OK`（旧产物兼容）、`graph_check --verify-schema` 打印逐项比对。
负向注入改的都是**被检查的数据**，不是判据条件本身。零回归证据：M1 前
（从 `HEAD` 独立导出编译）与 M1 后 exe 在 z12/z14/z17 三档出图
`bmpdiff` 均 **0 / 1024000 像素**，审计计数逐项相同。

### 附：M2 生产化补记（2026-11-15，加载器语义校验）

> schema/摘要解决的是“布局与完整性”，不解决“文件自称的 count/offset 是否可信”。
> 本批在 `nmbin_check()` 之后补了按文件类型的语义校验，避免坏产物把渲染/路由读穿。

- **`names.bin`（`name_pool_open`）**：`count` 必须能容纳 `count+1` 个 offset；
  `off[0]=0`、`off[count]=blob_len`、offset 单调且不越过 blob。旧实现对
  `count=UINT32_MAX` 会因 `count+1` 回绕跳过长度检查。
- **`tiles.bin`（`tiles_index_ok`）**：要求 `rec_count>=2`，且
  `minx+nx`、`miny+ny`、`nx*ny` 在网格/记录数范围内；`tile_has_coord` /
  `mapset_query_tile` / `tile_prov_count` 三处也补了 `rec_count>=2` 防护，
  消除 `rec_count-2` 无符号下溢。
- **`lm.bin`（`lm_table_load`）**：`nrow*ncol*nlm*2` 先做溢出检查，
  文件长度必须精确等于“头 + 表体”；`lm_table_save` 检查 `fclose`。
- **`rev.bin`（`rev_load`）**：除尾哨兵外，新增 `start[]` 全表单调不减且
  `<= list_count` 的检查；尾哨兵只能证明最后一项没坏。

**共性**：`nmbin_check` 只证明“记录区长度自洽”，不证明内容可信；
语义校验必须放在按文件类型理解的加载器里。**Rust 对照**见
[`tutorial/rust/README.md`](../../tutorial/rust/README.md) §七（`Result`/`Option`/`checked_*`）。

### 附：M3 演进补记（2026-12-13 ~ 12-17，.nm 单文件化 + 双 worker + 预取）

> 自 11-17 回源重贴后，`mapset.{c,h}` 又经历了四条主线改动。本节讲**为什么**
> 这些字段加进来，不重贴完整体（§5 快照已分叉，见 §二 ⚠️ 注）。

**M3.1 · `.nm` 单文件化（11-18 ~ 12-07）**

把多省目录（nodes.bin / edges.bin / restrictions.bin / tiles.bin / edgelist.bin /
names.bin / lanes.bin / rev.bin / contour 三件套 / disp.idx + 几十 tile 文件 /
… 共二十几个文件）打包成单文件 `<省名>.nm`。动机：

- **加载路径精简**：`nm_open()` 一次 mmap 整个 .nm，按 TOC 按需 pread 各段，
  不再 `fopen` 二十几次；启动期「扫描所有省目录」变成「列出所有 .nm 文件」。
- **内存峰值**：整文件 mmap（117MB hebei）改按需 pread 后，常驻内存从 360MB
  降到 230MB（实测）；大 rev.bin 走 ZSTD_DStream 64KB chunk 流式解压，
  解压峰值从 212MB malloc 降到 64KB。
- **routing 段 zstd 压缩**：212MB → 53MB（75%）；`.nm v3` 再加第 4 段 address
  （内嵌 sqlite 地名库），`mapset_addr_image()` 懒合并全国镜像、
  `mapset_addr_open_image()` sqlite3_deserialize 出只读连接。

落点：`MapSrc.nm`（非空即 .nm 模式）、`MapSrc.nm_rev_file`（懒解压 rev.bin）、
`src/map/nm_read.{c,h}`、`tools/skedaddle_nm_pack.c`。目录模式作 fallback
保留（`.nm` 缺失时退回原路径）。

**M3.2 · 显示层后台异步化（12-11 ~ 12-13）**

以前视口进新省时，`src_load_display` 在主线程同步解压 .nm disp 段
（大省 0.6~4.4s）——用户拖动时「地图卡死几秒」。现在首次交互（滚轮/缩放）后
置 `async_display=1`，新进省的显示层改由 `dmap_worker` 异步消费，主线程
立刻返回、先画已就绪的省，下一帧经 `mapset_publish_display()` 把后台解完的
省挂上。首帧/离屏审计仍走同步路径（`async_display=0`），基线不变。

`.nm` disp 段解压接 abort 钩子：`src_load_display_nm()` 签名加
`(MapSrc*, nm_abort_fn, void*)`，每个解压步骤之间检查退出标志，
`mapset_free` 置 `dmap_quit` 后单步最多一个 nodes/edges zstd 解压（大省 ~5-10s），
给 30s 兜底。

**M3.3 · 双 worker 并行解码 + 时序修复（12-13 ~ 12-17）**

单 worker 串行解码时，两省同时进视口必须排队等。12-13 起扩成双 worker：

```c
#define MS_WORKER_CAP 2
int job_prov[MS_WORKER_CAP];      /* 双槽位 */
int job_done[MS_WORKER_CAP];
int job_done_prov[MS_WORKER_CAP];
int job_ok[MS_WORKER_CAP];
int job_kind[MS_WORKER_CAP];      /* 0=空闲 1=PBF 2=.nm 显示层 */
int job_active[MS_WORKER_CAP];    /* ★ worker 已认领（防双 worker 抢同一槽） */
PbfMap job_result[MS_WORKER_CAP];
MapSrc job_nm[MS_WORKER_CAP];
int dmap_stopped;                 /* ★ 计数器（不再是 bool） */
```

时序坑（本轮修的）：

| 提交 | 问题 | 修法 |
|---|---|---|
| `7b72c30` | `dmap_stopped` 原是 bool：第一个 worker 退出置 1，`mapset_free` 立刻通过等待循环释放，但第二个 worker 还在 `memfile_finish` 里 `__atomic_add_fetch` ⇒ UAF + 泄漏 | 改计数器，等 `dmap_stopped == MS_WORKER_CAP` 才继续 |
| `0446470` | 双 worker 抢到同一槽：槽位判空与置 `job_active` 之间没有原子化，两个 worker 各解码一遍同省 | 锁内置 `job_active[slot]=1` 再出锁 |
| `25f9131` | worker 锁外引用 `s->nm` / `s->name` / `s->nodes`，主线程 `src_close` 释放后悬垂 | 锁内拷贝身份字段到局部变量再出锁 |
| `acb44bc` | `unload_pending` 在 PBF 异步省解码路径漏设：视口离省但解码在途时，`src_unload` 真卸了 ⇒ worker 写到已释放缓冲 | PBF 路径同样置 `unload_pending` |
| `452d9f2` | NM 解压无超时兜底：worker 卡死时 `mapset_free` 等满 30s 才放弃；拖动状态未复位 | NM 解压超时 30s 兜底；`main_window.cpp` 拖动状态复位 |
| `0446470` | nav OOM 路径锁死：算路请求内存不足时未释放锁，worker 永远等不到 | OOM 路径显式释放锁 |
| `fcff294` | `dmap_selftest` 泄漏检查原是 NOTE（打印 warning 但照样过） | 改硬断言：`pbfmap_live_bytes()` 不归零直接 `DMAP-FAIL` |

**M3.4 · 轨迹 / 路线感知预取（12-13）**

`MapSet` 新增两块环形缓冲：

```c
#define MS_TRAJ_CAP 16
int32_t  traj_latlon[MS_TRAJ_CAP * 2];  /* 每帧视口中心 [lat,lon] e7 */
uint64_t traj_ms[MS_TRAJ_CAP];            /* 每帧时间戳 */
int      traj_n, traj_head;               /* 环形写指针 */

#define MS_ROUTE_SAMPLES 32
int32_t  route_samp[MS_ROUTE_SAMPLES * 2];  /* 沿路线采样点 */
int      route_n;
```

`set_view_prefetch` 每帧把视口中心写入环形缓冲，取最近 4 帧拟合速度向量
（度/ms），换算成「屏/ms」补偿进 ahead（每 0.001 屏/ms 加 0.5 屏前方，
钳 0.5~3.0）；无方向时自动从速度向量反推 heading 调本函数自身递归。
`mapset_set_route_samples()` 由算路完成后调用，沿路线每 N km 一个采样点，
`set_view_prefetch` 把这些点 ±0.2° bbox 合并进展开视口——让前方路网
提前进解码队列，导航期「前方 10km 内的省」不再等看到了才解码。

**M3.5 · 自适应 tile 范围（12-13）**

`MapSrc` 新增 `data_bbox[4]` + `data_bbox_valid`。以前省相交判定用省地理
bbox（来自 manifest），但省界常包含大片山区/海域空 tile——视口稍靠省界
就误判「盖到了」，空跑一遍解码。现在 `src_open_files` 从 `tiles.bin` 扫描
实际有边数据的外接矩形，`set_view` 优先用 `data_bbox`（`data_bbox_valid=1` 时），
空 tile 区域不再触发解码。

## 四、与其他功能之间的联系

- **上游 · 第 4 课（建图）**：`graph_build` 写出 `nodes/edges/… .bin`；`autobuild_repair` 是其损坏兜底（第 11 课架构门禁也复用其判据）。
- **下游 · 第 7 课（渲染）**：`paint_frame` 经 `mapset` 迭代 `srcs` 取数据画多省；`line_bbox`/`area_bbox` 懒填缓存把每帧白投影从 75% 降到可忽略。
- **下游 · 第 9 课（路由）**：`sew.c` 经 `mapset_query_tile`（遍历每省 `tiles.bin` 网格，命中 `(tx,ty)` 即回调）取跨省边；`dup_of` 在缝合时被跳过，避免同一路口被展开两次。
- **下游 · 第 8 课（搜索/地点）**：`coverage_locate` 把"用户现在在哪"反查到省，供地点查询与"该下哪块"提示。
- **与 L15（平台抽象）关系**：`nmbin_open` 的 `sk_mmap_file`、后台线程 `sk_thread_spawn`、锁 `sk_mutex_create`、进程派生 `sk_spawn_wait` 全部来自 L15，说明自描述格式只是数据布局，IO/并发/进程仍由平台层统一。
- **与 L1（坐标系）关系**：所有 `bbox`/`bbox[4]` 均为 e7 整数坐标；`mapset_detail_prov` 用 `coord_key_e7` 做坐标键比较。

## 五、演示、练习与验收

- **演示**：`./build_rel/skedaddle_dmap_selftest`（后台异步解码：set_view 不阻塞 + 进度回调）；`./build_rel/skedaddle_disp_tile_selftest`（显示层分 tile 拼接）。
- **练习**：用 `xxd` 看一个 `.nmbin` 文件头的 magic 与字段表（偏移 0 起 8 字节应为 `NAVMBIN\x01`，偏移 8 的 u32 版本应为 3），手动解析出第一个字段的偏移（头 128 字节 + 字段表从 128 起，每个 24 字节）。
- **验收**：① 能说清"自描述二进制 vs 定长记录"的取舍，以及为什么本项目选 NAVMBIN（丢源码也能读、避免 aarch64 对齐/填充差异）；② 能解释 `dup_of`（北京⊂河北 100%）如何在路由缝合时被跳过、在渲染时因按 OSM id 去重而不受影响；③ 能解释 `namepool` 下沉到 map 层消除了 `map→render` 模块倒置；④ 能指出 `mapset_set_view` 的 LRU 淘汰只淘汰"不在视口内且最久未用"的 PBF 解码省。
