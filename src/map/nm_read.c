/* nm_read.c — 读取 .nm 单文件格式（见 nm_read.h）
 *
 * 格式（tools/nm_pack.c 写入）：
 *   Header 128B: magic/NMAP, version=2, nsec=3, bbox(w,e,s,n)
 *   Section 目录表 nsec × 32B: name[24]+offset+size（实际 offset/size 回写不全，不能依赖）
 *   Section 数据顺序拼接：
 *     [nfiles u32][TOC nfiles×8B: path_off u32 + raw_sz u32][文件名池][zstd 帧顺序拼接]
 *   空文件（raw_sz==0）不写 zstd 帧，但 TOC 仍有条目。
 *
 * 解析策略：routing_off 固定 = 128 + nsec*32 = 224。顺序解析 routing → disp → contour，
 * 每个 section 读完后 dp 指向下一个 section 开头。
 */
#include "nm_read.h"
#include "../utils/mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#define NM_MAGIC   0x4E4D4150u   /* "NMAP" */
#define NM_HEADER_SIZE   128u
#define NM_SECTION_HDR   32u

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static int32_t rd_i32(const uint8_t *p) { return (int32_t)rd_u32(p); }

/* 解析一个 section 头，算出 data_start（zstd 帧开始位置，相对 section 开头）。
 * 扫描所有 TOC 条目的 path_off + strlen(name)+1，取最大值对齐到 4。
 * 返回 data_start 相对 section 开头的偏移；失败返回 (uint32_t)-1。 */
static uint32_t section_data_start(const uint8_t *sec, uint32_t nfiles)
{
    uint32_t name_pool_start = 4 + nfiles * 8;
    uint32_t max_end = 0;
    for (uint32_t i = 0; i < nfiles; i++) {
        const uint8_t *toc = sec + 4 + i * 8;
        uint32_t path_off = rd_u32(toc);
        const char *name = (const char *)(sec + name_pool_start + path_off);
        /* strlen 上限保护（避免越界读） */
        size_t namelen = strnlen(name, 256);
        uint32_t end = path_off + (uint32_t)namelen + 1;
        if (end > max_end) max_end = end;
    }
    uint32_t data_start = name_pool_start + max_end;
    while (data_start & 3) data_start++;
    return data_start;
}

/* 解压一个 zstd 帧。
 * dp: 帧开头
 * avail: 可用字节数
 * raw_sz: TOC 里记录的原始大小（作为目标 buffer 大小回退）
 * out_data: 输出 malloc buffer
 * out_size: 输出解压后大小
 * 返回帧消耗的字节数（压缩后大小）；失败返回 0。 */
static uint32_t decompress_frame(const uint8_t *dp, size_t avail, uint32_t raw_sz,
                                   uint8_t **out_data, uint32_t *out_size)
{
    /* 先拿帧大小——避免 ZSTD_decompress 把多帧拼起来解压 */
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

    /* 目标大小：优先用帧内 content size，否则用 TOC raw_sz */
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

int nm_open(const char *path, NmMap *out, char *err, size_t err_sz)
{
    memset(out, 0, sizeof(*out));

    /* mmap 整个文件 */
    size_t flen = 0;
    uint8_t *base = (uint8_t *)sk_mmap_file(path, &flen);
    if (!base) {
        if (err) snprintf(err, err_sz, "nm: 无法 mmap %s", path);
        return -1;
    }
    out->mmap = base;
    out->mmap_sz = flen;

    /* 校验 header */
    if (flen < NM_HEADER_SIZE) {
        if (err) snprintf(err, err_sz, "nm: 文件太小 (%zu < %d)", flen, NM_HEADER_SIZE);
        nm_close(out); return -1;
    }
    uint32_t magic = rd_u32(base + 0);
    uint32_t ver   = rd_u32(base + 4);
    uint32_t nsec  = rd_u32(base + 8);
    if (magic != NM_MAGIC) {
        if (err) snprintf(err, err_sz, "nm: magic 错 (0x%08X)", magic);
        nm_close(out); return -1;
    }
    if (ver != 2u) {
        if (err) snprintf(err, err_sz, "nm: 不支持版本 %u（要 2）", ver);
        nm_close(out); return -1;
    }
    out->bbox_w = rd_i32(base + 12);
    out->bbox_e = rd_i32(base + 16);
    out->bbox_s = rd_i32(base + 20);
    out->bbox_n = rd_i32(base + 24);

    /* routing_off = header(128) + section 目录表(nsec×32) */
    uint32_t routing_off = NM_HEADER_SIZE + nsec * NM_SECTION_HDR;
    if (routing_off >= flen) {
        if (err) snprintf(err, err_sz, "nm: routing_off=%u >= flen=%zu", routing_off, flen);
        nm_close(out); return -1;
    }

    /* ============ routing 段 ============ */
    uint8_t *rp = base + routing_off;
    uint32_t nfiles = rd_u32(rp);
    if (nfiles > 100000) {
        if (err) snprintf(err, err_sz, "nm: routing nfiles=%u 异常", nfiles);
        nm_close(out); return -1;
    }
    uint32_t r_data_start = section_data_start(rp, nfiles);
    out->routing = calloc(nfiles, sizeof(NmFile));
    if (!out->routing) { nm_close(out); return -1; }
    out->n_routing = (int)nfiles;

    uint8_t *dp = rp + r_data_start;
    uint8_t *dp_end = base + flen;
    for (uint32_t i = 0; i < nfiles; i++) {
        uint8_t *toc = rp + 4 + i * 8;
        uint32_t path_off = rd_u32(toc);
        uint32_t raw_sz   = rd_u32(toc + 4);
        const char *fname = (const char *)(rp + 4 + nfiles * 8 + path_off);
        strncpy(out->routing[i].name, fname, 63);

        if (raw_sz == 0) {
            out->routing[i].data = NULL;
            out->routing[i].size = 0;
            continue;
        }
        size_t avail = (size_t)(dp_end - dp);
        uint8_t *fdata = NULL; uint32_t fsz = 0;
        uint32_t consumed = decompress_frame(dp, avail, raw_sz, &fdata, &fsz);
        if (consumed == 0) {
            if (err) snprintf(err, err_sz, "nm: 解压 routing/%s 失败", fname);
            nm_close(out); return -1;
        }
        out->routing[i].data = fdata;
        out->routing[i].size = fsz;
        dp += consumed;
    }
    /* nm_pack 写完每个 section 数据后对齐到 4 字节 */
    while ((uint32_t)(dp - base) & 3) dp++;

    /* ============ disp 段（dp 现在指向 disp section 开头） ============ */
    if (dp + 4 <= dp_end) {
        uint32_t dnfiles = rd_u32(dp);
        size_t d_avail = (size_t)(dp_end - dp);
        if (dnfiles > 0 && dnfiles < 1000000 && (size_t)dnfiles * 8 + 4 < d_avail) {
            uint8_t *dsec = dp;
            uint32_t d_data_start = section_data_start(dsec, dnfiles);
            out->disp_toc = calloc(dnfiles, sizeof(NmToc));
            out->n_disp = (int)dnfiles;

            uint8_t *ddp = dsec + d_data_start;
            for (uint32_t i = 0; i < dnfiles; i++) {
                uint8_t *toc = dsec + 4 + i * 8;
                uint32_t path_off = rd_u32(toc);
                uint32_t raw_sz = rd_u32(toc + 4);
                const char *fname = (const char *)(dsec + 4 + dnfiles * 8 + path_off);
                strncpy(out->disp_toc[i].name, fname, 63);
                out->disp_toc[i].raw_size = raw_sz;
                out->disp_toc[i].zstd_offset = (uint32_t)(ddp - base);
                if (raw_sz == 0) {
                    out->disp_toc[i].zstd_size = 0;
                    continue;
                }
                size_t favail = (size_t)(dp_end - ddp);
                /* 不实际解压，只拿帧大小 */
                size_t frame_sz = ZSTD_findFrameCompressedSize(ddp, favail);
                if (!ZSTD_isError(frame_sz)) {
                    out->disp_toc[i].zstd_size = (uint32_t)frame_sz;
                    ddp += frame_sz;
                } else {
                    /* 未压缩 fallback */
                    out->disp_toc[i].zstd_size = raw_sz;
                    ddp += raw_sz;
                }
            }

            /* ============ contour 段（ddp 现在指向 contour section 开头） ============ */
            if (ddp + 4 <= dp_end) {
                uint32_t cnfiles = rd_u32(ddp);
                size_t c_avail = (size_t)(dp_end - ddp);
                if (cnfiles > 0 && cnfiles < 10000 && (size_t)cnfiles * 8 + 4 < c_avail) {
                    uint8_t *csec = ddp;
                    uint32_t c_data_start = section_data_start(csec, cnfiles);
                    out->contour = calloc(cnfiles, sizeof(NmFile));
                    out->n_contour = (int)cnfiles;
                    uint8_t *cdp = csec + c_data_start;
                    for (uint32_t i = 0; i < cnfiles; i++) {
                        uint8_t *toc = csec + 4 + i * 8;
                        uint32_t path_off = rd_u32(toc);
                        uint32_t raw_sz = rd_u32(toc + 4);
                        const char *fname = (const char *)(csec + 4 + cnfiles * 8 + path_off);
                        strncpy(out->contour[i].name, fname, 63);

                        if (raw_sz == 0) {
                            out->contour[i].data = NULL;
                            out->contour[i].size = 0;
                            continue;
                        }
                        size_t cavail = (size_t)(dp_end - cdp);
                        uint8_t *fdata = NULL; uint32_t fsz = 0;
                        uint32_t consumed = decompress_frame(cdp, cavail, raw_sz, &fdata, &fsz);
                        if (consumed == 0) {
                            out->contour[i].data = NULL;
                            out->contour[i].size = 0;
                            continue;
                        }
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
        uint8_t *src = base + t->zstd_offset;
        size_t src_avail = m->mmap_sz - t->zstd_offset;

        /* zstd_size == raw_size 且很小：视为未压缩 fallback
         * 否则一律按 zstd 帧解压 */
        if (t->zstd_size > 0 && t->zstd_size == t->raw_size) {
            uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
            memcpy(buf, src, t->raw_size);
            *out_data = buf;
            *out_size = t->raw_size;
            return 0;
        }
        /* zstd 解压：先拿帧大小，避免 ZSTD_decompress 把多帧拼起来解压 */
        size_t frame_sz = ZSTD_findFrameCompressedSize(src, src_avail);
        if (ZSTD_isError(frame_sz)) {
            /* 未压缩 fallback */
            uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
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
#ifdef _WIN32
        /* sk_mmap_file 在 Windows 用 CreateFileMapping，进程退出自动回收 */
#else
        munmap(m->mmap, m->mmap_sz);
#endif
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
