# Free-Text Messages — UE4SS C++ mod for Guns of Eschaton

Guns of Eschaton's ground messages (the MPMS — Multiplayer Message System)
only offer predefined phrase-builder templates: pick a template, pick words
from the dictionary, post. This mod lets you post **arbitrary verbatim text**
("Hello, world!") as a ground message and have the game render it exactly as
typed, in the world, in the MY MESSAGES list, and in the interact popup —
with no display hooks and no game-file changes.

## How it works (high level)

A message is not a string; it is a small integer program over the game's
`UDG_MPMS_Dictionary` (templates + words + conjunctions). The mod therefore
extends the dictionary itself at runtime, so the game's own encoder, decoder,
store, replication and UI carry the text natively:

1. The typed text becomes an engine `FText` (via the game's own
   `Conv_StringToText`).
2. A synthetic word entry is **injected** into the dictionary's `Words` array
   (session-only, in memory; nothing is written to disk). The entry's `ID`
   is set to its append index, because the decoder resolves WordIDs as
   *position indices* into `Words[]` (stride 0x20), not as ID-field values.
3. The word is encoded through the game's own carrier template — the
   id=9 `"{0}"` (Empty) template, `SlotCount` 1 — via
   `UDG_StaticFunc_MPMS::EncodeMessage`.
4. The carrier ints are posted through
   `UDG_MPMessageSubsystem::TryToPostMessage` (Tier A; the game's own console
   command `DG.Debug.MPMS.PostMessage` is attempted first as Tier B).
5. The game's own `DecodeMessage` resolves the synthetic word and renders the
   text **verbatim** everywhere the game renders messages.

Because the text rides the real encode/decode path, the interact popup,
MY MESSAGES / LIKED MESSAGES lists, rating, delete and in-session
replication all keep working unmodified.

## Requirements

- Guns of Eschaton, Steam build 27573955 — the 2026-12-24 exe. The mod is
  build-gated: it checks the PE `TimeDateStamp` (0xc29d626e) and
  `SizeOfImage` (0xd4e9000) at attach and stays inactive ("Unsupported game
  build") on any other exe. The gate constants are already updated for this
  build.
- UE4SS v4.0.0 or newer installed for the game (the `ue4ss/` tree beside
  `GunsOfEschaton-Win64-Shipping.exe`; the dwmapi.dll proxy deployment).
- To build from source: Visual Studio 2022 BuildTools (x64), then run
  `fetch-deps.cmd` (mod folder root) once to populate `.deps/` with the
  pinned third-party archives (RE-UE4SS v4.0.0, imgui 1.92.1, fmt 11.2.0);
  those are not tracked in the source repository. `build.cmd` reads the game
  install path from `%GAMEBIN%` (overridable via the environment) and
  regenerates the import lib and export dumps from the installed game's
  `UE4SS.dll` on every build.

## Build

Run `src/ue4ss/build.cmd`. From an MSYS2/Git-Bash shell it must be invoked as:

```sh
MSYS2_ARG_CONV_EXCL='*' cmd.exe /c build.cmd
```

(a bare `cmd //c build.cmd` silently no-ops). It builds against the installed
UE4SS v4.0.0 headers and outputs `src/ue4ss/FreeTextMessages.dll` →
`main.dll`. **The game must be closed for the install step**: build.cmd copies
the dll into the game's mod folder, and a running game holds `main.dll`
locked ("the process cannot access the file").

## Install

- **Vortex:** import the release zip (rooted at `ue4ss/`, containing
  `ue4ss/Mods/FreeTextMessages/dlls/main.dll`) via the
  [Guns of Eschaton Vortex extension](https://github.com/notmike101/vortex-mod-manager-guns-of-eschaton);
  its UE4SS mod type deploys the archive under `DG/Binaries/Win64`.
- **Manual:** copy `main.dll` to
  `<game>/DG/Binaries/Win64/ue4ss/Mods/FreeTextMessages/dlls/main.dll` and
  make sure `ue4ss/Mods/mods.txt` carries the line `FreeTextMessages : 1`.

## Use and keybinds

All keybinds are read from the mod's own key handler (US keyboard layout).
There is no ImGui overlay: the composer is a hidden text buffer filled by
keybinds, and every action logs to
`%LOCALAPPDATA%\DG\Saved\Logs\FreeTextMessages.log`.

| Key | Action |
| --- | --- |
| **F8** | Toggle composer capture ON/OFF. While capturing, A–Z, 0–9, Space and US punctuation (shifted variants included) append to the buffer. |
| **Enter** (capturing) | Post the buffer: Tier B (game console command) first, falling back to Tier A (`TryToPostMessage`). |
| **Backspace** (capturing) | Delete the last character. |
| **Esc** (capturing) | Cancel: capture OFF, buffer cleared. |
| **F6** | Post the buffer through *both* tiers (console command + `TryToPostMessage`). |
| **F9** | Run the encode/decode self-test (inject → encode → decode round-trip). |
| **F11** | Enable MPMS (`DG.Setting.MPMS.Enabled 1`) and run the console diagnostics / negative-control posts. The setting does not persist: re-send after every game restart. |
| **F12** | Diagnostic control: post the first *real* dictionary word through the Tier A path (separates "post pipeline broken" from "injection broken"). |

Shifted characters need a note: UE4SS keydown events do not fire for shifted
keys, so the mod edge-detects A–Z/0–9 with `GetAsyncKeyState` on the game
thread while Shift is held — capitals and shifted symbols work, but only
while capture is ON.

Typical flow: load a save, be in-world, press **F11** (enable MPMS), press
**F8**, type your message, press **Enter**, walk to your position. The
message renders verbatim in the world and in pause → Multiplayer → MY
MESSAGES.

## Verification

- **F9 self-test:** injects a synthetic word, encodes it through the carrier
  template and decodes it back, logging every step. A passing run proves the
  full engine-level path (decode + verbatim render) works.
- **Acceptance evidence (2026-12-24):** a posted free text ("Hello, world!")
  rendered **verbatim** in MY MESSAGES, user-confirmed in-game (screenshot on
  file). The post-path log lines (`[post] === post start/end ===`, tier
  results) and the verbatim Parms dumps recorded the same run.

## Limitations

- **Session-only injection.** The synthetic word lives only in the in-memory
  dictionary and the dictionary can re-instantiate (level travel, reload);
  the mod re-injects the word fresh on every post. Never assume a word ID
  survives across posts or sessions, and nothing is written to disk.
- **The server stores the wire, not the text.** What persists/replicates is
  the encoded int array (word *index*). The text only renders while the
  inject is present client-side; on a different client or after the
  dictionary re-instantiates, the entry decodes as an invalid/unknown word.
- **The MY MESSAGES panel cannot be opened programmatically** (UI wall: the
  widgets are not pre-spawned and the open handler is a Blueprint/input
  binding). Visual verification is via a human opening pause → Multiplayer →
  MY MESSAGES, or via the F9 self-test.
- **Tier-B console posting returns rc=false in shipping.** Tier A
  (`TryToPostMessage`) is the working path; the post routine tries B first
  and falls back to A automatically.
- The named-pipe **server** is compiled into the binary (the ftm-cli client
  + doc now live in the repo-root `tools/` folder — see **Developer
  tooling** below). It is not a user feature.

## Developer tooling

The ftm-cli dev tooling now lives in the repo-root `tools/` folder
(moved out of this mod folder; companion PR). `tools/CLI.md` documents
`tools/ftm-cli.ps1` + the named pipe (`\\.\pipe\DGFreeTextCLI`) used to
drive a running session at the engine level (post, fetch messages, widget
probes). **LOCAL DEV/TEST TOOL ONLY** —
OS-synthesized input was not a reliable way to drive the game (synthetic
mouse UI automation never worked reliably, cause unpinned; the mod's
keybinds do respond to injected scan codes), so this CLI operates the game
through its own UFUNCTIONs. Packaging of this surface for release is a
separate decision.

## Contents

- `src/ue4ss/` — mod source (`FreeTextMessages.cpp`) and `build.cmd`.
- `fetch-deps.cmd` — downloads the pinned `.deps/` archives (see
  Requirements); existing folders are skipped, so it is safe to re-run.
- The ftm-cli dev/test CLI moved to the repo-root `tools/` folder (companion
  PR); this mod folder ships no CLI files.
- `INVESTIGATION.md` — the full investigation trail: how the MPMS pipeline
  was reverse-engineered and how each runtime wall was found and solved.
