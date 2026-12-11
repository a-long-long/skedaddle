"""sidecar SQLite schema 与常量表。"""
from __future__ import annotations

import os
import sqlite3

from .common import (
    CATEGORIES, CATEGORY_ALIASES, INDEX_VERSION, TILE_Z, read_nm_index,
)

def create_schema(db: sqlite3.Connection) -> None:
    db.executescript(
        """
        PRAGMA journal_mode=OFF;
        PRAGMA synchronous=OFF;

        CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);

        CREATE TABLE feature(
            id       INTEGER PRIMARY KEY,
            name     TEXT NOT NULL,
            lat      REAL NOT NULL,
            lon      REAL NOT NULL,
            kind     INTEGER NOT NULL,
            sub      INTEGER NOT NULL,
            weight   INTEGER NOT NULL,
            province TEXT NOT NULL,
            tile_z   INTEGER NOT NULL,
            tile_x   INTEGER NOT NULL,
            tile_y   INTEGER NOT NULL
        );
        CREATE INDEX feature_kind ON feature(kind, sub);
        CREATE INDEX feature_province ON feature(province);

        CREATE TABLE tile_summary(
            tile_z INTEGER NOT NULL,
            tile_x INTEGER NOT NULL,
            tile_y INTEGER NOT NULL,
            feature_count INTEGER NOT NULL,
            PRIMARY KEY(tile_z, tile_x, tile_y)
        ) WITHOUT ROWID;

        CREATE TABLE tile_feature(
            tile_z INTEGER NOT NULL,
            tile_x INTEGER NOT NULL,
            tile_y INTEGER NOT NULL,
            feature_id INTEGER NOT NULL,
            PRIMARY KEY(tile_z, tile_x, tile_y, feature_id)
        ) WITHOUT ROWID;
        CREATE INDEX tile_feature_id ON tile_feature(feature_id);

        CREATE TABLE display_grid(
            province TEXT NOT NULL,
            tile_e7 INTEGER NOT NULL,
            lat0_e7 INTEGER NOT NULL,
            lon0_e7 INTEGER NOT NULL,
            ncols INTEGER NOT NULL,
            nrows INTEGER NOT NULL,
            ntiles INTEGER NOT NULL,
            PRIMARY KEY(province)
        ) WITHOUT ROWID;

        CREATE TABLE display_tile(
            province TEXT NOT NULL,
            c INTEGER NOT NULL,
            r INTEGER NOT NULL,
            PRIMARY KEY(province, c, r)
        ) WITHOUT ROWID;

        CREATE TABLE spatial_asset(
            province TEXT NOT NULL,
            kind TEXT NOT NULL,
            name TEXT NOT NULL,
            bytes INTEGER NOT NULL,
            PRIMARY KEY(province, kind, name)
        ) WITHOUT ROWID;

        CREATE TABLE category(
            id INTEGER PRIMARY KEY,
            name TEXT NOT NULL UNIQUE,
            parent_id INTEGER NOT NULL
        );
        CREATE TABLE category_alias(
            alias TEXT PRIMARY KEY,
            canonical TEXT NOT NULL
        ) WITHOUT ROWID;

        CREATE TABLE feature_category(
            feature_id INTEGER NOT NULL,
            category_id INTEGER NOT NULL,
            score INTEGER NOT NULL,
            PRIMARY KEY(feature_id, category_id)
        ) WITHOUT ROWID;
        CREATE INDEX feature_category_cat ON feature_category(category_id, feature_id);

        CREATE TABLE address(
            feature_id INTEGER PRIMARY KEY,
            raw TEXT NOT NULL,
            admin TEXT NOT NULL,
            street TEXT NOT NULL,
            number TEXT NOT NULL,
            extra TEXT NOT NULL
        );
        CREATE INDEX address_street ON address(street, number);
        CREATE INDEX address_admin ON address(admin);

        CREATE TABLE address_core(
            core TEXT NOT NULL,
            feature_id INTEGER NOT NULL,
            PRIMARY KEY(core, feature_id)
        ) WITHOUT ROWID;

        CREATE TABLE name_trigram(
            token TEXT NOT NULL,
            feature_id INTEGER NOT NULL,
            PRIMARY KEY(token, feature_id)
        ) WITHOUT ROWID;

        CREATE TABLE render_level(
            level TEXT PRIMARY KEY,
            min_zoom INTEGER NOT NULL,
            max_zoom INTEGER NOT NULL,
            source TEXT NOT NULL,
            note TEXT NOT NULL
        );

        CREATE TABLE routing_profile(
            name TEXT PRIMARY KEY,
            status TEXT NOT NULL,
            source TEXT NOT NULL,
            note TEXT NOT NULL
        );

        CREATE TABLE routing_asset(
            province TEXT NOT NULL,
            name TEXT NOT NULL,
            bytes INTEGER NOT NULL,
            PRIMARY KEY(province, name)
        ) WITHOUT ROWID;
        """
    )


def insert_constant_tables(db: sqlite3.Connection, root: str, fp: str) -> None:
    db.executemany(
        "INSERT INTO meta(key,value) VALUES(?,?)",
        (
            ("schema_version", str(INDEX_VERSION)),
            ("tile_z", str(TILE_Z)),
            ("fingerprint", fp),
            ("source", "products/places_auto.db + products/graph manifests"),
        ),
    )
    db.executemany(
        "INSERT INTO category(id,name,parent_id) VALUES(?,?,?)", CATEGORIES
    )
    db.executemany(
        "INSERT INTO category_alias(alias,canonical) VALUES(?,?)", CATEGORY_ALIASES
    )
    db.executemany(
        "INSERT INTO render_level(level,min_zoom,max_zoom,source,note) VALUES(?,?,?,?,?)",
        (
            ("overview", 0, 12, "nm_index.txt", "province bbox overview; no tile payload"),
            ("display_grid", 13, 16, "disp.idx + t_X_Y.*", "existing 0.1 degree display tiles"),
            ("road_z14", 14, 22, "tiles.bin + edgelist.bin", "Z14 road tile index"),
            ("poi", 13, 22, "feature + feature_category", "point-of-interest index"),
            ("address", 17, 22, "address + address_core", "flat house-number index"),
        ),
    )
    db.executemany(
        "INSERT INTO routing_profile(name,status,source,note) VALUES(?,?,?,?)",
        (
            ("car", "ready", "nodes.bin/edges.bin/rev.bin/restrictions.bin/lanes.bin/lm.bin", "current ALT router"),
            ("walk", "planned", "PBF tags", "profile table not generated yet"),
            ("bike", "planned", "PBF tags", "profile table not generated yet"),
        ),
    )

    boxes = read_nm_index(root)
    db.executemany(
        """
        INSERT OR REPLACE INTO spatial_asset(province,kind,name,bytes)
        VALUES(?,?,?,?)
        """,
        [
            (
                str(b["province"]),
                "mapset",
                str(b["nm_file"]),
                int(b["nm_bytes"]),
            )
            for b in boxes
        ],
    )

    graph = os.path.join(root, "products/graph")
    for b in boxes:
        prov = str(b["province"])
        d = os.path.join(graph, prov)
        if not os.path.isdir(d):
            continue
        for name in (
            "nodes.bin",
            "edges.bin",
            "tiles.bin",
            "edgelist.bin",
            "rev.bin",
            "restrictions.bin",
            "lanes.bin",
        ):
            p = os.path.join(d, name)
            if os.path.isfile(p):
                db.execute(
                    "INSERT OR REPLACE INTO routing_asset(province,name,bytes) VALUES(?,?,?)",
                    (prov, name, os.path.getsize(p)),
                )
