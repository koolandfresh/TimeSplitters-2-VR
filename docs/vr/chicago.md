# Chicago in Arcade Custom

On the USA release, choose **Arcade → Arcade Custom**, any mode but Assault, then **Chicago**. It is selectable from the first match on a new profile and uses the regular bot and weapon options. By default the bots are the gangsters. The default weapons are the Story level's: Silenced Luger, Vintage Rifle, Tommy Gun, Shotgun and TNT.

The game loads level 20 from the player's own disc. The match covers the two middle streets, the bar and pool room between them and the flat above, with 16 starts and 18 pickups. The club is not part of it: it is a chain of rooms with one way in, two streets further on.

Three ways out are closed with the level's own pieces:

- The street north has two of its iron gates end to end, locked, with their outer ends inside the buildings.
- The storeroom doorway has the blocked door that Story puts there on Easy.
- The warehouse doorway has a second one.

Bots only know the pads, links and firing spots on this side of them.

The disc has no Arcade pack for this level. Its Story pack is opened in its place, with five of the match's own pictures from `l_100.pak` (`ts2_arena_pack` in `src/ts2_arenas.h`). The arena is not listed if the Story pack cannot be opened. Most of the scenery is marked for Story only, so the bar's and flat's furniture, the hydrants, phone booths and bins are marked for the match too, on a private copy of the table. The warehouse doors that a script opens, the powder barrel and the pool balls are left out.

## Modes

The two bases are at the north end and on the first street, 119 m apart with two routes between them. The BagTag bag is in the bar. The five zones are at both ends of the first street, at the north end, in the bar and on the middle street. Flame Tag and Virus have four speed pickups of their own. The other modes use the Deathmatch starts and pickups. Assault needs scripted objectives, which only three of the game's maps have.

## Checks

`python3 scripts/test_arenas.py /path/to/game` covers this arena with [Siberia Dam](siberia-dam.md), [Wild West](wild-west.md) and [Notre Dame](notre-dame.md). For Chicago it also checks that the opened packs hold every file the Arcade packs share, that the scenery chosen is what a match shows, and that the gates and doors span their openings. It does not start the renderer or simulate a match.

For a headset playtest on each platform, play Capture the Bag, BagTag, Zones and Flame Tag with bots, and check the stage picture, loading, the gates and both blocked doors (walk into them and shoot them), the furniture, bots going through the bar and up to the flat, a restart, and frame times looking along the streets with the most bots. Then confirm that the other arenas and Story Chicago are unchanged.
