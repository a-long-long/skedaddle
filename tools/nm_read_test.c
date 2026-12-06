/* nm_read_test.c — 验证 nm_open() 能正确解压 routing 段 */
#include "../src/map/nm_read.h"
#include <stdio.h>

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

    /* 找 nodes.bin 验证 */
    const NmFile *nodes = nm_routing_find(&m, "nodes.bin");
    if (nodes) printf("✓ nodes.bin 找到: %u 字节\n", nodes->size);
    else      printf("✗ nodes.bin 未找到\n");

    nm_close(&m);
    return 0;
}
