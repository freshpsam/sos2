# Quake

An offline SOS2 arena match on the built-in map. A match ends when
you or one of the three bots reaches eight frags. Fighters respawn automatically.
Pulse fires a rapid beam. Orb launches a slower projectile that deals splash
damage on impact.

| Action | Keyboard and pointer | Touch |
| --- | --- | --- |
| Move | WASD | Drag the lower-left joystick. Tilt farther to move faster. |
| Look | Arrows or drag the arena | Drag the arena |
| Fire | F, Enter, or click the arena | Tap the arena, or hold and drag Fire |
| Switch weapons | 1 for Pulse, 2 for Orb | Tap the weapon |
| Jump | Space | Jump |
| Scores | Tab | Scores |
| Restart | R | Play Again on the final scoreboard |

On a multitouch-enabled SOS2 system, hold the joystick with one thumb and
hold Fire with the other. Drag from Fire to aim as you shoot. Releasing
either thumb ends its own gesture. Earlier systems provide one touch
gesture at a time.

## Build and run

Build it with the usual SOS2 app targets. Run `make fetch` first on a fresh
checkout. For an x64 QEMU session run
`make ARCH=x64 engine` and `make ARCH=x64 run`, then open Quake from
the dock. The corresponding device targets package `quake.sos2app`
under `build/apps-<arch>/`. The package contains the header, icon, and a
stripped executable with the compressed level embedded. It needs no files in
`/data` and uses the system's OpenGL ES library.

## Engine and level

The port uses the original BSP v46 format, brush sweeps, visibility data, and
step-and-slide solver. Its OpenGL ES renderer draws planar and triangle
surfaces using the BSP's baked lightmaps. It generates the arena's material
tiles, robot models, and weapon effects locally. Bots navigate a grid derived
from the map's collision geometry.

The source for the original level is `maps/bake.py`. To regenerate the
embedded map, run the following with NetRadiant's `netradiant-q3map2` on
`PATH` (or pass its executable path as the first argument).

```sh
python3 apps/quake/maps/bake.py
```

The derived files in `engine/` came from id Software's Quake III Arena GPL
release at revision `dbe4ddb10315479fc00086f08e25d968b4b43c49`. Their headers
describe the SOS2 changes. The app source is GPL-2.0-or-later. See
[the GPL text](engine/COPYING.txt) and the [upstream source](https://github.com/id-Software/Quake-III-Arena/tree/dbe4ddb10315479fc00086f08e25d968b4b43c49/code).
