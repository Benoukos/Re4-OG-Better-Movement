# RE4 OG Aim Walk / TPS

Gameplay plugin for **Resident Evil 4 (2005), Steam Ultimate HD Edition**.

## Current status

- x86 plugin builds (MinGW and MSVC x86).
- Supports Steam UHD `bio4.exe` timestamp `0x5A6192E5` only (checked at load time).
- Writes `RE4OGAimWalk.log` (plugin/hook status) and `re4bettermovement-loader.log` (loader status) beside the DLLs.
- Free camera orbit is enabled by default outside AIM/KNIFE (toggle in F1). Vertical pitch is clamped (default ±45°).
- AIM/KNIFE use the game's original camera/aiming/pose path; plugin adds aim-walk movement with no custom AIM/KNIFE camera handoff.
- Known limitation: aim/knife movement changes position but does not add a lower-body walk animation (legs can look planted while aiming).

## Controls and settings

- **F1** opens/closes the settings window (aim/knife speed, camera sensitivity, vertical pitch limit, toggles). While open, cursor is unlocked and Leon input dispatch is paused; **F1** or **Esc** closes. Settings save to `RE4OGAimWalk.ini` beside the plugin.
- Outside AIM/KNIFE: mouse orbits the game's camera around Leon (yaw + pitch). WASD movement is camera-relative and uses the game's native walk/run animation.
- AIM/KNIFE: native aim/knife camera and controls; mouse aiming uses the game's native input and camera behavior. Aim/knife movement reads physical WASD so mouse aim doesn't interrupt direction.
- The game's 180° quick-turn routine is suppressed for Leon.

## Plugin loader (standalone + other mods)

The build produces a `dinput8.dll` loader/proxy. It forwards the 6 DirectInput8 exports to the real `dinput8.dll` (or to a chained mod DLL), then loads the movement plugin. This makes it usable both standalone and alongside other mods that also occupy `dinput8.dll` (for example the Co-op mod).

Loader behavior:
- Forward target (first match wins): `RE4CoopDinput8.dll`, `dinput8_original.dll`, `dinput8_o.dll`, `dinput8ori.dll`, `dinput8Hooked.dll`, `dinput8_chain.dll`, otherwise the system `dinput8.dll`.
- Plugin load (first match in game folder): `re4bettermovement.dll`, `RE4OGAimWalk.asi`, `re4bettermovement.asi`.
- Also loads any `*.asi` / `*.dll` from a `plugins\` folder next to `bio4.exe` (generic loader use).

### Standalone install
Extract the Standalone ZIP and copy the contents of Bin32 into the game folder containing bio4.exe. If another mod uses dinput8.dll, keep that loader and check its ASI support first.

### With RE4 Co-op mod

Install the third-party CO-OP mod first, then extract the COOP release and run
`install-coop.ps1`. The installer preserves its existing `dinput8.dll` as
`RE4CoopDinput8.dll` and installs the movement loader and plugin. Run
`uninstall-coop.ps1` with the game closed to restore it.

**Disclaimer:** The RE4 CO-OP mod is a third-party project. It is not owned,
developed, or maintained by Benoukos. This package provides movement compatibility
files only. Obtain CO-OP separately from its original authors.
### With other dinput8-based mods
Rename the other mod's `dinput8.dll` to `dinput8_original.dll` (or another supported chain name), then place this project's `dinput8.dll` + `re4bettermovement.dll` in `Bin32`. The loader will forward to the renamed DLL and still load the movement plugin.

## Build

Requires CMake and an x86 Windows C/C++ toolchain. MinHook is vendored under `third_party/minhook` (BSD-2-Clause).

With Visual Studio 2022 (x86):

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A Win32
cmake --build build --config Release
```

With MinGW-w64 (x86):

```powershell
cmake -S . -B build-mingw -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build-mingw
```

Outputs:
- `RE4OGAimWalk.asi` - plugin module (exports `InitializeASI`; also usable by ASI loaders that call it)
- `re4bettermovement.dll` - same plugin as a DLL (used by our loader)
- `dinput8.dll` - dinput8 proxy/loader (forwards DirectInput8 + loads plugins)

## Install / uninstall scripts

- `install-coop.ps1` - installs loader + plugin for Co-op (preserves Co-op's `dinput8.dll` as `RE4CoopDinput8.dll`).
- `install.ps1` - standalone install (legacy path; can be adapted to copy loader + plugin).
- `uninstall-coop.ps1` / `uninstall.ps1` - remove installed files.

```powershell
.\uninstall.ps1
```


