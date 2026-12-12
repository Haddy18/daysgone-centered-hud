![Screenshot](https://raw.githubusercontent.com/Haddy18/daysgone-centered-hud/main/screenshot.gif)

# Days Gone — centered HUD for ultrawide

Native DLL mod for **Days Gone** that pulls the HUD into a centered box on
ultrawide displays (21:9, 32:9) instead of leaving it pinned to the edges of the
monitor.

It is not a Flawless Widescreen plugin: FWS has no Days Gone module, and its
format (byte signatures + ASM patches) does not apply here because the game's UI
is UMG. The mod loads into the process as a `version.dll` proxy, finds the
`UI_HudWidget_C` widget and rewrites the **horizontal anchors** of its children.
With `Menus=1` it does the same for the menu screens (pause, map, journal,
inventory, skills, options, loading…).

```
5120x1440 (32:9)           centred 16:9 box
+----------------------+   +----------+----------+
| HUD            HUD   |   |          |HUD    HUD|
+----------------------+   +----------+----------+
```

## How it works

- Replaces `version.dll` in `BendGame/Binaries/Win64` (the game imports
  `GetFileVersionInfoW`, `GetFileVersionInfoSizeW` and `VerQueryValueW`; the proxy
  forwards the whole API to the real `System32` DLL).
- Hooks `UObject::ProcessEvent` on the game thread and uses UE 4.11 reflection to
  locate `UI_HudWidget_C` and its widget slots.
- Only X anchors change: `0 → margin`, `0.5 → 0.5`, `1 → 1 - margin`. Anchors are
  normalized, so no DPI or pixel conversion is involved, and edge-anchored
  elements move inwards without being scaled.
- The executable is verified (timestamp `0x68754d46`, image size `0x093f0000`,
  Steam build 19221447); on any other build the mod disables itself.
- No file of the game, no savegame and no actor/component is ever written: only
  UMG `CanvasPanelSlot` layouts.

## Install

1. Close Days Gone.
2. Copy into `...\Days Gone\BendGame\Binaries\Win64\`:
   - `version.dll` (build it with `build.sh`, or grab it from a release)
   - `DaysGoneHud.ini` (optional; defaults are built in)
3. Start the game.

If you already use another `version.dll` mod (ASI loader, ReShade, …) do not
overwrite it: this mod needs that file name.

## Configure

`DaysGoneHud.ini`, next to `version.dll`:

| Key | Default | What it does |
|---|---|---|
| `Enabled` | `1` | `0` leaves the HUD exactly as the game draws it. Read at startup: restart to change. |
| `Menus` | `1` | `0` centers only the HUD and leaves every menu untouched. Read at startup. |
| `HudAspect` | `16:9` | Box width: `16:9` (2560 px at 5120), `21:9` (~3360 px), `32:9` (full screen), or a number (`2.3333`). Can be changed while the game runs. |
| `HudWidthFraction` | `0` | Direct width as a fraction (0.5 = middle half). `0` = use `HudAspect`. Also live. |
| `Discover` | `0` | Writes the HUD/menu widget trees, every moved slot and the scan cost to the log. Debug only. |

At 5120x1440, `HudAspect=16:9` keeps the HUD in the central 2560 px (verified:
minimap, notifications, prompts and objectives inside that box); `21:9` gives
about 3360 px and `32:9` touches nothing. `HudAspect`/`HudWidthFraction` are
re-read every two seconds, so no restart is needed, and a box as wide as the
screen makes the mod restore the game's own anchors.

What moves and what does not:

- X anchors of the `CoreElements` and `CanvasWrapper` widgets (minimap, minimap
  background, sound meter, weapon background, prompts, objectives, notifications,
  speedrun HUD, loading circle, focus bar).
- Full-screen effects are untouched (damage vignette, hit effects, reticles,
  survival wheel, binoculars) and so is `EdgeMarkers`, the off-screen objective
  markers that must stay on the real screen edges.
- The minimap radius and its internal offsets are preserved: only the normalized
  anchor changes.

Menus (with `Menus=1`):

- The loading screen: the tip goes to the left edge of the box and the spinner to
  the right edge instead of the monitor corners.
- The main menu: the list (`CONTINUE`, `LOAD GAME`…) moves to the right edge of
  the box while the background stays full screen.
- The mega-menu screens (`UI_MegaMenu_C`) and one page level inside them (map,
  journal, inventory, skills, modifiers, options): edge-anchored children of
  their screen-width canvases move to the box edges, and titles/breadcrumbs
  stretched across the screen are constrained to the box width.
- Backgrounds and the map itself stay full screen; only the UI that was pinned to
  the edges moves. Marker info panels and the map keep their position.
- The inventory tabs (`EQUIPO`, `SUMINISTROS`, `MATERIALES`, `ELABORACIÓN`)
  are composition built from boxes, not from screen-anchored canvases, so the
  page frame itself becomes the box: the tabs, the title and the grid sit
  inside it and the paper background stays full screen.
- Internal panels (a marker card, a tooltip, the controller diagram in Options)
  are not entered: their layout is local and moving their anchors would break it.

## Uninstall

Delete `version.dll`, `DaysGoneHud.ini` and `DaysGoneHud.log` from `Win64`. No
game file and no savegame is modified.

## Performance

Menu centering does not cost a frame hitch: the scan that looks for new screens
runs once a second (~10 ms, discovery only) and anchors are reapplied 20 times a
second (~0.2 ms per pass, a slot read unless the game changed it). The HUD is
checked once a second. With `Discover=1` the log adds
`menu: tick Xms screens=N targets=M` every 10 s.

## Log

`DaysGoneHud.log`, next to the DLL. It records the window size, the computed
fraction and (with `Discover=1`) the widget trees with their original anchors and
every applied change. If something does not move, that log says what slot class
it has.

## Build

With Visual Studio 2022 Build Tools (or adjust `VCVARS`):

```bash
bash build.sh
```

Produces `package/version.dll`.

## Known limits

- The very first boot spinner (before the engine has loaded the UMG layer) is
  drawn by the engine loader; the mod cannot reach it. Every loading screen after
  that is UMG and is centered.
- Not covered yet: the ammo/health/condition readout that lives in its own
  widget at the top left (`UI_Inventory_BikeInfo_C`) and the DLC challenges
  board. They are built from boxes, not from anchored canvases, so moving their
  anchors does not move them; they keep their original positions.
- Tested on Steam build 19221447 at 5120x1440. Other builds are rejected on
  purpose instead of risking a bad hook.

## Credits and license

The engine layer (`src/ue.cpp`, `src/ue.hpp`, `src/log.*`, `src/region_cache.hpp`)
comes from the MIT-licensed **Theys Gone** project by Sebastiaan Jansen
(https://github.com/DrSkunk/theys-gone), which documented the offsets of this same
build; see `LICENSE.theys-gone`. The rest of the mod is MIT, see `LICENSE`.
