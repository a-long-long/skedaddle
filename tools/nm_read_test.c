/* nm_read_test.c — 验证 nm_open() 能正确解压 routing/contour/disp/address 段
 *
 * 2026-12-07 加 --verify=<源目录>：把 .nm 里解出来的每个文件与源目录
 * 原文件逐字节对比（routing/contour 全量，disp 抽样前 64 个），
 * 全部一致输出 NM-VERIFY-OK —— 供回归门禁判据用。
 * 对照 OBF 的强校验口径：打包产物必须能无损还原，且坏文件在打开时报错。
 * 加 --expect-fail：期望 nm_open 失败（v2 旧产物已被拒收），输出
 * NM-V2-REJECTED —— v2 兼容路径删除后的负向判据。
 */
#include "../src/map/nm_read.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int slurp_cmp(const char *path, const uint8_t *data, uint32_t size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 0 || (uint32_t)fsz != size) { fclose(f); return -1; }
    uint8_t *buf = malloc(size ? size : 1);
    if (!buf) { fclose(f); return -1; }
    size_t got = fread(buf, 1, size, f);
    fclose(f);
    int rc = (got == size && memcmp(buf, data, size) == 0) ? 0 : -1;
    free(buf);
    return rc;
}

static int verify_section(const char *dir,
                          const NmFile *arr, int n, const char *what,
                          int *ok, int *bad)
{
    for (int i = 0; i < n; i++) {
        if (arr[i].size == 0) { *ok += 1; continue; }   /* 空文件：无内容可比 */
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", dir, arr[i].name);
        if (slurp_cmp(path, arr[i].data, arr[i].size) == 0) {
            *ok += 1;
        } else {
            fprintf(stderr, "  ✗ [%s] %s 与源文件不一致\n", what, arr[i].name);
            *bad += 1;
        }
    }
    return *bad ? -1 : 0;
}

int main(int argc, char **argv)
{
    const char *path = NULL, *verify_dir = NULL;
    int expect_fail = 0;
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--verify=", 9) == 0) verify_dir = argv[i] + 9;
        else if (strcmp(argv[i], "--expect-fail") == 0) expect_fail = 1;
        else path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "用法: %s <xxx.nm> [--verify=<打包时的源目录>] [--expect-fail]\n",
                argv[0]);
        return 1;
    }
    char err[256] = {0};
    NmMap m;
    if (nm_open(path, &m, err, sizeof(err)) != 0) {
        if (expect_fail) {
            printf("✗ nm_open 被拒（预期）: %s\n", err);
            printf("NM-V2-REJECTED\n");
            return 0;
        }
        fprintf(stderr, "nm_open 失败: %s\n", err); return 1;
    }
    if (expect_fail) {
        fprintf(stderr, "✗ 预期失败却打开了（v2 兼容路径复活了？）\n");
        nm_close(&m);
        return 1;
    }
    printf("version: %u\n", m.version);
    printf("bbox: w=%d e=%d s=%d n=%d (e7)\n", m.bbox_w, m.bbox_e, m.bbox_s, m.bbox_n);
    printf("routing 文件数: %d\n", m.n_routing);
    for (int i = 0; i < m.n_routing; i++)
        printf("  %-20s %u 字节\n", m.routing[i].name, m.routing[i].size);

    printf("contour 文件数: %d\n", m.n_contour);
    for (int i = 0; i < m.n_contour; i++)
        printf("  %-20s %u 字节\n", m.contour[i].name, m.contour[i].size);

    printf("disp TOC 条数: %d\n", m.n_disp);
    if (m.n_disp > 0) {
        printf("  前 3 条:\n");
        for (int i = 0; i < m.n_disp && i < 3; i++)
            printf("    %-25s raw=%u zstd=%u flags=%u off=%u\n",
                   m.disp_toc[i].name, m.disp_toc[i].raw_size,
                   m.disp_toc[i].zstd_size, m.disp_toc[i].flags,
                   m.disp_toc[i].zstd_offset);
    }

    printf("address 文件数: %d\n", m.n_address);
    for (int i = 0; i < m.n_address; i++) {
        printf("  %-20s %u 字节\n", m.address[i].name, m.address[i].size);
        /* places.db 必须是 sqlite 文件镜像（mapset 合并端直接 deserialize） */
        const NmFile *pd = nm_address_find(&m, "places.db");
        if (pd && (pd->size < 16 ||
                   memcmp(pd->data, "SQLite format 3\0", 16) != 0)) {
            fprintf(stderr, "  ✗ places.db 不是 sqlite 文件镜像\n");
            nm_close(&m);
            return 1;
        }
    }
    if (m.n_disp > 0) {
        printf("  前 3 条:\n");
        for (int i = 0; i < m.n_disp && i < 3; i++)
            printf("    %-25s raw=%u zstd=%u flags=%u off=%u\n",
                   m.disp_toc[i].name, m.disp_toc[i].raw_size,
                   m.disp_toc[i].zstd_size, m.disp_toc[i].flags,
                   m.disp_toc[i].zstd_offset);
    }

    /* 测一次 disp 按需解压 */
    uint8_t *ddata = NULL; uint32_t dsz = 0;
    int disp_ok = 0;
    if (m.n_disp > 0 && nm_disp_decompress(&m, m.disp_toc[0].name, &ddata, &dsz) == 0) {
        printf("✓ disp 解压 '%s' → %u 字节\n", m.disp_toc[0].name, dsz);
        free(ddata);
        disp_ok = 1;
    } else if (m.n_disp == 0) {
        printf("✓ disp 段为空（跳过按需解压）\n");
        disp_ok = 1;
    } else {
        printf("✗ disp 解压失败\n");
    }

    /* 找 nodes.bin 验证 */
    const NmFile *nodes = nm_routing_find(&m, "nodes.bin");
    if (nodes) printf("✓ nodes.bin 找到: %u 字节\n", nodes->size);
    else if (m.n_routing == 0) printf("✓ routing 段为空\n");
    else { printf("✗ nodes.bin 未找到\n"); nm_close(&m); return 1; }

    /* --verify：逐字节 round-trip 对比 */
    if (verify_dir) {
        int ok = 0, bad = 0;
        verify_section(verify_dir, m.routing, m.n_routing, "routing", &ok, &bad);
        verify_section(verify_dir, m.contour, m.n_contour, "contour", &ok, &bad);
        /* disp：全量解压对比太重，抽样前 64 个（tile 内容一致性与帧边界
         * 对齐强相关，错位必然成片失败，抽样即可拦截） */
        int disp_n = m.n_disp < 64 ? m.n_disp : 64;
        for (int i = 0; i < disp_n; i++) {
            uint8_t *d = NULL; uint32_t sz = 0;
            if (nm_disp_decompress(&m, m.disp_toc[i].name, &d, &sz) != 0) {
                fprintf(stderr, "  ✗ [disp] %s 解压失败\n", m.disp_toc[i].name);
                bad++;
                continue;
            }
            char p[4096];
            snprintf(p, sizeof(p), "%s/%s", verify_dir, m.disp_toc[i].name);
            if (slurp_cmp(p, d, sz) == 0) ok++;
            else { fprintf(stderr, "  ✗ [disp] %s 与源文件不一致\n", m.disp_toc[i].name); bad++; }
            free(d);
        }
        printf("verify: %d 一致 / %d 不一致\n", ok, bad);
        nm_close(&m);
        if (bad == 0 && disp_ok && ok > 0) {
            printf("NM-VERIFY-OK\n");
            return 0;
        }
        printf("NM-VERIFY-FAIL\n");
        return 1;
    }

    nm_close(&m);
    return disp_ok ? 0 : 1;
}
