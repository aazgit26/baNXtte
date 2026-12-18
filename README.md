# baNXtte

Pokemon generations 3 to 5 (GBA and DS) in widescreen, on a modded Switch. A fork of
[FullDex](https://github.com/mamesj/fulldex) with everything but that taken out.

Open the program: a list of your ROMs. Press A on one: it boots.

**In a DS game.** `+` opens the menu, which has three things in it: the frame rate (60 or 30), the
3D resolution (192p, the DS's own, to 720p) and RetroAchievements. The first two are remembered for each
game, and start at 60 and 288p. `-` there, twice, goes back to the ROM list; save in the game first. The right stick
moves a touch cursor, `ZL` touches, and clicking the stick swaps the screens. `ZR` held fast forwards.

**In a GBA game.** The same, without the frame rate and the 3D resolution: the games have no 3D and run at 60
already. As `+` is the menu, `X` is START (the game's own menu, as in the DS games) and `Y` or `-` is SELECT.

**Plays** Black, White, Black 2, White 2, Platinum, HeartGold, SoulSilver, Diamond and Pearl, and hacks of
them (`.nds`; other DS games are listed in grey). Ruby, Sapphire, Emerald, FireRed and LeafGreen, and hacks of them (`.gba`).
A GBA hack is in widescreen when one of FullDex's patches fits it (Radical Red, Unbound, Emerald Legacy, Inclement
Emerald and others); the rest, and any other GBA game, are in the GBA's own shape.

## Build

Needs git, python3 and Docker (on Windows, inside WSL2):

    ./build.sh path/to/your-soulsilver-us.nds

Without a ROM it builds too, but that build cannot play HeartGold or SoulSilver: the addresses of their
functions are worked out from your own ROM. (Addresses only; nothing of the game goes in the program.)

## Install

Unpack `baNXtte-switch.zip` (from Releases, or `out/` after building) onto the SD card: it makes
`/switch/baNXtte/`. Put your `.nds` and `.gba` ROMs in `/switch/baNXtte/roms/`. Start it with the full memory:
hold R while starting any game, then pick baNXtte; not from the album.

**Coming from FullDex:** copy the `roms` and `saves` folders from `/switch/pokemon-ds-wide/` into
`/switch/baNXtte/`. Its saves are used as they are (save states are not). Copy `settings.cfg` too to keep your
RetroAchievements login.

Its files there: `banxtte.cfg` (each game's frame rate and resolution, and the RetroAchievements login), `banxtte.log`.

## RetroAchievements

Casual (softcore) only: hardcore is off. The widescreen changes alter the games while they run, which
hardcore does not allow.

## Settings

Fixed, in `struct Settings` (`frontend/main.cpp`): merged screens, the screen's own shape, sharp pixels, no
filter, the 3D world out to the sides, wide map loading, the battle menu as a strip.
RetroAchievements turns wide map loading off (it needs the game's memory laid out as on a DS).

## Tests

    gba/fetch.sh build-switch/mgba
    cmake -S . -B build -G Ninja -DSSR_GENERATED_DIR=$PWD/tools/bw2/stubgen
    ninja -C build banxtte plain_ui && mkdir -p /tmp/ui && build/plain_ui /tmp/ui

`build/banxtte game.gba` (or `.nds`, with `--interp`) plays one in a window.

## Credits

Based on [FullDex](https://github.com/mamesj/fulldex), with melonDS and mGBA. Made with help from Claude (Anthropic).

## Licence

GPL-3.0, as FullDex and melonDS; mGBA is under the MPL 2.0. See LICENSE and NOTICE. No ROMs, BIOS or saves
are included or will be provided. Not affiliated with Nintendo, Game Freak, The Pokemon Company or FullDex.
