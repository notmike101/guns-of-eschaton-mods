# ftm-cli — FreeTextMessages local dev/test CLI

> **WARNING — LOCAL DEV/TEST TOOL ONLY.** This is not a user-facing feature
> and is not part of the released mod's user surface. OS-synthesized input
> was not a reliable way to drive the game (synthetic mouse UI automation
> never worked reliably, cause unpinned; the mod's keybinds do respond to
> injected scan codes), so this CLI operates the game through its own
> UFUNCTIONs instead. The named pipe and `mpms_post` are
> local testing controls: an end user must not be surprised by persistent
> posts.

## Purpose

`ftm-cli` drives a running Guns of Eschaton session through the
FreeTextMessages UE4SS C++ mod: it sends one text command over a named
pipe and prints the game-thread result. Used for development and
live-testing of the free-text message path (post, continue, message
fetch, widget discovery). Not shipped as a user feature.

## Channel

- Named pipe: `\\.\pipe\DGFreeTextCLI`, line-based protocol — one command
  per line, `\n`-terminated (message-mode pipe, UTF-8).
- The mod's worker thread owns the pipe → queues commands → the existing
  game-thread pump executes them → results are written back by the worker.
- One result per command; the worker waits up to ~60 s for the pump and
  returns `ERR timeout waiting for game-thread pump` if nothing arrives.
- Session-only: pipe handle, worker thread, and queue die with the game
  process. Nothing on disk, no server change.

## Invocation

Run the PowerShell helper `tools/ftm-cli.ps1` (from the mod folder):

```powershell
.\tools\ftm-cli.ps1 ping
.\tools\ftm-cli.ps1 mpms_post "Hello, world!"
.\tools\ftm-cli.ps1 my_messages
.\tools\ftm-cli.ps1 probe Multiplayer
```

The script joins all remaining arguments with spaces into one command
line, connects to the pipe (5 s timeout), writes the line, and prints the
response. Exit codes: 0 = response received, 1 = pipe error / no response,
2 = usage. Note: the script's own usage line only lists the first five
commands; the mod's dispatch accepts all commands in the table below.

## Allowlisted commands

The pipe is a CLOSED allowlist — it does NOT do arbitrary object/function
dispatch. Unknown commands return `ERR unknown command '<name>'`.

| Command | What it does | What it returns |
| --- | --- | --- |
| `ping` | Liveness check of pipe + pump. | `pong` |
| `continue` | Engine-level Continue: `CanContinue` check, then invokes the start-menu Continue button's bound handler (`WBP_StartMenu3-0_C`); falls back to `DG_DebugRestartLevel` if the delegate is missing. | `continue: cancontinue=N button=0x.. handler_rc=true/false` (+ ensure-save/restart diagnostics on failure) |
| `mpms_post <text>` | Posts `<text>` as a ground message: refreshes dictionary pointers, re-injects the synthetic word fresh, runs the post path (Tier A `TryToPostMessage` + Tier B console). | Post summary with per-tier results |
| `my_messages` | Kicks an async backend fetch (console command `DG.Debug.MPMS.GetPlayerMessages`, captured by the pump) and calls `RefreshMessages` on any already-spawned MP widgets. | Per-class instance counts + `refreshed=N`; see limitations — the panel is normally not spawned, so `refreshed=0`. |
| `key <FKey> <press\|release> <controllerId>` | Presence-check ONLY for `DG_TestsFunctionLibrary::SimulateInputKey` — CONFIRMED a shipping stub in this build (invoking it returns rc=true but produces zero observable effect, verified via t38); the command never invokes it. | `key: SimulateInputKey present ParmsSize=0x..` or an ERR |
| `probe <substr>` | Diagnostic: lists live objects whose full name contains `<substr>` (max 12 shown) — widget discovery. | Match count + full names |
| `msgs` | Prints the decoded message list captured by the previous `my_messages` fetch (dictionary-resolved word IDs). | Capture log, or `msgs: no capture yet (run my_messages first, ...)` |
| `hud` | Reachability probe: PlayerController → `GetHUD` → raw HUD UI refs; scans for a zero-arg "open Multiplayer" UFunction and calls it if found. | HUD name, `pc=`, `GetHUD=`, ref dumps, candidate fn names + `CALLED rc=` |
| `mpfind` | Learns the Transient object-path structure from Widget objects, then resolves the CommonUI layout by path (`StaticFindObjectByPath`). | GameInstance path, layout name, chain list, RESOLVED/null |
| `mpopen` | Scans the widget hierarchy under GameInstance for MP-panel-like objects (Multiplayer/MPMS/Message/Switcher/TabList), calls zero-arg `RefreshMessages` on Multiplayer/MPMS hits. | Hit list + `RefreshMessages rc=`, or `panel not spawned` |
| `key2 <FKeyName> <pressed\|released> [controllerId]` | Invokes `SimulateInputKey` — CONFIRMED a shipping stub in this build (rc=true but zero observable effect), so this command is effectively inert / presence-shape-only. The reliable engine-level operations are `continue` / `mpms_post` / `my_messages`. | `key2 <name> <ev>: rc=true/false fnidx=N` |

## Lifecycle / game-thread constraints

- Session-only: everything (pipe handle, worker thread, command queue)
  lives inside the game process and dies with it.
- The game must be running with the FreeTextMessages mod loaded — the pipe
  exists only while the mod is active.
- All UObject/ProcessEvent work is marshaled to the game thread by the
  mod's pump; a command blocks its caller until the pump publishes the
  result.

## The no-OS-input rule

Operate the game via these engine-level calls (`continue`, `mpms_post`,
`my_messages`, ...), never via OS-synthesized input. Synthetic OS input
was not a reliable way to drive the game — mouse UI automation never
worked reliably (cause unpinned) — which is exactly why this CLI exists.
(`key2` is an engine-level `SimulateInputKey` call, not OS input.)

## Known limitations

- `SimulateInputKey` is CONFIRMED a shipping stub in this build: invoking
  it returns rc=true but produces zero observable effect (verified via
  t38). So `key` is presence-check only, `key2` (which invokes it) is
  effectively inert / presence-shape-only, and the reliable engine-level
  operations are `continue` / `mpms_post` / `my_messages`.
- The MY MESSAGES panel CANNOT be opened from the mod (UI wall: the
  widgets are not pre-spawned, and the open handler is a Blueprint/input
  binding). `my_messages` therefore returns `refreshed=0` in practice and
  the list cannot be screenshotted; `msgs` shows only what the async
  fetch captured.
- Tier-B console posting returns `rc=false` in shipping; Tier A
  (`TryToPostMessage`) is the working path.
- A posted free-text inject is session-only and the dictionary can
  re-instantiate underneath: `mpms_post` re-injects the synthetic word
  fresh on every post; never assume a word ID survives across posts or
  sessions.
