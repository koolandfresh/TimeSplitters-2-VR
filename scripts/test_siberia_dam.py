"""After a fresh USA lift, run with python3 scripts/test_siberia_dam.py [game-dir].
Needs a host C compiler. Extract code and data only into a temporary directory.
"""
from hashlib import sha1
from pathlib import Path
import re
from struct import unpack_from
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.ts2pak import read_pak

GEN = ROOT / "src/recomp/gen"


def guest_memory(game):
    image = (game / "default.xbe").read_bytes()
    assert sha1(image).hexdigest() == "3ec95fe3ae9e7794d83a5b489ad8583f352e0c18"
    memory = bytearray(0x800000)
    count, headers = unpack_from("<II", image, 0x11c)
    for i in range(count):
        addr, _, offset, size = unpack_from("<4I", image, headers - 0x10000 + 56*i + 4)
        memory[addr:addr + size] = image[offset:offset + size]
    return memory


def check_pads(game, used):
    archive = (game / "data/arcade/l_35_AR.pak").read_bytes()
    entry = next(e for e in read_pak(archive)[1] if e["name"] == "pad/data/level35.raw")
    start = entry["position"]
    _, n, links = unpack_from("<3I", archive, start)
    pads = [unpack_from("<III", archive, start + 12 + 32*i) for i in range(n)]
    yard = {p for p, _, room in pads if room in (1, 2, 43, 44, 45, 46)}
    edges = set()
    for i in range(links):
        flags, a, b = unpack_from("<III", archive, start + 12 + 32*n + 20*i)
        if a in yard and b in yard:
            edges.add((a, b))
            if not flags & 2:
                edges.add((b, a))
    assert len(used) == len(set(used))
    for root in used:
        seen = {root}
        while True:
            more = {b for a, b in edges if a in seen} - seen
            if not more:
                break
            seen.update(more)
        assert set(used) <= seen, (root, set(used) - seen)


def main(game):
    # Run the lifted selector, unlock check, selection action and both
    # descriptor lookups. Use the native profile and reward checks.
    names = {"00094360_gen", "000941F0", "000DEA80_gen", "000DEAE0",
             "001AEA70", "001AE6D0", "00195540", "00194F10", "000A9700",
             "001AE600", "001AE680", "0003CEF0"}
    bodies = []
    for chunk in GEN.glob("recomp_*.c"):
        source = chunk.read_text()
        for name in sorted(names):
            match = re.search(r"^void sub_" + name + r"\(void\)\s*\{.*?^\}", source, re.M | re.S)
            if match:
                bodies.append(match.group())
                names.remove(name)
        if not names:
            break
    assert not names, f"Relift the USA game first. Missing {names}"
    overrides = (ROOT / "config/us/overrides.inc").read_text()
    wrappers = overrides[overrides.index("void sub_00094360(void)"):].split("\n\n", 1)[0]
    with TemporaryDirectory() as tmp:
        work = Path(tmp)
        (work / "guest.bin").write_bytes(guest_memory(game))
        (work / "lift.inc").write_text("\n".join(bodies + [wrappers]))
        subprocess.run(["cc", "-std=c11", "-I", GEN, "-I", work,
                        ROOT / "scripts/test_siberia_dam.c", "-lm", "-o", work / "dam"],
                       check=True)
        output = subprocess.check_output([work / "dam", game / "data/arcade/l_105.pak"],
                                         cwd=work, text=True)
        check_pads(game, [int(s) for s in output.split()])
    print("Siberia Dam: native Arcade list, fresh profile, click, descriptors, preview and yard paths passed")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "game")
