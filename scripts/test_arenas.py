"""After a fresh USA lift, run with python3 scripts/test_arenas.py [game-dir].
Needs a host C compiler. Extract code and data only into a temporary directory.
"""
from hashlib import sha1
from heapq import heappop, heappush
from math import cos, dist, radians, sin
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


def pak_entry(archive, name):
    entry = next(e for e in read_pak(archive)[1] if e["name"] == name)
    return archive[entry["position"]:entry["position"] + entry["length"]]


def check_pads(raw, rooms, used):
    _, n, links = unpack_from("<3I", raw, 0)
    pads = [unpack_from("<III", raw, 12 + 32*i) for i in range(n)]
    yard = {p for p, _, room in pads if room in rooms}
    edges = {}
    for i in range(links):
        flags, a, b = unpack_from("<III", raw, 12 + 32*n + 20*i)
        if a in yard and b in yard:
            edges.setdefault(a, set()).add(b)
            if not flags & 2:
                edges.setdefault(b, set()).add(a)
    assert len(used) == len(set(used))
    for root in used:
        seen, todo = {root}, [root]
        while todo:
            more = edges.get(todo.pop(), set()) - seen
            seen |= more
            todo += more
        assert set(used) <= seen, (root, set(used) - seen)


def check_bases(raw, rooms, bases, teams, small):
    """The bases are well apart by two separate routes, each team near its own."""
    _, n, links = unpack_from("<3I", raw, 0)
    pads = {unpack_from("<I", raw, 12 + 32*i)[0]: unpack_from("<II3f", raw, 12 + 32*i + 4) for i in range(n)}
    edges = {}
    for i in range(links):
        _, a, b = unpack_from("<III", raw, 12 + 32*n + 20*i)
        if a in pads and b in pads and pads[a][1] in rooms and pads[b][1] in rooms:
            edges.setdefault(a, set()).add(b)
            edges.setdefault(b, set()).add(a)

    def walk(root, closed=()):
        far, back, todo = {root: 0}, {}, [(0, root)]
        while todo:
            so_far, a = heappop(todo)
            for b in edges.get(a, ()):
                d = so_far + dist(pads[a][2:], pads[b][2:])
                if b not in closed and d < far.get(b, 1e9):
                    far[b], back[b] = d, a
                    heappush(todo, (d, b))
        return far, back

    (one, back), (two, _) = walk(bases[0]), walk(bases[1])
    assert (50 if small else 60) < one[bases[1]] < 160
    route = [bases[1]]
    while route[-1] != bases[0]:
        route.append(back[route[-1]])
    middle = set(route[len(route)//4:3*len(route)//4])
    assert walk(bases[0], middle)[0][bases[1]] < 1.5*one[bases[1]]
    for team, own, other in ((teams[:6], one, two), (teams[6:], two, one)):
        for pad in team:
            assert (3 if small else 5) < own[pad] < 40 and other[pad] > own[pad] + (8 if small else 15), (pad, own[pad], other[pad])


def walls(level, height):
    """Where the level's triangles cross a height, as (x, z) pairs."""
    model = unpack_from("<3I", level, 0)[1]
    lines = []
    for room in range((len(level) - model) // 0xB0):
        table = unpack_from("<I", level, model + 0xB0*room)[0]
        for piece in range(unpack_from("<I", level, table)[0] if table else 0):
            at = table - 0x9C*(piece + 1)
            for section in range(3):
                record = unpack_from("<I", level, at + 0x14 + 4*section)[0]
                position = unpack_from("<I", level, at + 0x28 + 0x14*section)[0]
                while record and position:
                    _, _, start, count, kind = unpack_from("<hhHhh", level, record)
                    record += 10
                    if kind < 0:
                        break
                    v = [unpack_from("<3fI", level, position + 16*(start + k)) for k in range(count)]
                    for k in range(2, count):
                        if v[k][3] & 0x8000:
                            continue
                        cross = []
                        for p, q in ((v[k-2], v[k-1]), (v[k-1], v[k]), (v[k], v[k-2])):
                            if (p[1] - height)*(q[1] - height) < 0:
                                t = (height - p[1])/(q[1] - p[1])
                                cross.append((p[0] + t*(q[0] - p[0]), p[2] + t*(q[2] - p[2])))
                        if len(cross) == 2:
                            lines.append(cross)
    return lines


def check_gates(level, gate_model, gates):
    """The gates stand end to end, reach into the rock on both sides at every
    height a player or a shot could use, and come out of it nowhere."""
    leaf = [unpack_from("<3f", gate_model, base + 16*i) for base in (0x25C, 0x18F8) for i in range(108)]
    low, high = min(p[0] for p in leaf), max(p[0] for p in leaf)
    assert abs(low) < 0.01 and abs(high - 3) < 0.01 and max(p[1] for p in leaf) > 3
    (x, _, z, yaw), (x2, _, z2, yaw2) = gates
    dx, dz = cos(radians(yaw)), -sin(radians(yaw))
    assert yaw == yaw2 and abs(x + 3*dx - x2) < 0.01 and abs(z + 3*dz - z2) < 0.01
    for height in (0.3, 0.6, 1.0, 1.5, 2.0, 2.5, 2.9):
        hits = []
        for (ax, az), (bx, bz) in walls(level, height):
            ex, ez = bx - ax, bz - az
            den = dx*ez - dz*ex
            if abs(den) > 1e-9:
                along = ((ax - x)*ez - (az - z)*ex)/den
                if -1e-6 <= ((ax - x)*dz - (az - z)*dx)/den <= 1 + 1e-6 and -1 < along < 7:
                    hits.append(along)
        first, last = max(h for h in hits if h < 3), min(h for h in hits if h > 3)
        assert 0.2 < first < 1 and 5 < last < 5.8, (height, sorted(hits))
        assert not [h for h in hits if last + 0.15 < h < 6 or 0 < h < first - 0.15], (height, sorted(hits))


def check_doors(level, model, gates):
    """Each door fills its arch from edge to edge, inside the wall."""
    points, at = [], 0x120
    while unpack_from("<I", model, at + 12)[0] >> 16 == 0x3F80:
        points.append(unpack_from("<3f", model, at))
        at += 16
    low, high = [min(p[i] for p in points) for i in range(3)], [max(p[i] for p in points) for i in range(3)]
    assert len(points) > 40 and abs(low[0]) < 0.01 and abs(high[0] - 2) < 0.01
    assert abs(low[1]) < 0.01 and high[1] > 2.7 and high[2] - low[2] < 0.3
    for x, y, z, yaw in gates:
        assert yaw == 0
        for height in (0.3, 1.0, 1.8, 2.3):
            lines = walls(level, y + height)
            hits = {round(a[0] + (z - a[1])/(b[1] - a[1])*(b[0] - a[0]), 2)
                    for a, b in lines if (a[1] - z)*(b[1] - z) < 0}
            hits = sorted(h for h in hits if x - 0.5 < h < x + 2.5)
            assert len(hits) == 2 and abs(hits[0] - x) < 0.02 and abs(hits[1] - x - 2) < 0.02, hits


def check_chicago(level, archive, gates, blocks):
    """Gates and blocked doors leave no way out: each spans its opening at
    every height a player or a shot could use, its ends inside the walls."""
    def extent(name):
        model, points, at = pak_entry(archive, name), [], 0
        while at < len(model) - 15:
            run = at
            while run < len(model) - 15 and unpack_from("<I", model, run + 12)[0] >> 16 == 0x3F80:
                run += 16
            if run - at > 80:
                points += [unpack_from("<3f", model, k) for k in range(at, run, 16)]
            at = max(run, at + 4)
        return [(min(p[i] for p in points), max(p[i] for p in points)) for i in range(3)]

    def crossings(y, axis, at):
        """Walls met along a line: axis 0 runs along x at a z, 1 along z at an x."""
        return sorted(a[axis] + (at - a[1-axis])/(b[1-axis] - a[1-axis])*(b[axis] - a[axis])
                      for a, b in walls(level, y) if (a[1-axis] - at)*(b[1-axis] - at) < 0)

    (left, right), (_, top), _ = extent("ob/gangster/gangstergate.xbr")
    assert abs(left + 3.32) < 0.01 and abs(right - 3.32) < 0.01 and top > 2.9
    (x, y, z, yaw), (x2, _, z2, yaw2) = gates
    assert yaw == yaw2 == 0 and z == z2 and abs(x2 - x - (right - left)) < 0.01
    for height in (0.35, 0.6, 1.0, 1.5, 2.0, 2.5, 2.9):
        hits = crossings(height, 0, z)
        west, east = max(h for h in hits if h < 53), min(h for h in hits if h > 53)
        assert x + left < west - 0.5 and east + 0.5 < x2 + right, (height, west, east)
        assert east - west > 10
    (left, right), (_, top), depth = extent("ob/gangster/gangsterfakedoor.xbr")
    assert abs(left) < 0.01 and abs(right - 2) < 0.01 and top > 3.4
    assert len(blocks) == 2
    for x, y, z, yaw in blocks:
        assert abs(yaw - 90) < 0.01             # its width runs towards -z
        for height in (0.3, 1.0, 1.8, 2.3):
            hits = crossings(y + height, 1, x - 0.05)
            near, far = min(h for h in hits if h > z - 1), max(h for h in hits if h < z - 1)
            assert 1.5 < near - far < 2.1 and near < z + 0.02 and far > z - 2.08, (x, height, far, near)


def check_neotokyo(level, archive, gates):
    """The sliding doors fill the tunnel and the passage's mouth at every
    height, up to the ceiling but for less than a hand's breadth."""
    model, points, at = pak_entry(archive, "ob/neotokyo/door_slide1.xbr"), [], 0
    while at < len(model) - 15:
        run = at
        while run < len(model) - 15 and unpack_from("<I", model, run + 12)[0] >> 16 == 0x3F80:
            run += 16
        if run - at > 80:
            points += [unpack_from("<3f", model, k) for k in range(at, run, 16)]
        at = max(run, at + 4)
    half, top = max(p[0] for p in points), max(p[1] for p in points)
    assert 1.1 < half < 1.12 and abs(min(p[0] for p in points) + half) < 0.01
    assert 2.4 < top < 2.45 and abs(min(p[1] for p in points)) < 0.01

    def filled(group, z, inside, floor, ceiling):
        for tenth in range(int(floor*10) + 2, int(ceiling*10)):
            y = tenth/10
            hits = [a[0] + (z - a[1])/(b[1] - a[1])*(b[0] - a[0])
                    for a, b in walls(level, y + 0.003) if (a[1] - z)*(b[1] - z) < 0]
            west, east = max(h for h in hits if h < inside), min(h for h in hits if h > inside)
            at = west
            for x in sorted(x for x, bottom, _, _ in group if bottom <= y <= bottom + top):
                assert x - half < at + 0.01, (z, y, west, east, at)
                at = max(at, x + half)
            assert at > east, (z, y, west, east, at)
        assert ceiling - max(g[1] for g in group) - top < 0.1

    assert len(gates) == 7 and all(g[3] == 0 for g in gates)
    filled(gates[:3], 37, -3, -3.2, -0.7)
    filled(gates[3:], -56.3, 22.2, -5.45, -2.45)


def main(game):
    # Run the lifted selector, unlock check, selection action and both
    # descriptor lookups. Use the native profile and reward checks.
    names = {"00094360_gen", "000941F0", "000DEA80_gen", "000DEAE0",
             "001AEA70", "001AE6D0", "00195540", "00194F10", "000A9700",
             "001AE600", "001AE680", "0003CEF0",
             "0012FF30_gen", "0012FE70", "000DF210", "000DFC10", "0008C1C0"}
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
    west = (game / "data/arcade/l_32_AR.pak").read_bytes()
    notre = (game / "data/arcade/l_34_AR.pak").read_bytes()
    story = game / "data/story/l_34_ST.pak"
    streets = game / "data/story/l_20_ST.pak"
    common = game / "data/arcade/l_100.pak"
    chicago = streets.read_bytes()
    tokyo = game / "data/story/l_38_ST.pak"
    pads = {38: pak_entry(tokyo.read_bytes(), "pad/data/level38.raw"),
            20: pak_entry(chicago, "pad/data/level20.raw"),
            34: pak_entry(notre, "pad/data/level34.raw"),
            32: pak_entry(west, "pad/data/level32.raw"),
            35: pak_entry((game / "data/arcade/l_35_AR.pak").read_bytes(), "pad/data/level35.raw")}
    with TemporaryDirectory() as tmp:
        work = Path(tmp)
        (work / "guest.bin").write_bytes(guest_memory(game))
        (work / "level32.raw").write_bytes(pads[32])
        (work / "level34.raw").write_bytes(pads[34])
        (work / "level20.raw").write_bytes(pads[20])
        (work / "level38.raw").write_bytes(pads[38])
        (work / "lift.inc").write_text("\n".join(bodies + [wrappers]))
        subprocess.run(["cc", "-std=c11", "-I", GEN, "-I", work,
                        ROOT / "scripts/test_arenas.c", "-lm", "-o", work / "arenas"],
                       check=True)
        output = subprocess.check_output([work / "arenas", game / "data/arcade/l_105.pak",
                                          work / "level32.raw", work / "level34.raw", story, streets, common, work / "level20.raw",
                                          tokyo, work / "level38.raw"],
                                         cwd=work, text=True)
    # Every file all the Arcade packs share is in one a match in Chicago or NeoTokyo has.
    names = lambda path: {e["name"] for e in read_pak(path.read_bytes())[1]}
    shared = set.intersection(*(names(p) for p in (game / "data/arcade").glob("l_*_AR.pak")))
    for pack in (streets, tokyo):
        have = names(pack).union(*(names(game / "data" / p) for p in ("gun.pak", "chr.pak", "sounds.pak")))
        assert shared - have == {f"textures/misc/{n}.xbt" for n in
                                 ("blueteam", "fade_circle_64x64", "greenteam", "redteam", "yellowteam")}
    gates = {}
    blocks = []
    checked = []
    door = None
    rooms = {35: {1, 2, 43, 44, 45, 46}, 32: {0, 12, 14, 18, 19, 22, 23, 35, 37},
             34: {*range(10), 23, 24},
             38: {*range(11), 11, 13, *range(15, 21), 22, 23, 27},
             20: {4, 7, 8, 9, 11, 14, 16, 19, 23, 27, 29, 30, 31, 32, 34, 39}}
    for line in output.splitlines():
        kind, *values = line.split()
        if kind == "door":
            door = tuple(map(int, values))
        elif kind == "block":
            blocks.append(tuple(map(float, values)))
        elif kind.startswith("gate"):
            gates.setdefault(int(kind[4:]), []).append(tuple(map(float, values)))
        elif kind.startswith("bases"):
            level, spots = int(kind[5:]), list(map(int, values))
            check_bases(pads[level], rooms[level], spots[:2], spots[2:], level == 35)
            checked.append(kind)
        else:
            level = int(kind.split(":")[0])
            check_pads(pads[level], rooms[level], list(map(int, values)))
            checked.append(kind)
    assert len(checked) == len(set(checked)) == 5*5 + 5
    check_gates(pak_entry(west, "bg/level32/level32.xbr"),
                pak_entry(west, "ob/western/westerndoublegate.xbr"), gates[32])
    model = story.read_bytes()[door[1]:door[1] + door[0]]
    assert model == pak_entry(story.read_bytes(), "ob/notredame/ndamedoor2.xbr")
    # The one texture the door names is in the Arcade pack.
    assert unpack_from("<5I", model, 0xC)[0] == 2353 and pak_entry(notre, "textures/2353.xbt")
    check_doors(pak_entry(notre, "bg/level34/level34.xbr"), model, gates[34])
    check_chicago(pak_entry(chicago, "bg/level20/level20.xbr"), chicago, gates[20], blocks)
    check_neotokyo(pak_entry(tokyo.read_bytes(), "bg/level38/level38.xbr"), tokyo.read_bytes(), gates[38])
    print("Siberia Dam, Wild West, Notre Dame, Chicago and NeoTokyo: native Arcade list, fresh profile, click, "
          "descriptors, weapons, pictures and paths passed in every mode but Assault; bot pads, gates, doors and scenery passed")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "game")
