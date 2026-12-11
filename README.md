# Monitor Profiles

Save your Windows monitor layouts and switch between them from the system tray, a hotkey or the command line.

A layout stores the full display setup: which monitors are on, which one is primary, resolution, refresh rate, rotation and position. It uses the Windows display configuration API (`QueryDisplayConfig` / `SetDisplayConfig`), so it works with any GPU vendor. Single small exe, no admin rights needed.

A layout can also switch each monitor's **input source** (DisplayPort, HDMI, USB-C…) over DDC/CI, so one click can send a shared monitor to another computer or bring it back.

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
  TV       (LG TV not connected)          Ctrl+Alt+3
-----------------------------------------------------
Exit
```

A layout that needs a monitor that isn't connected right now is greyed out, with the missing monitor named; its hotkey shows the same reason instead of switching.

**Options** submenu:

```
Save current layout as...
Edit layouts...
-------------------------
Start with Windows
```

- Click a layout to apply it. The tick marks the layout that matches the current setup.
- **Options > Save current layout as...** stores what is on screen now.
- **Options > Edit layouts...** opens one window for all saved layouts (see below).

### Edit layouts

The list on the left shows every saved layout; *(current)* marks the one on screen now. For the selected layout the window shows:

- a picture of its monitors, arranged as in Windows display settings: number, name, resolution and refresh rate, primary, rotation, and the input it switches to. Monitors the layout turns off are shown dashed underneath. Click a monitor to jump to its input;
- **Rename...**, **Update with current** (replace the layout with what is on screen now, keeping its input choices), **Delete** and **Identify** (see below);
- its **Hotkey**, plus **Enable global hotkeys** at the bottom;
- the input each monitor is switched to when the layout is applied (see [Monitor inputs](#monitor-inputs)).

Each monitor has a fixed number that is the same in every layout, in this window and on the command line (`--monitors`, `--input`). Monitors are numbered left to right the first time the app sees them; a new monitor gets the next free number. **Identify** shows each number in large type on the screen itself for 3 seconds (click it to close it sooner); it works for the monitors that are on right now, whichever layout is selected.

Nothing is saved until you press **OK**; **Cancel** throws all changes away. The window opens straight away and reads the monitors over DDC/CI in the background (this can take a second per monitor); until that is done the inputs section says *Reading monitors over DDC/CI...* and **Update with current** is unavailable.

### Example: desk and laptop setups

1. At the desk, arrange your monitors in Windows display settings.
2. Tray icon > **Options > Save current layout as...** > name it `Desk`.
3. Undock or switch to the laptop screen only, then save it as `Laptop`.
4. From now on, one click (or hotkey) on `Desk` / `Laptop` switches the whole setup.

## Monitor inputs

Saving a layout also records the input each monitor is showing. When the layout is applied, any monitor that is on a different input is switched back to it (after the layout itself is applied).

**Options > Edit layouts...** shows, for the selected layout, every monitor in the layout, plus every other connected monitor (marked *off in layout*), with the inputs it reports over DDC/CI. Choose an input, or **Don't change** to leave that monitor alone. For example, a `Laptop on big screen` layout can switch the shared monitor to `HDMI 2` where the laptop is plugged in.

Monitors that the layout turns off are handled too. Windows only talks DDC/CI to monitors that are part of the desktop, so their input is switched *before* the layout is applied. If such a monitor is already off when you apply the layout, the desktop is briefly extended onto all connected monitors to reach it (one extra screen flicker). For a monitor that is off while you open the window, the input list remembered from the last time it was on is shown.

Notes:

- DDC/CI must be turned on in the monitor's own on-screen menu. Monitors that don't answer are shown as *(no DDC/CI)*.
- Input codes follow the MCCS standard (`0x0F` DisplayPort 1, `0x10` DisplayPort 2, `0x11` HDMI 1, `0x12` HDMI 2). Vendors use their own codes for others; these show as *Input 0x1B*, except `0x1B` on Dell monitors, which is USB-C and shown as *USB-C (0x1B)*.
- Once a monitor is switched to another computer, Windows may drop it from the desktop. Some monitors stop listening to DDC/CI on inactive inputs, so switching back from this PC may not work on every model.
- Docks, KVMs and DisplayLink adapters often don't pass DDC/CI through.

## Hotkeys

Hotkeys are off by default. Open **Options > Edit layouts...**:

- Tick **Enable global hotkeys**.
- Select a layout, click the **Hotkey** box and press a combination, e.g. `Ctrl+Alt+D` for `Desk`. Combinations must include Ctrl and/or Alt.
- **Clear** removes the layout's hotkey.

Until you change them, layouts 1–9 (menu order) get `Ctrl+Alt+1` … `Ctrl+Alt+9`. If another program already owns a combination, the menu shows `(in use)` next to it.

## Command line

```powershell
MonitorProfiles.exe                     # run in the system tray
MonitorProfiles.exe --save  "Desk"      # save the current layout as "Desk"
MonitorProfiles.exe --apply "Desk"      # apply layout "Desk"
MonitorProfiles.exe --list              # list saved layouts
MonitorProfiles.exe --monitors          # list monitors, current input and available inputs
MonitorProfiles.exe --input 2 0x11      # switch monitor 2 (from --monitors) to HDMI 1 now
MonitorProfiles.exe --exit              # close the running tray instance
```

Short forms: `-s`, `-a`, `-l`, `-m`, `-i`. Exit code is `0` on success, non-zero on failure.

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

- Layouts: `%APPDATA%\MonitorProfiles\*.mprof` (one file per layout; safe to back up). Layouts saved by older versions still work; they just don't change inputs until you set some.
- Settings and hotkeys: `HKCU\Software\MonitorProfiles`.

A layout only applies if all its monitors are connected. Otherwise Windows rejects it and a notification explains why.

## Building

### Docker (no Visual Studio needed)

Needs Docker Desktop. Builds the exe and the installer in a Linux container with MinGW-w64 and NSIS:

```powershell
.\build-docker.ps1
```

Output goes to `build\`: `MonitorProfiles.exe` and `MonitorProfiles-Setup-<version>.exe`.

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
