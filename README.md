# Atlas

![Atlas on the map: realistic terrain, buildings by category, the shortcut bar, and the machine configuration panel](docs/screenshot-map.webp)

Atlas is a [Satisfactory](https://www.satisfactorygame.com/) mod that turns the game's map into a map of your factory. Every building you own shows up on it to scale and stays
current as you build, modded buildings included. You can also build, wire, dismantle and reconfigure from the map,
so a trip across the world to change one recipe is no longer a trip.

For Satisfactory 1.2 with [SML](https://ficsit.app/mod/SML) 3.12. Mod reference: `FactoryAtlas`.

It is built to be cheap. With the minimap off, Atlas draws nothing until you open the map.

## The map

- Every building drawn in its own outline from above, coloured by category, by your own colours, or by its real paint
- Satisfactory Calculator's realistic terrain under your factory, or the game's own map image
- Layers for each category and building type, so you can hide what you don't need
- A height slider to show a single floor, or **Alt + mouse wheel** to step through the floors of whatever factory is under the cursor
- Collectibles, resource nodes, wells, spore flowers, gas pillars and radioactivity. Spoiler-free mode hides all of it
- Status lights when zoomed in: green producing, purple overclocked, yellow standby, red error
- Up to 8x zoom, fullscreen, and a second window for another monitor
- Image export at 4K, 8K or 32K, either as flat shapes or with every building rendered the way the game draws it
- Basic or read-only map (Mods > Atlas) if you only want to look and don't want any of the tools

## Minimap

A small Atlas map in a corner of the screen while you play. It sits north up and centred on you, and shows what
the big map shows. Other players show on it too. Inside a factory it leaves out the floors above you, so you see where you're
standing rather than the roof. Pick the size, zoom and corner on the Settings tab of the Atlas panel.

## Working from the map

| | |
|---|---|
| **Hover** | name, height and coordinates of any building, plus optional efficiency and clock speed of machines |
| **Click a machine** | set its clock speed or recipe, or pause it |
| **Ctrl + right click / Ctrl + left click** | copy a building's settings, then paste them. Drag to paste onto many at once |
| **Drag from a port** | build belts, pipes, hypertubes and railway. **R** cycles the build mode, **T** the tier |
| **Ctrl + drag** splitters or mergers | a manifold, lined up with the machines and belted up for you |
| **Alt + Q** | place machines, foundations, poles and blueprints. Drag for a row, **R** to rotate |
| **Middle click a machine** | place copies of it with the same recipe, clock speed and paint |
| **Alt + W** | run power lines from building to building, or click the ground for a pole. Right-drag a box to wire a whole group in one go |
| **Alt + F** | dismantle. Click or box-select, see the refund, press Enter |
| **Alt + R** | change the recipe on a whole group of machines at once |
| **Alt + C** | paint a whole group of buildings at once: color, pattern or finish |
| **Click a belt, then Upgrade** | upgrade an entire belt line to a new tier, optionally through splitters and mergers |
| **Alt + V** on a belt | reverse it, or its whole run. Splitters and mergers swap round to match |
| **G** | measure in metres and foundations, and tile copies that turn red wherever they'd hit something |

All of this goes through the game's own holograms, so the usual rules apply. Placement has to be valid, the build
gun's limits still hold, and you pay the real cost, from your inventory first and then the Dimensional Depot.
Refunds that don't fit in your inventory are dropped in a crate next to you.

The build gun also survives the map. Whatever was in your hand when you opened the map is still there when you
close it.

## Other mods

Buildings from other mods appear on the map automatically, including curved paths and cargo tubes at their real
width. Roads from [Road Maker](https://ficsit.app/mod/RoadMaker) have a layer of their own, so you can hide them if
you'd rather use Road Maker's own drawing.

## Multiplayer

The host or dedicated server and every player need Atlas, on the same version.

Players who join can dismantle, run power lines, change recipes, set clock speeds, pause machines and reverse
belts from the map. The host checks every request and takes any cost from that player's inventory. Placing,
belts and pipes, upgrades and paint are still single player and host only for now.

When a player hosts, everyone who joins sees the host's whole map, not just the buildings near them. The map
arrives over the first few seconds after a player opens it, then stays up to date as anyone builds. Buildings
far from you are shown but can't be clicked until you get near them. A dedicated server can't send its map yet,
so on one, players only see buildings near where they've been.

Client support is new and hasn't been tested in a real multiplayer game yet. If something goes wrong, please
let me know.

## Performance

Each building is a 16-byte record, and the GPU draws them all in a few instanced draw calls. Nothing is rendered to
a texture, so panning, zooming and filtering are basically free. In testing, a million extra buildings cost about
0.3 ms of CPU per frame. Opening the map on a big save for the first time reads the world a few milliseconds per
frame instead of stalling the game.

## Known limits

- On a dedicated server, players only see buildings near where they've been. With a player hosting, the whole map
  shows, but far buildings can't be clicked until you're near them.
- Spore flowers and gas pillars show up once you've loaded their part of the world.
- Walls and other structural pieces are left to the build gun.

## Building

1. Junction the repo into an SML 3.12 project as `Mods/GameFeatures/FactoryAtlas` and build `FactoryEditor`.
2. Generate the assets with `UnrealEditor-Cmd.exe <SML>\FactoryGame.uproject -run=pythonscript -script=<repo>\Scripts\<script> -unattended -nosplash`,
   running `create_assets.py` then `import_sounds.py` (its exit code 1 is a harmless BINKA decoder check).
3. For the realistic terrain, run `python -I Scripts/fetch_realistic_tiles.py`, then `create_realistic_assets.py` the
   same way as step 2. The imagery is Satisfactory Calculator's and is not in this repository; Atlas has permission to
   ship it inside the mod, not to redistribute it anywhere else. Without it, the Realistic setting says so and the
   map keeps the game's terrain.
4. Package with Alpakit.

## Credits

Realistic map imagery © [Satisfactory Calculator](https://satisfactory-calculator.com/), used with permission.

Inspired by [Cartograph](https://ficsit.app/mod/Cartograph) by yeshjho, but written from scratch. The map bounds are
the ones Cartograph worked out with help from [SCIM](https://satisfactory-calculator.com/).

Mod logo by [Animouse](https://linktr.ee/anivirus). Thanks a lot!
