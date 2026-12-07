/* nm_read.c — 读取 .nm 单文件格式（见 nm_read.h）
 *
 * 2026-12-07 对照 OBF 排缺陷（PROGRESS §二十三）后 v3：
 *   - v3：header CRC 校验；目录表按名定位三段（不再顺序猜）；TOC 12B 显式
 *     记录压缩大小/原文标记——打开 disp 段 O(文件数) 建 TOC，不再全段扫描
 *     zstd 帧头；损坏数据不再被"解压失败当原文复制"静默吞掉。
 *   - v2 旧产物：保留顺序解析兼容路径（nm_open_v2），启发式判断原文/帧。
 */
#include "nm_read.h"
#include "nm_crc32.h"
#include "../utils/mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* v2 兼容路径用的 findFrame/getFrameContentSize 在 zstd 1.3.x 属
 * static-linking-only API（1.4+ 才转正），必须先定义这个宏再包含头文件 */
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#define NM_MAGIC   0x4E4D4150u   /* "NMAP" */
#define NM_HEADER_SIZE   128u
#define NM_SECTION_HDR   32u
#define NM_TOC_ENT_V2    8u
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
 * 显式使用 TOC 的 raw_sz / zstd_sz，不再猜帧边界；损坏即报错，不再静默。 */
static int v3_load_mem_section(const uint8_t *base, size_t flen,
                               const NmDirEnt *de,
                               NmFile **out_arr, int *out_n,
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
    NmDirEnt dr, dd, dc;
    if (dir_find(base, flen, nsec, "routing", &dr) != 0) {
        if (err) snprintf(err, err_sz, "nm: 目录表缺 routing 段");
        return -1;
    }
    int has_disp    = (dir_find(base, flen, nsec, "disp",    &dd) == 0);
    int has_contour = (dir_find(base, flen, nsec, "contour", &dc) == 0);

    if (v3_load_mem_section(base, flen, &dr, &out->routing, &out->n_routing,
                            err, err_sz) != 0)
        return -1;
    if (has_contour &&
        v3_load_mem_section(base, flen, &dc, &out->contour, &out->n_contour,
                            err, err_sz) != 0)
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

/* ---- v2 兼容路径（旧产物：8B TOC、无 CRC、顺序定位、猜帧边界）---- */
static uint32_t section_data_start(const uint8_t *sec, uint32_t nfiles, uint32_t toc_ent)
{
    uint32_t name_pool_start = 4 + nfiles * toc_ent;
    uint32_t max_end = 0;
    for (uint32_t i = 0; i < nfiles; i++) {
        const uint8_t *toc = sec + 4 + i * toc_ent;
        uint32_t path_off = rd_u32(toc);
        const char *name = (const char *)(sec + name_pool_start + path_off);
        size_t namelen = strnlen(name, 256);
        uint32_t end = path_off + (uint32_t)namelen + 1;
        if (end > max_end) max_end = end;
    }
    uint32_t data_start = name_pool_start + max_end;
    while (data_start & 3) data_start++;
    return data_start;
}

/* 解压一个 zstd 帧（v2 专用：帧边界靠 findFrame 猜）。返回消耗字节数，失败 0。 */
static uint32_t decompress_frame(const uint8_t *dp, size_t avail, uint32_t raw_sz,
                                   uint8_t **out_data, uint32_t *out_size)
{
    size_t frame_sz = ZSTD_findFrameCompressedSize(dp, avail);
    if (ZSTD_isError(frame_sz)) {
        /* 不是 zstd 帧——未压缩 fallback */
        size_t copy_sz = raw_sz;
        if (copy_sz > avail) copy_sz = avail;
        *out_data = malloc(copy_sz ? copy_sz : 1);
        if (!*out_data) return 0;
        memcpy(*out_data, dp, copy_sz);
        *out_size = (uint32_t)copy_sz;
        return (uint32_t)copy_sz;
    }

    size_t dst_sz = raw_sz;
    unsigned long long content_sz = ZSTD_getFrameContentSize(dp, frame_sz);
    if (content_sz != ZSTD_CONTENTSIZE_ERROR && content_sz != ZSTD_CONTENTSIZE_UNKNOWN) {
        dst_sz = (size_t)content_sz;
    }
    if (dst_sz == 0) dst_sz = 1;

    uint8_t *buf = malloc(dst_sz);
    if (!buf) return 0;
    size_t decomp_sz = ZSTD_decompress(buf, dst_sz, dp, frame_sz);
    if (ZSTD_isError(decomp_sz)) {
        free(buf);
        return 0;
    }
    *out_data = buf;
    *out_size = (uint32_t)decomp_sz;
    return (uint32_t)frame_sz;
}

static int nm_open_v2(uint8_t *base, size_t flen, NmMap *out,
                      char *err, size_t err_sz)
{
    uint32_t routing_off = NM_HEADER_SIZE + rd_u32(base + 8) * NM_SECTION_HDR;
    if (routing_off >= flen) {
        if (err) snprintf(err, err_sz, "nm: routing_off=%u >= flen=%zu", routing_off, flen);
        return -1;
    }

    /* ============ routing 段 ============ */
    uint8_t *rp = base + routing_off;
    uint32_t nfiles = rd_u32(rp);
    if (nfiles > 100000) {
        if (err) snprintf(err, err_sz, "nm: routing nfiles=%u 异常", nfiles);
        return -1;
    }
    uint32_t r_data_start = section_data_start(rp, nfiles, NM_TOC_ENT_V2);
    out->routing = calloc(nfiles ? nfiles : 1, sizeof(NmFile));
    if (!out->routing) return -1;
    out->n_routing = (int)nfiles;

    uint8_t *dp = rp + r_data_start;
    uint8_t *dp_end = base + flen;
    for (uint32_t i = 0; i < nfiles; i++) {
        uint8_t *toc = rp + 4 + i * NM_TOC_ENT_V2;
        uint32_t path_off = rd_u32(toc);
        uint32_t raw_sz   = rd_u32(toc + 4);
        const char *fname = (const char *)(rp + 4 + nfiles * NM_TOC_ENT_V2 + path_off);
        safe_name(out->routing[i].name, fname, 256);

        if (raw_sz == 0) continue;
        size_t avail = (size_t)(dp_end - dp);
        uint8_t *fdata = NULL; uint32_t fsz = 0;
        uint32_t consumed = decompress_frame(dp, avail, raw_sz, &fdata, &fsz);
        if (consumed == 0) {
            if (err) snprintf(err, err_sz, "nm: 解压 routing/%s 失败", out->routing[i].name);
            return -1;
        }
        out->routing[i].data = fdata;
        out->routing[i].size = fsz;
        dp += consumed;
    }
    /* nm_pack 写完每个 section 数据后对齐到 4 字节 */
    while ((size_t)(dp - base) & 3) dp++;

    /* ============ disp 段 ============ */
    if (dp + 4 <= dp_end) {
        uint32_t dnfiles = rd_u32(dp);
        size_t d_avail = (size_t)(dp_end - dp);
        if (dnfiles > 0 && dnfiles < 1000000 && (size_t)dnfiles * NM_TOC_ENT_V2 + 4 < d_avail) {
            uint8_t *dsec = dp;
            uint32_t d_data_start = section_data_start(dsec, dnfiles, NM_TOC_ENT_V2);
            out->disp_toc = calloc(dnfiles, sizeof(NmToc));
            if (!out->disp_toc) return -1;
            out->n_disp = (int)dnfiles;

            uint8_t *ddp = dsec + d_data_start;
            for (uint32_t i = 0; i < dnfiles; i++) {
                uint8_t *toc = dsec + 4 + i * NM_TOC_ENT_V2;
                uint32_t path_off = rd_u32(toc);
                uint32_t raw_sz = rd_u32(toc + 4);
                const char *fname = (const char *)(dsec + 4 + dnfiles * NM_TOC_ENT_V2 + path_off);
                safe_name(out->disp_toc[i].name, fname, 256);
                out->disp_toc[i].raw_size = raw_sz;
                out->disp_toc[i].zstd_offset = (uint32_t)(ddp - base);
                if (raw_sz == 0) {
                    out->disp_toc[i].zstd_size = 0;
                    continue;
                }
                size_t favail = (size_t)(dp_end - ddp);
                size_t frame_sz = ZSTD_findFrameCompressedSize(ddp, favail);
                if (!ZSTD_isError(frame_sz)) {
                    out->disp_toc[i].zstd_size = (uint32_t)frame_sz;
                    ddp += frame_sz;
                } else {
                    out->disp_toc[i].zstd_size = raw_sz;
                    ddp += raw_sz;
                }
            }

            /* ============ contour 段 ============ */
            if (ddp + 4 <= dp_end) {
                uint32_t cnfiles = rd_u32(ddp);
                size_t c_avail = (size_t)(dp_end - ddp);
                if (cnfiles > 0 && cnfiles < 10000 && (size_t)cnfiles * NM_TOC_ENT_V2 + 4 < c_avail) {
                    uint8_t *csec = ddp;
                    uint32_t c_data_start = section_data_start(csec, cnfiles, NM_TOC_ENT_V2);
                    out->contour = calloc(cnfiles, sizeof(NmFile));
                    if (!out->contour) return -1;
                    out->n_contour = (int)cnfiles;
                    uint8_t *cdp = csec + c_data_start;
                    for (uint32_t i = 0; i < cnfiles; i++) {
                        uint8_t *toc = csec + 4 + i * NM_TOC_ENT_V2;
                        uint32_t path_off = rd_u32(toc);
                        uint32_t raw_sz = rd_u32(toc + 4);
                        const char *fname = (const char *)(csec + 4 + cnfiles * NM_TOC_ENT_V2 + path_off);
                        safe_name(out->contour[i].name, fname, 256);

                        if (raw_sz == 0) continue;
                        size_t cavail = (size_t)(dp_end - cdp);
                        uint8_t *fdata = NULL; uint32_t fsz = 0;
                        uint32_t consumed = decompress_frame(cdp, cavail, raw_sz, &fdata, &fsz);
                        if (consumed == 0) continue;
                        out->contour[i].data = fdata;
                        out->contour[i].size = fsz;
                        cdp += consumed;
                    }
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
    if (ver != 2u && ver != 3u) {
        if (err) snprintf(err, err_sz, "nm: 不支持版本 %u（支持 2/3）", ver);
        nm_close(out); return -1;
    }
    out->version = ver;
    out->bbox_w = rd_i32(base + 12);
    out->bbox_e = rd_i32(base + 16);
    out->bbox_s = rd_i32(base + 20);
    out->bbox_n = rd_i32(base + 24);

    int rc = (ver >= 3)
        ? nm_open_v3(base, flen, out, err, err_sz)
        : nm_open_v2(base, flen, out, err, err_sz);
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

        /* v3：TOC 显式标记原文存储（不再用"压缩后恰好等于原大小"启发式） */
        if (m->version >= 3) {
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

        /* v2 兼容：zstd_size == raw_size 且很小：视为未压缩 fallback */
        if (t->zstd_size > 0 && t->zstd_size == t->raw_size) {
            uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
            if (!buf) return -1;
            memcpy(buf, src, t->raw_size);
            *out_data = buf;
            *out_size = t->raw_size;
            return 0;
        }
        size_t src_avail = m->mmap_sz - t->zstd_offset;
        size_t frame_sz = ZSTD_findFrameCompressedSize(src, src_avail);
        if (ZSTD_isError(frame_sz)) {
            uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
            if (!buf) return -1;
            memcpy(buf, src, t->raw_size);
            *out_data = buf;
            *out_size = t->raw_size;
            return 0;
        }
        uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
        if (!buf) return -1;
        size_t decomp_sz = ZSTD_decompress(buf, t->raw_size, src, frame_sz);
        if (ZSTD_isError(decomp_sz)) {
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
    if (m->routing) {
        for (int i = 0; i < m->n_routing; i++)
            free(m->routing[i].data);
        free(m->routing);
        m->routing = NULL;
    }
    if (m->contour) {
        for (int i = 0; i < m->n_contour; i++)
            free(m->contour[i].data);
        free(m->contour);
        m->contour = NULL;
    }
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
        out->mapped    = 0;
        nf->data = NULL;
        nf->size = 0;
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

    /* min_meta = 128 + 24 * NMBIN_MAX_FIELDS(16) = 512（不是 n_fields！）
     * binfmt.c nmbin_open 用的是 min_meta = NMBIN_HDR_BYTES + NMBIN_FIELD_BYTES * NMBIN_MAX_FIELDS */
    size_t min_meta = 128 + 24 * 16;
    if (buf_len < min_meta) return -1;

    /* copy 记录区到新 malloc（nmbin_close 会 free 它） */
    size_t payload_len = buf_len - min_meta;
    uint8_t *payload = malloc(payload_len ? payload_len : 1);
    if (!payload) return -1;
    memcpy(payload, buf + min_meta, payload_len);

    /* 填充 NMBinFile：复用 header 的 kind/rec_size/rec_count */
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
