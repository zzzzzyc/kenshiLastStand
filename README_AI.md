# LastStand — Developer & AI Agent Technical Reference

> This file documents the internal architecture, RE_Kenshi / `KenshiLib 0.5.0` ABI constraints, all active hooks, dual-clock timeline, build/verification pipeline, and engineering compromises for `LastStandPlugin`. For end-user / player documentation, see [README.md](README.md).

---

## 1. Repository Layout & Assets

```text
LastStandPlugin/
├── .gitignore                 # Excludes build/, *.dll, intermediate objects, IDE cache
├── LastStand.sln
├── LastStand.vcxproj          # VS2010 (PlatformToolset v100, x64)
├── build.ps1                  # Reproducible command-line MSVC 2010 v100 x64 build script
├── README.md                  # Player-facing documentation (no code/ABI internals)
├── README_AI.md               # This file (technical reference for developers & AI agents)
├── assets_orig/               # Original 640x360 PNG artwork backups
│   ├── laststand1.png
│   ├── laststand2.png
│   └── laststand3.png
├── src/
│   ├── LastStand.cpp          # 9 KenshiLib hooks, probability/cooldown, recovery, camera, buffs, INI
│   ├── LastStandAudio.h/.cpp  # Wwise RTPC ducking + isolated WASAPI / waveOut mixer + mmio WAV loader
│   └── LastStandOverlay.h/.cpp# GDI+ PNG loader + MyGUI native Fade layer blackout/jitter overlay
└── mod/
    └── LastStand/             # Ready-to-deploy Kenshi mod directory (copy to Kenshi\mods\LastStand)
        ├── LastStand.dll      # Compiled x64 plugin DLL (gitignored)
        ├── LastStand.mod      # Minimal 46-byte empty FCS mod header so Kenshi registers the mod
        ├── LastStand.ini      # Hot-reloaded runtime configuration (16 keys)
        ├── RE_Kenshi.json     # Registers "LastStand.dll" plugin entry for RE_Kenshi
        └── assets/
            ├── laststand1.png # Pre-baked 1280x720 (2x Lanczos + UnsharpMask r=1.5, 165%, thr=14)
            ├── laststand2.png
            ├── laststand3.png
            ├── observerlaugh.wav
            ├── laststandheartbeat.wav
            └── laststanddrone.wav
```

---

## 2. Build Toolchain & ABI Constraints

### Compiler & Target Environment
* **Must compile with MSVC 2010 (`v100`, x64)** because `Kenshi_x64.exe`, `KenshiLib.dll`, and `MyGUIEngine_x64.dll` use the VC10 (`MSVCR100.dll` / `MSVCP100.dll`) C++ ABI (`std::string` layout, `lektor`, member pointers, etc.).
* **Strict C++03 only**: Do **not** use C++11+ features (`nullptr`, `constexpr`, `override`, `auto`, range-based `for`, `<thread>`, `<mutex>`, `<chrono>`, `<random>`, `std::to_string`, lambdas).
* Build script: `C:\Users\zzzzz\Desktop\temp\LastStandPlugin\build.ps1`
  * Compiler invocation loads `C:\Users\zzzzz\Documents\Codex\2026-10-26\hua-3\work\toolchain\env-v100.ps1`.
  * Includes `KenshiLib\Include` and `boost_1_60_0`.
  * Prepends `work\KenshiLib\Libraries\mygui` ahead of `work\deps\KenshiLib\Libraries` (see Pitfall #2).
  * Links `KenshiLib.lib MyGUIEngine_x64.lib user32.lib ole32.lib winmm.lib gdiplus.lib`.

### Entry Point & Export Mangling
* RE_Kenshi loads plugins via `GetProcAddress(hMod, "?startPlugin@@YAXXZ")` (C++ mangled name).
* Therefore `__declspec(dllexport) void startPlugin()` **must NOT** be marked `extern "C"`.

### Mandatory Post-Build PE Import Verification
Because the local `.lib` import library is slightly newer than the released `RE_Kenshi 0.3.5` (`KenshiLib 0.5.0`) binary shipped to Steam/Workshop users, **every build must be verified** via `pefile` against the installed game DLLs (`C:\Program Files (x86)\Steam\steamapps\common\Kenshi\KenshiLib.dll` and `MyGUIEngine_x64.dll`):
* Machine must be `0x8664` (`AMD64`).
* Export `?startPlugin@@YAXXZ` must exist.
* Missing imports against both `KenshiLib.dll` and `MyGUIEngine_x64.dll` must be **0**.

---

## 3. Hook Inventory (`LastStand.cpp`)

All 9 hooks are registered in `startPlugin()` via the templated helper `InstallHook(target, hook, orig, name)` using `KenshiLib::GetRealAddress(...)` and `KenshiLib::AddHook(...)`.

| # | Engine Target | Hook Function | Role & Key Details |
| --- | --- | --- | --- |
| 1 | `Character::declareDead` | `Character_declareDead_hook` | Intercepts death for `IsInCurrentPlayerSquad(thisptr)` (`isPlayerCharacter()` + `ou->player->getCurrentPlatoon()` match). Runs once-per-save `g_lastStandUsed` (`std::set<hand, HandLess>`) check, cutscene overlap guard, real-time global cooldown, probability roll, HP/bleed/blood/KO recovery, temporary toughness delta, audio duck + initial WAVs, and flags `g_cutscenePendingStart`. |
| 2 | `MedicalSystemAccessor::applyDamage` | `MedicalSystem_applyDamage_hook` | Primary 5-arg combat damage entry (exposed via subclass accessor). Scales `cut`, `blunt`, `pierce`, `extraStun` by `GetArmorBuffScale(thisptr->me)` (`1 / (1 + armorBonus)`). Uses TLS re-entrancy guard `t_inMedicalApplyDamage` around original call. |
| 3 | `MedicalSystem::HealthPartStatus::applyDamage` | `HealthPartStatus_applyDamage_hook` | Fallback damage scaling for non-`MedicalSystem::applyDamage` paths; skips scaling whenever `t_inMedicalApplyDamage != 0` to prevent double reduction. |
| 4 | `CharStatsAccessor::calculateMaxRunSpeed` | `CharStats_calculateMaxRunSpeed_hook` | Multiplies `thisptr->moveSpeed` by `GetSpeedBuffMult(thisptr->me)` (`1 + speedBonusMult * (remaining / maxDuration)`). Also invoked explicitly per-frame on main thread while unpaused so speed visibly decays smoothly. |
| 5 | `MedicalSystem::getMovementSpeedInjuryMultiplier` | `MedicalSystem_getMoveInjuryMult_hook` | Floors the returned movement multiplier to `>= 1.0f` while `entry.remainingSec > 0.0f` so raising injured legs only to 50 HP doesn't cripple the speed buff. |
| 6 | `CharStats::dexterityActual` | `CharStats_dexterityActual_hook` | Adds `GetBurstDexBonus(thisptr->me)` while `entry.burstRemainingSec > 0.0f`. |
| 7 | `CharStats::getStat` | `CharStats_getStat_hook` | When `!unmodified && what == STAT_DEXTERITY`, adds `GetBurstDexBonus(thisptr->me)` so UI and melee attack/block speed calculations reflect temporary Dexterity. (**Must NOT** modify `STAT_TOUGHNESS`, which is applied directly to `_toughness`.) |
| 8 | `GameWorld::_NV_mainLoop_GPUSensitiveStuff` | `GameWorld_mainLoop_hook` | Main/render thread loop. Updates wall-clock cutscene timeline (pause, camera focus/follow/select, drone playback, 1x unpause, overlay update) and game-time-scaled `g_buffRemaining` (`remainingSec` and `burstRemainingSec`, reverting `_toughness` and recalculating stats on burst expiry). |
| 9 | `GameWorld::_clearAndDestroyGameWorldStuff` | `GameWorld_clearWorld_hook` | Fires on save load / new game / exit to menu. Reverts any still-active `appliedToughDelta` on valid handles, clears `g_lastStandUsed`, `g_buffRemaining`, cooldown & focus flags, stops overlay, and cancels audio ducking. |

---

## 4. Dual-Clock Timeline & Subsystem Architecture

The mod intentionally separates **real wall-clock time** (`QueryPerformanceCounter`) from **simulation game time** (`realDt * world->getFrameSpeedMultiplier()` while `!world->isPaused()`):
* **Cutscene, audio ducking, global cooldown**: Wall-clock (`QPC`), because gameplay is paused during `[0.0s, 6.7s]`.
* **25s armor/speed buffs & 3s Dexterity/Toughness burst**: Game-time (`gameDt`), so pause does **not** burn buff/burst duration, and faster game speeds scale remaining buff duration proportionally.

| Time | Clock | Audio (`LastStandAudio`) | Visual & Camera (`LastStandOverlay` + `LastStand.cpp`) | Gameplay & Buffs |
| --- | --- | --- | --- | --- |
| **t = 0.0s** (trigger frame in `declareDead`) | Wall | Snapshots 6 Kenshi user volume options; drops 6 Wwise RTPCs & isolated mixer gain to **10%** (`K_VOLUME_FADE_MIN = 0.10f`); starts `observerlaugh.wav` + `laststandheartbeat.wav`. | Flags `g_cutscenePendingStart = 1` + `g_pendingFocusHandle`. | Checks cooldown & probability roll; sets `g_lastStandUsed`; raises parts < 50 HP to 50 (preserving > 50 HP, pushing cut damage right of 50, bandaging 90% unbandaged cut dmg, scaling bleed x0.1, filling blood, `knockoutForceTimer(0.1f)`); adds `BurstToughnessBonus` to `_toughness` & creates `BuffEntry`. |
| **Main loop immediately after trigger** | Wall | — | Pauses game (`PauseGameMainThread`), selects character (`_selectPlayerCharacter`), focuses close-up (`focusCameraOnObject`), locks camera follow (`followObject`), shows opaque black `"WhiteSkin"` on `"Fade"` layer. | Frozen (`world->isPaused()`). |
| **0.0s .. 2.0s** | Wall | RTPCs (`smooth`) and PCM gain (`smooth^2`) ramp along `K_VOLUME_FADE_DURATION = 6.7s` Smoothstep S-curve. | Solid pure black (`blackWidget` alpha `1.0`), `frameWidget` hidden — hides any distant camera/chunk transition cleanly. | Frozen. |
| **t = 2.0s** | Wall | Starts `laststanddrone.wav` (`voices[2]`). | Enables `frameWidget` over `blackWidget`, begins 8 FPS frame cycling (`laststand1~3.png`). | Frozen. |
| **2.0s .. 3.0s** | Wall | Volume continues S-curve recovery. | Artwork smoothstep fades in `0.0 -> 1.0` alpha over opaque black backdrop; per-frame RGB multiplier `[0.96, 1.04]` & bias `[-1.5, +1.5]`. | Frozen. |
| **3.0s .. 6.7s** | Wall | Volume finishes ramping to 100%. | `blackWidget` hidden (`frameWidget` alpha `1.0`) so subsequent fade-out is single-pass with no black seam; 8 FPS jitter continues. | Frozen. |
| **t = 6.7s** | Wall -> Game starts | Wwise RTPCs restored to 100%, `duckingActive = false`, mixer gain at `1.0`. | Stops uploading new frames (freezes on active frame & RGB tint). Unpauses and sets **1x speed** (`UnpauseAndSet1xMainThread`). | Simulation resumes at 1x speed; `burstRemainingSec` (3.0s) and `remainingSec` (25.0s) begin counting down. |
| **6.7s .. 9.7s** | Game (3.0s) | Normal audio. | Overlay linearly dissolves `1.0 -> 0.0` (`6.7s .. 10.7s`). | Active `BurstDexterityBonus` (+150) & `BurstToughnessBonus` (+150). At `burstRemainingSec <= 0`, reverts `appliedToughDelta`, clears Dex hook bonus, calls `_NV__recalculateStats()`. |
| **t = 10.7s** | Wall | Idle. | `Stop()` hides overlay widgets cleanly. | Main 25s decaying armor/speed buff continues until `remainingSec <= 0`. |

### Probability & Global Cooldown Formula (`Character_declareDead_hook`)
1. `standingCount = CountStandingSquadMembers(ch)` iterates `ActivePlatoon` (`ap->getNumThings()` / `ap->getThing(i)`). Dying `thisptr` is counted as standing (index 1 when last standing); dead or unconscious teammates are excluded. Clamped `>= 1`.
2. **Global cooldown**: Skipped if `AlwaysTrigger=1` or `(LastMemberIgnoresCooldown && standingCount <= 1)`. Otherwise skips trigger if `elapsed(g_lastTriggerQpc) < GlobalCooldownSec`.
3. **Probability**:
   * Reads `skill01 = Clamp(stats->getOverallSkillLevel_0_100(), 0, 100) / 100.0f`.
   * `standingCount <= 1` -> `100%`.
   * `1 < standingCount <= FinalSurvivorsThreshold` -> `progress = (thresh - standingCount) / (thresh - 1)` -> `floor = FinalSurvivorsStartPercent + (100 - FinalSurvivorsStartPercent) * progress` -> `chance = Clamp(floor + FinalSurvivorsSkillBonusPercent * skill01, 0, 100)`.
   * `standingCount > FinalSurvivorsThreshold` -> `chance = BaseChanceMinPercent + (BaseChanceMaxPercent - BaseChanceMinPercent) * skill01`.

### Audio Engine Details (`LastStandAudio.cpp`)
* Uses **WinMM** (`mmioOpenA`, `mmioDescend`, `mmioRead`, `mmioAscend`, `mmioClose`) for WAV chunk loading (supports 8/16/24-bit PCM, 32-bit float, and `WAVE_FORMAT_EXTENSIBLE`, mono/stereo).
* Dedicated audio thread runs **WASAPI shared mode** under isolated session GUID `K_LASTSTAND_AUDIO_SESSION_GUID` (`{7B49E3C2-...}`), dynamically resampling clips in `MixFrames`, with automatic `waveOut` fallback if WASAPI init fails.
* Ducks Kenshi via `GetModuleHandleA(NULL)` -> `GetProcAddress("?SetRTPCValue@SoundEngine@AK@@...")` across all 6 RTPCs: `User_Volume_Music`, `User_Volume_Ambient_SFX`, `Footstep_Volume`, `User_Volume_SFX`, `User_Volume_VO`, `User_Volume_UI`.

---

## 5. Pitfalls, Gotchas & Deliberate Compromises

### 1. Pause / 1x Speed Button-Click Compromise (`KenshiLib 0.5.0` vs newer headers)
* **Issue**: GitHub `KenshiLib` headers declare `GameWorld::userPause`, `GameWorld::togglePause`, and `GameWorld::setGameSpeed`, but the compiled `KenshiLib.dll` (`0.5.0`) distributed with official **RE_Kenshi 0.3.5** does **not** export them (nor `resetGame`, `setLimb`, `updatePortraitGUIState`, `validateHealthValues`, `updateDerivedHealths`).
* **Solution**: To guarantee 0 missing imports without fragile signature scanning or RVA hardcoding, `PauseGameMainThread` and `UnpauseAndSet1xMainThread` resolve MyGUI `TimeSpeedButton1` / `TimeSpeedButton2` (via `gui->mainbar->speedButtons` or widget suffix search) and invoke `btn->eventMouseButtonClick(btn)`. This executes Kenshi's native `MainBarGUI::changeSpeed`, keeping HUD highlights, simulation threads, and RE_Kenshi custom speeds synchronized (falling back to writing `world->paused` and `world->frameSpeedMult` only if widgets are absent).

### 2. `MyGUIEngine_x64.lib` 132-byte Git LFS Stub
* **Issue**: `work\deps\KenshiLib\Libraries\MyGUIEngine_x64.lib` is an unresolved 132-byte Git LFS pointer stub.
* **Solution**: `build.ps1` prepends `work\KenshiLib\Libraries\mygui` (where the real 1.46 MB `MyGUIEngine_x64.lib` lives) before `work\deps\KenshiLib\Libraries`.

### 3. `Ogre::Vector3(float, float, float)` Linker Error (`LNK2001`)
* **Issue**: Linking without `OgreMain_x64.lib` fails on `__imp_??0Vector3@Ogre@@QEAA@MMM@Z` when constructing `Ogre::Vector3(0, 1.5f, 0)` directly, because MSVC marks `_OgreExport` class constructors as `__declspec(dllimport)`.
* **Solution**: `LastStand.cpp` constructs a `struct RawVec3 { float x, y, z; }` checked at compile time against `sizeof(Ogre::Vector3)` and casts it for `CameraClass::focusCameraOnObject` — keeping `OgreMain_x64.dll` off the plugin import table completely.

### 4. WASAPI `ISimpleAudioVolume` Does NOT Duck Kenshi
* **Issue**: Windows WASAPI per-session ducking on the game's audio session fails to attenuate Kenshi's Wwise output reliably.
* **Solution**: Direct `AK::SoundEngine::SetRTPCValue` calls on Kenshi's 6 Wwise bus RTPCs resolved from `kenshi_x64.exe`'s export table, scaled by `options->*Volume * 100.0f` and ramped on the main loop alongside the isolated WASAPI mixer's `targetFadeGain`.

### 5. Armor Buff Must Hook 5-arg `MedicalSystem::applyDamage`, Not Just `HealthPartStatus::applyDamage`
* **Issue**: Melee combat damage routes through `protected` 5-arg `MedicalSystem::applyDamage(HealthPartStatus*, const Damages&, ...)`, which internally invokes `HealthPartStatus::applyDamage`. Hooking only the 1-arg `HealthPartStatus::applyDamage` failed to scale combat hits properly (and hooking both without a guard double-scales).
* **Solution**: Expose protected `MedicalSystem::applyDamage` via `MedicalSystemAccessor`, hook both, and guard with thread-local `t_inMedicalApplyDamage`.

### 6. `<gdiplus.h>` vs `#define NOMINMAX` in Windows SDK 7.1
* **Issue**: Windows SDK 7.1 `GdiplusTypes.h` uses unqualified `min`/`max`, breaking compilation if `NOMINMAX` is defined before `#include <gdiplus.h>`, and requires `<objidl.h>` before `<gdiplus.h>`.
* **Solution**: `LastStandOverlay.cpp` omits `NOMINMAX`, includes `<Windows.h>`, `<objidl.h>`, `<algorithm>`, then `<gdiplus.h>`.

### 7. Native Layer & Single-Pass Dissolve for Overlay
* **Issue**: Creating custom `2x2` textures or fading both a black backdrop widget and an image widget at `6.7s` causes ugly double-alpha bleed-through of the live world at semi-transparency.
* **Solution**: Use Kenshi's native `"Fade"` layer and built-in `"WhiteSkin"` tinted black; keep `blackWidget` opaque behind `frameWidget` only during `0.0s .. 3.0s`, hide `blackWidget` once artwork reaches `1.0` alpha at `3.0s`, and cover-fill `frameWidget` so `6.7s .. 10.7s` fades out in one clean pass.

### 8. Abandoned Features (Do Not Re-introduce Without Explicit Request)
* **Severed Leg Restoration / Prosthetic Auto-Equip**: `MedicalSystem::amputate` sets `_maxHealth = 5.0f` and swaps skeletal meshes; reverting `_amputated` left `5 max HP` / invisible leg mesh, and synthetic prosthetics were brittle. Limb restoration was intentionally removed.
* **In-Game Settings UI (`OptionsWindow` / `RE_Kenshi` Tab)**: Official `RE_Kenshi.dll` exports only `dllStartPlugin` (no C++ `PluginSettings` API), and raw MyGUI `OptionsWindow` hook/injection caused layout clutter. Removed in favor of hot-reloaded `LastStand.ini`.

### 9. File Locks During Deployment
* While `kenshi_x64.exe` is running, `mods\LastStand\LastStand.dll` is memory-mapped and locked by Windows. Close Kenshi before copying a freshly built DLL.
