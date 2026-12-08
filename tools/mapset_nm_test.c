/* mapset_nm_test.c — 验证 mapset_load() 能直接加载 .nm 文件
 * 用法: skedaddle_mapset_nm_test <xxx.nm>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sqlite3.h>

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

    /* .nm 现在按省 lazy：load 只取元数据，这里显式解开所有省再做原有断言。
     * preload_all 不再自行改 pin，测试期间先钉住，避免 set_view 把省卸掉。 */
    mapset_routing_pin(&ms);
    mapset_preload_all(&ms);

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
               s->nm ? s->nm->n_routing_toc : 0,
               s->nm ? s->nm->n_disp : 0,
               s->nm ? s->nm->n_contour : 0);
    }
    printf("全局 bbox: s=%d w=%d n=%d e=%d\n",
           ms.bbox[0], ms.bbox[1], ms.bbox[2], ms.bbox[3]);

    /* address 段：内嵌地名库合并 + 真实 SQL 抽查（place/gram/alarm 都要能查）
     * 打包端 nm_pack --places 抽子库、读取端合并镜像，两端任何一步坏了这里红。 */
    {
        uint32_t img_len = 0;
        const uint8_t *img = mapset_addr_image(&ms, &img_len);
        if (!img) {
            printf("NM-ADDR-NONE（无 address 段：旧包或未带 --places）\n");
        } else {
            sqlite3 *db = (sqlite3 *)mapset_addr_open_image(img, img_len);
            if (!db) {
                fprintf(stderr, "✗ 内嵌地名库镜像开不了（sqlite 太老或镜像坏）\n");
                mapset_free(&ms);
                return 1;
            }
            long long np = -1, ng = -1, na = -1;
            sqlite3_stmt *st;
            const char *sql[3] = { "SELECT COUNT(*) FROM place",
                                   "SELECT COUNT(*) FROM gram",
                                   "SELECT COUNT(*) FROM alarm" };
            long long *dst[3] = { &np, &ng, &na };
            for (int i = 0; i < 3; i++) {
                if (sqlite3_prepare_v2(db, sql[i], -1, &st, NULL) == SQLITE_OK &&
                    sqlite3_step(st) == SQLITE_ROW)
                    *dst[i] = sqlite3_column_int64(st, 0);
                sqlite3_finalize(st);
            }
            /* gram ↔ place 联通性：随便取一条 gram 必须能 join 回 place */
            int join_ok = 0;
            if (sqlite3_prepare_v2(db,
                    "SELECT COUNT(*) FROM gram g JOIN place p ON p.id=g.place_id",
                    -1, &st, NULL) == SQLITE_OK &&
                sqlite3_step(st) == SQLITE_ROW)
                join_ok = sqlite3_column_int64(st, 0) > 0;
            sqlite3_finalize(st);
            sqlite3_close(db);
            printf("内嵌地名库: place=%lld gram=%lld alarm=%lld gram_join=%d\n",
                   np, ng, na, join_ok);
            /* 空地名库是合法降级（如用澳门库抽 beijing bbox）——warn 不失败。
             * 只在「有记录但 gram↔place join 不通」时报错（schema 损坏特征）。 */
            if (np > 0 && ng > 0 && !join_ok) {
                fprintf(stderr, "✗ 内嵌地名库 schema 损坏（gram 无法 join place）\n");
                mapset_free(&ms);
                return 1;
            }
            printf(np > 0 ? "NM-ADDR-OK\n" : "NM-ADDR-EMPTY（合法降级）\n");
        }
    }

    /* 抽查第一个节点的坐标（验证 nodes.data 可用） */
    uint32_t first_to = 0;   /* 首个有出边节点的首条出边目标 */
    uint32_t from_node = 0;
    int have_edge = 0;
    if (ms.n > 0 && ms.srcs[0].nodes.data) {
        const MapSrc *s = &ms.srcs[0];
        const uint8_t *nd = s->nodes.data;
        int32_t lat = *(const int32_t *)(nd + 0);
        int32_t lon = *(const int32_t *)(nd + 4);
        uint32_t eb = *(const uint32_t *)(nd + 8);
        uint16_t ec = *(const uint16_t *)(nd + 12);
        printf("首节点: lat=%.7f lon=%.7f edge_begin=%u edge_count=%u\n",
               lat / 1e7, lon / 1e7, eb, ec);
        /* node0 在省界/孤立点上常常 edge_count=0（每省数据不同），
         * 扫描到第一个真正有出边的节点再做路由断言。 */
        if (s->edges.data && s->nodes.hdr.rec_count > 0) {
            uint64_t nrec = s->nodes.hdr.rec_count;
            uint32_t nrs = s->nodes.hdr.rec_size ? s->nodes.hdr.rec_size : 20;
            for (uint64_t i = 0; i < nrec; i++) {
                const uint8_t *p = s->nodes.data + (size_t)i * nrs;
                uint32_t ebi = *(const uint32_t *)(p + 8);
                uint16_t eci = *(const uint16_t *)(p + 12);
                if (eci == 0 || (uint64_t)ebi + eci > s->edges.hdr.rec_count)
                    continue;
                const uint8_t *er = s->edges.data + (size_t)ebi * 18;
                uint32_t to = *(const uint32_t *)(er + 0);
                uint32_t dist = *(const uint32_t *)(er + 4);
                if (to == (uint32_t)i) continue;   /* 自环不能做距离断言 */
                from_node = (uint32_t)i;
                first_to  = to;
                have_edge = 1;
                printf("首个有出边节点: node%llu edge_begin=%u edge_count=%u\n",
                       (unsigned long long)i, ebi, eci);
                printf("  首出边: to=%u dist_cm=%u\n", to, dist);
                break;
            }
            if (!have_edge) printf("  (全图找不到有出边的节点)\n");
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

    /* 2b：调 mapset_set_view 触发 disp tile 按需解压。
     * 视口必须落在被测省内：视口外的省会被卸载 routing，后续一跳路由断言
     * 会因 rec_count=0 直接失败（以前只测北京，硬编码北京视口没暴露）。 */
    printf("--- 调 mapset_set_view（省内视口） ---\n");
    int32_t vb[4] = { ms.srcs[0].bbox[0], ms.srcs[0].bbox[1],
                      ms.srcs[0].bbox[2], ms.srcs[0].bbox[3] };  /* s w n e */
    mapset_set_view(&ms, vb);
    /* 测试 pin 只保护这次 set_view；后面的 Router 会自己 pin。 */
    mapset_routing_unpin(&ms);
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
        printf("  [%d] has_tiles=%d tiles.rec=%llu edgelist.rec=%llu nm_rev=%p len=%u mapped=%d\n",
               i, s->has_tiles,
               (unsigned long long)s->tiles.hdr.rec_count,
               (unsigned long long)s->edgelist.hdr.rec_count,
               s->nm_rev_file.data, s->nm_rev_file.size,
               s->nm_rev_file.mapped);
    }
    int route_fail = 0;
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

            /* 验证路由引擎：首个有出边节点 → 它的首出边邻居（真实一跳）。
             * 原硬编码目标会随数据漂移成不可达：plan 跑完一遍全图松弛才返回
             * rc=-1，却因为没人断言 ok 而"绿着"。 */
            if (!have_edge) {
                fprintf(stderr, "✗ 路由断言失败：找不到有出边的节点\n");
                route_fail = 1;
            } else {
                RouteResult rr;
                RNode from = { 0, from_node };
                RNode to = { 0, first_to };
                int prc = router_plan(r, from, to, &rr);
                printf("路由引擎验证: plan(node%u→node%u) rc=%d ok=%d",
                       from.node, to.node, prc, rr.ok);
                if (rr.ok) printf("  %.1f 米 / %u 点", rr.total_m, rr.n);
                printf("\n");
                if (prc != 0 || !rr.ok || rr.total_m <= 0) {
                    fprintf(stderr, "✗ 路由断言失败：首出边一跳应可达且距离>0\n");
                    route_fail = 1;
                }
                route_result_free(&rr);
            }
            router_destroy(r);
        } else {
            fprintf(stderr, "✗ router_create 失败\n");
            route_fail = 1;
        }
    }

    /* P1-2：Router 销毁后 routing_refs 应归零，set_view 离开视口必须能
     * 真正卸掉 .nm routing。卸不掉说明 pin 泄漏，浏览内存会永久停在高位。 */
    {
        int32_t far_vb[4] = { 0, 0, 10000000, 10000000 };  /* 远离被测省 */
        mapset_set_view(&ms, far_vb);
        if (ms.n > 0 && ms.srcs[0].loaded) {
            fprintf(stderr, "✗ P1-2 卸载断言失败：Router 销毁后 set_view 未能卸载 %s\n",
                    ms.srcs[0].name);
            route_fail = 1;
        } else {
            printf("✓ P1-2 Router 销毁后 .nm routing 可被 set_view 卸载\n");
            /* 卸载后重新进视口 + 再建 Router：验证 rev/nodes 的 mmap 所有权
             * 转移没有留下双重释放或悬垂指针。 */
            mapset_set_view(&ms, vb);
            if (!ms.srcs[0].loaded) {
                fprintf(stderr, "✗ P1-2 重载断言失败：set_view 回到省内未重新解压\n");
                route_fail = 1;
            } else {
                RouteOpts opts2 = { .bidir = 0 };
                Router *r2 = router_create(&ms, &opts2);
                if (!r2) {
                    fprintf(stderr, "✗ P1-2 重载后 router_create 失败\n");
                    route_fail = 1;
                } else {
                    if (have_edge) {
                        RouteResult rr2;
                        RNode from = { 0, from_node };
                        RNode to = { 0, first_to };
                        int prc2 = router_plan(r2, from, to, &rr2);
                        if (prc2 != 0 || !rr2.ok || rr2.total_m <= 0) {
                            fprintf(stderr, "✗ P1-2 重载后一跳路由失败\n");
                            route_fail = 1;
                        }
                        route_result_free(&rr2);
                    }
                    printf("✓ P1-2 卸载后重载 + Router 重建成功\n");
                    router_destroy(r2);
                }
            }
        }
    }

    mapset_free(&ms);
    printf("✓ mapset_free 完成\n");
    return route_fail ? 1 : 0;
}
