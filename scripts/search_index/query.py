"""sidecar 查询入口与纯函数自检。"""
from __future__ import annotations

import os
import sqlite3

from .addr import categories_for, parse_addr
from .common import norm, ngrams, read_index_tile_z, ll_to_tile


def selftest() -> None:
    assert ll_to_tile(0.0, 0.0, 14) == (8192, 8192)
    assert ll_to_tile(39.9, 116.4, 14) == (13489, 6208)

    a = parse_addr("北京市海淀区中关村大街27号")
    assert a["admin"] == "北京市海淀区", a
    assert a["street"] == "中关村大街", a
    assert a["number"] == "27", a
    assert a["core"] == "中关村大街27", a

    b = parse_addr("建国路88")
    assert b["street"] == "建国路", b
    assert b["number"] == "88", b
    assert b["core"] == "建国路88", b

    c = parse_addr("新街口外大街19")
    assert c["street"] == "新街口外大街", c
    assert c["number"] == "19", c
    assert c["core"] == "新街口外大街19", c

    assert categories_for(11, 3) == (11, 14)
    assert categories_for(13, 0) == (18,)
    print("[ OK  ] index        selftest 通过")


def resolve_category(db: sqlite3.Connection, name: str) -> str:
    row = db.execute(
        "SELECT canonical FROM category_alias WHERE alias=?", (name,)
    ).fetchone()
    return str(row[0]) if row else name


def query_index(
    db_path: str,
    q: str = "",
    category: str = "",
    tile: str = "",
    addr: str = "",
    limit: int = 20,
) -> None:
    if not os.path.isfile(db_path):
        raise RuntimeError(f"缺少索引库: {db_path}")
    if not any((q, category, tile, addr)):
        raise RuntimeError("至少给出 --q/--cat/--tile/--addr 之一")

    tile_z = read_index_tile_z(db_path)
    joins: list[str] = []
    conds: list[str] = []
    params: list[object] = []

    db = sqlite3.connect(db_path)
    try:
        if tile:
            try:
                tx, ty = (int(v) for v in tile.split(",", 1))
            except Exception as exc:
                raise RuntimeError("--tile 格式应为 X,Y") from exc
            joins.append("JOIN tile_feature tf ON tf.feature_id=f.id")
            conds.extend(("tf.tile_z=?", "tf.tile_x=?", "tf.tile_y=?"))
            params.extend((tile_z, tx, ty))

        if category:
            canonical = resolve_category(db, category)
            joins.append("JOIN feature_category fc ON fc.feature_id=f.id")
            conds.append(
                """
                fc.category_id IN (
                    SELECT id FROM category WHERE name=?
                    UNION
                    SELECT id FROM category
                    WHERE parent_id=(SELECT id FROM category WHERE name=?)
                )
                """
            )
            params.extend((canonical, canonical))

        if addr:
            joins.append("JOIN address_core ac ON ac.feature_id=f.id")
            conds.append("ac.core LIKE ?")
            params.append(f"%{norm(addr)}%")

        if q:
            s = norm(q)
            if len(s) >= 3:
                toks = sorted(ngrams(s, 3))
                for i, tok in enumerate(toks[:8]):
                    alias = f"nt{i}"
                    joins.append(
                        f"JOIN name_trigram {alias} ON {alias}.feature_id=f.id"
                    )
                    conds.append(f"{alias}.token=?")
                    params.append(tok)
            conds.append("f.name LIKE ?")
            params.append(f"%{s}%")

        sql = (
            "SELECT DISTINCT f.id,f.name,f.kind,f.sub,f.province,f.lat,f.lon "
            "FROM feature f " + " ".join(joins) + " WHERE " + " AND ".join(conds)
            + " ORDER BY f.weight DESC,f.id LIMIT ?"
        )
        params.append(max(1, min(int(limit), 500)))
        rows = db.execute(sql, params).fetchall()
    finally:
        db.close()

    for row in rows:
        print(f"{row[0]}\t{row[1]}\tkind={row[2]}\tsub={row[3]}\t{row[4]}\t{row[5]:.7f},{row[6]:.7f}")
    print(f"# {len(rows)} hit(s)")
