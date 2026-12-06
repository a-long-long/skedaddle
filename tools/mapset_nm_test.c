/* mapset_nm_test.c — 验证 mapset_load() 能直接加载 .nm 文件
 * 用法: skedaddle_mapset_nm_test <xxx.nm>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "map/mapset.h"
#include "route/route.h"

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
        const MapSrc *s = &ms.srcs[0];
        const uint8_t *nd = s->nodes.data;
        int32_t lat = *(const int32_t *)(nd + 0);
        int32_t lon = *(const int32_t *)(nd + 4);
        uint32_t eb = *(const uint32_t *)(nd + 8);
        uint16_t ec = *(const uint16_t *)(nd + 12);
        printf("首节点: lat=%.7f lon=%.7f edge_begin=%u edge_count=%u\n",
               lat / 1e7, lon / 1e7, eb, ec);
        /* 抽查首条出边 EF_TO */
        if (ec > 0 && s->edges.data) {
            const uint8_t *er = s->edges.data + eb * 18;
            uint32_t to = *(const uint32_t *)(er + 0);
            uint32_t dist = *(const uint32_t *)(er + 4);
            printf("  首出边: to=%u dist_cm=%u\n", to, dist);
        }
        /* 抽查 tiles 网格参数 */
        if (s->tiles.data) {
            const uint8_t *td = s->tiles.data;
            uint32_t minx = *(const uint32_t *)(td + 0);
            uint32_t miny = *(const uint32_t *)(td + 4);
            uint32_t nx   = *(const uint32_t *)(td + 8);
            uint32_t ny   = *(const uint32_t *)(td + 12);
            printf("tiles: minx=%u miny=%u nx=%u ny=%u rec=%llu\n",
                   minx, miny, nx, ny,
                   (unsigned long long)s->tiles.hdr.rec_count);
            /* 首 tile 记录（offset = (2 + 0*ny + 0) * 8 = 16） */
            const uint8_t *t0 = td + 16;
            uint32_t eoff = *(const uint32_t *)(t0 + 0);
            uint32_t ecnt = *(const uint32_t *)(t0 + 4);
            printf("  tile[0]: edge_off=%u edge_cnt=%u\n", eoff, ecnt);
        }
        /* 抽查 edgelist 首条（XL2: lat/lon/lat/lon/flags/cls/pad/edge/node） */
        if (s->edgelist.data) {
            const uint8_t *xl = s->edgelist.data;
            int32_t flat = *(const int32_t *)(xl + 0);
            int32_t flon = *(const int32_t *)(xl + 4);
            uint32_t edge_idx = *(const uint32_t *)(xl + 20);
            uint32_t node_idx = *(const uint32_t *)(xl + 24);
            printf("edgelist 首条: lat=%.5f lon=%.5f edge=%u node=%u (rec=%llu)\n",
                   flat / 1e7, flon / 1e7, edge_idx, node_idx,
                   (unsigned long long)s->edgelist.hdr.rec_count);
        }
    }

    /* 2d：验证路名池 / 车道名池解析 */
    for (int i = 0; i < ms.n; i++) {
        const MapSrc *s = &ms.srcs[i];
        printf("路名池 np: ready=%d n=%u", s->np.ready, s->np.n);
        if (s->np.ready) {
            /* 找第一个非空名 */
            for (uint32_t k = 0; k < s->np.n; k++) {
                if (s->np.blob[s->np.off[k]] != '\0') {
                    printf(" 首名(k=%u): '%s'", k, s->np.blob + s->np.off[k]);
                    break;
                }
            }
        }
        printf("\n");
        printf("车道名池 lnp: ready=%d n=%u", s->lnp.ready, s->lnp.n);
        if (s->lnp.ready) {
            for (uint32_t k = 0; k < s->lnp.n; k++) {
                if (s->lnp.blob[s->lnp.off[k]] != '\0') {
                    printf(" 首名(k=%u): '%s'", k, s->lnp.blob + s->lnp.off[k]);
                    break;
                }
            }
        }
        printf("\n");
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

    /* 2c：验证 contour 段数据（等高线渲染三件套） */
    if (s->has_contours) {
        printf("       contour: lines=%llu pts=%llu polyrefs=%llu\n",
               (unsigned long long)s->contours.hdr.rec_count,
               (unsigned long long)s->contour_pts.hdr.rec_count,
               (unsigned long long)s->contour_polyrefs.hdr.rec_count);
        /* 遍历所有等高线记录，验证 ref_off+ref_cnt <= polyrefs 总数（渲染层不越界） */
        uint64_t nc = s->contours.hdr.rec_count;
        uint64_t np = s->contour_polyrefs.hdr.rec_count;
        uint64_t max_end = 0;
        int bad = 0;
        if (s->contours.data && s->contours.hdr.rec_size == 24) {
            for (uint64_t i = 0; i < nc; i++) {
                const uint8_t *cr = s->contours.data + i * 24;
                uint32_t off = (uint32_t)cr[8]  | ((uint32_t)cr[9]<<8) | ((uint32_t)cr[10]<<16) | ((uint32_t)cr[11]<<24);
                uint32_t cnt = (uint32_t)cr[12] | ((uint32_t)cr[13]<<8) | ((uint32_t)cr[14]<<16) | ((uint32_t)cr[15]<<24);
                uint64_t end = (uint64_t)off + cnt;
                if (end > max_end) max_end = end;
                if (end > np) bad++;
            }
        }
        printf("       contour 遍历: max_end=%llu / polyrefs=%llu 越界=%d\n",
               (unsigned long long)max_end, (unsigned long long)np, bad);
        /* 抽查首条等高线记录的 ref_off/ref_cnt/class（渲染层实际用的字段） */
        if (s->contours.data && nc > 0) {
            const uint8_t *cr = s->contours.data;
            uint32_t off = (uint32_t)cr[8]  | ((uint32_t)cr[9]<<8) | ((uint32_t)cr[10]<<16) | ((uint32_t)cr[11]<<24);
            uint32_t cnt = (uint32_t)cr[12] | ((uint32_t)cr[13]<<8) | ((uint32_t)cr[14]<<16) | ((uint32_t)cr[15]<<24);
            uint8_t cls = cr[16];
            printf("       首等高线: ref_off=%u ref_cnt=%u class=%u\n", off, cnt, cls);
        }
    } else {
        printf("       contour: 无\n");
    }
    }

    /* 2e：路由搜索（验证 rev_build_mem 在 .nm 模式正确构建） */
    printf("--- 路由搜索（北京内两点） ---\n");
    for (int i = 0; i < ms.n; i++) {
        const MapSrc *s = &ms.srcs[i];
        printf("  [%d] has_tiles=%d tiles.rec=%llu edgelist.rec=%llu nm_rev_buf=%p len=%u\n",
               i, s->has_tiles,
               (unsigned long long)s->tiles.hdr.rec_count,
               (unsigned long long)s->edgelist.hdr.rec_count,
               s->nm_rev_buf, s->nm_rev_buf_len);
    }
    {
        RouteOpts opts = { .bidir = 0 };
        Router *r = router_create(&ms, &opts);
        if (r) {
            /* 打印起点/终点吸附候选列表 */
            RNode A[8], B[8];
            double DA[8], DB[8];
            int na = router_nearest_k(r, 39.9060, 116.3889, A, 8, DA);
            int nb = router_nearest_k(r, 39.8652, 116.3786, B, 8, DB);
            printf("吸附起点候选(%d): ", na);
            for (int i = 0; i < na && i < 8; i++)
                printf("[%u/%u %.0fm] ", A[i].prov, A[i].node, DA[i]);
            printf("\n吸附终点候选(%d): ", nb);
            for (int i = 0; i < nb && i < 8; i++)
                printf("[%u/%u %.0fm] ", B[i].prov, B[i].node, DB[i]);
            printf("\n");

            /* 验证路由引擎：node0→node1484006（首节点出边 to）连通 */
            RouteResult rr;
            RNode from = { 0, 0 };
            RNode to = { 0, 1484006 };
            int prc = router_plan(r, from, to, &rr);
            printf("路由引擎验证: plan(node0→node1484006) rc=%d ok=%d", prc, rr.ok);
            if (rr.ok) printf("  %.1f 米 / %u 点", rr.total_m, rr.n);
            printf("\n");
            route_result_free(&rr);
            router_destroy(r);
        } else {
            printf("router_create 失败\n");
        }
    }

    mapset_free(&ms);
    printf("✓ mapset_free 完成\n");
    return 0;
}
