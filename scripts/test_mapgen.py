#!/usr/bin/env python3
"""The MapMaker randomizer and the kept runs, on the user's own disc.

    python3 scripts/test_mapgen.py <game-dir> [--old <recomp_manual.c>]

Linux or WSL, with a C compiler and the USA lift. With --old (an earlier
src/recomp_manual.c, beside the headers it includes), the maps the same
seeds give are compared byte for byte.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from struct import iter_unpack, unpack_from
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import ts2mapgen  # noqa: E402


def memory(xbe):
    base, = unpack_from("<I", xbe, 0x104)
    count, at = unpack_from("<2I", xbe, 0x11C)
    ram = bytearray(0x800000)
    for i in range(count):
        _, va, size, raw, length = unpack_from("<5I", xbe, at - base + 56*i)
        ram[va:va + length] = xbe[raw:raw + length]
    return ram


def counts(ram, pads):
    """What src/ts2_mapsize.h should say of each tile type."""
    out = []
    for t in range(30):
        most = [0, 0, 0]
        for s in range(1, 6):
            raw = pads[f"pad/data/tile{s}_{t + 1}.raw"]
            n, links = unpack_from("<2I", raw, 4)
            spots, = unpack_from("<I", raw, 12 + 32*n + 20*links)
            ids = {unpack_from("<I", raw, 12 + 32*i)[0] for i in range(n)}
            at, ties = unpack_from("<I", ram, 0x347650 + 4*t)[0], set()
            while unpack_from("<h", ram, at)[0] > 0:
                ties.add(unpack_from("<h", ram, at)[0])
                at += 8
            most = [max(a, b) for a, b in zip(most, (n, links + len(ties & ids), spots))]
        out.append(tuple(most))
    return out


def main():
    a = argparse.ArgumentParser()
    a.add_argument("game", type=Path)
    a.add_argument("--old", type=Path)
    a.add_argument("--seeds", type=int, default=240)
    a = a.parse_args()
    ram = memory((a.game / "default.xbe").read_bytes())
    pads = ts2mapgen.pak_files(str(a.game / "data/arcade/l_100.pak"))
    text = (ROOT / "src/ts2_mapsize.h").read_text().split("k_ts2_map_tiles[30][3] = {")[1].split("};")[0]
    table = eval("[" + text.replace("{", "(").replace("}", ")") + "]")
    assert table == counts(ram, pads), "ts2_mapsize.h does not match the disc"
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        (work / "ram").write_bytes(ram)

        def build(name, manual, *more):
            subprocess.run(["cc", "-O1", "-ffunction-sections", "-fdata-sections", "-w", f'-DMANUAL="{manual}"', *more,
                            f"-I{ROOT}/src", f"-I{ROOT}/src/recomp", f"-I{ROOT}/xboxrecomp/include", str(ROOT / "scripts/test_mapgen.c"),
                            "-Wl,--gc-sections", "-lm", "-o", str(work / name)], check=True)

        def run(name, lo, hi, size, best):
            out = Path(tempfile.mkdtemp(dir=work))
            r = subprocess.run([work / name, a.game, work / "ram", out, *map(str, (lo, hi, size, best))],
                               capture_output=True, text=True)
            assert r.returncode == 0, (name, lo, size, best, r.stdout[-300:], r.stderr[-300:])
            return r.stdout

        def maps(name, size, best, count):
            step = max(1, count // 8)
            jobs = [pool.submit(run, name, i, min(i + step, count + 1), size, best) for i in range(1, count + 1, step)]
            return [line.split() for j in jobs for line in j.result().splitlines()]

        builds = [("new", (ROOT / "src/recomp_manual.c").resolve())]
        if a.old:
            builds.append(("old", a.old.resolve(), "-DOLD"))
        with ThreadPoolExecutor(8) as pool:
            list(pool.map(lambda b: build(*b), builds))
            print(run("new", 0, 0, 0, 0).strip())
            for size in range(4):
                new = maps("new", size, 0, a.seeds)
                made = sum(m[1] == "1" for m in new)
                assert made == len(new), (size, made)
                if a.old:
                    old = maps("old", size, 0, a.seeds)
                    assert [m[:7] for m in old] == [m[:7] for m in new], size
                print(f"size {size}: {made} maps, {sum(int(m[2]) for m in new)/made:.1f} tiles on average"
                      + (", the same as before" if a.old else ""))
                if size == 3:
                    huge = new
            giant = maps("new", 4, 0, a.seeds)
            assert all(m[1] == "1" and int(m[5]) <= 4750 for m in giant)
            print(f"Giant: {sum(int(m[2]) for m in giant)/len(giant):.1f} tiles on average (Huge "
                  f"{sum(int(m[2]) for m in huge)/len(huge):.1f}), {max(int(m[2]) for m in giant)} at most, "
                  f"saves to {max(int(m[3]) for m in giant)} of 8160 bytes")
            few = max(40, a.seeds // 4)
            scores = [maps("new", 1, best, few) for best in range(3)]
            assert all(m[1] == "1" for s in scores for m in s)
            for one, three, ten in zip(*scores):
                assert float(one[7]) <= float(three[7]) + 0.01 and float(three[7]) <= float(ten[7]) + 0.01
            print("Best of one, three, ten: " + ", ".join(f"{sum(float(m[7]) for m in s)/few:.1f}" for s in scores)
                  + " of 100 on average")


if __name__ == "__main__":
    main()
