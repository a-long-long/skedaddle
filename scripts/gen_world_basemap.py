#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 Natural Earth 的海陆/国界/城市点转成 products/world_basemap.bin。

为什么要有这个脚本
------------------
本机只装了 8 个省的路网。视口落在没有任何省数据的地方（湖北、日本、欧洲…）
时，屏幕上只剩背景色 + 34 个省会点，用户不知道自己在哪个大洲。
render/reference_map.c 因此需要一份**全世界**的弱参照底图：陆地色块、海岸线、
国界、主要城市点。

为什么不用 OSM / Geofabrik
--------------------------
底图要的是"轮廓"，不是"路"。planet 70+ GB，逐国 pbf 也要几百 MB 起步，
而 Natural Earth 50m 全套不到 1.5 MB——量级差三个数量级。
（实测本机到 download.geofabrik.de 直接超时，这条路本来也不通。）

输入（sources/basemap/，可 --download 自动取）
---------------------------------------------
  ne_50m_land.{shp,dbf}                       陆地多边形（含湖泊内环）
  ne_50m_admin_0_boundary_lines_land.{shp,dbf} 国界线
  ne_50m_populated_places.{shp,dbf}           城市点（含 NAME_ZH 中文名）

输出
----
  products/world_basemap.bin   二进制，格式见 world_basemap.h 的注释
  products/world_basemap.bin.meta  指纹（源文件大小/mtime + 容差 + 格式版本）

用法
----
  python3 scripts/gen_world_basemap.py                 # 缺失的 zip 自动下载
  python3 scripts/gen_world_basemap.py --no-download   # 离线；缺数据就失败
  python3 scripts/gen_world_basemap.py --if-stale      # 指纹一致直接退出 0
  python3 scripts/gen_world_basemap.py --force         # 无视指纹重建
  python3 scripts/gen_world_basemap.py --selftest      # 只校验已有产物
  python3 scripts/gen_world_basemap.py --tolerance=0.005

★ 不要手改产物。改容差/源数据后重跑本脚本；sync_maps.sh 会自动调用它。
"""

import argparse
import os
import struct
import sys
import time
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_DIR = os.path.join(ROOT, "sources", "basemap")
OUT_BIN = os.path.join(ROOT, "products", "world_basemap.bin")
OUT_META = OUT_BIN + ".meta"

MAGIC = b"SKWB"
FMT_VERSION = 1

# Natural Earth 的下载路径是 /<scale>/<category>/<name>.zip
SOURCES = [
    "50m/physical/ne_50m_land",
    "50m/cultural/ne_50m_admin_0_boundary_lines_land",
    "50m/cultural/ne_50m_populated_places",
]
BASE_URL = "https://naciscdn.org/naturalearth/"

# 简化容差（度）。0.008° ≈ 900 m：50m 数据本身的细节量级就是 1~2 km，
# 再细只是把点数堆给光栅器，屏幕上 1 px 看不出来。
# 陆地比国界放得松一点：海岸线在缩略视图里没人会去数小弯。
TOL_LAND = 0.008
TOL_BORDER = 0.004

# 城市点上限。50m 有 1251 个，全世界撒开会在低 zoom 糊成一片；
# 按 SCALERANK 取前 N 个（0 = 最要紧）。
# ★ 别用 LABELRANK：它是"标注优先度"，圣马力诺/摩纳哥/瓦都兹这些小国首都
#   居然是 0，而伦敦是 5、布鲁塞尔是 8 —— 照它分级会出现"低 zoom 只看得见
#   列支敦士登、看不见伦敦"的荒唐结果（第一版就是这么错的，离屏截图一眼看穿）。
#   SCALERANK 才是"这个比例尺下该不该出现"：伦敦/巴黎/罗马 0，柏林/马德里 1。
MAX_CITIES = 600


# ---------------------------------------------------------------------------
# 极简 SHP 读取（只支持本项目用到的 3 种 shape type）
#
# 为什么不用 pyshp/shapely：本机没装，且 SHP 的记录结构简单到不值得引入依赖
# （大端记录头 + 小端内容）。这样 sync_maps.sh 在任何只有 python3 的机器上都能跑。
# ---------------------------------------------------------------------------
def shp_records(path):
    """产出 (shape_type, payload)；payload 已定位到几何数据起点之后。"""
    data = open(path, "rb").read()
    if len(data) < 100 or struct.unpack(">i", data[0:4])[0] != 9994:
        raise ValueError("%s: 不是 SHP（magic 不对）" % path)
    off = 100
    n = len(data)
    while off + 8 <= n:
        _num, clen = struct.unpack(">ii", data[off:off + 8])
        rec = data[off + 8: off + 8 + clen * 2]
        off += 8 + clen * 2
        if len(rec) < 4:
            break
        st = struct.unpack("<i", rec[0:4])[0]
        yield st, rec


def shp_polylines(path):
    """Polygon(5) / PolyLine(3) → [(parts, points)]，points 为 [(lon,lat)]。"""
    out = []
    for st, rec in shp_records(path):
        if st not in (3, 5):
            continue
        nparts, npts = struct.unpack("<ii", rec[36:44])
        if npts <= 0 or nparts <= 0:
            continue
        parts = list(struct.unpack("<%di" % nparts, rec[44:44 + 4 * nparts]))
        pbase = 44 + 4 * nparts
        xy = struct.unpack("<%dd" % (npts * 2), rec[pbase:pbase + 16 * npts])
        pts = [(xy[i * 2], xy[i * 2 + 1]) for i in range(npts)]
        parts.append(npts)
        rings = [pts[parts[i]:parts[i + 1]] for i in range(len(parts) - 1)]
        out.append(rings)
    return out


def shp_points(path):
    """Point(1) → [(lon, lat)]。"""
    out = []
    for st, rec in shp_records(path):
        if st == 1:
            x, y = struct.unpack("<dd", rec[4:20])
            out.append((x, y))
    return out


def dbf_rows(path):
    """dBASE III 读取：返回 [dict(字段名 → 字符串)]，顺序与 SHP 记录一一对应。"""
    d = open(path, "rb").read()
    nrec, hlen, rlen = struct.unpack("<IHH", d[4:12])
    fields = []
    off = 32
    while off < len(d) and d[off] != 0x0D:
        name = d[off:off + 11].split(b"\x00")[0].decode("ascii", "replace")
        fields.append((name, d[off + 16]))
        off += 32
    rows = []
    for r in range(nrec):
        base = hlen + r * rlen
        if base + rlen > len(d):
            break
        p = base + 1
        row = {}
        for name, ln in fields:
            row[name] = d[p:p + ln].decode("utf-8", "replace").strip()
            p += ln
        rows.append(row)
    return rows


# ---------------------------------------------------------------------------
# Douglas-Peucker 简化（在经纬度平面上做，够用）
#
# ★ 闭合环要先摘掉重复的末点再简化，否则 DP 的"首末点固定"会把首尾强行连成
#   一条边、把环拉成一条线；简化完再补回闭合点。
# ---------------------------------------------------------------------------
def _dp(pts, tol):
    if len(pts) < 3:
        return pts
    keep = [False] * len(pts)
    keep[0] = keep[-1] = True
    stack = [(0, len(pts) - 1)]
    tol2 = tol * tol
    while stack:
        a, b = stack.pop()
        if b <= a + 1:
            continue
        ax, ay = pts[a]
        bx, by = pts[b]
        dx, dy = bx - ax, by - ay
        den = dx * dx + dy * dy
        best, bi = -1.0, -1
        for i in range(a + 1, b):
            px, py = pts[i]
            if den == 0.0:
                d2 = (px - ax) ** 2 + (py - ay) ** 2
            else:
                t = ((px - ax) * dx + (py - ay) * dy) / den
                if t < 0.0:
                    t = 0.0
                elif t > 1.0:
                    t = 1.0
                qx, qy = ax + t * dx, ay + t * dy
                d2 = (px - qx) ** 2 + (py - qy) ** 2
            if d2 > best:
                best, bi = d2, i
        if best > tol2:
            keep[bi] = True
            stack.append((a, bi))
            stack.append((bi, b))
    return [p for i, p in enumerate(pts) if keep[i]]


def simplify_ring(ring, tol):
    if len(ring) < 4:
        return ring
    closed = (ring[0][0] == ring[-1][0] and ring[0][1] == ring[-1][1])
    body = ring[:-1] if closed else ring

    # 环的"接缝"是任意的：直接 DP 会把接缝处的两个点都当端点固定，
    # 结果在接缝附近留下毛刺。改成从离首点最远的点处切开，简化后再按原顺序拼回，
    # 接缝就不会成为"必须保留"的顶点。
    far, fi = -1.0, 0
    for i in range(1, len(body)):
        d2 = (body[i][0] - body[0][0]) ** 2 + (body[i][1] - body[0][1]) ** 2
        if d2 > far:
            far, fi = d2, i
    a = _dp(body[:fi + 1], tol)
    b = _dp(body[fi:] + [body[0]], tol)
    out = a[:-1] + b[:-1]
    if len(out) < 3:
        return ring
    if closed:
        out = out + [out[0]]
    return out


def ring_area2(ring):
    s = 0.0
    for i in range(len(ring) - 1):
        s += ring[i][0] * ring[i + 1][1] - ring[i + 1][0] * ring[i][1]
    return abs(s) * 0.5


# ---------------------------------------------------------------------------
# 下载
# ---------------------------------------------------------------------------
def ensure_sources(allow_download):
    missing = []
    for s in SOURCES:
        name = s.rsplit("/", 1)[-1]
        if not (os.path.isfile(os.path.join(SRC_DIR, name + ".shp")) and
                os.path.isfile(os.path.join(SRC_DIR, name + ".dbf"))):
            missing.append((s, name))
    if not missing:
        return []
    if not allow_download:
        raise SystemExit("缺少底图源数据（sources/basemap/）：\n  " +
                         "\n  ".join(m[1] for m in missing) +
                         "\n去掉 --no-download 让脚本自动下载，或手工解压到该目录。")

    os.makedirs(SRC_DIR, exist_ok=True)
    done = []
    for s, name in missing:
        url = BASE_URL + s + ".zip"
        dst = os.path.join(SRC_DIR, name + ".zip")
        sys.stderr.write("下载 %s ...\n" % url)
        tmp = dst + ".part"
        try:
            with urllib.request.urlopen(url, timeout=90) as r, open(tmp, "wb") as f:
                while True:
                    chunk = r.read(1 << 16)
                    if not chunk:
                        break
                    f.write(chunk)
            os.replace(tmp, dst)
            with zipfile.ZipFile(dst) as z:
                z.extractall(SRC_DIR)
        except Exception as e:                      # 网络/解压任一失败都明确报出来
            try:
                os.unlink(tmp)
            except OSError:
                pass
            raise SystemExit("下载/解压失败：%s\n  %s" % (url, e))
        done.append(name)
    return done


# ---------------------------------------------------------------------------
# 产物读写
# ---------------------------------------------------------------------------
def collect(tol_land, tol_border):
    land_polys = []      # [[ring, ...], ...]（第一环外环，其余是湖/内海内环）
    for rings in shp_polylines(os.path.join(SRC_DIR, "ne_50m_land.shp")):
        simp = []
        for r in rings:
            s = simplify_ring(r, tol_land)
            if len(s) >= 4 and ring_area2(s) > 1e-8:
                simp.append(s)
        if not simp:
            continue
        # SHP 的 Polygon：第一个环是外环（顺时针），其余是内环（逆时针）。
        # 若第一个环不是最大的（个别数据如此），把面积最大的那个提到最前面，
        # 否则 even-odd 填充仍然正确、但内环分组会错位——这里按面积排序最稳。
        simp.sort(key=ring_area2, reverse=True)
        land_polys.append(simp)

    borders = []
    for rings in shp_polylines(os.path.join(SRC_DIR,
                                            "ne_50m_admin_0_boundary_lines_land.shp")):
        for r in rings:
            s = simplify_ring(r, tol_border)
            if len(s) >= 2:
                borders.append(s)

    cities = []
    pts = shp_points(os.path.join(SRC_DIR, "ne_50m_populated_places.shp"))
    rows = dbf_rows(os.path.join(SRC_DIR, "ne_50m_populated_places.dbf"))
    if len(pts) != len(rows):
        raise SystemExit("城市点 shp/dbf 记录数不一致：%d vs %d" % (len(pts), len(rows)))
    for (lon, lat), row in zip(pts, rows):
        name = row.get("NAME_ZH") or row.get("NAME") or ""
        if not name:
            continue
        try:
            rank = int(row.get("SCALERANK") or 8)
        except ValueError:
            rank = 8
        if rank < 0 or rank > 15:
            rank = 15
        try:
            pop = int(row.get("POP_MAX") or 0)
        except ValueError:
            pop = 0
        cities.append((rank, -pop, lat, lon, name))
    cities.sort()
    cities = cities[:MAX_CITIES]
    return land_polys, borders, cities


def e7(v):
    r = int(round(v * 1e7))
    if r < -1800000000:
        r = -1800000000
    elif r > 1800000000:
        r = 1800000000
    return r


def write_bin(land_polys, borders, cities, path):
    land_coords, land_rings, land_poly_r0 = [], [], [0]
    for poly in land_polys:
        for ring in poly:
            base = len(land_coords) // 2
            for lon, lat in ring:
                land_coords += (e7(lon), e7(lat))
            land_rings.append((base, len(ring)))
        land_poly_r0.append(len(land_rings))

    b_coords, b_rings = [], []
    for ring in borders:
        base = len(b_coords) // 2
        for lon, lat in ring:
            b_coords += (e7(lon), e7(lat))
        b_rings.append((base, len(ring)))

    names = bytearray()
    city_recs = []
    for rank, _negpop, lat, lon, name in cities:
        nb = name.encode("utf-8")
        city_recs.append((e7(lon), e7(lat), rank, len(names)))
        names += nb
        names.append(0)

    # 头固定 64 字节：magic + 9 个计数 + 6 个保留（对齐/将来扩展用，读端不解释）
    hdr = struct.pack(
        "<4s15I",
        MAGIC, FMT_VERSION, 1 if city_recs else 0,
        len(land_coords) // 2, len(land_rings), len(land_polys),
        len(b_coords) // 2, len(b_rings), len(city_recs), len(names),
        0, 0, 0, 0, 0, 0)

    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(hdr)
        f.write(struct.pack("<%di" % len(land_coords), *land_coords))
        for base, n in land_rings:
            f.write(struct.pack("<II", base, n))
        f.write(struct.pack("<%dI" % len(land_poly_r0), *land_poly_r0))
        f.write(struct.pack("<%di" % len(b_coords), *b_coords))
        for base, n in b_rings:
            f.write(struct.pack("<II", base, n))
        for lon, lat, rank, noff in city_recs:
            f.write(struct.pack("<iiBBH", lon, lat, rank, 0, noff))
        f.write(bytes(names))
    os.replace(tmp, path)
    return (len(land_coords) // 2, len(land_rings), len(land_polys),
            len(b_coords) // 2, len(b_rings), len(city_recs), len(names))


def read_bin(path):
    d = open(path, "rb").read()
    (magic, ver, flags, nlp, nlr, npoly, nbp, nbr, ncity, nnames
     ) = struct.unpack("<4s9I", d[:40])
    if magic != MAGIC:
        raise ValueError("magic 不对：%r" % magic)
    if ver != FMT_VERSION:
        raise ValueError("格式版本 %d，期望 %d" % (ver, FMT_VERSION))
    off = 64
    off += nlp * 8                      # land coords
    off += nlr * 8                      # land rings
    off += (npoly + 1) * 4              # poly ring starts
    off += nbp * 8                      # border coords
    off += nbr * 8                      # border rings
    city_off = off
    off += ncity * 12
    off += nnames
    if off != len(d):
        raise ValueError("文件长度不符：解析到 %d，实际 %d" % (off, len(d)))
    cities = []
    for i in range(ncity):
        lon, lat, rank, _flags, noff = struct.unpack(
            "<iiBBH", d[city_off + i * 12: city_off + (i + 1) * 12])
        if noff >= nnames:
            raise ValueError("第 %d 个城市名字偏移越界" % i)
        end = d.index(b"\x00", city_off + ncity * 12 + noff)
        cities.append((d[city_off + ncity * 12 + noff:end].decode("utf-8"),
                       lon / 1e7, lat / 1e7, rank))
    return dict(flags=flags, land_pts=nlp, land_rings=nlr, land_polys=npoly,
                border_pts=nbp, border_rings=nbr, cities=cities)


def fingerprint(tol_land, tol_border):
    lines = ["fmtver %d" % FMT_VERSION,
             "tol_land %.6f" % tol_land,
             "tol_border %.6f" % tol_border,
             "max_cities %d" % MAX_CITIES]
    for s in SOURCES:
        name = s.rsplit("/", 1)[-1]
        for ext in (".shp", ".dbf"):
            p = os.path.join(SRC_DIR, name + ext)
            st = os.stat(p)
            lines.append("%s%s %d %d" % (name, ext, st.st_size, int(st.st_mtime)))
    return "\n".join(lines) + "\n"


def meta_text(fp, stats, gen_ms):
    return (fp +
            "bytes %d\n" % os.path.getsize(OUT_BIN) +
            "land_pts %d\nland_rings %d\nland_polys %d\n"
            "border_pts %d\nborder_rings %d\ncities %d\nnames %d\n"
            "gen_ms %d\n" % (stats + (gen_ms,)))


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--no-download", action="store_true")
    ap.add_argument("--if-stale", action="store_true",
                    help="指纹一致就跳过（sync_maps.sh 用）")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--tolerance", type=float, default=TOL_LAND)
    ap.add_argument("--border-tolerance", type=float, default=TOL_BORDER)
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()

    os.makedirs(os.path.dirname(OUT_BIN), exist_ok=True)

    if a.selftest:
        info = read_bin(OUT_BIN)
        print("[ OK  ] world_basemap.bin 可解析：陆地 %d 点 / %d 环 / %d 面，"
              "国界 %d 点 / %d 环，城市 %d"
              % (info["land_pts"], info["land_rings"], info["land_polys"],
                 info["border_pts"], info["border_rings"], len(info["cities"])))
        for name, lon, lat, rank in info["cities"][:3]:
            print("        样例：%s (%.3f, %.3f) rank=%d" % (name, lat, lon, rank))
        if not info["cities"] or not info["land_pts"]:
            print("[FAIL ] 产物为空")
            return 1
        return 0

    got = ensure_sources(not a.no_download)
    if got:
        sys.stderr.write("已下载：%s\n" % ", ".join(got))

    fp = fingerprint(a.tolerance, a.border_tolerance)
    if not a.force and os.path.isfile(OUT_BIN) and os.path.isfile(OUT_META):
        old = open(OUT_META, encoding="utf-8").read()
        if old.startswith(fp):
            if a.if_stale:
                print("[SKIP ] %-12s 已是最新" % "worldmap")
                return 0
            print("底图已是最新（--force 可强制重建）")
            return 0
    if a.if_stale:
        print("[BUILD] %-12s 源数据或参数变了" % "worldmap")

    t0 = time.time()
    land, borders, cities = collect(a.tolerance, a.border_tolerance)
    stats = write_bin(land, borders, cities, OUT_BIN)
    ms = int((time.time() - t0) * 1000)
    with open(OUT_META, "w", encoding="utf-8") as f:
        f.write(meta_text(fp, stats, ms))
    print("[ OK  ] %-12s %.1f KB，陆地 %d 点/%d 环/%d 面，国界 %d 点/%d 环，"
          "城市 %d（%d ms）"
          % ("worldmap", os.path.getsize(OUT_BIN) / 1024.0,
             stats[0], stats[1], stats[2], stats[3], stats[4], stats[5], ms))
    return 0


if __name__ == "__main__":
    sys.exit(main())
