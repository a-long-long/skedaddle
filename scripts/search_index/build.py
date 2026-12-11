"""从 places_auto.db 与图集清单构建/校验 sidecar。"""
from __future__ import annotations

import os
import sqlite3
from typing import Iterable, Iterator, Sequence

from .addr import categories_for, parse_addr
from .common import (
    CATEGORY_ALIASES, INDEX_VERSION, REQUIRED_TABLES, TILE_Z,
    ll_to_tile, ngrams, read_meta, read_nm_index, source_fingerprint,
)
from .schema import create_schema, insert_constant_tables


def province_of(lat: float, lon: float, boxes: Sequence[dict[str, object]]) -> str:
    x = int(round(lon * 1e7))
    y = int(round(lat * 1e7))
    for b in boxes:
        if int(b["min_lon"]) <= x <= int(b["max_lon"]) and int(b["min_lat"]) <= y <= int(b["max_lat"]):
            return str(b["province"])
    return ""


def batches(rows: Iterable[tuple], size: int = 20000) -> Iterator[list[tuple]]:
    buf: list[tuple] = []
    for row in rows:
        buf.append(row)
        if len(buf) >= size:
            yield buf
            buf = []
    if buf:
        yield buf

def parse_display_idx(path: str, province: str) -> tuple[tuple, list[tuple]]:
    header: dict[str, int] = {}
    tiles: list[tuple] = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            p = line.split()
            if len(p) == 2 and p[0] in ("tile_e7", "lat0", "lon0", "ncols", "nrows", "ntiles"):
                header[p[0]] = int(p[1])
            elif len(p) == 2 and p[0].isdigit() and p[1].isdigit():
                tiles.append((province, int(p[0]), int(p[1])))
            else:
                break
    grid = (
        province,
        header.get("tile_e7", 0),
        header.get("lat0", 0),
        header.get("lon0", 0),
        header.get("ncols", 0),
        header.get("nrows", 0),
        header.get("ntiles", 0),
    )
    return grid, tiles


def insert_display_tiles(db: sqlite3.Connection, root: str) -> None:
    graph = os.path.join(root, "products/graph")
    if not os.path.isdir(graph):
        return
    grids: list[tuple] = []
    tiles: list[tuple] = []
    for prov in sorted(os.listdir(graph)):
        p = os.path.join(graph, prov, "disp.idx")
        if not os.path.isfile(p):
            continue
        grid, rows = parse_display_idx(p, prov)
        grids.append(grid)
        tiles.extend(rows)
    if grids:
        db.executemany("INSERT OR REPLACE INTO display_grid VALUES(?,?,?,?,?,?,?)", grids)
    for chunk in batches(tiles):
        db.executemany("INSERT OR IGNORE INTO display_tile VALUES(?,?,?)", chunk)


def build_from_places(db: sqlite3.Connection, root: str) -> None:
    src = sqlite3.connect(os.path.join(root, "products/places_auto.db"))
    src.row_factory = sqlite3.Row
    boxes = read_nm_index(root)

    feature_rows: list[tuple] = []
    tile_rows: list[tuple] = []
    cat_rows: list[tuple] = []
    address_rows: list[tuple] = []
    address_core_rows: list[tuple] = []
    trigram_rows: list[tuple] = []

    def flush() -> None:
        if feature_rows:
            db.executemany(
                "INSERT OR REPLACE INTO feature VALUES(?,?,?,?,?,?,?,?,?,?,?)", feature_rows
            )
            feature_rows.clear()
        if tile_rows:
            db.executemany("INSERT OR IGNORE INTO tile_feature VALUES(?,?,?,?)", tile_rows)
            tile_rows.clear()
        if cat_rows:
            db.executemany("INSERT OR IGNORE INTO feature_category VALUES(?,?,?)", cat_rows)
            cat_rows.clear()
        if address_rows:
            db.executemany("INSERT OR REPLACE INTO address VALUES(?,?,?,?,?,?)", address_rows)
            address_rows.clear()
        if address_core_rows:
            db.executemany(
                "INSERT OR IGNORE INTO address_core VALUES(?,?)", address_core_rows
            )
            address_core_rows.clear()
        if trigram_rows:
            db.executemany(
                "INSERT OR IGNORE INTO name_trigram VALUES(?,?)", trigram_rows
            )
            trigram_rows.clear()

    for row in src.execute(
        "SELECT id,name,lat,lon,kind,weight,sub FROM place ORDER BY id"
    ):
        fid = int(row["id"])
        name = str(row["name"])
        lat = float(row["lat"])
        lon = float(row["lon"])
        kind = int(row["kind"])
        sub = int(row["sub"])
        weight = int(row["weight"])
        tx, ty = ll_to_tile(lat, lon, TILE_Z)
        prov = province_of(lat, lon, boxes)

        feature_rows.append((fid, name, lat, lon, kind, sub, weight, prov, TILE_Z, tx, ty))
        tile_rows.append((TILE_Z, tx, ty, fid))

        for cat in categories_for(kind, sub):
            cat_rows.append((fid, cat, weight))

        for tok in ngrams(name, 3):
            trigram_rows.append((tok, fid))

        if kind == 14:
            a = parse_addr(name)
            address_rows.append(
                (fid, a["raw"], a["admin"], a["street"], a["number"], a["extra"])
            )
            if a["core"]:
                address_core_rows.append((a["core"], fid))

        if len(feature_rows) >= 20000:
            flush()

    flush()
    src.close()

    db.execute(
        """
        INSERT INTO tile_summary(tile_z,tile_x,tile_y,feature_count)
        SELECT tile_z,tile_x,tile_y,COUNT(*)
        FROM tile_feature GROUP BY tile_z,tile_x,tile_y
        """
    )


def build(root: str, out: str, fp: str) -> None:
    tmp_db = f"{out}.tmp.{os.getpid()}"
    tmp_meta = f"{tmp_db}.meta"
    for p in (tmp_db, tmp_meta):
        if os.path.exists(p):
            os.remove(p)

    try:
        db = sqlite3.connect(tmp_db)
        create_schema(db)
        insert_constant_tables(db, root, fp)
        insert_display_tiles(db, root)
        build_from_places(db, root)
        db.commit()
        db.close()

        with open(tmp_meta, "w", encoding="utf-8") as f:
            f.write("# Skedaddle sidecar unified index\n")
            f.write(f"fingerprint = {fp}\n")
            f.write(f"schema_version = {INDEX_VERSION}\n")
            f.write(f"tile_z = {TILE_Z}\n")

        os.replace(tmp_db, out)
        os.replace(tmp_meta, f"{out}.meta")
        print(
            "[ OK  ] index        "
            f"{os.path.getsize(out)} 字节 → {os.path.relpath(out, root)}"
        )
    except Exception:
        for p in (tmp_db, tmp_meta):
            if os.path.exists(p):
                os.remove(p)
        raise

def check(root: str, db_path: str) -> None:
    if not os.path.isfile(db_path):
        raise RuntimeError(f"缺少索引库: {db_path}")
    meta = read_meta(f"{db_path}.meta")
    if meta.get("schema_version") != str(INDEX_VERSION):
        raise RuntimeError(f"schema_version 不符: {meta.get('schema_version')} != {INDEX_VERSION}")
    if meta.get("tile_z") != str(TILE_Z):
        raise RuntimeError(f"tile_z 不符: {meta.get('tile_z')} != {TILE_Z}")
    if meta.get("fingerprint") != source_fingerprint(root):
        raise RuntimeError("索引指纹与当前源数据/生成器不一致，请重建")

    db = sqlite3.connect(db_path)
    try:
        names = {r[0] for r in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
        missing = [t for t in REQUIRED_TABLES if t not in names]
        if missing:
            raise RuntimeError("缺少表: " + ", ".join(missing))

        alias_count = int(db.execute("SELECT COUNT(*) FROM category_alias").fetchone()[0])
        if alias_count < len(CATEGORY_ALIASES):
            raise RuntimeError(f"category_alias 覆盖不足: {alias_count} < {len(CATEGORY_ALIASES)}")

        src = sqlite3.connect(os.path.join(root, "products/places_auto.db"))
        try:
            src_features = int(src.execute("SELECT COUNT(*) FROM place").fetchone()[0])
            src_address = int(
                src.execute("SELECT COUNT(*) FROM place WHERE kind=14").fetchone()[0]
            )
        finally:
            src.close()

        got_features = int(db.execute("SELECT COUNT(*) FROM feature").fetchone()[0])
        got_tiles = int(db.execute("SELECT COUNT(*) FROM tile_feature").fetchone()[0])
        got_address = int(db.execute("SELECT COUNT(*) FROM address").fetchone()[0])
        got_cat = int(db.execute("SELECT COUNT(*) FROM feature_category").fetchone()[0])

        if got_features != src_features:
            raise RuntimeError(
                f"feature 数量不符: {got_features} != places.place {src_features}"
            )
        if got_tiles != src_features:
            raise RuntimeError(
                f"tile_feature 数量不符: {got_tiles} != feature {got_features}"
            )
        if got_address != src_address:
            raise RuntimeError(
                f"address 数量不符: {got_address} != places.place(kind=14) {src_address}"
            )
        if got_cat < got_features:
            raise RuntimeError("feature_category 覆盖不足")

        orphan = int(
            db.execute(
                """
                SELECT COUNT(*) FROM feature_category fc
                LEFT JOIN category c ON c.id=fc.category_id
                WHERE c.id IS NULL
                """
            ).fetchone()[0]
        )
        if orphan:
            raise RuntimeError(f"feature_category 有 {orphan} 条未知类别")
        print(
            f"[ OK  ] index        自检通过：feature={got_features}, tiles={got_tiles}, "
            f"address={got_address}, category_links={got_cat}"
        )
    finally:
        db.close()
