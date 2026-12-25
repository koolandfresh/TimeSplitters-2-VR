# Siberia Dam in Arcade Custom

On the USA release, choose **Arcade → Arcade Custom**, any mode but Assault, then **Siberia Dam**. It uses the regular stage list, bot and weapon options. Siberia Dam is selectable from the first match on a new profile. No Story progress, Arcade medals, challenges or cheats are required. The default weapons are the Story level's: Silenced Pistol, Soviet S47, Tactical 12-Gauge, Sniper Rifle and Timed Mine. The original Ice Station entry is still available.

The extra entry uses dormant stage slot 17. The game loads level 35 from the player's own disc. The match uses 15 starts and 18 pickups in the outdoor yards and guard posts. The original Arcade doors control access to the rest of the map. There is no invisible wall or teleport. The two bases are 53 m apart, close for the game, since the yards are small. Assault, Story, Arcade League, challenges and System Link keep the original tables.

## Build and checks

Regenerate the USA game code with `python scripts/build.py --no-build --relift` before building an existing PC checkout. The arena wrappers need a fresh lift. The Quest packaging script handles that step.

After lifting, run `python3 scripts/test_arenas.py /path/to/game` on Linux with a C compiler. It runs the lifted menu builder, unlock and selection logic against the local XBE, checks first-match access in blank profile slots 1 and 16 with cheats off, checks the preview directory and compares the start and pickup pads against the outdoor navigation graph. It does not start the renderer or simulate a match.

For a headset playtest on each platform, check the preview and scroll position, start each rule with bots, change weapon sets, respawn and restart. Check the gate to the interior, bot routes through doors, sightlines from the upper walkway and frame times during combat. Return to Arcade and confirm that Ice Station and Story Siberia remain playable.
