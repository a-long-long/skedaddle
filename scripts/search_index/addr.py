"""中文地址切分与分类映射。"""
from __future__ import annotations

from .common import (
    ADMIN_TOKENS, KIND_CATEGORY, STREET_TOKENS, SUB_CATEGORY, norm,
)

def find_street(s: str) -> tuple[int, int] | None:
    # 取最靠右的 street suffix，避免 "新街口外大街" 被 "新街" 抢先切成
    # street="新街" / extra="口外大街19"。同一位置仍取更长的词（大街 > 街）。
    best: tuple[int, int, int] | None = None
    for tok in STREET_TOKENS:
        pos = s.rfind(tok)
        if pos < 0:
            continue
        # 先比结束位置，再比词长：让 "大街" 战胜末尾重叠的 "街"。
        cand = (pos + len(tok), len(tok), pos)
        if best is None or cand > best:
            best = cand
    return None if best is None else (best[2], best[1])


def find_admin_end(s: str, end: int, street_start: int | None = None) -> int:
    candidates: list[tuple[int, str]] = []
    for i in range(end):
        for tok in ADMIN_TOKENS:
            if s.startswith(tok, i) and i + len(tok) <= end:
                candidates.append((i + len(tok), tok))
                break
    if not candidates:
        return 0

    last_pos, last_tok = max(candidates, key=lambda x: x[0])
    # "中关村大街" 这类名字里，"村" 恰好贴着 street suffix。若把它当行政后缀，
    # street 会退化成 "大街"。此时回退到更靠前的强行政后缀（省/市/区/县）。
    if (
        street_start is not None
        and last_pos == street_start
        and last_tok in ("街道", "村", "镇", "乡")
    ):
        stronger = [p for p, tok in candidates if p < street_start and tok in ("省", "市", "区", "县", "自治州", "地区")]
        if stronger:
            return max(stronger)
    return last_pos


def scan_number(s: str, start: int) -> tuple[str, int]:
    if start >= len(s) or not s[start].isdigit():
        return "", start
    out: list[str] = []
    i = start
    while i < len(s):
        ch = s[i]
        if ch.isdigit() or ("a" <= ch <= "z") or ("A" <= ch <= "Z") or ch in "-#":
            out.append(ch)
            i += 1
        else:
            break
    return "".join(out), i


def parse_addr(raw: str) -> dict[str, str]:
    s = norm(raw)
    st = find_street(s)
    street_end = st[0] + st[1] if st else None
    admin_end = find_admin_end(s, st[0] if st else len(s), st[0] if st else None)
    admin = s[:admin_end].strip()

    if st:
        street = s[admin_end:street_end].strip()
        number, p = scan_number(s, street_end)
    else:
        street = ""
        number, p = scan_number(s, admin_end)

    if s.startswith("号", p) or s.startswith("號", p):
        p += 1
    extra = s[p:].strip()
    core = (street + number).strip()
    return {
        "raw": s,
        "admin": admin,
        "street": street,
        "number": number,
        "extra": extra,
        "core": core,
    }


def categories_for(kind: int, sub: int) -> tuple[int, ...]:
    base = KIND_CATEGORY.get(kind, (20,))
    if kind == 11:
        return base + SUB_CATEGORY.get(sub, (20,))
    return base
