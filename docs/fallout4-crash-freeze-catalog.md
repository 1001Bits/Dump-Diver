# Confirmed Fixed Fallout 4 Crash & Freeze Catalog

Catalog of confirmed Fallout 4 crash and freeze classes used to train and verify `Dump Diver` (Fallout 4 OG `1.10.163`, NG `1.10.984`, AE `1.11.240`) alongside existing crash loggers (`Buffout 4`, `Buffout 4 NG`, `Buffout 4 Redux`, `Addictol Crash Logger`, `Trainwreck`).

## Sources
- **16 real local Fallout 4 crash logs** (`Documents\My Games\Fallout4\F4SE\crash-*.log`, `1.10.163` + `1.11.240` under `Buffout 4 v1.38.3/1.38.4` and `Addictol Crash Logger v1.5.0`).
- **3 real local Fallout 4 OG `1.10.163` `.ddsnap` lab captures** (`real-fo4og-taskspin`, `real-fo4og-dialog`, `real-fo4og-loading`).
- **2 real fixed Fallout 4 freezes tested previously** (`LooksMenu 1.6.19`, `Addictol 1.2`).
- **Direct binary verification of `Fallout4.exe 1.10.163` and `Fallout4.exe 1.11.240`** (`BSResource::LooseFileStream` shift from `+0x10`/`HANDLE +0x30` in `1.10.163` to `+0x08`/`HANDLE +0x28` in `1.11.240`; `BSReadWriteLock::LockForRead`/`LockForWrite` RVAs `0x1B10930`/`0x1B109B0` in `1.10.163` and `0x1659400`/`0x1659480` in `1.11.240`).
- **Public confirmed fixed Fallout 4 reports:** Buffout 4 / Buffout 4 NG / CLASSIC Crash Log Auto Scanner, Weapon Debris Crash Fix, X-Cell, Previsibines Repair Pack (PRP), High FPS Physics Fix, LooksMenu, RobCo Patcher, and Bethesda patch notes.

---

## Confirmed Crash & Freeze Classes

| # | Class | Signature / Evidence | Expected Dump Diver Verdict & Guidance |
|---|---|---|---|
| 1 | **NVIDIA Weapon Debris (`flexRelease_x64.dll`) crash** | AV in `flexRelease_x64.dll` / `flexExtRelease_x64.dll` / `cudart64_*.dll` on RTX GPUs during gunfire/particles | `crash`, no mod blamed, explicit advice to disable Weapon Debris or install Weapon Debris Crash Fix |
| 2 | **F4SE DLL plugin crash (`F4FS.dll`, `f4ee.dll`, etc.)** | AV in plugin DLL (e.g. local `crash-2026-11-26-02-47-37.log` `F4FS.dll+04C7B91`) | `crash`, names exact plugin DLL (`Medium`) |
| 3 | **ENB / ReShade / DXVK proxy `d3d11.dll` crash** | AV in game-directory `d3d11.dll` (`0x180000000`, e.g. local `crash-2026-12-05-10-05-40.log`) | `crash`, classifies as `graphics-injector`, names proxy `d3d11.dll` (`Medium`) |
| 4 | **NVIDIA / AMD D3D11 driver crash (`nvwgf2umx.dll`)** | AV in `nvwgf2umx.dll` / `atidxx64.dll` (e.g. local `crash-2026-11-25-14-05-13.log` `nvwgf2umx.dll+04316C9`) | `crash`, no mod blamed, graphics driver & VRAM/overlay advice |
| 5 | **Precombine / Previs rendering crash** | AV in `Fallout4.exe` with `BSMultiStreamInstanceTriShape` / `TESObjectCELL` / `precombined geometry thread` (e.g. local `crash-2026-12-08-21-41-33.log`) | `crash`, lists `TESObjectCELL`/`TESWorldSpace` records, advises checking precombine/PRP mods |
| 6 | **Scaleform / UI texture crash (`BSScaleformTextureManager`)** | AV reading null pointer in `Fallout4.exe` during UI/movie cleanup (e.g. local `crash-2026-12-09-07-20-32.log`) | `crash`, names `BSScaleformTextureManager` / `Main` objects on stack, no innocent DLL blamed |
| 7 | **Null / invalid function pointer jump (`RIP < 0x10000`)** | AV executing `0x0` or small address from F4SE plugin or corrupted vtable | `crash`, `[RSP]` unwind recovery names direct caller frame |
| 8 | **Truncated Fallout 4 `.ba2` archive (`v1` OG / `v7`/`v8` NG/AE)** | Loader thread loops reading past EOF via `BSResource::LooseFileStream` (`+0x10/+0x30` OG, `+0x08/+0x28` NG/AE) | `archive_cut_short`, names `.ba2` archive, mod folder, and first cut-off file |
| 9 | **F4SE task spin (`F4seTask` virtual destructor ABI)** | Plugin queues F4SE task (`AddTask`/`AddUITask`) that loops in plugin or game code | `main_thread_loop_in_plugin` / `main_thread_loop_in_game`, names queuing F4SE DLL |
| 10 | **Engine lock wait (`BSReadWriteLock` / `BSSpinLock`)** | Main thread waits (`Sleep(1)` + `RDI` lock) on lock held by plugin worker thread | `engine_lock_wait`, names holding F4SE DLL |
| 11 | **Engine lock left held on exit / `kGameDataReady`** | Plugin acquires engine lock in message handler or exiting thread and never releases it | `lock_left_held`, names offending F4SE DLL (`High`) |
| 12 | **Overwritten lock in freed memory** | Thread waits in `BSReadWriteLock::LockForRead`/`LockForWrite` on float/reused memory | `lock_in_freed_memory`, traces stale pointer holders if present |
| 13 | **Hidden message box behind fullscreen Fallout 4** | Plugin displays Win32 `#32770` dialog behind fullscreen window | `hidden_dialog`, names plugin (`High`) |
| 14 | **Windows deadlock (WCT)** | Main thread & plugin worker hold circular locks | `deadlock`, names plugin (`High`) |
| 15 | **Endless loading screen (`LoadingMenu` vtable slot 4)** | `LoadingMenu` stays open past adaptive limit while loader thread stalls | `endless_loading`, names stuck plugin/record or reports no suspect cleanly |
| 16 | **OG (`msvcr110.dll`) vs NG/AE (`ucrtbase.dll`) CRT aborts & WER `__fastfail`** | `abort()`, `_purecall`, invalid parameter, heap corruption, stack overflow, `__fastfail` | `crash`, captures via CRT chaining / VEH / `DumpDiverWer.dll` |
| 17 | **Crash logger coexistence (`Buffout4.dll`, `Buffout4_NG.dll`, `Buffout4Redux.dll`, `AddictolCrashLogger.dll`, `Trainwreck.dll`)** | Crash logger installed alongside Dump Diver; crash occurs or logger suspends threads while dumping | Both Dump Diver and the crash logger write their reports; thread suspension by logger is never misreported as a freeze |
| 18 | **Bink video (`bink2w64.dll`) / Audio (`XAudio2`) / Havok physics crash** | Crash in `bink2w64.dll` or `physics (Havok)` / `audio thread` without mod DLL on stack | `crash`, subsystem-specific advice, no false mod blame |
