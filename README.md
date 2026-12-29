# TimeSplitters 2 VR

A full VR version of TimeSplitters 2, for the Meta Quest and for PC VR headsets.

[Support the project](https://buymeacoffee.com/koolandfresh)

[Click here to download the latest release](https://github.com/koolandfresh/TimeSplitters-2-VR/releases/latest)

Enjoy a full VR version of TimeSplitters 2!

This is a fan project, built on
[split2-recomp](https://github.com/phobos665/split2-recomp), a static
recompilation of the Xbox game.

I first bought TS2 on release, nearly 25 years ago (actually, I may have rented it from Blockbuster a few times first!) Loved it, it beat Perfect Dark hands down for me. Recently, I realised a VR version would be pretty awesome. None existed, so here we are with mine, which has taken quite a while but was very much worth it. I made this for myself primarily - I'm sharing it for others. If you like it, feel free to buy me a coffee: https://buymeacoffee.com/koolandfresh

## Features

Features:
- Stereo 3D in-game on Quest 3; Quest 2 and Quest Pro support is a preliminary test and has not been run on either yet
- Full PCVR version available with enhanced lighting and raytracing
- Motion control for guns, including dual wielding and gun melee
- Head tracking and room-scale movement
- Support for 120hz at full speed on a Quest 3, with many customisation options to get the performance and look you want
- Online multiplayer via IP (System Link), including Quest players against PC players
- Dynamic resolution
- 3D binaural surround sound audio
- Manual punching
- Randomizer for story mode
- Map Maker randomizer to create new fully featured maps in seconds with a shedload of options including missions
- Full save backup and restore options for saves and custom maps
- Haptics
- Cheats (can be applied at any time)
- A new lighting system for VR
- Completed models for every weapon and item that did not originally have full grip/underside meshes in the original flat game
- Colour settings - want to play in black and white? go ahead.
- New multiplayer arenas from the story campaign that were not available in arcade mode previously: [Siberia Dam](docs/vr/siberia-dam.md), [Wild West](docs/vr/wild-west.md), [Notre Dame](docs/vr/notre-dame.md), [Chicago](docs/vr/chicago.md) and [NeoTokyo](docs/vr/neotokyo.md)
- and much more, plus more to come!


**You need your own copy of TimeSplitters 2: the USA Xbox release (PAL is not supported yet).** This repository and its downloads contain no game
code or data. The game asks for your copy and builds itself from it, on the
headset or on your PC.

## AI Disclaimer

Development used Claude alongside manual code review, headset testing and analysis of the original HUD rendering.

## What you need

- A Meta Quest (tested mainly on Quest 3), or a Windows PC with a VR headset
  and its PC VR app (Virtual Desktop, SteamVR or Quest Link)
- TimeSplitters 2, the **USA** Xbox release: a disc image (`.iso`) or a
  folder with the disc's files. The PAL release is not supported yet, and
  the app says so if it is given one.
- On a Quest, a way to install the APK: SideQuest on a PC, `adb`, or
  SideQuest on the headset itself if you download the APK there.
- On a PC, Windows 10 or 11 (64-bit), and a few GB free for the build.

### Checking your copy

The supported release is identified by the SHA-1 of the `default.xbe` file
on the disc:

```text
3ec95fe3ae9e7794d83a5b489ad8583f352e0c18
```

Check `default.xbe`, not the `.iso` file. The ISO's own hash depends on how
the disc was dumped (a Redump image and an XISO of the same disc have
different hashes), but `default.xbe` is the same in every good copy of the
USA release.

To check it on a PC:

1. If you have a disc image, extract it first, for example with
   [extract-xiso](https://github.com/XboxDev/extract-xiso):
   `extract-xiso -x TimeSplitters2.iso`. If you have a folder of the disc's
   files, skip this step.
2. Hash `default.xbe`:
   - Windows: `certutil -hashfile default.xbe SHA1`
   - macOS: `shasum default.xbe`
   - Linux: `sha1sum default.xbe`
3. Compare the result with the hash above. If it is different, your copy is
   another release (such as PAL) or a modified or damaged dump.

## Install and play

Both downloads are on the [releases page](https://github.com/koolandfresh/TimeSplitters-2-VR/releases/latest):
`ts2vr-<version>.apk` for the Quest, `ts2vr-pc-<version>-windows-x86_64.zip`
for a PC. Both have the same version number.

### On a Meta Quest

1. Install the APK on the headset: with SideQuest, or
   `adb install -r ts2vr-<version>.apk`.
2. Copy your disc image or the disc's folder onto the headset over USB, into
   `Download/`, `roms/` or `games/`.
3. On the headset, open **TimeSplitters 2 VR** from the library's Unknown
   Sources, allow it to read your files, and pick your copy of the game.
4. The first start builds the game on the headset, which takes a few
   minutes. After that it starts straight into the game.

### On a PC

1. Unzip `ts2vr-pc-<version>-windows-x86_64.zip` into a folder of its own,
   somewhere you can write to (not Program Files).
2. Start `ts2vr-pc.exe` and pick your disc image or the disc's folder. It
   builds the game on your PC, which takes a few minutes the first time.
3. Start your headset's PC VR app (Virtual Desktop, SteamVR or Quest Link),
   then press Play in the launcher.

Everything stays in that folder: the built game, your saves, MapMaker maps
and settings. Windows may warn that the program is unrecognised, as it is not
signed: choose More info, then Run anyway. To update, the VR menu's Update row
downloads the new zip into `updates\`: close the game and unzip it over the
folder.

### Playing

Click both sticks for the VR menu. Hold the Meta button to recentre.

For online play, see [docs/multiplayer.md](docs/multiplayer.md).

## Controls

| Touch | Does |
| --- | --- |
| Right trigger | Fire (with two guns, each trigger fires its own gun) |
| Left stick / right stick | Move / turn (smooth or snap) |
| A | Next weapon, or hold for the weapon selection wheel round your hand |
| B | Reload (or flick the gun down) |
| X | Use |
| Right grip | Second fire |
| Left stick click | Crouch (or crouch for real) |
| Right stick click | Hold to steady your aim with the sniper scope |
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
