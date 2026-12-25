# Wild West in Arcade Custom

On the USA release, choose **Arcade → Arcade Custom**, any mode but Assault, then **Wild West**. It is selectable from the first match on a new profile and uses the regular bot and weapon options. By default the bots are the western characters. The default weapons are the Story level's: Garrett Revolver (single and x2), Vintage Rifle and Grenade Launcher, with TNT standing in for its Gun Powder.

The entry uses dormant stage slot 18, the last one the stage list has. The game loads level 32 from the player's own disc. The match covers the mine end of the level: the canyon ledge, the camp and its cabin, the shaft and the mine floor. It has 16 starts and 16 pickups. The first seven starts and eleven of the weapons are where the level's unused Arcade layout has them.

The rail tunnel is the only way to the rest of the level. Two of the level's own double gates, locked, close its mouth. Bots only know the pads, links and firing spots on this side of them. Other rules, Story, Arcade League, challenges and System Link keep the original tables.

## Modes

The two bases are at the camp and on the mine floor, 83 m apart with two routes between them. The BagTag bag is on the mine floor by the ramp. The four zones are on the ledge, the shaft ramps, the mine floor and by the gates. Flame Tag and Virus have four speed pickups of their own. The other modes use the Deathmatch starts and pickups. Assault needs scripted objectives, which only three of the game's maps have.

## Checks

`python3 scripts/test_arenas.py /path/to/game` covers this arena [Siberia Dam](siberia-dam.md) and [Notre Dame](notre-dame.md). For Wild West it also runs the level's pad file through the lifted loader and compares what is kept, and checks that the gates reach into the rock on both sides of the tunnel. It does not start the renderer or simulate a match.

For a headset playtest on each platform, play Capture the Bag, BagTag, Zones and Flame Tag with bots, and check the stage picture, the closed gates (walk into them, shoot them and use them), each rule with bots, bot routes down the shaft, sightlines from the ledge, weapon sets, a restart and frame times during combat. Then confirm that Siberia Dam and Story Wild West are unchanged.
