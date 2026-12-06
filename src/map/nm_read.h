/* nm_read.h — 读取 .nm 单文件格式（skedaddle_nm_pack 产物）
 *
 * 格式（见 tools/nm_pack.c 注释）：
 *   Header 128B: magic/NMAP, version, nsec, bbox(w,e,s,n)
 *   Section 目录表 nsec × 32B: name[24], offset, size
 *   Section 数据：每 section 内 [nfiles(4B)][TOC(nfiles×8B)][文件名池][zstd 数据]
 *
 * 第一步只做：nm_open() + routing 段解压到内存。
 * disp/contour 段先不接（mapset.c 用旧 PBF 解码兜底）。
 */
#ifndef SK_NM_READ_H
#define SK_NM_READ_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 已解压的 section 文件（内存块，调用方负责 nm_close 释放） */
typedef struct {
    char     name[64];     /* 文件名，如 "nodes.bin" */
    uint8_t *data;         /* 解压后内存块（malloc） */
    uint32_t size;         /* 解压后字节数 */
} NmFile;

typedef struct {
    /* header */
    int32_t bbox_w, bbox_e, bbox_s, bbox_n;   /* e7 */

    /* routing 段解压后的文件列表 */
    NmFile *routing;       /* malloc 数组 */
    int     n_routing;

    /* 内部：mmap 句柄（nm_close 时释放） */
    void   *mmap;
    size_t  mmap_sz;
} NmMap;

/* 打开 .nm 文件，解压 routing 段。
 * 返回 0 成功，-1 失败（err 可写错误描述，可传 NULL）。 */
int  nm_open(const char *path, NmMap *out, char *err, size_t err_sz);

/* 关闭：释放所有内存块 + mmap */
void nm_close(NmMap *m);

/* 按名查找 routing 段文件（如 "nodes.bin"），找不到返回 NULL */
const NmFile *nm_routing_find(const NmMap *m, const char *name);

#ifdef __cplusplus
}
#endif
#endif
