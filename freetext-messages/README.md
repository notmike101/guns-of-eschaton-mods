# Free-Text Messages — UE4SS C++ mod for Guns of Eschaton

The game's ground-message creation flow only offers a list of predefined
texts. This mod adds a free-text input option to that flow: look at the
ground, press Escape, open the Multiplayer tab with its predefined texts —
and instead of picking one of the fixed lines, type your own message and
post it.

Status: work in progress — design and implementation in progress.

## Controls

- **F8** — toggle free-text composer capture.
- **F9** — run the encode/decode self-test.
- **F6** — post the composed message (both tiers). Moved off F10 to avoid
  colliding with ConsoleEnablerMod, which binds F10 to the in-game console.
- **F11** — run the MPMS console-command experiment (diagnostics + debug posts).
- **Enter** (while capturing) — post; **Backspace** — delete; **Esc** — cancel.

## Requirements

- Guns of Eschaton, Steam build 27573955 (UE5 Win64).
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

## Build

Run `src/ue4ss/build.cmd` (it calls vcvars64 itself; set `%VCVARS%` or
`%GAMEBIN%` to override the defaults). It builds against the installed
UE4SS v4.0.0 headers and installs to the game's
`ue4ss/Mods/FreeTextMessages/dlls/main.dll`.

## Install

Copy the `ue4ss/Mods/FreeTextMessages` folder into the game's
`DG/Binaries/Win64/ue4ss/Mods/` by hand, or import via Vortex with the
[Guns of Eschaton Vortex
extension](https://github.com/notmike101/vortex-mod-manager-guns-of-eschaton).
Make sure `ue4ss/Mods/mods.txt` carries `FreeTextMessages : 1`.

## Verification

After launch, check
`%LOCALAPPDATA%\DG\Saved\Logs\FreeTextMessages.log` for the most recent
"FreeTextMessages stub loaded." entry.
