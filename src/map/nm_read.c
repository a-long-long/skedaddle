/* nm_read.c — 读取 .nm 单文件格式（见 nm_read.h）
 *
 * 2026-12-07 对照 OBF 排缺陷（PROGRESS §二十三）后 v3：
 *   - header CRC 校验；目录表按名定位各段（不再顺序猜）；TOC 12B 显式
 *     记录压缩大小/原文标记——打开 disp 段 O(文件数) 建 TOC，不再全段扫描
 *     zstd 帧头；损坏数据不再被"解压失败当原文复制"静默吞掉。
 *   - v2 兼容路径已删除（旧产物请用 nm_pack 重转）：它没有 CRC、TOC 不带
 *     压缩大小，读取端只能猜帧边界——坏文件被静默当原文复制，正是排缺陷
 *     时揪出的静默损坏根源。留着就是长期维护面。
 * 2026-12-07 加第 4 段 address（内嵌地名库子集）。
 */
#include "nm_read.h"
#include "nm_crc32.h"
#include "../utils/mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

/* magic 按小端落盘，必须与文档一致地读成 "NMAP"（此前常量写成 0x4E4D4150，
 * 盘上实际是 "PAMN"，xxd 一眼对不上；v3 未发布、无旧产物，直接纠正）。 */
#define NM_MAGIC   0x50414D4Eu   /* "NMAP" */
#define NM_HEADER_SIZE   128u
#define NM_SECTION_HDR   32u
#define NM_TOC_ENT_V3    12u
#define NM_RAW_FLAG      0xFFFFFFFFu

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static int32_t rd_i32(const uint8_t *p) { return (int32_t)rd_u32(p); }

/* 安全拷贝文件名：NUL 终止有保证（v2 的 strncpy 在 63 字节名上会截断不终止） */
static void safe_name(char *dst, const char *src, size_t maxscan)
{
    size_t n = strnlen(src, maxscan);
    if (n > 63) n = 63;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* ---- v3：目录表按名定位 ---- */
typedef struct {
    char     name[25];
    uint32_t offset, size;
} NmDirEnt;

static int dir_find(const uint8_t *base, size_t flen, uint32_t nsec,
                    const char *want, NmDirEnt *out)
{
    for (uint32_t i = 0; i < nsec; i++) {
        size_t ent_off = NM_HEADER_SIZE + (size_t)i * NM_SECTION_HDR;
        if (ent_off + NM_SECTION_HDR > flen) return -1;
        const uint8_t *e = base + ent_off;
        char nm[25];
        memcpy(nm, e, 24); nm[24] = 0;
        if (strcmp(nm, want) == 0) {
            memcpy(out->name, nm, 25);
            out->offset = rd_u32(e + 24);
            out->size   = rd_u32(e + 28);
            return 0;
        }
    }
    return -1;
}

/* 解析 section 的 TOC 与 data_start（v3 TOC 12B；sec 限界 [sec, sec+sec_sz)）。
 * 返回 0 成功；*data_start 相对 sec 的偏移。失败 -1。 */
static int v3_parse_toc(const uint8_t *sec, uint32_t sec_sz, uint32_t nfiles,
                        uint32_t *data_start)
{
    const uint32_t pool_start = 4 + nfiles * NM_TOC_ENT_V3;
    if (pool_start > sec_sz) return -1;
    uint32_t max_end = 0;
    for (uint32_t i = 0; i < nfiles; i++) {
        uint32_t path_off = rd_u32(sec + 4 + i * NM_TOC_ENT_V3);
        if (pool_start + path_off >= sec_sz) return -1;
        const char *nm = (const char *)(sec + pool_start + path_off);
        size_t nl = strnlen(nm, sec_sz - pool_start - path_off);
        uint32_t end = path_off + (uint32_t)nl + 1;
        if (end > max_end) max_end = end;
    }
    uint32_t ds = pool_start + max_end;
    while (ds & 3) ds++;
    if (ds > sec_sz) return -1;
    *data_start = ds;
    return 0;
}

/* v3：把一个段的所有文件解压成 NmFile 数组（routing / contour 共用）。
 * 显式使用 TOC 的 raw_sz / zstd_sz，不再猜帧边界；损坏即报错，不再静默。
 * tmp_dir 非 NULL 且 raw_sz > threshold 时：大文件直接流式解压到临时文件 + mmap，
 * 避免 malloc 全量解压 buffer（beijing nodes 121MB → 0MB malloc）。 */
static int v3_load_mem_section(const uint8_t *base, size_t flen,
                               const NmDirEnt *de,
                               NmFile **out_arr, int *out_n,
                               const char *tmp_dir, uint32_t mmap_threshold,
                               char *err, size_t err_sz)
{
    if ((size_t)de->offset + de->size > flen) {
        if (err) snprintf(err, err_sz, "nm: %s 段越界 (off=%u size=%u flen=%zu)",
                          de->name, de->offset, de->size, flen);
        return -1;
    }
    const uint8_t *sec = base + de->offset;
    uint32_t nfiles = rd_u32(sec);
    if (nfiles > 100000) {
        if (err) snprintf(err, err_sz, "nm: %s nfiles=%u 异常", de->name, nfiles);
        return -1;
    }
    uint32_t data_start = 0;
    if (v3_parse_toc(sec, de->size, nfiles, &data_start) != 0) {
        if (err) snprintf(err, err_sz, "nm: %s TOC/名字池越界", de->name);
        return -1;
    }

    *out_arr = NULL; *out_n = 0;
    if (nfiles == 0) return 0;
    NmFile *arr = calloc(nfiles, sizeof(NmFile));
    if (!arr) return -1;
    *out_arr = arr; *out_n = (int)nfiles;

    const uint8_t *dp = sec + data_start;
    const uint8_t *dend = sec + de->size;
    for (uint32_t i = 0; i < nfiles; i++) {
        const uint8_t *toc = sec + 4 + i * NM_TOC_ENT_V3;
        uint32_t path_off = rd_u32(toc);
        uint32_t raw_sz   = rd_u32(toc + 4);
        uint32_t zstd_sz  = rd_u32(toc + 8);
        safe_name(arr[i].name,
                  (const char *)(sec + 4 + nfiles * NM_TOC_ENT_V3 + path_off),
                  de->size - 4 - nfiles * NM_TOC_ENT_V3 - path_off);

        if (zstd_sz == 0) continue;   /* 空文件 */
        /* ★ 先解释 RAW_FLAG 再做边界检查：RAW_FLAG 本身是标记不是大小，
         *   拿它比 available 必然"越界"。实际存储字节数 = 原文? raw_sz : zstd_sz */
        const uint32_t stored = (zstd_sz == NM_RAW_FLAG) ? raw_sz : zstd_sz;
        if ((size_t)(dend - dp) < stored) {
            if (err) snprintf(err, err_sz, "nm: %s/%s 数据越界", de->name, arr[i].name);
            return -1;
        }
        if (zstd_sz == NM_RAW_FLAG) {
            uint8_t *buf = malloc(raw_sz ? raw_sz : 1);
            if (!buf) return -1;
            memcpy(buf, dp, raw_sz);
            arr[i].data = buf;
            arr[i].size = raw_sz;
        } else {
            if (raw_sz == 0) {
                if (err) snprintf(err, err_sz, "nm: %s/%s zstd 帧但 raw_sz=0",
                                  de->name, arr[i].name);
                return -1;
            }
            /* ★ 大文件流式解压：ZSTD_DStream 边解压边写临时文件 + mmap，
             *   峰值只占一块 64KB buffer，不是 raw_sz 全量 */
            if (tmp_dir && raw_sz > mmap_threshold) {
                char tmppath[4096];
                snprintf(tmppath, sizeof(tmppath), "%s/nm_%s.payload",
                         tmp_dir, arr[i].name);
                FILE *tf = fopen(tmppath, "wb");
                if (tf) {
                    ZSTD_DStream *zds = ZSTD_createDStream();
                    ZSTD_initDStream(zds);
                    ZSTD_inBuffer  in  = { dp, zstd_sz, 0 };
                    uint8_t chunk[64 * 1024];
                    size_t total_out = 0;
                    int ok = 1;
                    while (in.pos < in.size) {
                        ZSTD_outBuffer outb = { chunk, sizeof(chunk), 0 };
                        size_t r = ZSTD_decompressStream(zds, &outb, &in);
                        if (ZSTD_isError(r)) { ok = 0; break; }
                        if (outb.pos > 0) {
                            fwrite(chunk, 1, outb.pos, tf);
                            total_out += outb.pos;
                        }
                        if (r == 0) break;   /* 帧结束 */
                    }
                    ZSTD_freeDStream(zds);
                    fclose(tf);
                    if (ok && total_out == raw_sz) {
                        size_t mlen = 0;
                        void *p = sk_mmap_file(tmppath, &mlen);
                        if (p && mlen == raw_sz) {
                            arr[i].data       = (uint8_t *)p;
                            arr[i].size       = raw_sz;
                            arr[i].mapped     = 1;
                            arr[i].mmap_base  = p;
                            arr[i].mapped_len = mlen;
                            dp += stored;
                            continue;
                        }
                        if (p) sk_munmap(p, mlen);
                    }
                    remove(tmppath);
                }
            }
            /* 老路径：malloc 全量解压（小文件 / mmap 失败兜底） */
            uint8_t *buf = malloc(raw_sz);
            if (!buf) return -1;
            size_t got = ZSTD_decompress(buf, raw_sz, dp, zstd_sz);
            if (ZSTD_isError(got) || got != raw_sz) {
                free(buf);
                if (err) snprintf(err, err_sz, "nm: %s/%s 解压失败（文件损坏？）",
                                  de->name, arr[i].name);
                return -1;
            }
            arr[i].data = buf;
            arr[i].size = raw_sz;
        }
        dp += stored;
    }
    return 0;
}

/* v3 主路径 */
static int nm_open_v3(uint8_t *base, size_t flen, NmMap *out,
                      const char *tmp_dir, uint32_t mmap_threshold,
                      char *err, size_t err_sz)
{
    /* header CRC（OBF 式打开即校验；损坏文件在门口报错） */
    uint8_t hdr[NM_HEADER_SIZE];
    memcpy(hdr, base, NM_HEADER_SIZE);
    const uint32_t crc_stored = rd_u32(hdr + 28);
    memset(hdr + 28, 0, 4);
    if (nm_crc32(hdr, NM_HEADER_SIZE) != crc_stored) {
        if (err) snprintf(err, err_sz, "nm: header CRC 不符（文件损坏或截断）");
        return -1;
    }

    uint32_t nsec = rd_u32(base + 8);
    NmDirEnt dr, dd, dc, da;
    if (dir_find(base, flen, nsec, "routing", &dr) != 0) {
        if (err) snprintf(err, err_sz, "nm: 目录表缺 routing 段");
        return -1;
    }
    int has_disp    = (dir_find(base, flen, nsec, "disp",    &dd) == 0);
    int has_contour = (dir_find(base, flen, nsec, "contour", &dc) == 0);
    int has_addr    = (dir_find(base, flen, nsec, "address", &da) == 0);

    if (v3_load_mem_section(base, flen, &dr, &out->routing, &out->n_routing,
                            tmp_dir, mmap_threshold, err, err_sz) != 0)
        return -1;
    if (has_contour &&
        v3_load_mem_section(base, flen, &dc, &out->contour, &out->n_contour,
                            tmp_dir, mmap_threshold, err, err_sz) != 0)
        return -1;
    /* address 段（可选）：与 routing 同为"打开即全解压"——一个省的子库
     * 就几 MB，预解压换"加载后零 mmap 读"，合并端直接拿内存 buffer。 */
    if (has_addr &&
        v3_load_mem_section(base, flen, &da, &out->address, &out->n_address,
                            tmp_dir, mmap_threshold, err, err_sz) != 0)
        return -1;

    /* disp 段：只建 TOC，不解压（O(文件数)，不再全段扫描帧头） */
    if (has_disp && dd.size >= 4) {
        if ((size_t)dd.offset + dd.size > flen) {
            if (err) snprintf(err, err_sz, "nm: disp 段越界");
            return -1;
        }
        const uint8_t *sec = base + dd.offset;
        uint32_t nfiles = rd_u32(sec);
        if (nfiles > 1000000) {
            if (err) snprintf(err, err_sz, "nm: disp nfiles=%u 异常", nfiles);
            return -1;
        }
        uint32_t data_start = 0;
        if (v3_parse_toc(sec, dd.size, nfiles, &data_start) != 0) {
            if (err) snprintf(err, err_sz, "nm: disp TOC/名字池越界");
            return -1;
        }
        if (nfiles > 0) {
            NmToc *toc = calloc(nfiles, sizeof(NmToc));
            if (!toc) return -1;
            out->disp_toc = toc;
            out->n_disp = (int)nfiles;
            const uint8_t *dp = sec + data_start;
            const uint8_t *dend = sec + dd.size;
            for (uint32_t i = 0; i < nfiles; i++) {
                const uint8_t *e = sec + 4 + i * NM_TOC_ENT_V3;
                uint32_t path_off = rd_u32(e);
                uint32_t raw_sz   = rd_u32(e + 4);
                uint32_t zstd_sz  = rd_u32(e + 8);
                safe_name(toc[i].name,
                          (const char *)(sec + 4 + nfiles * NM_TOC_ENT_V3 + path_off),
                          dd.size - 4 - nfiles * NM_TOC_ENT_V3 - path_off);
                toc[i].raw_size = raw_sz;
                toc[i].zstd_offset = (uint32_t)(dp - base);
                if (zstd_sz == 0) {
                    toc[i].zstd_size = 0;
                    continue;
                }
                /* ★ 先解释 RAW_FLAG 再做边界检查（同 v3_load_mem_section） */
                const uint32_t stored =
                    (zstd_sz == NM_RAW_FLAG) ? raw_sz : zstd_sz;
                if ((size_t)(dend - dp) < stored) {
                    if (err) snprintf(err, err_sz, "nm: disp/%s 数据越界", toc[i].name);
                    return -1;
                }
                if (zstd_sz == NM_RAW_FLAG) {
                    toc[i].flags = 1;
                    toc[i].zstd_size = raw_sz;
                    dp += raw_sz;
                } else {
                    toc[i].zstd_size = zstd_sz;
                    dp += zstd_sz;
                }
            }
        }
    }
    return 0;
}

int nm_open(const char *path, NmMap *out, char *err, size_t err_sz)
{
    memset(out, 0, sizeof(*out));

    size_t flen = 0;
    uint8_t *base = (uint8_t *)sk_mmap_file(path, &flen);
    if (!base) {
        if (err) snprintf(err, err_sz, "nm: 无法 mmap %s", path);
        return -1;
    }
    out->mmap = base;
    out->mmap_sz = flen;

    if (flen < NM_HEADER_SIZE) {
        if (err) snprintf(err, err_sz, "nm: 文件太小 (%zu < %d)", flen, NM_HEADER_SIZE);
        nm_close(out); return -1;
    }
    uint32_t magic = rd_u32(base + 0);
    uint32_t ver   = rd_u32(base + 4);
    if (magic != NM_MAGIC) {
        if (err) snprintf(err, err_sz, "nm: magic 错 (0x%08X)", magic);
        nm_close(out); return -1;
    }
    if (ver != 3u) {
        /* v2 兼容路径已删：旧产物没有 CRC、TOC 不带压缩大小，只能猜帧边界。
         * 明确报错并给出出路，而不是静默兼容一份可能损坏的文件。 */
        if (err) snprintf(err, err_sz,
                          "nm: 版本 %u 不再支持（v2 兼容已删除，请用 "
                          "nm_pack --in=<省目录> --out=<省>.nm 重转）", ver);
        nm_close(out); return -1;
    }
    out->version = ver;
    out->bbox_w = rd_i32(base + 12);
    out->bbox_e = rd_i32(base + 16);
    out->bbox_s = rd_i32(base + 20);
    out->bbox_n = rd_i32(base + 24);

    /* 自动检测临时目录（大文件流式解压 mmap 用） */
    const char *tmpdir = getenv("SKEDADDLE_TMPDIR");
    if (!tmpdir) tmpdir = getenv("TEMP");
    if (!tmpdir) tmpdir = getenv("TMPDIR");
    if (!tmpdir) tmpdir = "/tmp";
    /* 默认阈值：1MB 以上走 mmap 路径 */
    uint32_t threshold = 1u * 1024 * 1024;

    int rc = nm_open_v3(base, flen, out, tmpdir, threshold, err, err_sz);
    if (rc != 0) nm_close(out);
    return rc;
}

const NmFile *nm_routing_find(const NmMap *m, const char *name)
{
    if (!m || !m->routing) return NULL;
    for (int i = 0; i < m->n_routing; i++)
        if (strcmp(m->routing[i].name, name) == 0)
            return &m->routing[i];
    return NULL;
}

const NmFile *nm_contour_find(const NmMap *m, const char *name)
{
    if (!m || !m->contour) return NULL;
    for (int i = 0; i < m->n_contour; i++)
        if (strcmp(m->contour[i].name, name) == 0)
            return &m->contour[i];
    return NULL;
}

const NmFile *nm_address_find(const NmMap *m, const char *name)
{
    if (!m || !m->address) return NULL;
    for (int i = 0; i < m->n_address; i++)
        if (strcmp(m->address[i].name, name) == 0)
            return &m->address[i];
    return NULL;
}

int nm_disp_decompress(const NmMap *m, const char *name,
                        uint8_t **out_data, uint32_t *out_size)
{
    if (!m || !m->disp_toc || !out_data || !out_size) return -1;
    for (int i = 0; i < m->n_disp; i++) {
        if (strcmp(m->disp_toc[i].name, name) != 0) continue;
        NmToc *t = &m->disp_toc[i];
        uint8_t *base = (uint8_t *)m->mmap;
        if ((size_t)t->zstd_offset > m->mmap_sz ||
            (size_t)t->zstd_offset + t->zstd_size > m->mmap_sz) return -1;
        uint8_t *src = base + t->zstd_offset;

        /* TOC 显式标记原文存储（不再用"压缩后恰好等于原大小"启发式） */
        if (t->flags & 1u) {
            uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
            if (!buf) return -1;
            memcpy(buf, src, t->raw_size);
            *out_data = buf;
            *out_size = t->raw_size;
            return 0;
        }
        /* zstd：帧大小来自 TOC，不再 findFrame */
        uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
        if (!buf) return -1;
        size_t decomp_sz = ZSTD_decompress(buf, t->raw_size, src, t->zstd_size);
        if (ZSTD_isError(decomp_sz) || decomp_sz != t->raw_size) {
            free(buf);
            return -1;
        }
        *out_data = buf;
        *out_size = (uint32_t)decomp_sz;
        return 0;
    }
    return -1;
}

void nm_close(NmMap *m)
{
    if (!m) return;
    /* 辅助：释放一组 NmFile（区分 malloc / mmap） */
    #define NM_FREE_FILES(arr, n) do {                          \
        if (arr) {                                              \
            for (int i = 0; i < (n); i++) {                     \
                if (arr[i].mapped && arr[i].mmap_base)          \
                    sk_munmap(arr[i].mmap_base, arr[i].mapped_len); \
                else if (arr[i].data)                           \
                    free(arr[i].data);                          \
            }                                                   \
            free(arr);                                          \
        }                                                       \
    } while (0)

    NM_FREE_FILES(m->routing, m->n_routing);
    m->routing = NULL;
    NM_FREE_FILES(m->contour, m->n_contour);
    m->contour = NULL;
    NM_FREE_FILES(m->address, m->n_address);
    m->address = NULL;
    #undef NM_FREE_FILES

    free(m->disp_toc);
    m->disp_toc = NULL;
    if (m->mmap) {
        /* 平台层 sk_munmap：POSIX munmap / Windows UnmapViewOfFile+CloseHandle。
         * v3 修复：此前 Windows 分支直接不释放，反复开图会泄映射句柄。 */
        sk_munmap(m->mmap, m->mmap_sz);
        m->mmap = NULL;
    }
}

/* 2a：把 NmFile 内存块包装成 NMBinFile（mapped=0, malloc 模式）
 *
 * ★ 关键：解压后的 buffer 是完整的 NMBin 文件（含 128B header + 字段表）。
 *   必须解析 header 算出 min_meta = 128 + 24*n_fields，data = buf + min_meta，
 *   而不是把整个 buffer 当 data（否则首字段读到的是 header 字节，全错）。
 *
 * 所有权转移：buf 指针给 NMBinFile（后续 nmbin_close 会 free）。
 * 但 data 指向 buf 内部偏移，nmbin_close free(buf) 即可（不能 free data）。
 * mapped=0 模式下 nmbin_close 调 free(f->data)——所以让 f->data = buf（基址），
 * f->data_len = payload_bytes；实际 data 区偏移通过 hdr.rec_size 等已声明。
 *
 * 等等——重读 nmbin_close：if (!mapped && data) free(data)。所以 data 必须是
 * malloc 基址。我们额外用 payload_off 字段？没有这个字段。
 *
 * 解决：malloc 一块新的 payload 区（copy 记录区），原 buf free 掉。
 * 简单但安全。 */
int nm_wrap_to_nmbin(NmFile *nf, uint32_t kind, uint32_t rec_size,
                     NMBinFile *out)
{
    return nm_wrap_to_nmbin_mmap(nf, kind, rec_size, NULL, out);
}

/* 4：routing 段按需加载——解压后的 payload 写临时文件再 mmap。
 * tmp_dir 非 NULL 时：payload 写 <tmp_dir>/nm_<name>.payload 并 mmap，
 * OS 自动换页 = 按需加载，路由引擎代码零改动（mapped=1 路径）。
 * tmp_dir 为 NULL 时：退回 malloc copy（老行为）。
 *
 * ★ 如果 nf 本身已经是 mmap（nm_open 大文件流式解压路径），
 *   直接传递 mmap 基址，不再重复 copy。 */
int nm_wrap_to_nmbin_mmap(NmFile *nf, uint32_t kind, uint32_t rec_size,
                           const char *tmp_dir, NMBinFile *out)
{
    if (!nf || !nf->data || !out) return -1;
    memset(out, 0, sizeof(*out));

    /* 解析 NMBin header（解压 buffer 开头） */
    const uint8_t *buf = (const uint8_t *)nf->data;
    size_t buf_len = nf->size;

    /* 校验 magic："NAVMBIN\x01" 8 字节 */
    if (buf_len < 128 || memcmp(buf, "NAVMBIN\x01", 8) != 0) {
        /* 不是 NMBin 格式——直接当 raw data 用（兜底） */
        memcpy(out->hdr.magic, "NAVMBIN", 7);
        out->hdr.magic[7] = 1;
        out->hdr.version    = 1;
        out->hdr.kind       = kind;
        out->hdr.rec_size   = rec_size;
        out->hdr.rec_count  = (uint64_t)buf_len / rec_size;
        out->hdr.payload_bytes = buf_len;
        out->data      = (uint8_t *)buf;   /* 去掉 const */
        out->data_len  = buf_len;
        out->mapped    = nf->mapped;
        if (nf->mapped) {
            out->mmap_base  = nf->mmap_base;
            out->mapped_len = nf->mapped_len;
            nf->data = NULL;   /* 所有权转移 */
        }
        return 0;
    }

    /* 直接解析 NMBinHeader 字段（跟 binfmt.c bytes_to_hdr 同布局） */
    NMBinHeader h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, buf, 8);
    h.version       = rd_u32(buf + 8);
    h.kind          = rd_u32(buf + 12);
    h.rec_size      = rd_u32(buf + 16);
    h.rec_count     = (uint64_t)rd_u32(buf + 20) | ((uint64_t)rd_u32(buf + 24) << 32);
    h.n_fields      = rd_u32(buf + 28);
    h.flags         = rd_u32(buf + 32);
    h.payload_bytes = (uint64_t)rd_u32(buf + 36) | ((uint64_t)rd_u32(buf + 40) << 32);

    /* min_meta = 128 + 24 * NMBIN_MAX_FIELDS(16) = 512（不是 n_fields！） */
    size_t min_meta = 128 + 24 * 16;
    if (buf_len < min_meta) return -1;
    size_t payload_len = buf_len - min_meta;

    /* ★ nf 已是 mmap（nm_open 流式解压路径）：直接传递 mmap，零 copy */
    if (nf->mapped) {
        out->hdr        = h;
        out->data       = (uint8_t *)buf + min_meta;
        out->data_len   = payload_len;
        out->mapped     = 1;
        out->mmap_base  = nf->mmap_base;
        out->mapped_len = nf->mapped_len;
        nf->data = NULL;   /* 所有权转移给 NMBinFile */
        return 0;
    }

    /* ★ 按需加载路径：malloc copy 的 nf——payload 写临时文件 + mmap */
    if (tmp_dir && payload_len > 0) {
        char tmppath[4096];
        snprintf(tmppath, sizeof(tmppath), "%s/nm_%s.payload",
                 tmp_dir, nf->name);
        FILE *tf = fopen(tmppath, "wb");
        if (tf) {
            fwrite(buf + min_meta, 1, payload_len, tf);
            fclose(tf);
            size_t mlen = 0;
            void *p = sk_mmap_file(tmppath, &mlen);
            if (p && mlen == payload_len) {
                out->hdr = h;
                out->data      = (uint8_t *)p;
                out->data_len  = mlen;
                out->mapped_len = mlen;
                out->mmap_base = p;
                out->mapped    = 1;
                free(nf->data);
                nf->data = NULL;
                nf->size = 0;
                return 0;
            }
            if (p) sk_munmap(p, mlen);
            remove(tmppath);
        }
    }

    /* malloc copy（老行为 / mmap 失败兜底） */
    uint8_t *payload = malloc(payload_len ? payload_len : 1);
    if (!payload) return -1;
    memcpy(payload, buf + min_meta, payload_len);

    out->hdr = h;
    out->data      = payload;
    out->data_len  = payload_len;
    out->mapped    = 0;
    out->mmap_base = NULL;

    free(nf->data);
    nf->data = NULL;
    nf->size = 0;
    return 0;
}

/* 2b：从 disp 段按需解压 tile 文件并 wrap NMBinFile。
 * 内部：解压 buffer（含完整 NAVMBIN header）→ 复用 nm_wrap_to_nmbin 的解析逻辑。 */
int nm_disp_load_nmbin(const NmMap *m, const char *name, NMBinFile *out)
{
    if (!m || !name || !out) return -1;
    uint8_t *buf = NULL; uint32_t sz = 0;
    if (nm_disp_decompress(m, name, &buf, &sz) != 0) return -1;

    /* 复用 nm_wrap_to_nmbin 的解析：临时包一个 NmFile */
    NmFile nf;
    nf.data = buf; nf.size = sz;
    int rc = nm_wrap_to_nmbin(&nf, 0, 0, out);
    if (rc != 0) {
        /* nm_wrap_to_nmbin 失败时没接管 buf，手动 free */
        free(buf);
        return -1;
    }
    /* nm_wrap_to_nmbin 成功已 free(buf) 并置 nf.data=NULL */
    return 0;
}
