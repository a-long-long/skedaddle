# -*- coding: utf-8 -*-
"""把阿里云 DataV GeoAtlas 的省级边界 GeoJSON 转成紧凑 C 头文件。

运行: python tools/gen_boundary.py
输入: tmp_boundary/china_provinces.json（运行前先下载）
输出: src/render/reference_boundary_data.h

坐标存 int32 e7（与项目 bbox 口径一致）。不要手改生成产物。
"""
import json, math, os, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "tmp_boundary", "china_provinces.json")
DST = os.path.join(ROOT, "src", "render", "reference_boundary_data.h")

# GeoJSON 官方名 -> 项目用名（顺序与 reference_map.c 的 REF_PROVS 一致）
GJ2CN = {
    "北京市": "北京", "天津市": "天津", "河北省": "河北", "山西省": "山西",
    "内蒙古自治区": "内蒙古", "辽宁省": "辽宁", "吉林省": "吉林", "黑龙江省": "黑龙江",
    "上海市": "上海", "江苏省": "江苏", "浙江省": "浙江", "安徽省": "安徽",
    "福建省": "福建", "江西省": "江西", "山东省": "山东", "河南省": "河南",
    "湖北省": "湖北", "湖南省": "湖南", "广东省": "广东", "广西壮族自治区": "广西",
    "海南省": "海南", "重庆市": "重庆", "四川省": "四川", "贵州省": "贵州",
    "云南省": "云南", "西藏自治区": "西藏", "陕西省": "陕西", "甘肃省": "甘肃",
    "青海省": "青海", "宁夏回族自治区": "宁夏", "新疆维吾尔自治区": "新疆",
    "香港特别行政区": "中国香港", "澳门特别行政区": "中国澳门", "台湾省": "中国台湾",
}
# 输出顺序：与 REF_PROVS 同序
ORDER = ["北京","天津","河北","山西","内蒙古","辽宁","吉林","黑龙江","上海","江苏",
         "浙江","安徽","福建","江西","山东","河南","湖北","湖南","广东","广西","海南",
         "重庆","四川","贵州","云南","西藏","陕西","甘肃","青海","宁夏","新疆",
         "中国香港","中国澳门","中国台湾"]

def main():
    with open(SRC, encoding="utf-8") as f:
        gj = json.load(f)

    # 索引：官方名 -> feature
    by_name = {}
    for ft in gj["features"]:
        cn = GJ2CN.get(ft["properties"]["name"])
        if cn:
            by_name[cn] = ft

    coords = []   # 扁平 [lon_e7, lat_e7, ...]
    segs = []     # (base, n)
    provs = []    # (seg_index, name)

    for cn in ORDER:
        ft = by_name.get(cn)
        if ft is None:
            sys.stderr.write("缺省: %s\n" % cn)
            continue
        prov_start = len(segs)
        geom = ft["geometry"]["coordinates"]
        # MultiPolygon: [polygon[ring[pt]]]; Polygon: [ring[pt]]
        polys = geom if ft["geometry"]["type"] == "MultiPolygon" else [geom]
        for poly in polys:
            for ring in poly:
                base = len(coords) // 2
                for pt in ring:
                    lon, lat = pt[0], pt[1]
                    coords.append(int(round(lon * 1e7)))
                    coords.append(int(round(lat * 1e7)))
                segs.append((base, len(ring)))
        provs.append((prov_start, cn))

    # 写 C 头
    lines = []
    lines.append("/* 全国省级行政区边界（真实数据）")
    lines.append(" * 来源：阿里云 DataV GeoAtlas areas_v3（https://geo.datav.aliyun.com），公开行政区划边界。")
    lines.append(" * 由 tools/gen_boundary.py 从 GeoJSON 预转生成，坐标 = int32 e7（与项目 bbox 口径一致）。")
    lines.append(" * 结构：RB_COORDS[] 扁平坐标（每点 {lon_e7, lat_e7}）；RB_SEGS[] 每段环的 base+n；")
    lines.append(" *       RB_PROV[] 每省首段环下标 + 省名（顺序与 reference_map.c REF_PROVS 一致）。")
    lines.append(" * 改数据重跑生成脚本，不要手改坐标。 */")
    lines.append("#ifndef SK_REFERENCE_BOUNDARY_DATA_H")
    lines.append("#define SK_REFERENCE_BOUNDARY_DATA_H")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append("static const int32_t RB_COORDS[] = {")
    for i in range(0, len(coords), 20):
        chunk = ",".join(str(c) for c in coords[i:i+20])
        lines.append("  " + chunk + ",")
    lines.append("};")
    lines.append("")
    lines.append("typedef struct { int base; int n; } RbSeg;")
    lines.append("static const RbSeg RB_SEGS[] = {")
    for base, n in segs:
        lines.append("  {%d,%d}," % (base, n))
    lines.append("};")
    lines.append("")
    lines.append("typedef struct { int seg; const char *name; } RbProv;")
    lines.append("static const RbProv RB_PROV[] = {")
    for seg, name in provs:
        lines.append('  {%d, "%s"},' % (seg, name))
    lines.append("};")
    lines.append("")
    lines.append("#define RB_N_SEGS (int)(sizeof(RB_SEGS)/sizeof(RB_SEGS[0]))")
    lines.append("#define RB_N_PROV (int)(sizeof(RB_PROV)/sizeof(RB_PROV[0]))")
    lines.append("#endif")

    with open(DST, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")

    print("生成完成: 省数=%d 坐标对=%d 段环=%d 文件=%.1fKB" %
          (len(provs), len(coords)//2, len(segs), os.path.getsize(DST)/1024))

if __name__ == "__main__":
    main()
