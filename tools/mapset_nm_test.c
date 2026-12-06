/* mapset_nm_test.c — 验证 mapset_load() 能直接加载 .nm 文件
 * 用法: skedaddle_mapset_nm_test <xxx.nm>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "map/mapset.h"

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "用法: %s <xxx.nm>\n", argv[0]); return 1; }

    MapSet ms;
    memset(&ms, 0, sizeof(ms));
    if (mapset_load(&ms, argv[1]) != 0) {
        fprintf(stderr, "mapset_load(%s) 失败\n", argv[1]);
        return 1;
    }

    printf("加载省数: %d\n", ms.n);
    for (int i = 0; i < ms.n; i++) {
        const MapSrc *s = &ms.srcs[i];
        printf("  [%d] %-12s nodes=%llu edges=%llu restr=%d lanes=%d contour=%d disp=%d\n",
               i, s->name,
               (unsigned long long)s->nodes.hdr.rec_count,
               (unsigned long long)s->edges.hdr.rec_count,
               s->has_restr, s->has_lanes, s->has_contours, s->has_disp_tiles);
        printf("       bbox: s=%d w=%d n=%d e=%d\n",
               s->bbox[0], s->bbox[1], s->bbox[2], s->bbox[3]);
        printf("       nm=%s (routing=%d disp=%d contour=%d)\n",
               s->nm ? "yes" : "no",
               s->nm ? s->nm->n_routing : 0,
               s->nm ? s->nm->n_disp : 0,
               s->nm ? s->nm->n_contour : 0);
    }
    printf("全局 bbox: s=%d w=%d n=%d e=%d\n",
           ms.bbox[0], ms.bbox[1], ms.bbox[2], ms.bbox[3]);

    /* 抽查第一个节点的坐标（验证 nodes.data 可用） */
    if (ms.n > 0 && ms.srcs[0].nodes.data) {
        const uint8_t *nd = ms.srcs[0].nodes.data;
        int32_t lat = *(const int32_t *)(nd + 0);
        int32_t lon = *(const int32_t *)(nd + 4);
        printf("首节点: lat=%.7f lon=%.7f (e7: %d %d)\n",
               lat / 1e7, lon / 1e7, lat, lon);
    }

    /* 2b：调 mapset_set_view 触发 disp tile 按需解压 */
    printf("--- 调 mapset_set_view（北京视口） ---\n");
    int32_t vb[4] = { 395000000, 1160000000, 405000000, 1170000000 };  /* s w n e */
    mapset_set_view(&ms, vb);
    printf("set_view 后:\n");
    for (int i = 0; i < ms.n; i++) {
        const MapSrc *s = &ms.srcs[i];
        printf("  [%d] %s has_disp_tiles=%d has_features=%d areas=%llu lines=%llu polyrefs=%llu\n",
               i, s->name, s->has_disp_tiles, s->has_features,
               (unsigned long long)s->areas.hdr.rec_count,
               (unsigned long long)s->lines.hdr.rec_count,
               (unsigned long long)s->polyrefs.hdr.rec_count);
    }

    mapset_free(&ms);
    printf("✓ mapset_free 完成\n");
    return 0;
}
