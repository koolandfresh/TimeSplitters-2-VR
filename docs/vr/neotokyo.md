# NeoTokyo in Arcade Custom

On the USA release, choose **Arcade → Arcade Custom**, any mode but Assault, then **NeoTokyo**. It is selectable from the first match on a new profile and uses the regular bot and weapon options. By default the bots are Krayola, Ghost, Sadako, Chastity, Barby Gimp, Riot Officer, Milkbaby, The Master, Jo-Beth Casey and Kitten Celeste. The default weapons are the Story level's Silenced Pistol, SBP90 Machinegun, Scifi Handgun and Sniper Rifle. Story has only those four that Arcade can use, so the fifth is a pair of its SBP90 Machineguns.

The game loads level 38 from the player's own disc. The match covers the streets from the arcades to the raised bridge, the walkway and balcony above them, and the passage underneath, with 16 starts and 18 pickups. The police station and the sewer are not part of it: they are long dead ends.

Two ways out are closed with the level's own sliding doors, locked: three across the tunnel below the steps, and two by two in the far mouth of the passage. Bots only know the pads, links and firing spots on this side of them.

The disc has no Arcade pack for this level, so its Story pack is opened in its place, as for [Chicago](chicago.md). The four skips in the streets are marked for the match too. The cars, the laser wall and the station's furniture are left out.

## Modes

The two bases are in the passage and on the north road, 147 m apart with two routes between them. The BagTag bag is by the arcades. There are five zones. Flame Tag and Virus have four speed pickups of their own. The other modes use the Deathmatch starts and pickups. Assault needs scripted objectives, which only three of the game's maps have.

## Checks

`python3 scripts/test_arenas.py /path/to/game` covers this arena with the others. For NeoTokyo it also checks that the doors fill both openings. It does not start the renderer or simulate a match.

For a headset playtest on each platform, play Capture the Bag, BagTag, Zones and Flame Tag with bots, and check the stage picture, loading, both sets of doors (walk into them and shoot them), bots using the walkway and the passage, a restart, and frame times along the road with the most bots. Then confirm that the other arenas and Story NeoTokyo are unchanged.
