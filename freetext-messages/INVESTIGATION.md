# Guns of Eschaton — Free-Text Ground Messages: Investigation & Mod Design

**Date:** 2026-12-24 · **Investigator:** `ftm-research` worker (read-only pass)
**Method:** Craft Anything MCP (brief/plan/hypotheses/findings/unknowns/handoff in the session ledger; evidence ids cited below) + direct read-only file analysis (UE4SS `CXXHeaderDump`, `DG.po`, manifest, exe string extraction, binary save scan). **The game was NOT launched. Nothing under the game install was modified. No git commands were run.**

**Claim labels:** **[OBSERVED]** read directly from a file/bytes · **[DERIVED]** computed from observations · **[INFERRED]** judgment. Absence claims state the search boundary.

---

## 1. Context facts relied on

| Fact | Value | Source | Label |
|---|---|---|---|
| Install root / binary | `C:\Games\steam\steamapps\common\GunsOfEschaton\DG\Binaries\Win64\GunsOfEschaton-Win64-Shipping.exe`, 218,830,904 B, UE 5.6.1, D3D12/SM6, Steam build 27573955 | fps-fix INVESTIGATION.md §1 (cited there as [OBSERVED] from file stats + crash contexts) | [OBSERVED] |
| UE4SS | v4.0.0 RE build (#30afe5ff) at `DG\Binaries\Win64\ue4ss\`, dwmapi.dll proxy, Vortex-deployed; `HookUObjectProcessEvent=1`, `HookProcessConsoleExec=1`, `HookAActorTick=1`, `[CXXHeaderGenerator] DumpOffsetsAndSizes=1`, `[CrashDump] EnableDumping=1`, `bUseUObjectArrayCache=false` | fps-fix §1 + `ue4ss\UE4SS-settings.ini` L113-116, L221-246 (re-read this session) | [OBSERVED] |
| Class dumps on disk | `ue4ss\CXXHeaderDump\` — **3018 generated headers with property offsets** (the reachable SDK; `ue4ss\dumps` does not exist, `Saved\` has no dump folder) | directory listing; settings ini | [OBSERVED] |
| Paks | `pakchunk0-Windows.pak` 4.37 GB Oodle+zlib, **not encrypted**; no Oodle decoder on this machine; IoStore undecodable → game assets (`.uasset`/`.uexp`) and in-pak inis are unreadable; plan around exe strings + `DG.po` + dumps + manifest | fps-fix §1 blocker | [OBSERVED] |
| Localization on disk | `DG\Content\Localization\DG\en-US\DG.po` (25,870 lines) — stored uncompressed, fully readable | file read | [OBSERVED] |
| Reference mod pattern | `in-menu-inventory-use` v2.0: UE4SS C++ mod (`CppUserModBase`), see §2 Q6 | source read this session | [OBSERVED] |
| Worktree scaffold | `D:/guns-of-eschaton/mods-freetext-messages/freetext-messages/` already contains `README.md`, `fetch-deps.cmd`, `.gitignore`, `src/ue4ss/FreeTextMessages.cpp` (compiling stub, `on_unreal_init()` empty, logs "FreeTextMessages stub loaded." to `%LOCALAPPDATA%\DG\Saved\Logs\FreeTextMessages.log`), `src/ue4ss/build.cmd` (identical to reference except mod name; installs to `ue4ss/Mods/FreeTextMessages/dlls/main.dll`) | files read this session | [OBSERVED] |
| Exe string extracts | `C:\Users\me\AppData\Local\Temp\dg_u16.txt` (101,459 lines, `strings -e l`) and `dg_ascii.txt` (3,100,477 lines, `strings`) from the shipping exe | produced this session; cited as `u16:N` / `ascii:N` | [OBSERVED] |

---

## 2. Answers

### Q1. Internal name of the message system + UI widget keys

**Internal name: MPMS — Multiplayer Message System.** [OBSERVED] The native classes are all `DG_MPMS_*` / `UDG_MPMS_*` / `ADG_MPMS_*` / `GA_MPMS_*` (CXXHeaderDump `DG.hpp` passim; exe UTF-16 type-name table `u16:65265-66812`). The engine plugin `AsyncMessageSystem` (`/Script/AsyncMessageSystem`, `ascii:2804418`) is an unrelated engine-level message queue — **not** the ground-message system. The `ScreenMessageSystem` (`WBP_ScreenMessageSystem`, `I_SMS`) is the on-screen notification system (ally joined, host died…) — also **not** ground messages. Don't confuse the three.

Localization keys use the namespace style **`ST_UI,<Key>`** (msgctxt) — **no `SUI_` keys exist anywhere in DG.po** (search boundary: full-file grep, zero matches). [OBSERVED]

Flow keys (all `DG.po`, ev_5bc33d0c…):

| Key (ST_UI,…) | String | Line | Maps to |
|---|---|---|---|
| `UI_MainMenu_Networking_Multiplayer` | "Multiplayer" | 15176-15178 | the pause/campfire menu tab (`EDG_MenuTabType::Multiplayer = 7`, `DG_enums.hpp:649`) |
| `UI_MainMenu_Networking_WriteMessageLabel` | "WRITE MESSAGE" | 15304-15306 | entry into creation flow |
| `UI_MainMenu_Networking_MyMessagesLabel` | "MY MESSAGES" | 15312-15314 | own-message list |
| `UI_MainMenu_Networking_LikedMessagesLabel` | "LIKED MESSAGES" | 15320-15322 | liked list |
| `UI_MainMenu_Message` | "CREATE A MESSAGE" | 14552-14554 | creation screen title |
| `UI_MainMenu_Message_CreateNewMessage` | "Create a new message" | 14556-14558 | `UDG_MPMS_General_Widget::Button_PostMessage` |
| `UI_MainMenu_Message_RefreshList` | "Refresh list" (msgid typo "Resfresh list") | 14560-14562 | `Button_RefreshMessageList` |
| **`UI_MainMenu_Message_EnterMessageText`** | **"Enter the message here."** | 14564-14566 | **hint for the free-text field** (see Q4) |
| `UI_MainMenu_Message_CancelButtonLabel` / `_SendButtonLabel` | "CANCEL" / "SEND" | 14568-14574 | `UDG_MPMS_PostMessageWidget::Button_Cancel/Button_Send` |
| `UI_Other_SwitchMessageFormat` | "Switch Format" | 19364-19366 | `UDG_MPMS_MessageConstructor::SwitchTemplateFormat` (FormatSwitcher) |
| `UI_Other_MessageNotSent` / `MessageServiceUnavailable` / `MessageServiceRestored` | failure toasts | 19332-19362 | post-failure / service state |
| `UI_MainMenu_BindingsSettings_ToggleMultiplayerMenu` (+`…DescriptionPC`) | "Toggle Multiplayer Menu" keybind | 19288-19294 | direct key to the MP UI (`IA_Multiplayer` input action, manifest:22270) |

Widget classes in the flow (CXXHeaderDump `DG.hpp`): `UDG_MPMS_General_Widget` (list screen: `ScrollBox_MessageList`, `Button_PostMessage`, `Button_RefreshMessageList`, `OnPostMessageClicked`, `RefreshMessages`, 12003-12018), `UDG_MPMS_MessageConstructor` (creation: `FormatSwitcher`, `CallToAction_SendMessage`, `OnSendMessageExecuted`, `PostMessageEvent(FDG_MPMS_MessageInfo)`, `SwitchTemplateFormat`, 12020-12038), `UDG_MPMS_MessageConstructorSelector_Base` + `_Entry_Base` (template/word/conjunction pickers, 12040-12077), `UDG_MPMS_MessageWidget` (list entry, 12112-12133), `UDG_MPMS_MessageInteractionPopupWidget` + BP `WBP_MPMS_MessageInteractPopup`/`Hint` (interact popup: `TextBlock_Message`, like/dislike/delete, 12079-12102), `UDG_MPMS_PostMessageWidget` (free-text composer — Q4, 12146-12157). Menu tab plumbing: `UDG_CampfireCommonUIWidget` (`ChapterTypeMenuCorrelationMap` keyed by `EDG_MenuTabType`, `OnActivateTabButtonByType`, `DG.hpp:8323-8370`); a second tab-correlation map at `DG.hpp:11263-11264`.

### Q2. Where preset messages come from; keys or literals?

**A data asset: `UDG_MPMS_Dictionary : UPrimaryDataAsset`** (`DG.hpp:11989-12001`), asset path **`DG/Content/-DG/Blueprints/Miscellaneous/MPMS/DA_MPMS_MessagesDictionary.uasset`** (manifest line 10705). It holds [OBSERVED]:

- `Templates : TArray<FDG_MPMS_TemplateEntry>` — `{int32 ID; FText EntryText; int32 SlotCount}` (`DG.hpp:2511-2515`)
- `Words : TArray<FDG_MPMS_WordEntry>` — `{int32 ID; FText EntryText; FGameplayTag CategoryTag}`, size 0x20 (`DG.hpp:2530-2534`, base 2398-2403)
- `Categories : TArray<FDG_MPMS_Category>` — `{FGameplayTag CategoryTag; FText CategoryName}` (2368-2373)
- `Conjunctions : TArray<FDG_MPMS_ConjunctionEntry>` (2375-2377)
- `ValidationErrors : FString` (11991)
- accessors `GetWords/GetTemplates/GetConjunctions/GetCategories` (11997-12000)
- referenced by `UDG_MPMS_Settings::MessagesDictionary` (soft object ptr, `DG.hpp:12186`)

The texts are **localization keys, not literals**: every preset lives in DG.po under the **`ST_MSG`** namespace (ev_1a07969d…):

- **16 templates** (`MSG_Templates_*`, DG.po 24028-24090): "{0} ahead", "No {0} ahead", "{0} required ahead", "Be wary of {0} ahead", "Try {0}", "Could this be a {0}?", "If I only had a {0}", "Visions of {0}", "Time for {0}", "{0}" (Empty), "{0}!", "{0}?", "{0}…", "Huh, it's a {0}", "Let there be {0}", "Ahhh, {0}" — `{0}` is the word slot; `SlotCount` says how many words a template takes.
- **~90 words** (`MSG_Words_*`, 24092-25806): monster, regular enemy, hollow, pilgrim, bandit, phantom, good fellow, saint, campfire, lever, key, trap, door, treasure, stealth, dash, backstabbing, brah, … (categories: Actions/Enemy/Attribute/Concepts/BodyParts/Geography/Musings/Objects/Orientation/Techniques, `MSG_Categories_*` 25824-25862).
- **5 conjunctions** (`MSG_Conjunctions_and/or/but/with/at`, 25808-25870).

A message is therefore **not a string at all** — it is a small integer program over this dictionary (see Q3). [DERIVED from struct + error-string evidence]

### Q3. What submits a message; string or index? RPC/local? Validation/limits?

**Submit function: `UDG_MPMessageSubsystem::TryToPostMessage(FDG_MPMS_PostParams Params, FTryToPostMessageCallback Callback)`** (`DG.hpp:12206`; name in exe FName table `ascii:2780683`). `UDG_MPMessageSubsystem` is a `UGameInstanceSubsystem` (12191-12217) — the central hub (`MessageProvider`, `Settings`, `MessageActors` map, like/dislike/delete/spend-likes, `TryToUpdateMessagesInWorldWithLocation`, `IsEnabled`).

**It takes an encoded int array, not a string and not a simple index** [OBSERVED]:

```
FDG_MPMS_PostParams  (0x50):  FString LevelName; FVector Location; FRotator Rotation;
                              FDG_MPMS_MessageInfo Info;
FDG_MPMS_MessageInfo (0x10):  TArray<int32> EncodedMessage;
FDG_MPMS_EncodedMessage:      int32 TemplateA_ID; int32 TemplateB_ID; int32 ConjunctionID;
                              TArray<int32> WordIDs;          (DG.hpp:2389-2396)
```

**Alternative triggers** (all [OBSERVED] in exe/dump):
- **GameplayAbility `GA_MPMS_PostMessage`** (`GA_MPMS_PostMessage.hpp`; asset manifest:22064) — holds `FDG_MPMS_PostParams PostParams`, `K2_ActivateAbilityFromEvent(FGameplayEventData)`, target-data struct `FDG_GameplayAbilityTargetData_MPMS_PostParams` (`DG.hpp:1477-1481`). This is the in-world "write here" path (ground placement via `UDG_StaticFunc_MPMS::Check_MPMS_MessagePlacementFromPosition`, `DG.hpp:14831` — a ground trace with Forward/Down offsets).
- **Console commands** (exe UTF-16 command table, `u16:69636-69649`, ev_e0e7aaa2…):
  - `DG.Debug.MPMS.PostMessage` — help: *"Write the message itself as the parameter, format (ALL PARAMS INT32): TemplateA TemplateB Conjunction Word1 Word2. To omit TemplateB,Conjunction and Word2 set them as -1"* → **the game already ships an int-parameter posting command**.
  - `DG.Debug.MPMS.GetPlayerMessages` — *"Logs to console all local player's messages"* (handler `OnConsoleGetPlayerMessages`, `ascii:2781163`) → **built-in verification tool**.
  - `DG.Debug.MPMS.UpdateMessages`, `DG.Debug.MPMS.PostMessage.WithTemplates`, `DG.Debug.MPMS.PostMessage.Help`.
  - Cvar `DG.Setting.MPMS.Enabled` (`u16:68685`; help "Enables/Disables MPMS"; handler `OnEnabledCVarChanged`). Also `MPMS_CurrentSpendLikesThreshold` (`ascii:2785749`).
- **Encoder/decoder library `UDG_StaticFunc_MPMS`** (`DG.hpp:14812-14832`, ev_1d483434…): `EncodeMessage(TemplateA, SlotWordsA, bHasSecondTemplate, ConjunctionEntry, TemplateB, SlotWordsB, OutEncodedMessage)`, `DecodeMessage(ints, OutDecoded, OutError)`, `ConstructReadableTextFromDecodedMessage`, `ConstructMessageFromTemplate`, `ConstructCombinedMessageFromTemplates`, `GetMessagesDictionary`, `GetTextFromMessage(handle)`, `GetWordsByCategory`, `Is{Word,Template,Conjunction}EntryValid`, `Check_MPMS_MessagePlacementFromPosition`.

**Server or local? Both — three channels** [OBSERVED + DERIVED]:
1. **Online backend = JSON HTTP service** (not a peer RPC): `UDG_MPMS_BackendMessageProvider` holds `UDG_BackendSubsystem*` (`DG.hpp:11977-11981`); request/response DTOs `FDG_Backend_MPMS_CreateMessageRequest_DTO {FString Level; FIntVector Loc; FIntVector rot; TArray<int32> content}` (602-609), `…Message_DTO {uid, Loc, rot, content, Owner, Rating, reaction}` (631-641), Delete/SpendLikes/GetUnspendLikes DTOs (611-670). URL fragments in exe: `/%s/%d/%d/%d`, `?user_ids=%s`, `?uids=%s` (`u16:69599-69601`); JSON parse errors at `u16:69671-69674`. Base URL lives in `UDG_BackendSettings` config → inside the Oodle pak → **unreadable** [OBSERVED absence].
2. **In-session replication**: `UDG_MPMS_OnlineSyncComponent` (`DG.hpp:12135-12144`: `Server_CreateOrUpdateMessages`, `Server_DeleteMessages`, `OnRep_SyncedMessages`, attached to a player at `DG.hpp:4638`) and `ADG_PlayerController::Server_MPMS_CreateOrUpdateMessages/Server_MPMS_DeleteMessages` (`DG.hpp:5145-5146`). So in a MP session the server fans message actors out to clients.
3. **Local save-game provider**: `UDG_MPMS_SaveGameMessageProvider` + `UDG_MPMS_SaveGame {TMap<FString, FDG_MPMS_SaveGameMessageArray> messages}` (`DG.hpp:12159-12172`); provider class is chosen by `UDG_MPMS_Settings::MultiplayerMessageProviderClass` (12183) — **which provider is active at runtime is unreadable statically** (config in Oodle pak) → unknown `unk_3d104e4a`. Save files on disk (`SaveGame_0*.sav`, incl. 530 KB `SaveGame_0_World.sav`) contain **no** `MPMS`/`EncodedMessage`/`MessagesDictionary` byte markers (binary scan of every file in `Saved\SaveGames`) → local store currently empty or unmarked [OBSERVED absence, weak].

**Validation / length limit** [OBSERVED]:
- **Client-side decode validation is strict** — exe error strings (`u16:69657-69667`): "INVALID MESSAGE", "Message is empty", "Message doesn't have enough elements (Template1, Template2, Conjunction, Word1…", "Message is in old format", "Can`t load MessagesDictionary on decoding", "Can`t find TemplateA_ID", "Can`t find TemplateB_ID", "Can`t find Conjunction_ID", "Valid WordIDs count (%d) != required (%d).", "Can`t find WordID for TemplateA/B". → **every ID must exist in the dictionary and the word count must match the template's SlotCount**. Arbitrary int content will not render.
- **Placement** is validated/snapped by `Check_MPMS_MessagePlacementFromPosition` (ground trace + offsets).
- **Length limit**: `UDG_MPMS_PostMessageWidget::TextMaxLen` (`int32`, `DG.hpp:12151`; member names in exe `ascii:2781605-2781608`) — **value unreadable statically** (no BP asset; native default) → unknown `unk_6bcd0d50`.
- **Service availability** gates posting: `UI_Other_MessageNotSent` / `MessageServiceUnavailable` toasts; `OnEnabledCVarChanged` + `IsEnabled()` gate the whole subsystem.
- Backend-side content validation: **unknown** (server invisible) → unknown `unk_e6f30fa9`.

### Q4. Existing free-text input anywhere in the game?

**Yes — and the message system itself ships one.** [OBSERVED]

1. **`UDG_MPMS_PostMessageWidget`** (`DG.hpp:12146-12157`, ev_2eaed761…): `UEditableText* EditableText_Message` (0x4B8), `int32 TextMaxLen` (0x4C0), `Button_Send`/`Button_Cancel`, `OnTextCommited(const FText&, ETextCommit::Type)`, `OnSendClicked()`, `OnCancelClicked()`, `PostMessageEvent(const FDG_MPMS_MessageInfo&)`. Compiled into the shipping exe: member names at `ascii:2781605-2781608`, `OnSendClicked` at `ascii:2781776`; symbol-table entries `&UDG_MPMS_PostMessageWidget::OnSendClicked/OnCancelClicked/OnTextCommited` at `u16:70122-70124`; class names at `u16:66819/66852`. Its loc keys exist ("Enter the message here.", SEND, CANCEL — Q1 table). **But**: no `WBP_*` asset for it in the manifest (search: "PostMessage" → only `GA_MPMS_PostMessage`; full MPMS widget asset list = manifest 66221-66228 + 99177-99190, none matches), and **no dumped class references it** (search boundary: full CXXHeaderDump content grep for `PostMessageWidget` → only its own definition). Conclusion: native-only widget, most likely **dormant or C++-spawned** — a runtime instance scan would settle it (hypothesis `hyp_3`, unknown `unk_008ef756`). Its `PostMessageEvent(FDG_MPMS_MessageInfo)` signature shows even this composer feeds the **encoded-int** pipeline; how (or whether) its native `OnSendClicked` converts arbitrary text into IDs is **not statically determinable** (native machine code).
2. **Other editable-text inputs in the game** (patterns a mod could reuse) [OBSERVED, dump grep `EditableText`]: `WBP_Networking::PasswordEdit` (lobby password, `UEditableText`), `WBP_ReplaySystem_HUD::ReplayFriendlyName/ReplayActualName` + `WBP_StartRecordReplayPrompt::ReplayActualName` (`UEditableTextBox` — replay naming is the closest "type arbitrary text" precedent), `WBP_Teleport::EditableTextBox_Teleportation_X/Bugname` (dev teleport UI), `UDG_SettingsEntrySlotWidgetEditableText` + `DG_StyledSliderSetting_WitValue::TextBox` (settings value entry), engine `UEditableText`/`UEditableTextBox` base classes (`UMG.hpp:602-644`).
3. **String→FText for the mod**: engine `UKismetTextLibrary` (BlueprintFunctionLibrary, `Engine.hpp:17645-17700`) exposes ProcessEvent-callable UFUNCTIONs `Conv_StringToText(FString)→FText` (17677), `MakeInvariantText` (17662), `GetTextSourceString` (17664), `TextFromStringTable` (17657), `FindTextInLocalizationTable(Namespace, Key, …)` (17668). The RE-UE4SS v4 SDK also ships `Unreal::FText` + `Unreal/Property/FTextProperty.hpp` (`.deps/RE-UE4SS/UE4SS/include/UnrealDef.hpp:13`, `LuaType/LuaFText.hpp`). → building `FText` from arbitrary typed text is feasible without engine headers.

### Q5. UE4SS dump artifacts on disk

- **`ue4ss\CXXHeaderDump\` — 3018 headers with property offsets** (e.g. `DG.hpp` 16,969 lines; `// 0x…` comments). Produced by UE4SS's CXX header generator (`UE4SS-settings.ini [CXXHeaderGenerator] DumpOffsetsAndSizes=1`, L113-116). **This is the single most valuable artifact for the mod** — it is a near-SDK for the game's native classes. [OBSERVED]
- `ue4ss\dumps` does not exist; `ue4ss\UE4SS_SDK_Backends\` contains only `UE4SS.json` (generator backend config). `Saved\` holds `Config, Crashes, DG_PCD3D_SM6.upipelinecache, Logs, SaveGames, Telemetry` — no class dumps. [OBSERVED]
- `ue4ss\UE4SS.log` (2026-12-24 session): member-offset dump lines (e.g. L466 `AGameMode::EngineMessageClass = 0x360`), **zero MPMS/message-system lines** (grep `MPMS|MPMessage|PostMessage|Dictionary` → no match). [OBSERVED absence]
- `Saved\Logs\`: only mod logs (`FPSFix.log`, `FPSFixCore.log`, `FPSMeasureDriver.log`, `InMenuInventoryUse.log`, `InventoryDoubleClick.log`); no `Game.log` (matches fps-fix §3). The new mod's log will be `FreeTextMessages.log` (stub already writes there).
- Save-game binary scan (all files in `Saved\SaveGames`): no MPMS markers (see Q3). [OBSERVED absence]

### Q6. in-menu-inventory-use mechanism (the pattern to copy)

From `src/ue4ss/InMenuInventoryUse.cpp` (whole file read) + `build.cmd` + README [OBSERVED]:

- **Skeleton**: one `.cpp`; `class InMenuInventoryUse : public CppUserModBase` (`Mod/CppUserModBase.hpp`, `using namespace RC;`), `ModName/Version/Description/Authors` via `STR(...)`, exports `start_mod()`/`uninstall_mod()`, `on_unreal_init()` → `attach()`. The freetext stub already replicates this exactly.
- **Build gate**: checks exe filename `GunsOfEschaton-Win64-Shipping.exe`, PE `TimeDateStamp == 0x4c661af1` and `SizeOfImage == 0xd4dc000` (build 27573955); bails inactive otherwise.
- **Hook mechanism = raw vtable patching at hardcoded RVAs**, not UE4SS hooks: `VirtualProtect` + pointer replace on vtable slots (`rowVT+0x58` OnMouseButtonDown, `rowVT+0xa0` OnDoubleClick, `heroVT+0x518` Tick, `heroVT+0x3a0` EndPlay; vtables `0x9e47ff0/0xab01058/0xaa03050/0xa9e45f8`), each original slot verified against expected function RVAs (`0x37a9d50/0x37aacf0/0x5f9bbb0/0x5e11f70`) with full rollback on partial failure.
- **Calling game code**: game functions resolved as `image + RVA` casts (FName maker `0x14273b0`, `FindFunction` `0x1515a10`, HUD getter, menu toggle, inventory queries…); UFunction calls go through the game's own `ProcessEvent` vfunc (`hero` vfunc slot `0x260`) with **manually marshaled param structs** (e.g. `struct Params { int index; bool pressed; }` for `TryUseItemFromSlot`).
- **Target discovery**: widget identity verified by vtable pointer comparison (`field<Obj>(widget,0) == image + widgetVT`), controller/hero walked via fixed offsets (`0x2d8` getter, `0x2e8` hero field); no name-based lookup.
- **Logging**: `CreateFileW` append to `%LOCALAPPDATA%\DG\Saved\Logs\InMenuInventoryUse.log`, one plain ASCII line per event, no timestamps, opened/closed per event.
- **Build**: `build.cmd` — vcvars64; `dumpbin /exports UE4SS.dll` → filter `CppUserModBase` → `ue4ss.def` → `lib /MACHINE:X64` → `UE4SS.lib`; `cl /LD` with includes from `.deps` (RE-UE4SS v4.0.0 headers, imgui 1.92.1, ImGuiColorTextEdit-1.2.0, fmt 11.2.0, layout-neutral stubs); copies DLL to `<game>\ue4ss\Mods\InMenuInventoryUse\dlls\main.dll`; `%GAMEBIN%` env-overridable. Register in `ue4ss\Mods\mods.txt` (`InMenuInventoryUse : 1`). **No ImGui drawing and no ProcessEvent hook in the reference mod** (ImGui headers are linked but unused; the vendored ImGuiColorTextEdit exists because the SDK includes it).
- The freetext worktree's `build.cmd` is byte-identical except the mod name (`FreeTextMessages`) → **same toolchain, no build-system work needed**.

---

## 3. Mod design recommendation — `freetext-messages`

**Core insight [DERIVED]:** the pipeline is 100% dictionary-int based end to end (post → store → replicate → decode → display). Free text cannot pass through as a string, and *other players* can never render arbitrary text without a server change (every client decodes against its own dictionary; unknown IDs → "INVALID MESSAGE"/decode errors — `hyp_1`, supported). The design therefore **extends the dictionary itself at runtime** so the game's own encoder/decoder carry the free text natively.

### 3a. Architecture: synthetic dictionary entry + native submit path

```
ImGui InputText (mod overlay, keybind)
  → FString "Hello, world!"
  → UKismetTextLibrary::Conv_StringToText (ProcessEvent)        → FText
  → append synthetic FDG_MPMS_WordEntry to UDG_MPMS_Dictionary::Words
        { ID = unique negative (e.g. -1000000 - n),
          EntryText = that FText, CategoryTag = any valid category }
  → UDG_StaticFunc_MPMS::EncodeMessage(
        TemplateA = the "{0}" template (MSG_Templates_Empty, SlotCount 1),
        SlotWordsA = [synthetic word], bHasSecondTemplate = false,
        Conjunction/TemplateB = empty, SlotWordsB = [],
        OutEncodedMessage = ints)                                → carrier ints
  → submit (Tier A/B/C below)
  → game spawns BP_MP_Message at the checked ground position
  → client DecodeMessage resolves the synthetic ID via the SAME in-memory
    dictionary → popup/list render "Hello, world!" with NO display hook
```

Why injection beats a display-hook: the interact popup, the MY MESSAGES list, `GetTextFromMessage`, rating, delete, save-game persistence and in-session replication all keep working unmodified, because the text rides the game's real encode/decode path.

### 3b. Exact hook points / call sites

| # | Target (class::function / asset) | Signature / layout | Use | Confidence |
|---|---|---|---|---|
| H1 | `UDG_StaticFunc_MPMS::GetMessagesDictionary()` (BlueprintFunctionLibrary static, `DG.hpp:14822`) | `() → UDG_MPMS_Dictionary*` | get dictionary instance (ProcessEvent on the library class CDO, or UE4SS name lookup) | **high** (name+signature observed) |
| H2 | `UDG_MPMS_Dictionary::Words` (asset property) | `TArray<FDG_MPMS_WordEntry>` at asset offset **0x50**; entry = `{int32 ID @0x00; FText EntryText @0x08 (0x10); FGameplayTag CategoryTag @0x18 (0x08)}` size 0x20 (`DG.hpp:2530-2534, 11993`) | append synthetic entry (raw TArray growth; session-only — re-inject after dictionary reload/level travel) | **high** layout / **medium** FText construction (spike needed, `unk_7299cab2`) |
| H3 | `UDG_StaticFunc_MPMS::EncodeMessage(...)` (`DG.hpp:14826`) | `(TemplateEntry& A, TArray<WordEntry> SlotWordsA, bool bHasSecondTemplate, ConjunctionEntry&, TemplateEntry& B, TArray<WordEntry> SlotWordsB, TArray<int32>& Out)` | produce carrier ints with the game's own versioned format ("Message is in old format" proves a format header exists — don't hand-roll) | **high** |
| H4 | `UDG_MPMessageSubsystem::TryToPostMessage` (`DG.hpp:12206`; GameInstance subsystem) | `(FDG_MPMS_PostParams{FString LevelName; FVector Location; FRotator Rotation; MessageInfo{int32[]}}, FTryToPostMessageCallback)` | **Tier A submit** via ProcessEvent; find subsystem by name (`UDG_MPMessageSubsystem` on GameInstance); marshal PostParams as flat struct (0x50); pass **empty/unbound dynamic delegate** for the callback — verify tolerance at runtime (`hyp_4`) | **high** target / **medium** delegate marshaling |
| H5 | Console command `DG.Debug.MPMS.PostMessage` (`u16:69642-69644`) | `PostMessage <TemplateA> <TemplateB> <Conjunction> <Word1> <Word2>` all int32, `-1` omits | **Tier B submit** via UE4SS `ExecuteInConsoleCommand` (`HookProcessConsoleExec=1` already on); posts at player location through the game's own validated path; no delegate marshaling | **high** |
| H6 | `UDG_StaticFunc_MPMS::Check_MPMS_MessagePlacementFromPosition` (`DG.hpp:14831`) | `(WorldContext, InLocation, InRotation, ActorsToIgnore, OutLocation, OutRotation, ForwardOffset, DownOffset, DrawDebugType)` | snap the post point to the ground exactly like the game does (or reuse the player's ground-trace point) | **high** |
| H7 | `UDG_MPMS_Settings` (`DG.hpp:12174-12189`) | `MultiplayerMessageProviderClass` (0x58), `MessageActorClass` (0x60), `MessagesDictionary` (0x78) | read active provider class (logs it → settles `unk_3d104e4a`); Tier C fallback spawns `MessageActorClass` directly | **high** |
| H8 *(optional, v2)* | `UDG_MPMS_General_Widget::OnPostMessageClicked` / `Button_PostMessage` (`DG.hpp:12006/12016`) | vfunc | open the mod composer **inside** the game's Multiplayer-tab flow instead of a standalone overlay | medium (widget's BP wiring unresolved, `unk_008ef756`) |
| H9 *(last resort)* | `UDG_StaticFunc_MPMS::GetTextFromMessage` / `ConstructReadableTextFromDecodedMessage` + `UDG_MPMS_MessageWidget::SetMessage` / `UDG_MPMS_MessageInteractionPopupWidget::SetMessage` | `DG.hpp:14819/14828, 12129, 12096` | display-substitution hook **only if** injection (H2) fails but a carrier post succeeded: map carrier MessageId → typed text | low-medium (invasive; prefer 3a) |

**Text entry (UI):** UE4SS ImGui overlay (imgui 1.92.1 already vendored in `.deps` and on the build.cmd include path; UE4SS v4 provides the ImGui integration) — a small window with `InputTextMultiline`, toggled by a keybind (default e.g. **F8**, logged). Rationale: the game's own composer widget (`UDG_MPMS_PostMessageWidget`) appears dormant with unresolved wiring (`hyp_3`), and ImGui gives deterministic control + the build already links it. **Runtime spike alternative:** if `unk_008ef756` resolves to "the widget IS instantiated somewhere", activating/feeding the game's own widget (set `EditableText_Message`, call `OnSendClicked`) becomes the preferred entry — its native `OnSendClicked` may already implement text→encoding.

**Mod-side guardrails:** cap typed length (propose 64 chars until `TextMaxLen` is read at runtime — mirror it if the widget is ever alive); clamp/validate characters; gate on `DG.Setting.MPMS.Enabled == 1` and `IsEnabled()`; never post while the provider reports unavailable (expect `UI_Other_MessageNotSent`).

### 3c. Fallback if the submit path rejects the mod's content

The submit path is **ID-based, not string-based** — injection (H2) already solves the "index" problem. The remaining risk is **server-side validation** (`unk_e6f30fa9`): if the backend rejects synthetic IDs:

- **Tier C-1 (local provider):** if `MessageProvider` is `UDG_MPMS_SaveGameMessageProvider`, write the received message into `UDG_MPMS_SaveGame::messages` (keyed by level name) — fully offline, persists with the save.
- **Tier C-2 (direct actor):** spawn `UDG_MPMS_Settings::MessageActorClass` (`BP_MP_Message_C`) at the checked position and register it in `UDG_MPMessageSubsystem::MessageActors` + call `TryToUpdateMessagesInWorldWithLocation(true)` — local visual message, no backend at all.
- **Tier C-3 (carrier post):** if the backend accepts *any* ints (likely — the DTO is just `TArray<int32>`), post a harmless real preset (e.g. template Empty + word "message") as the carrier and rely on H9 display substitution locally; other players see the preset text. Document the divergence in the log.
- Log which tier was used and the provider's verdict every time; treat `MessageServiceUnavailable`/`MessageNotSent` as "switch to Tier C" triggers.

### 3d. What the mod logs (verification surface)

Same writer as the stub (`%LOCALAPPDATA%\DG\Saved\Logs\FreeTextMessages.log`, one line per event). Required lines:

1. `FreeTextMessages 0.1 loaded for build <stamp/gate result>.`
2. `dictionary: <n> templates, <m> words, <k> conjunctions; provider=<class>; cvar DG.Setting.MPMS.Enabled=<v>` (settle H7/`unk_3d104e4a`/`unk_2effaf55` on first run)
3. `composer opened` / `composer closed`
4. `posting: text="Hello, world!" len=<n> syntheticWordId=<id> encoded=[...] level=<name> loc=<x,y,z>`
5. `submit tier=A rc=<ok/err>` (or `tier=B cmd exit`, `tier=C-1/C-2/C-3 reason=…`)
6. `message actor spawned id=<...>` (hook `OnMessageActorsUpdated` delegate or poll `MessageActors`)
7. `display resolved text="Hello, world!" for id=<...>` (only if H9 active)
8. every error path: `dictionary not found`, `encode failed`, `delegate rejected`, `provider unavailable`, `length exceeded`…

### 3e. Pattern compliance with in-menu-inventory-use

Keep: `CppUserModBase` subclass + `start_mod`/`uninstall_mod` (stub already correct), `on_unreal_init` → `attach()`, build gate (recommend **name-based UE4SS lookups with graceful failure** as primary — every target is a named UClass/UFunction, more build-robust than the reference's RVA pinning; keep the PE-stamp gate as an active/inactive switch), identical `log()` writer, identical `build.cmd`, output `ue4ss/Mods/FreeTextMessages/dlls/main.dll`, `mods.txt` line `FreeTextMessages : 1`, Vortex zip = only the mod's own folder.

---

## 4. Verification plan — proving "Hello, world!" posts

*(Game launch is the user's/verifier's step; this plan is what they run. Each step lists the proof.)*

0. **Build:** `fetch-deps.cmd` (if `.deps` missing) → `src/ue4ss/build.cmd` → `BUILD OK`; DLL at `<game>\DG\Binaries\Win64\ue4ss\Mods\FreeTextMessages\dlls\main.dll`; `mods.txt` contains `FreeTextMessages : 1`.
1. **Load:** launch game, load a save, be in-world. **Proof:** `FreeTextMessages.log` contains lines 1-2 above (loaded + dictionary/provider/cvar state). If `DG.Setting.MPMS.Enabled=0`, set it (UE4SS console) and re-log.
2. **Compose:** press the mod keybind (F8). **Proof:** log `composer opened`. Type `Hello, world!`, press Enter/Post. **Proof:** log line 4 shows `text="Hello, world!"`, a synthetic word ID, and the encoded int array; log line 5 shows the submit tier and result.
3. **World presence:** walk to the posted location. **Proof:** a `BP_MP_Message` actor is visible — ground decal + `NS_MessagingIdle_01` idle Niagara FX (its component set: `InteractCollision`, `Decal`, `NS_MessagingIdle_01`, `DG_Interaction`, `DG.hpp` BP dump); mod log line 6 records the actor spawn.
4. **Text proof (primary):** approach and interact with the message. **Proof:** the interact popup (`WBP_MPMS_MessageInteractPopup`) shows **"Hello, world!"** in `TextBlock_Message`; mod log line 7 (if H9) or the absence of any decode-error line (injection path) confirms it came from the synthetic entry.
5. **Text proof (game's own tool):** run console command `DG.Debug.MPMS.GetPlayerMessages`. **Proof:** the posted message appears in the game's console output ("Logs to console all local player's messages") — independent of the mod.
6. **List proof:** pause → Multiplayer tab → MY MESSAGES. **Proof:** the entry is listed (free text if injection worked; carrier preset text otherwise — the log says which).
7. **Persistence proof:** travel away and back / reload the save. **Proof:** the message is still there (or the log names the local provider and the expected save-write).
8. **Negative control (pipeline sanity):** post via Tier B with *real* dictionary IDs (e.g. template `{0}` + word `message`) and confirm a preset-style message renders ("message"). **Proof:** separates "submit pipeline broken" from "injection broken".
9. **Delegate-risk check:** if Tier A's ProcessEvent call with the empty dynamic-delegate param crashes or is rejected (`hyp_4`), the mod must fall back to Tier B automatically and log `tier=A rejected, using tier=B`.

---

## 5. Open questions / unknowns (Craft Anything ledger ids)

| id | Question | Severity |
|---|---|---|
| `unk_7299cab2` | FText construction + append round-trip for a synthetic `FDG_MPMS_WordEntry` (core of the design): verify `Conv_StringToText`-built FText survives the dictionary append and decodes back via `DecodeMessage`/`ConstructReadableTextFromDecodedMessage` | **high** |
| `unk_e6f30fa9` | Does the backend validate/reject unknown content IDs? (decides online viability of injection vs Tier C) | **high** |
| `unk_3d104e4a` | Which provider is active at runtime (backend HTTP vs save-game)? Config unreadable (Oodle pak) | **high** |
| `unk_008ef756` | Is `UDG_MPMS_PostMessageWidget` actually instantiated by shipped UI (no BP asset, no dump cross-refs; C++ spawn possible)? If yes, its native `OnSendClicked` may already do text→encode | medium |
| `unk_6bcd0d50` | `TextMaxLen` value (message length limit) | low |
| `unk_39382200` | Exact in-world text rendering of a ground message (actor has no text component; verified text surfaces = interact popup + lists) | low |
| `unk_2effaf55` | Default value of `DG.Setting.MPMS.Enabled` | low |

Hypotheses: `hyp_1` (int-array encoding, decoder validates — supported), `hyp_2` (PostMessageWidget dormant — testing), `hyp_3`→ recorded as `hyp_1`-family cross-player visibility claim (supported), `hyp_4` (name-based post paths work under UE4SS — testing at runtime).

---

## 6. Evidence ledger (Craft Anything session, server 0.6.1, target `t_0791e1ceecad` = shipping exe sha256 0791e1ce…)

- `ev_5bc33d0c896bc410f0aa15a2d055a47c5d9b1293360a1bbc224f53c42f0cb966` — DG.po 14550-14577: `UI_MainMenu_Message*` keys (CREATE A MESSAGE / Create new message / Refresh list / **Enter the message here.** / CANCEL / SEND).
- `ev_1a07969de1e6bb2c7f510a324956a010184f49f07174c3e6c1e2d2238692ef65` — DG.po 24026-24093: `ST_MSG MSG_Templates_*` preset texts.
- `ev_e0e7aaa2b13d95b5fc5a87b5d7cda9e0f6b4ef1848be91ad0d2b1be70b8fccbb` — exe UTF-16 extraction `dg_u16.txt` 69628-69669: `DG.Debug.MPMS.*` console commands + help text, `Enables/Disables MPMS` cvar help, decode-validation error strings, provider class names, URL fragments.
- `ev_2eaed761bc0da0b382ae3a90fd59d241650c649ffcf75a25b761200e9d2cae5c` — CXXHeaderDump `DG.hpp` 12144-12159: `UDG_MPMS_PostMessageWidget` (EditableText_Message, TextMaxLen, OnSendClicked/OnTextCommited/OnCancelClicked).
- `ev_1d4834340fa524d543ef59969b9138d9ecfd074c2ff91fade86b96f76532a37e` — CXXHeaderDump `DG.hpp` 14810-14833: `UDG_StaticFunc_MPMS` full API (EncodeMessage/DecodeMessage/placement/validation).
- `ev_4d356910397358487ba0da65a185526bdd2e8654fe964aea418f62154f153f2f`, `ev_1102d9d4e4bd87efa164bbf0f8a0d1c18113b3e6b1bceb275be9ab89aa706c21` — `feature_find` no_match for `TryToPostMessage` / `DG.Debug.MPMS.PostMessage`: **tool limitation** — CA's PE string index does not cover the exe's UTF-16 FName/string tables; the `strings -e l` extraction (ev_e0e7aaa2 source) is the valid evidence. Recorded so nobody re-runs feature_find expecting a hit.

Findings `fnd_1`…`fnd_6` = Q4, Q2, Q5, Q6, Q1, Q3 respectively. Brief + plan + handoff in the session ledger.

**Search boundaries for absence claims:** DG.po full-file greps (`SUI_` → 0; `Multiplayer`, `msgctxt …Message…`, `ST_MSG`, `MSG_Conjunctions/Categories`); CXXHeaderDump full-content greps (`DG_MPMS`, `PostMessageWidget|General_Widget`, `EditableText`, `PostMessage`, `EncodeMessage|DecodeMessage…`, delegate names, `MenuTabType`); manifest greps (`MPMS`, `Widgets/UI/MPMS`, `PostMessage`, `Multiplayer`, `Blueprints/Miscellaneous/MPMS`); exe strings (UTF-16 101k lines + ASCII 3.1M lines from `strings`); `Saved\SaveGames` all-file binary marker scan; `UE4SS.log` full-file grep. Paks/IoStore contents beyond the manifest: not readable (no Oodle decoder — fps-fix §1).

---

## 7. Runtime environment notes (2026-12-24, in-world verification pass)

- **DPI 150% coordinate spaces.** Physical display 3840x2160, logical (S-space) 2560x1440. `GetWindowRect` / `SetCursorPos` / `GetCursorPos` / `Screen.PrimaryScreen.Bounds` from PowerShell are **S-space (logical)**; the computer-tool screenshot, `win.bounds`, and its click coordinates are **physical**. Game window: S-origin (590,282), physical origin (894,423) ≈ S*1.5. A point seen at screenshot-local (x,y) (the screenshot is ~physical window-local, 2043x1197) must be clicked via `click.ps1` (SetCursorPos+mouse_event) at S-space **(590 + x/1.5, 282 + y/1.5)**; the computer-tool `win.click` takes physical screen coords, NOT screenshot-local. Getting this wrong sends clicks to the desktop outside the window (silent no-op).
- **SendKeys focus fragility.** A stray Windows Terminal window can take foreground between a focus-check and `SendKeys`, so `send-console-cmd.ps1` (backtick console + typed command) can deliver to the terminal instead of the game (observed 2026-12-24: console never opened; `DG.Setting.MPMS.Enabled 1` never reached the game). The mod's own **F11** `ProcessConsoleExec` path (`run_console_experiment`) is focus-independent and is the reliable enable route.
- Injected keyboard (SendInput scan codes) DOES reach the game and the mod keybinds in-world (F8/F9/F6/F11 all logged); injected mouse via `mouse_event` works only with correct S-space coords.

---

## 8. Runtime findings — the verification pass that shipped the mod (2026-12-24)

The static design (§3) was implemented and verified in-world the same day.
This section records the findings that changed the design or blocked a naive
approach, in the order they were hit. All items below were observed live in
the running game (pid-attached UE4SS session), not inferred from files.

### 8a. DecodeMessage's validation gate — and its misleading error print

`UDG_StaticFunc_MPMS::DecodeMessage` range-checks every WordID before
rendering. Two traps:

- **The "Valid WordIDs count (1) != required (1)." print is misleading.**
  The check compares the count of *valid* WordIDs against the template's
  `SlotCount`, but the error string prints `WordIDs.Num()` vs required — so
  a message with the right array length can still print "count (1) !=
  required (1)" while the real failure is a single invalid entry (or the
  reverse). Do not debug from the printed numbers alone; dump the WordIDs
  array itself.
- **The initial synthetic-ID scheme failed this gate.** The design proposed
  unique negative IDs (e.g. `-1000000 - n`); DecodeMessage rejects any ID
  below -1 as "old format" (boundary probe: -1 accepted, -2 and -1000001
  rejected, 0..422 accepted). The synthetic word must carry a valid
  nonnegative ID.

### 8b. WordIDs are POSITION indices, not ID-field values

The decoder resolves each WordID as a **position index into `Words[]`**
(entry stride 0x20), not as a match against the entry's `ID` field. Real
dictionary IDs happen to be sequential (`Words[i].ID == i` for 0..420),
which masked the distinction until the boundary probe showed index-based
acceptance. Consequence: a synthetic entry must be findable *by its slot*.

### 8c. The synthetic-ID solution (shipped)

`inject_word` sets `entry.ID = num` — the append index, i.e. exactly the
position the decoder uses — and clones `CategoryTag` from `Words[0]`. The
word is then encoded through the game's own carrier: template **id=9,
`"{0}"`** (`MSG_Templates_Empty`, SlotCount 1), `bHasSecondTemplate=false`,
conjunction/TemplateB/Word2 omitted (-1). Encode output is posted **as-is**
(4 ints): padding the array to a phantom second word trips the
"count != required" gate (§8a). The game's own decoder then resolves the
slot and renders the text verbatim.

### 8d. The mouse/keyboard wall → engine-level CLI pivot

Driving the game's UI with OS-synthesized input proved not reliably
automatable: synthetic MOUSE input (SetCursorPos+mouse_event / SendInput)
never reliably moved the menus — the cause was never pinned down
(screen-coordinate mapping vs the exe's own input handling), so treat it
as an automation failure, not a proven exe behavior — while injected
keyboard scan codes DID reach the mod's own keybinds (see §7). Any plan
needing synthetic input to navigate the UI was therefore unreliable.
That is what motivated the pivot to an engine-level CLI, which needs no
synthetic input at all.
This forced the pivot to a **named-pipe CLI that drives
the game through its own UFUNCTIONs** (`tools/CLI.md`, `ftm-cli`): post,
fetch, widget probes — all engine-level, no OS input.

### 8e. The MY MESSAGES UI wall

The list panel could not be opened from the mod, by any route tried:

- The MPMS widgets are **not pre-spawned** at runtime (`mpopen` scan:
  "panel not spawned"; `my_messages` returns `refreshed=0`).
- The open handler is a **Blueprint / input-action binding** (`IA_Multiplayer`
  → menu tab); no dump-visible UFunction to invoke directly.
- **`GetHUD` is absent from reflection** in this build — the HUD path to the
  widget tree does not exist.
- `StaticFindObjectByPath` resolves the CommonUI **layout** asset
  (`WBP_CommonUILayout_C` under the GameInstance) but not the unspawned
  panel instance — layout ≠ live widget.
- `DG_TestsFunctionLibrary::SimulateInputKey` is a **confirmed shipping
  stub**: invoking it returns rc=true with zero observable effect (no key
  event reaches the game; verified twice via the CLI `key`/`key2` commands).

Therefore visual verification of a posted message is human-only (pause →
Multiplayer → MY MESSAGES) or via the F9 self-test; the CLI can prove the
post/decode path but cannot screenshot the panel.

### 8f. Acceptance (shipped state)

- F9 self-test: inject → encode → decode round-trip passes; decoded text
  matches the injected text verbatim.
- **User-confirmed in-game (2026-12-24):** the free text "Hello, world!"
  posted through the mod rendered **verbatim** in MY MESSAGES (×3 rows from
  repeated posts), screenshot on file; post-path log lines
  (`[post] === post end: tierB=fail tierA=ok ===`) recorded the same run.
- Tier B (`DG.Debug.MPMS.PostMessage` via console exec) returns rc=false in
  shipping; **Tier A (`TryToPostMessage`) is the working path**, with B
  attempted first as a fallback trigger.

The shipped mod is `src/ue4ss/FreeTextMessages.cpp` (build-gated to Steam
build 27573955, 2026-12-24 exe: TimeDateStamp 0xc29d626e, SizeOfImage
0xd4e9000). User-facing documentation: `README.md`. Dev/test tooling:
`tools/CLI.md`.