# Monitor Profiles — Requirements

What the app must do, collected from the design discussions and the current implementation.
Each requirement has an ID so changes and bugs can refer to it. Everything listed is implemented
unless it is under [Future / deferred](#11-future--deferred).

## 1. Purpose and scope

- **R1.1** Save Windows monitor layouts and switch between them from the system tray, a global hotkey or the command line.
- **R1.2** A layout stores the full display setup: which monitors are on, which one is primary, resolution, refresh rate, rotation and position.
- **R1.3** A layout can also switch each monitor's input source (DisplayPort, HDMI, USB-C…) over DDC/CI, so one action can send a shared monitor to another computer or bring it back.
- **R1.4** Windows 10/11 only. Works with any GPU vendor: uses the Windows display configuration API (`QueryDisplayConfig` / `SetDisplayConfig`) only, no vendor SDKs.

## 2. Non-functional

- **R2.1** One small native exe (C++17, Win32), no runtime dependencies, no admin rights.
- **R2.2** `dxva2.dll` (DDC/CI) is loaded only on first use; the tray app pays nothing until inputs are touched.
- **R2.3** Per-monitor DPI aware (v2); all dialogs scale with DPI.
- **R2.4** The tray app stays light while idle: it gives its working set back to Windows after each menu or hotkey use.
- **R2.5** Only one tray instance runs at a time (named mutex). The tray icon comes back if Explorer restarts (`TaskbarCreated`).
- **R2.6** Builds with MSVC (`build.bat`), MinGW-w64 on Linux (`build.sh`) and in Docker (`build-docker.ps1`, same image as the VS Code dev container). CI builds every push and pull request; a `v*` tag publishes a GitHub release with the exe and the installer.
- **R2.7** Per-user NSIS installer: Start menu shortcut, optional autostart, uninstaller; it closes a running tray instance first (`--exit`). A portable exe is published as well.
- **R2.8** Long-running work (DDC/CI reads take about a second per monitor) never blocks a window from opening; it runs on a worker thread.
- **R2.9** DDC/CI is never used from two threads at once (it confuses monitors).

## 3. Storage

- **R3.1** Layouts: one file per layout, `%APPDATA%\MonitorProfiles\<name>.mprof`, binary, magic `MPF1`. Safe to back up and copy.
- **R3.2** Input choices are an optional trailing section (`INP1`). Older builds ignore it, and layouts from older builds load fine (they switch no inputs until some are set).
- **R3.3** Monitors are identified by their device path (stable), not by Windows' display numbers. Adapter LUIDs change on every boot, so saved LUIDs are remapped to the current ones by adapter device path before applying.
- **R3.4** Settings, hotkeys, monitor numbers and remembered input lists live under `HKCU\Software\MonitorProfiles`.
- **R3.5** Layout names are sanitised to valid file names.

## 4. Tray menu

- **R4.1** Clicking the tray icon shows: an **Options** submenu, then one entry per saved layout, then **Exit**.
- **R4.2** Each layout entry shows its name and a short summary (resolutions), and its hotkey if it has one (`(in use)` if another program owns the combination).
- **R4.3** A tick marks the layout that matches what is on screen now (same monitors, positions, sizes and rotation).
- **R4.4** A layout that turns on a monitor that is not connected now is **greyed out**, and the summary is replaced by the reason, e.g. `(Display not connected)`. Layouts are greyed out, not hidden, so the menu keeps its shape. Monitors the layout only turns off, or only switches inputs on, do not count.
- **R4.5** **Options** contains: *Save current layout as...*, *Edit layouts...* (disabled when there are none), *Start with Windows* (checkable).
- **R4.6** Applying shows nothing on success (the screen change is the feedback); failures show a tray notification with the reason.

## 5. Applying a layout

- **R5.1** Order: (1) switch inputs of monitors the layout turns **off**, while Windows still drives them; (2) apply the layout; (3) switch inputs of monitors the layout turns **on**.
- **R5.2** If a monitor whose input must be switched in step 1 is already off, briefly extend the desktop onto all connected monitors to reach it (one extra flicker).
- **R5.3** If Windows rejects the exact saved modes, retry letting the driver pick target timings while keeping resolution and position.
- **R5.4** Monitors just turned on may answer DDC/CI late: retry input switching up to 3 times, 1 s apart.
- **R5.5** Do not re-send an input a monitor is already on (some monitors blank when re-selected).
- **R5.6** Inputs are switched even if the layout itself failed, so a layout can still pull a monitor back.
- **R5.7** From the tray or a hotkey, a layout with a missing monitor (R4.4) is not attempted; a notification names the missing monitor(s) instead.
- **R5.8** Applied layouts are saved to the Windows display database, so Windows restores them on its own when that monitor set comes back.

## 6. Monitor numbers

- **R6.1** Every physical monitor gets a fixed number, the same in every layout, in the editor, in Identify and on the command line.
- **R6.2** Numbers are handed out left to right (then top to bottom) the first time the app sees a monitor; a new monitor gets the next free number. Numbers are never reused or renumbered.
- **R6.3** Input rows in the editor are listed in monitor-number order.

## 7. Edit layouts window

### 7.1 General

- **R7.1.1** One window for all saved layouts: list on the left (*(current)* marks the one on screen now), details of the selected layout on the right.
- **R7.1.2** Actions: **Rename...**, **Update with current** (replace the layout with what is on screen now, keeping its input choices), **Delete**, **Identify**.
- **R7.1.3** Per layout: a **Hotkey** box with **Clear**; at the bottom, **Enable global hotkeys**.
- **R7.1.4** Nothing is written until **OK**; **Cancel** or closing throws all changes away. Duplicate hotkeys are refused on OK, naming both layouts.
- **R7.1.5** The window opens at once; monitors are read over DDC/CI in the background. Until that is done the inputs header says *Reading monitors over DDC/CI, please wait...* and **Update with current** is disabled.
- **R7.1.6** A layout that cannot be applied now (R4.4) is still listed; the note under the picture says *Cannot be applied now: <monitor> not connected.*
- **R7.1.7** The window is sized for every monitor any layout knows plus every connected one.

### 7.2 Arrangement picture

- **R7.2.1** The selected layout is drawn like Windows display settings: each monitor that is on is a box placed and scaled as on the desktop; monitors the layout turns off are dashed boxes in a strip underneath.
- **R7.2.2** Each box shows: the monitor number, name, resolution and refresh rate (`2560x1440 @ 60 Hz`), flags (primary, rotation, duplicate, not connected) and the input it switches to (`→ DisplayPort 1 (0x0F)`).
- **R7.2.3** The number is in the **top-left corner of the box**, bold, larger than the other text (about 1.8×). All other lines use the dialog font at one size, centred in the whole box; a line level with the number keeps clear of it on both sides. (Chosen over: number centred above the text; "1. Name" inline.)
- **R7.2.4** When a box is too small for all lines, keep the most important ones, in this order: name, input, primary/rotation, resolution; they still show in their normal order.
- **R7.2.5** When a line is too wide, drop the `(0x..)` code first, then cut the text with an ellipsis.
- **R7.2.6** A box too short even for the number shows it in front of the name instead (`1  DELL…`).
- **R7.2.7** Tiny monitors (next to a huge one) are drawn at a minimum size so they stay readable and clickable; duplicated (cloned) monitors are fanned out so each shows.
- **R7.2.8** Clicking a monitor selects it and moves focus to its input row; focusing an input row highlights its monitor. Changing an input updates the picture at once.

### 7.3 Monitor inputs

- **R7.3.1** One row per monitor: every monitor in the layout, plus every other connected monitor (marked *off in layout*).
- **R7.3.2** Each row has a drop-down: **Don't change**, then the inputs the monitor reports over DDC/CI; the current input is marked *- now*. The saved choice is always kept in the list.
- **R7.3.3** For a monitor that is off right now, show the input list remembered from the last time it was on; if none is remembered, offer the common MCCS codes (DP 1/2, HDMI 1/2, DVI 1, VGA 1).
- **R7.3.4** A monitor known **not** to answer DDC/CI gets no guessed codes: its drop-down holds only **Don't change** (plus a saved choice, if any) and is disabled. Known means any of:
  - it is on now and did not answer the scan;
  - it was remembered as not answering when it was last on;
  - it is a laptop's built-in panel (internal, eDP, LVDS or UDI-embedded output), with the lid open or closed.
- **R7.3.5** Row labels: `N   Name`, plus `- off in layout`, plus `(not connected)`, `(no DDC/CI)` or `(not connected, no DDC/CI)`.
- **R7.3.6** Input names follow MCCS (`0x0F` DisplayPort 1, `0x10` DisplayPort 2, `0x11` HDMI 1, `0x12` HDMI 2, …); `0x1B` on a Dell monitor (PnP id `DEL`) is USB-C and shows as `USB-C (0x1B)`; other vendor codes show as `Input 0x1B`.
- **R7.3.7** Every scan stores each monitor's input list; a monitor that is on but does not answer is stored with an empty list (meaning "no DDC/CI"). A later scan that gets an answer replaces it.

### 7.4 Display changes while the window is open

- **R7.4.1** The window follows monitors being plugged in or unplugged, turned on or off, rearranged, or a laptop lid being opened or closed (`WM_DISPLAYCHANGE`, and `WM_DEVICECHANGE` with `DBT_DEVNODES_CHANGED` only).
- **R7.4.2** Changes come in bursts; act once, about 0.8 s after the last one.
- **R7.4.3** On a change: re-read connected monitors, number new ones, move *(current)*, add input rows for newly connected monitors in every layout, re-read DDC/CI in the background (a change during a scan triggers one more scan afterwards), and redraw.
- **R7.4.4** Edits not yet saved (input choices, hotkeys, renames, deletes) are kept across the refresh.
- **R7.4.5** If a new monitor needs a row the window has no room for, the window grows.

## 8. Identify

- **R8.1** **Identify** shows a blue square on each screen that is on now, bottom-left, for 3 seconds; a click closes it sooner; pressing again restarts.
- **R8.2** Each square shows the monitor number in large type and, under it, like the picture: name, resolution and refresh rate, and primary/rotation.
- **R8.3** For duplicated (cloned) screens the number reads `1 / 2`, and each monitor gets its own block prefixed with its number and marked *duplicate*.
- **R8.4** The square grows to fit its lines. It works whichever layout is selected.

## 9. Hotkeys

- **R9.1** Global hotkeys are off by default; turned on with **Enable global hotkeys** in Edit layouts.
- **R9.2** Each layout can have one hotkey; combinations must include Ctrl and/or Alt (bare keys and Shift-only combinations are refused).
- **R9.3** Until the user saves hotkeys once, layouts 1–9 (menu order) default to `Ctrl+Alt+1` … `Ctrl+Alt+9`.
- **R9.4** A combination owned by another program is shown as `(in use)` in the menu.
- **R9.5** Renaming or deleting a layout moves or removes its hotkey.

## 10. Command line

- **R10.1** `MonitorProfiles.exe` with no arguments runs in the tray.
- **R10.2** `--save NAME` (`-s`), `--apply NAME` (`-a`), `--list` (`-l`), `--monitors` (`-m`: monitors with number, current input and available inputs), `--input N CODE` (`-i`: switch monitor N to hex input CODE now), `--exit` (close the running tray instance).
- **R10.3** Output goes to the parent console; exit code 0 on success, non-zero on failure.

## 11. Future / deferred

- **R11.1** *Auto-switch on connect* — deferred. If ever added: an option, off by default; only when the set of connected monitors changes and exactly one layout uses exactly those monitors; apply the arrangement only, **never switch inputs automatically** (plugging a cable in must not take a shared monitor away from another PC); guard against reacting to its own changes. Rationale for deferring: Windows already restores the last arrangement for a known monitor set (R5.8).

## 12. Known limitations

- DDC/CI must be turned on in the monitor's own menu. Docks, KVMs and DisplayLink adapters often do not pass it through.
- Windows only talks DDC/CI to monitors that are part of the desktop. Once a monitor is switched to another computer Windows may drop it, and some monitors stop listening on inactive inputs, so switching back from this PC does not work on every model.
- Some DisplayPort monitors look disconnected while asleep or showing another source; layouts that need them are greyed out until they come back.
