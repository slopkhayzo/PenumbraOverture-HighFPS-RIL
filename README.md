# PenumbraOverture.FPSFix

> [!WARNING]
> This patch has been pretty much entirely been generated using AI; 
> I won't and will never claim to have enough knowledge or expertise to do this 
> kind of reverse-engineering by myself; I've tested 3 levels (past the workshop) at 360hz + 
> briefly tested at 120, 144 and 240 and so far spotted 
> no major issues (on my machine ofc, if you have issues feel free to open an Issue).
> If you're interested and want more (human generated) info, I have a blog post [here](https://slop-blog.enkhayzomachines.net/posts/penumbra-overture-high-fps-ril) :)

A high-frame-rate fix for the Windows version of *Penumbra: Overture*. It
lets the game render above 60 FPS while physics, scripts, AI, saves, and other
gameplay systems stay on the engine's original 60 Hz update loop.

The game already has a switch that removes its 60 FPS limit, but everything
then still moves in 60 Hz steps. The plugin turns that limit off and smooths
what is drawn between game updates.

## Features

- Smooth camera movement and raw mouse look
- Presentation-rate cursors in the main menu, inventory, notebook, keypad, and
  death screen, and for the in-world hand/item cursor
- Interpolated first-person flashlight, glowstick, and held tools and weapons
- Smooth physics props, doors, drawers, and levers
- Smooth enemies (movement and animation) and ragdolls
- Interpolated particles
- Frame-rate-correct image-trail and motion-blur effects
- Optional equal horizontal and vertical mouse sensitivity
- Automatic compatibility checks that fail safely before modifying the game
- A separate switch for every feature and a lightweight log

The simulation rate is never increased, so high frame rates do not speed up
the game.

## Tested

The fix was tested on the GOG build from a new game through the mines to the
Workshop, Office, Storage, and Refinery, including the dog and its ragdoll,
mostly at 350 FPS with a shorter run at 90 FPS. The Steam version was also
checked with a short session from the Shafts to the Office. The spider, the worm, and later
levels are untested. Anything the plugin does not recognise keeps its original
60 Hz motion.

## Requirements

- A 32-bit Windows copy of *Penumbra: Overture*
- A compatible x86 ASI loader (one of the release archives includes it)

The validated release target is the GOG Windows build:

| | Value |
| --- | --- |
| GOG build ID | `51164687961892695` |
| `Penumbra.exe` SHA-256 | `AB93DF7DA5D7CB259E23656BC05B69C1224728FB42CD5810011C4B9FCCCFABB9` |

The Steam version (`Penumbra.exe` SHA-256
`95ACB863441A17E701AF2CD1B1EF301C55C1AC620269A167275580EB6954A448`) is the
same build wrapped in Steam's DRM; once running, its game code is identical to
the GOG build's, and the plugin loads and hooks it the same way. Install into
`steamapps\common\Penumbra Overture\redist`.

Other storefronts and revisions may work but are untested. On startup the
plugin verifies every required engine signature and import instead of relying
on the executable's hash, timestamp, size, or install path. If the mapping is
incompatible or ambiguous, it installs no hooks, the game runs unmodified, and
the reason is recorded in the log. The signatures are exact, so a differently
compiled executable, including *Black Plague* and *Requiem*, is expected to be
rejected.

## Installation

Everything goes in the game's `redist` folder, beside `Penumbra.exe`, not in
the parent game folder.

### Bundle with Ultimate ASI Loader

1. Open the archive ending in `with-Ultimate-ASI-Loader.zip`.
2. Copy its contents into `redist`.
3. Start the game normally.

Do not overwrite an existing `winmm.dll`. If one is already present, another
mod may own it; use the plugin-only package with that mod's x86 ASI loader
instead.

### Plugin-only package

1. Install a compatible x86 ASI loader for the game.
2. Copy `PenumbraOverture.FPSFix.asi` and `PenumbraOverture.FPSFix.ini`
   together into `redist`, or into another directory scanned by that loader.
3. Start the game normally.

The plugin always looks for its INI beside the ASI.

## Usage

The plugin does not limit the frame rate. Enable the game's VSync or use an
external frame-rate cap; otherwise the game renders as fast as the machine
allows.

The supplied INI enables every validated fix, and each one has its own switch.
`MouseAxisCorrection` is the one setting that changes how the game feels: the
original game turns faster horizontally than vertically on widescreen
displays, and this makes the two equal. Set it to `false` for the original
behaviour.

The log is written beside the plugin as `PenumbraOverture.FPSFix.log`. Setting
`Enabled = true` under `[Telemetry]` adds periodic counters and timings, which
is useful when reporting a problem.

## Uninstallation

Remove `PenumbraOverture.FPSFix.asi` and `PenumbraOverture.FPSFix.ini`. If the
bundle added `winmm.dll`, remove it only when no other installed ASI plugin
depends on that loader.

## Build

Configure from an x86 Visual Studio developer environment:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

The plugin and default INI are written to `build/bin`. To create the
plugin-only release archive:

```powershell
cmake --build build --target package_plugin_only
```

The `package_ultimate_asi_loader` target builds the bundle when the pinned
loader binary is present locally; it is not part of this repository. Packages
are written under `dist`.

## How it works

The engine runs gameplay on a fixed 60 Hz clock. The plugin lets the renderer
draw between those updates, records the state the game produced at each one,
and temporarily shows supported objects part-way between the last two states
while a frame is drawn. The game's own values are put back as soon as the frame
is done, so nothing the simulation reads is ever changed.

Mouse look is the one exception to "between the last two states": new mouse
movement is shown on the camera immediately and handed to the next game update
exactly once, so looking around does not lag behind by an update.

## Third-party software

The plugin statically links [MinHook](third_party/minhook/LICENSE.txt), which
is distributed under the 2-clause BSD license.
