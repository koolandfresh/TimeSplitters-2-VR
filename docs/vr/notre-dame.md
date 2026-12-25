# Notre Dame in Arcade Custom

On the USA release, choose **Arcade → Arcade Custom**, any mode but Assault, then **Notre Dame**. It is selectable from the first match on a new profile and uses the regular bot and weapon options. By default the bots are the undead cast. The default weapons are the Story level's: Luger Pistol, Shotgun, Vintage Rifle and Luger Pistol (x2), with the Crossbow as the fifth.

The game loads level 34 from the player's own disc. The match covers the nave with its aisles, the west tower and the loft that looks down into the nave, with 16 starts and 18 pickups. The upper galleries, the roofs and the crypt are not part of it: they are long dead ends that never see the nave.

Two arches lead to them, one at each end of the west aisle. Story's own locked door stands in the north one, and a second copy of it closes the south one. The door's model is only in the level's Story pack, so that pack is opened for that single file. Bots only know the pads, links and firing spots on this side of the doors.

The stage list has no spare slot for this arena. It has a row of its own outside the game's table, added while the list is built (`ts2_arena_row` in `src/ts2_arenas.h`). Other rules, Story, Arcade League, challenges and System Link keep the original tables.

## Modes

The two bases are in the west tower and at the far end of the nave, 67 m apart with two routes between them. The BagTag bag is between the tower and the nave. The four zones are at both ends of the west aisle, in the loft and at the far end of the nave. Flame Tag and Virus have four speed pickups of their own. The other modes use the Deathmatch starts and pickups. Assault needs scripted objectives, which only three of the game's maps have.

## Checks

`python3 scripts/test_arenas.py /path/to/game` covers this arena with [Siberia Dam](siberia-dam.md) and [Wild West](wild-west.md). For Notre Dame it also checks the list row, the door file taken from the Story pack (and that the doors are left out without it), and that each door fills its arch from edge to edge. It does not start the renderer or simulate a match.

For a headset playtest on each platform, play Capture the Bag, BagTag, Zones and Flame Tag with bots, and check the stage picture, both closed doors (walk into them, shoot them and use them), bots on the tower stairs and in the loft, weapon sets, a restart and frame times in the nave during combat. Then confirm that the other two arenas and Story Notre Dame are unchanged.
