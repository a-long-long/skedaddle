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
#include "../utils/plat.h"   /* sk_mkdir_p / sk_rmtree / sk_get_pid */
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

/* 从 .nm 文件按偏移读取一段到 malloc buffer。返回 malloc 指针（失败 NULL），
 * 调用方负责 free。用于读 header/目录表/段元数据 等小 KB 级。 */
static uint8_t *nm_read_at(FILE *fp, uint64_t off, size_t len)
{
    uint8_t *buf = malloc(len ? len : 1);
    if (!buf) return NULL;
    if (fseek(fp, (long)off, SEEK_SET) != 0) { free(buf); return NULL; }
    size_t got = fread(buf, 1, len, fp);
    if (got != len) { free(buf); return NULL; }
    return buf;
}

/* 在目录表中按名查找（目录表数据已读到 dirbuf，长度 dir_len） */
static int dir_find_in(const uint8_t *dirbuf, size_t dir_len, uint32_t nsec,
                       const char *want, NmDirEnt *out)
{
    for (uint32_t i = 0; i < nsec; i++) {
        size_t ent_off = (size_t)i * NM_SECTION_HDR;
        if (ent_off + NM_SECTION_HDR > dir_len) return -1;
        const uint8_t *e = dirbuf + ent_off;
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
 * ★ 改造（2026-12-07）：不再依赖整文件 mmap。fp 已打开；de 给出段在文件中的
 * 偏移与大小。TOC + 名字池作为小 buffer 读入；每个文件的 zstd 帧再按偏移
 * fread 到 malloc 临时 buffer，随后 ZSTD_decompress / 流式写临时文件。
 * tmp_dir 非 NULL 且 raw_sz > threshold 时：大文件直接流式解压到临时文件 + mmap，
 * 避免 malloc 全量解压 buffer（beijing nodes 121MB → 0MB malloc）。 */
static int v3_load_mem_section(FILE *fp, size_t flen,
                               const NmDirEnt *de,
                               NmFile **out_arr, int *out_n,
                               const char *tmp_dir, uint32_t mmap_threshold,
                               char *err, size_t err_sz)
{
    if ((uint64_t)de->offset + de->size > flen) {
        if (err) snprintf(err, err_sz, "nm: %s 段越界 (off=%u size=%u flen=%zu)",
                          de->name, de->offset, de->size, flen);
        return -1;
    }
    /* 读 nfiles (4B) */
    uint8_t hdr4[4];
    if (fseek(fp, (long)de->offset, SEEK_SET) != 0 ||
        fread(hdr4, 1, 4, fp) != 4) {
        if (err) snprintf(err, err_sz, "nm: %s 段头读取失败", de->name);
        return -1;
    }
    uint32_t nfiles = rd_u32(hdr4);
    if (nfiles > 100000) {
        if (err) snprintf(err, err_sz, "nm: %s nfiles=%u 异常", de->name, nfiles);
        return -1;
    }

    *out_arr = NULL; *out_n = 0;
    if (nfiles == 0) return 0;

    /* pass 1: 只读 TOC（nfiles*12B），扫描 max path_off 估算名字池大小 */
    uint32_t pool_start = 4 + nfiles * NM_TOC_ENT_V3;
    if (pool_start > de->size) {
        if (err) snprintf(err, err_sz, "nm: %s TOC 越界", de->name);
        return -1;
    }
    uint8_t *toc_buf = malloc((size_t)nfiles * NM_TOC_ENT_V3);
    if (!toc_buf) return -1;
    if (fread(toc_buf, 1, (size_t)nfiles * NM_TOC_ENT_V3, fp) !=
        (size_t)nfiles * NM_TOC_ENT_V3) {
        free(toc_buf);
        if (err) snprintf(err, err_sz, "nm: %s TOC 读取失败", de->name);
        return -1;
    }
    uint32_t max_path = 0;
    for (uint32_t i = 0; i < nfiles; i++) {
        uint32_t po = rd_u32(toc_buf + i * NM_TOC_ENT_V3);
        if (po > max_path) max_path = po;
    }
    uint32_t head_total = pool_start + max_path + 64;   /* 段头部总长上限 */
    if (head_total > de->size) head_total = de->size;
    /* 回退 fp 到 de->offset+4，一次性读完整段头（TOC + 名字池） */
    if (fseek(fp, (long)de->offset + 4, SEEK_SET) != 0) {
        free(toc_buf);
        if (err) snprintf(err, err_sz, "nm: %s 段头回退失败", de->name);
        return -1;
    }
    uint8_t *meta = malloc(head_total ? head_total : 1);
    if (!meta) { free(toc_buf); return -1; }
    memcpy(meta, hdr4, 4);
    if (fread(meta + 4, 1, head_total - 4, fp) != head_total - 4) {
        free(meta); free(toc_buf);
        if (err) snprintf(err, err_sz, "nm: %s 段头读取失败", de->name);
        return -1;
    }
    free(toc_buf);

    uint32_t data_start = 0;
    if (v3_parse_toc(meta, head_total, nfiles, &data_start) != 0) {
        free(meta);
        if (err) snprintf(err, err_sz, "nm: %s TOC/名字池越界", de->name);
        return -1;
    }
    uint32_t pool_avail = head_total - pool_start;

    NmFile *arr = calloc(nfiles, sizeof(NmFile));
    if (!arr) { free(meta); return -1; }
    *out_arr = arr; *out_n = (int)nfiles;

    /* 数据区起始文件偏移 = de->offset + data_start */
    uint64_t data_file_off = (uint64_t)de->offset + data_start;
    uint64_t data_end     = (uint64_t)de->offset + de->size;

    for (uint32_t i = 0; i < nfiles; i++) {
        const uint8_t *toc = meta + 4 + i * NM_TOC_ENT_V3;
        uint32_t path_off = rd_u32(toc);
        uint32_t raw_sz   = rd_u32(toc + 4);
        uint32_t zstd_sz  = rd_u32(toc + 8);
        safe_name(arr[i].name,
                  (const char *)(meta + pool_start + path_off),
                  pool_avail - path_off);

        if (zstd_sz == 0) continue;   /* 空文件 */
        const uint32_t stored = (zstd_sz == NM_RAW_FLAG) ? raw_sz : zstd_sz;
        if (data_file_off + stored > data_end) {
            free(meta);
            if (err) snprintf(err, err_sz, "nm: %s/%s 数据越界", de->name, arr[i].name);
            return -1;
        }

        if (zstd_sz == NM_RAW_FLAG) {
            /* 原文存储：直接 fread 到 malloc */
            uint8_t *buf = malloc(raw_sz ? raw_sz : 1);
            if (!buf) { free(meta); return -1; }
            if (fseek(fp, (long)data_file_off, SEEK_SET) != 0 ||
                fread(buf, 1, raw_sz, fp) != raw_sz) {
                free(buf); free(meta);
                if (err) snprintf(err, err_sz, "nm: %s/%s 原文读取失败", de->name, arr[i].name);
                return -1;
            }
            arr[i].data = buf;
            arr[i].size = raw_sz;
        } else {
            if (raw_sz == 0) {
                free(meta);
                if (err) snprintf(err, err_sz, "nm: %s/%s zstd 帧但 raw_sz=0",
                                  de->name, arr[i].name);
                return -1;
            }
            /* 先把 zstd 帧读到一块 malloc 临时 buffer（KB 级） */
            uint8_t *src = malloc(zstd_sz ? zstd_sz : 1);
            if (!src) { free(meta); return -1; }
            if (fseek(fp, (long)data_file_off, SEEK_SET) != 0 ||
                fread(src, 1, zstd_sz, fp) != zstd_sz) {
                free(src); free(meta);
                if (err) snprintf(err, err_sz, "nm: %s/%s zstd 帧读取失败", de->name, arr[i].name);
                return -1;
            }

            /* ★ 大文件流式解压：ZSTD_DStream 边解压边写临时文件 + mmap */
            int used = 0;
            if (tmp_dir && raw_sz > mmap_threshold) {
                char tmppath[4096];
                snprintf(tmppath, sizeof(tmppath), "%s/nm_%s.payload",
                         tmp_dir, arr[i].name);
                FILE *tf = fopen(tmppath, "wb");
                if (tf) {
                    ZSTD_DStream *zds = ZSTD_createDStream();
                    ZSTD_initDStream(zds);
                    ZSTD_inBuffer  in  = { src, zstd_sz, 0 };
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
                        if (r == 0) break;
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
                            used = 1;
                        } else {
                            if (p) sk_munmap(p, mlen);
                            remove(tmppath);
                        }
                    } else {
                        remove(tmppath);
                    }
                }
            }
            if (!used) {
                /* 老路径：malloc 全量解压（小文件 / mmap 失败兜底） */
                uint8_t *buf = malloc(raw_sz);
                if (!buf) { free(src); free(meta); return -1; }
                size_t got = ZSTD_decompress(buf, raw_sz, src, zstd_sz);
                if (ZSTD_isError(got) || got != raw_sz) {
                    free(buf); free(src); free(meta);
                    if (err) snprintf(err, err_sz, "nm: %s/%s 解压失败（文件损坏？）",
                                      de->name, arr[i].name);
                    return -1;
                }
                arr[i].data = buf;
                arr[i].size = raw_sz;
            }
            free(src);
        }
        data_file_off += stored;
    }
    free(meta);
    return 0;
}

/* lazy 模式：只建一个段的 TOC（名字 + 文件偏移 + 尺寸），不解压任何文件。
 * routing / address 共用；错误文案按 de->name 走。 */
static int v3_build_section_toc(FILE *fp, size_t flen, const NmDirEnt *de,
                                NmToc **out_toc, int *out_n,
                                char *err, size_t err_sz)
{
    if ((uint64_t)de->offset + de->size > flen) {
        if (err) snprintf(err, err_sz, "nm: %s 段越界", de->name);
        return -1;
    }
    uint8_t hdr4[4];
    if (fseek(fp, (long)de->offset, SEEK_SET) != 0 ||
        fread(hdr4, 1, 4, fp) != 4) {
        if (err) snprintf(err, err_sz, "nm: %s 段头读取失败", de->name);
        return -1;
    }
    uint32_t nfiles = rd_u32(hdr4);
    if (nfiles > 100000) {
        if (err) snprintf(err, err_sz, "nm: %s nfiles=%u 异常", de->name, nfiles);
        return -1;
    }
    *out_toc = NULL; *out_n = 0;
    if (nfiles == 0) return 0;

    uint32_t pool_start = 4 + nfiles * NM_TOC_ENT_V3;
    if (pool_start > de->size) {
        if (err) snprintf(err, err_sz, "nm: %s TOC 越界", de->name);
        return -1;
    }
    uint8_t *toc_buf = malloc((size_t)nfiles * NM_TOC_ENT_V3);
    if (!toc_buf) return -1;
    if (fread(toc_buf, 1, (size_t)nfiles * NM_TOC_ENT_V3, fp) !=
        (size_t)nfiles * NM_TOC_ENT_V3) {
        free(toc_buf);
        if (err) snprintf(err, err_sz, "nm: %s TOC 读取失败", de->name);
        return -1;
    }
    uint32_t max_path = 0;
    for (uint32_t i = 0; i < nfiles; i++) {
        uint32_t po = rd_u32(toc_buf + i * NM_TOC_ENT_V3);
        if (po > max_path) max_path = po;
    }
    uint32_t head_total = pool_start + max_path + 64;
    if (head_total > de->size) head_total = de->size;
    if (fseek(fp, (long)de->offset + 4, SEEK_SET) != 0) {
        free(toc_buf);
        if (err) snprintf(err, err_sz, "nm: routing 段头回退失败");
        return -1;
    }
    uint8_t *meta = malloc(head_total ? head_total : 1);
    if (!meta) { free(toc_buf); return -1; }
    memcpy(meta, hdr4, 4);
    if (fread(meta + 4, 1, head_total - 4, fp) != head_total - 4) {
        free(meta); free(toc_buf);
        if (err) snprintf(err, err_sz, "nm: %s 段头读取失败", de->name);
        return -1;
    }
    free(toc_buf);

    uint32_t data_start = 0;
    if (v3_parse_toc(meta, head_total, nfiles, &data_start) != 0) {
        free(meta);
        if (err) snprintf(err, err_sz, "nm: routing TOC/名字池越界");
        return -1;
    }
    uint32_t pool_need = head_total - pool_start;
    NmToc *toc = calloc(nfiles, sizeof(NmToc));
    if (!toc) { free(meta); return -1; }
    *out_toc = toc; *out_n = (int)nfiles;

    uint64_t data_file_off = (uint64_t)de->offset + data_start;
    uint64_t data_end     = (uint64_t)de->offset + de->size;
    for (uint32_t i = 0; i < nfiles; i++) {
        const uint8_t *e = meta + 4 + i * NM_TOC_ENT_V3;
        uint32_t path_off = rd_u32(e);
        uint32_t raw_sz   = rd_u32(e + 4);
        uint32_t zstd_sz  = rd_u32(e + 8);
        safe_name(toc[i].name, (const char *)(meta + pool_start + path_off),
                  pool_need - path_off);
        toc[i].raw_size = raw_sz;
        toc[i].zstd_offset = (uint32_t)data_file_off;
        if (zstd_sz == 0) continue;
        uint32_t stored = (zstd_sz == NM_RAW_FLAG) ? raw_sz : zstd_sz;
        if (data_file_off + stored > data_end) {
            if (err) snprintf(err, err_sz, "nm: %s/%s 数据越界", de->name, toc[i].name);
            free(toc); free(meta);
            *out_toc = NULL; *out_n = 0;
            return -1;
        }
        if (zstd_sz == NM_RAW_FLAG) {
            toc[i].flags = 1;
            toc[i].zstd_size = raw_sz;
        } else {
            toc[i].zstd_size = zstd_sz;
        }
        data_file_off += stored;
    }
    free(meta);
    return 0;
}

/* v3 主路径：fp 已打开且已读 128B header（hdr 指向 128B buffer），flen 为文件长度。
 * 不再依赖整文件 mmap，而是按偏移 fread 各段元数据 + 数据。 */
static int nm_open_v3(const char *path, FILE *fp, const uint8_t *hdr, size_t flen,
                      NmMap *out, const char *tmp_dir, uint32_t mmap_threshold,
                      unsigned flags, char *err, size_t err_sz)
{
    /* header CRC（OBF 式打开即校验；损坏文件在门口报错） */
    uint8_t hdr_cpy[NM_HEADER_SIZE];
    memcpy(hdr_cpy, hdr, NM_HEADER_SIZE);
    const uint32_t crc_stored = rd_u32(hdr_cpy + 28);
    memset(hdr_cpy + 28, 0, 4);
    if (nm_crc32(hdr_cpy, NM_HEADER_SIZE) != crc_stored) {
        if (err) snprintf(err, err_sz, "nm: header CRC 不符（文件损坏或截断）");
        return -1;
    }

    uint32_t nsec = rd_u32(hdr + 8);
    /* 读目录表：nsec × 32B（最多 128B 级），紧跟 header */
    size_t dir_len = (size_t)nsec * NM_SECTION_HDR;
    if ((uint64_t)NM_HEADER_SIZE + dir_len > flen) {
        if (err) snprintf(err, err_sz, "nm: 目录表越界");
        return -1;
    }
    uint8_t *dirbuf = nm_read_at(fp, NM_HEADER_SIZE, dir_len);
    if (!dirbuf) {
        if (err) snprintf(err, err_sz, "nm: 目录表读取失败");
        return -1;
    }
    NmDirEnt dr, dd, dc, da;
    if (dir_find_in(dirbuf, dir_len, nsec, "routing", &dr) != 0) {
        free(dirbuf);
        if (err) snprintf(err, err_sz, "nm: 目录表缺 routing 段");
        return -1;
    }
    int has_disp    = (dir_find_in(dirbuf, dir_len, nsec, "disp",    &dd) == 0);
    int has_contour = (dir_find_in(dirbuf, dir_len, nsec, "contour", &dc) == 0);
    int has_addr    = (dir_find_in(dirbuf, dir_len, nsec, "address", &da) == 0);
    free(dirbuf);

    if (flags & NM_OPEN_LAZY_ROUTING) {
        /* 按省延迟解压：只留下 TOC，nodes/edges/rev 等大文件等首次进省
         * 由 nm_routing_load() 解；启动 8 省不再一次性付 80s 解压。 */
        if (v3_build_section_toc(fp, flen, &dr, &out->routing_toc,
                                 &out->n_routing_toc, err, err_sz) != 0)
            return -1;
    } else {
        if (dr.size >= 1024u * 1024u)
            sk_prefetch_file_range(path, dr.offset, dr.size);
        if (v3_load_mem_section(fp, flen, &dr, &out->routing, &out->n_routing,
                                tmp_dir, mmap_threshold, err, err_sz) != 0)
            return -1;
    }
    if (has_contour) {
        if (dc.size >= 1024u * 1024u)
            sk_prefetch_file_range(path, dc.offset, dc.size);
        if (v3_load_mem_section(fp, flen, &dc, &out->contour, &out->n_contour,
                                tmp_dir, mmap_threshold, err, err_sz) != 0)
            return -1;
    }
    /* address 段（可选）。默认保持“打开即全解压”，兼容工具/校验；
     * 交互前端用 NM_OPEN_LAZY_ADDRESS 只建 TOC，等 sidecar 确实缺失时再
     * 由 nm_address_load() 逐省解压——sidecar 存在时连解压都不做。 */
    if (has_addr) {
        if (flags & NM_OPEN_LAZY_ADDRESS) {
            if (v3_build_section_toc(fp, flen, &da, &out->address_toc,
                                     &out->n_address_toc, err, err_sz) != 0)
                return -1;
        } else {
            if (da.size >= 1024u * 1024u)
                sk_prefetch_file_range(path, da.offset, da.size);
            if (v3_load_mem_section(fp, flen, &da, &out->address, &out->n_address,
                                    tmp_dir, mmap_threshold, err, err_sz) != 0)
                return -1;
        }
    }

    /* disp 段：只建 TOC，不解压（O(文件数)，不再全段扫描帧头） */
    if (has_disp && dd.size >= 4) {
        if ((uint64_t)dd.offset + dd.size > flen) {
            if (err) snprintf(err, err_sz, "nm: disp 段越界");
            return -1;
        }
        /* 读 nfiles (4B) */
        uint8_t hdr4[4];
        if (fseek(fp, (long)dd.offset, SEEK_SET) != 0 ||
            fread(hdr4, 1, 4, fp) != 4) {
            if (err) snprintf(err, err_sz, "nm: disp 段头读取失败");
            return -1;
        }
        uint32_t nfiles = rd_u32(hdr4);
        if (nfiles > 1000000) {
            if (err) snprintf(err, err_sz, "nm: disp nfiles=%u 异常", nfiles);
            return -1;
        }
        uint32_t pool_start = 4 + nfiles * NM_TOC_ENT_V3;
        if (pool_start > dd.size) {
            if (err) snprintf(err, err_sz, "nm: disp TOC 越界");
            return -1;
        }
        /* pass 1: 读 TOC */
        uint8_t *toc_buf = malloc((size_t)nfiles * NM_TOC_ENT_V3);
        if (!toc_buf) return -1;
        if (fread(toc_buf, 1, (size_t)nfiles * NM_TOC_ENT_V3, fp) !=
            (size_t)nfiles * NM_TOC_ENT_V3) {
            free(toc_buf);
            if (err) snprintf(err, err_sz, "nm: disp TOC 读取失败");
            return -1;
        }
        uint32_t max_path = 0;
        for (uint32_t i = 0; i < nfiles; i++) {
            uint32_t po = rd_u32(toc_buf + i * NM_TOC_ENT_V3);
            if (po > max_path) max_path = po;
        }
        uint32_t head_total = pool_start + max_path + 64;
        if (head_total > dd.size) head_total = dd.size;
        /* 回退 fp 到 dd.offset + 4 */
        if (fseek(fp, (long)dd.offset + 4, SEEK_SET) != 0) {
            free(toc_buf);
            if (err) snprintf(err, err_sz, "nm: disp 段头回退失败");
            return -1;
        }
        uint8_t *meta = malloc(head_total ? head_total : 1);
        if (!meta) { free(toc_buf); return -1; }
        memcpy(meta, hdr4, 4);
        if (fread(meta + 4, 1, head_total - 4, fp) != head_total - 4) {
            free(meta); free(toc_buf);
            if (err) snprintf(err, err_sz, "nm: disp 段头读取失败");
            return -1;
        }
        free(toc_buf);

        uint32_t data_start = 0;
        if (v3_parse_toc(meta, head_total, nfiles, &data_start) != 0) {
            free(meta);
            if (err) snprintf(err, err_sz, "nm: disp TOC/名字池越界");
            return -1;
        }
        uint32_t pool_need = head_total - pool_start;
        if (nfiles > 0) {
            NmToc *toc = calloc(nfiles, sizeof(NmToc));
            if (!toc) { free(meta); return -1; }
            out->disp_toc = toc;
            out->n_disp = (int)nfiles;
            /* disp 段数据区的文件偏移 = dd.offset + data_start */
            uint64_t data_file_off = (uint64_t)dd.offset + data_start;
            uint64_t data_end     = (uint64_t)dd.offset + dd.size;
            for (uint32_t i = 0; i < nfiles; i++) {
                const uint8_t *e = meta + 4 + i * NM_TOC_ENT_V3;
                uint32_t path_off = rd_u32(e);
                uint32_t raw_sz   = rd_u32(e + 4);
                uint32_t zstd_sz  = rd_u32(e + 8);
                safe_name(toc[i].name,
                          (const char *)(meta + pool_start + path_off),
                          pool_need - path_off);
                toc[i].raw_size = raw_sz;
                /* zstd_offset 保留文件偏移语义（与旧 mmap 基址等价） */
                toc[i].zstd_offset = (uint32_t)data_file_off;
                if (zstd_sz == 0) {
                    toc[i].zstd_size = 0;
                    continue;
                }
                const uint32_t stored =
                    (zstd_sz == NM_RAW_FLAG) ? raw_sz : zstd_sz;
                if (data_file_off + stored > data_end) {
                    free(meta);
                    if (err) snprintf(err, err_sz, "nm: disp/%s 数据越界", toc[i].name);
                    return -1;
                }
                if (zstd_sz == NM_RAW_FLAG) {
                    toc[i].flags = 1;
                    toc[i].zstd_size = raw_sz;
                    data_file_off += raw_sz;
                } else {
                    toc[i].zstd_size = zstd_sz;
                    data_file_off += zstd_sz;
                }
            }
        }
        free(meta);
    }
    return 0;
}

int nm_open(const char *path, NmMap *out, char *err, size_t err_sz)
{
    return nm_open_ex(path, out, 0, err, err_sz);
}

int nm_open_ex(const char *path, NmMap *out, unsigned flags,
               char *err, size_t err_sz)
{
    memset(out, 0, sizeof(*out));

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (err) snprintf(err, err_sz, "nm: 无法打开 %s", path);
        return -1;
    }
    /* 文件大小 */
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        if (err) snprintf(err, err_sz, "nm: fseek END 失败 %s", path);
        return -1;
    }
    long fl = ftell(fp);
    if (fl < 0) {
        fclose(fp);
        if (err) snprintf(err, err_sz, "nm: ftell 失败 %s", path);
        return -1;
    }
    size_t flen = (size_t)fl;
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return -1; }
    out->flen = flen;

    if (flen < NM_HEADER_SIZE) {
        fclose(fp);
        if (err) snprintf(err, err_sz, "nm: 文件太小 (%zu < %d)", flen, NM_HEADER_SIZE);
        nm_close(out); return -1;
    }

    /* 读 128B header */
    uint8_t hdr[NM_HEADER_SIZE];
    if (fread(hdr, 1, NM_HEADER_SIZE, fp) != NM_HEADER_SIZE) {
        fclose(fp);
        if (err) snprintf(err, err_sz, "nm: header 读取失败 %s", path);
        return -1;
    }
    uint32_t magic = rd_u32(hdr + 0);
    uint32_t ver   = rd_u32(hdr + 4);
    if (magic != NM_MAGIC) {
        fclose(fp);
        if (err) snprintf(err, err_sz, "nm: magic 错 (0x%08X)", magic);
        nm_close(out); return -1;
    }
    if (ver != 3u) {
        fclose(fp);
        if (err) snprintf(err, err_sz,
                          "nm: 版本 %u 不再支持（v2 兼容已删除，请用 "
                          "nm_pack --in=<省目录> --out=<省>.nm 重转）", ver);
        nm_close(out); return -1;
    }
    out->version = ver;
    out->bbox_w = rd_i32(hdr + 12);
    out->bbox_e = rd_i32(hdr + 16);
    out->bbox_s = rd_i32(hdr + 20);
    out->bbox_n = rd_i32(hdr + 24);

    /* 保存路径（后续 nm_disp_decompress 按需 fopen 用） */
    snprintf(out->nm_path, sizeof(out->nm_path), "%s", path);

    /* 自动检测临时目录（大文件流式解压 mmap 用） */
    const char *tmpdir = getenv("SKEDADDLE_TMPDIR");
    if (!tmpdir) tmpdir = getenv("TEMP");
    if (!tmpdir) tmpdir = getenv("TMPDIR");
    if (!tmpdir) tmpdir = "/tmp";

    /* ★ 每个 .nm 一个唯一临时子目录。原先所有省共用
     *   /tmp/nm_nodes.bin.payload：加载第二个省时 fopen("wb") 截断同一文件，
     *   第一个省仍映射着它 ⇒ 访问超出新 EOF 的页直接 SIGBUS。
     *   用 pid + NmMap 地址区分，避免并发加载/同进程重开互相踩。 */
    const char *base = strrchr(path, '/');
    if (!base) base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    int n = snprintf(out->tmp_dir, sizeof(out->tmp_dir),
                     "%s/skedaddle_nm_%d_%llx_%s", tmpdir,
                     sk_get_pid(), (unsigned long long)(uintptr_t)out, base);
    if (n < 0 || (size_t)n >= sizeof(out->tmp_dir) ||
        sk_mkdir_p(out->tmp_dir) != 0) {
        out->tmp_dir[0] = 0;   /* 建不了就退回 malloc，不让临时文件互相踩 */
    }
    /* 默认阈值：1MB 以上走 mmap 路径 */
    uint32_t threshold = 1u * 1024 * 1024;

    int rc = nm_open_v3(path, fp, hdr, flen, out,
                        out->tmp_dir[0] ? out->tmp_dir : NULL,
                        threshold, flags, err, err_sz);
    fclose(fp);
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

static const NmToc *routing_toc_find(const NmMap *m, const char *name)
{
    if (!m || !m->routing_toc) return NULL;
    for (int i = 0; i < m->n_routing_toc; i++)
        if (strcmp(m->routing_toc[i].name, name) == 0)
            return &m->routing_toc[i];
    return NULL;
}

/* 从 zstd 帧流式解压：dst != NULL 写内存，否则写 FILE。stored 是帧字节数，
 * raw 是期望输出字节数；读满一帧或输出达到 raw 才返回成功。 */
static int nm_zstd_stream(FILE *fp, uint32_t off, uint32_t stored,
                          uint32_t raw, uint8_t *dst, FILE *tf)
{
    if (fseek(fp, (long)off, SEEK_SET) != 0) return -1;
    ZSTD_DStream *zds = ZSTD_createDStream();
    if (!zds) return -1;
    ZSTD_initDStream(zds);

    uint8_t in[64 * 1024];
    uint8_t chunk[64 * 1024];
    size_t remain = stored, total = 0;
    int done = 0, bad = 0;
    while (!done && remain > 0) {
        size_t want = remain < sizeof(in) ? remain : sizeof(in);
        size_t got = fread(in, 1, want, fp);
        if (got == 0) { bad = 1; break; }
        remain -= got;
        ZSTD_inBuffer ib = { in, got, 0 };
        while (ib.pos < ib.size && !done) {
            if (total >= raw) { done = 1; break; }
            uint8_t *outp = dst ? dst + total : chunk;
            size_t outsz = dst ? (size_t)raw - total : sizeof(chunk);
            if (outsz > sizeof(chunk)) outsz = sizeof(chunk);
            if (outsz == 0) { bad = 1; break; }
            ZSTD_outBuffer ob = { outp, outsz, 0 };
            size_t r = ZSTD_decompressStream(zds, &ob, &ib);
            if (ZSTD_isError(r)) { bad = 1; break; }
            if (ob.pos > 0) {
                if (tf && fwrite(chunk, 1, ob.pos, tf) != ob.pos) { bad = 1; break; }
                total += ob.pos;
                if (total > raw) { bad = 1; break; }
            }
            if (r == 0) done = 1;
        }
    }
    ZSTD_freeDStream(zds);
    return (!bad && done && total == raw) ? 0 : -1;
}

static int nm_copy_raw(FILE *fp, uint32_t off, uint32_t len, uint8_t *dst, FILE *tf)
{
    if (fseek(fp, (long)off, SEEK_SET) != 0) return -1;
    uint8_t chunk[64 * 1024];
    uint32_t left = len;
    while (left > 0) {
        size_t want = left < sizeof(chunk) ? left : sizeof(chunk);
        size_t got = fread(chunk, 1, want, fp);
        if (got != want) return -1;
        if (tf) {
            if (fwrite(chunk, 1, got, tf) != got) return -1;
        } else if (dst) {
            memcpy(dst, chunk, got);
            dst += got;
        }
        left -= (uint32_t)got;
    }
    return 0;
}

int nm_routing_header(const NmMap *m, const char *name, NMBinHeader *hdr)
{
    if (!hdr) return -1;
    memset(hdr, 0, sizeof(*hdr));
    const NmToc *t = routing_toc_find(m, name);
    if (!t || t->raw_size < 128 || t->zstd_size == 0) return -1;

    uint8_t buf[128];
    FILE *fp = fopen(m->nm_path, "rb");
    if (!fp) return -1;
    int rc;
    if (t->flags & 1u) {
        rc = nm_copy_raw(fp, t->zstd_offset, (uint32_t)sizeof(buf), buf, NULL);
    } else {
        if (fseek(fp, (long)t->zstd_offset, SEEK_SET) != 0) {
            fclose(fp); return -1;
        }
        ZSTD_DStream *zds = ZSTD_createDStream();
        if (!zds) { fclose(fp); return -1; }
        ZSTD_initDStream(zds);
        uint8_t in[64 * 1024];
        size_t remain = t->zstd_size, produced = 0;
        int done = 0, bad = 0;
        while (!done && produced < sizeof(buf) && remain > 0) {
            size_t want = remain < sizeof(in) ? remain : sizeof(in);
            size_t got = fread(in, 1, want, fp);
            if (got == 0) { bad = 1; break; }
            remain -= got;
            ZSTD_inBuffer ib = { in, got, 0 };
            while (ib.pos < ib.size && produced < sizeof(buf)) {
                ZSTD_outBuffer ob = { buf + produced, sizeof(buf) - produced, 0 };
                size_t r = ZSTD_decompressStream(zds, &ob, &ib);
                if (ZSTD_isError(r)) { bad = 1; break; }
                produced += ob.pos;
                if (r == 0) done = 1;
            }
        }
        ZSTD_freeDStream(zds);
        rc = (!bad && produced == sizeof(buf)) ? 0 : -1;
    }
    fclose(fp);
    if (rc != 0) return -1;

    hdr->version       = rd_u32(buf + 8);
    hdr->kind          = rd_u32(buf + 12);
    hdr->rec_size      = rd_u32(buf + 16);
    hdr->rec_count     = (uint64_t)rd_u32(buf + 20) | ((uint64_t)rd_u32(buf + 24) << 32);
    hdr->n_fields      = rd_u32(buf + 28);
    hdr->flags         = rd_u32(buf + 32);
    hdr->payload_bytes = (uint64_t)rd_u32(buf + 36) | ((uint64_t)rd_u32(buf + 40) << 32);
    memcpy(hdr->magic, buf, 8);
    return 0;
}

static int nm_toc_load(const NmMap *m, const NmToc *t, NmFile *out,
                       const char *tmp_dir)
{
    if (!m || !t || !out || t->zstd_size == 0 || t->raw_size == 0) return -1;
    memset(out, 0, sizeof(*out));
    if (!tmp_dir || !*tmp_dir) tmp_dir = m->tmp_dir;

    FILE *fp = fopen(m->nm_path, "rb");
    if (!fp) return -1;

    /* P4：大 zstd 帧先给 OS 一个顺序预读提示（Windows PrefetchVirtualMemory /
     * Linux fadvise / macOS F_RDADVISE）。小帧不打扰，避免每 tile 一次映射。 */
    if (t->zstd_size >= 256u * 1024u)
        sk_prefetch_file_range(m->nm_path, t->zstd_offset, t->zstd_size);

    /* 大文件走流式解压到临时文件 + mmap：避免 121MB 全量 malloc。
     * 用 .load 后缀与 nm_wrap_to_nmbin_mmap 的 .payload 区分，重开时互不截断。 */
    if (tmp_dir && tmp_dir[0] && t->raw_size > 1024u * 1024u) {
        char tmppath[4096];
        snprintf(tmppath, sizeof(tmppath), "%s/nm_%s.load", tmp_dir, t->name);
        FILE *tf = fopen(tmppath, "wb");
        if (tf) {
            int rc = (t->flags & 1u)
                     ? nm_copy_raw(fp, t->zstd_offset, t->raw_size, NULL, tf)
                     : nm_zstd_stream(fp, t->zstd_offset, t->zstd_size,
                                      t->raw_size, NULL, tf);
            fclose(tf);
            if (rc == 0) {
                size_t mlen = 0;
                void *p = sk_mmap_file(tmppath, &mlen);
                if (p && mlen == t->raw_size) {
                    fclose(fp);
                    out->data = (uint8_t *)p;
                    out->size = t->raw_size;
                    out->mapped = 1;
                    out->mmap_base = p;
                    out->mapped_len = mlen;
                    snprintf(out->name, sizeof(out->name), "%s", t->name);
                    return 0;
                }
                if (p) sk_munmap(p, mlen);
            }
            remove(tmppath);
        }
    }

    /* 小文件 / mmap 失败兜底：直接解压到 malloc。 */
    uint8_t *buf = malloc(t->raw_size);
    if (!buf) { fclose(fp); return -1; }
    int rc = (t->flags & 1u)
             ? nm_copy_raw(fp, t->zstd_offset, t->raw_size, buf, NULL)
             : nm_zstd_stream(fp, t->zstd_offset, t->zstd_size,
                              t->raw_size, buf, NULL);
    fclose(fp);
    if (rc != 0) { free(buf); return -1; }
    out->data = buf;
    out->size = t->raw_size;
    snprintf(out->name, sizeof(out->name), "%s", t->name);
    return 0;
}

int nm_routing_load(const NmMap *m, const char *name, NmFile *out,
                    const char *tmp_dir)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    return nm_toc_load(m, routing_toc_find(m, name), out, tmp_dir);
}

static const NmToc *address_toc_find(const NmMap *m, const char *name)
{
    if (!m || !m->address_toc) return NULL;
    for (int i = 0; i < m->n_address_toc; i++)
        if (strcmp(m->address_toc[i].name, name) == 0)
            return &m->address_toc[i];
    return NULL;
}

int nm_address_load(const NmMap *m, const char *name, NmFile *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    return nm_toc_load(m, address_toc_find(m, name), out, NULL);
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
        const NmToc *t = &m->disp_toc[i];
        /* 边界检查：zstd_offset/zstd_size 都应在文件长度内 */
        if ((size_t)t->zstd_offset > m->flen ||
            (size_t)t->zstd_offset + t->zstd_size > m->flen) return -1;

        /* 按需 fopen + fseek + fread zstd 帧到临时 buffer */
        FILE *fp = fopen(m->nm_path, "rb");
        if (!fp) return -1;
        uint8_t *src = malloc(t->zstd_size ? t->zstd_size : 1);
        if (!src) { fclose(fp); return -1; }
        int rd_ok = (fseek(fp, (long)t->zstd_offset, SEEK_SET) == 0 &&
                     fread(src, 1, t->zstd_size, fp) == t->zstd_size);
        fclose(fp);
        if (!rd_ok) { free(src); return -1; }

        /* TOC 显式标记原文存储（不再用"压缩后恰好等于原大小"启发式） */
        if (t->flags & 1u) {
            /* 原文：src 即 raw_sz 字节，直接交回 */
            *out_data = src;
            *out_size = t->raw_size;
            return 0;
        }
        /* zstd：帧大小来自 TOC，不再 findFrame */
        uint8_t *buf = malloc(t->raw_size ? t->raw_size : 1);
        if (!buf) { free(src); return -1; }
        size_t decomp_sz = ZSTD_decompress(buf, t->raw_size, src, t->zstd_size);
        free(src);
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
    free(m->routing_toc);
    m->routing_toc = NULL;
    m->n_routing_toc = 0;
    NM_FREE_FILES(m->contour, m->n_contour);
    m->contour = NULL;
    NM_FREE_FILES(m->address, m->n_address);
    m->address = NULL;
    free(m->address_toc);
    m->address_toc = NULL;
    m->n_address_toc = 0;
    #undef NM_FREE_FILES

    free(m->disp_toc);
    m->disp_toc = NULL;
    /* 整文件 mmap 已移除：m->mmap / m->mmap_sz 字段删除，不再 sk_munmap */

    /* 清理本次打开专用的临时目录。POSIX 上即使还有 NMBinFile 映射着
     * 这里的 payload 文件，unlink 也不会让映射失效（Windows 删不掉则
     * 留给系统临时目录清理），不会引入 SIGBUS。 */
    if (m->tmp_dir[0]) {
        sk_rmtree(m->tmp_dir);
        m->tmp_dir[0] = 0;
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

    const uint8_t *payload_src = buf + min_meta;
    size_t payload_len = buf_len - min_meta;
    uint8_t *inner = NULL;

    /* 2026-12-08：nmbin v3 的 payload 可带 NMBIN_FLAG_ZSTD（zstd 帧）。
     * nm_open 只解了 .nm 外层压缩；这里必须再解内层 payload，否则 mapset
     * 会把 zstd 帧头当节点记录读（eb 随机巨大 → 越界段错误）。 */
    if (h.flags & NMBIN_FLAG_ZSTD) {
        uint64_t want = h.payload_bytes;
        if (want == 0 || want > (uint64_t)SIZE_MAX) return -1;
        inner = malloc((size_t)want);
        if (!inner) return -1;
        size_t dres = ZSTD_decompress(inner, (size_t)want, buf + min_meta, payload_len);
        if (ZSTD_isError(dres) || dres != (size_t)want) {
            free(inner); return -1;
        }
        payload_src = inner;
        payload_len = (size_t)want;
        h.flags &= ~NMBIN_FLAG_ZSTD;   /* 交给下游的是已解压记录区 */
    }

    /* ★ nf 已是 mmap 且无内层 zstd：直接传递 mmap，零 copy */
    if (nf->mapped && !inner) {
        out->hdr        = h;
        out->data       = (uint8_t *)buf + min_meta;
        out->data_len   = payload_len;
        out->mapped     = 1;
        out->mmap_base  = nf->mmap_base;
        out->mapped_len = nf->mapped_len;
        nf->data = NULL;
        nf->mapped = 0;              /* 所有权已转移，防 nm_close 双重 unmap */
        nf->mmap_base = NULL;
        nf->mapped_len = 0;
        return 0;
    }

    /* ★ 按需加载路径：payload 写临时文件 + mmap */
    if (tmp_dir && payload_len > 0) {
        char tmppath[4096];
        snprintf(tmppath, sizeof(tmppath), "%s/nm_%s.payload",
                 tmp_dir, nf->name);
        FILE *tf = fopen(tmppath, "wb");
        if (tf) {
            fwrite(payload_src, 1, payload_len, tf);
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
                if (inner) free(inner);
                if (nf->mapped) {
                    sk_munmap(nf->mmap_base, nf->mapped_len);
                    nf->mapped = 0; nf->mmap_base = NULL; nf->mapped_len = 0;
                } else {
                    free(nf->data);
                }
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
    if (!payload) { free(inner); return -1; }
    memcpy(payload, payload_src, payload_len);

    out->hdr = h;
    out->data      = payload;
    out->data_len  = payload_len;
    out->mapped    = 0;
    out->mmap_base = NULL;

    if (inner) free(inner);
    if (nf->mapped) {
        sk_munmap(nf->mmap_base, nf->mapped_len);
        nf->mapped = 0; nf->mmap_base = NULL; nf->mapped_len = 0;
    } else {
        free(nf->data);
    }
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

    /* 复用 nm_wrap_to_nmbin 的解析：临时包一个 NmFile。
     * ★ 必须 memset 清零：nf.mapped/mmap_base/mapped_len 不初始化会读到栈上垃圾，
     *   导致 nm_wrap_to_nmbin_mmap 把 buffer 误判为 mmap，后续 nmbin_close
     *   拿垃圾指针去 sk_munmap → 崩溃。 */
    NmFile nf;
    memset(&nf, 0, sizeof(nf));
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
