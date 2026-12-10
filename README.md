# Monitor Profiles

Save your Windows monitor layouts and switch between them from the system tray, a hotkey or the command line.

A layout stores the full display setup: which monitors are on, which one is primary, resolution, refresh rate, rotation and position. It uses the Windows display configuration API (`QueryDisplayConfig` / `SetDisplayConfig`), so it works with any GPU vendor. Single small exe, no admin rights needed.

## Install

Download the latest release from [Releases](https://github.com/s-e-r-g/monitor-profiles/releases/latest):

- `MonitorProfiles-Setup-<version>.exe` — per-user installer (Start menu shortcut, optional autostart, uninstaller).
- `MonitorProfiles.exe` — portable; just run it.

## Using the tray menu

Click the tray icon:

```
Options                                             >
-----------------------------------------------------
✓ Desk     (2560x1440 + 1920x1080)        Ctrl+Alt+1
  Laptop   (1920x1200)                    Ctrl+Alt+2
  TV       (3840x2160)                    Ctrl+Alt+3
-----------------------------------------------------
Exit
```

**Options** submenu:

```
Save current layout as...
Update layout with current   >
Rename                       >
Delete                       >
------------------------------
Hotkeys...
Start with Windows
Open profiles folder
```

- Click a layout to apply it. The tick marks the layout that matches the current setup.
- **Options > Save current layout as...** stores what is on screen now.
- **Options > Update layout with current** overwrites an existing layout with the current setup.

### Example: desk and laptop setups

1. At the desk, arrange your monitors in Windows display settings.
2. Tray icon > **Options > Save current layout as...** > name it `Desk`.
3. Undock or switch to the laptop screen only, then save it as `Laptop`.
4. From now on, one click (or hotkey) on `Desk` / `Laptop` switches the whole setup.

## Hotkeys

Hotkeys are off by default. Open **Options > Hotkeys...**:

- Tick **Enable global hotkeys**.
- Click the box next to a layout and press a combination, e.g. `Ctrl+Alt+D` for `Desk`. Combinations must include Ctrl and/or Alt.
- **Clear** removes a layout's hotkey.

Until you change them, layouts 1–9 (menu order) get `Ctrl+Alt+1` … `Ctrl+Alt+9`. If another program already owns a combination, the menu shows `(in use)` next to it.

## Command line

```powershell
MonitorProfiles.exe                     # run in the system tray
MonitorProfiles.exe --save  "Desk"      # save the current layout as "Desk"
MonitorProfiles.exe --apply "Desk"      # apply layout "Desk"
MonitorProfiles.exe --list              # list saved layouts
MonitorProfiles.exe --exit              # close the running tray instance
```

Short forms: `-s`, `-a`, `-l`. Exit code is `0` on success, non-zero on failure.

### Example: switch layout from a script

```powershell
# Switch to the TV layout, start a game, switch back when it closes
& "$env:LOCALAPPDATA\Programs\MonitorProfiles\MonitorProfiles.exe" --apply "TV"
Start-Process "C:\Games\SomeGame.exe" -Wait
& "$env:LOCALAPPDATA\Programs\MonitorProfiles\MonitorProfiles.exe" --apply "Desk"
```

### Example: desktop shortcut for one layout

Create a shortcut with target:

```
"%LOCALAPPDATA%\Programs\MonitorProfiles\MonitorProfiles.exe" --apply "Laptop"
```

## Where data is stored

- Layouts: `%APPDATA%\MonitorProfiles\*.mprof` (one file per layout; safe to back up).
- Settings and hotkeys: `HKCU\Software\MonitorProfiles`.

A layout only applies if all its monitors are connected. Otherwise Windows rejects it and a notification explains why.

## Building

### Docker (no Visual Studio needed)

Needs Docker Desktop. Builds the exe and the installer in a Linux container with MinGW-w64 and NSIS:

```powershell
.\build-docker.ps1
```

Output: `MonitorProfiles.exe` and `out\MonitorProfiles-Setup-<version>.exe`.

The same image is a VS Code dev container: open the folder and choose **Reopen in Container**, then run `sh build.sh`.

### Visual Studio

From an *x64 Native Tools Command Prompt* (NSIS on `PATH` for the installer):

```bat
build.bat
```

### Linux (MinGW-w64)

```sh
sudo apt install g++-mingw-w64-x86-64-posix nsis
sh build.sh
```

### GitHub Actions

Every push and pull request is built (`.github/workflows/build.yml`). Pushing a `v*` tag publishes a GitHub release with the exe and the installer:

```powershell
git tag -a v1.0.1 -m "Monitor Profiles 1.0.1"
git push origin v1.0.1
```

Bump `VERSION` in `installer.nsi` and the version in `app.rc` first.

## License

MIT, see [LICENSE.txt](LICENSE.txt).
