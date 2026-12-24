# DGControlConsole

A development-and-testing interface for **Guns of Eschaton**, as a UE4SS C++
mod — it runs on UE4SS rather than replacing it. It exposes a named pipe
(`\\.\pipe\DGControlCLI`) that agents and humans use to interact with a running
game session during development and automated testing, through the engine's
own reflection: discovery commands (read-only) plus a closed registry of
promotion-gated per-function adapters. Protocol contract:
`tools/DGControlConsole.md` (v2, repo root).

## Behavior

- **Build-gated.** The mod is inert (`Unsupported game build. Mod inactive.`
  in the log, no pipe) on any executable other than the exact verified build:
  `GunsOfEschaton-Win64-Shipping.exe` with PE `TimeDateStamp=0xc29d626e` and
  `SizeOfImage=0xd4e9000` (Steam build 27573955).
- **Game-thread safe.** All UObject access happens on the game thread via a
  `ProcessEvent` post-callback pump; the pipe worker thread only touches a
  queue. Every engine call goes through an SEH-isolated helper; failures
  report `ERR <CODE>` lines instead of propagating into game code.
- **Session-only.** Nothing is written to disk or save files. The only
  persistent artifact is the log:
  `%LOCALAPPDATA%\DG\Saved\Logs\DGControlConsole.log`.
- **v1 surface = discovery + closed adapters.** There is NO arbitrary
  UFunction dispatch, NO generic parameter marshaling, NO console-command
  passthrough and NO key injection (`DG_TestsFunctionLibrary::SimulateInputKey`
  is a shipping stub). Rationale: `GetParmsSize()` validates argument SIZE but
  not offsets/alignment/ownership/return layout; a generic marshal-anything
  path is a crash risk an "experimental" label would not contain. These are
  deferred to v2 pending per-function promotion.

## Commands (pipe protocol)

Line protocol over `\\.\pipe\DGControlCLI`: UTF-8, one command per line,
`\n`-terminated; one response per command. One client at a time; no auth
(machine-local pipe).

| Command | Purpose |
|---|---|
| `version` | Handshake: protocol (`dcc/1`), mod, game gate, pump readiness, uptime, adapter list. Call first. |
| `ping` | Liveness/readiness (`pong pump=ready\|pending uptime=Ns`). |
| `state` | `where=menu\|world\|unknown`, PlayerController count, GameInstance, menu widget count, persistent level name. |
| `find <class> [--limit N<=50]` | Live objects of a class. FindAllOf matches class SHORT names only (documented wall). |
| `widgets [substr]` | Preset over Widget objects with an optional name-substring filter. |
| `inspect <ref>` | Resolve an object by full path / short name / FindAllOf; prints class + path and curated function PRESENCE probes. Presence only — nothing invoked. |
| `help [cmd]` | Command list or one command's detail. |
| `do <adapter>` | Run an ENABLED adapter from the closed registry; `do list` lists them. Built-but-unverified adapters are refused with `ERR NO_ADAPTER`. |

Every failure is `ERR <CODE> <detail>` with `CODE` in:
`USAGE NOT_FOUND RESOLVE PARMS EXCEPTION TIMEOUT INTERNAL UNKNOWN_COMMAND NO_ADAPTER`.

## Adapters (closed registry)

`do` dispatches ONLY through a compile-time table (`k_adapters` in
`DGControlConsole.cpp`). An entry is ENABLED only after it passes the
observable-success promotion gate below; until then `do` refuses it with
`ERR NO_ADAPTER` ("built, pending live verification; not enabled"). Adding
an entry is a code change, reviewed.

### `enter_world` — main menu → world — ENABLED (live-verified 2026-12-24)

Status: ENABLED and live-verified. The §"Promotion gate" below passed on
2026-12-24 in a live session: `do enter_world` returned
`cancontinue=1 handler_rc=true`, and `state` transitioned from
`menu=2 level=0_MainMenu_WP` to `where=world pcs=1 menu=0
level=0_PortGalveston_Persist` (post world-load).

- Primary path: invoke the Continue button's bound delegate-signature
  UFunction on the `WBP_StartMenu3-0_C` menu widget, with the button pointer
  read from **menu+0x510** as param 0.
- Fallback chain: on failure, `DG_SaveGameSubsystem::EnsureContinueSaveLoaded`
  then one handler retry; if the delegate UFunction is missing entirely,
  `DG_TestsFunctionLibrary::DG_DebugRestartLevel(GameInstance,
  bEmulateContinue=1)`.
- **Transparency:** the menu+0x510 offset is a PROVEN RAW OFFSET carried over
  from FreeTextMessages' live-verified `continue` implementation. The Continue
  button is not discoverable through reflection (bound handlers are
  Blueprint/input-action wiring — the UI wall), so the offset is hardcoded
  deliberately. Every call and the offset value are logged; this is a
  per-function adapter, not a generic dispatch and not an opaque hardcoded
  `continue`.

### Promotion gate

An adapter is ENABLED (`verified=true` in the registry) only when an
INDEPENDENT observable changes in a live session: after `do enter_world`,
`state` must report `where=world` with `pcs>0`. `handler_rc=true` alone is
not promotion. The `DG_DebugRestartLevel` fallback is a debug function; its
behavior in shipping must pass the same gate before the adapter is promoted.

The 2026-12-24 gate run exposed a broken primary signal: the menu level
spawns its own PlayerController, so the old `where` heuristic (pcs>0 ⇒ world)
read `where=world` AT the menu — the gate condition held before the action
(tautological). Root-caused and fixed the same day: `state` now tests the
menu widget FIRST (`where=menu` at the menu; `world` only when no menu widget
and pcs>0), so the gate condition is false before `do enter_world`. The
promotion evidence stands on the observed transition: level
`0_MainMenu_WP` → `0_PortGalveston_Persist`, `menu` 2 → 0, and
`where=world`/`pcs>0` after the world finished loading. Lesson: future
adapters must pick observables that cannot hold before the action.

## Requirements

- Game: Guns of Eschaton, Steam build 27573955 (the exact gated build; any
  other build leaves the mod inert).
- UE4SS v4.0.0 installed in the game (`DG/Binaries/Win64/ue4ss/UE4SS.dll`).
- Build: Visual Studio 2022 Build Tools (`vcvars64.bat`), Windows `curl.exe`
  and `tar.exe` (ship with Windows 10 1803+).

## Build

```bat
fetch-deps.cmd          rem once per machine: RE-UE4SS v4.0.0 + fmt 11.2.0 into .deps\
src\ue4ss\build.cmd     rem vcvars64 -> dumpbin UE4SS.dll exports -> ue4ss.def -> UE4SS.lib -> cl /LD -> copy
```

- `fetch-deps.cmd` is idempotent (existing folders skipped; downloads cached
  under `.deps\_cache`). The first-party build stub `.deps\stubs\GUI\GUITab.hpp`
  is force-tracked in the repo (unfetchable upstream).
- `build.cmd` honors environment overrides: `VCVARS` (default: VS 2022
  BuildTools path) and `GAMEBIN` (default: the Steam game's `Binaries\Win64`).
  Point `GAMEBIN` at any directory containing `ue4ss\UE4SS.dll` to build
  against a copy without the game installed.
- Build outputs (`exports.txt`, `names.txt`, `ue4ss.def`, the `.dll`) are
  gitignored.

## Install

Deployed layout (what the build script produces):

```
DG/Binaries/Win64/ue4ss/Mods/DGControlConsole/dlls/main.dll
```

Preferred: package as a Vortex-importable archive via the Guns of Eschaton
Vortex extension (see repo `AGENTS.md`). Fallback: copy the `DGControlConsole`
folder under `ue4ss/Mods/` and ensure an enable line for it exists in
`ue4ss/Mods/mods.txt`. UE4SS identifies C++ mods by folder name — the folder
name is the only collision surface.

Enable/disable requires a **game restart**: the game-thread pump callback is
registered in UE4SS's global hook list and cannot be unregistered, so unloading
while the game runs would leave a dangling callback.

## Verification

| Item | Status |
|---|---|
| Compile check (`build.cmd` against the gated build's UE4SS.dll) | PASS 2026-12-24 |
| Live smoke: `version` / `ping` / `state` / `find` / `widgets` / `inspect` / `help` | PASS 2026-12-24 |
| `enter_world` promotion gate (`state` reports `where=world`, `pcs>0`; level `0_MainMenu_WP` → `0_PortGalveston_Persist`, `menu` 2 → 0) | PASS 2026-12-24 |

1. Start the gated game build with UE4SS loaded. The log
   (`%LOCALAPPDATA%\DG\Saved\Logs\DGControlConsole.log`) must show
   `[gate] Build OK. Mod active.` — anything else means the build gate
   rejected the exe (wrong build) and the pipe will not exist.
2. Connect to `\\.\pipe\DGControlCLI` and send `version` — expect `dcc/1`
   with `pump: ready` (wait a few seconds after boot; `pending` means the
   game-thread pump has not ticked yet).
3. `state` — at the main menu expect `where=menu`, `menu>=1`,
   `level=0_MainMenu_WP`.
4. `help` — the full command list and error taxonomy.
5. Promotion gate (run 2026-12-24, PASSED): `do enter_world` followed by
   `state` reporting `where=world`, `pcs>0`, `menu=0`, level
   `0_PortGalveston_Persist` (after the world finished loading).

## Walls and limitations

- No key injection: `SimulateInputKey` is a shipping stub; the game ignores
  OS-synthesized input.
- `find` sees objects only by class short name (UE4SS FindAllOf semantics);
  use `widgets <substr>` or `inspect <path>` for the rest.
- One pipe client at a time; no authentication (machine-local).
- v1 has no arbitrary dispatch, no generic marshaler, no console passthrough
  (v2, pending per-function promotion).
