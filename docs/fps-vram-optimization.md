# VRAM attribution & ranked optimization levers — Guns of Eschaton (RTX 3080 10 GB)

> **Provenance:** preserved verbatim from the fps-fix profiling session (December 2026,
> RTX 3080 10 GB) into the repo knowledgebase, because the fps-fix working directory
> (`D:/guns-of-eschaton/mods/fps-fix/`) is being cleaned up and this document exists in
> no git branch/commit. Related knowledge: `DIP-REPORT.md` + corrected `INVESTIGATION.md`
> live on git branch `fps-fix` @ fe1315f; `GPU-VRAM-LEVERS.md` (same branch) is this
> report's committed successor — it cites this report's §1.4 VRAM breakdown and §3
> ordering rule. The FreeTextMessages abandonment story (`INVESTIGATION.md`) lives on
> branch `freetext-messages` @ 62e24433.

Companion to `DIP-REPORT.md` (the sub-30fps dip cause). This covers the ~8.8 GB VRAM
question and every lever that touches dips, FPS, or VRAM. Same labeling convention:
**[OBSERVED]** (measured on this machine/build), **[INFERRED]** (reasoning from config +
engine behavior), **[UNVERIFIED]** (cannot be confirmed without runtime memory stats or
profiling that is currently blocked).

> **Runtime constraint that shapes every lever:** in this shipping build, UE4SS console /
> cvar writes are dead and `KismetSystemLibrary::ExecuteConsoleCommand` is a stub. The only
> proven programmatic cvar-write path is the **reverse-engineered `IConsoleVariable` direct
> call** (the GI-off mod does this; it needs a per-cvar RVA stamped per game build).
> `UFunction` calls work for settings (`SetDLSSMode`, `Set*Quality`) but UFunction *motion*
> is crash-unsafe. So any cvar-based lever needs RE/RVA work per build; UFunction setters
> are reachable now.

---

## 1. VRAM attribution — what is the ~8.8 GB?

### 1.1 Observed totals **[OBSERVED]**
| Config | VRAM (mean→peak) | Source |
|---|---|---|
| GI off + DLSS Quality (66.7%) | **8.76–8.83 → 9.05 GB** | harness run 204302, 202042 |
| High load / DLSS-off-equivalent (~75% scale) | **9.67 → 9.75 GB** | harness run 203847 |
| Card capacity | 10 GB | RTX 3080 |

The game runs **0.25–1.25 GB below the VRAM ceiling**. This single fact drives both the
dips and the FPS ceiling.

### 1.2 Texture budget — the dominant streaming consumer **[OBSERVED + INFERRED]**
- Texture pixel data on disk: **2,368 `.ubulk` files = 17.74 GB uncompressed (all mips)**
  (lower bound — filter catches "Texture"-path assets only). **[OBSERVED]** `ev_d9377bb1`
- Whole IoStore: **67,748 files, 62.75 GB uncompressed / 33.5 GB stored** (Oodle, unencrypted,
  IoStore v8). **[OBSERVED]** `ev_53684db8`
- The bundled `WindowsScalability.ini` sets **`r.VT.PoolSizeScale=0.5` at TextureQuality ≤ 2**,
  and the user runs TG=1 → the **VT (virtual-texture) pool — the texture VRAM budget — is
  HALVED**. **[OBSERVED]** (config) / **[INFERRED]** (it is the binding texture budget)

**Inference [INFERRED]:** 17.7 GB of texture data streams through a halved pool on a 10 GB
card. Textures are the largest and most streaming-pressured consumer; the halved pool is the
game's own low-TG "optimization," but on a VRAM-starved system it **trades VRAM for streaming
thrash** (the Regime B dips). The exact VT-pool size and the texture share of the 8.8 GB are
**[UNVERIFIED]** — `r.VT.PoolSize` / `r.VT.PoolSizeScale` are not exposed to mods and there
are no memory stats in the shipping build.

### 1.3 Non-texture consumers **[INFERRED]** (no runtime memory stats available)
Anchored on the config the user runs and engine behavior; per-category GB are estimates, not
measurements:
- **Lumen GI: OFF** (the GI-off mod). Was costing **~0.9 GB** **[OBSERVED]** (user's before/after:
  GI-on 8.4→9.5 GB vs GI-off 8.76 GB, and FPS 68→78). Lumen ray-tracing already off
  (`r.Lumen.HardwareRayTracing=0`, `sg.RayTracingQuality=0` in exe strings) — **[OBSERVED]**.
- **Render targets + post-process** at 2048×1152 output / DLSS-internal 1365×768: G-buffer,
  shadow maps, post chain, DLSS working buffers — roughly **a few hundred MB** **[INFERRED]**.
  `sg.PostProcessingQuality=1` already.
- **Shadow maps (VSM)**: `ShadowQuality=1`; `r.Shadow.Virtual.SMEMemoryScale` exists in the exe.
  VSM is a meaningful but not dominant consumer **[INFERRED]**.
- **Nanite**: geometry streaming; resident set depends on view **[INFERRED]**.
- **Frame buffers / present / DLSS**: ~100–200 MB **[INFERRED]**.

### 1.4 Best-effort breakdown of the 8.8 GB **[INFERRED — flagged, not measured]**
| Category | Est. GB | Confidence |
|---|---|---|
| Textures (VT pool, halved) | ~4–5 | INFERRED (largest, streaming-pressured) |
| Render targets + post + DLSS | ~1.5–2 | INFERRED |
| Shadow maps (VSM) | ~1–1.5 | INFERRED |
| Nanite geometry + streaming mips | ~1–1.5 | INFERRED |
| Engine/scene/other (audio, RT, present, heap) | ~1–1.5 | INFERRED |
| Lumen GI | ~0 (OFF; was ~0.9) | OBSERVED |

**This table is the honest limit of static analysis.** A definitive per-category split needs
runtime memory stats (`stat memory` — console dead) or a GPU Trace memory breakdown (capture
exists; replay currently hangs). Stated plainly: **the breakdown is inferred; the totals and
the texture/streaming pressure are observed.**

---

## 2. Ranked levers (dips + FPS + VRAM)

Ranked by **impact × reachability × no-visual-cost**. Every visual trade-off is flagged
(the user's standing decision: **no visual-quality degradation**).

### Tier 1 — attacks the dips, NO visual cost (needs RE/cvar work)
1. **Pre-warm the village-gate region** (World-Partition cells + textures + PSO prefetch ahead
   of arrival). Removes the first-visit load stall that *is* the dip. **Visual: none.**
   Reachability: WP-streaming cvars via the RE `IConsoleVariable` path, or a travel/trigger
   hook. **Best dip fix with zero visual cost**, but needs RE + per-build RVAs.
2. **PSO cache: pre-compile + persist.** The shader cache is **1.66 MB** (`DG_PCD3D_SM6.upipelinecache`,
   tiny for an SM6 game) → heavy runtime shader compilation = CPU stalls (Regime A). Forcing
   cache build/warm-ahead removes compile hitches. **Visual: none.** Reachability: `DG.PSOCache*`
   cvars (RE path) + investigate why the cache is so small. **Strong Regime A fix.**
3. **Async / multithreaded loading, smaller or prefetched cells.** Reduces per-frame hitch size.
   **Visual: none.** Reachability: engine streaming cvars (RE path); deeper cook-side changes are
   authorized ("deeper game modification") but heavier.

### Tier 2 — attacks dips/VRAM with a TRADE-OFF (flag it)
4. **Restore the VT pool / texture quality** (`sg.TextureQuality 3` and/or `r.VT.PoolSizeScale=1`).
   Fewer texture streaming misses → **fewer dips** (esp. Regime B). **Visual: none-to-positive**
   (sharper textures). **VRAM: NEGATIVE — increases texture VRAM on an already-starved 10 GB
   card → can worsen Regime B eviction.** Reachability: `SetTextureQuality` UFunction (reachable
   now); `r.VT.PoolSizeScale` via RE path. **This is the central trade-off: the dips are partly
   caused by the same pool-halving that saves VRAM. Fixing dips this way spends the VRAM you
   don't have — unless the VRAM floor is reduced first (Tier 3).**
5. **Increase streaming pool** (`r.Streaming.PoolSize`). Fewer hitches, **more VRAM**. Same
   trade-off as #4. RE path.
6. **Shadow quality / VSM reduction.** Already at `ShadowQuality=1` (low) → **little headroom**
   without going below the intended floor; further cuts degrade shadows (visual). No UFunction
   setter for `r.Shadow.Virtual.Enable`. **Not recommended** (low headroom + visual cost).

### Tier 3 — reduce the VRAM floor (so Tier 1/2 have headroom)
7. **GI off — DONE.** Saved ~0.9 GB, +10 FPS. Visual: flatter lighting (user accepted).
8. **Deeper asset/scene optimization** (authorized "deeper game modification"): texture format/
   mip optimization, render-target reduction, Nanite/streaming tuning. **Visual: neutral if done
   well** (optimize, don't degrade). Heavy engineering; the real path to a lower VRAM floor on
   10 GB. Needs profiling to target.

### Tier 4 — frame pacing (done / marginal)
9. **Vsync off (DONE), single 120 FPS cap (DONE).** Reflex off (could enable for pacing, no
   visual cost). Marginal now.

### Excluded by user decision **[flagged, not a recommendation]**
- **DLSS Balanced / Performance** (kDlssMode 5/6): the biggest FPS+VRAM lever, but the user
  **permanently excluded** resolution/DLSS-mode degradation (`kDlssMode=-1` PERMANENT).
- **Further `sg.*` reductions**: the game is already at the low preset (most `sg.*=1`); going
  lower degrades visuals and has little headroom.

### Combat/horde dips (scope note)
Not reproduced in available data (the harness pawn walked and died in a chasm before combat).
Best attribution **[INFERRED]**: combat/horde = entity/effect GPU+CPU load on top of the same
streaming pressure; the user's "14–16 fps DLSS-off" suggests GPU-bound there. The same
Tier-1 streaming/PSO levers help; a horde may additionally need entity/effect optimization
(Tier 3). **Labeled not-measured** — reproduce a horde encounter to confirm (see DIP-REPORT §6).

---

## 3. Strategic summary
- The game is **VRAM-starved (8.8–9.7 of 10 GB)**; that is the root of both the dips and the
  FPS ceiling. GI-off already moved the user from GPU-thrash (Regime B) to a shorter CPU-stall
  (Regime A) but did not remove the dip.
- **The visible settings are exhausted** (low preset already). The remaining wins are:
  **(a) hidden engine cvars** — streaming pool, PSO cache, WP prefetch — which have **no visual
  cost but need the RE `IConsoleVariable` write path + per-build RVAs**; and **(b) deeper
  game/asset modification** to lower the VRAM floor (authorized, heavier).
- **The central trade-off:** the dips are partly caused by the VT-pool halving that saves VRAM.
  Restoring the pool fixes dips but spends scarce VRAM. **Order matters: lower the VRAM floor
  first (Tier 3), then restore the pool / pre-warm (Tier 1/2).**
- **Recommended first implementation targets** (no visual cost, dip-focused): **PSO cache warm
  + gate-area pre-warm (Tier 1 #1–2)**, then a VRAM-floor reduction pass (Tier 3 #8) to create
  headroom, then reassess the pool (Tier 2 #4).

## 4. What would firm this up (currently blocked)
- **Per-category VRAM**: GPU Trace memory breakdown on the existing `.ngfx-capture` (replay
  currently hangs — needs a working replay config) or `stat memory` (console dead).
- **Exact dip mechanism (CPU vs GPU function)**: nsys CPU (needs elevation) + GPU Trace at the
  dip instant (attach works).
- **VT pool size**: `r.VT.PoolSize` is not exposed to mods; would need the RE cvar-read path.