# Multiplayer: System Link for TimeSplitters 2

Status (11 December 2026): System Link works on the Meta Quest (the VR
port) and on Windows, including Quest against PC: four players in split
screen on a PC against one player on a Quest has been played. On Windows it
works between copies on one PC, on a LAN and over the internet. It does not
work on macOS yet. Split-screen multiplayer works on both.

## Playing on the Quest

Open the VR menu (click both sticks) and go to the NETWORK page. One player
hosts; the others pick join and enter the host's address. Then everyone
uses the game's own Arcade > System Link menu, as on the console. To play
over the internet, the host's router must let the game's traffic in: try
Open router (an advanced row on the NETWORK page, which asks the router
through UPnP) first, and if that does not work, forward UDP port 27610 to the host by hand.
Quest and PC players can be in the same match. The rows are described in
`docs/vr/README.md`.

TimeSplitters 2 has System Link (LAN play between consoles) and no Xbox Live,
so there is no online service to replace. The toolkit emulates the console's
network card and carries its Ethernet frames between copies, and the game's
own network code runs unchanged on top. How the card, the sessions and the
crypto work is toolkit material, in
`xboxrecomp/docs/technical/system-link.md`. This file keeps what is specific
to TS2.

## Playing on Windows

On Windows, one copy hosts a
session from the launcher's System Link tab (or `RECOMP_SYSLINK=host`), the
others join it (`RECOMP_SYSLINK=join RECOMP_SYSLINK_HOST=<address>`), and then
everyone uses the game's own Arcade > System Link menu.

Two copies on one PC, each with its own save folder so each has its own
Ethernet address:

```text
copy A: RECOMP_SAVE_DIR=<a> RECOMP_SYSLINK=host RECOMP_SYSLINK_UPNP=0
copy B: RECOMP_SAVE_DIR=<b> RECOMP_SYSLINK=join RECOMP_SYSLINK_HOST=127.0.0.1
```

Add `RECOMP_SYSLINK_LOOPBACK=1` to both and the session is bound to
127.0.0.1: Windows Firewall is then never asked about the game. Without it
the first run raises the firewall's question, and dismissing that leaves a
rule that blocks the game on a real network later.

TS2 keeps its profiles under `UDATA` in the game folder, which
`RECOMP_SAVE_DIR` does not cover. Run scripted copies from copies of the game
folder without `UDATA`.

## How TS2's network code runs

The game links Microsoft's network library (XNet) into its own executable, in
the `XNET` section (VA `0x0020B0E0` in PAL, `0x0020ACC0` in USA, 37,836
bytes). It does not start the stack at boot: nothing touches the network card
until Join Game, or the hosting path, starts XNet. That is also when the
game first asks for the console's Ethernet address.

The PAL driver is five functions at `0x0020F578` to `0x0020FD1E`. Its
interrupt routine (`0x0020F742`) connects on bus level 4. The register-level
trace of what it does is in the toolkit's doc ("What XNet does, measured").

To find a game, XNet broadcasts UDP from port 3074 to port 3074, from IP
0.0.0.1. There is no DHCP on System Link.

## What TS2 needed

One seed. Selecting System Link makes an indirect call to `0x0009D530`
(PAL), which discovery had not found. The skipped call returned 0, the game
took its error path and crashed writing through `0xFFCFFFF0`. The seed is in
`config/pal/seeds.json` and in the toolkit's `config/seeds/4553000A.json`.

Everything else was toolkit work that every title gets: the network card,
a unique Ethernet address per save folder, a kernel fix that had moved the
card's interrupt to vector 0, and real Diffie-Hellman and triple DES in place
of the stubs.

## Measured

Two PAL copies on one PC, Deathmatch, 150 seconds in the level:

| Run | Joined | Match | Frames (host out / in) |
| --- | --- | --- | --- |
| No added delay | yes | held to the end | 1654 / 1506 |
| 100 ms added each way | yes | held to the end | 1336 / 1233 |
| 50 ms each way, 5% loss | yes | held to the end | 1324 / 1157, 130 dropped in all |

In a match TS2 sends about 11 frames a second each way. The largest frame
seen during the join was 298 bytes. Match traffic has not been measured for
frame size.

Two USA copies on one PC (the VR port's Windows build, flat), Deathmatch
on Mexican Mission, 165 seconds in the level: joined, held to the end of
the run, 1849 frames out and 1686 in at the host, none dropped, no
unresolved indirect call. Of the first 400 frames each copy carried, the
largest was 306 bytes (in the join), and once the match is running they
are 76 bytes. Each copy's radar showed the other player moving. The two players
never met, so nothing was seen of one shooting the other.

Split screen over System Link (the same build): four players on the
hosting copy and one on the joining copy, Deathmatch on Mexican Mission,
175 seconds in the level. The game offers System Link with four local
players (Story, Challenge and Arcade League are greyed, Arcade Custom and
System Link are not); the joiner's search shows the game as
"4/16 Players", both lobbies say "5 Players", and the host plays four-way
split screen while the joiner plays full screen. Held to the end of the
run: 2216 frames out and 1781 in at the host (about 12.5 and 10 a second),
none dropped, no unresolved indirect call; the largest of the first 600
frames was 306 bytes. Every view's radar shows the other players. The
four controllers were the input script's (`RECOMP_INPUT_SEQ2`, `_SEQ3`,
`_SEQ4`, new for this): on the "Select Controller" screen each pad presses
A for itself, then each player makes a profile in a panel of their own
and picks a character in one, and controller 1 does the rest.

The script, on fresh saves, after the start screens and the profile (the
same as PAL's as far as System Link): the host presses A at 79, 86, 93,
100, 108 and 118 s (Start Game, Deathmatch, the level, GO, the character,
the game's name) and is in its lobby by 125 s; the joiner presses down and
A at 147 and 150 s (Join Game), A at 161 s (the game found) and at 170 s
(the character); the host's A at 192 s starts the match. With two copies
running the menus are a few seconds slower than with one: at 6 s between
presses one was lost to a screen still arriving. XNet does not start, and
nothing is hosted, until the host's lobby opens.

Quest against PC (USA release): a Windows PC hosting four players in split
screen and a Quest with one player. Joined and played through matches. This is the release's main tested case for the VR port.

## The Quest build

The network card and the sessions are in the Android build, and the APK
asks for the INTERNET permission. The VR menu's NETWORK page hosts or joins
a session (the host's address is entered a number at a time;
`docs/vr/README.md`), and a variable in `files/recomp_env.txt` can still set
a run's session from outside.

The USA release's counterpart of PAL's `0x0009D530` seed is `0x0009D4F0`,
in `config/us/seeds.json`, found from the image alone: the front end keeps
a table of its screens' functions in `.data` (round `0x002BCAF0`), and this
was the one entry discovery had not found.

## Not done or not checked

- macOS. The toolkit's network card is Windows-only: on POSIX the register
  page is plain memory and the game finds no games. This is toolkit work.
- Playing against xemu or a real console. It needs the player's own
  `XboxLANKey` in `keys.ini`. Two recompiled builds agree on an all-zero key,
  which is why they play each other without one. Untested.
- XLink Kai.
- PAL on the Quest. The VR port supports only the USA release for now.
- The intermittent `0xFFFFFFFF` exit (see `CLAUDE.md`) would end a session
  for everyone if it hit the host.
