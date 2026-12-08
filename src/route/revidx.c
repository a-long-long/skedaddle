#include "route/revidx.h"
#include "utils/mem.h"
#include "utils/plat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* rev.bin 头（64 字节，之后紧跟 start[n+1] 与 list[list_count]，全是 u32 小端） */
#define REV_MAGIC   "NMREV01"
/* list 每条 4 字节，只存 from 节点；边下标靠运行时扫 from 的出边找 EF_TO==nd。
   ★ 只有 v1：v2（8 字节/条，直接存 edge_idx）试过并被实测否决（PLAN.md §44）。 */
#define REV_VERSION 1u
#define REV_HDR     64u

typedef struct {
    char     magic[8];
    uint32_t version;
    uint32_t hdr_bytes;
    uint64_t node_count;
    uint64_t edge_count;
    uint64_t list_count;
    uint64_t file_size;
    uint64_t body_sum;      /* FNV-1a 64 of start+list */
    uint64_t reserved[1];
} RevHdr;

static uint64_t rev_now_ms(void)
{
    return sk_now_ms();               /* 平台层：clock_gettime / QPC */
}

/* FNV-1a 64：正文（start + list）的校验和。
   ★ **默认不跑**，只在 SKEDADDLE_REV_STRICT=1 时跑。实测（hebei 97 MB）：
     加了它一次算路从 17 ms 涨到 571 ms——比现场重建（365 ms）还慢，
     把这一刀的收益全吃掉。所以默认只做 O(1) 的结构校验（magic / 规模 /
     start[n] 尾哨兵 / 文件大小），正文完整性交给 skedaddle_revbuild_cli --verify
     （每次验收都跑，见 regress.sh）与"删掉让它重建"。
     ★ 注意这确实留了个口子：正文单字节损坏（实测改坏 hebei 的 offset=100）
     结构校验挡不住，可能给出错误路径。取舍记录在 PLAN.md §35。 */
#define FNV_SEED 0xcbf29ce484222325ull
static uint64_t rev_fnv1a_of(const uint8_t *p, size_t n, uint64_t h)
{
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}
/* ★ start 和 list 是两次独立 malloc，不连续。要算"两段拼起来"的校验和，
   必须用 FNV 的可续算性一段一段喂——直接 (uint8_t*)start 读 n+1+lc 个
   u32 会越界（实测写 shanxi 时崩在这儿）。文件里两者是连续的，所以读盘
   那边一次算完即可，两边结果一致（FNV 是流式的）。 */
static uint64_t rev_fnv1a(const uint8_t *p, size_t n)
{
    return rev_fnv1a_of(p, n, FNV_SEED);
}

/* 严格模式开关：SKEDADDLE_REV_STRICT=1 时加载 rev.bin 要验正文校验和。
   只在 rev_load 开头查一次（不是热路径），不要写成每条边调一次——
   getenv 在这台机器上实测 135 ns（PLAN.md §34.2）。 */
static int rev_strict(void)
{
    static int v = -1;
    if (v < 0) v = getenv("SKEDADDLE_REV_STRICT") != NULL;
    return v;
}

/* ------------------------------ 内存构建 ------------------------------ */

int rev_build_mem(const NMBinFile *nodes, const NMBinFile *edges,
                  const char *prov_name, RevIdx *rv)
{
    memset(rv, 0, sizeof(*rv));
    uint64_t n  = nodes->hdr.rec_count;
    uint64_t ne = edges->hdr.rec_count;
    if (n == 0 || ne == 0) return -1;
    if (ne > 0xFFFFFFFFu) return -1;     /* 反向索引用 u32 偏移，超了就不建 */

    uint64_t t0 = rev_now_ms();
    uint32_t *start = calloc((size_t)n + 1, sizeof(uint32_t));
    uint32_t *cur   = malloc(((size_t)n + 1) * sizeof(uint32_t));
    uint32_t *list  = malloc((size_t)ne * sizeof(uint32_t));
    if (!start || !cur || !list) {
        free(start); free(cur); free(list);
        fprintf(stderr, "路由: 反向索引分配失败\n");
        return -1;
    }
    const uint8_t *nds = nodes->data;
    const uint8_t *eds = edges->data;

    /* 计数：按 from 节点遍历（CSR 天然按 from 分组） */
    for (uint64_t i = 0; i < n; i++) {
        const uint8_t *nr = nds + i * SK_NODE_BYTES;
        uint32_t eb = sk_get_u32(nr + NF_EDGE_BEGIN);
        uint32_t ec = sk_get_u16(nr + NF_EDGE_COUNT);
        for (uint32_t k = 0; k < ec; k++) {
            uint64_t ei = (uint64_t)eb + k;
            if (ei >= ne) break;
            uint32_t to = sk_get_u32(eds + ei * SK_EDGE_BYTES + EF_TO);
            if ((uint64_t)to >= n) continue;      /* 脏数据，忽略 */
            start[to + 1]++;
        }
    }
    /* 前缀和：start[i] = 指向节点 i 的入边区间起点，start[i+1] = 区间终点。
       ★ 不能写成 for (i=0; i<=n; i++) { c=start[i]; start[i]=acc; acc+=c; }——
         那样 start[n] 会漏掉 cnt[n-1]（最后一个节点的入边区间被截成空）。 */
    uint64_t acc = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint32_t c = start[i + 1];
        start[i] = (uint32_t)acc;
        acc += c;
    }
    start[n] = (uint32_t)acc;
    memcpy(cur, start, ((size_t)n + 1) * sizeof(uint32_t));
    for (uint64_t i = 0; i < n; i++) {
        const uint8_t *nr = nds + i * SK_NODE_BYTES;
        uint32_t eb = sk_get_u32(nr + NF_EDGE_BEGIN);
        uint32_t ec = sk_get_u16(nr + NF_EDGE_COUNT);
        for (uint32_t k = 0; k < ec; k++) {
            uint64_t ei = (uint64_t)eb + k;
            if (ei >= ne) break;
            uint32_t to = sk_get_u32(eds + ei * SK_EDGE_BYTES + EF_TO);
            if ((uint64_t)to >= n) continue;
            list[cur[to]++] = (uint32_t)i;
        }
    }
    free(cur);
    rv->built = 1;
    rv->start = start;
    rv->list  = list;
    rv->list_count = start[n];
    fprintf(stderr, "路由: 为 %s 建反向索引（%llu 边 / %llu 节点，%llu ms）\n",
            prov_name ? prov_name : nodes->hdr.source,
            (unsigned long long)ne, (unsigned long long)n,
            (unsigned long long)(rev_now_ms() - t0));
    return 0;
}

/* ------------------------------- 落盘 ------------------------------- */

static int rev_path(const char *dir, char *out, size_t cap)
{
    int k = snprintf(out, cap, "%s/rev.bin", dir);
    return (k > 0 && (size_t)k < cap) ? 0 : -1;
}

int rev_write(const char *dir, const NMBinFile *nodes, const NMBinFile *edges)
{
    RevIdx rv;
    if (rev_build_mem(nodes, edges, NULL, &rv) != 0) return -1;

    uint64_t n = nodes->hdr.rec_count;
    uint64_t lc = rv.list_count;
    size_t body  = ((size_t)n + 1) * 4u + (size_t)lc * 4u;
    size_t total = REV_HDR + body;

    char path[4096], tmp[4096];
    if (rev_path(dir, path, sizeof(path)) != 0) { rev_free(&rv); return -1; }
    int k = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (k <= 0 || (size_t)k >= sizeof(tmp)) { rev_free(&rv); return -1; }

    FILE *f = fopen(tmp, "wb");
    if (!f) { rev_free(&rv); return -1; }

    RevHdr h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, REV_MAGIC, 8);
    h.version    = REV_VERSION;
    h.hdr_bytes  = REV_HDR;
    h.node_count = n;
    h.edge_count = edges->hdr.rec_count;
    h.list_count = lc;
    h.file_size  = (uint64_t)total;
    /* ★ 两段拼起来的校验和（start 与 list 是两次独立 malloc，不连续）：
       FNV 是流式的，一段一段喂结果与"文件里连续的一段"一致。 */
    uint64_t hs = rev_fnv1a((const uint8_t *)rv.start, ((size_t)n + 1) * 4u);
    hs = rev_fnv1a_of((const uint8_t *)rv.list, (size_t)lc * 4u, hs);
    h.body_sum   = hs;

    int ok = 1;
    if (fwrite(&h, 1, sizeof(h), f) != sizeof(h)) ok = 0;
    if (ok && fwrite(rv.start, 4, (size_t)n + 1, f) != (size_t)n + 1) ok = 0;
    if (ok && fwrite(rv.list, 4, (size_t)lc, f) != (size_t)lc) ok = 0;
    /* ★ 只 fclose 一次。写成 "if (fclose(f)) { ok=0; f=NULL; } if (f) fclose(f);"
       会在关闭成功时再关一次（FILE 结构被二次释放，报 double free）。
       关闭失败同样算写坏——数据可能还留在 stdio 缓冲里没落盘。 */
    if (fclose(f) != 0) ok = 0;

    if (!ok) { sk_unlink(tmp); rev_free(&rv); return -1; }
    /* 原子替换：中途失败不会留下半截 rev.bin（半截会被 rev_load 的规模校验挡住，
       但能不留垃圾就别留） */
    if (sk_rename(tmp, path) != 0) { sk_unlink(tmp); rev_free(&rv); return -1; }
    rev_free(&rv);
    return 0;
}

/* -------------------------------- 读盘 -------------------------------- */

/* SKEDADDLE_REV_MEM=1：不用 rev.bin，强制走内存构建。用来重现"没有 rev.bin"
   时的降级路径（也用于回归里的对照组）。 */
static int rev_force_mem(void)
{
    static int v = -1;
    if (v < 0) v = getenv("SKEDADDLE_REV_MEM") != NULL;
    return v;
}

int rev_load(const char *dir, const NMBinFile *nodes, const NMBinFile *edges,
             RevIdx *rv)
{
    memset(rv, 0, sizeof(*rv));
    if (rev_force_mem()) return -1;
    char path[4096];
    if (rev_path(dir, path, sizeof(path)) != 0) return -1;

    if (!rv || !dir || !nodes || !edges) return -1;
    size_t flen = 0;
    uint8_t *base = sk_mmap_file(path, &flen);   /* 平台层：mmap / 文件映射 */
    if (!base) return -1;

    uint64_t n  = nodes->hdr.rec_count;
    uint64_t ne = edges->hdr.rec_count;
    if (n > (uint64_t)(SIZE_MAX / 4u) - 1u) { sk_munmap(base, flen); return -1; }
    size_t start_bytes = ((size_t)n + 1) * 4u;
    if (start_bytes > SIZE_MAX - REV_HDR) { sk_munmap(base, flen); return -1; }
    size_t need_min = REV_HDR + start_bytes;
    if (flen < need_min) { sk_munmap(base, flen); return -1; }

    RevHdr h;
    memcpy(&h, base, sizeof(h));
    if (memcmp(h.magic, REV_MAGIC, 8) != 0 ||
        h.version != REV_VERSION ||
        h.hdr_bytes != REV_HDR ||
        h.node_count != n || h.edge_count != ne ||
        h.file_size != (uint64_t)flen) {
        sk_munmap(base, flen);
        return -1;
    }
    /* list_count 也来自文件：先按剩余文件空间反推上限，避免 body 乘法溢出。 */
    if (h.list_count > (uint64_t)((SIZE_MAX - REV_HDR - start_bytes) / 4u)) {
        sk_munmap(base, flen);
        return -1;
    }
    size_t body = start_bytes + (size_t)h.list_count * 4u;
    if (REV_HDR + body != flen) {
        sk_munmap(base, flen);
        return -1;
    }
    uint32_t *start = (uint32_t *)(void *)(base + REV_HDR);
    /* 尾哨兵 + 全表单调性：只验尾哨兵时，正文某个 start 被改大仍会让
     * expand_dir 读 rv->list[start[nd]..start[nd+1]) 越界。O(n) 校验很便宜。 */
    if ((uint64_t)start[n] != h.list_count) {
        sk_munmap(base, flen);
        return -1;
    }
    uint64_t prev = 0;
    for (uint64_t i = 0; i <= n; i++) {
        uint64_t cur = start[i];
        if (cur < prev || cur > h.list_count) {
            sk_munmap(base, flen);
            return -1;
        }
        prev = cur;
    }
    /* 正文校验和：默认不跑（太贵，见 rev_fnv1a 的注释），只在严格模式下跑 */
    if (rev_strict() && rev_fnv1a(base + REV_HDR, body) != h.body_sum) {
        sk_munmap(base, flen);
        return -1;
    }

    rv->built = 1;
    rv->mapped = 1;
    rv->start = start;
    rv->list_count = h.list_count;
    rv->list = start + (n + 1);
    rv->map_base = base;
    rv->map_len  = flen;
    return 0;
}

/* 2e：从内存 buffer 解析 rev.bin（.nm 模式用）。
 * buf 是完整 rev.bin 文件（64B 头 + start[n+1] + list[list_count]）。
 * 跟 rev_load 的区别：buffer 是 malloc 的，rev_free 时用 free 而不是 munmap。 */
int rev_load_mem(uint8_t *buf, size_t buf_len,
                 const NMBinFile *nodes, const NMBinFile *edges,
                 RevIdx *rv)
{
    memset(rv, 0, sizeof(*rv));
    if (!buf || !nodes || !edges) return -1;

    uint64_t n  = nodes->hdr.rec_count;
    uint64_t ne = edges->hdr.rec_count;
    if (n > (uint64_t)(SIZE_MAX / 4u) - 1u) return -1;
    size_t start_bytes = ((size_t)n + 1) * 4u;
    if (start_bytes > SIZE_MAX - REV_HDR) return -1;
    size_t need_min = REV_HDR + start_bytes;
    if (buf_len < need_min) return -1;

    RevHdr h;
    memcpy(&h, buf, sizeof(h));
    if (memcmp(h.magic, REV_MAGIC, 8) != 0 ||
        h.version != REV_VERSION ||
        h.hdr_bytes != REV_HDR ||
        h.node_count != n || h.edge_count != ne ||
        h.file_size != (uint64_t)buf_len) return -1;

    if (h.list_count > (uint64_t)((SIZE_MAX - REV_HDR - start_bytes) / 4u)) return -1;
    size_t body = start_bytes + (size_t)h.list_count * 4u;
    if (REV_HDR + body != buf_len) return -1;

    uint32_t *start = (uint32_t *)(void *)(buf + REV_HDR);
    if ((uint64_t)start[n] != h.list_count) return -1;
    uint64_t prev = 0;
    for (uint64_t i = 0; i <= n; i++) {
        uint64_t cur = start[i];
        if (cur < prev || cur > h.list_count) return -1;
        prev = cur;
    }

    rv->built = 1;
    rv->mapped = 0;
    rv->nm_owned = 1;     /* 释放时用 free 而不是 munmap */
    rv->start = start;
    rv->list_count = h.list_count;
    rv->list = start + (n + 1);
    rv->map_base = buf;
    rv->map_len  = buf_len;
    return 0;
}

int rev_load_mapped(uint8_t *buf, size_t buf_len,
                    void *map_base, size_t map_len,
                    const NMBinFile *nodes, const NMBinFile *edges,
                    RevIdx *rv)
{
    /* 反向 A* 会随机跳读整张 list；文件映射冷启动时每次展开都是一次缺页。
     * 只做异步预读，不改变「页可被内核回收」的 mmap 语义。 */
    sk_mmap_willneed(map_base, map_len);
    if (rev_load_mem(buf, buf_len, nodes, edges, rv) != 0) return -1;
    /* rev_load_mem 已把 start/list 指到 buf；这里只改释放方式：
     * 不再 free(buf)，而是 munmap 原始映射。 */
    rv->nm_owned = 0;
    rv->mapped = 1;
    rv->map_base = (uint8_t *)map_base;
    rv->map_len = map_len;
    return 0;
}

void rev_free(RevIdx *rv)
{
    if (!rv) return;
    if (rv->nm_owned) {
        /* 2e：start/list 都指向同一个 malloc buffer（map_base） */
        free(rv->map_base);
    } else if (rv->mapped) {
        if (rv->map_base) sk_munmap(rv->map_base, rv->map_len);
    } else {
        free(rv->start);
        free(rv->list);
    }
    memset(rv, 0, sizeof(*rv));
}

int rev_equal(const RevIdx *a, const RevIdx *b, uint64_t n)
{
    if (!a->built || !b->built) return 0;
    if (a->list_count != b->list_count) return 0;
    if (memcmp(a->start, b->start, ((size_t)n + 1) * sizeof(uint32_t)) != 0) return 0;
    if (a->list_count &&
        memcmp(a->list, b->list, (size_t)a->list_count * sizeof(uint32_t)) != 0)
        return 0;
    return 1;
}
