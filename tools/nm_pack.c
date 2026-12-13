/* skedaddle_nm_pack —— 把 products/graph/<省>/ 目录打包成单文件 <省>.nm
 *
 * 背景（PLAN.md §50 之后的新工作，2026-12-06）：
 *   现在一个省是几十个文件（nodes.bin / edges.bin / t_X_Y.areas ...），
 *   Windows 上同时 mmap 几百个文件会撞 168 句柄上限（PROGRESS 已踩过）。
 *   打包成单文件后：一个省 = 一个 mmap 句柄；分发只需拷 1 个文件；
 *   zstd 压缩后磁盘占用约 30%（325MB → 98MB）。
 *
 * v3 格式（2026-12-07 对照 OBF 排缺陷后修订，见 PROGRESS §二十三）：
 *
 *   ┌─ NM Header（128 字节）───────────────────────────┐
 *   │ magic   "NMAP"          4 字节                    │
 *   │ version  uint32 = 3     4 字节                    │
 *   │ nsec    uint32          section 个数               │
 *   │ bbox_w/e/s/n int32 e7  16 字节                    │
 *   │ crc32   uint32 @28 —— header 前 128B 的 CRC
 *   │        （计算时 crc 字段置 0；OBF 式打开即校验）    │
 *   │ reserved 96 字节                                        │
 *   └──────────────────────────────────────────────────┘
 *   ┌─ Section 目录表（nsec × 32 字节）────────────────┐
 *   │ name[24]  char    section 名（NUL 终止）           │
 *   │ offset    uint32   段内头（nfiles）起始，文件头算起 │
 *   │ size      uint32   含内部头的整段字节数             │
 *   └──────────────────────────────────────────────────┘
 *   ┌─ Section（内部布局，各段相同）───────────────────┐
 *   │ nfiles  uint32                                    │
 *   │ TOC nfiles × 12B: path_off u32 + raw_sz u32
 *   │                   + zstd_sz u32                   │
 *   │   zstd_sz==0         空文件（不占数据）            │
 *   │   zstd_sz==0xFFFFFFFF 未压缩存原文（raw_sz 字节）  │
 *   │   其它               zstd 帧（边界显式可寻，不再   │
 *   │                     让读取端 findFrame 猜）        │
 *   │ 文件名池（NUL 终止拼接，对齐 4）                   │
 *   │ 数据区：按 TOC 顺序拼接的 zstd 帧或原文            │
 *   └──────────────────────────────────────────────────┘
 *
 * 段：routing（热）/ disp（冷）/ contour（等高线）为既有三段；
 * address 为第 4 段（可选，--places=<全国地名库> 时产出）：
 *   段内单文件 places.db —— 按 .nm 的 bbox 从全国 places_auto.db 抽出的
 *   省子集 sqlite 库（place/gram/alarm，schema 与全国库一致，id 保持全局
 *   唯一 ⇒ 运行时多省合并 = INSERT OR IGNORE，无 id 冲突）。.nm 由此
 *   自包含：分发出去的包自带地名/搜索/告警数据，不再依赖 sidecar。
 *
 * 清单文件（nm_index.txt，与 .nm 同目录）：每次打包成功后更新——
 *   省名 \t 文件名 \t version \t w \t e \t s \t n \t size
 * mapset_load 目录模式优先读清单（不扫目录试错），缺失/加载 0 省时回落扫描。
 *
 * 缺陷修订对照（v2 → v3）：
 *   - TOC 补 zstd_sz：读取端不再扫描猜帧边界；损坏数据不再被静默当原文复制
 *   - 目录表 offset/size 指向真实段头（v2 回写的是 zstd 数据起点，读取端只能顺序猜）
 *   - header 加 CRC32
 *   - 不再二次 slurp 全部文件（v2 为拿 size 把几 GB 重读一遍）
 *   - 默认压缩级别 19→9（耗时数量级差，压缩率差 <2%），--level 可调
 *   - .gz/.zst/.zstd 文件不再二次压缩（chunks.json.gz 双重压缩纯浪费）
 *   - ftell 超 4GB 明确报错（uint32 offset 格式上限，全国级打包会撞）
 *
 * 用法：
 *   skedaddle_nm_pack --in=products/graph/beijing --out=products/maps/beijing.nm \
 *                     --places=products/places_auto.db
 *   skedaddle_nm_pack --in=... --list         # 只打印将要打包哪些文件
 *   skedaddle_nm_pack --batch=products/graph --out-dir=products/maps \
 *                     --places=products/places_auto.db
 *                     # 批量打包父目录下所有省（含 manifest.txt 的子目录）
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sqlite3.h>
#include <zstd.h>
#if defined(_WIN32)
#include <direct.h>
#endif

/* 64 位文件偏移：Windows/MinGW 的 long 是 32 位，4GB 偏移会回绕成负数。
 * 统一走 64 位 API；POSIX 侧用 ftello/fseeko，不依赖平台特有的 long 宽度。 */
static int64_t nm_ftell64(FILE *f)
{
#if defined(_WIN32)
    return (int64_t)_ftelli64(f);
#else
    return (int64_t)ftello(f);
#endif
}

static int nm_fseek64(FILE *f, int64_t off, int whence)
{
#if defined(_WIN32)
    return _fseeki64(f, off, whence);
#else
    return fseeko(f, (off_t)off, whence);
#endif
}

/* 文件名（nm_pack 是独立小工具，不链 utils/plat，自己算 basename） */
static const char *base_name_of(const char *p)
{
    const char *s1 = strrchr(p, '/'), *s2 = strrchr(p, '\\');
    const char *s = (s1 > s2) ? s1 : s2;
    return s ? s + 1 : p;
}

#include "../src/map/nm_crc32.h"

#define NM_MAGIC   0x50414D4Eu   /* "NMAP"（小端落盘即 NMAP 四字节） */
#define NM_VERSION 3u
#define NM_HEADER_SIZE   128u
#define NM_SECTION_HDR   32u     /* name[24] + offset(4) + size(4) */
#define NM_TOC_ENT       12u     /* path_off(4) + raw_sz(4) + zstd_sz(4) */
#define NM_RAW_FLAG      0xFFFFFFFFu

typedef struct {
    char     name[24];
    uint32_t offset;
    uint32_t size;
} NmSection;

/* TOC 条目（写数据时收集，最后统一回写，避免二次 slurp） */
typedef struct {
    uint32_t path_off;
    uint32_t raw_sz;
    uint32_t zstd_sz;
} NmTocEnt;

/* 递归收集目录下所有文件（平铺，记录相对路径） */
typedef struct {
    char   **paths;      /* 相对路径，如 "nodes.bin" 或 "t_5_0.areas" */
    size_t  *sizes;
    size_t   n, cap;
} FileList;

static int fl_push(FileList *fl, const char *rel, uint32_t sz)
{
    if (fl->n == fl->cap) {
        size_t ncap = fl->cap ? fl->cap * 2 : 64;
        char **np = realloc(fl->paths, ncap * sizeof(char *));
        if (!np) return -1;
        fl->paths = np;
        size_t *ns = realloc(fl->sizes, ncap * sizeof(size_t));
        if (!ns) return -1;
        fl->sizes = ns;
        fl->cap = ncap;
    }
    fl->paths[fl->n] = malloc(strlen(rel) + 1);
    if (!fl->paths[fl->n]) return -1;
    strcpy(fl->paths[fl->n], rel);
    fl->sizes[fl->n] = sz;
    fl->n++;
    return 0;
}

static int walk_dir(const char *root, const char *sub, FileList *fl)
{
    char dir[4096];
    if (sub[0])
        snprintf(dir, sizeof(dir), "%s/%s", root, sub);
    else
        snprintf(dir, sizeof(dir), "%s", root);

    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        char rel[4096];
        if (sub[0])
            snprintf(rel, sizeof(rel), "%s/%s", sub, e->d_name);
        else
            snprintf(rel, sizeof(rel), "%s", e->d_name);
        if (S_ISDIR(st.st_mode)) {
            if (walk_dir(root, rel, fl) != 0) { rc = -1; break; }
        } else if (S_ISREG(st.st_mode)) {
            if (fl_push(fl, rel, (uint32_t)st.st_size) != 0) { rc = -1; break; }
        }
    }
    closedir(d);
    return rc;
}

/* 按前缀分 section
 *   routing（热）：nodes/edges/rev/lanes/restrictions —— 算路随机读
 *   disp（冷）  ：t_X_Y.* + areas/lines/polyrefs/names/tiles/edgelist/chunks/disp.idx/manifest
 *   contour    ：文件名含 contour 的等高线
 *   address    ：places.db（--places 抽出的地名库子集）
 */
static const char *section_of(const char *rel)
{
    /* 内嵌地名库（--places 产出的单文件） */
    if (strcmp(rel, "places.db") == 0) return "address";

    /* 等高线 */
    if (strstr(rel, "contour") != NULL) return "contour";

    /* 显示层 tile */
    if (strncmp(rel, "t_", 2) == 0) return "disp";

    /* 显示层非 tile 数据。注意：edgelist.bin 是渲染用（按 tile 排序的边显示层），
     * 不是算路用——归 disp 压缩 */
    static const char *disp_files[] = {
        "areas.bin", "lines.bin", "polyrefs.bin", "names.bin",
        "tiles.bin", "edgelist.bin", "chunks.json", "chunks.json.gz",
        "disp.idx", "manifest.txt",
    };
    for (size_t i = 0; i < sizeof(disp_files)/sizeof(disp_files[0]); i++) {
        if (strcmp(rel, disp_files[i]) == 0) return "disp";
    }

    /* 其他全部归 routing（nodes/edges/rev/lanes/restrictions/lane_names） */
    return "routing";
}

/* 读整个文件到 malloc buffer。返回 malloc 指针（调用方 free），
 * *out_sz 拿到实际读到的字节数；失败返回 NULL。 */
static uint8_t *slurp(const char *path, uint32_t *out_sz)
{
    FILE *df = fopen(path, "rb");
    if (!df) return NULL;
    nm_fseek64(df, 0, SEEK_END);
    int64_t fsz = nm_ftell64(df);
    nm_fseek64(df, 0, SEEK_SET);
    if (fsz < 0) { fclose(df); return NULL; }
    uint8_t *buf = malloc((size_t)fsz ? (size_t)fsz : 1);
    if (!buf) { fclose(df); return NULL; }
    uint32_t got = 0;
    while (got < (uint32_t)fsz) {
        size_t r = fread(buf + got, 1, (size_t)fsz - got, df);
        if (r == 0) break;
        got += (uint32_t)r;
    }
    fclose(df);
    /* 读不满（IO 错误）按失败处理——v2 会静默少读写出错位数据 */
    if (got != (uint32_t)fsz) { free(buf); return NULL; }
    *out_sz = got;
    return buf;
}

/* 从 manifest.txt 解析 "bbox_e7 s w n e" 一行。找不到返回 -1。 */
static int parse_bbox(const char *dir, int32_t *s, int32_t *w, int32_t *n, int32_t *e)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/manifest.txt", dir);
    FILE *mf = fopen(path, "r");
    if (!mf) return -1;
    char line[1024];
    int rc = -1;
    while (fgets(line, sizeof(line), mf)) {
        if (strncmp(line, "bbox_e7", 7) == 0) {
            int32_t a, b, c, d;
            if (sscanf(line + 7, "%d %d %d %d", &a, &b, &c, &d) == 4) {
                *s = a; *w = b; *n = c; *e = d;
                rc = 0;
            }
            break;
        }
    }
    fclose(mf);
    return rc;
}

/* 已压缩文件不再二次压缩（chunks.json.gz 双重压缩纯浪费 CPU 和体积） */
static int already_compressed(const char *rel)
{
    static const char *sfx[] = { ".gz", ".zst", ".zstd", ".xz", ".zip" };
    for (size_t i = 0; i < sizeof(sfx)/sizeof(sfx[0]); i++) {
        size_t L = strlen(rel), S = strlen(sfx[i]);
        if (L > S && strcasecmp(rel + L - S, sfx[i]) == 0) return 1;
    }
    return 0;
}

/* 创建多级目录（nm_pack 独立小工具，自己实现） */
static int sk_mkdir_p(const char *path)
{
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            *p = 0;
#if defined(_WIN32)
            _mkdir(tmp);
#else
            mkdir(tmp, 0755);
#endif
            *p = '/';
        }
    }
#if defined(_WIN32)
    _mkdir(tmp);
#else
    mkdir(tmp, 0755);
#endif
    return 0;
}

/* FileList 排序必须 paths/sizes 联动：qsort(fl.paths) 单独排会让 sizes
 * 错位（统计/--list 打印对不上号，实测踩过）。成对结构排序后整体置换。 */
typedef struct { char *p; size_t s; } FlPair;

static int cmp_pair(const void *a, const void *b)
{
    const FlPair *pa = a, *pb = b;
    return strcmp(pa->p, pb->p);
}

static void fl_sort(FileList *fl)
{
    if (fl->n < 2) return;
    FlPair *pr = malloc(fl->n * sizeof(FlPair));
    if (!pr) return;   /* 排序失败退回未排序（输出不可复现但内容正确） */
    for (size_t i = 0; i < fl->n; i++) { pr[i].p = fl->paths[i]; pr[i].s = fl->sizes[i]; }
    qsort(pr, fl->n, sizeof(FlPair), cmp_pair);
    for (size_t i = 0; i < fl->n; i++) { fl->paths[i] = pr[i].p; fl->sizes[i] = pr[i].s; }
    free(pr);
}

/* fwrite + 出错即崩（半截 .nm 比报错更糟） */
static int wbuf(FILE *f, const void *p, size_t n)
{
    return fwrite(p, 1, n, f) == n ? 0 : -1;
}

/* 4GB 上限检查：uint32 offset 格式，超了必须明确报错而不是静默截断 */
static int over_4g(FILE *f, const char *what)
{
    /* 用 long long 避免 32 位 long 下 0xFFFFFFF0u 强转成 -16 的陷阱 */
    int64_t pos = nm_ftell64(f);
    if (pos > (int64_t)0xFFFFFFF0LL) {
        fprintf(stderr, "ERROR: %s 已超 4GB（.nm v3 为 uint32 偏移，单省打包上限），"
                        "全国级数据请按省拆分\n", what);
        return 1;
    }
    return 0;
}

/* ---- address 段：从全国地名库抽省子集（places.db） -------------------- */

/* schema 与 tools/places_build.c kSchema 逐字一致（label_nearest_admin 依赖
 * place_latlon 索引；alarm 表给沿路告警）。id 保持全国库全局唯一，运行时
 * 多省合并 = INSERT OR IGNORE，无 id 冲突、无重映射。 */
static const char *kAddrSchema =
    "CREATE TABLE IF NOT EXISTS place(  id     INTEGER PRIMARY KEY,"
    "                     name   TEXT    NOT NULL,"
    "                     lat    REAL    NOT NULL,"
    "                     lon    REAL    NOT NULL,"
    "                     kind   INTEGER NOT NULL,"
    "                     weight INTEGER NOT NULL,"
    "                     sub    INTEGER NOT NULL DEFAULT 0);"
    "CREATE TABLE IF NOT EXISTS gram(   gram     TEXT    NOT NULL,"
    "                     place_id INTEGER NOT NULL,"
    "                     PRIMARY KEY(gram, place_id)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS alarm(  id     INTEGER PRIMARY KEY,"
    "                     lat    REAL    NOT NULL,"
    "                     lon    REAL    NOT NULL,"
    "                     type   INTEGER NOT NULL,"
    "                     maxspeed_kmh INTEGER NOT NULL DEFAULT 0,"
    "                     direction    INTEGER NOT NULL DEFAULT 0);";

/* SQL 字面量转义：路径里的单引号翻倍（不然 ATTACH 语句直接语法错误） */
static void sql_escape(const char *in, char *out, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 2 < cap; i++) {
        out[j++] = in[i];
        if (in[i] == '\'') out[j++] = '\'';
    }
    out[j] = 0;
}

/* 从全国库 nat_db 抽 bbox（e7，含 margin，调用方已放宽）子集写到 tmp_db。
 * 返回 0 成功（*out_rows 回填 place/gram/alarm 行数）。 */
static int build_addr_subset(const char *nat_db, const char *tmp_db,
                             int32_t s, int32_t w, int32_t n, int32_t e,
                             long long *out_place, long long *out_gram,
                             long long *out_alarm)
{
    remove(tmp_db);   /* 上次半截产物 */
    sqlite3 *db = NULL;
    if (sqlite3_open(tmp_db, &db) != SQLITE_OK) {
        fprintf(stderr, "ERROR: 打不开临时子库 %s: %s\n", tmp_db,
                db ? sqlite3_errmsg(db) : "?");
        if (db) sqlite3_close(db);
        return -1;
    }
    /* 一次性构建工具：产物坏了重跑，速度比掉电安全重要 */
    sqlite3_exec(db, "PRAGMA journal_mode=OFF", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA synchronous=OFF", NULL, NULL, NULL);

    char esc[8192];
    sql_escape(nat_db, esc, sizeof(esc));
    char sql[9000];
    char *err = NULL;
    int rc = -1;
    /* bbox 入参是 e7 整数，地名库列是 REAL 度——先换算（否则 WHERE 恒空，
     * 子集 0 行，实测踩过） */
    const double la_s = s / 1e7, la_n = n / 1e7, lo_w = w / 1e7, lo_e = e / 1e7;
    do {
        snprintf(sql, sizeof(sql), "ATTACH DATABASE '%s' AS nat;", esc);
        if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) break;
        if (sqlite3_exec(db, "BEGIN", NULL, NULL, &err) != SQLITE_OK) break;
        if (sqlite3_exec(db, kAddrSchema, NULL, NULL, &err) != SQLITE_OK) break;
        /* ★ 显式列名 + sub 补 0：全国库可能是老 schema（place 无 sub 列，
         *   2026-11-10 才加；生产库实测 6 列）。SELECT * 在列数不一致时
         *   直接报 "7 columns but 6 values"。 */
        snprintf(sql, sizeof(sql),
                 "INSERT INTO place(id,name,lat,lon,kind,weight,sub) "
                 "SELECT id,name,lat,lon,kind,weight,0 FROM nat.place"
                 " WHERE lat>=%.7f AND lat<=%.7f AND lon>=%.7f AND lon<=%.7f;",
                 la_s, la_n, lo_w, lo_e);
        if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) break;
        /* gram 只带子集 place 的条目（倒排表，national 全量没必要搬）。
         * 老库可能没有 gram 表（搜索不可用）——失败只降级不阻断。 */
        if (sqlite3_exec(db,
                 "INSERT INTO gram(gram,place_id) SELECT gram, place_id FROM nat.gram "
                 " WHERE place_id IN (SELECT id FROM main.place);",
                 NULL, NULL, &err) != SQLITE_OK) {
            fprintf(stderr, "WARN: 全国库无 gram 表或抽取失败（无搜索倒排）: %s\n", err);
            sqlite3_free(err); err = NULL;
        }
        /* alarm 老库可能整表缺（无告警点）：best-effort，两种列型各试一次 */
        snprintf(sql, sizeof(sql),
                 "INSERT INTO alarm(id,lat,lon,type,maxspeed_kmh,direction) "
                 "SELECT id,lat,lon,type,maxspeed_kmh,direction FROM nat.alarm"
                 " WHERE lat>=%.7f AND lat<=%.7f AND lon>=%.7f AND lon<=%.7f;",
                 la_s, la_n, lo_w, lo_e);
        if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
            sqlite3_free(err); err = NULL;
            snprintf(sql, sizeof(sql),
                     "INSERT INTO alarm(id,lat,lon,type) "
                     "SELECT id,lat,lon,type FROM nat.alarm"
                     " WHERE lat>=%.7f AND lat<=%.7f AND lon>=%.7f AND lon<=%.7f;",
                     la_s, la_n, lo_w, lo_e);
            if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
                fprintf(stderr, "WARN: 全国库无 alarm 表（子集无告警点）: %s\n", err);
                sqlite3_free(err); err = NULL;
            }
        }
        if (sqlite3_exec(db, "COMMIT", NULL, NULL, &err) != SQLITE_OK) break;
        /* 收尾建索引（与 places_build 同序）：label_nearest_admin 走 place_latlon */
        if (sqlite3_exec(db,
                 "CREATE INDEX place_latlon ON place(lat,lon);"
                 "CREATE INDEX alarm_latlon ON alarm(lat,lon);",
                 NULL, NULL, &err) != SQLITE_OK) break;
        rc = 0;
    } while (0);
    if (rc != 0) {
        fprintf(stderr, "ERROR: 抽地名库子集失败: %s\n", err ? err : sqlite3_errmsg(db));
        sqlite3_free(err);
        sqlite3_close(db);
        remove(tmp_db);
        return -1;
    }
    sqlite3_free(err);

    /* 行数统计：打进 .nm 前打印，回归判据也用它 */
    sqlite3_stmt *st = NULL;
    const char *cnt_sql[3] = {
        "SELECT COUNT(*) FROM place;", "SELECT COUNT(*) FROM gram;",
        "SELECT COUNT(*) FROM alarm;"
    };
    long long *outs[3] = { out_place, out_gram, out_alarm };
    for (int i = 0; i < 3; i++) {
        if (sqlite3_prepare_v2(db, cnt_sql[i], -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW)
            *outs[i] = sqlite3_column_int64(st, 0);
        else
            *outs[i] = -1;
        sqlite3_finalize(st);
        st = NULL;
    }
    sqlite3_close(db);
    return 0;
}

/* ---- 清单文件 nm_index.txt -------------------------------------------- */

/* 读一行清单的省名（第一列）。返回 malloc 串（可能 NULL）。 */
static char *index_line_name(const char *line)
{
    char buf[256];
    if (sscanf(line, "%255[^\t]", buf) != 1) return NULL;
    if (buf[0] == '#' || buf[0] == 0) return NULL;
    char *s = malloc(strlen(buf) + 1);
    if (s) strcpy(s, buf);
    return s;
}

/* 打包成功后更新 <out 所在目录>/nm_index.txt：删掉同名旧条目、追加新条目、
 * 按省名排序重写。清单缺失 = 首次打包；写失败只警告（清单是优化，不是数据）。 */
static void index_update(const char *out_path, const char *name,
                         uint32_t ver, int32_t w, int32_t e, int32_t s, int32_t n)
{
    char dir[4096], idx[4096 + 32];
    snprintf(dir, sizeof(dir), "%s", out_path);
    char *slash = strrchr(dir, '/');
    if (!slash) slash = strrchr(dir, '\\');
    if (slash) *slash = 0; else strcpy(dir, ".");
    snprintf(idx, sizeof(idx), "%s/nm_index.txt", dir);

    /* 读旧清单，跳过同名条目 */
    char **lines = NULL;
    size_t n_lines = 0, cap = 0;
    FILE *f = fopen(idx, "r");
    if (f) {
        char line[2048];
        while (fgets(line, sizeof(line), f)) {
            char *nm = index_line_name(line);
            if (!nm) continue;
            int keep = strcmp(nm, name) != 0;
            free(nm);
            if (!keep) continue;
            if (n_lines == cap) {
                cap = cap ? cap * 2 : 16;
                char **t = realloc(lines, cap * sizeof(char *));
                if (!t) break;
                lines = t;
            }
            lines[n_lines] = malloc(strlen(line) + 1);
            if (!lines[n_lines]) break;
            strcpy(lines[n_lines], line);
            n_lines++;
        }
        fclose(f);
    }
    /* 追加新条目 */
    const char *base = out_path + (slash ? (size_t)(slash - out_path) + 1 : 0);
    int64_t fsz = 0;
    FILE *sf = fopen(out_path, "rb");
    if (sf) { nm_fseek64(sf, 0, SEEK_END); fsz = nm_ftell64(sf); fclose(sf); }
    char ent[2048];
    snprintf(ent, sizeof(ent), "%s\t%s\t%u\t%d\t%d\t%d\t%d\t%lld\n",
             name, base, ver, w, e, s, n, (long long)fsz);
    if (n_lines == cap) {
        cap = cap ? cap * 2 : 16;
        char **t = realloc(lines, cap * sizeof(char *));
        if (t) lines = t;
    }
    if (lines && n_lines < cap) {
        lines[n_lines] = malloc(strlen(ent) + 1);
        if (lines[n_lines]) { strcpy(lines[n_lines], ent); n_lines++; }
    }
    /* 按省名排序（稳定可 diff） */
    for (size_t i = 0; i + 1 < n_lines; i++)
        for (size_t j = i + 1; j < n_lines; j++) {
            char *a = index_line_name(lines[i]), *b = index_line_name(lines[j]);
            if (a && b && strcmp(a, b) > 0) {
                char *t = lines[i]; lines[i] = lines[j]; lines[j] = t;
            }
            free(a); free(b);
        }
    /* 重写 */
    FILE *wf = fopen(idx, "w");
    if (!wf) {
        fprintf(stderr, "WARN: 清单写不了 %s（扫描兜底不受影响）\n", idx);
    } else {
        for (size_t i = 0; i < n_lines; i++) fputs(lines[i], wf);
        fclose(wf);
        printf("清单: %s（%zu 省）\n", idx, n_lines);
    }
    for (size_t i = 0; i < n_lines; i++) free(lines[i]);
    free(lines);
}

/* 批量模式：扫描父目录下含 manifest.txt 的子目录，逐省打包 */
static int nm_pack_main(int argc, char **argv);   /* 前向声明 */
static int batch_pack(const char *batch_root, const char *out_dir,
                      const char *places, int level, int verify)
{
    DIR *d = opendir(batch_root);
    if (!d) {
        fprintf(stderr, "ERROR: 批量目录打不开 %s\n", batch_root);
        return 1;
    }
    int total = 0, ok = 0, fail = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char sub[4096];
        snprintf(sub, sizeof(sub), "%s/%s", batch_root, e->d_name);
        struct stat st;
        if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        /* 必须含 manifest.txt 才是省目录 */
        char mpath[4096];
        snprintf(mpath, sizeof(mpath), "%s/manifest.txt", sub);
        if (stat(mpath, &st) != 0) continue;

        /* 输出路径 */
        char out[4096];
        snprintf(out, sizeof(out), "%s/%s.nm", out_dir, e->d_name);

        printf("\n========== 批量: %s ==========\n", e->d_name);
        total++;

        /* 构造单省打包参数 */
        char in_arg[4200], out_arg[4200], level_arg[64], places_arg[4200];
        snprintf(in_arg, sizeof(in_arg), "--in=%s", sub);
        snprintf(out_arg, sizeof(out_arg), "--out=%s", out);
        snprintf(level_arg, sizeof(level_arg), "--level=%d", level);
        if (places && *places)
            snprintf(places_arg, sizeof(places_arg), "--places=%s", places);
        else
            places_arg[0] = 0;

        /* 直接调用单省打包逻辑（通过 main 的参数解析） */
        /* 这里用递归调用：构造 argv 数组调 main */
        const char *argv[] = {
            "skedaddle_nm_pack",
            in_arg, out_arg, level_arg,
            places_arg[0] ? places_arg : NULL,
            NULL
        };
        int argc = 1;
        for (int i = 1; i < 5 && argv[i]; i++) argc++;

        int rc = nm_pack_main(argc, (char **)argv);
        if (rc == 0) {
            ok++;
            /* 自动验证 */
            if (verify) {
                printf("  [验证] 校验 %s ...\n", out);
                /* 简单验证：检查文件存在 + magic */
                FILE *vf = fopen(out, "rb");
                if (vf) {
                    uint8_t magic[4];
                    if (fread(magic, 1, 4, vf) == 4 &&
                        memcmp(magic, "NMAP", 4) == 0) {
                        printf("  [验证] OK: magic NMAP 匹配\n");
                    } else {
                        printf("  [验证] FAIL: magic 不匹配\n");
                        fail++;
                    }
                    fclose(vf);
                } else {
                    printf("  [验证] FAIL: 文件打不开\n");
                    fail++;
                }
            }
        } else {
            fail++;
            fprintf(stderr, "  [批量] %s 打包失败（exit %d）\n", e->d_name, rc);
        }
    }
    closedir(d);
    printf("\n========== 批量完成: %d 省, 成功 %d, 失败 %d ==========\n",
           total, ok, fail);
    return fail > 0 ? 1 : 0;
}

/* 单省打包逻辑（从 main 抽出，供批量调用） */
static int nm_pack_main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL, *places = NULL;
    int list_only = 0;
    int level = 9;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        size_t L = strlen(a);
        if (L >= 6 && a[0]=='-' && a[1]=='-' && a[2]=='i' && a[3]=='n' && a[4]=='=') {
            in = a + 5;
        } else if (L >= 7 && a[0]=='-' && a[1]=='-' && a[2]=='o' && a[3]=='u' && a[4]=='t' && a[5]=='=') {
            out = a + 6;
        } else if (L > 9 && strncmp(a, "--places=", 9) == 0) {
            places = a + 9;
        } else if (strcmp(a, "--list") == 0) {
            list_only = 1;
        } else if (L > 9 && strncmp(a, "--level=", 8) == 0) {
            level = atoi(a + 8);
            if (level < 1) level = 1;
            if (level > 19) level = 19;
        }
    }
    if (!in || (!out && !list_only)) {
        fprintf(stderr, "用法: %s --in=<省目录> --out=<输出.nm> "
                        "[--places=<全国地名库>] [--list] [--level=1..19]\n", argv[0]);
        return 1;
    }

    FileList fl = {0};
    if (walk_dir(in, "", &fl) != 0) {
        fprintf(stderr, "ERROR: 扫描目录失败 %s\n", in);
        return 1;
    }
    if (fl.n == 0) {
        fprintf(stderr, "ERROR: 目录是空的 %s\n", in);
        return 1;
    }

    int32_t bb_s = 0, bb_w = 0, bb_n = 0, bb_e = 0;
    int has_bbox = (parse_bbox(in, &bb_s, &bb_w, &bb_n, &bb_e) == 0);

    /* --places：从全国地名库抽 bbox 子集 */
    long long st_place = -1, st_gram = -1, st_alarm = -1;
    uint8_t *addr_buf = NULL; uint32_t addr_sz = 0;
    if (places && *places) {
        char tmp[4096 + 32];
        snprintf(tmp, sizeof(tmp), "%s.addr_tmp", out ? out : "addr.tmp");
        if (!has_bbox) {
            fprintf(stderr, "WARN: manifest 无 bbox_e7，跳过 --places 抽取\n");
        } else if (fl_push(&fl, "places.db", 0) != 0) {
            fprintf(stderr, "ERROR: OOM\n");
            return 1;
        } else if (build_addr_subset(places, tmp,
                                     bb_s - 200000, bb_w - 200000,
                                     bb_n + 200000, bb_e + 200000,
                                     &st_place, &st_gram, &st_alarm) != 0) {
            fprintf(stderr, "WARN: address 段抽不出，本包不带内嵌地名库\n");
            fl.n--;
            free(fl.paths[fl.n]);
        } else {
            uint32_t sz = 0;
            uint8_t *buf = slurp(tmp, &sz);
            remove(tmp);
            if (!buf) {
                fprintf(stderr, "WARN: 子库读不出来，本包不带内嵌地名库\n");
                fl.n--;
                free(fl.paths[fl.n]);
            } else {
                addr_buf = buf;
                addr_sz  = sz;
                fl.sizes[fl.n - 1] = sz;
                printf("address 子库: place=%lld gram=%lld alarm=%lld（%u 字节）\n",
                       st_place, st_gram, st_alarm, sz);
            }
        }
    }

    /* 按名字排序 */
    fl_sort(&fl);

    /* 分 section 统计 */
    uint32_t sz_route = 0, sz_disp = 0, sz_contour = 0, sz_addr = 0;
    uint32_t n_route = 0, n_disp = 0, n_contour = 0, n_addr = 0;
    for (size_t i = 0; i < fl.n; i++) {
        const char *sec = section_of(fl.paths[i]);
        if (strcmp(sec, "disp") == 0)        { sz_disp    += (uint32_t)fl.sizes[i]; n_disp++; }
        else if (strcmp(sec, "contour") == 0){ sz_contour += (uint32_t)fl.sizes[i]; n_contour++; }
        else if (strcmp(sec, "address") == 0){ sz_addr    += (uint32_t)fl.sizes[i]; n_addr++; }
        else                                 { sz_route   += (uint32_t)fl.sizes[i]; n_route++; }
    }

    printf("=== nm_pack ===\n");
    printf("输入目录: %s（zstd level %d）\n", in, level);
    printf("  routing : %u 文件, %u 字节\n", n_route, sz_route);
    printf("  disp    : %u 文件, %u 字节\n", n_disp, sz_disp);
    printf("  contour : %u 文件, %u 字节\n", n_contour, sz_contour);
    printf("  address : %u 文件, %u 字节\n", n_addr, sz_addr);
    printf("  合计    : %zu 文件\n", fl.n);

    if (list_only) {
        for (size_t i = 0; i < fl.n; i++)
            printf("    [%s] %s  %zu 字节\n",
                   section_of(fl.paths[i]), fl.paths[i], fl.sizes[i]);
        free(addr_buf);
        return 0;
    }

    /* 写文件 */
    FILE *f = fopen(out, "wb");
    if (!f) { perror("fopen"); return 1; }

    const int n_sec = 3 + (addr_buf ? 1 : 0);
    NmSection sec[4];
    memset(sec, 0, sizeof(sec));
    strcpy(sec[0].name, "routing");
    strcpy(sec[1].name, "disp");
    strcpy(sec[2].name, "contour");
    if (n_sec > 3) strcpy(sec[3].name, "address");

    for (int i = 0; i < n_sec; i++) sec[i].offset = 0;

    /* 写 header */
    uint8_t hdr[NM_HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    uint32_t magic = NM_MAGIC;
    uint32_t ver   = NM_VERSION;
    uint32_t nsec  = (uint32_t)n_sec;
    memcpy(hdr + 0, &magic, 4);
    memcpy(hdr + 4, &ver,   4);
    memcpy(hdr + 8, &nsec,  4);
    if (has_bbox) {
        memcpy(hdr + 12, &bb_w, 4);
        memcpy(hdr + 16, &bb_e, 4);
        memcpy(hdr + 20, &bb_s, 4);
        memcpy(hdr + 24, &bb_n, 4);
        printf("bbox: s=%d w=%d n=%d e=%d\n", bb_s, bb_w, bb_n, bb_e);
    } else {
        printf("WARN: 无法解析 manifest bbox_e7，bbox 留空\n");
    }
    uint32_t crc = nm_crc32(hdr, NM_HEADER_SIZE);
    memcpy(hdr + 28, &crc, 4);
    if (wbuf(f, hdr, sizeof(hdr)) != 0) goto write_fail;

    /* 写目录表 */
    for (int i = 0; i < n_sec; i++) {
        if (wbuf(f, &sec[i], NM_SECTION_HDR) != 0) goto write_fail;
    }

    /* 逐 section 写 */
    for (int s = 0; s < n_sec; s++) {
        const char *want = sec[s].name;

        uint32_t nfiles = 0;
        for (size_t i = 0; i < fl.n; i++)
            if (strcmp(section_of(fl.paths[i]), want) == 0) nfiles++;

        NmTocEnt *ent = calloc(nfiles ? nfiles : 1, sizeof(NmTocEnt));
        if (!ent) { fprintf(stderr, "ERROR: OOM\n"); goto write_fail; }

        int64_t sec_off = nm_ftell64(f);

        uint32_t name_off = 0, idx = 0;
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            ent[idx].path_off = name_off;
            name_off += (uint32_t)strlen(fl.paths[i]) + 1;
            idx++;
        }

        if (wbuf(f, &nfiles, 4) != 0) goto write_fail;
        int64_t toc_base = nm_ftell64(f);
        for (uint32_t i = 0; i < nfiles; i++) {
            uint8_t z[12] = {0};
            if (wbuf(f, z, NM_TOC_ENT) != 0) goto write_fail;
        }

        /* 写文件名池 */
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            uint32_t rel_len = (uint32_t)strlen(fl.paths[i]) + 1;
            if (wbuf(f, fl.paths[i], rel_len) != 0) goto write_fail;
        }
        while ((nm_ftell64(f) & 3) != 0) fputc(0, f);

        /* 数据单遍 */
        uint32_t total_written = 0, total_raw = 0;
        uint32_t n_raw = 0, n_zstd = 0;
        idx = 0;
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            uint32_t raw_sz = 0;
            uint8_t *raw;
            if (strcmp(fl.paths[i], "places.db") == 0 && addr_buf) {
                raw = malloc(addr_sz ? addr_sz : 1);
                if (!raw) { fprintf(stderr, "ERROR: OOM\n"); goto write_fail; }
                memcpy(raw, addr_buf, addr_sz);
                raw_sz = addr_sz;
            } else {
                char full[4096];
                snprintf(full, sizeof(full), "%s/%s", in, fl.paths[i]);
                raw = slurp(full, &raw_sz);
                if (!raw) {
                    fprintf(stderr, "ERROR: 读文件失败 %s\n", full);
                    goto write_fail;
                }
            }
            ent[idx].raw_sz = raw_sz;
            total_raw += raw_sz;

            if (raw_sz == 0) {
                ent[idx].zstd_sz = 0;
                idx++;
                continue;
            }

            int stored_raw = already_compressed(fl.paths[i]);
            if (!stored_raw && raw_sz > 0) {
                size_t dst_cap = ZSTD_compressBound(raw_sz);
                uint8_t *cbuf = malloc(dst_cap);
                if (cbuf) {
                    size_t csz = ZSTD_compress(cbuf, dst_cap, raw, raw_sz, level);
                    if (!ZSTD_isError(csz) && csz < NM_RAW_FLAG) {
                        if (wbuf(f, cbuf, csz) != 0) { free(cbuf); goto write_fail; }
                        ent[idx].zstd_sz = (uint32_t)csz;
                        total_written += (uint32_t)csz;
                        n_zstd++;
                        free(cbuf);
                        free(raw);
                        idx++;
                        continue;
                    }
                    free(cbuf);
                }
            }
            if (wbuf(f, raw, raw_sz) != 0) { free(raw); goto write_fail; }
            ent[idx].zstd_sz = NM_RAW_FLAG;
            total_written += raw_sz;
            n_raw++;
            free(raw);
            idx++;
            if (over_4g(f, want)) goto write_fail;
        }
        while ((nm_ftell64(f) & 3) != 0) fputc(0, f);

        /* 回写 TOC */
        if (nm_fseek64(f, toc_base, SEEK_SET) != 0) goto write_fail;
        for (uint32_t i = 0; i < nfiles; i++) {
            if (wbuf(f, &ent[i], NM_TOC_ENT) != 0) goto write_fail;
        }
        if (fseek(f, 0, SEEK_END) != 0) goto write_fail;

        /* 回写 section 目录表 */
        int64_t end = nm_ftell64(f);
        sec[s].offset = (uint32_t)sec_off;
        sec[s].size   = (uint32_t)(end - sec_off);
        if (fseek(f, NM_HEADER_SIZE + s * NM_SECTION_HDR + 24, SEEK_SET) != 0) goto write_fail;
        if (wbuf(f, &sec[s].offset, 4) != 0) goto write_fail;
        if (wbuf(f, &sec[s].size,   4) != 0) goto write_fail;
        if (fseek(f, 0, SEEK_END) != 0) goto write_fail;

        if (total_raw > 0)
            printf("  [%s] %u 文件, 原始 %u → 写出 %u (%.0f%%)%s\n",
                   want, nfiles, total_raw, total_written,
                   100.0 * total_written / total_raw,
                   n_raw ? "（含原文存储）" : "");
        else
            printf("  [%s] 0 文件\n", want);
        free(ent);
    }

    if (fflush(f) != 0 || fclose(f) != 0) {
        fprintf(stderr, "ERROR: 写盘失败 %s\n", out);
        remove(out);
        return 1;
    }
    printf("输出: %s\n", out);
    char prov[256];
    snprintf(prov, sizeof(prov), "%s", base_name_of(out));
    size_t plen = strlen(prov);
    if (plen > 3 && strcmp(prov + plen - 3, ".nm") == 0) prov[plen - 3] = 0;
    index_update(out, prov, NM_VERSION, bb_w, bb_e, bb_s, bb_n);
    free(addr_buf);
    printf("DONE\n");
    return 0;

write_fail:
    fprintf(stderr, "ERROR: 写文件失败，删除半截产物\n");
    fclose(f);
    remove(out);
    free(addr_buf);
    return 1;
}

int main(int argc, char **argv)
{
    const char *batch = NULL, *out_dir = NULL;
    int verify = 0;
    int level = 9;

    /* 解析批量模式参数 */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        size_t L = strlen(a);
        if (L > 7 && strncmp(a, "--batch=", 8) == 0) {
            batch = a + 8;
        } else if (L > 9 && strncmp(a, "--out-dir=", 10) == 0) {
            out_dir = a + 10;
        } else if (strcmp(a, "--verify") == 0) {
            verify = 1;
        } else if (L > 9 && strncmp(a, "--level=", 8) == 0) {
            level = atoi(a + 8);
        }
    }

    /* 批量模式 */
    if (batch) {
        if (!out_dir) {
            fprintf(stderr, "ERROR: --batch 需要配合 --out-dir=<输出目录>\n");
            return 1;
        }
        /* 确保输出目录存在 */
        sk_mkdir_p(out_dir);
        /* 从批量参数中提取 --places */
        const char *places = NULL;
        for (int i = 1; i < argc; i++) {
            if (strncmp(argv[i], "--places=", 9) == 0) {
                places = argv[i] + 9;
                break;
            }
        }
        return batch_pack(batch, out_dir, places, level, verify);
    }

    /* 单省模式：转交 nm_pack_main */
    return nm_pack_main(argc, argv);
}
