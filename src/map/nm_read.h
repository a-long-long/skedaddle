/* nm_read.h — 读取 .nm 单文件格式（skedaddle_nm_pack 产物）
 *
 * 格式（见 tools/nm_pack.c 注释）：
 *   Header 128B: magic/NMAP, version, nsec, bbox(w,e,s,n)，header CRC32
 *   Section 目录表 nsec × 32B: name[24], offset（段内头）, size（含内部头）
 *   Section 内部：[nfiles][TOC nfiles×12B][文件名池][数据]
 *     TOC: path_off + raw_sz + zstd_sz（0=空文件，0xFFFFFFFF=未压缩原文）
 *
 * 段（按目录表查找，routing 必备，其余可选）：
 *   routing  热数据：nodes/edges/rev/lanes/restrictions —— 打开即全解压
 *   disp     冷数据：t_X_Y.* + names/tiles/edgelist/disp.idx —— 按需解压
 *   contour  等高线三件套 —— 打开即全解压
 *   address  地名库子集（places.db，同 places_auto.db schema 的省 bbox 子集，
 *            id 保持全国库全局唯一）—— 打开即解压，由 mapset 合并成一份
 *            可搜索/标注的内嵌库（.nm 分发自包含，不再依赖 sidecar）
 *
 * v3 起只认 version=3：v2 旧产物（无 CRC、TOC 无压缩大小）请用 nm_pack 重转。
 * 默认 nm_open() 仍把 routing 段全解压（工具/校验用）；交互前端用
 * nm_open_ex(..., NM_OPEN_LAZY_ROUTING) 只留 routing TOC，nodes/edges 等
 * 大文件由 nm_routing_load() 按省首次使用时解压（见 mapset 的 loaded 闸门）。
 * 2a：把 NmFile 包装成 NMBinFile 塞进 MapSrc。
 */
#ifndef SK_NM_READ_H
#define SK_NM_READ_H

#include <stdint.h>
#include <stddef.h>
#include "binfmt.h"   /* NMBinFile */

#ifdef __cplusplus
extern "C" {
#endif

/* nm_open_ex 标志：跳过 routing 全段解压，只保留 TOC 供按文件延迟解压 */
#define NM_OPEN_LAZY_ROUTING  0x1u
/* nm_open_ex 标志：address 段也只建 TOC。交互前端在缺少 sidecar 时才调用
 * nm_address_load() 逐省解压 places.db；sidecar 存在时完全不碰该段。
 * 默认 nm_open() 不带此标志，保持工具/校验的“全解压”语义。 */
#define NM_OPEN_LAZY_ADDRESS  0x2u

/* 已解压的 section 文件（内存块，调用方负责 nm_close 释放） */
typedef struct {
    char     name[64];     /* 文件名，如 "nodes.bin" */
    uint8_t *data;         /* 解压后内存块（malloc 或 mmap） */
    uint32_t size;         /* 解压后字节数 */
    int      mapped;       /* 1=data 是 mmap（nm_close 时 munmap）；0=malloc */
    void    *mmap_base;    /* mapped=1 时的 mmap 基址 */
    size_t   mapped_len;   /* mapped=1 时的映射长度 */
} NmFile;

/* disp 段 TOC 条目（不预解压，按需 nm_disp_decompress()） */
typedef struct {
    char     name[64];
    uint32_t zstd_offset;  /* 在 .nm 文件 mmap 中的偏移 */
    uint32_t zstd_size;    /* 存储字节数（zstd 帧或原文） */
    uint32_t raw_size;     /* 原始大小（解压后） */
    uint32_t flags;        /* bit0: 1=原文存储（v3 显式标记；v2 由启发式推断） */
} NmToc;

typedef struct {
    /* header */
    uint32_t version;                        /* 恒为 3（v2 已删除，旧产物须重转） */
    int32_t bbox_w, bbox_e, bbox_s, bbox_n;  /* e7 */

    /* routing 段解压后的文件列表（默认全部预解压；lazy 模式下为空） */
    NmFile *routing;       /* malloc 数组 */
    int     n_routing;

    /* lazy 模式：routing 段 TOC 常驻（只有名字/偏移/尺寸，KB 级），
     * 大文件由 nm_routing_load() 按需解压；不随 nm_close 之外的状态变化。 */
    NmToc  *routing_toc;
    int     n_routing_toc;

    /* contour 段解压后的文件列表（全部预解压到内存） */
    NmFile *contour;
    int     n_contour;

    /* address 段解压后的文件列表（目前至多 places.db；默认全部预解压到内存，
     * 由 mapset 合并成一份内嵌地名库。缺段 = 旧包/未带 --places，NULL）。
     * NM_OPEN_LAZY_ADDRESS 时此数组为空，改用 address_toc + nm_address_load()。 */
    NmFile *address;
    int     n_address;

    /* lazy address：只保留 TOC（KB 级），places.db 由 nm_address_load() 按需解压 */
    NmToc  *address_toc;
    int     n_address_toc;

    /* disp 段 TOC（不预解压，按需解压） */
    NmToc  *disp_toc;
    int     n_disp;

    /* 内部：.nm 文件路径（按需 fopen/fseek/fread 读段，不再整文件 mmap） */
    char    nm_path[4096];
    size_t  flen;            /* 文件总大小（fseek 用） */
    /* 本次打开专用的临时目录：多省 .nm 同时加载时，payload 临时文件
     * 不能共用 /tmp/nm_nodes.bin.payload（后开的省会截断先开省的 mmap
     * → SIGBUS）。nm_open 建唯一子目录，nm_close 递归清理。 */
    char    tmp_dir[4096];
} NmMap;

/* 打开 .nm 文件。flags=0 解压 routing 全段（兼容旧工具）；
 * NM_OPEN_LAZY_ROUTING 只保留 TOC，后续按需 nm_routing_load()。
 * 返回 0 成功，-1 失败（err 可写错误描述，可传 NULL）。 */
int  nm_open_ex(const char *path, NmMap *out, unsigned flags,
                char *err, size_t err_sz);
int  nm_open(const char *path, NmMap *out, char *err, size_t err_sz);

/* 关闭：释放所有内存块 + mmap */
void nm_close(NmMap *m);

/* lazy 模式：按名只读 routing 文件头（NAVMIN header 128B，不解压 payload），
 * 取 rec_count/rec_size/flags 等元数据；返回 0 成功。 */
int  nm_routing_header(const NmMap *m, const char *name, NMBinHeader *hdr);

/* lazy 模式：按名解压一个 routing 文件成 NmFile（不转移给 NMBinFile）。
 * tmp_dir=NULL 时用 m->tmp_dir；调用方负责 nm_wrap_to_nmbin[_mmap] 或
 * 手工释放 nf.data / nf.mmap_base。返回 0 成功。 */
int  nm_routing_load(const NmMap *m, const char *name, NmFile *out,
                     const char *tmp_dir);

/* 按名查找 routing 段文件（如 "nodes.bin"），找不到返回 NULL */
const NmFile *nm_routing_find(const NmMap *m, const char *name);

/* 2a-1：disp 段按需解压（不预解压，调用方用完 free(*out_data)）
 * 按文件名（如 "t_123_456.areas"）找 TOC 条目并解压。
 * 返回 0 成功，-1 找不到或解压失败。 */
int  nm_disp_decompress(const NmMap *m, const char *name,
                          uint8_t **out_data, uint32_t *out_size);

/* 2a-1：按名查找 contour 段文件 */
const NmFile *nm_contour_find(const NmMap *m, const char *name);

/* 按名查找 address 段文件（如 "places.db"），找不到返回 NULL。
 * 仅非 lazy 模式有效；lazy 模式请用 nm_address_load()。 */
const NmFile *nm_address_find(const NmMap *m, const char *name);

/* lazy address：按名解压一个 address 文件成 NmFile（调用方释放 data/mmap）。
 * tmp_dir 使用 m->tmp_dir；大文件同样走临时文件 + mmap，避免整块 malloc 峰值。 */
int  nm_address_load(const NmMap *m, const char *name, NmFile *out);

/* 2a：把 NmFile 内存块包装成 NMBinFile（mapped=0, malloc 模式）
 * rec_size: 每条记录字节数（nodes=20, edges=18, osm_ids=8）
 * 所有权转移：nf->data 接管给 NMBinFile.data，nf->data 置 NULL。
 * 返回 0 成功 */
int  nm_wrap_to_nmbin(NmFile *nf, uint32_t kind, uint32_t rec_size,
                       NMBinFile *out);

/* 4：按需加载版——tmp_dir 非 NULL 时 payload 写临时文件并 mmap，
 * OS 自动换页。tmp_dir=NULL 退回老 malloc 行为。 */
int  nm_wrap_to_nmbin_mmap(NmFile *nf, uint32_t kind, uint32_t rec_size,
                            const char *tmp_dir, NMBinFile *out);

/* 2b：从 disp 段按需解压一个 tile 文件并包装成 NMBinFile。
 * name: 如 "t_123_456.areas" / "disp.idx"
 * 解压后 buffer 含完整 NAVMBIN header，本函数解析 header + 跳过 512B 元数据区，
 * copy 记录区到新 malloc 给 out->data（mapped=0）。
 * 返回 0 成功，-1 找不到/解压失败/不是 NMBin 格式。
 * 调用方用 nmbin_close(out) 释放（会 free out->data）。 */
int  nm_disp_load_nmbin(const NmMap *m, const char *name, NMBinFile *out);

#ifdef __cplusplus
}
#endif
#endif
