#!/usr/bin/env python3
"""replay_check.py - a renderer change that must not change the picture.

Replays every capture in a folder (F11 in a title, *.d3dcap) through
d3d8_replay, with each backend, and compares the pictures byte for byte with
a baseline made the same way before the change. No game runs: a capture
holds one frame's host calls and replays the same every time
(src/replay/d3d8_replay.c), so a picture differs only where the code did.

    # before the change (or from a build of the commit before it)
    py -3 scripts/replay_check.py --replay <d3d8_replay> --captures <dir> --base <dir> --make-base
    # after it
    py -3 scripts/replay_check.py --replay <d3d8_replay> --captures <dir> --base <dir>

    --backends d3d11,vulkan   which to replay through (default: both on Windows,
                              vulkan elsewhere)
    --loops 2                 each capture drawn this many times, every picture
                              compared (a frame that is not the same twice shows)
    --time                    also say how long a replayed frame takes: the
                              difference of two run lengths, so start-up and
                              shader compiles cancel

The replay tool builds from the toolkit alone, no title needed:
    cmake -S . -B build_vk -DXBOXRECOMP_VULKAN=ON [-DXBOXRECOMP_DXC_INCLUDE=<dir of dxcapi.h>]
    cmake --build build_vk --config Release --target d3d8_replay
(on Windows the Vulkan backend wants dxcompiler.dll and dxil.dll beside the
tool). Settings and the shader cache are kept in a folder of the check's own
(<base>/_user), so nothing of the machine's own runs changes a picture. The
tool's window, where it has one, is opened in the background.

Exit status: 0 when every picture is the same, 1 when one differs or a
replay failed.
"""
import argparse
import filecmp
import glob
import os
import subprocess
import sys
import time


def env_for(base):
    e = dict(os.environ)
    user = os.path.join(base, "_user")
    os.makedirs(user, exist_ok=True)
    e.update(RECOMP_USER_DIR=user, APPDATA=user, XDG_CONFIG_HOME=user,
             RECOMP_WINDOW_BACKGROUND="1", RECOMP_MUTE="1")
    return e


def replay(exe, cap, prefix, backend, loops, env, dump=True, timeout=300):
    cmd = [exe, cap, "--out", prefix, "--backend", backend, "--loops", str(loops), "--quiet"]
    if dump:
        cmd.append("--dump-every")
    t0 = time.perf_counter()
    try:
        r = subprocess.run(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=timeout)
        rc = r.returncode
    except subprocess.TimeoutExpired:
        rc = -1
    return rc, time.perf_counter() - t0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--replay", required=True, help="the d3d8_replay executable")
    ap.add_argument("--captures", required=True, help="a folder of *.d3dcap")
    ap.add_argument("--base", required=True, help="the baseline's folder")
    ap.add_argument("--make-base", action="store_true", help="write the baseline instead of comparing")
    ap.add_argument("--backends", default="d3d11,vulkan" if os.name == "nt" else "vulkan")
    ap.add_argument("--loops", type=int, default=2)
    ap.add_argument("--time", action="store_true")
    a = ap.parse_args()

    caps = sorted(glob.glob(os.path.join(a.captures, "*.d3dcap")))
    if not caps:
        sys.exit(f"replay_check: no *.d3dcap in {a.captures}")
    os.makedirs(a.base, exist_ok=True)
    out = a.base if a.make_base else os.path.join(a.base, "_new")
    os.makedirs(out, exist_ok=True)
    env = env_for(a.base)
    same = differ = failed = 0
    for cap in caps:
        name = os.path.splitext(os.path.basename(cap))[0]
        for b in [x for x in a.backends.split(",") if x]:
            prefix = os.path.join(out, f"{b}_{name}_")
            for old in glob.glob(prefix + "*.bmp"):
                os.remove(old)
            rc, _ = replay(a.replay, cap, prefix, b, a.loops, env)
            pics = sorted(glob.glob(prefix + "*.bmp"))
            if rc != 0 and not pics:
                failed += 1
                print(f"FAILED   {b:7} {name} (exit {rc}, no picture)")
                continue
            if a.make_base:
                # every loop must be the first loop's picture, or the capture is no baseline
                for p in pics[1:]:
                    if not filecmp.cmp(pics[0], p, shallow=False):
                        differ += 1
                        print(f"UNSTEADY {b:7} {name}: {os.path.basename(p)} is not its first loop's picture")
                same += 1
                continue
            ref = os.path.join(a.base, f"{b}_{name}_000.bmp")
            if not os.path.exists(ref):
                failed += 1
                print(f"NO BASE  {b:7} {name}")
                continue
            for p in pics:
                if filecmp.cmp(ref, p, shallow=False):
                    same += 1
                else:
                    differ += 1
                    print(f"DIFFERS  {b:7} {name} {os.path.basename(p)}")
            if a.time:
                short, long_ = 50, 450
                _, ta = replay(a.replay, cap, os.path.join(out, "t_"), b, short, env, dump=False)
                _, tb = replay(a.replay, cap, os.path.join(out, "t_"), b, long_, env, dump=False)
                print(f"time     {b:7} {name}: {(tb - ta) / (long_ - short) * 1000.0:.2f} ms a replayed frame")
                for t in glob.glob(os.path.join(out, "t_*.bmp")):
                    os.remove(t)
    if a.make_base:
        print(f"baseline: {same} capture and backend pairs in {a.base}" +
              (f"; {differ} unsteady, {failed} failed" if differ or failed else ""))
    else:
        print(f"identical: {same}, different: {differ}" + (f", failed: {failed}" if failed else ""))
    sys.exit(1 if differ or failed else 0)


if __name__ == "__main__":
    main()
