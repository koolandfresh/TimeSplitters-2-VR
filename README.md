# TimeSplitters 2 VR

TimeSplitters 2 in virtual reality on the Meta Quest 3 and Quest 2: every
level in stereo, the gun in your hand, two guns in two hands, the HUD on
your guns and your wrist, and a VR menu for comfort, graphics and the
game's own rules. A fan project, built on
[split2-recomp](https://github.com/phobos665/split2-recomp), a static
recompilation of the Xbox game.

**Bring your own game.** This repository and its builds contain no game
code or data. The app asks for your own copy of TimeSplitters 2 on the
headset and builds the game there from it.

**Status: preview.** What it does is in [the changelog](docs/vr/CHANGELOG.md),
what is next in [the roadmap](docs/vr/ROADMAP.md).

## What you need

- A Meta Quest 3 or Quest 2 (a Quest 3S takes the Quest 3's settings, a
  Quest Pro the Quest 2's), with developer mode on, so the app can be
  installed from outside the store.
- TimeSplitters 2, the **USA** Xbox release: a disc image (`.iso`) or a
  folder with the disc's files. The PAL release is not supported yet, and
  the app says so if it is given one.
- A PC to install the app with (SideQuest, or `adb`).

## Install and play

1. Install the APK on the headset: with SideQuest, or
   `adb install -r ts2vr-<version>.apk`.
2. Copy your disc image or the disc's folder onto the headset over USB, into
   `Download/`, `roms/` or `games/`.
3. On the headset, open **TimeSplitters 2 VR** from the library's Unknown
   Sources, allow it to read your files, and pick your copy of the game.
4. The first start builds the game on the headset, which takes a few
   minutes. After that it starts straight into the game.

Click both sticks for the VR menu. Hold the Meta button to recentre.

## Controls

| Touch | Does |
| --- | --- |
| Right trigger | Fire (with two guns, each trigger fires its own gun) |
| Left stick / right stick | Move / turn (smooth or snap) |
| A | Next weapon; held, the weapon wheel round your hand |
| B | Reload (or flick the gun down) |
| X | Use |
| Right grip | Second fire |
| Left stick click | Crouch (or crouch for real) |
| Menu | Pause |
| Both sticks clicked | The VR menu |

The full list, every VR menu page and every setting are in
[docs/vr/README.md](docs/vr/README.md).

## Building it yourself

The APK is built in WSL (Ubuntu) on Windows with the Android SDK and NDK
27, a JDK 17 and Python 3:

```sh
git clone --recursive https://github.com/koolandfresh/TimeSplitters-2-VR.git
cd TimeSplitters-2-VR
bash scripts/build_quest_apk.sh            # build/quest/ts2vr-<version>.apk
```

The first run fetches the headset's toolchain, which takes a while. More in
[docs/vr/README.md](docs/vr/README.md#building-the-apk). The flat game for
Windows, macOS and Linux, which this is built on, builds from the same
sources: see [docs/flat-port.md](docs/flat-port.md).

## Credits

- [split2-recomp](https://github.com/phobos665/split2-recomp) and
  [DirectXbox-Recomp](https://github.com/phobos665/DirectXbox-Recomp)
  (phobos665): the recompiled game and the toolkit under it, vendored in
  `xboxrecomp/`.
- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (sp00nznet): the
  toolkit's origin.
- The third-party libraries in `xboxrecomp/third_party/`, each under its own
  licence.
- The VR port: koolandfresh.

TimeSplitters 2 is a trademark of its owners. This project is not
affiliated with or endorsed by them.

## Legal

You need your own copy of TimeSplitters 2. Do not share the game's files,
the built game, a clone's `src/recomp/` (the game's translated code) or
anything in `build/`. This repository and its releases contain no game code
or assets.

The code in this repository is licensed under the GNU General Public License
v3.0; see [LICENSE](LICENSE). That covers the files committed here, not the
game. The toolkit in `xboxrecomp/` carries its own licence files.
