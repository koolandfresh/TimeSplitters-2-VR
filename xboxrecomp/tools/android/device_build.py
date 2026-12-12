#!/usr/bin/env python3
"""device_build.py - the title's game library, built on the player's device.

An Android APK carries no game code. The first time it starts (and after an
update), the app runs this, with the Python the APK carries (libpyexec.so),
to make libgame.so from the player's own copy of the disc. It does on the
device what xboxrecomp-build (tools/builder) does on a desktop:

  1. the game: an ISO is extracted once; a folder is read where it is
  2. the check: default.xbe's SHA-1 must be one the release lists
  3. the lift: the title's own recipe (release.json's "lift"), or else the
     toolkit's recompile.py as the desktop builder runs it, on a private
     copy of the XBE, in a copy of the title's project
  4. the compile: the lifted C and the title's own sources, with zig, with
     the flags the APK's build recorded (android-build.json)
  5. the link: libgame.so against the APK's libmain.so, and a stamp saying
     what it was built from

An update need not build it all again. The lift's output is kept
(<work>/liftcache) under a digest of everything the lift reads -- the XBE,
the recipe, the toolkit, the lift command -- and taken back when that is the
same. Each compiled file is kept (<work>/objcache) under a digest of its
source, its flags, the compiler and every header it could include, and taken
back when those are the same: an update that changes one of the title's
sources compiles that one and links. Anything changed is built again.

A recipe may say how its lift resumes (release.json's "lift_resume"):
  "args"    what makes the lift run its last stage only (["--from", "lift"])
  "keep"    the project's folders that hold the earlier stages' output
  "manual"  the hand-written files only that last stage reads, and only
            through tools/recomp/manual_scan.py (which functions they define,
            wrap and name)
Then the lift has two keys. The early one is the one above without the
manual files; the late one adds what manual_scan finds in each of them.
The same late key: the lift is kept as it was, and nothing runs (a hook's
body or a comment changed). Only the same early key: the earlier stages'
output is put back and the last stage runs (an override was added or taken
away). Neither: the whole lift.

Progress goes to stdout, one JSON object a line, for the app to draw:
  {"step": "lift", "done": 2, "total": 5, "what": "..."}
  {"result": "ok", "game_dir": "...", "image": "PAL"}
  {"result": "error", "message": "..."}
Everything the tools print goes to <work>/build.log.

    libpyexec.so device_build.py --kit <dir> --source <folder or .iso>
        --work <dir> --game-out <dir> --libdir <dir> --out <libgame.so>
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time

LOG = None


def progress(step, done, total, what=""):
    print(json.dumps({"step": step, "done": done, "total": total, "what": what}), flush=True)


def finish(result, **kw):
    print(json.dumps(dict(result=result, **kw)), flush=True)


class Failure(Exception):
    pass


def log(msg):
    LOG.write(msg + "\n")
    LOG.flush()
    # And to stdout, which the app copies to logcat; the app reads only the
    # JSON lines for its screen.
    print(msg, flush=True)


def run(cmd, cwd=None, env=None, what="a step"):
    log("$ " + " ".join(str(c) for c in cmd))
    t = time.time()
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       errors="replace")
    if r.stdout.strip():
        log(r.stdout.rstrip())
    log(f"  exit {r.returncode} after {time.time() - t:.1f} s")
    if r.returncode != 0:
        raise Failure(f"{what} failed (exit {r.returncode}); see build.log")


def sha1_of(path):
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# ---- 1. the game ------------------------------------------------------------

def disc_sha1(source, toolkit, xbe_name):
    """The SHA-1 of a disc image's boot XBE, read without unpacking the rest;
    None when the image has none (game_folder then says what is wrong)."""
    sys.path.insert(0, toolkit)
    from tools.xiso.xdvdfs import Xiso
    folder, _, name = xbe_name.replace("\\", "/").rpartition("/")
    with Xiso(source) as iso:
        entry = iso.find(name, folder)
        if entry is None or entry.is_dir:
            return None
        return hashlib.sha1(iso.read(entry)).hexdigest()


def which_image(spec, digest):
    """The release's image with this SHA-1. A Failure saying so plainly for
    one the release knows but this build does not take yet (make_kit.py
    --images marks it not_yet), and for one it does not know."""
    images = spec["images"]
    image = next((i for i in images if i["sha1"] == digest), None)
    ready = [i.get("name") or i["sha1"] for i in images if not i.get("not_yet")]
    if image and not image.get("not_yet"):
        return image
    if image:
        raise Failure(f"This is the {image.get('name') or 'other'} release of {spec['title_name']}, "
                      f"which this build does not support yet. Only the {' or '.join(ready)} "
                      f"release works for now: choose a copy of that one.")
    raise Failure(f"this {spec['xbe']} (SHA-1 {digest}) is not a copy of {spec['title_name']} "
                  f"this release was made for ({', '.join(ready)})")


def game_folder(source, game_out, toolkit, xbe_name):
    """The folder the game runs from: the source itself, or an ISO's files."""
    if os.path.isdir(source):
        if not os.path.isfile(os.path.join(source, xbe_name)):
            raise Failure(f"there is no {xbe_name} in {source}")
        return source
    if not os.path.isfile(source):
        raise Failure(f"{source} is not a folder or a disc image")
    st = os.stat(source)
    stamp = os.path.join(game_out, ".extracted-from")
    mark = f"{source}\n{st.st_size}\n{int(st.st_mtime)}\n"
    if os.path.isfile(stamp) and open(stamp).read() == mark and \
            os.path.isfile(os.path.join(game_out, xbe_name)):
        return game_out
    sys.path.insert(0, toolkit)
    from tools.xiso.xdvdfs import Xiso
    shutil.rmtree(game_out, ignore_errors=True)
    os.makedirs(game_out, exist_ok=True)
    with Xiso(source) as iso:
        entries = [(d, e) for d, e in iso.walk()]
        files = [(d, e) for d, e in entries if not e.is_dir]
        for i, (d, e) in enumerate(files):
            rel = (d + "/" + e.name).lstrip("/")
            dest = os.path.join(game_out, rel)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            iso.extract(e, dest)
            if i % 20 == 0 or i == len(files) - 1:
                progress("game", i + 1, len(files), rel)
    open(stamp, "w").write(mark)
    return game_out


# ---- 3. the lift ------------------------------------------------------------

def lift(kit, spec, work, game, image, env, xbe_digest):
    project = os.path.join(work, "project")
    xdir = os.path.join(work, "xbe")
    # A fresh copy of the title's project each time: the lift writes into it.
    shutil.rmtree(project, ignore_errors=True)
    shutil.copytree(os.path.join(kit, "recipe"), project, symlinks=True)
    os.symlink(os.path.join(kit, "toolkit"), os.path.join(project, "xboxrecomp"))
    # The pipeline writes beside the XBE it is given, so it gets a copy.
    os.makedirs(xdir, exist_ok=True)
    xbe = os.path.join(xdir, spec["xbe"])
    shutil.copyfile(os.path.join(game, spec["xbe"]), xbe)

    name = image.get("name", "")
    early, key = lift_keys(kit, spec, xbe_digest, image)
    if lift_cached(kit, spec, work, project, key):
        log(f"lifting {name}: the same as the last build's lift, kept")
        progress("lift", 1, 1, name)
        return project
    resume = spec.get("lift_resume") or {}
    resumed = bool(resume.get("args")) and stages_cached(spec, work, project, early)
    hook = spec.get("lift")
    if hook:
        cmd = [sys.executable, os.path.join(project, hook[0])] + \
              [a.replace("{xbe_dir}", xdir) for a in hook[1:]]
        if resumed:
            cmd += resume["args"]
        cwd = project
        log(f"lifting {name} with the title's recipe" +
            (": its last stage only, the earlier ones kept" if resumed else ""))
    else:
        cmd = default_lift(kit, project, xbe, image, work, env)
        cwd = os.path.join(kit, "toolkit")
        log(f"lifting {name} with the toolkit's pipeline")
    progress("lift", 0, 1, name)
    run(cmd, cwd=cwd, env=env, what="the translation to C")
    lift_keep(spec, work, project, key)
    if hook:
        stages_keep(spec, work, project, early)
    progress("lift", 1, 1, name)
    return project


def default_lift(kit, project, xbe, image, work, env):
    """A recipe that names no lift is lifted as the desktop builder lifts it
    (tools/builder, lift()): the toolkit's recompile.py into the project,
    with the image's seeds and XBE patches."""
    # This image's addresses: its own folder when the recipe has one per
    # image, else the recipe's config/.
    config = os.path.join(project, image.get("config") or "config")
    # Which XDK functions sit where in this image: the recipe's, else found
    # here by signature. Beside the XBE, named after it, where recompile.py
    # looks.
    stem = os.path.splitext(os.path.basename(xbe))[0]
    symbols = os.path.join(os.path.dirname(xbe), stem + "_xdk_symbols.json")
    carried = os.path.join(config, "xdk_symbols.json")
    if os.path.isfile(carried):
        shutil.copyfile(carried, symbols)
    else:
        progress("lift", 0, 1, "naming the XDK functions")
        run([sys.executable, "-m", "tools.xdk_symbols", xbe,
             "--cli", os.path.join(kit, "bin", "XbSymbolDatabaseCLI"), "--out", symbols],
            cwd=os.path.join(kit, "toolkit"), env=env, what="XbSymbolDatabase")
    cmd = [sys.executable, os.path.join(kit, "toolkit", "scripts", "recompile.py"), xbe,
           "--work-dir", os.path.join(work, "pipe", "out"), "--project", project]
    seeds = os.path.join(config, "seeds.json")
    if os.path.isfile(seeds):
        cmd += ["--seeds", seeds]
    # An image with a folder of its own has its patches there or none: the
    # toolkit's config/xbe_patches/<TITLEID>.json cannot say which image
    # it is for.
    patches = os.path.join(config, "xbe_patches.json")
    if os.path.isfile(patches):
        cmd += ["--xbe-patches", patches]
    elif image.get("config"):
        cmd.append("--no-xbe-patches")
    return cmd


# ---- 4-5. compile and link --------------------------------------------------

def tree_digest(h, root, exts=None, sizes_only=False, skip=()):
    """Every file under root (its path from root, and its bytes, or only its
    size where sizes_only) into h, in a fixed order, but for the paths in skip
    (from root, with /). Links are followed."""
    if not os.path.isdir(root):
        h.update(b"-")
        return
    for d, dirs, files in os.walk(root, followlinks=True):
        dirs.sort()
        for f in sorted(files):
            if exts and not f.endswith(exts):
                continue
            full = os.path.join(d, f)
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            if rel in skip:
                continue
            h.update(rel.encode() + b"\0")
            if sizes_only:
                h.update(str(os.path.getsize(full)).encode() + b"\0")
            else:
                with open(full, "rb") as fh:
                    for b in iter(lambda: fh.read(1 << 20), b""):
                        h.update(b)


def lift_keys(kit, spec, xbe_digest, image):
    """(early, late): what the lift's earlier stages read, and what the whole
    lift reads. Early: the XBE, the image, the lift command, the recipe but
    its manual files, and the toolkit (the pipeline and its tables). Late:
    that, and what manual_scan finds in each manual file. Without a
    "lift_resume" the two are one key over the whole recipe."""
    resume = spec.get("lift_resume") or {}
    manual = list(resume.get("manual", []))
    h = hashlib.sha1()
    h.update(json.dumps([xbe_digest, image.get("name", ""), image.get("config", ""),
                         spec.get("lift"), spec.get("gen_dir"), spec.get("placeholders"),
                         resume]).encode())
    tree_digest(h, os.path.join(kit, "recipe"), skip=set(manual))
    tree_digest(h, os.path.join(kit, "toolkit"))
    early = h.hexdigest()
    if not manual:
        return early, early
    # The scanner the lift itself uses, from the kit's toolkit. Each file on
    # its own: what the lift is given is these files one after another, and a
    # scan finds the same in the whole as in its parts (it reads lines, and an
    # #if 0 cannot run from one file into the next).
    sys.path.insert(0, os.path.join(kit, "toolkit"))
    try:
        from tools.recomp.manual_scan import scan
    finally:
        sys.path.pop(0)
    h = hashlib.sha1(early.encode())
    for rel in manual:
        path = os.path.join(kit, "recipe", rel)
        if not os.path.isfile(path):
            h.update(rel.encode() + b"\0-\0")
            continue
        found = scan(path)
        h.update(rel.encode() + b"\0" +
                 json.dumps([sorted(x) for x in found]).encode() + b"\0")
    return early, h.hexdigest()


def stages_cached(spec, work, project, key):
    """The earlier stages' output kept under key moved into project; False
    where there is none. Moved, not copied: it is moved back after the lift."""
    resume = spec.get("lift_resume") or {}
    cache = os.path.join(work, "stagecache")
    try:
        with open(os.path.join(cache, "key.txt")) as f:
            if f.read().strip() != key:
                return False
    except OSError:
        return False
    keep = resume.get("keep", [])
    if not keep or not all(os.path.isdir(os.path.join(cache, "out", k)) for k in keep):
        return False
    # The key goes first: a stop part-way leaves a cache that is not used.
    os.remove(os.path.join(cache, "key.txt"))
    for k in keep:
        dst = os.path.join(project, k)
        shutil.rmtree(dst, ignore_errors=True)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.move(os.path.join(cache, "out", k), dst)
    return True


def stages_keep(spec, work, project, key):
    """The earlier stages' output moved out of project for the next build."""
    keep = (spec.get("lift_resume") or {}).get("keep", [])
    if not keep:
        return
    cache = os.path.join(work, "stagecache")
    shutil.rmtree(cache, ignore_errors=True)
    for k in keep:
        src = os.path.join(project, k)
        if not os.path.isdir(src):
            return
        dst = os.path.join(cache, "out", k)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.move(src, dst)
    with open(os.path.join(cache, "key.txt"), "w") as f:
        f.write(key)


def lift_outputs(spec):
    """What the compile takes from a lift: the generated sources and the
    headers the lift writes (the recipe's placeholders)."""
    return [spec["gen_dir"]] + list(spec.get("placeholders", []))


def lift_cached(kit, spec, work, project, key):
    """The lift kept under key put into project; False where there is none."""
    cache = os.path.join(work, "liftcache")
    try:
        with open(os.path.join(cache, "key.txt")) as f:
            if f.read().strip() != key:
                return False
    except OSError:
        return False
    for rel in lift_outputs(spec):
        src, dst = os.path.join(cache, "out", rel), os.path.join(project, rel)
        if os.path.isdir(src):
            shutil.rmtree(dst, ignore_errors=True)
            shutil.copytree(src, dst)
        elif os.path.isfile(src):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst)
        else:
            return False
    return True


def lift_keep(spec, work, project, key):
    """This lift's output kept for the next build (the one before replaced)."""
    cache = os.path.join(work, "liftcache")
    shutil.rmtree(cache, ignore_errors=True)
    for rel in lift_outputs(spec):
        src, dst = os.path.join(project, rel), os.path.join(cache, "out", rel)
        if os.path.isdir(src):
            shutil.copytree(src, dst)
        elif os.path.isfile(src):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst)
    # The key last: a cache cut short by a stop has no key and is not used.
    with open(os.path.join(cache, "key.txt"), "w") as f:
        f.write(key)


def headers_key(kit, project, zig):
    """Everything a compiled file could include, and the compiler: the
    headers' bytes (the kit's own, the toolkit's, the project's), the
    sysroot's and zig's library by name and size, and zig's size."""
    h = hashlib.sha1()
    hdr = (".h", ".inc", ".hpp", ".def")
    for root in (os.path.join(kit, "headers"), os.path.join(kit, "toolkit"), project):
        tree_digest(h, root, exts=hdr)
    tree_digest(h, os.path.join(kit, "sysroot"), sizes_only=True)
    tree_digest(h, os.path.join(kit, "zig"), sizes_only=True)
    h.update(str(os.path.getsize(zig) if os.path.isfile(zig) else -1).encode())
    return h.hexdigest()


def expand(args, kit, project):
    return [a.replace("{kit}", kit).replace("{project}", project) for a in args]


def zig_env(kit, work, env):
    sysroot = os.path.join(kit, "sysroot")
    crt = os.path.join(sysroot, "usr", "lib", "aarch64-linux-android", "30")
    libc = os.path.join(work, "libc.txt")
    with open(libc, "w") as f:
        f.write(f"include_dir={sysroot}/usr/include\n"
                f"sys_include_dir={sysroot}/usr/include/aarch64-linux-android\n"
                f"crt_dir={crt}\ncc_dir={crt}\n"
                "msvc_lib_dir=\nkernel32_lib_dir=\ndarwin_sdk_dir=\n")
    e = dict(env)
    e["ZIG_LIBC"] = libc
    e["ZIG_LIB_DIR"] = os.path.join(kit, "zig", "lib")
    e["ZIG_GLOBAL_CACHE_DIR"] = os.path.join(work, "zig-cache")
    e["ZIG_LOCAL_CACHE_DIR"] = os.path.join(work, "zig-cache")
    return e


def compile_all(kit, spec, project, work, zig, env, jobs):
    obj = os.path.join(work, "obj")
    shutil.rmtree(obj, ignore_errors=True)
    os.makedirs(obj)
    units = []
    for t in spec["title_sources"]:
        units.append((os.path.join(project, t["src"]), expand(t["flags"], kit, project)))
    gen = os.path.join(project, spec["gen_dir"])
    gen_flags = expand(spec["gen_flags"], kit, project)
    for name in sorted(os.listdir(gen)):
        if name.endswith(".c"):
            units.append((os.path.join(gen, name), gen_flags))
    target = spec.get("target", "aarch64-linux-android")
    cache = os.path.join(work, "objcache")
    os.makedirs(cache, exist_ok=True)
    hkey = headers_key(kit, project, zig)
    used, reused = set(), [0]

    def one(i_unit):
        i, (src, flags) = i_unit
        out = os.path.join(obj, f"{i:04d}-{os.path.basename(src)}.o")
        h = hashlib.sha1()
        h.update(json.dumps([hkey, target, flags]).encode())
        with open(src, "rb") as fh:
            h.update(fh.read())
        kept = os.path.join(cache, h.hexdigest() + ".o")
        used.add(os.path.basename(kept))
        if os.path.isfile(kept):
            shutil.copyfile(kept, out)
            reused[0] += 1
            return src, out, 0, ""
        cmd = [zig, "cc", "-target", target, "-c", *flags, "-o", out, src]
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if r.returncode == 0:
            shutil.copyfile(out, kept + ".partial")
            os.replace(kept + ".partial", kept)
        return src, out, r.returncode, (r.stdout + r.stderr)

    objects, done, failed = [], 0, []
    progress("compile", 0, len(units))
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        for src, out, rc, text in pool.map(one, enumerate(units)):
            done += 1
            if text.strip():
                log(f"{os.path.basename(src)}:\n{text.rstrip()}")
            if rc != 0:
                failed.append(os.path.basename(src))
            objects.append(out)
            progress("compile", done, len(units), os.path.basename(src))
    if failed:
        raise Failure(f"{len(failed)} file(s) did not compile ({', '.join(failed[:3])}); see build.log")
    # Only this build's objects kept: the cache holds one game, not every one.
    for name in os.listdir(cache):
        if name not in used:
            try:
                os.remove(os.path.join(cache, name))
            except OSError:
                pass
    log(f"compiled {len(units) - reused[0]} file(s), {reused[0]} kept from the last build")
    return objects


def link(spec, objects, libdir, out, zig, env, work, kit):
    progress("link", 0, 1)
    tmp = out + ".partial"
    # Android's own libraries (libm, libdl) as stubs to link against: zig
    # looks for a -l only in the -L folders.
    crt = os.path.join(kit, "sysroot", "usr", "lib", "aarch64-linux-android", "30")
    cmd = [zig, "cc", "-target", spec.get("target", "aarch64-linux-android"), "-shared",
           "-o", tmp, *objects, "-L" + libdir, "-L" + crt, "-lmain",
           "-Wl,-soname,libgame.so", *spec.get("link_flags", [])]
    run(cmd, env=env, what="linking the game")
    os.replace(tmp, out)
    progress("link", 1, 1)


def main():
    global LOG
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--kit", required=True)
    ap.add_argument("--source", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--game-out", required=True)
    ap.add_argument("--libdir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()

    os.makedirs(a.work, exist_ok=True)
    LOG = open(os.path.join(a.work, "build.log"), "w", buffering=1)
    spec = json.load(open(os.path.join(a.kit, "android-build.json")))
    zig = os.path.join(a.libdir, "libzig.so")
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", PYTHONUNBUFFERED="1",
               TMPDIR=os.path.join(a.work, "tmp"))
    os.makedirs(env["TMPDIR"], exist_ok=True)
    # XbSymbolDatabase's tool where a desktop release has it (bin/ beside the
    # toolkit), which is where a title's own lift looks for it. A link: Android
    # starts programs only from the APK's library folder.
    cli = os.path.join(a.kit, "bin", "XbSymbolDatabaseCLI")
    os.makedirs(os.path.dirname(cli), exist_ok=True)
    if os.path.lexists(cli):
        os.remove(cli)
    os.symlink(os.path.join(a.libdir, "libxbsdbcli.so"), cli)
    t0 = time.time()
    try:
        # A disc image is checked before it is unpacked: a copy this build
        # does not take is turned away in seconds, and the game unpacked
        # before (game_out, which unpacking empties first) is left as it is.
        if os.path.isfile(a.source):
            try:
                digest = disc_sha1(a.source, os.path.join(a.kit, "toolkit"), spec["xbe"])
            except Exception as e:  # noqa: BLE001 -- unpacking says what is wrong
                log(f"the disc image's {spec['xbe']} could not be read before unpacking: {e}")
                digest = None
            if digest:
                which_image(spec, digest)
        game = game_folder(a.source, a.game_out, os.path.join(a.kit, "toolkit"), spec["xbe"])
        progress("check", 0, 1)
        digest = sha1_of(os.path.join(game, spec["xbe"]))
        image = which_image(spec, digest)
        progress("check", 1, 1, image.get("name", ""))
        project = lift(a.kit, spec, a.work, game, image, env, digest)
        zenv = zig_env(a.kit, a.work, env)
        objects = compile_all(a.kit, spec, project, a.work, zig, zenv, a.jobs)
        link(spec, objects, a.libdir, a.out, zig, zenv, a.work, a.kit)
        with open(os.path.join(a.work, "stamp.json"), "w") as f:
            json.dump({"source": a.source, "sha1": digest, "kit": spec.get("kit_version"),
                       "game_dir": game, "image": image.get("name", "")}, f)
        log(f"built in {time.time() - t0:.1f} s")
        finish("ok", game_dir=game, image=image.get("name", ""), seconds=round(time.time() - t0, 1))
        return 0
    except Failure as e:
        log(f"FAILED: {e}")
        finish("error", message=str(e))
        return 1
    except Exception as e:  # noqa: BLE001 -- the app shows whatever went wrong
        import traceback
        log(traceback.format_exc())
        finish("error", message=f"{type(e).__name__}: {e}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
