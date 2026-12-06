/* nm_read_test.c — 验证 nm_open() 能正确解压 routing 段 */
#include "../src/map/nm_read.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "用法: %s <xxx.nm>\n", argv[0]); return 1; }
    char err[256] = {0};
    NmMap m;
    if (nm_open(argv[1], &m, err, sizeof(err)) != 0) {
        fprintf(stderr, "nm_open 失败: %s\n", err); return 1;
    }
    printf("bbox: w=%d e=%d s=%d n=%d (e7)\n", m.bbox_w, m.bbox_e, m.bbox_s, m.bbox_n);
    printf("routing 文件数: %d\n", m.n_routing);
    for (int i = 0; i < m.n_routing; i++)
        printf("  %-20s %u 字节\n", m.routing[i].name, m.routing[i].size);

    /* 2a-1: contour 段 */
    printf("contour 文件数: %d\n", m.n_contour);
    for (int i = 0; i < m.n_contour; i++)
        printf("  %-20s %u 字节\n", m.contour[i].name, m.contour[i].size);

    /* 2a-1: disp TOC */
    printf("disp TOC 条数: %d\n", m.n_disp);
    if (m.n_disp > 0) {
        printf("  前 3 条:\n");
        for (int i = 0; i < m.n_disp && i < 3; i++)
            printf("    %-25s raw=%u zstd=%u off=%u\n",
                   m.disp_toc[i].name, m.disp_toc[i].raw_size,
                   m.disp_toc[i].zstd_size, m.disp_toc[i].zstd_offset);
    }

    /* 测一次 disp 按需解压 */
    uint8_t *ddata = NULL; uint32_t dsz = 0;
    if (m.n_disp > 0 && nm_disp_decompress(&m, m.disp_toc[0].name, &ddata, &dsz) == 0) {
        printf("✓ disp 解压 '%s' → %u 字节\n", m.disp_toc[0].name, dsz);
        free(ddata);
    } else {
        printf("✗ disp 解压失败\n");
    }

    /* 找 nodes.bin 验证 */
    const NmFile *nodes = nm_routing_find(&m, "nodes.bin");
    if (nodes) printf("✓ nodes.bin 找到: %u 字节\n", nodes->size);
    else      printf("✗ nodes.bin 未找到\n");

    nm_close(&m);
    return 0;
}
