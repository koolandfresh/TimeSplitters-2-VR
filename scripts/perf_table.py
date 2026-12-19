#!/usr/bin/env python3
"""The frame rate a level at a time, from the game's [PERF] lines, as a table.

    py -3 scripts/perf_table.py pull [--adb <adb>] [--out <folder>]
    py -3 scripts/perf_table.py table <folder or log> [...]
    py -3 scripts/perf_table.py diff <before> <after>

The VR build writes one [PERF] line for each level (vr_openxr.c, the frame
rate a level at a time): when the level changes, every minute, when the
headset is put down and when the game quits. Each line is the level so far,
so the last one of a visit counts. A test round: install the build, pick
the Quest 3 preset, play each level for a few minutes (its heavy places
too: Siberia's start), then

    pull    copies the game's logs off the headset (the one now and the five
            kept before it) into build/quest/perf/<time>/ and prints the table;
    table   prints a Markdown table of logs or folders of them: one row a
            level, visits of the same level merged by their frames;
    diff    one row a level of two tables' p95, p99, GPU and slow frames,
            marking a level 5% or 0.5 ms worse with "!".

Only reads: pull runs adb pull and nothing else on the headset.
"""
import argparse
import datetime
import os
import re
import shutil
import subprocess
import sys

PACKAGE = 'org.ts2vr.timesplitters2'
FILES = '/sdcard/Android/data/%s/files' % PACKAGE
LOGS = ['xboxrecomp.log'] + ['xboxrecomp.%d.log' % k for k in range(1, 6)]
LINE = re.compile(r'\[PERF\] (.*)$')
FIELD = re.compile(r'(\w+)=("[^"]*"|\([^)]*\)|\S+)')


def parse_line(text):
    out = {}
    for k, v in FIELD.findall(text):
        out[k] = v[1:-1] if v.startswith('"') else v
    return out


def visits(path):
    """Each visit to a level in one log: its last [PERF] line."""
    out, cur = [], None
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            m = LINE.search(line)
            if not m:
                continue
            d = parse_line(m.group(1))
            if 'level' not in d or 'frames' not in d:
                continue
            # A visit ends with a line of its own (why=level, quit), or when
            # the next line is of another level or has fewer seconds.
            if cur and (cur['level'] != d['level'] or float(d.get('secs', 0)) < float(cur.get('secs', 0))):
                out.append(cur)
            cur = d
            if d.get('why') in ('level', 'quit'):
                out.append(cur)
                cur = None
    if cur:
        out.append(cur)
    return out


def logs_of(arg):
    if os.path.isdir(arg):
        return sorted(os.path.join(arg, n) for n in os.listdir(arg) if n.endswith('.log'))
    return [arg]


def num(d, k):
    try:
        return float(d.get(k, 0))
    except ValueError:
        return 0.0


def merge(all_visits):
    """One row a level: means weighted by frames, the worst of the worsts."""
    rows = {}
    for v in all_visits:
        f = num(v, 'frames')
        if f <= 0:
            continue
        key = v['level']
        # Old builds divided by CPU work time, excluding the headset
        # wait. Keep their CPU samples separate from display intervals.
        legacy = v.get('timing') != 'display'
        if legacy:
            key += '-cpu'
        played = num(v, 'secs' if legacy else 'played')
        if played < 2.0 or (legacy and 'played' in v and num(v, 'played') < 2.0):
            continue                    # a front-end load (a few frames), not a level played
        r = rows.setdefault(key, {'level': v['level'], 'name': v.get('name', ''), 'frames': 0.0, 'secs': 0.0,
                                  'played': 0.0, 'legacy': legacy, 'slot_ms': set(),
                                  'w': {}, 'worst': 0.0, 'gpu_max': 0.0, 'slow': 0.0, 'worst_sec': None,
                                  'where': '', 'preset': set(), 'build': set(), 'visits': 0})
        r['visits'] += 1
        r['name'] = r['name'] or v.get('name', '')
        r['frames'] += f
        r['secs'] += num(v, 'secs')
        # The log rounds played to tenths of a second. Reconstruct time
        # from the runtime's fps to avoid inflating short visits above Hz.
        fps = num(v, 'fps')
        r['played'] += f / fps if not legacy and fps > 0 else played
        r['slot_ms'].add(v.get('slot_ms', '17.5 (older lines: 60 Hz)'))
        for k in ('p50', 'p95', 'p99', 'gpu_avg'):
            r['w'][k] = r['w'].get(k, 0.0) + num(v, k) * f
        r['worst'] = max(r['worst'], num(v, 'worst'))
        r['gpu_max'] = max(r['gpu_max'], num(v, 'gpu_max'))
        r['slow'] += num(v, 'slow')
        ws = num(v, 'worst_sec')
        if ws > 0 and (r['worst_sec'] is None or ws < r['worst_sec']):
            r['worst_sec'] = ws
            r['where'] = ('t=%ss %s' % (v.get('worst_at', '?'), v.get('pos', ''))).strip()
        r['preset'].add(v.get('preset', '?'))
        r['build'].add(v.get('build', '?'))
    for r in rows.values():
        for k, s in r['w'].items():
            r[k] = s / r['frames']
    return rows


def table(rows, out=sys.stdout):
    if not rows:
        print('No [PERF] lines: was the build one that writes them, and a level played in the headset?',
              file=out)
        return
    builds = sorted(set().union(*(r['build'] for r in rows.values())))
    presets = sorted(set().union(*(r['preset'] for r in rows.values())))
    slots = sorted(set().union(*(r['slot_ms'] for r in rows.values())))
    print('Build: %s. Preset: %s.' % (', '.join(builds), ', '.join(presets)), file=out)
    print('Game fps uses OpenXR display intervals between new stereo frames. '
          'Late frames exceed the active cadence by at least half a refresh interval '
          '(%s ms per refresh).' % ', '.join(slots), file=out)
    if any(r['legacy'] for r in rows.values()):
        print('Legacy CPU rows show work time only. The old logs cannot measure gameplay fps '
              'or late frames from those timings.', file=out)
    print(file=out)
    print('| Level | Played | fps | p50 ms | p95 ms | p99 ms | Worst ms | GPU avg / max ms | Late frames '
          '| Worst second | Where |', file=out)
    print('| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |', file=out)
    for r in sorted(rows.values(), key=lambda r: -r['p95']):
        name = ('%s (%s)' % (r['name'], r['level'])) if r['name'] else r['level']
        fps = r['frames'] / r['played'] if r['played'] else 0.0
        if r['legacy']:
            print('| %s (legacy CPU) | - | - | %.2f | %.2f | %.2f | %.1f | %.2f / %.1f | - | - | - |' % (
                name, r['p50'], r['p95'], r['p99'], r['worst'], r['gpu_avg'], r['gpu_max']), file=out)
            continue
        slow = 100.0 * r['slow'] / r['frames']
        print('| %s | %dm%02ds | %s | %.2f | %.2f | %.2f | %.1f | %.2f / %.1f | %.1f%% | %s | %s |' % (
            name, round(r['played']) // 60, round(r['played']) % 60,
            '%.1f' % fps, r['p50'], r['p95'], r['p99'], r['worst'],
            r['gpu_avg'], r['gpu_max'], slow, '%d frames' % r['worst_sec'] if r['worst_sec'] else '-',
            r['where'] or '-'), file=out)


def rows_of(args):
    vs = []
    for a in args:
        for p in logs_of(a):
            vs += visits(p)
    return merge(vs)


def find_adb(given):
    if given:
        return given
    for c in (shutil.which('adb'), r'C:\Program Files\SideQuest\resources\platform-tools\adb.exe'):
        if c and os.path.exists(c):
            return c
    sys.exit('No adb: give --adb <path>')


def cmd_pull(a):
    adb = find_adb(a.adb)
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    out = a.out or os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'build', 'quest', 'perf', stamp)
    os.makedirs(out, exist_ok=True)
    got = 0
    for n in LOGS:
        r = subprocess.run([adb, 'pull', '%s/%s' % (FILES, n), os.path.join(out, n)],
                           capture_output=True, text=True)
        got += r.returncode == 0
    print('%d log(s) in %s\n' % (got, os.path.abspath(out)))
    table(rows_of([out]))


def cmd_diff(a):
    before, after = rows_of([a.before]), rows_of([a.after])
    if any(r['legacy'] for r in [*before.values(), *after.values()]):
        print('Skipping legacy CPU samples. Compare two runs with display timing enabled.')
    print('| Level | p95 ms | p99 ms | GPU avg ms | Slow frames |')
    print('| --- | --- | --- | --- | --- |')

    def cell(b, f, k, pct=False):
        if b is None:
            return '%.2f (new)' % f[k]
        d = f[k] - b[k]
        worse = d > 0.5 or (b[k] > 0 and d / b[k] > 0.05)
        return '%.2f -> %.2f (%+.2f)%s' % (b[k], f[k], d, ' !' if worse else '')

    for key in sorted(set(before) | set(after), key=lambda k: int(k) if k.isdigit() else 0):
        b, f = before.get(key), after.get(key)
        if f is None or f['legacy']:
            continue
        for r in (b, f):
            if r is not None:
                r['slow_pct'] = 100.0 * r['slow'] / r['frames']
        name = ('%s (%s)' % (f['name'], key)) if f['name'] else key
        print('| %s | %s | %s | %s | %s |' % (name, cell(b, f, 'p95'), cell(b, f, 'p99'), cell(b, f, 'gpu_avg'),
                                             cell(b, f, 'slow_pct')))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('pull')
    p.add_argument('--adb')
    p.add_argument('--out')
    p = sub.add_parser('table')
    p.add_argument('paths', nargs='+')
    p = sub.add_parser('diff')
    p.add_argument('before')
    p.add_argument('after')
    a = ap.parse_args()
    if a.cmd == 'pull':
        cmd_pull(a)
    elif a.cmd == 'table':
        table(rows_of(a.paths))
    else:
        cmd_diff(a)


if __name__ == '__main__':
    main()
