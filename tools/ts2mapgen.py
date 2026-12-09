"""Generate a random TimeSplitters 2 MapMaker arena as a map save (USA disc).

    py -3 tools/ts2mapgen.py --game game --out <UDATA>/4553000a --seed 4821
        [--style mixed|corridors|open|maze|rooms] [--floors 1-3]
        [--size small|medium|large] [--tileset 0-4] [--guns 16,22,13,10,20]
        [--name "Random 4821"] [--preview map.png]

Writes one MapMaker save (a folder named from the save's name) into the
title's saves: it appears in MapMaker's Load list (Xbox hard disk) and can
be played there (Play Map: Deathmatch, Team Deathmatch...) or opened in the
editor. Everything is read from the player's own disc: the tile catalogue
and the save image from default.xbe, each tile's item spots from
data/arcade/l_100.pak, and the chunks this does not make (the story enemy
types, logic and light palette) from the first built-in map in
data/arcade/l_102.pak. Nothing of the game is in this file. --preview
draws each floor from above (needs Pillow); --out may be left out with it.

The game has the same generator in C (src/recomp_manual.c, ts2_mapgen_*,
the VR menu's MAPMAKER tab), built the same way; the two are kept alike,
not bit for bit (their random numbers differ).

How a map is made (docs/vr/ts2-game-hooks.md, section 11): a buffer of
chunks -- the version, the settings (0x364 bytes: the modes it supports,
the tile count, the tile set, the five guns as weapon slots, the name...),
the tiles (20 bytes each: type, x, z, floor, rotation, the doorways left
open, the item count, the light) each followed by its items (12 bytes:
type, spot id, a parameter) -- then a CRC-32 and an HMAC-SHA1 with a key of
16 zero bytes (the port's XboxSignatureKey). The game builds the geometry,
rooms, pickups and the bots' navigation from the tiles when it loads.

Tiles: 30 types in a catalogue in the XBE, each filling a box of cells
(width x depth x floors; upper tiles need nothing under them); a doorway is
(side, x, z, floor, width) on the box's edges -- side 1 north (z is the
edge line, x the first column), 2 east (x the line, z the first row), 3
south, 4 west; width 1 a door, 3 a wide opening. A rotation turns a tile a
quarter clockwise (north to east), its width and depth swapped; the tile's
x, z is its corner after turning. Two doorways join when they face each
other on the same floor, line, first cell and width.

The layout: a palette of tile types picked for the map (the editor's
memory meter charges each new type in full and a repeat a third, so a map
can afford about a dozen), then features grown from open doorways --
corridor runs that twist and branch, rooms, open areas of joined big
tiles, maze blocks of single cells, stairs and ramps to other floors --
and corridors that close loops between open doorways. Player starts are
spread out, the guns, ammo, health and armour put on the tiles' own spots.
Tried on the PC: saved, listed, loaded, played with bots, opened in the
editor.
"""
import argparse, hashlib, hmac, os, random, struct, sys, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ts2pak import read_pak  # noqa: E402

USA_SHA1 = '3ec95fe3ae9e7794d83a5b489ad8583f352e0c18'
TILE_TABLE = 0x3476C8       # 30 definitions of 0x98 bytes
SAVE_IMAGE = 0x4C6D00       # the XBE's mapmakersave section, 4096 bytes
OPP = {1: 3, 3: 1, 2: 4, 4: 2}
OUT = {1: (0, -1), 2: (1, 0), 3: (0, 1), 4: (-1, 0)}     # a side's outward step
GRID = (-10, 10)            # x and z: cells -10..9

# The tile types by what they are for.
SMALL = [2, 1, 9, 17]       # 1x1: straight, corner, T, cross
CORRIDOR = [2, 0]           # straight: one cell, two cells
ROOMS = [3, 4, 28, 6]       # small room, T room, double-height room, big room
LARGE = [12, 16, 20, 22, 23, 24, 21, 26, 13, 11, 25]   # 3x3 areas (wide openings)
ADAPTERS = [18, 10, 15]     # a door to a wide opening
STAIRS = [14, 5, 7, 8, 21, 26]   # ramp, stair room, trench ramp, core, the large ramps
STYLES = ['mixed', 'corridors', 'open', 'maze', 'rooms']
SIZES = {'small': 24, 'medium': 38, 'large': 54}


class Xbe:
    def __init__(self, path):
        self.b = open(path, 'rb').read()
        if hashlib.sha1(self.b).hexdigest() != USA_SHA1:
            raise SystemExit('this needs the USA default.xbe (SHA-1 %s)' % USA_SHA1)
        base = struct.unpack_from('<I', self.b, 0x104)[0]
        n = struct.unpack_from('<I', self.b, 0x11C)[0]
        sh = struct.unpack_from('<I', self.b, 0x120)[0] - base
        self.secs = [struct.unpack_from('<IIIII', self.b, sh + i * 56)[1:] for i in range(n)]

    def rd(self, va, n):
        for v, vs, ra, rs in self.secs:
            if v <= va < v + vs:
                return self.b[ra + va - v: ra + va - v + n]
        raise ValueError('no section holds %#x' % va)


def pak_files(path):
    data = open(path, 'rb').read()
    _, entries, _ = read_pak(data)
    return {e['name'].lower(): data[e['position']: e['position'] + e['length']] for e in entries}


# ---- tiles ------------------------------------------------------------------
def base_def(xbe, t):
    a = TILE_TABLE + 0x98 * t
    w, d, lv = struct.unpack('<III', xbe.rd(a, 12))
    filenum = struct.unpack('<I', xbe.rd(a + 0x2C, 4))[0]
    cost = struct.unpack('<4I', xbe.rd(a + 0x30, 16))
    nd = struct.unpack('<I', xbe.rd(a + 0x40, 4))[0]
    doors = [struct.unpack('<BBBbB', xbe.rd(a + 0x44 + 5 * k, 5)) for k in range(min(nd, 16))]
    return dict(w=w, d=d, lv=lv, file=filenum, cost=cost, doors=doors)


def rotate(df):
    """A quarter turn clockwise: north to east."""
    w, d = df['w'], df['d']
    doors = []
    for (side, x, z, l, wid) in df['doors']:
        if side == 1:
            doors.append((2, d, x, l, wid))
        elif side == 2:
            doors.append((3, d - 1 - z - (wid - 1), w, l, wid))
        elif side == 3:
            doors.append((4, 0, x, l, wid))
        elif side == 4:
            doors.append((1, d - 1 - z - (wid - 1), 0, l, wid))
        else:
            doors.append((side, x, z, l, wid))
    out = dict(df)
    out.update(w=d, d=w, doors=doors)
    return out


def tile_defs(xbe):
    defs = []
    for t in range(30):
        rs = [base_def(xbe, t)]
        for _ in range(3):
            rs.append(rotate(rs[-1]))
        defs.append(rs)
    return defs


def read_pads(pad):
    """A tile's pad file: its navigation pads (8 words each: id, kind, ...,
    x, y, z in units, 6 a cell and 5 a floor), the links between them (5
    words: flags, from, to, ...; flags 0x10002 a drop, walked from -> to
    only, always down a floor or more; 0x10000 both ways) and its item spots
    (8 words: id 9001 and up, 0x801, the pad it stands by, ...). Pads by id,
    links (from, to, one way), spots (id, pad)."""
    w = struct.unpack_from('<%dI' % (len(pad) // 4), pad)
    n, nl = w[1], w[2]
    pads = {}
    for i in range(n):
        o = 3 + 8 * i
        pads[w[o]] = struct.unpack_from('<3f', pad, (o + 3) * 4)
    links = [(w[3 + 8 * n + 5 * k + 1], w[3 + 8 * n + 5 * k + 2], bool(w[3 + 8 * n + 5 * k] & 2))
             for k in range(nl)]
    o = 3 + 8 * n + 5 * nl
    spots = []
    if o < len(w):
        spots = [(w[o + 1 + 8 * i], w[o + 3 + 8 * i]) for i in range(w[o])
                 if o + 8 * i + 8 < len(w) and w[o + 1 + 8 * i] >= 9001]
    return pads, links, spots


def tile_graph(df, raw):
    """A tile's walking graph: its pads, and a node for each doorway (k, as
    ('d', k)) joined both ways to the pads by it (its edge's middle, its
    floor's height); a link both ways, a drop one way. Returns the edges
    (node -> set of nodes), the pads by each doorway, the item spots."""
    pads, links, spots = read_pads(raw) if raw else ({}, [], [])
    out = {p: set() for p in pads}
    for a, b, one in links:
        if a in out and b in out:
            out[a].add(b)
            if not one:
                out[b].add(a)
    near = []
    for k, (side, x, z, dl, wid) in enumerate(df['doors']):
        if side in (1, 3):
            px, pz = x * 6 + 3 * wid, z * 6
        else:
            px, pz = x * 6, z * 6 + 3 * wid
        py = dl * 5
        ps = [p for p, (x2, y2, z2) in pads.items() if abs(y2 - py) <= 2.5 and (
            abs(x2 - px) <= 3 * wid and abs(z2 - pz) <= 2.5 if side in (1, 3)
            else abs(z2 - pz) <= 3 * wid and abs(x2 - px) <= 2.5)]
        near.append(ps)
        out[('d', k)] = set(ps)
        for p in ps:
            out[p].add(('d', k))
    return out, near, spots


def sccs(out):
    """Strongly connected components (Kosaraju): node -> component number."""
    order, seen = [], set()
    for s in out:
        if s in seen:
            continue
        seen.add(s)
        stack = [(s, iter(out[s]))]
        while stack:
            v, it = stack[-1]
            for w in it:
                if w not in seen:
                    seen.add(w)
                    stack.append((w, iter(out[w])))
                    break
            else:
                order.append(v)
                stack.pop()
    back = {v: set() for v in out}
    for v, ws in out.items():
        for w in ws:
            back[w].add(v)
    comp, c = {}, 0
    for s in reversed(order):
        if s in comp:
            continue
        stack = [s]
        comp[s] = c
        while stack:
            v = stack.pop()
            for w in back[v]:
                if w not in comp:
                    comp[w] = c
                    stack.append(w)
        c += 1
    return comp


def door_groups(defs, l100, tileset):
    """Where one can walk in each tile type, drops one way: its doorways and
    pads in groups one can go round both ways (strongly connected), a
    doorway standing by pads of two groups joining them. groups[t][k] is
    doorway k's group, -1 for a doorway with no pad by it (a drop, or a
    wall in all but name); closed[t] the groups with no way out of them
    inside the tile (no drop from them to elsewhere): a tile is entered
    only by those, so nothing in it can be fallen into and not left;
    padg[t] each pad's group, for the item spots; graphs[t] the graph
    itself, for the check of a whole map."""
    groups, closed, padg, graphs = [], [], [], []
    for t in range(30):
        df = defs[t][0]
        raw = l100.get('pad/data/tile%d_%d.raw' % (tileset + 1, df['file']))
        out, near, spots = tile_graph(df, raw)
        comp = sccs(out)
        groups.append([comp[('d', k)] if ps else -1 for k, ps in enumerate(near)])
        leaves = set(comp[v] for v, ws in out.items() for w in ws if comp[w] != comp[v])
        closed.append(set(comp.values()) - leaves)
        padg.append({p: comp[p] for p in out if not isinstance(p, tuple)})
        graphs.append((out, near, spots))
    return groups, closed, padg, graphs


def bit(side):
    return 1 << (side - 1)


# ---- the layout ---------------------------------------------------------------
class Layout:
    """Tiles on the editor's grid. A doorway where it lies is (side, floor,
    line, first cell, width), its tile and its index there."""

    def __init__(self, defs, rng, floors, palette, groups, closed, safe=True):
        self.defs, self.rng, self.floors, self.pal = defs, rng, floors, palette
        self.groups = groups            # door_groups: each doorway's walkable group
        self.closed = closed            # ... and the groups with no drop out of them
        self.safe = safe                # False: the rules before 3 Dec, for comparison
        self.reach = []                 # each tile's group reached from the map
        self.tiles = []                 # (type, x, z, floor, rotation)
        self.occ = {}                   # (x, z, floor) -> tile
        self.doors = {}                 # (side, floor, line, start, width) -> (tile, doorway)
        self.sum = [0, 0, 0, 0]
        self.seen = set()
        self.small = {}                 # a 1x1 tile's open sides -> (type, rotation)
        for t in SMALL:
            for r in range(4):
                m = 0
                for d in defs[t][r]['doors']:
                    m |= bit(d[0])
                self.small.setdefault(m, (t, r))

    def tile_doors(self, ti):
        t, x, z, l, r = self.tiles[ti]
        out = []
        for k, (side, dx, dz, dl, wid) in enumerate(self.defs[t][r]['doors']):
            if side in (1, 3):
                out.append((side, l + dl, z + dz, x + dx, wid, ti, k))
            else:
                out.append((side, l + dl, x + dx, z + dz, wid, ti, k))
        return out

    def faced(self, d):
        return (OPP[d[0]], d[1], d[2], d[3], d[4]) in self.doors

    @staticmethod
    def outside(d):
        """The cells a doorway opens onto."""
        side, l, line, start, wid = d[:5]
        if side == 1:
            return [(start + i, line - 1, l) for i in range(wid)]
        if side == 3:
            return [(start + i, line, l) for i in range(wid)]
        if side == 2:
            return [(line, start + i, l) for i in range(wid)]
        return [(line - 1, start + i, l) for i in range(wid)]

    def free(self, c):
        x, z, l = c
        return GRID[0] <= x < GRID[1] and GRID[0] <= z < GRID[1] and 0 <= l <= self.floors \
            and c not in self.occ

    def live(self, d):
        """A doorway one can walk through from the rest of the map."""
        t = self.tiles[d[5]][0]
        g = self.groups[t][d[6]]
        return g != -1 and g == self.reach[d[5]]

    def extendable(self, d):
        return 0 <= d[1] < self.floors and self.live(d) and not self.faced(d) and \
            all(self.free(c) for c in self.outside(d))

    def climbs(self, t):
        """A type with walkable doorways on more than one floor, joined."""
        g = self.groups[t]
        dd = self.defs[t][0]['doors']
        return any(g[a] != -1 and g[a] == g[b] and dd[a][3] != dd[b][3]
                   for a in range(len(dd)) for b in range(len(dd)))

    def open_doors(self, width=None):
        out = []
        for ti in range(len(self.tiles)):
            for d in self.tile_doors(ti):
                if (width is None or d[4] == width) and self.extendable(d):
                    out.append(d)
        return out

    def cost_ok(self, types):
        s = list(self.sum)
        seen = set(self.seen)
        for t in types:
            c = self.defs[t][0]['cost']
            for i in range(3):
                s[i] += c[i]
            s[3] += c[3] // 3 if t in seen else c[3]
            seen.add(t)
        # 95% of each, with 800 of the last kept for the items
        return s[0] <= 2280 and s[1] <= 4180 and s[2] <= 190 and s[3] + 800 <= 3325

    def fits(self, t, x, z, l, r):
        df = self.defs[t][r]
        if l < 0 or l + df['lv'] - 1 > self.floors:
            return False
        for i in range(df['w']):
            for j in range(df['d']):
                for k in range(df['lv']):
                    if not self.free((x + i, z + j, l + k)):
                        return False
        return True

    def entry_group(self, t, entry):
        """The group a tile is reached in: its entry doorway's, or for the
        first tile, a maze or loop cell, its biggest group with no drop out."""
        g = self.groups[t]
        if entry is not None:
            return g[entry]
        live = [v for v in g if v != -1 and (v in self.closed[t] or not self.safe)]
        return max(set(live), key=live.count) if live else -1

    def joins_ok(self, t, x, z, l, r, reach):
        """Every doorway the tile would meet joins two doorways walkable
        from the map, so no join opens a way into a part of a tile that
        cannot be walked back out of (or out of the air of a tall room)."""
        if not self.safe:
            return True
        for k, (side, dx, dz, dl, wid) in enumerate(self.defs[t][r]['doors']):
            if side in (1, 3):
                key = (OPP[side], l + dl, z + dz, x + dx, wid)
            else:
                key = (OPP[side], l + dl, x + dx, z + dz, wid)
            other = self.doors.get(key)
            if other is None:
                continue
            ot = self.tiles[other[0]][0]
            mine, theirs = self.groups[t][k], self.groups[ot][other[1]]
            if mine == -1 or mine != reach or theirs == -1 or theirs != self.reach[other[0]]:
                return False
        return True

    def add(self, t, x, z, l, r, entry=None):
        ti = len(self.tiles)
        df = self.defs[t][r]
        self.tiles.append((t, x, z, l, r))
        self.reach.append(self.entry_group(t, entry))
        for i in range(df['w']):
            for j in range(df['d']):
                for k in range(df['lv']):
                    self.occ[(x + i, z + j, l + k)] = ti
        for d in self.tile_doors(ti):
            self.doors.setdefault(d[:5], (ti, d[6]))
        c = df['cost']
        for i in range(3):
            self.sum[i] += c[i]
        self.sum[3] += c[3] // 3 if t in self.seen else c[3]
        self.seen.add(t)
        return ti

    def place(self, t, r, j, D):
        """Tile t turned r, its doorway j joined to the open doorway D."""
        side, dx, dz, dl, wid = self.defs[t][r]['doors'][j]
        reach = self.groups[t][j]
        if side != OPP[D[0]] or wid != D[4] or reach == -1:
            return None
        if self.safe and reach not in self.closed[t]:
            return None             # entered here, one could fall where there is no way back
        if side in (1, 3):
            z, x = D[2] - dz, D[3] - dx
        else:
            x, z = D[2] - dx, D[3] - dz
        l = D[1] - dl
        if not self.fits(t, x, z, l, r) or not self.cost_ok([t]):
            return None
        if not self.joins_ok(t, x, z, l, r, reach):
            return None
        return self.add(t, x, z, l, r, j)

    def attach(self, types, D):
        """One of these types joined to D, any way it goes; its tile and the
        doorway used, or None."""
        cands = []
        for t in types:
            if t not in self.pal:
                continue
            for r in range(4):
                for j, dd in enumerate(self.defs[t][r]['doors']):
                    if dd[0] == OPP[D[0]] and dd[4] == D[4]:
                        cands.append((t, r, j))
        self.rng.shuffle(cands)
        for t, r, j in cands:
            ti = self.place(t, r, j, D)
            if ti is not None:
                return ti, j
        return None

    def onward(self, ti, j, level=None):
        """The new tile's other doorways that can be built on."""
        return [d for d in self.tile_doors(ti) if d[6] != j and self.extendable(d)
                and (level is None or d[1] == level)]

    # ---- features ----
    def narrow(self, D):
        """D as a door: a wide opening gets an adapter first."""
        if D[4] == 1:
            return D
        got = self.attach(ADAPTERS, D)
        if not got:
            return None
        n = [d for d in self.onward(*got) if d[4] == 1]
        return self.rng.choice(n) if n else None

    def corridor(self, D, length, twist, branch):
        D = self.narrow(D)
        n = 0
        while D and n < length:
            u = self.rng.random()
            if self.floors > 1 and u < 0.08:
                kinds = [14]
            elif u < 0.08 + branch:
                kinds = [9, 17]
            elif u < 0.08 + branch + twist:
                kinds = [1]
            else:
                kinds = CORRIDOR
            got = self.attach(kinds, D) or self.attach([2, 1, 0], D)
            if not got:
                break
            n += 1
            nxt = self.onward(*got)
            if not nxt:
                break
            same = [d for d in nxt if d[1] == D[1]]
            D = self.rng.choice(same if same and got and self.tiles[got[0]][0] != 14 else nxt)
        return n

    def room(self, D):
        D = self.narrow(D)
        if not D:
            return 0
        return 1 if self.attach(ROOMS + ([5] if self.floors > 1 else []), D) else 0

    def area(self, D):
        if D[4] == 1:
            got = self.attach(ADAPTERS, D)
            if not got:
                return 0
            wide = [d for d in self.onward(*got) if d[4] == 3]
            if not wide:
                return 1
            D = self.rng.choice(wide)
        got = self.attach(LARGE + ([7] if self.floors > 1 else []), D)
        if not got:
            return 0
        n, part = 1, [got[0]]
        for _ in range(self.rng.randint(0, 3)):
            # the open area grows: another big tile on one of its openings
            wide = [d for ti in part for d in self.tile_doors(ti)
                    if d[4] == 3 and d[1] == D[1] and self.extendable(d)]
            if not wide:
                break
            g = self.attach(LARGE, self.rng.choice(wide))
            if g:
                part.append(g[0])
                n += 1
        return n

    def stairs(self, D):
        if self.floors < 2:
            return 0
        up = [t for t in self.pal if self.climbs(t)]
        got = self.attach(up, D)
        if not got and D[4] == 3:
            D = self.narrow(D)
            got = D and self.attach(up, D)
        if not got:
            return 0
        up = [d for d in self.onward(*got) if d[1] != D[1]]
        if not up:
            return 1
        return 1 + self.corridor(self.rng.choice(up), self.rng.randint(1, 4), 0.3, 0.15)

    def maze(self, D, braid, room):
        D = self.narrow(D)
        if not D:
            return 0
        ox, oz, l = self.outside(D)[0]
        dx, dz = OUT[D[0]]
        W, H = self.rng.randint(3, 6), self.rng.randint(3, 5)
        while W * H > max(9, room) and W > 3:
            W -= 1
        while W * H > max(9, room) and H > 3:
            H -= 1
        for _ in range(8):
            a = self.rng.randrange(W if dz else H)
            if dz:
                x0 = ox - a
                z0 = oz - H + 1 if dz < 0 else oz
            else:
                z0 = oz - a
                x0 = ox - W + 1 if dx < 0 else ox
            cells = [(x, z) for x in range(x0, x0 + W) for z in range(z0, z0 + H)]
            if all(self.free((x, z, l)) for x, z in cells):
                break
        else:
            return 0
        inside = set(cells)
        opn = dict.fromkeys(cells, 0)
        stack, seen = [(ox, oz)], {(ox, oz)}
        while stack:
            c = stack[-1]
            nb = [(s, (c[0] + OUT[s][0], c[1] + OUT[s][1])) for s in (1, 2, 3, 4)]
            nb = [(s, n) for s, n in nb if n in inside and n not in seen]
            if not nb:
                stack.pop()
                continue
            s, n = self.rng.choice(nb)
            opn[c] |= bit(s)
            opn[n] |= bit(OPP[s])
            seen.add(n)
            stack.append(n)
        for c in cells:
            # some dead ends opened into a neighbour: loops in the maze
            if bin(opn[c]).count('1') == 1 and self.rng.random() < braid:
                nb = [(s, (c[0] + OUT[s][0], c[1] + OUT[s][1])) for s in (1, 2, 3, 4)
                      if not opn[c] & bit(s)]
                nb = [(s, n) for s, n in nb if n in inside]
                if nb:
                    s, n = self.rng.choice(nb)
                    opn[c] |= bit(s)
                    opn[n] |= bit(OPP[s])
        opn[(ox, oz)] |= bit(OPP[D[0]])
        edge = [(s, c) for c in cells for s in (1, 2, 3, 4)
                if (c[0] + OUT[s][0], c[1] + OUT[s][1]) not in inside and c != (ox, oz)]
        for s, c in self.rng.sample(edge, min(len(edge), self.rng.randint(1, 3))):
            opn[c] |= bit(s)                # ways out, to build on
        plan = []
        for c in cells:
            m = opn[c]
            if bin(m).count('1') == 1:
                m |= bit(OPP[[s for s in (1, 2, 3, 4) if m & bit(s)][0]])    # a straight, its end shut
            plan.append((self.small[m], c))
        if not self.cost_ok([tr[0] for tr, c in plan]):
            return 0
        for (t, r), (x, z) in plan:
            if not self.joins_ok(t, x, z, l, r, self.entry_group(t, None)):
                return 0
        for (t, r), (x, z) in plan:
            self.add(t, x, z, l, r)
        return len(plan)

    def close_loop(self, maxlen):
        """A corridor between two open doors on one floor, through free cells."""
        opens = self.open_doors(1)
        if len(opens) < 2:
            return 0
        A = self.rng.choice(opens)
        sx, sz, l = self.outside(A)[0]
        targets = {}
        for B in opens:
            if B[5] != A[5] and B[1] == l:
                targets.setdefault(self.outside(B)[0][:2], B)
        prev, q, at = {(sx, sz): None}, [(sx, sz)], 0
        end = None
        while at < len(q):
            c = q[at]
            at += 1
            if c in targets and c != (sx, sz) or (c == (sx, sz) and c in targets and
                                                 targets[c][0] != A[0]):
                end = c
                break
            depth, p = 0, c
            while prev[p]:
                p = prev[p]
                depth += 1
            if depth >= maxlen:
                continue
            for s in (1, 2, 3, 4):
                n = (c[0] + OUT[s][0], c[1] + OUT[s][1])
                if n not in prev and self.free((n[0], n[1], l)):
                    prev[n] = c
                    q.append(n)
        if not end:
            return 0
        path = [end]
        while prev[path[-1]]:
            path.append(prev[path[-1]])
        path.reverse()
        B = targets[end]
        opn = {c: 0 for c in path}
        opn[path[0]] |= bit(OPP[A[0]])
        opn[path[-1]] |= bit(OPP[B[0]])
        for a, b in zip(path, path[1:]):
            for s in (1, 2, 3, 4):
                if (a[0] + OUT[s][0], a[1] + OUT[s][1]) == b:
                    opn[a] |= bit(s)
                    opn[b] |= bit(OPP[s])
        plan = []
        for c in path:
            if opn[c] not in self.small:
                return 0
            plan.append((self.small[opn[c]], c))
        if not self.cost_ok([tr[0] for tr, c in plan]):
            return 0
        for (t, r), (x, z) in plan:
            if not self.joins_ok(t, x, z, l, r, self.entry_group(t, None)):
                return 0
        for (t, r), (x, z) in plan:
            self.add(t, x, z, l, r)
        return len(plan)


def palette_for(rng, style, floors, climbs):
    pal = {2, 1, 9}
    if style in ('maze', 'corridors') or rng.random() < 0.7:
        pal.add(17)
    if rng.random() < 0.5:
        pal.add(0)
    nrooms = {'rooms': 3, 'open': 1, 'corridors': 1, 'maze': 1}.get(style, rng.randint(1, 2))
    nlarge = {'open': 3, 'rooms': 1, 'corridors': 1, 'maze': 1}.get(style, rng.randint(1, 2))
    pal |= set(rng.sample(ROOMS, nrooms))
    pal |= set(rng.sample(LARGE, nlarge))
    pal.add(rng.choice(ADAPTERS))
    if floors > 1:
        # ways up: the ramp, and one or two of the rooms and areas whose
        # floors are joined inside (the stair room, the big room, the
        # double-height room, the core, the bridges and trenches...)
        pal.add(14)
        ups = [t for t in range(30) if climbs(t) and t not in (14, 29)]
        pal |= set(rng.sample(ups, rng.randint(1, 2)))
        if floors > 2 and rng.random() < 0.5:
            pal.add(8)
    return pal


def layout(defs, groups, closed, rng, style, floors, target, safe=True):
    if style == 'mixed':
        w = dict(corridor=rng.uniform(1, 3), room=rng.uniform(0.5, 2), area=rng.uniform(0.5, 2.5),
                 maze=rng.uniform(0, 1.5))
    else:
        w = {'corridors': dict(corridor=4, room=1, area=0.4, maze=0.6),
             'open': dict(corridor=1, room=1, area=4, maze=0.2),
             'maze': dict(corridor=1.5, room=0.5, area=0.3, maze=4),
             'rooms': dict(corridor=2, room=4, area=1, maze=0.3)}[style]
    if floors > 1:
        w['stairs'] = 1.2
    twist, branch = rng.uniform(0.15, 0.6), rng.uniform(0.05, 0.2)
    braid = rng.uniform(0.2, 0.7)
    lay = Layout(defs, rng, floors, set(), groups, closed, safe)
    lay.pal = palette_for(rng, style, floors, lay.climbs)
    first = {'open': LARGE, 'rooms': ROOMS, 'corridors': [17, 9], 'maze': [17]}.get(
        style, rng.choice([LARGE, ROOMS, [17]]))
    t = rng.choice([t for t in first if t in lay.pal] or [17])
    if t not in lay.pal:
        lay.pal.add(t)
    df = defs[t][0]
    lay.add(t, -(df['w'] // 2), -(df['d'] // 2), 0, rng.randrange(4))
    stuck = 0
    while len(lay.tiles) < target and stuck < 60:
        opens = lay.open_doors()
        if not opens:
            break
        per = {}
        for ti in lay.tiles:
            per[ti[3]] = per.get(ti[3], 0) + 1
        # a floor first, the emptiest likelier, then one of its doorways, the
        # ones further out likelier
        fl = sorted(set(d[1] for d in opens))
        f = rng.choices(fl, [1.0 / (1 + per.get(f, 0)) ** 1.5 for f in fl])[0]
        on = [d for d in opens if d[1] == f]
        D = rng.choices(on, [1 + (abs(d[2]) + abs(d[3])) / 6.0 for d in on])[0]
        kinds = list(w)
        kind = rng.choices(kinds, [w[k] for k in kinds])[0]
        empty = [f for f in range(floors) if not per.get(f)]
        if floors > 1 and empty and len(lay.tiles) >= 4 and rng.random() < 0.6:
            # a floor with nothing on it yet: stairs, from the floor below it
            below = [d for d in opens if d[1] == empty[0] - 1] or opens
            D, kind = rng.choice(below), 'stairs'
        if kind == 'corridor':
            got = lay.corridor(D, rng.randint(2, 7), twist, branch)
        elif kind == 'room':
            got = lay.room(D)
        elif kind == 'area':
            got = lay.area(D)
        elif kind == 'maze':
            if not set(SMALL) <= lay.pal and lay.cost_ok([t for t in SMALL if t not in lay.pal]):
                lay.pal |= set(SMALL)
            got = lay.maze(D, braid, target + 8 - len(lay.tiles)) if set(SMALL) <= lay.pal else 0
        else:
            got = lay.stairs(D)
        stuck = 0 if got else stuck + 1
    loops = {'maze': 6, 'corridors': 5, 'open': 2, 'rooms': 3}.get(style, rng.randint(2, 5))
    for _ in range(loops * 4):
        if loops <= 0:
            break
        if lay.close_loop(rng.randint(3, 12)):
            loops -= 1
    return lay


def open_masks(lay):
    masks = []
    for ti in range(len(lay.tiles)):
        m = 0
        for d in lay.tile_doors(ti):
            if not lay.faced(d):
                m |= 1 << d[6]
        masks.append(m)
    return masks


def chunk(tag, data):
    return struct.pack('<II', 0x01324600 | tag, len(data)) + data


LIGHTINGS = ['plain', 'theme', 'warm', 'cold', 'dim', 'horror', 'neon', 'random']
LIGHT_THEME = [
    [0x80FEFE, 0xFE70FE, 0x7090FE, 0xE0E0FE],      # Virtual: cyan, magenta, blue, cool white
    [0xFEC070, 0xD0E0FE, 0xFE9850, 0xB8B8B8],      # Industrial: sodium, cold white, amber, grey
    [0xFED898, 0xFEB868, 0xE0C8A0, 0xFEF0D0],      # Victorian: gaslight, amber, sepia, warm white
    [0x78FE78, 0xB070FE, 0x60FEC8, 0xD0FE70],      # Alien: green, purple, teal, acid
    [0xFEA848, 0x8898FE, 0xD05050, 0xE8D8B8],      # Gothic: candle, moonlight, blood, bone
]
LIGHT_PAL = {
    'plain': [0xFEFEFE],
    'warm': [0xFEE0B0, 0xFED090, 0xFEB878, 0xFEC8A0],
    'cold': [0xC8DCFE, 0xA8C4FE, 0xD8F0FE, 0xB8B8FE],
    'dim': [0x909090, 0x8890A0, 0xA09080, 0x808080],
    'horror': [0xD03030, 0x902020, 0xFE5040, 0x705050],
    'neon': [0xFE40FE, 0x40FEFE, 0xFEFE40, 0x40FE60, 0xFE4060, 0x5050FE],
}


def lights(lay, rng, tileset, preset, effects):
    """Each tile's light (red, green, blue, 0xFF; the editor's white is
    0xFEFEFEFF) and effect (mode * 4 + speed: the editor's Fixed, Flicker,
    Switch, Pulse and Slow, Medium, Fast) with its phase: the map in a few
    zones round tiles picked at random, each in one colour of the preset
    (theme: the tile set's), single cells a little dimmer; effects 0-2 how
    many tiles flicker, switch or pulse. As ts2_mg_lights in the game."""
    import colorsys
    n = len(lay.tiles)
    nz = rng.randint(3, 6)
    at = rng.randrange(6)
    zones = []
    for z in range(nz):
        ti = rng.randrange(n)
        if preset == 'random':
            h, s, v = rng.uniform(0, 1), rng.uniform(0.35, 0.8), rng.uniform(0.85, 1.0)
            r, g, b = colorsys.hsv_to_rgb(h, s, v)
            c = int(r * 254) << 16 | int(g * 254) << 8 | int(b * 254)
        else:
            pal = LIGHT_THEME[tileset] if preset == 'theme' else LIGHT_PAL[preset]
            c = pal[(at + z) % len(pal)]
        zones.append((ti, c))
    fxp = [0.0, 0.12, 0.35][effects]
    out = []
    for ti, (t, x, z, l, r) in enumerate(lay.tiles):
        df = lay.defs[t][r]
        cx, cz = x + df['w'] / 2.0, z + df['d'] / 2.0

        def dist(zone):
            ot, ox, oz, ol, orr = lay.tiles[zone[0]]
            od = lay.defs[ot][orr]
            return (cx - ox - od['w'] / 2.0) ** 2 + (cz - oz - od['d'] / 2.0) ** 2 + (4 * (l - ol)) ** 2
        c = min(zones, key=dist)[1]
        if df['w'] * df['d'] == 1:
            c = (min(0xFE, int((c >> 16 & 0xFF) * 0.9)) << 16 | min(0xFE, int((c >> 8 & 0xFF) * 0.9)) << 8
                 | min(0xFE, int((c & 0xFF) * 0.9)))
        fx = phase = 0
        if fxp and rng.random() < fxp:
            u = rng.random()
            mode = 1 if preset == 'horror' else (2 if u < 0.5 else 3) if preset == 'neon' else \
                3 if u < 0.55 else 1 if u < 0.8 else 2
            speed = rng.randint(1, 2) if preset == 'horror' else rng.randint(0, 2)
            fx, phase = mode * 4 + speed, 2 * rng.randint(0, 3)
        out.append((c << 8 | 0xFF, fx, phase))
    return out


def place_items(lay, l100, tileset, rng, pickups, padg):
    """Spots for 8 starts spread over the map, then Gun 1-5, ammo, health and
    armour, each kind on a tile of its own where it can be; only spots one
    can walk to (by a pad of the tile's reached group)."""
    spots = []
    for ti, (t, x, z, l, r) in enumerate(lay.tiles):
        pad = l100.get('pad/data/tile%d_%d.raw' % (tileset + 1, lay.defs[t][0]['file']))
        df = lay.defs[t][r]
        for sp, by in read_pads(pad)[2] if pad else []:
            if padg[t].get(by, lay.reach[ti]) != lay.reach[ti]:
                continue
            spots.append((ti, sp, x + df['w'] / 2.0, z + df['d'] / 2.0, l))
    rng.shuffle(spots)
    starts = []
    while spots and len(starts) < 8:
        if not starts:
            starts.append(spots.pop())
            continue
        best = max(range(len(spots)), key=lambda i: min(
            (spots[i][2] - s[2]) ** 2 + (spots[i][3] - s[3]) ** 2 + (3 * (spots[i][4] - s[4])) ** 2
            for s in starts))
        starts.append(spots.pop(best))
    rest = {0: [10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 26, 28],
            1: [10, 11, 12, 13, 14, 10, 11, 15, 16, 17, 18, 19, 15, 26, 26, 27, 28, 29],
            2: [10, 11, 12, 13, 14, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 15, 16, 17, 18, 19,
                26, 26, 26, 27, 27, 28, 28, 29, 29]}[pickups]
    items = {}
    for s in starts:
        items.setdefault(s[0], []).append((0, s[1]))
    used = set(s[0] for s in starts)
    for it in rest:
        pick = [i for i, s in enumerate(spots) if s[0] not in used] or list(range(len(spots)))
        if not pick:
            break
        s = spots.pop(rng.choice(pick))
        used.add(s[0])
        items.setdefault(s[0], []).append((it, s[1]))
    return items


def walk_check(lay, graphs, items):
    """Whether the map can be walked out of from anywhere one can get to:
    the tiles' walking graphs (drops one way) joined at every doorway that
    meets another, walked from the first tile's reached group, forwards and
    backwards. Returns the places one cannot come back from (each a tile and
    a pad or doorway), whether or not the graph gets there: a player goes
    over edges where no link leads, so a place the graph never reaches is
    not one nobody gets into. And the items one cannot reach."""
    out = {}
    for ti, (t, x, z, l, r) in enumerate(lay.tiles):
        for v, ws in graphs[t][0].items():
            out.setdefault((ti, v), set()).update((ti, w) for w in ws)
    for ti in range(len(lay.tiles)):
        for d in lay.tile_doors(ti):
            other = lay.doors.get((OPP[d[0]],) + d[1:5])
            if other and (ti, ('d', d[6])) in out and (other[0], ('d', other[1])) in out:
                out[(ti, ('d', d[6]))].add((other[0], ('d', other[1])))
    t0 = lay.tiles[0][0]
    roots = [(0, ('d', k)) for k, g in enumerate(lay.groups[t0]) if g != -1 and g == lay.reach[0]]
    if not roots:
        return [], []
    back = {}
    for v, ws in out.items():
        for w in ws:
            back.setdefault(w, set()).add(v)

    def walk(graph, start):
        seen, stack = {start}, [start]
        while stack:
            for w in graph.get(stack.pop(), ()):
                if w not in seen:
                    seen.add(w)
                    stack.append(w)
        return seen
    fwd, home = walk(out, roots[0]), walk(back, roots[0])
    places = set(out)
    for ws in out.values():
        places.update(ws)
    traps = [v for v in places if v not in home]
    lost = []
    for ti, its in items.items():
        t = lay.tiles[ti][0]
        spots = dict(graphs[t][2])
        for it, sp in its:
            if (ti, spots.get(sp)) not in fwd or (ti, spots.get(sp)) not in home:
                lost.append((ti, it, sp))
    return traps, lost


def build(xbe, l100, ref, seed, style, floors, size, tileset, guns, name, pickups=1, safe=True,
          lighting='theme', effects=1):
    defs = tile_defs(xbe)
    rng = random.Random(seed)
    if tileset is None:
        tileset = rng.randrange(5)
    if style is None:
        style = 'mixed'
    if not floors:
        floors = rng.choice([1, 2, 2, 3])
    groups, closed, padg, graphs = door_groups(defs, l100, tileset)
    lay = layout(defs, groups, closed, rng, style, floors,
                 SIZES.get(size, size) if isinstance(size, str) else size, safe)
    masks = open_masks(lay)
    items = place_items(lay, l100, tileset, random.Random(seed * 7919 + 1), pickups, padg)
    lay.check = walk_check(lay, graphs, items)
    lit = lights(lay, random.Random(seed * 104729 + 7), tileset, lighting, effects)
    settings, kept, o = None, [], 8
    while o + 8 <= len(ref):
        tag, sz = struct.unpack_from('<II', ref, o)
        if tag & 0xff == 0x29:
            break
        if tag & 0xff == 0x27:
            settings = bytearray(ref[o + 8: o + 8 + sz])
        elif tag & 0xff in (0x2B, 0x2C, 0x2F):
            kept.append(ref[o: o + 8 + sz])
        o += 8 + sz
    struct.pack_into('<I', settings, 0, 0x124)     # modes: player starts (deathmatch, teams)
    struct.pack_into('<I', settings, 4, len(lay.tiles))
    struct.pack_into('<H', settings, 8, tileset)
    struct.pack_into('<5H', settings, 0x24, *guns)
    settings[0x42:0x62] = name.encode('ascii', 'replace').ljust(32, b'\0')[:31] + b'\0'
    desc = ('Made by the VR randomizer, seed %d' % seed).encode('ascii')
    settings[0x62:0x162] = desc.ljust(256, b'\0')[:256]
    settings[0x362] = 0
    tdata = b''
    for ti, (t, x, z, lv, rot) in enumerate(lay.tiles):
        its = items.get(ti, [])
        light, fx, phase = lit[ti]
        tdata += struct.pack('<ibbbBHHIBBH', t, x, z, lv, rot, masks[ti], len(its), light, fx, phase, 0)
        for it, sp in its:
            tdata += struct.pack('<hHiB3x', it, sp, 4, 0)
    body = struct.pack('<II', 0x01324626, 0x7C) + chunk(0x27, bytes(settings)) + chunk(0x28, tdata)
    for c in kept:
        body += c
    body += struct.pack('<II', 0x01324629, len(body))
    return body, tileset, lay, items, style, floors


def write_save(xbe, body, name, out):
    signed = body + struct.pack('<I', zlib.crc32(body) & 0xffffffff)
    mkr = signed + hmac.new(bytes(16), signed, hashlib.sha1).digest()
    if len(mkr) > 0x1FE0:
        raise SystemExit('the map is too big (%d bytes, at most 8160)' % len(mkr))
    save = 'MapMaker: ' + name
    h = 0
    for ch in save:
        h = (h * 0x10000 + ord(ch)) % ((1 << 48) - 59)
    folder = os.path.join(out, '%012X' % h)
    os.makedirs(folder, exist_ok=True)
    open(os.path.join(folder, 'anicemap.mkr'), 'wb').write(mkr)
    open(os.path.join(folder, 'SaveMeta.xbx'), 'wb').write(('﻿Name=' + save + '\r\n').encode('utf-16le'))
    open(os.path.join(folder, 'saveimage.xbx'), 'wb').write(xbe.rd(SAVE_IMAGE, 0x1000))
    return folder, len(mkr)


def preview(lay, items, path, title):
    """Each floor from above: corridors grey, rooms blue, open areas green,
    stairs orange, adapters purple; a doorway joined white, left open red;
    starts yellow, guns red, other pickups cyan. Tall tiles' upper parts
    are drawn dim."""
    from PIL import Image, ImageDraw
    C = 18
    n = GRID[1] - GRID[0]
    floors = max(1, lay.floors)
    img = Image.new('RGB', (floors * (n * C + 20) + 20, n * C + 60), (16, 18, 24))
    dr = ImageDraw.Draw(img)
    dr.text((10, 6), title, fill=(230, 230, 230))

    def colour(t):
        if t in STAIRS or t == 19:
            return (230, 140, 40)
        if t in ROOMS or t == 5:
            return (60, 110, 220)
        if t in LARGE or t == 29 or t == 27:
            return (60, 170, 90)
        if t in ADAPTERS:
            return (150, 90, 200)
        return (130, 130, 140)
    for f in range(floors):
        ox, oy = 20 + f * (n * C + 20), 40
        dr.text((ox, 26), 'floor %d' % f, fill=(200, 200, 200))
        for i in range(n + 1):
            dr.line([(ox + i * C, oy), (ox + i * C, oy + n * C)], fill=(30, 34, 44))
            dr.line([(ox, oy + i * C), (ox + n * C, oy + i * C)], fill=(30, 34, 44))
        for (x, z, l), ti in lay.occ.items():
            if l != f:
                continue
            t, tx, tz, tl, r = lay.tiles[ti]
            col = colour(t)
            if l != tl:
                col = tuple(c // 3 for c in col)
            px, py = ox + (x - GRID[0]) * C, oy + (z - GRID[0]) * C
            dr.rectangle([px + 1, py + 1, px + C - 1, py + C - 1], fill=col)
        for ti in range(len(lay.tiles)):
            for d in lay.tile_doors(ti):
                if d[1] != f:
                    continue
                side, l, line, start, wid = d[:5]
                col = (240, 240, 240) if lay.faced(d) else (220, 40, 40)
                if side in (1, 3):
                    y = oy + (line - GRID[0]) * C
                    x0 = ox + (start - GRID[0]) * C
                    dr.rectangle([x0 + 3, y - 2, x0 + wid * C - 3, y + 2], fill=col)
                else:
                    x = ox + (line - GRID[0]) * C
                    y0 = oy + (start - GRID[0]) * C
                    dr.rectangle([x - 2, y0 + 3, x + 2, y0 + wid * C - 3], fill=col)
        for ti, its in items.items():
            t, x, z, l, r = lay.tiles[ti]
            if l != f:
                continue
            df = lay.defs[t][r]
            for k, (it, sp) in enumerate(its):
                px = ox + (x - GRID[0]) * C + 4 + (k * 6) % max(6, df['w'] * C - 8)
                py = oy + (z - GRID[0]) * C + 4 + 6 * ((k * 6) // max(6, df['w'] * C - 8))
                col = (250, 220, 40) if it == 0 else (240, 60, 60) if 10 <= it <= 14 else (60, 220, 230)
                dr.ellipse([px, py, px + 4, py + 4], fill=col)
    img.save(path)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--game', required=True, help='the game folder (default.xbe, data/)')
    ap.add_argument('--out', help='the saves folder, UDATA/4553000a')
    ap.add_argument('--seed', type=int, required=True)
    ap.add_argument('--style', choices=STYLES)
    ap.add_argument('--floors', type=int, choices=(1, 2, 3))
    ap.add_argument('--size', default='medium', choices=sorted(SIZES))
    ap.add_argument('--tileset', type=int, choices=range(5))
    ap.add_argument('--pickups', type=int, default=1, choices=(0, 1, 2))
    ap.add_argument('--lighting', default='theme', choices=LIGHTINGS)
    ap.add_argument('--effects', type=int, default=1, choices=(0, 1, 2),
                    help='how many tiles flicker, switch or pulse: none, some, lots')
    ap.add_argument('--guns', default='16,22,13,10,20', help='five weapon slots (Gun 1-5)')
    ap.add_argument('--name')
    ap.add_argument('--preview', help='draw the floors to this picture (Pillow)')
    ap.add_argument('--check', type=int, metavar='N',
                    help='make N maps from --seed on (every style, floors and tile set in turn) '
                         'and count those with somewhere one cannot walk back from')
    ap.add_argument('--unsafe', action='store_true',
                    help='with --check: the rules before 3 Dec 2026 (drops taken as two-way)')
    a = ap.parse_args()
    xbe = Xbe(os.path.join(a.game, 'default.xbe'))
    l100 = pak_files(os.path.join(a.game, 'data', 'arcade', 'l_100.pak'))
    ref = pak_files(os.path.join(a.game, 'data', 'arcade', 'l_102.pak'))['mapmaker/builtinmaps/001.dat']
    guns = [int(g) for g in a.guns.split(',')][:5]
    name = a.name or 'Random %d' % a.seed
    if a.check:
        bad = lost = 0
        for i in range(a.check):
            seed = a.seed + i
            _, ts, lay, items, st, fl = build(xbe, l100, ref, seed, STYLES[i % 5], 1 + i // 5 % 3,
                                              a.size, i // 15 % 5, guns, name, a.pickups, not a.unsafe)
            traps, gone = lay.check
            if traps or gone:
                bad += bool(traps)
                lost += bool(gone)
                print('seed %d (%s, %d floors, tile set %d): %d places with no way back, %d items '
                      'out of reach' % (seed, st, fl, ts, len(traps), len(gone)))
        print('%d maps: %d with somewhere one cannot walk back from, %d with items out of reach'
              % (a.check, bad, lost))
        return
    body, tileset, lay, items, style, floors = build(xbe, l100, ref, a.seed, a.style, a.floors, a.size,
                                                     a.tileset, guns, name, a.pickups, True,
                                                     a.lighting, a.effects)
    nitems = sum(len(v) for v in items.values())
    line = '%s: %s, %d floor(s), tile set %d, %d tiles of %d types, %d items, meter %d%% %d%% %d%% %d%%' % (
        name, style, floors, tileset, len(lay.tiles), len(set(t[0] for t in lay.tiles)), nitems,
        lay.sum[0] * 100 // 2400, lay.sum[1] * 100 // 4400, lay.sum[2] * 100 // 200,
        (lay.sum[3] + 800) * 100 // 3500)
    if a.preview:
        preview(lay, items, a.preview, line)
    if a.out:
        folder, n = write_save(xbe, body, name, a.out)
        line += ', %d bytes -> %s' % (n, folder)
    print(line)


if __name__ == '__main__':
    main()
