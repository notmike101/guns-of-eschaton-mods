# DGControlConsole — interface contract (dcc/1)

The interface for interacting with a running **Guns of Eschaton** session during development and automated testing, through the **DGControlConsole** UE4SS C++ mod — it runs on UE4SS rather than replacing it: read-only discovery commands plus a closed registry of promotion-gated per-function adapters. Used by agents and humans; an agent with no prior context can operate the game from this document alone.

- Mod source/build: `dg-control-console/` (its `README.md` covers build,
  install, verification). Client helper: `tools/dgctl.ps1`.
- This document REPLACES `tools/CLI.md` (the FreeTextMessages-era dev CLI).

## Design status — interaction model

The interaction tier is a **closed registry** of promotion-gated per-function adapters (`do <adapter>`), retained for automated-testing use as a safety/verifiability tradeoff — not a claim that other designs are impossible. Named adapters give deterministic operations, a direct pre-action observable for the §6 promotion gate, and exposure of only operations proven on this build. A generic `call <obj> <fn> [args]` / `activate <widget>` dispatch surface was evaluated and **not chosen**: its argument-marshaling / parameter-typing semantics are undefined, a general `activate` primitive is unproven (only `enter_world`'s delegate activation is partial evidence), and making it safe/verifiable would require allowlisting specific targets with per-target promotion gating — which converges back to a closed registry — plus marshaling machinery with no benefit for named-adapter testing. New operations land as promotion-gated adapters (§6), supported only after a live re-verification pass.

## 1. What it is + prerequisites

The mod exposes a named pipe inside the game process. The pipe worker thread
queues commands; the game-thread pump executes them (all UObject access is
game-thread only); results are written back. Session-only: nothing is written
to disk or save files.

Prerequisites — ALL must hold or the pipe will not exist:

1. **Game build 27573955** (the gated build). The mod is build-gated on the
   exe's PE `TimeDateStamp=0xc29d626e` / `SizeOfImage=0xd4e9000`; ANY other
   build leaves it inert ("Unsupported game build. Mod inactive." in the log)
   and **the pipe is never created**.
2. **DGControlConsole deployed and enabled**: `ue4ss/Mods/DGControlConsole/`
   present (with `dlls/main.dll`) and an enable line `DGControlConsole : 1`
   in `ue4ss/Mods/mods.txt` — or installed via Vortex with the Guns of
   Eschaton game extension. Enable/disable requires a **game restart** (the
   game-thread pump hook cannot be unregistered).
3. **The pipe is not held by another server** (one pipe instance, one client
   at a time — see §2).
4. **The agent runs on the same machine** as the game (machine-local pipe,
   no auth — §2).
5. For the enter-world recipe specifically: the game must be **at the main
   menu** (the adapter drives the menu's Continue button).

**Diagnosis:** pipe absent / `Connect` fails = mod not installed, not
enabled, wrong game build, the game is not running, or pipe-server creation
failed (precondition 3 — e.g. the pipe name is already held by another server
instance). That last mode is logged, not silent: the worker logs `[dcc]
CreateNamedPipe failed (err=...); retrying` and keeps retrying, so if the build
gate passes but the pipe never appears, read `DGControlConsole.log` (§9).

## 2. Protocol

- Pipe: `\\.\pipe\DGControlCLI`, **message-mode**, `PIPE_ACCESS_DUPLEX`.
- Encoding: **UTF-8**. One command per line, `\n`-terminated. One response
  per command, `\n`-terminated (may contain internal `\n`s).
- **ONE client at a time.** The mod owns a single pipe instance; a second
  concurrent client will not be served. Close your client before starting
  another.
- **NO authentication.** The trust boundary is machine-local: any process on
  the machine that can reach the pipe can drive the session. Treat it as a
  local debug surface, never as a remote API.
- Server-side: the worker waits up to ~60 s for the game-thread pump to
  produce a result, then replies `ERR TIMEOUT waiting for game-thread pump`.

Client helper — `tools/dgctl.ps1` (repo root):

```powershell
.\tools\dgctl.ps1 [-TimeoutSec N] <command> [args...]
```

Joins all arguments with spaces into one command line; connects with a 5 s
timeout; reads one response. `-TimeoutSec` default **70** (server's 60 s
game-thread wait + margin). Exit codes: `0` = response received; `1` = pipe
error / connect failure / read timeout / no response; `2` = usage. The
script prints `ERR pipe: ...` / `ERR read timeout ...` / `ERR no response`
for its own failures — those are CLIENT errors, distinct from the mod's
`ERR <CODE>` taxonomy (§5).

## 3. Readiness / versioning

Always start a session with the handshake:

1. `version` — expect first line `dcc/1`, then the mod version, the game
   gate stamps, `pump: ready|pending`, uptime, and the adapter list. If the
   stamps or protocol differ from what you expect, STOP: you are talking to
   a different build/protocol than this contract describes.
2. Check `pump:` — `pending` means the game-thread pump has not ticked yet
   (very early boot). **Wait a few seconds and retry** (`ping` is cheap).
   Object-touching commands issued while `pending` will time out.
3. `ping` — `pong pump=ready uptime=Ns` confirms liveness.
4. Act.

Wrong build → the gate fails at mod init → **the pipe NEVER exists** (§1).

## 4. Command reference

All 8 commands. Success responses are plain text, `\n`-terminated; every
failure is `ERR <CODE> <detail>` (§5). `help [cmd]` prints this surface from
inside the mod and is authoritative at runtime.

### `version`

No arguments. Handshake (§3). Output shape:

```
dcc/1
mod: DGControlConsole 1.0
gate: TimeDateStamp=0xc29d626e SizeOfImage=0xd4e9000 (Steam build 27573955)
pump: ready
uptime: 42s
adapters:
  enter_world - enabled
```

### `ping`

No arguments. `pong pump=ready|pending uptime=<seconds>s`.

### `state`

No arguments. Read-only session snapshot:

```
state: where=menu|world|unknown
  pcs=<PlayerController count>
  gi=<GameInstance object path, or <none>>
  menu=<count> (WBP_StartMenu3-0_C)
  level=<persistent level name, or unavailable>
```

`where=menu` iff a `WBP_StartMenu3-0_C` instance exists; otherwise
`where=world` iff `pcs>0`; else `unknown`. The menu widget takes precedence:
the menu level spawns its own PlayerController, so pcs>0 alone is not a
world indicator. (Fixed 2026-12-24 after live observation — `state` never
reads `where=world` at the menu.) `level` comes from a pure query
(`GameplayStatics::GetCurrentLevelName`) and may be `unavailable` if that
resolution fails — never treat `unavailable` as an error state.

Output shape note: the header shows the FILTER (`*` when empty), e.g.
`find '*': 1 match` — for `find` the class is the argument, not the header
text.

### `find <class> [--limit N<=50]`

Lists live objects of the given class. **FindAllOf matches class SHORT names
only** — a documented wall: objects whose name does not match the class name
are invisible here. Default 12 shown, max 50.

```
find '*': 3 matches
  <full name>
  ...
```

Truncation note appended when applicable: ` (showing 12; --limit N max 50)`.
Errors: `ERR USAGE find <ClassName> [--limit N]`.

### `widgets [substr]`

`find` preset over `Widget` objects with an optional **name-substring**
filter (the substring search `find` cannot do). Same output shape, label
`widgets`; empty filter lists all Widget objects (capped).

### `inspect <ref>`

Resolves `<ref>` by full object path (`StaticFindObjectByPath` — reaches
class default objects) → short name (`FindFirstOf`) → `FindAllOf` first
match. Prints the resolved full name (class + path) and **curated function
PRESENCE probes only** for the matched class — `GetFunctionByName` /
`GetFunctionByNameInChain` checks. **Nothing is invoked.**

```
inspect <ref>:
  resolved=path|name|findall
  full=<class + path (truncated at 200 chars)>
  probe <functionName>=present|missing
  ...
  (presence probes only; nothing invoked)
```

Zero probes may print (no curated rule matches the class). Errors:
`ERR USAGE inspect <ref>`, `ERR NOT_FOUND inspect: '<ref>' matched no live
object`.

### `help [cmd]`

No argument: the full command list, adapter list, error taxonomy, and walls.
With an argument: that command's detail. Unknown argument:
`ERR UNKNOWN_COMMAND '<arg>' (...)`.

### `do <adapter>`

Runs an adapter from the **closed registry** (§6). `do` or `do list` lists
the registry with each adapter's status:

```
adapters:
  enter_world: enabled
    <description>
```

Adapters take no free-form arguments (`ERR USAGE do <name> takes no
arguments`). Unknown name: `ERR NO_ADAPTER '<name>' (registered: ...)`.
Built-but-unverified adapters are refused: `ERR NO_ADAPTER` with the pending
message (§6).

## 5. Error taxonomy

Every mod failure is exactly `ERR <CODE> <detail>`, `\n`-terminated:

| CODE | Meaning |
|---|---|
| `USAGE` | Malformed/missing arguments. |
| `NOT_FOUND` | A `<ref>` matched no live object. |
| `RESOLVE` | A required engine object/function could not be resolved (session not in the expected state, e.g. no menu widget at the main menu). |
| `PARMS` | Parameter marshaling problem (reserved; no v1 command emits it). |
| `EXCEPTION` | An SEH-guarded engine call faulted (detail in the log). |
| `TIMEOUT` | The game-thread pump did not produce a result in ~60 s (game busy/broken, or `pump=pending`). |
| `INTERNAL` | Unexpected C++ exception in a command handler (game unaffected; see log). |
| `UNKNOWN_COMMAND` | Command name not in the allowlist; the message lists supported names. |
| `NO_ADAPTER` | `do` name unknown, or a built adapter is not yet enabled (§6). |

Success = any other text, `\n`-terminated. Client-side failures (`ERR pipe:`,
`ERR read timeout`, `ERR no response` from `dgctl.ps1`) are NOT part of this
taxonomy — they mean the pipe/client itself failed.

## 6. Adapters (closed registry, promotion-gated)

`do` dispatches ONLY through a compile-time table in the mod. An adapter is
**enabled** only after passing the observable promotion gate; until then it
is **built but dormant** and `do` refuses it.

### `enter_world` — main menu → world — ENABLED (live-verified 2026-12-24)

**Status: ENABLED.** The promotion gate PASSED on 2026-12-24 in a live
session: `do enter_world` returned
`enter_world: cancontinue=1 button=<ptr> handler_rc=true`, and `state`
transitioned from `where=world pcs=1 menu=2 level=0_MainMenu_WP` to
`where=world pcs=1 menu=0 level=0_PortGalveston_Persist` after the world
finished loading (~25 s).

What it does (all call patterns proven in FreeTextMessages' live-verified
`continue` implementation):

1. `DG_SaveGameSubsystem::CanContinue` (pure query, reported).
2. Primary: invoke the Continue button's bound delegate-signature UFunction
   on the `WBP_StartMenu3-0_C` menu widget, with the button pointer read
   from **menu+0x510** as param 0.
3. On failure: `EnsureContinueSaveLoaded`, then one handler retry.
4. If the delegate UFunction is missing: fallback
   `DG_TestsFunctionLibrary::DG_DebugRestartLevel(GameInstance,
   bEmulateContinue=1)` (a debug function — its shipping behavior is part of
   the gate).

**Promotion gate (PASSED 2026-12-24):** after `do enter_world`, `state` must
report `where=world` AND `pcs>0`. `handler_rc=true` alone is NOT promotion.
During the original run the menu level's own PlayerController made
`where=world`/`pcs>0` hold BEFORE the action too (a tautological gate);
`state` has since been fixed to test the menu widget first, so it reads
`where=menu` at the menu and the gate condition is now false before the
action. The promotion evidence stands on the observed transition: level
`0_MainMenu_WP` → `0_PortGalveston_Persist` and `menu` 2 → 0, with
`where=world`/`pcs>0` after the async world load. Lesson: future adapters
must pick observables that cannot hold before the action.

**Transparency:** the menu+0x510 offset is a raw widget offset — the Continue
button pointer — because the button is **not reflection-discoverable** (bound
handlers are Blueprint/input-action wiring; the UI wall). The offset is proven
via FreeTextMessages' continue and carried over deliberately; every call and
the offset value are logged. This is a per-function adapter, not a generic
dispatch and not an opaque hardcoded `continue`.

## 7. Recipes

Documented sequences — not hardcoded command lists. Adapt to what `state`
and the error taxonomy actually report.

### Enter world (enabled)

1. `version` — confirm `dcc/1`, gate stamps, `pump: ready`.
2. `ping` — confirm liveness.
3. `state` — expect `where=menu`, `menu>=1`, `level=0_MainMenu_WP` (game at
   the main menu).
4. `do enter_world` — expect `enter_world: cancontinue=1 ... handler_rc=true`.
   `ERR RESOLVE` here usually means the game is not at the menu.
5. `state` — wait for the async world load (~25 s), then expect
   `where=world`, `pcs>0`, `menu=0`, and a level other than
   `0_MainMenu_WP`. If not, the attempt failed; check the log (§9) — do not
   retry blindly.

### Discover (read-only, always safe)

1. `state` — orient (where/pcs/menu/level).
2. `find <class>` — enumerate live objects of a class (class SHORT names
   only — §4 wall).
3. `widgets <substr>` — name-substring search over Widget objects.
4. `inspect <ref>` — resolve a specific object by full path/name and check
   curated function presence. Presence only; nothing is invoked.

These commands never mutate game state; use them to map the session before
any `do`.

## 8. Walls / limitations

- **No key injection.** `DG_TestsFunctionLibrary::SimulateInputKey` is a
  shipping stub in this build (invoking it has zero observable effect), and
  the game ignores OS-synthesized input. There is no synthetic-input path.
- **FindAllOf sees class short names only.** Neutral/child/blueprint widgets
  whose names do not match are invisible to `find`; use `widgets <substr>`
  or `inspect <path>` for those.
- **No HUD traversal.** `PlayerController::GetHUD` is not reflected in this
  build; HUD-side discovery is out of reach.
- **No menu-open / MP-panel command.** The multiplayer panel is not
  pre-spawned, and its open handler is Blueprint/input-action wiring — not
  discoverable or invocable through the v1 surface.
- **One pipe client at a time; no auth** (machine-local trust boundary).
- **Hardcoded game names/offsets break on content updates.** The build gate
  catches exe changes only — a same-build content update that moves widget
  offsets or renames classes will not be caught by the gate; adapters would
  start failing with `ERR RESOLVE`/`EXCEPTION`.
- **Game-thread serialization.** Commands execute one at a time on the game
  thread; a slow command blocks the queue (hence the ~60 s server wait and
  the 70 s client default).

## 9. Logging

`%LOCALAPPDATA%\DG\Saved\Logs\DGControlConsole.log` (append-only, timestamped):

- `[gate]` lines — build-gate decisions (exe name, PE stamps, active/inert).
- `[dcc]` lines — per-command: `cmd: <line>` on receipt, `dispatch '<name>'`
  at the pump.
- `[pe]` lines — every SEH-guarded `ProcessEvent` (object, function,
  ParmsSize/RetOff, OK/EXC with code). First place to look after any
  `EXCEPTION`/`RESOLVE`/`TIMEOUT`.
