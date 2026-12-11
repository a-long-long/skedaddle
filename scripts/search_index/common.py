"""索引公共常量、字符串/瓦片规范化、元数据与源指纹。"""
from __future__ import annotations

import hashlib
import math
import os
import sqlite3
import unicodedata

INDEX_VERSION = 1
TILE_Z = 14

CATEGORIES: tuple[tuple[int, str, int], ...] = (
    (1, "place", 0),
    (2, "admin", 1),
    (3, "capital", 2),
    (4, "city", 2),
    (5, "town", 2),
    (6, "suburb", 2),
    (7, "village", 2),
    (8, "hamlet", 2),
    (9, "neighbourhood", 2),
    (10, "natural", 1),
    (11, "poi", 0),
    (12, "transit", 11),
    (13, "education", 11),
    (14, "medical", 11),
    (15, "tourism", 11),
    (16, "service", 11),
    (17, "feature", 0),
    (18, "road", 0),
    (19, "address", 0),
    (20, "other", 0),
)

KIND_CATEGORY = {
    1: (3,),
    2: (4,),
    3: (5,),
    4: (6,),
    6: (7,),
    7: (8,),
    9: (9,),
    10: (10,),
    11: (11,),
    12: (17,),
    13: (18,),
    14: (19,),
}

SUB_CATEGORY = {
    0: (20,),
    1: (12,),
    2: (13,),
    3: (14,),
    4: (15,),
    5: (16,),
}

# 中文别名只在这里维护：Python 查询、SQLite sidecar 表、C 端查询共用同一份。
CATEGORY_ALIASES: tuple[tuple[str, str], ...] = (
    ("交通", "transit"), ("教育", "education"), ("医疗", "medical"),
    ("旅游", "tourism"), ("生活", "service"), ("服务", "service"),
    ("自然", "natural"), ("道路", "road"), ("门牌", "address"),
    ("地址", "address"), ("行政", "admin"), ("地名", "place"),
)

ADMIN_TOKENS = ("自治州", "地区", "街道", "省", "市", "区", "县", "镇", "乡", "村")
STREET_TOKENS = ("大道", "大街", "胡同", "街道", "路", "街", "巷", "弄", "里", "段")

REQUIRED_TABLES = (
    "meta",
    "feature",
    "tile_summary",
    "tile_feature",
    "display_grid",
    "display_tile",
    "spatial_asset",
    "category",
    "category_alias",
    "feature_category",
    "address",
    "address_core",
    "name_trigram",
    "render_level",
    "routing_profile",
    "routing_asset",
)


def norm(s: str) -> str:
    """与 C 端 search_normalize_addr 同口径：删所有空白、去尾部「号」。"""
    s = unicodedata.normalize("NFKC", s or "")
    s = "".join(s.split()).lower()
    if s.endswith(("号", "號")):
        s = s[:-1]
    return s


def ngrams(s: str, n: int, cap: int = 64) -> set[str]:
    s = norm(s)
    if len(s) < n:
        return set()
    out: set[str] = set()
    for i in range(min(len(s) - n + 1, cap)):
        out.add(s[i : i + n])
    return out


def ll_to_tile(lat: float, lon: float, z: int = TILE_Z) -> tuple[int, int]:
    lat = max(-85.05112878, min(85.05112878, float(lat)))
    lon = max(-180.0, min(180.0, float(lon)))
    n = float(1 << z)
    x = int(math.floor((lon + 180.0) / 360.0 * n))
    lat_rad = math.radians(lat)
    y = int(
        math.floor(
            (1.0 - math.log(math.tan(lat_rad) + 1.0 / math.cos(lat_rad)) / math.pi)
            / 2.0
            * n
        )
    )
    x = max(0, min((1 << z) - 1, x))
    y = max(0, min((1 << z) - 1, y))
    return x, y

def read_meta(path: str) -> dict[str, str]:
    out: dict[str, str] = {}
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                out[k.strip()] = v.strip()
    except FileNotFoundError:
        pass
    return out


def read_index_tile_z(db_path: str, meta_path: str = "") -> int:
    """从 sidecar 元数据读取瓦片层级；老库退回 feature.tile_z，再退回默认值。"""
    meta = read_meta(meta_path or f"{db_path}.meta")
    try:
        return int(meta["tile_z"])
    except (KeyError, ValueError):
        pass
    try:
        with sqlite3.connect(db_path) as db:
            row = db.execute("SELECT tile_z FROM feature LIMIT 1").fetchone()
        if row and int(row[0]) > 0:
            return int(row[0])
    except (sqlite3.Error, TypeError, ValueError):
        pass
    return TILE_Z


def read_nm_index(root: str) -> list[dict[str, object]]:
    path = os.path.join(root, "products/maps/nm_index.txt")
    rows: list[dict[str, object]] = []
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                p = line.split("\t")
                if len(p) < 8:
                    continue
                rows.append(
                    {
                        "province": p[0],
                        "nm_file": p[1],
                        "version": int(p[2]),
                        "min_lon": int(p[3]),
                        "max_lon": int(p[4]),
                        "min_lat": int(p[5]),
                        "max_lat": int(p[6]),
                        "nm_bytes": int(p[7]),
                    }
                )
    except FileNotFoundError:
        pass
    return rows


def hash_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def file_sig(root: str, path: str) -> str | None:
    rel = os.path.relpath(path, root)
    try:
        size = os.path.getsize(path)
        digest = hash_file(path)
    except OSError:
        return None
    return f"{rel}:{size}:sha256:{digest}"


def source_fingerprint(root: str) -> str:
    parts = [f"index_version={INDEX_VERSION}", f"tile_z={TILE_Z}"]
    # 生成器自身也进指纹：脚本内容变了就必须重建，绕开 mtime 同秒/同大小漏检。
    pkg_dir = os.path.dirname(os.path.abspath(__file__))
    wrapper = os.path.join(os.path.dirname(pkg_dir), "build_search_index.py")
    sources = [wrapper] + sorted(
        os.path.join(pkg_dir, name)
        for name in os.listdir(pkg_dir)
        if name.endswith(".py")
    )
    for path in sources:
        sig = file_sig(root, path)
        if sig:
            parts.append(sig)

    fixed = (
        "products/places_auto.db",
        "products/places_auto.db.meta",
        "products/maps/nm_index.txt",
    )
    for rel in fixed:
        sig = file_sig(root, os.path.join(root, rel))
        if sig:
            parts.append(sig)

    graph = os.path.join(root, "products/graph")
    if os.path.isdir(graph):
        for prov in sorted(os.listdir(graph)):
            d = os.path.join(graph, prov)
            if not os.path.isdir(d):
                continue
            for name in ("manifest.txt", "disp.idx"):
                sig = file_sig(root, os.path.join(d, name))
                if sig:
                    parts.append(sig)

    return hashlib.sha256("\n".join(parts).encode("utf-8")).hexdigest()
