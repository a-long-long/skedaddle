#!/usr/bin/env python3
"""地形栅格全链路判据：合成 SRTM .hgt → gen_terrain → .terr 头/像素。

为什么用合成数据：真实 SRTM 下载依赖网络，而“生成器→运行时消费格式”是可
离线钉死的。这里只验证 gen_terrain 的产物契约（TERR 头、N、kind、非零像素），
不伪造真实地形，也不写进 products/。

  python3 scripts/terrain_chain_check.py    # 正常：TERRAIN-OK
"""

import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.environ.get("SKEDADDLE_BUILD_DIR", os.path.join(ROOT, "build"))
GEN = os.path.join(BUILD, "skedaddle_gen_terrain")
N = 5


def write_hgt(path):
    """写一张 N×N 大端 int16 的 .hgt；斜坡保证 slope/hillshade 非常量。"""
    with open(path, "wb") as f:
        for row in range(N):
            for col in range(N):
                f.write(struct.pack(">h", row * 100 + col * 10))


def read_terr(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 64:
        return None, "文件不足 64 字节"
    if data[:4] != b"TERR":
        return None, "magic 不是 TERR"
    ver, kind, n, nlat = struct.unpack_from("<IIII", data, 4)
    if ver != 1:
        return None, "version=%d" % ver
    if n != N or nlat != N:
        return None, "N=%d/%d" % (n, nlat)
    if kind not in (0, 1):
        return None, "kind=%d" % kind
    pixels = data[64:]
    if len(pixels) != N * N:
        return None, "像素数=%d" % len(pixels)
    if not any(pixels):
        return None, "像素全 0"
    return (kind, n), ""


def main():
    if not os.path.isfile(GEN):
        print("TERRAIN-FAIL 找不到生成器 %s" % GEN)
        return 1
    tmp = tempfile.mkdtemp(prefix="sk_terrain_chain_")
    hgt_dir = os.path.join(tmp, "hgt")
    out_dir = os.path.join(tmp, "out")
    os.makedirs(hgt_dir)
    os.makedirs(out_dir)
    write_hgt(os.path.join(hgt_dir, "N0E0.hgt"))

    p = subprocess.run(
        [GEN, "--out-dir=" + out_dir, "--hgt-dir=" + hgt_dir,
         "--bbox=0,0,0,0", "--kind=both"],
        cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if p.returncode != 0:
        print("TERRAIN-FAIL 生成器 rc=%d\n%s" % (p.returncode, p.stdout[-800:]))
        return 1

    fails = []
    seen = []
    for name in ("hillshade_N0E0.terr", "slope_N0E0.terr"):
        path = os.path.join(out_dir, name)
        info, err = read_terr(path) if os.path.isfile(path) else (None, "缺失")
        if info is None:
            fails.append("%s: %s" % (name, err))
        else:
            seen.append("%s(kind=%d,N=%d)" % (name, info[0], info[1]))

    if fails:
        print("TERRAIN-FAIL " + "；".join(fails))
        return 1
    print("TERRAIN-OK " + " ".join(seen))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print("TERRAIN-FAIL %s" % exc, file=sys.stderr)
        raise SystemExit(1)
