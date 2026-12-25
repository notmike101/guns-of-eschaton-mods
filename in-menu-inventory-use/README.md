# In-Menu Inventory Use — UE4SS C++ mod for Guns of Eschaton

> **Deprecated as of hotfix 1.1.1.0 (2026-12-24).** Guns of Eschaton now uses
> inventory items natively: the hotfix lets you "equip items directly from the
> inventory" and "quickly use Buffs and Recollections from the inventory and
> the Belt: press U on keyboard or L3 on gamepad"
> (https://store.steampowered.com/news/app/3734220/view/476982216526661780).
> This mod verifies Steam build 27573955 at attach time and stays inactive on
> any other build. The folder is kept for reference only: never build, install,
> or redeploy it.

Open the inventory and double-click an item icon with the left mouse button:
the menu closes so the character performs the normal use action. Targeted items
may still need aiming or confirmation; host-only items stay host-only. Single
clicks, other tabs and permanent tools keep their normal behavior.

Version 2.0 replaces the 1.2 `version.dll` proxy. The payload is now a UE4SS
C++ mod: UE4SS loads it from its own `Mods/` tree, so the mod no longer
occupies a global loader filename and cannot collide with other mods that
ship a `version.dll`. It does share UE4SS's `Mods/` tree with every other
UE4SS mod; the only remaining collision surface is a duplicate folder name
under `ue4ss/Mods/`. The use logic (belt borrow/return, ability gating,
build lock) is unchanged from 1.2.

## Requirements

- Guns of Eschaton, Steam build 27573955 (UE5 Win64). The mod verifies the
  build at attach time and stays inactive on any other build.
- UE4SS v4.0.0 or newer installed for the game (the `ue4ss/` tree beside
  `GunsOfEschaton-Win64-Shipping.exe`).
- To build from source: Visual Studio 2022 BuildTools (x64), then run
  `fetch-deps.cmd` (mod folder root) once to populate `.deps/` with the
  pinned third-party archives (RE-UE4SS v4.0.0, imgui 1.92.1, fmt 11.2.0);
  those are not tracked in the source repository. Two pieces ARE tracked:
  the layout-neutral `GUI/Tab` stub (`.deps/stubs/`) and the vendored
  ImGuiColorTextEdit header that the SDK includes (MIT; `.deps/` folder
  of the same name — upstream has no tag, and no upstream commit matches
  the copy this mod was verified against). `build.cmd` reads the game
  install path from `%GAMEBIN%` (default: this machine's path,
  overridable via the environment) and regenerates the import lib and
  export dumps from the installed game's `UE4SS.dll` on every build.

## Install

Prebuilt: import `in-menu-inventory-use-2.0.zip` in Vortex (needs the
[Guns of Eschaton Vortex
extension](https://github.com/notmike101/vortex-mod-manager-guns-of-eschaton);
its UE4SS mod type deploys the archive
under `DG/Binaries/Win64`), or copy the `ue4ss/Mods/InMenuInventoryUse`
folder into the game's `DG/Binaries/Win64/ue4ss/Mods/` by hand. Make sure
`ue4ss/Mods/mods.txt` carries `InMenuInventoryUse : 1`.

From source: run `src/ue4ss/build.cmd` from a VS x64 prompt; it builds and
installs to the game's `ue4ss/Mods/InMenuInventoryUse/dlls/main.dll`.

Removing the mod (delete the folder and its `mods.txt` line, or uninstall the
Vortex mod) removes nothing but the mod; normal item costs and effects are
saved by the game and are not reversed by removal.

## Use and verification

Pick a consumable to spend (e.g. Buffalo Grip Pills): note the count,
double-click once, let the animation finish, then check the buff, the count and
the belt layout. Wait for the animation before changing belts, disconnecting or
quitting. Smelling Salts can leave a collected Memory behind.

After launch, check
`%LOCALAPPDATA%\DG\Saved\Logs\InMenuInventoryUse.log` for the most recent
"2.0 loaded" entry; use entries record each attempt and the stack line reports
the count after the local action.

## Compatibility with other mods

- The payload is one folder under UE4SS's own `Mods/` tree. It ships no
  `version.dll`, no `dwmapi.dll`, no pak and no loader file, so it shares no
  file path with pak mods, UE4SS loader files or legacy proxy mods.
- It does share UE4SS's `Mods/` directory with every other UE4SS mod, and
  UE4SS identifies C++ mods by folder name: the one collision surface is
  another mod occupying the same `ue4ss/Mods/InMenuInventoryUse` folder.
  The shipped zip contains only this mod's own folder (not the shared
  `mods.txt`), so installing it overwrites nothing belonging to other mods.
- The retired 1.2 proxy under `legacy/` ships `version.dll` beside the exe.
  Do not install it next to any other mod that ships the same filename; it is
  kept for reference only.

## Contents

- `in-menu-inventory-use-2.0.zip` — Vortex import archive
  (`ue4ss/Mods/InMenuInventoryUse/dlls/main.dll`).
- `src/ue4ss/` — mod source and `build.cmd`.
- `fetch-deps.cmd` — downloads the pinned `.deps/` archives (see
  Requirements); existing folders are skipped, so it is safe to re-run.
- `.deps/` — pinned build dependencies and stubs.
- `legacy/` — retired 1.2 proxy: `version.dll`, its Vortex zip, the original
  C++ source, build script, offline test and export definition.
- `ORIGINAL-README.txt` — the original package's README (behavior notes,
  troubleshooting, build verification details).