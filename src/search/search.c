#include "search/search.h"
#include "search/addr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <sqlite3.h>

#include "utils/geo.h"
#include "utils/sqlite_mem.h"

/* ---------------------------------------------------------------------------
 * 实现要点见 search.h 顶部。这里只写三件容易写错的事：
 *   1. bigram 必须按**字符**切，不是按字节（UTF-8 汉字 3 字节，按字节切
 *      会把一个字劈成两半，和建库时的 gram 对不上，搜索永远 0 结果）
 *   2. gram 只负责召回，必须再用子串复核
 *   3. LIKE 的 % 和 _ 要转义，否则用户敲个 "%" 就等于全表匹配
 * ------------------------------------------------------------------------- */

#define MAX_GRAMS   32
#define GRAM_BYTES  16
#define CAND_MAX    3000      /* 候选上限：再多也进不了 top-K，别白算 */
#define LIMIT_DEF   20
#define LIMIT_MAX   64
#define TILE_Z_SIDECAR 14     /* 只有当 .meta 缺失时才回落到这个默认值 */
#define INDEX_VERSION_SIDECAR 1

struct SearchDb {
    sqlite3      *db;
    sqlite3_stmt *st_one;     /* SELECT ... FROM place WHERE id=? */
    /* sidecar 统一索引（products/search_index.db，可选）：name_trigram /
       feature_category / tile_feature / address_core。缺失时退化为原 bigram。 */
    sqlite3      *idx_db;
    sqlite3_stmt *idx_one;    /* SELECT ... FROM feature WHERE id=? */
    int           idx_enabled;
    int           idx_tile_z;      /* 来自 <sidecar>.meta，默认 TILE_Z_SIDECAR */
    int           idx_schema_version;
    /* 运行期外部 POI 补充索引（见 search.h）。NULL/0 ⇒ 走纯 DB 路径，
       查询结果与接入外部 POI 之前逐条一致。 */
    SearchExtPoi *ext;
    int           n_ext;
};

/* ---- UTF-8 ---- */

/* 返回下一个字符起点。不校验合法性：非法字节按 1 字节推进，不至于死循环。 */
static const char *u8_next(const char *p, const char *end)
{
    unsigned char c = (unsigned char)*p;
    int n = 1;
    if      (c >= 0xF0) n = 4;
    else if (c >= 0xE0) n = 3;
    else if (c >= 0xC0) n = 2;
    const char *q = p + n;
    return q > end ? end : q;
}

/* 地址串规范化（见 search.h）。UTF-8 逐"字符"处理，多字节整段复制，
 * 绝不劈开汉字；规范化只会变短或等长，不会变长。 */
int search_normalize_addr(const char *in, char *out, size_t cap)
{
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!in) return 0;
    const unsigned char *p = (const unsigned char *)in;
    size_t o = 0;
    while (*p && o + 4 < cap) {
        if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x80) { p += 3; continue; } /* U+3000 */
        if (p[0] == 0xEF && p[1] == 0xBC && p[2] >= 0x90 && p[2] <= 0x99) {    /* U+FF10..19 */
            out[o++] = (char)('0' + (p[2] - 0x90)); p += 3; continue;
        }
        if (p[0] == 0xEF && p[1] == 0xBC && p[2] >= 0xA1 && p[2] <= 0xBA) {    /* U+FF21..3A */
            out[o++] = (char)('a' + (p[2] - 0xA1)); p += 3; continue;
        }
        if (p[0] == 0xEF && p[1] == 0xBD && p[2] >= 0x81 && p[2] <= 0x9A) {    /* U+FF41..5A */
            out[o++] = (char)('a' + (p[2] - 0x81)); p += 3; continue;
        }
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { p++; continue; }
        if (*p >= 'A' && *p <= 'Z') { out[o++] = (char)(*p + 32); p++; continue; }
        if (*p < 0x80) { out[o++] = (char)*p; p++; continue; }
        size_t len = (*p >= 0xF0) ? 4 : (*p >= 0xE0) ? 3 : (*p >= 0xC0) ? 2 : 1;
        size_t k = 0;
        for (; k < len && p[k]; k++) out[o + k] = (char)p[k];
        o += k; p += k;
    }
    out[o] = '\0';
    if (o >= 3) {
        unsigned char a = (unsigned char)out[o-3], b = (unsigned char)out[o-2],
                      c = (unsigned char)out[o-1];
        if ((a == 0xE5 && b == 0x8F && c == 0xB7) ||   /* 号 */
            (a == 0xE8 && b == 0x99 && c == 0x9F)) {   /* 號 */
            o -= 3; out[o] = '\0';
        }
    }

    /* 地址层深化（2026-11-12）：含数字且能拆出「街道 + 号码」时，把
       「88号3单元 / 88号楼」这类附加部分削掉，只留建库端同款的检索核。
       ★ 普通地名（无数字或没有街道后缀）完全不走这条 ⇒ 仍是恒等变换，
         既有搜索判据逐条不变（负向对照锚点）。
       ★ 建库端 make_addr_name 的输入本来就是「街道+号码」，拆出来的核
         与原串相同 ⇒ **存量 places_auto.db 无需重建**。
       ★ addr_core_key 不回调本函数（addr.c 顶部有说明），无递归。 */
    if (o >= 4) {
        int has_digit = 0;
        for (size_t i = 0; i < o; i++)
            if (out[i] >= '0' && out[i] <= '9') { has_digit = 1; break; }
        if (has_digit) {
            AddrParts ap;
            char core[256];
            if (addr_split(out, &ap) == 0 && *ap.street && *ap.number &&
                addr_core_key(&ap, core, sizeof(core)) > 0) {
                size_t cl = strlen(core);
                if (cl > 0 && cl < o) {
                    memcpy(out, core, cl + 1);
                    o = cl;
                }
            }
        }
    }
    return (int)o;
}

int search_bigrams(const char *q, char grams[][GRAM_BYTES], int max_grams,
                   int *chars)
{
    if (!q) { if (chars) *chars = 0; return 0; }
    const char *end = q + strlen(q);
    const char *st[MAX_GRAMS + 2];
    int nc = 0;
    for (const char *p = q; p < end && nc < MAX_GRAMS + 2;) {
        st[nc++] = p;
        p = u8_next(p, end);
    }
    if (chars) *chars = nc;

    int ng = 0;
    for (int i = 0; i + 1 < nc && ng < max_grams; i++) {
        const char *s = st[i];
        const char *e = (i + 2 < nc) ? st[i + 2] : end;
        size_t len = (size_t)(e - s);
        if (len == 0) continue;
        if (len > GRAM_BYTES - 1) len = GRAM_BYTES - 1;
        int dup = 0;
        for (int k = 0; k < ng; k++)
            if (strlen(grams[k]) == len && memcmp(grams[k], s, len) == 0) { dup = 1; break; }
        if (dup) continue;                     /* "呵呵" 只算一个 gram */
        memcpy(grams[ng], s, len);
        grams[ng][len] = '\0';
        ng++;
    }
    return ng;
}

/* sidecar 的 name_trigram 以 UTF-8 字符为单位切 3 字窗口（与 Python 建库端
   ngrams(s,3) 同口径）。只用于召回，仍由 cand_push 做子串复核。 */
static int search_trigrams(const char *q, char out[][GRAM_BYTES], int max,
                           int *chars)
{
    if (!q) { if (chars) *chars = 0; return 0; }
    const char *end = q + strlen(q);
    const char *st[MAX_GRAMS + 4];
    int nc = 0;
    for (const char *p = q; p < end && nc < MAX_GRAMS + 4;) {
        st[nc++] = p;
        p = u8_next(p, end);
    }
    if (chars) *chars = nc;

    int ng = 0;
    for (int i = 0; i + 2 < nc && ng < max; i++) {
        const char *s = st[i];
        const char *e = (i + 3 < nc) ? st[i + 3] : end;
        size_t len = (size_t)(e - s);
        if (len == 0) continue;
        if (len > GRAM_BYTES - 1) len = GRAM_BYTES - 1;
        int dup = 0;
        for (int k = 0; k < ng; k++)
            if (strlen(out[k]) == len && memcmp(out[k], s, len) == 0) { dup = 1; break; }
        if (dup) continue;
        memcpy(out[ng], s, len);
        out[ng][len] = '\0';
        ng++;
    }
    return ng;
}

/* LIKE 转义：\ % _ 都是通配符，用户输入的必须当字面量 */
static void like_literal(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; s[i] && o + 3 < n; i++) {
        if (s[i] == '\\' || s[i] == '%' || s[i] == '_') {
            out[o++] = '\\';
            out[o++] = s[i];
        } else {
            out[o++] = s[i];
        }
    }
    out[o] = '\0';
}

/* ---- 候选 id 收集 ---- */

typedef struct { uint32_t *v; int n, cap; } IdList;

static int ids_push(IdList *l, uint32_t id)
{
    /* 主库 bigram 与 sidecar trigram 会召回同一批 id；重复候选会让同样的
       place 在 cand 表占两个坑，top-K 还可能挤出别的候选。保持有序后二分
       查找 + 一次 memmove，避免逐条线性比较退化成 O(n²)。 */
    int lo = 0, hi = l->n;                 /* 第一个 >= id 的位置 */
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (l->v[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo < l->n && l->v[lo] == id) return 0;
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 512;
        if (nc > CAND_MAX) nc = CAND_MAX;
        if (l->n >= nc) return 0;          /* 到上限就丢弃，保住耗时 */
        uint32_t *nv = realloc(l->v, (size_t)nc * sizeof(uint32_t));
        if (!nv) return -1;
        l->v = nv; l->cap = nc;
    }
    if (lo < l->n)
        memmove(l->v + lo + 1, l->v + lo, (size_t)(l->n - lo) * sizeof(uint32_t));
    l->v[lo] = id;
    l->n++;
    return 0;
}

/* 交集：含有全部 ng 个 gram 的 place_id */
static int ids_by_grams(SearchDb *d, char grams[][GRAM_BYTES], int ng, IdList *out)
{
    char sql[1536];
    int pos = snprintf(sql, sizeof(sql),
                       "SELECT place_id FROM gram WHERE gram IN (");
    for (int i = 0; i < ng; i++)
        pos += snprintf(sql + pos, sizeof(sql) - (size_t)pos, "%s?", i ? "," : "");
    pos += snprintf(sql + pos, sizeof(sql) - (size_t)pos,
                    ") GROUP BY place_id HAVING COUNT(DISTINCT gram)=%d", ng);
    if (pos < 0 || (size_t)pos >= sizeof(sql)) return -1;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    for (int i = 0; i < ng; i++)
        sqlite3_bind_text(st, i + 1, grams[i], -1, SQLITE_TRANSIENT);

    while (sqlite3_step(st) == SQLITE_ROW) {
        if (ids_push(out, (uint32_t)sqlite3_column_int64(st, 0)) != 0) break;
        if (out->n >= CAND_MAX) break;
    }
    sqlite3_finalize(st);
    return 0;
}

/* 单字：gram 前缀（仍走 (gram,place_id) 索引的范围扫描） */
static int ids_by_prefix(SearchDb *d, const char *q, IdList *out)
{
    char pat[GRAM_BYTES + 8];
    char lit[GRAM_BYTES];
    like_literal(q, lit, sizeof(lit));
    snprintf(pat, sizeof(pat), "%s%%", lit);

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->db,
            "SELECT place_id FROM gram WHERE gram LIKE ?1 ESCAPE '\\' LIMIT 4000",
            -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, pat, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        /* 同一个 place 可能有多个以该字开头的 gram；ids_push 负责去重 */
        if (ids_push(out, (uint32_t)sqlite3_column_int64(st, 0)) != 0) break;
        if (out->n >= CAND_MAX) break;
    }
    sqlite3_finalize(st);
    return 0;
}

/* 兜底：全表扫 name（place 表没有 name 索引，只在前面都找不到时才用） */
static int ids_by_scan(SearchDb *d, const char *q, IdList *out)
{
    char pat[160];
    char lit[128];
    like_literal(q, lit, sizeof(lit));
    snprintf(pat, sizeof(pat), "%%%s%%", lit);

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->db,
            "SELECT id FROM place WHERE name LIKE ?1 ESCAPE '\\' LIMIT 2000",
            -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, pat, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (ids_push(out, (uint32_t)sqlite3_column_int64(st, 0)) != 0) break;
        if (out->n >= CAND_MAX) break;
    }
    sqlite3_finalize(st);
    return 0;
}

/* ---- sidecar 索引召回 ----------------------------------------------------
 * 三个入口（trigram / 地址核 / 短词扫描）都复用相同的分类/瓦片过滤片段。
 * 这里产生的 id 与主库 bigram id 走同一个 IdList，最终仍由 cand_push 复核。 */
static int idx_append_joins(char *sql, size_t cap, int *pos,
                            const SearchQueryOpts *opts)
{
    int cat = opts && opts->category && *opts->category;
    int tile = opts && opts->have_tile;
    int n;
    if (cat) {
        n = snprintf(sql + *pos, cap - (size_t)*pos,
                     " JOIN feature_category fc ON fc.feature_id=f.id");
        if (n < 0 || (size_t)n >= cap - (size_t)*pos) return -1;
        *pos += n;
    }
    if (tile) {
        n = snprintf(sql + *pos, cap - (size_t)*pos,
                     " JOIN tile_feature tf ON tf.feature_id=f.id");
        if (n < 0 || (size_t)n >= cap - (size_t)*pos) return -1;
        *pos += n;
    }
    return 0;
}

static int idx_append_where(char *sql, size_t cap, int *pos, int *where,
                            const SearchQueryOpts *opts, int *nparam)
{
    int cat = opts && opts->category && *opts->category;
    int tile = opts && opts->have_tile;
    int n;
    if (cat) {
        n = snprintf(sql + *pos, cap - (size_t)*pos,
                     "%s fc.category_id IN ("
                     "SELECT id FROM category WHERE name=? UNION "
                     "SELECT id FROM category WHERE parent_id="
                     "(SELECT id FROM category WHERE name=?))",
                     *where ? " AND" : " WHERE");
        if (n < 0 || (size_t)n >= cap - (size_t)*pos) return -1;
        *pos += n; *where = 1; *nparam += 2;
    }
    if (tile) {
        n = snprintf(sql + *pos, cap - (size_t)*pos,
                     "%s tf.tile_z=? AND tf.tile_x=? AND tf.tile_y=?",
                     *where ? " AND" : " WHERE");
        if (n < 0 || (size_t)n >= cap - (size_t)*pos) return -1;
        *pos += n; *where = 1; *nparam += 3;
    }
    return 0;
}

/* 类别别名唯一可信源在 sidecar 的 category_alias 表（由建库脚本写入）；
 * 这里不再内嵌中英对照，避免 C/Python 两份表漂移。旧库没有该表时原样返回。 */
static void idx_category_canonical(SearchDb *d, const char *s,
                                   char *out, size_t cap)
{
    snprintf(out, cap, "%s", s ? s : "");
    if (!d || !d->idx_db || !s || !*s) return;
    sqlite3_stmt *st = NULL;
    static const char *sql =
        "SELECT canonical FROM category_alias WHERE alias=?1 "
        "UNION SELECT name FROM category WHERE name=?1 LIMIT 1";
    if (sqlite3_prepare_v2(d->idx_db, sql, -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_text(st, 1, s, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *v = sqlite3_column_text(st, 0);
        if (v) snprintf(out, cap, "%s", (const char *)v);
    }
    sqlite3_finalize(st);
}

static int idx_bind_filters(SearchDb *d, sqlite3_stmt *st,
                            const SearchQueryOpts *opts, int *nparam)
{
    int cat = opts && opts->category && *opts->category;
    int tile = opts && opts->have_tile;
    if (cat) {
        char cn[96];
        idx_category_canonical(d, opts->category, cn, sizeof(cn));
        sqlite3_bind_text(st, (*nparam)++, cn, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, (*nparam)++, cn, -1, SQLITE_TRANSIENT);
    }
    if (tile) {
        sqlite3_bind_int(st, (*nparam)++, d->idx_tile_z ? d->idx_tile_z : TILE_Z_SIDECAR);
        sqlite3_bind_int(st, (*nparam)++, opts->tile_x);
        sqlite3_bind_int(st, (*nparam)++, opts->tile_y);
    }
    return 0;
}

static int idx_ids_by_trigrams(SearchDb *d, char tri[][GRAM_BYTES], int nt,
                               const SearchQueryOpts *opts, IdList *out)
{
    if (!d->idx_db || !d->idx_enabled || nt <= 0) return 0;
    char sql[2304];
    int pos = snprintf(sql, sizeof(sql), "SELECT f.id FROM feature f");
    if (pos < 0 || (size_t)pos >= sizeof(sql)) return -1;
    if (idx_append_joins(sql, sizeof(sql), &pos, opts) != 0) return -1;
    for (int i = 0; i < nt; i++) {
        int n = snprintf(sql + pos, sizeof(sql) - (size_t)pos,
                         " JOIN name_trigram t%d ON t%d.feature_id=f.id", i, i);
        if (n < 0 || (size_t)n >= sizeof(sql) - (size_t)pos) return -1;
        pos += n;
    }
    int where = 0, nparam = 0;
    if (idx_append_where(sql, sizeof(sql), &pos, &where, opts, &nparam) != 0) return -1;
    if (where) {
        for (int i = 0; i < nt; i++) {
            int n = snprintf(sql + pos, sizeof(sql) - (size_t)pos,
                             " AND t%d.token=?", i);
            if (n < 0 || (size_t)n >= sizeof(sql) - (size_t)pos) return -1;
            pos += n;
        }
    } else {
        for (int i = 0; i < nt; i++) {
            int n = snprintf(sql + pos, sizeof(sql) - (size_t)pos,
                             "%s t%d.token=?", i ? " AND" : " WHERE", i);
            if (n < 0 || (size_t)n >= sizeof(sql) - (size_t)pos) return -1;
            pos += n;
        }
    }
    nparam += nt;
    int n = snprintf(sql + pos, sizeof(sql) - (size_t)pos, " GROUP BY f.id");
    if (n < 0 || (size_t)n >= sizeof(sql) - (size_t)pos) return -1;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->idx_db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    int p = 1;
    idx_bind_filters(d, st, opts, &p);
    for (int i = 0; i < nt; i++)
        sqlite3_bind_text(st, p++, tri[i], -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (ids_push(out, (uint32_t)sqlite3_column_int64(st, 0)) != 0) break;
        if (out->n >= CAND_MAX) break;
    }
    sqlite3_finalize(st);
    return 0;
}

static int idx_ids_by_addr(SearchDb *d, const char *qn,
                           const SearchQueryOpts *opts, IdList *out)
{
    if (!d->idx_db || !d->idx_enabled || !*qn) return 0;
    char sql[1536], lit[160], pat[180];
    int pos = snprintf(sql, sizeof(sql),
                       "SELECT f.id FROM feature f"
                       " JOIN address_core ac ON ac.feature_id=f.id");
    if (pos < 0 || (size_t)pos >= sizeof(sql)) return -1;
    if (idx_append_joins(sql, sizeof(sql), &pos, opts) != 0) return -1;
    int where = 0, nparam = 0;
    if (idx_append_where(sql, sizeof(sql), &pos, &where, opts, &nparam) != 0) return -1;
    int n = snprintf(sql + pos, sizeof(sql) - (size_t)pos,
                     "%s ac.core LIKE ? ESCAPE '\\' GROUP BY f.id",
                     where ? " AND" : " WHERE");
    if (n < 0 || (size_t)n >= sizeof(sql) - (size_t)pos) return -1;
    (void)nparam;

    like_literal(qn, lit, sizeof(lit));
    snprintf(pat, sizeof(pat), "%%%s%%", lit);

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->idx_db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    int p = 1;
    idx_bind_filters(d, st, opts, &p);
    sqlite3_bind_text(st, p, pat, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (ids_push(out, (uint32_t)sqlite3_column_int64(st, 0)) != 0) break;
        if (out->n >= CAND_MAX) break;
    }
    sqlite3_finalize(st);
    return 0;
}

static int idx_ids_by_scan(SearchDb *d, const char *qn,
                           const SearchQueryOpts *opts, IdList *out)
{
    if (!d->idx_db || !d->idx_enabled || !*qn) return 0;
    char sql[1536], lit[160], pat[180];
    int pos = snprintf(sql, sizeof(sql), "SELECT f.id FROM feature f");
    if (pos < 0 || (size_t)pos >= sizeof(sql)) return -1;
    if (idx_append_joins(sql, sizeof(sql), &pos, opts) != 0) return -1;
    int where = 0, nparam = 0;
    if (idx_append_where(sql, sizeof(sql), &pos, &where, opts, &nparam) != 0) return -1;
    int n = snprintf(sql + pos, sizeof(sql) - (size_t)pos,
                     "%s f.name LIKE ? ESCAPE '\\' GROUP BY f.id LIMIT 4000",
                     where ? " AND" : " WHERE");
    if (n < 0 || (size_t)n >= sizeof(sql) - (size_t)pos) return -1;
    (void)nparam;

    like_literal(qn, lit, sizeof(lit));
    snprintf(pat, sizeof(pat), "%%%s%%", lit);

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->idx_db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    int p = 1;
    idx_bind_filters(d, st, opts, &p);
    sqlite3_bind_text(st, p, pat, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (ids_push(out, (uint32_t)sqlite3_column_int64(st, 0)) != 0) break;
        if (out->n >= CAND_MAX) break;
    }
    sqlite3_finalize(st);
    return 0;
}

/* ---- 结果 ---- */

typedef struct { SearchHit h; double score; } Cand;

/* 排序键（越小越靠前）：
 *   有中心：真实距离 / (1 + weight*0.05)
 *     纯按距离排会把"XX村公厕"顶到"中关村"前面；纯按权重排又会把远处的大城
 *     拽到眼前。给权重一个温和折扣，距离仍主导。
 *   无中心：1000 / (1 + weight)（同样是"越小越靠前"）
 *   ★ 两者都必须是正数，下面还要除以"匹配质量"，负数会翻向。
 * 再乘长度惩罚、除匹配质量：全等 > 前缀 > 包含，名字比关键词长太多也要降权
 * （搜"中关村"时"中关村软件园24号楼"不该压过"中关村"本体）。 */
static int cmp_cand(const void *pa, const void *pb)
{
    const Cand *a = (const Cand *)pa, *b = (const Cand *)pb;
    if (a->score < b->score) return -1;
    if (a->score > b->score) return 1;
    if (a->h.weight != b->h.weight) return b->h.weight - a->h.weight;
    return strcmp(a->h.name, b->h.name);
}

/* strstr 的大小写不敏感版（只对 ASCII 生效；UTF-8 的多字节字节值都 >=0x80，
   tolower 不动它们，所以安全） */
static int contains_ci(const char *hay, const char *needle)
{
    if (strstr(hay, needle)) return 1;
    size_t n = strlen(hay), m = strlen(needle);
    if (m == 0 || m > n) return 0;
    for (size_t i = 0; i + m <= n; i++) {
        size_t k = 0;
        for (; k < m; k++) {
            int ca = (unsigned char)hay[i + k], cb = (unsigned char)needle[k];
            if (ca >= 'A' && ca <= 'Z') ca += 32;
            if (cb >= 'A' && cb <= 'Z') cb += 32;
            if (ca != cb) break;
        }
        if (k == m) return 1;
    }
    return 0;
}

/* 单条候选的复核 / 过滤 / 打分。DB 行与外部 POI **共用这一份**，
 * 否则两路排序分迟早漂移（门牌那次两端各写一份规范化就踩过）。
 * 返回 1 = 已加入候选表。 */
static int cand_push(const char *nm, double la, double lo, int kind, int weight,
                     const char *qn, int q_has_digit, int kind_max,
                     int have_center, double clat, double clon, double max_dist_m,
                     Cand *cand, int cap, int *nc)
{
    if (*nc >= cap) return 0;
    /* ★ 子串复核：gram 全中不等于连续；外部 POI 没走 gram 召回，同样要复核 */
    if (!contains_ci(nm, qn)) return 0;
    if (kind_max > 0 && kind > kind_max) return 0;
    if (kind >= 14 && !q_has_digit) return 0;

    SearchHit h;
    snprintf(h.name, sizeof(h.name), "%s", nm);
    h.lat = la; h.lon = lo; h.kind = kind; h.weight = weight;
    h.dist_m = -1;

    double dist = -1;
    if (have_center) {
        dist = sk_haversine_m(clat, clon, la, lo);
        if (max_dist_m > 0 && dist > max_dist_m) return 0;
        h.dist_m = dist;
    }
    double base = have_center ? dist / (1.0 + h.weight * 0.05)
                              : 1000.0 / (1.0 + (double)h.weight);
    int exact  = (strcmp(h.name, qn) == 0);
    int prefix = !exact && (strncmp(h.name, qn, strlen(qn)) == 0);
    double qm   = exact ? 3.0 : (prefix ? 2.0 : 1.0);
    int extra   = (int)strlen(h.name) - (int)strlen(qn);
    if (extra < 0) extra = 0;
    h.score = base * (1.0 + extra * 0.03) / qm;
    cand[*nc].h = h;
    cand[*nc].score = h.score;
    (*nc)++;
    return 1;
}

/* 读取 <sidecar>.meta 里的整数项；缺文件/缺键时回落默认值。 */
static int idx_meta_int(const char *db_path, const char *key, int fallback)
{
    char mp[1200];
    int n = snprintf(mp, sizeof(mp), "%s.meta", db_path ? db_path : "");
    if (n < 0 || (size_t)n >= sizeof(mp)) return fallback;
    FILE *f = fopen(mp, "r");
    if (!f) return fallback;
    int value = fallback;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line;
        while (*k == ' ' || *k == '\t' || *k == '\r' || *k == '\n') k++;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
        char *end = v + strlen(v);
        while (end > v && (end[-1] == '\r' || end[-1] == '\n' ||
                           end[-1] == ' ' || end[-1] == '\t')) end--;
        *end = '\0';
        if (strcmp(k, key) == 0 && *v) { value = atoi(v); break; }
    }
    fclose(f);
    return value > 0 ? value : fallback;
}

const char *search_index_path_for_db(const char *db_path, char *buf, size_t cap)
{
    const char *env = getenv("SKEDADDLE_SEARCH_INDEX");
    if (env && !*env) return NULL;
    if (env && *env) return env;
    if (!db_path || !*db_path || cap == 0) return NULL;
    const char *slash = strrchr(db_path, '/');
    const char *base = slash ? slash + 1 : db_path;
    if (strcmp(base, "search_index.db") == 0) return NULL;
    size_t prefix = slash ? (size_t)(slash - db_path + 1) : 0;
    if (prefix + strlen("search_index.db") + 1 > cap) return NULL;
    memcpy(buf, db_path, prefix);
    strcpy(buf + prefix, "search_index.db");
    return buf;
}

int search_add_index(SearchDb *d, const char *path)
{
    if (!d) return -1;
    if (d->idx_one) { sqlite3_finalize(d->idx_one); d->idx_one = NULL; }
    if (d->idx_db) { sqlite3_close(d->idx_db); d->idx_db = NULL; }
    d->idx_db = NULL; d->idx_one = NULL;
    d->idx_enabled = 0;
    d->idx_tile_z = 0;
    d->idx_schema_version = 0;
    if (!path || !*path) return 0;

    int schema = idx_meta_int(path, "schema_version", INDEX_VERSION_SIDECAR);
    if (schema != INDEX_VERSION_SIDECAR) return -1;
    int tile_z = idx_meta_int(path, "tile_z", TILE_Z_SIDECAR);

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT name,lat,lon,kind,weight,sub FROM feature WHERE id=?",
            -1, &st, NULL) != SQLITE_OK) {
        if (st) sqlite3_finalize(st);
        sqlite3_close(db);
        return -1;
    }
    d->idx_db = db;
    d->idx_one = st;
    d->idx_enabled = 1;
    d->idx_tile_z = tile_z > 0 ? tile_z : TILE_Z_SIDECAR;
    d->idx_schema_version = schema;
    return 0;
}

void search_set_index_enabled(SearchDb *d, int enabled)
{
    if (d) d->idx_enabled = enabled ? 1 : 0;
}

static int idx_count(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
    sqlite3_finalize(st);
    return n;
}

int search_index_info(SearchDb *d, SearchIndexInfo *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!d || !d->idx_db) return 0;
    out->attached = 1;
    out->tile_z = d->idx_tile_z ? d->idx_tile_z : TILE_Z_SIDECAR;
    out->schema_version = d->idx_schema_version;
    out->feature_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM feature");
    out->tile_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM tile_feature");
    out->address_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM address_core");
    out->trigram_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM name_trigram");
    out->category_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM category");
    out->alias_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM category_alias");
    out->render_level_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM render_level");
    out->routing_profile_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM routing_profile");
    out->routing_asset_count = idx_count(d->idx_db, "SELECT COUNT(*) FROM routing_asset");
    return 0;
}

/* Web Mercator 瓦片坐标，与 Python 建库端 ll_to_tile() 同口径。 */
static void idx_ll_to_tile(double lat, double lon, int z, int *tx, int *ty)
{
    double n = (double)(1 << z);
    if (lat > 85.05112878) lat = 85.05112878;
    if (lat < -85.05112878) lat = -85.05112878;
    if (lon > 180.0) lon = 180.0;
    if (lon < -180.0) lon = -180.0;
    double x = (lon + 180.0) / 360.0 * n;
    double r = lat * 3.14159265358979323846 / 180.0;
    double y = (1.0 - log(tan(r) + 1.0 / cos(r)) / 3.14159265358979323846)
             / 2.0 * n;
    int ix = (int)floor(x), iy = (int)floor(y);
    int hi = (1 << z) - 1;
    if (ix < 0) ix = 0; else if (ix > hi) ix = hi;
    if (iy < 0) iy = 0; else if (iy > hi) iy = hi;
    if (tx) *tx = ix;
    if (ty) *ty = iy;
}

/* 外部 POI 没进 sidecar，但 sub 与 SUB_CATEGORY 一一对应，可以在过滤查询里
 * 复用同一套分类/瓦片口径，而不是被整段排除。 */
static const char *ext_sub_category(int sub)
{
    switch (sub) {
        case 1:  return "transit";
        case 2:  return "education";
        case 3:  return "medical";
        case 4:  return "tourism";
        case 5:  return "service";
        default: return "other";
    }
}

static int ext_matches_opts(SearchDb *d, const SearchExtPoi *e,
                            const SearchQueryOpts *opts)
{
    if (!opts) return 1;
    if (opts->category && *opts->category) {
        char want[96];
        idx_category_canonical(d, opts->category, want, sizeof(want));
        if (strcmp(want, "poi") != 0 && strcmp(want, ext_sub_category(e->sub)) != 0)
            return 0;
    }
    if (opts->have_tile) {
        int tx = 0, ty = 0;
        idx_ll_to_tile(e->lat, e->lon,
                       d->idx_tile_z ? d->idx_tile_z : TILE_Z_SIDECAR, &tx, &ty);
        if (tx != opts->tile_x || ty != opts->tile_y) return 0;
    }
    return 1;
}

SearchDb *search_open(const char *db_path)
{
    if (!db_path) return NULL;
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return NULL;
    }
    SearchDb *d = calloc(1, sizeof(*d));
    if (!d) { sqlite3_close(db); return NULL; }
    d->db = db;
    sqlite3_prepare_v2(db, "SELECT name,lat,lon,kind,weight FROM place WHERE id=?",
                       -1, &d->st_one, NULL);

    char ibuf[1024];
    const char *ip = search_index_path_for_db(db_path, ibuf, sizeof(ibuf));
    if (ip) search_add_index(d, ip);
    return d;
}

SearchDb *search_open_mem(const uint8_t *img, uint32_t img_len)
{
    /* 内嵌地名库（.nm 第 4 段）：完整 sqlite 文件镜像 → 只读连接。
     * schema 与 sidecar 一致 ⇒ 查询路径零改动。 */
    sqlite3 *db = sk_sqlite_open_mem(img, img_len);
    if (!db) return NULL;
    SearchDb *d = calloc(1, sizeof(*d));
    if (!d) { sqlite3_close(db); return NULL; }
    d->db = db;
    sqlite3_prepare_v2(db, "SELECT name,lat,lon,kind,weight FROM place WHERE id=?",
                       -1, &d->st_one, NULL);
    return d;
}

void search_close(SearchDb *d)
{
    if (!d) return;
    if (d->st_one) sqlite3_finalize(d->st_one);
    if (d->idx_one) sqlite3_finalize(d->idx_one);
    if (d->db) sqlite3_close(d->db);
    if (d->idx_db) sqlite3_close(d->idx_db);
    free(d->ext);
    free(d);
}

/* ---- 外部 POI -------------------------------------------------------------
 * CSV 格式与 render/labels.c 原来的 poi_ext_load() 逐字兼容：同一份文件、
 * 同一套缺省值与钳位。把解析收在这里是为了让"画"和"搜"看到完全相同的
 * 条目集合（否则显示 3 个点、搜索 2 个点这类问题极难归因）。
 * ------------------------------------------------------------------------- */
int search_ext_load_csv(const char *path, SearchExtPoi **out, int *n_out)
{
    if (n_out) *n_out = 0;
    if (out)   *out = NULL;
    if (!out || !n_out || !path || !*path) return 0;

    FILE *f = fopen(path, "r");
    if (!f) return 0;                       /* 没这份文件 = 空表，正常 */

    SearchExtPoi *v = NULL;
    int n = 0, cap = 0, rc = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char name[64]; double la, lo; int w = 50, sub = 0, got;
        got = sscanf(line, "%63[^,],%lf,%lf,%d,%d", name, &la, &lo, &w, &sub);
        if (got < 3) continue;
        if (la < -90.0 || la > 90.0 || lo < -180.0 || lo > 180.0) continue;
        if (got < 4) w = 50;
        if (sub < 0) sub = 0; else if (sub > 5) sub = 5;
        if (n >= SEARCH_EXT_MAX) break;     /* 软上限：截断而不是吃满内存 */
        if (n == cap) {
            int nc = cap ? cap * 2 : 256;
            SearchExtPoi *q = realloc(v, (size_t)nc * sizeof(SearchExtPoi));
            if (!q) { rc = -1; break; }
            v = q; cap = nc;
        }
        SearchExtPoi *it = &v[n++];
        snprintf(it->name, sizeof(it->name), "%s", name);
        it->lat = la; it->lon = lo;
        it->kind = SEARCH_EXT_KIND;
        it->weight = w; it->sub = sub;
    }
    fclose(f);
    if (rc != 0) { free(v); return -1; }
    *out = v; *n_out = n;
    return 0;
}

int search_add_external(SearchDb *d, const SearchExtPoi *items, int n)
{
    if (!d || !items || n <= 0) return 0;
    if (d->n_ext >= SEARCH_EXT_MAX) return 0;
    int add = n;
    if (add > SEARCH_EXT_MAX - d->n_ext) add = SEARCH_EXT_MAX - d->n_ext;
    SearchExtPoi *q = realloc(d->ext, (size_t)(d->n_ext + add) * sizeof(SearchExtPoi));
    if (!q) return 0;
    d->ext = q;
    memcpy(d->ext + d->n_ext, items, (size_t)add * sizeof(SearchExtPoi));
    d->n_ext += add;
    return add;
}

int search_query(SearchDb *d, const char *q,
                 int have_center, double clat, double clon,
                 double max_dist_m, int kind_max, int limit,
                 SearchHit *out, int cap, int *n_out, uint64_t *elapsed_ms)
{
    return search_query_ex(d, q, NULL, have_center, clat, clon,
                           max_dist_m, kind_max, limit, out, cap, n_out,
                           elapsed_ms);
}

int search_query_ex(SearchDb *d, const char *q, const SearchQueryOpts *opts,
                    int have_center, double clat, double clon,
                    double max_dist_m, int kind_max, int limit,
                    SearchHit *out, int cap, int *n_out, uint64_t *elapsed_ms)
{
    if (n_out) *n_out = 0;
    if (elapsed_ms) *elapsed_ms = 0;
    if (!d || !out || cap <= 0) return -1;
    if (!q || !*q) return 0;                 /* 空串：0 条，不算错 */

    clock_t t0 = clock();

    char qn[256];
    search_normalize_addr(q, qn, sizeof(qn));
    if (!*qn) return 0;

    int q_has_digit = 0;
    for (const char *p = qn; *p; p++)
        if (*p >= '0' && *p <= '9') { q_has_digit = 1; break; }

    int sidecar = d->idx_db && d->idx_enabled;
    int filtered = opts && ((opts->category && *opts->category) || opts->have_tile);
    /* 分类 / 瓦片过滤只有 sidecar 能答；没挂 sidecar 时宁可返回 0，也不
       悄悄忽略条件返回"看起来正常但条件没生效"的结果。 */
    if (filtered && !sidecar) return 0;

    IdList ids = { 0 };
    if (!filtered) {
        char grams[MAX_GRAMS][GRAM_BYTES];
        int nchars = 0;
        int ng = search_bigrams(qn, grams, MAX_GRAMS, &nchars);
        if (ng > 0) {
            ids_by_grams(d, grams, ng, &ids);
        } else {
            ids_by_prefix(d, qn, &ids);
            if (ids.n == 0) {
                free(ids.v);
                ids.v = NULL; ids.n = ids.cap = 0;
                ids_by_scan(d, qn, &ids);
            }
        }
    }

    if (sidecar) {
        char tri[MAX_GRAMS][GRAM_BYTES];
        int nchars = 0;
        int nt = search_trigrams(qn, tri, MAX_GRAMS, &nchars);
        /* 普通单字查询主库已有前缀/兜底，sidecar 再全表扫一遍只会翻倍耗时；
           但分类/瓦片过滤必须走 sidecar，短词时也要让它自己扫。 */
        if (nt > 0 || filtered) {
            if (nt > 0) idx_ids_by_trigrams(d, tri, nt, opts, &ids);
            else        idx_ids_by_scan(d, qn, opts, &ids);
            if (q_has_digit) idx_ids_by_addr(d, qn, opts, &ids);
        }
    }

    int lim = limit > 0 ? limit : LIMIT_DEF;
    if (lim > LIMIT_MAX) lim = LIMIT_MAX;
    if (lim > cap) lim = cap;

    size_t ncap = (size_t)(ids.n > 0 ? ids.n : 0)
                + (size_t)(d->n_ext > 0 ? d->n_ext : 0) + 1;
    Cand *cand = malloc(ncap * sizeof(Cand));
    if (!cand) { free(ids.v); return -1; }
    int nc = 0;

    for (int i = 0; i < ids.n; i++) {
        sqlite3_stmt *st = NULL;
        if (d->st_one) {
            sqlite3_reset(d->st_one);
            sqlite3_bind_int64(d->st_one, 1, (sqlite3_int64)ids.v[i]);
            if (sqlite3_step(d->st_one) == SQLITE_ROW) st = d->st_one;
        }
        /* .nm 内嵌地名库可能只是全国库的子集；sidecar 里的 id 在主库找不到时
           用 sidecar 自己的 feature 行补详情。 */
        if (!st && d->idx_one) {
            sqlite3_reset(d->idx_one);
            sqlite3_bind_int64(d->idx_one, 1, (sqlite3_int64)ids.v[i]);
            if (sqlite3_step(d->idx_one) == SQLITE_ROW) st = d->idx_one;
        }
        if (!st) continue;
        const unsigned char *nm = sqlite3_column_text(st, 0);
        if (!nm) continue;
        cand_push((const char *)nm,
                  sqlite3_column_double(st, 1),
                  sqlite3_column_double(st, 2),
                  sqlite3_column_int(st, 3),
                  sqlite3_column_int(st, 4),
                  qn, q_has_digit, kind_max,
                  have_center, clat, clon, max_dist_m,
                  cand, (int)ncap, &nc);
    }

    /* 外部 POI 的 sub / 坐标能回答同样的分类与瓦片条件，过滤查询也参与并集。 */
    for (int i = 0; i < d->n_ext; i++) {
        const SearchExtPoi *e = &d->ext[i];
        if (!ext_matches_opts(d, e, opts)) continue;
        cand_push(e->name, e->lat, e->lon, e->kind, e->weight,
                  qn, q_has_digit, kind_max,
                  have_center, clat, clon, max_dist_m,
                  cand, (int)ncap, &nc);
    }
    free(ids.v);

    if (nc > 1) qsort(cand, (size_t)nc, sizeof(Cand), cmp_cand);
    int n = nc < lim ? nc : lim;
    for (int i = 0; i < n; i++) out[i] = cand[i].h;
    free(cand);

    if (n_out) *n_out = n;
    if (elapsed_ms)
        *elapsed_ms = (uint64_t)((double)(clock() - t0) / CLOCKS_PER_SEC * 1000);
    return 0;
}

/* ---------------------------------------------------------------------------
 * 逆地理编码：见 search.h 的契约。
 *
 * ★ 为什么用「每级取最近」而不是全局最近：用户点在天安门附近时，最近的
 *   place 可能是一条路名或门牌，单取它会丢掉「北京市 / 东城区」这两级，
 *   显示出来的地址反而没用。分级各取最近再合成，才是地址该有的层级。
 * ★ kind 分组与 places_build.c 的 PLK_* 常量双处锚定（search 层不能
 *   include 建库端头）：1/2 省市、3/4/6/7/9 区县片区、13 路名、14 门牌。
 * ------------------------------------------------------------------------- */
static void reverse_collect(sqlite3_stmt *st, double lat, double lon,
                            double radius_m,
                            char best[4][96], double bd[4])
{
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *nm = sqlite3_column_text(st, 0);
        if (!nm || !*nm) continue;
        int kind = sqlite3_column_int(st, 1);
        int g;
        if      (kind == 1 || kind == 2) g = 0;
        else if (kind == 3 || kind == 4 || kind == 6 || kind == 7 || kind == 9) g = 1;
        else if (kind == 13) g = 2;
        else if (kind == 14) g = 3;
        else continue;
        double dm = sk_haversine_m(lat, lon,
                                   sqlite3_column_double(st, 2),
                                   sqlite3_column_double(st, 3));
        if (dm <= radius_m && dm < bd[g]) {
            bd[g] = dm;
            snprintf(best[g], sizeof(best[g]), "%s", (const char *)nm);
        }
    }
}

int search_reverse(SearchDb *d, double lat, double lon, double radius_m,
                   char *out, size_t cap)
{
    if (!d || !d->db || !out || cap == 0) return -1;
    out[0] = '\0';
    if (radius_m <= 0.0) radius_m = 3000.0;

    /* 粗 bbox：1° 纬 ≈ 111320 m；经距按 cos(lat) 放大（极区钳到 0.01）。 */
    double dlat = radius_m / 111320.0;
    double cs = cos(lat * 3.14159265358979323846 / 180.0);
    if (cs < 0.01) cs = 0.01;
    double dlon = radius_m / (111320.0 * cs);

    char best[4][96] = { {0}, {0}, {0}, {0} };
    double bd[4] = { radius_m + 1, radius_m + 1, radius_m + 1, radius_m + 1 };
    sqlite3_stmt *st = NULL;
    int sidecar_used = 0;

    if (d->idx_db && d->idx_enabled) {
        int z = d->idx_tile_z ? d->idx_tile_z : TILE_Z_SIDECAR;
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        idx_ll_to_tile(lat + dlat, lon - dlon, z, &x0, &y0);
        idx_ll_to_tile(lat - dlat, lon + dlon, z, &x1, &y1);
        if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
        if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
        static const char *sql =
            "SELECT CASE WHEN f.kind=14 AND ac.core<>'' THEN ac.core ELSE f.name END,"
            "f.kind,f.lat,f.lon "
            "FROM tile_feature tf JOIN feature f ON f.id=tf.feature_id "
            "LEFT JOIN address_core ac ON ac.feature_id=f.id "
            "WHERE tf.tile_z=?1 AND tf.tile_x BETWEEN ?2 AND ?3 "
            "AND tf.tile_y BETWEEN ?4 AND ?5 "
            "AND f.lat BETWEEN ?6 AND ?7 AND f.lon BETWEEN ?8 AND ?9 "
            "AND f.kind IN (1,2,3,4,6,7,9,13,14) GROUP BY f.id";
        if (sqlite3_prepare_v2(d->idx_db, sql, -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, z);
            sqlite3_bind_int(st, 2, x0);
            sqlite3_bind_int(st, 3, x1);
            sqlite3_bind_int(st, 4, y0);
            sqlite3_bind_int(st, 5, y1);
            sqlite3_bind_double(st, 6, lat - dlat);
            sqlite3_bind_double(st, 7, lat + dlat);
            sqlite3_bind_double(st, 8, lon - dlon);
            sqlite3_bind_double(st, 9, lon + dlon);
            sidecar_used = 1;
        } else if (st) {
            sqlite3_finalize(st);
            st = NULL;
        }
    }

    if (!sidecar_used) {
        static const char *sql =
            "SELECT name,kind,lat,lon FROM place "
            "WHERE lat BETWEEN ?1 AND ?2 AND lon BETWEEN ?3 AND ?4 "
            "AND kind IN (1,2,3,4,6,7,9,13,14)";
        if (sqlite3_prepare_v2(d->db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
        sqlite3_bind_double(st, 1, lat - dlat);
        sqlite3_bind_double(st, 2, lat + dlat);
        sqlite3_bind_double(st, 3, lon - dlon);
        sqlite3_bind_double(st, 4, lon + dlon);
    }

    reverse_collect(st, lat, lon, radius_m, best, bd);
    sqlite3_finalize(st);

    const char *parts[4] = { best[0], best[1], best[2], best[3] };
    addr_join(parts, 4, out, cap);
    return *out ? 0 : 1;
}
