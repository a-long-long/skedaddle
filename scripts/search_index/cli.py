"""build_search_index 命令行入口。"""
from __future__ import annotations

import argparse
import os
from typing import Sequence

from .build import build, check
from .common import INDEX_VERSION, read_meta, source_fingerprint
from .query import query_index, selftest

def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(
        os.path.dirname(os.path.abspath(__file__)))))
    ap.add_argument("--db", default="")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--q", default="", help="名称查询（bigram/trigram 召回 + 子串复核）")
    ap.add_argument("--cat", default="", help="分类查询，例如 medical / 医疗 / service")
    ap.add_argument("--tile", default="", help="瓦片查询，格式 X,Y")
    ap.add_argument("--addr", default="", help="地址检索核查询，例如 建国路88")
    ap.add_argument("--limit", type=int, default=20)
    args = ap.parse_args(argv)

    if args.selftest:
        selftest()
        return 0

    root = os.path.abspath(args.root)
    out = os.path.abspath(args.db or os.path.join(root, "products/search_index.db"))
    meta_path = f"{out}.meta"

    if any((args.q, args.cat, args.tile, args.addr)):
        query_index(out, args.q, args.cat, args.tile, args.addr, args.limit)
        return 0

    fp = source_fingerprint(root)

    if args.check:
        check(root, out)
        return 0

    if not os.path.isfile(os.path.join(root, "products/places_auto.db")):
        print("[SKIP ] index        没有 products/places_auto.db，跳过")
        return 0

    have = read_meta(meta_path)
    if not args.force and have.get("fingerprint") == fp and have.get("schema_version") == str(INDEX_VERSION):
        try:
            check(root, out)
            print("[SKIP ] index        已是最新")
            return 0
        except Exception:
            print("[BUILD] index        已有库自检失败，重建")

    print("[BUILD] index        从 places_auto.db 与图集清单生成 sidecar 索引")
    build(root, out, fp)
    check(root, out)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"[FAIL ] index        {exc}", file=sys.stderr)
        raise SystemExit(1)
