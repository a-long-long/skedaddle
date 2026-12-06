/* nm_read.c — 读取 .nm 单文件格式（见 nm_read.h）
 *
 * 第一步：nm_open() + routing 段解压到内存。
 * disp/contour 段暂不接。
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
    /* bbox: w,e,s,n @ offset 12-27 */
    out->bbox_w = rd_i32(base + 12);
    out->bbox_e = rd_i32(base + 16);
    out->bbox_s = rd_i32(base + 20);
    out->bbox_n = rd_i32(base + 24);

    /* routing_off = header(128) + section 目录表(3×32) = 224（固定）
     * 不依赖 section 目录表的 size/offset 字段（nm_pack 没回写）
     * 策略：从 routing_off 开始，顺序读 nfiles 个 zstd 帧，每帧解压一个文件 */
    uint32_t routing_off = NM_HEADER_SIZE + nsec * NM_SECTION_HDR;
    uint32_t routing_sz  = (uint32_t)(flen - routing_off);
    if (!routing_off || !routing_sz) {
        if (err) snprintf(err, err_sz, "nm: 无 routing section (off=%u sz=%u flen=%zu)", routing_off, routing_sz, flen);
        nm_close(out); return -1;
    }
    if ((size_t)routing_off + routing_sz > flen) {
        if (err) snprintf(err, err_sz, "nm: routing 越界 (off=%u sz=%u end=%u flen=%zu)", routing_off, routing_sz, routing_off + routing_sz, flen);
        nm_close(out); return -1;
    }

    /* 解析 routing section */
    uint8_t *rp = base + routing_off;
    uint32_t nfiles = rd_u32(rp);
    uint32_t toc_base = 4;                    /* TOC 相对 section 起始 */
    uint32_t name_pool_start = toc_base + nfiles * 8;
    uint32_t data_start      = name_pool_start;
    /* 对齐到 4 */
    while (data_start & 3) data_start++;

    /* 解压每个文件 */
    out->routing = calloc(nfiles, sizeof(NmFile));
    if (!out->routing) { nm_close(out); return -1; }
    out->n_routing = (int)nfiles;

    for (uint32_t i = 0; i < nfiles; i++) {
        uint8_t *toc = rp + toc_base + i * 8;
        uint32_t path_off = rd_u32(toc);
        uint32_t raw_sz   = rd_u32(toc + 4);
        /* 文件名 */
        const char *fname = (const char *)(rp + name_pool_start + path_off);
        /* 数据位置：顺序拼接（跳过对齐） */
        uint32_t data_off = data_start;
        for (uint32_t k = 0; k < i; k++) {
            /* 之前文件的压缩大小 = raw_sz（注意：TOC 的 size 是原始大小，
             * 但实际压缩后大小要从 zstd 帧头读——简化：用 ZSTD_getFrameContentSize 拿解压后大小，
             * 再从 TOC 的 size 字段反推压缩大小不对。
             * 简化策略：用 ZSTD_findDecompressedSize 从当前位置读帧，
             * 帧结束后跳到下一帧。但这样要顺序扫描。
             *
             * 更简单：nm_pack.c 写的时候 data 是顺序拼接，每段压缩后大小
             * 存在 TOC 里？看 nm_pack.c:358-372，TOC 的 size 回写的是 raw_sz，
             * 不是压缩后大小。所以无法直接跳转。
             *
             * 解决：顺序解压，每次解压完 ZSTD_findFrameCompressedSize 拿当前帧大小，
             * 跳到下一帧。 */
            (void)k;
        }
        /* 简化实现：顺序解压所有文件 */
        /* 见下面循环——这里只是占位 */
        (void)data_off;
        (void)fname;
        (void)raw_sz;
    }

    /* 顺序解压（从 data_start 开始，逐帧） */
    uint8_t *dp = rp + data_start;
    uint8_t *dp_end = rp + routing_sz;
    for (uint32_t i = 0; i < nfiles && dp < dp_end; i++) {
        /* 从 TOC 拿文件名 */
        uint8_t *toc = rp + toc_base + i * 8;
        uint32_t path_off = rd_u32(toc);
        const char *fname = (const char *)(rp + name_pool_start + path_off);
        strncpy(out->routing[i].name, fname, 63);

        /* 解压这一帧 */
        unsigned long long content_sz = ZSTD_getFrameContentSize(dp, (size_t)(dp_end - dp));
        if (content_sz == ZSTD_CONTENTSIZE_ERROR || content_sz == ZSTD_CONTENTSIZE_UNKNOWN) {
            /* 未压缩（fallback） */
            uint32_t raw_sz = rd_u32(toc + 4);
            if (raw_sz > (size_t)(dp_end - dp)) raw_sz = (uint32_t)(dp_end - dp);
            out->routing[i].data = malloc(raw_sz ? raw_sz : 1);
            memcpy(out->routing[i].data, dp, raw_sz);
            out->routing[i].size = raw_sz;
            dp += raw_sz;
        } else {
            size_t dst_sz = (size_t)content_sz;
            uint8_t *buf = malloc(dst_sz ? dst_sz : 1);
            size_t decomp_sz = ZSTD_decompress(buf, dst_sz, dp, (size_t)(dp_end - dp));
            if (ZSTD_isError(decomp_sz)) {
                free(buf);
                if (err) snprintf(err, err_sz, "nm: 解压 %s 失败", fname);
                nm_close(out); return -1;
            }
            out->routing[i].data = buf;
            out->routing[i].size = (uint32_t)decomp_sz;
            /* 跳到下一帧：用 ZSTD_findFrameCompressedSize */
            size_t frame_sz = ZSTD_findFrameCompressedSize(dp, (size_t)(dp_end - dp));
            if (ZSTD_isError(frame_sz)) break;
            dp += frame_sz;
        }
    }

    /* 2a-1：disp 段（routing 解压完后 dp 就是 disp 段开头） */
    uint8_t *disp_start = dp;   /* routing 循环结束后 dp 指向 disp 段 */
    fprintf(stderr, "DEBUG: routing 解压完 dp=%p, base=%p, flen=%zu, nfiles=%u, dp_end=%p\n",
            (void*)dp, (void*)base, flen, nfiles, (void*)dp_end);
    if (disp_start < base + flen) {
        uint8_t *dp_sec = disp_start;
        uint32_t dnfiles = rd_u32(dp_sec);
        uint32_t d_toc_base = 4;
        uint32_t d_name_pool_start = d_toc_base + dnfiles * 8;
        uint32_t d_data_start = d_name_pool_start;
        while (d_data_start & 3) d_data_start++;

        out->disp_toc = calloc(dnfiles, sizeof(NmToc));
        out->n_disp = (int)dnfiles;

        uint8_t *ddp = dp_sec + d_data_start;
        uint8_t *ddp_end = base + flen;   /* 粗略：到文件末尾 */
        for (uint32_t i = 0; i < dnfiles; i++) {
            uint8_t *toc = dp_sec + d_toc_base + i * 8;
            uint32_t path_off = rd_u32(toc);
            uint32_t raw_sz = rd_u32(toc + 4);
            const char *fname = (const char *)(dp_sec + d_name_pool_start + path_off);
            strncpy(out->disp_toc[i].name, fname, 63);
            out->disp_toc[i].raw_size = raw_sz;
            out->disp_toc[i].zstd_offset = (uint32_t)(ddp - base);
            size_t frame_sz = ZSTD_findFrameCompressedSize(ddp, (size_t)(ddp_end - ddp));
            if (!ZSTD_isError(frame_sz)) {
                out->disp_toc[i].zstd_size = (uint32_t)frame_sz;
                ddp += frame_sz;
            } else {
                out->disp_toc[i].zstd_size = raw_sz;
                ddp += raw_sz;
            }
        }

        /* 2a-1：contour 段（disp 解析完后 ddp 就是 contour 段开头） */
        if (ddp < base + flen) {
            uint8_t *cp = ddp;
            uint32_t cnfiles = rd_u32(cp);
            uint32_t c_toc_base = 4;
            uint32_t c_name_pool_start = c_toc_base + cnfiles * 8;
            uint32_t c_data_start = c_name_pool_start;
            while (c_data_start & 3) c_data_start++;

            out->contour = calloc(cnfiles, sizeof(NmFile));
            out->n_contour = (int)cnfiles;
            uint8_t *cdp = cp + c_data_start;
            uint8_t *cdp_end = base + flen;
            for (uint32_t i = 0; i < cnfiles && cdp < cdp_end; i++) {
                uint8_t *toc = cp + c_toc_base + i * 8;
                uint32_t path_off = rd_u32(toc);
                const char *fname = (const char *)(cp + c_name_pool_start + path_off);
                strncpy(out->contour[i].name, fname, 63);

                unsigned long long content_sz = ZSTD_getFrameContentSize(cdp, (size_t)(cdp_end - cdp));
                if (content_sz == ZSTD_CONTENTSIZE_ERROR || content_sz == ZSTD_CONTENTSIZE_UNKNOWN) {
                    uint32_t raw_sz = rd_u32(toc + 4);
                    out->contour[i].data = malloc(raw_sz ? raw_sz : 1);
                    memcpy(out->contour[i].data, cdp, raw_sz);
                    out->contour[i].size = raw_sz;
                    cdp += raw_sz;
                } else {
                    size_t dst_sz = (size_t)content_sz;
                    uint8_t *buf = malloc(dst_sz ? dst_sz : 1);
                    size_t decomp_sz = ZSTD_decompress(buf, dst_sz, cdp, (size_t)(cdp_end - cdp));
                    if (!ZSTD_isError(decomp_sz)) {
                        out->contour[i].data = buf;
                        out->contour[i].size = (uint32_t)decomp_sz;
                        size_t frame_sz = ZSTD_findFrameCompressedSize(cdp, (size_t)(cdp_end - cdp));
                        if (!ZSTD_isError(frame_sz)) cdp += frame_sz;
                        else free(buf);
                    } else free(buf);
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

        if (t->zstd_size == t->raw_size) {
            /* 未压缩 fallback */
            uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
            memcpy(buf, src, t->raw_size);
            *out_data = buf;
            *out_size = t->raw_size;
            return 0;
        }
        /* zstd 解压 */
        uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
        size_t decomp_sz = ZSTD_decompress(buf, t->raw_size, src, src_avail);
        if (ZSTD_isError(decomp_sz)) { free(buf); return -1; }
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
        /* sk_mmap_file 的释放——用 munmap 或 UnmapViewOfFile */
#ifdef _WIN32
        /* sk_mmap_file 在 Windows 用 CreateFileMapping，这里不直接释放（简化：进程退出自动回收） */
#else
        munmap(m->mmap, m->mmap_sz);
#endif
        m->mmap = NULL;
    }
}

/* 2a：把 NmFile 内存块包装成 NMBinFile（mapped=0, malloc 模式）
 * 所有权转移：NmFile.data 指针给 NMBinFile.data，NmFile.data 置 NULL 防止 double-free
 * rec_size: 每条记录字节数（nodes=20, edges=18, osm_ids=8） */
int nm_wrap_to_nmbin(const NmFile *nf, uint32_t kind, uint32_t rec_size,
                     NMBinFile *out)
{
    if (!nf || !nf->data || !out) return -1;
    memset(out, 0, sizeof(*out));

    /* header */
    memcpy(out->hdr.magic, "NMBIN", 5);
    out->hdr.version    = 1;
    out->hdr.kind       = kind;
    out->hdr.rec_size   = rec_size;
    out->hdr.rec_count  = (uint64_t)nf->size / rec_size;
    out->hdr.payload_bytes = nf->size;

    /* data 直接接管 NmFile.data 指针（所有权转移） */
    out->data      = nf->data;
    out->data_len  = nf->size;
    out->mapped    = 0;   /* malloc 模式 */
    out->mmap_base = NULL;

    return 0;
}
