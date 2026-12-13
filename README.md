# Dump Diver

Freeze, hang, and crash diagnostic tool for **Skyrim SE/AE/VR** (SKSE), **Fallout 4** (F4SE), and **Starfield** (SFSE).

Dump Diver combines a lightweight script extender plugin (`DumpDiver.dll`), an out-of-process watchdog and analyzer (`DumpDiverHelper.exe`), and a Windows Error Reporting runtime exception module (`DumpDiverWer.dll`) to detect freezes, endless loading screens, deadlocks, hidden dialogs, truncated archives, and crashes — writing plain-English `.txt` and structured `.json` reports plus optional `.dmp` minidumps.

## Supported Games
- **Skyrim Special Edition / Anniversary Edition / VR** (`DumpDiverSkyrim`, `DumpDiverHelperSkyrim`, `DumpDiverWerSkyrim`)
- **Fallout 4** (`DumpDiverFallout4`, `DumpDiverHelperFallout4`, `DumpDiverWerFallout4`)
- **Starfield** (`DumpDiverStarfield`, `DumpDiverHelperStarfield`, `DumpDiverWerStarfield`) — includes bundled symbol tables (`1.16.236` and `1.16.244`), Creation Engine 2 lock/stream/record inspection, BA2 v2/v3 validation, and Starfield crash/freeze analysis.

## Building & Testing

Requires CMake 3.24+ and MSVC (Visual Studio 2022, C++20, x64):

```powershell
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Release archives:
```powershell
cmake --build build --config Release --target package_skyrim package_fallout4 package_starfield
```

## License

All source code in this repository is licensed under the [MIT License](LICENSE).

### Third-Party Notices
- `dist/GameNames/skyrim/SkyrimSE-1.7.104.ddnames` incorporates function names derived from [skyrim-rs](https://github.com/TwistedModding/skyrim-rs) (commit `7d6345a`), used under the MPL-2.0 license.
- `src/helper/art/prompt-skyrim.png` and `src/helper/art/prompt-starfield.png` are in-game screenshot artwork assets for the popup prompts.
