// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Serhii Ponomarenko
//
// MonitorProfiles — save and switch Windows monitor layouts from the system tray.
//
// Stores the full display topology (which monitors are active, primary,
// resolution, refresh rate, rotation, position) using the Windows CCD API
// (QueryDisplayConfig / SetDisplayConfig). Works with any GPU vendor.
// Optionally also switches each monitor's input source over DDC/CI (MCCS VCP 0x60).
//
// Usage:
//   MonitorProfiles.exe                 run in system tray
//   MonitorProfiles.exe --save  NAME    save current layout as NAME and exit
//   MonitorProfiles.exe --apply NAME    apply layout NAME and exit
//   MonitorProfiles.exe --list          list saved layouts
//   MonitorProfiles.exe --monitors      list connected monitors and their inputs
//   MonitorProfiles.exe --input N CODE  switch monitor N to input CODE (hex) now
//
// Optional global hotkeys (off by default; set up in tray menu > Options > Edit layouts...).
// Until customised, Ctrl+Alt+1..9 apply profiles 1..9 (menu order).

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX  // MSVC's windows.h otherwise defines min/max macros that break std::min/std::max
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Profile storage
// ---------------------------------------------------------------------------

static const char kMagic[4] = {'M', 'P', 'F', '1'};

struct AdapterRec {
    LUID luid;
    WCHAR path[128];
};

// Optional trailing section (older builds stop reading before it, so files stay compatible both ways).
static const char kInputsMagic[4] = {'I', 'N', 'P', '1'};

// Monitor input (DDC/CI VCP 0x60) to select after the layout is applied.
struct InputRec {
    WCHAR monitorId[128];  // monitor device path, as in DisplayConfig::monitorIds
    WCHAR name[64];        // friendly name at save time, for display when the monitor is absent
    UINT32 code;           // VCP 0x60 value; 0 = don't change
};

struct DisplayConfig {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    std::vector<AdapterRec> adapters;          // adapter LUID -> device path (LUIDs change across reboots)
    std::vector<std::wstring> monitorIds;      // per path: monitor device path (stable identity)
    std::vector<InputRec> inputs;              // per monitor in the profile; may be empty (older profiles)
};

static std::wstring ProfilesDir() {
    WCHAR buf[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buf))) {
        std::wstring dir = std::wstring(buf) + L"\\MonitorProfiles";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }
    return L".";
}

static std::wstring ProfilePath(const std::wstring& name) {
    return ProfilesDir() + L"\\" + name + L".mprof";
}

static std::wstring SanitizeName(std::wstring s) {
    const std::wstring bad = L"<>:\"/\\|?*";
    for (auto& c : s)
        if (c < 32 || bad.find(c) != std::wstring::npos) c = L'_';
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back();
    while (!s.empty() && s.front() == L' ') s.erase(s.begin());
    return s;
}

static std::vector<std::wstring> ListProfiles() {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((ProfilesDir() + L"\\*.mprof").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        std::wstring n = fd.cFileName;
        out.push_back(n.substr(0, n.size() - 6));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    return out;
}

static bool SameLuid(const LUID& a, const LUID& b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

static std::wstring AdapterName(const LUID& luid) {
    DISPLAYCONFIG_ADAPTER_NAME an = {};
    an.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    an.header.size = sizeof(an);
    an.header.adapterId = luid;
    if (DisplayConfigGetDeviceInfo(&an.header) == ERROR_SUCCESS) return an.adapterDevicePath;
    return L"";
}

static std::wstring MonitorId(const DISPLAYCONFIG_PATH_INFO& p) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME tn = {};
    tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tn.header.size = sizeof(tn);
    tn.header.adapterId = p.targetInfo.adapterId;
    tn.header.id = p.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS) return tn.monitorDevicePath;
    return L"";
}

static std::wstring MonitorFriendlyName(const DISPLAYCONFIG_PATH_INFO& p) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME tn = {};
    tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tn.header.size = sizeof(tn);
    tn.header.adapterId = p.targetInfo.adapterId;
    tn.header.id = p.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS && tn.monitorFriendlyDeviceName[0])
        return tn.monitorFriendlyDeviceName;
    return L"Display";
}

static void AddAdapter(std::vector<AdapterRec>& v, const LUID& luid) {
    for (auto& a : v)
        if (SameLuid(a.luid, luid)) return;
    AdapterRec r = {};
    r.luid = luid;
    wcsncpy(r.path, AdapterName(luid).c_str(), 127);
    v.push_back(r);
}

static LONG QueryConfig(UINT32 flags, DisplayConfig& cfg) {
    LONG rc;
    do {
        UINT32 np = 0, nm = 0;
        rc = GetDisplayConfigBufferSizes(flags, &np, &nm);
        if (rc != ERROR_SUCCESS) return rc;
        cfg.paths.resize(np);
        cfg.modes.resize(nm);
        rc = QueryDisplayConfig(flags, &np, cfg.paths.data(), &nm, cfg.modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) {
            cfg.paths.resize(np);
            cfg.modes.resize(nm);
        }
    } while (rc == ERROR_INSUFFICIENT_BUFFER);
    if (rc != ERROR_SUCCESS) return rc;

    cfg.adapters.clear();
    cfg.monitorIds.clear();
    cfg.inputs.clear();
    for (auto& p : cfg.paths) {
        AddAdapter(cfg.adapters, p.sourceInfo.adapterId);
        AddAdapter(cfg.adapters, p.targetInfo.adapterId);
        cfg.monitorIds.push_back(MonitorId(p));
    }
    for (auto& m : cfg.modes) AddAdapter(cfg.adapters, m.adapterId);
    return ERROR_SUCCESS;
}

static bool LoadProfile(const std::wstring& name, DisplayConfig& cfg);

// ---------------------------------------------------------------------------
// Monitor inputs over DDC/CI (MCCS VCP code 0x60 "Input Source")
// ---------------------------------------------------------------------------
// dxva2.dll is loaded on first use, so the tray app pays nothing until inputs are touched
// and no extra import library is needed for any of the build setups.

#pragma pack(push, 1)
struct PhysicalMonitor {  // layout of PHYSICAL_MONITOR
    HANDLE handle;
    WCHAR description[128];
};
#pragma pack(pop)

static const BYTE kVcpInput = 0x60;

struct Dxva2 {
    BOOL(WINAPI* getNumber)(HMONITOR, LPDWORD) = nullptr;
    BOOL(WINAPI* getPhysical)(HMONITOR, DWORD, PhysicalMonitor*) = nullptr;
    BOOL(WINAPI* destroy)(HANDLE) = nullptr;
    BOOL(WINAPI* getVcp)(HANDLE, BYTE, void*, LPDWORD, LPDWORD) = nullptr;
    BOOL(WINAPI* setVcp)(HANDLE, BYTE, DWORD) = nullptr;
    BOOL(WINAPI* capsLength)(HANDLE, LPDWORD) = nullptr;
    BOOL(WINAPI* capsRequest)(HANDLE, LPSTR, DWORD) = nullptr;
    bool ok = false;
};

template <class F>
static void LoadProc(HMODULE m, const char* name, F& fn) {
    fn = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

static const Dxva2& Ddc() {
    static Dxva2 d;
    static bool tried = false;
    if (tried) return d;
    tried = true;
    HMODULE m = LoadLibraryW(L"dxva2.dll");
    if (!m) return d;
    LoadProc(m, "GetNumberOfPhysicalMonitorsFromHMONITOR", d.getNumber);
    LoadProc(m, "GetPhysicalMonitorsFromHMONITOR", d.getPhysical);
    LoadProc(m, "DestroyPhysicalMonitor", d.destroy);
    LoadProc(m, "GetVCPFeatureAndVCPFeatureReply", d.getVcp);
    LoadProc(m, "SetVCPFeature", d.setVcp);
    LoadProc(m, "GetCapabilitiesStringLength", d.capsLength);
    LoadProc(m, "CapabilitiesRequestAndCapabilitiesReply", d.capsRequest);
    d.ok = d.getNumber && d.getPhysical && d.destroy && d.getVcp && d.setVcp && d.capsLength && d.capsRequest;
    return d;
}

static std::wstring SourceGdiName(const DISPLAYCONFIG_PATH_INFO& p) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME sn = {};
    sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    sn.header.size = sizeof(sn);
    sn.header.adapterId = p.sourceInfo.adapterId;
    sn.header.id = p.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&sn.header) == ERROR_SUCCESS) return sn.viewGdiDeviceName;
    return L"";
}

// A DDC/CI handle for one connected monitor, tied to the same identity the layouts use.
struct PhysMon {
    std::wstring id;    // monitor device path ("" if it could not be matched)
    std::wstring name;  // friendly name
    HANDLE handle;
};

struct EnumCtx {
    const DisplayConfig* active;
    std::vector<PhysMon>* out;
};

static BOOL CALLBACK EnumPhysProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    auto* ctx = (EnumCtx*)lp;
    const Dxva2& d = Ddc();
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    DWORD n = 0;
    if (!GetMonitorInfoW(hm, &mi) || !d.getNumber(hm, &n) || n == 0) return TRUE;
    std::vector<PhysicalMonitor> pm(n);
    if (!d.getPhysical(hm, n, pm.data())) return TRUE;

    // Active CCD paths showing this GDI source, in path order.
    std::vector<size_t> paths;
    for (size_t i = 0; i < ctx->active->paths.size(); ++i)
        if (_wcsicmp(SourceGdiName(ctx->active->paths[i]).c_str(), mi.szDevice) == 0) paths.push_back(i);

    // Several monitors on one source (clone mode): physical monitors come in the same order
    // as the source's active monitor devices.
    std::vector<std::wstring> ifaces;
    DISPLAY_DEVICEW dd = {};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(mi.szDevice, i, &dd, EDD_GET_DEVICE_INTERFACE_NAME); ++i) {
        if (dd.StateFlags & DISPLAY_DEVICE_ACTIVE) ifaces.push_back(dd.DeviceID);
        dd.cb = sizeof(dd);
    }

    for (DWORD i = 0; i < n; ++i) {
        PhysMon m;
        m.handle = pm[i].handle;
        if (n == 1 && paths.size() == 1)
            m.id = ctx->active->monitorIds[paths[0]];
        else if (i < ifaces.size())
            m.id = ifaces[i];
        for (size_t k = 0; k < ctx->active->paths.size(); ++k)
            if (!m.id.empty() && _wcsicmp(ctx->active->monitorIds[k].c_str(), m.id.c_str()) == 0)
                m.name = MonitorFriendlyName(ctx->active->paths[k]);
        if (m.name.empty()) m.name = pm[i].description[0] ? pm[i].description : L"Display";
        ctx->out->push_back(m);
    }
    return TRUE;
}

static std::vector<PhysMon> OpenPhysicalMonitors() {
    std::vector<PhysMon> out;
    DisplayConfig active;
    if (!Ddc().ok || QueryConfig(QDC_ONLY_ACTIVE_PATHS, active) != ERROR_SUCCESS) return out;
    EnumCtx ctx = {&active, &out};
    EnumDisplayMonitors(nullptr, nullptr, EnumPhysProc, (LPARAM)&ctx);
    return out;
}

static void ClosePhysicalMonitors(std::vector<PhysMon>& v) {
    for (auto& m : v) Ddc().destroy(m.handle);
    v.clear();
}

static const PhysMon* FindPhysMon(const std::vector<PhysMon>& v, const WCHAR* id) {
    if (!id[0]) return nullptr;
    for (auto& m : v)
        if (_wcsicmp(m.id.c_str(), id) == 0) return &m;
    return nullptr;
}

static bool ReadInput(HANDLE h, UINT32& code) {
    DWORD cur = 0, max = 0;
    if (!Ddc().getVcp(h, kVcpInput, nullptr, &cur, &max)) return false;
    code = cur & 0xFF;  // some monitors put junk in the high byte
    return code != 0;
}

// Input codes listed for VCP 0x60 in the monitor's capabilities string, e.g. "vcp(10 12 60(0F 11 12) D6)".
static std::vector<UINT32> ParseInputCodes(const std::string& caps) {
    std::vector<UINT32> out;
    size_t p = 0;
    while ((p = caps.find("vcp(", p)) != std::string::npos && p > 0 && isalpha((unsigned char)caps[p - 1])) ++p;
    if (p == std::string::npos) return out;
    auto hexval = [](char c) { return isdigit((unsigned char)c) ? c - '0' : (toupper((unsigned char)c) - 'A' + 10); };
    // Codes and values are two hex digits each; some monitors omit the spaces between them.
    auto token = [&](size_t& i, UINT32& v) {
        while (i < caps.size() && caps[i] == ' ') ++i;
        if (i + 1 >= caps.size() || !isxdigit((unsigned char)caps[i]) || !isxdigit((unsigned char)caps[i + 1]))
            return false;
        v = (UINT32)(hexval(caps[i]) * 16 + hexval(caps[i + 1]));
        i += 2;
        return true;
    };
    size_t i = p + 4;
    UINT32 code = 0;
    while (i < caps.size()) {
        if (token(i, code)) {
            while (i < caps.size() && caps[i] == ' ') ++i;
            if (i < caps.size() && caps[i] == '(') {
                ++i;
                UINT32 v;
                while (i < caps.size() && caps[i] != ')') {
                    if (token(i, v)) {
                        if (code == kVcpInput && std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
                    } else if (i < caps.size() && caps[i] != ')') {
                        ++i;  // stray character
                    }
                }
                ++i;  // ')'
            }
        } else if (i < caps.size() && caps[i] == ')') {
            break;  // end of vcp(...)
        } else {
            ++i;
        }
    }
    return out;
}

static std::vector<UINT32> ReadInputList(HANDLE h) {
    DWORD len = 0;
    if (!Ddc().capsLength(h, &len) || len == 0 || len > 65536) return {};
    std::string caps(len, '\0');
    if (!Ddc().capsRequest(h, &caps[0], len)) return {};
    caps.resize(strlen(caps.c_str()));
    return ParseInputCodes(caps);
}

// True for a Dell monitor: its device path carries the PnP manufacturer id DEL ("\\?\DISPLAY#DELA0B8#...").
static bool IsDellMonitor(const std::wstring& monitorId) {
    std::wstring u = monitorId;
    for (auto& ch : u) ch = towupper(ch);
    return u.find(L"DISPLAY#DEL") != std::wstring::npos || u.find(L"DISPLAY\\DEL") != std::wstring::npos;
}

// MCCS 2.2 names for VCP 0x60 values. Vendors add their own above 0x12; Dell uses 0x1B for USB-C.
static std::wstring InputName(UINT32 code, const std::wstring& monitorId = L"") {
    static const WCHAR* names[] = {nullptr,       L"VGA 1",       L"VGA 2",       L"DVI 1",       L"DVI 2",
                                   L"Composite 1", L"Composite 2", L"S-Video 1",   L"S-Video 2",   L"Tuner 1",
                                   L"Tuner 2",     L"Tuner 3",     L"Component 1", L"Component 2", L"Component 3",
                                   L"DisplayPort 1", L"DisplayPort 2", L"HDMI 1",  L"HDMI 2"};
    WCHAR hex[16];
    swprintf(hex, 16, L"0x%02X", code);
    if (code < sizeof(names) / sizeof(names[0]) && names[code]) return std::wstring(names[code]) + L" (" + hex + L")";
    if (code == 0x1B && IsDellMonitor(monitorId)) return std::wstring(L"USB-C (") + hex + L")";
    return std::wstring(L"Input ") + hex;
}

struct MonitorScan {
    std::wstring id, name;
    UINT32 current = 0;            // 0 = could not read
    std::vector<UINT32> inputs;    // from the capabilities string; may be empty
};

// Input lists seen earlier, per monitor (HKCU\Software\MonitorProfiles\InputLists, value = monitor id).
// Windows only talks DDC/CI to monitors that are part of the desktop, so for one that is off right now
// the dialog shows the list remembered from the last time it was on. An empty value means the monitor was
// on and did not answer DDC/CI at all.
static const WCHAR* kInputListsKey = L"Software\\MonitorProfiles\\InputLists";

static void CacheInputList(const std::wstring& id, const std::vector<UINT32>& codes, bool noDdc = false) {
    if (id.empty() || (codes.empty() && !noDdc)) return;
    std::vector<BYTE> b;
    for (UINT32 c : codes) b.push_back((BYTE)c);
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kInputListsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        RegSetValueExW(k, id.c_str(), 0, REG_BINARY, b.empty() ? nullptr : b.data(), (DWORD)b.size());
        RegCloseKey(k);
    }
}

// The monitor was on at some point and did not answer DDC/CI then.
static bool RememberedNoDdc(const std::wstring& id) {
    DWORD sz = 0;
    return !id.empty() &&
           RegGetValueW(HKEY_CURRENT_USER, kInputListsKey, id.c_str(), RRF_RT_REG_BINARY, nullptr, nullptr, &sz) ==
               ERROR_SUCCESS &&
           sz == 0;
}

static std::vector<UINT32> CachedInputList(const std::wstring& id) {
    BYTE b[256];
    DWORD sz = sizeof(b);
    std::vector<UINT32> out;
    if (!id.empty() &&
        RegGetValueW(HKEY_CURRENT_USER, kInputListsKey, id.c_str(), RRF_RT_REG_BINARY, nullptr, b, &sz) == ERROR_SUCCESS)
        for (DWORD i = 0; i < sz; ++i) out.push_back(b[i]);
    return out;
}

// Slow (DDC/CI capabilities can take a second per monitor): only for the CLI and the inputs dialog.
static std::vector<MonitorScan> ScanMonitors() {
    std::vector<MonitorScan> out;
    auto mons = OpenPhysicalMonitors();
    for (auto& m : mons) {
        MonitorScan s;
        s.id = m.id;
        s.name = m.name;
        ReadInput(m.handle, s.current);
        s.inputs = ReadInputList(m.handle);
        CacheInputList(s.id, s.inputs, !s.current && s.inputs.empty());
        out.push_back(s);
    }
    ClosePhysicalMonitors(mons);
    return out;
}

struct ConnectedMonitor {
    std::wstring id, name;
    bool active;  // part of the desktop right now (reachable over DDC/CI)
};

// Every monitor plugged in, whether or not Windows currently shows the desktop on it.
static std::vector<ConnectedMonitor> ConnectedMonitors() {
    std::vector<ConnectedMonitor> out;
    DisplayConfig all;
    if (QueryConfig(QDC_ALL_PATHS, all) != ERROR_SUCCESS) return out;
    for (size_t i = 0; i < all.paths.size(); ++i) {
        const auto& p = all.paths[i];
        const std::wstring& id = all.monitorIds[i];
        if (!p.targetInfo.targetAvailable || id.empty()) continue;
        bool active = (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
        auto it = std::find_if(out.begin(), out.end(),
                               [&](const ConnectedMonitor& m) { return _wcsicmp(m.id.c_str(), id.c_str()) == 0; });
        if (it == out.end())
            out.push_back({id, MonitorFriendlyName(p), active});
        else
            it->active = it->active || active;
    }
    return out;
}

// Stable monitor numbers: the same physical monitor has the same number in every layout, in the editor and
// on the command line, whatever Windows calls it today (HKCU\Software\MonitorProfiles\MonitorNumbers,
// value name = monitor id). New monitors get the next free number when they are first seen.
static const WCHAR* kMonitorNumbersKey = L"Software\\MonitorProfiles\\MonitorNumbers";

static DWORD MonitorNumber(const std::wstring& id) {
    DWORD v = 0, sz = sizeof(v);
    if (id.empty() ||
        RegGetValueW(HKEY_CURRENT_USER, kMonitorNumbersKey, id.c_str(), RRF_RT_REG_DWORD, nullptr, &v, &sz) !=
            ERROR_SUCCESS)
        return 0;
    return v;
}

// Numbers every monitor in `ids` that has none yet, in the order given.
static void NumberMonitors(const std::vector<std::wstring>& ids) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kMonitorNumbersKey, 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    DWORD top = 0;
    WCHAR name[512];
    for (DWORD i = 0;; ++i) {
        DWORD nl = 512, type = 0, v = 0, vs = sizeof(v);
        LONG rc = RegEnumValueW(k, i, name, &nl, nullptr, &type, (BYTE*)&v, &vs);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc == ERROR_SUCCESS && type == REG_DWORD) top = std::max(top, v);
    }
    for (auto& id : ids) {
        DWORD v = 0, vs = sizeof(v);
        if (id.empty() || RegQueryValueExW(k, id.c_str(), nullptr, nullptr, (BYTE*)&v, &vs) == ERROR_SUCCESS) continue;
        v = ++top;
        RegSetValueExW(k, id.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    }
    RegCloseKey(k);
}

// Monitors a layout turns on, left to right (then top to bottom): the order new numbers are handed out in.
static std::vector<std::wstring> IdsByPosition(const DisplayConfig& cfg) {
    struct P {
        LONG x, y;
        std::wstring id;
    };
    std::vector<P> v;
    for (size_t i = 0; i < cfg.paths.size() && i < cfg.monitorIds.size(); ++i) {
        const auto& p = cfg.paths[i];
        UINT32 mi = p.sourceInfo.modeInfoIdx;
        if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE) || cfg.monitorIds[i].empty()) continue;
        P e = {0, 0, cfg.monitorIds[i]};
        if (mi < cfg.modes.size() && cfg.modes[mi].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            e.x = cfg.modes[mi].sourceMode.position.x;
            e.y = cfg.modes[mi].sourceMode.position.y;
        }
        v.push_back(e);
    }
    std::stable_sort(v.begin(), v.end(), [](const P& a, const P& b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
    std::vector<std::wstring> out;
    for (auto& e : v) out.push_back(e.id);
    return out;
}

// Numbers the monitors on the desktop now (left to right), then the other connected ones.
static void NumberCurrentMonitors() {
    std::vector<std::wstring> ids;
    DisplayConfig cur;
    if (QueryConfig(QDC_ONLY_ACTIVE_PATHS, cur) == ERROR_SUCCESS) ids = IdsByPosition(cur);
    for (auto& c : ConnectedMonitors()) ids.push_back(c.id);
    NumberMonitors(ids);
}

static bool SwitchInput(HANDLE h, UINT32 code) {
    UINT32 cur = 0;
    if (ReadInput(h, cur) && cur == (code & 0xFF)) return true;  // re-selecting can blank some monitors
    return Ddc().setVcp(h, kVcpInput, code) != 0;
}

// Make sure every monitor in the profile, and every monitor connected now (including ones this layout
// turns off), has an input record. Profiles saved by older builds have none.
static void EnsureInputRecs(DisplayConfig& cfg, const std::vector<MonitorScan>* scan = nullptr,
                            const std::vector<ConnectedMonitor>* connected = nullptr) {
    std::vector<std::wstring> ids;
    for (size_t i = 0; i < cfg.paths.size() && i < cfg.monitorIds.size(); ++i) ids.push_back(cfg.monitorIds[i]);
    if (connected)
        for (auto& c : *connected) ids.push_back(c.id);
    for (const std::wstring& id : ids) {
        if (id.empty()) continue;
        bool have = false;
        for (auto& r : cfg.inputs)
            if (_wcsicmp(r.monitorId, id.c_str()) == 0) have = true;
        if (have) continue;
        InputRec r = {};
        wcsncpy(r.monitorId, id.c_str(), 127);
        std::wstring name = L"Monitor " + std::to_wstring(cfg.inputs.size() + 1);
        if (connected)
            for (auto& c : *connected)
                if (_wcsicmp(c.id.c_str(), id.c_str()) == 0) name = c.name;
        if (scan)
            for (auto& s : *scan)
                if (_wcsicmp(s.id.c_str(), id.c_str()) == 0) name = s.name;
        wcsncpy(r.name, name.c_str(), 63);
        cfg.inputs.push_back(r);
    }
}

// Switches every monitor of the profile that has an input set. Monitors that were just turned on
// by the layout change can take a moment before they answer DDC/CI, so retry a couple of times.
static bool ApplyInputs(const std::vector<InputRec>& recs, std::wstring& err) {
    std::vector<const InputRec*> pending;
    for (auto& r : recs)
        if (r.code) pending.push_back(&r);
    if (pending.empty()) return true;
    if (!Ddc().ok) {
        err = L"Monitor input switching (dxva2.dll) is not available on this system.";
        return false;
    }
    for (int attempt = 0; attempt < 3 && !pending.empty(); ++attempt) {
        if (attempt) Sleep(1000);
        auto mons = OpenPhysicalMonitors();
        bool anyPresent = false;
        std::vector<const InputRec*> left;
        for (auto* r : pending) {
            const PhysMon* m = FindPhysMon(mons, r->monitorId);
            if (m) anyPresent = true;
            if (!m || !SwitchInput(m->handle, r->code)) left.push_back(r);
        }
        ClosePhysicalMonitors(mons);
        pending.swap(left);
        if (!anyPresent) break;  // none of them is connected: retrying won't help
    }
    for (auto* r : pending) {
        if (!err.empty()) err += L" ";
        err += std::wstring(r->name) + L": could not switch to " + InputName(r->code, r->monitorId) + L".";
    }
    if (!pending.empty()) err += L" Is DDC/CI enabled in the monitor's menu?";
    return pending.empty();
}

// ---------------------------------------------------------------------------
// Profile files
// ---------------------------------------------------------------------------

static bool WriteProfile(const std::wstring& name, const DisplayConfig& cfg, std::wstring& err) {
    FILE* f = _wfopen(ProfilePath(name).c_str(), L"wb");
    if (!f) {
        err = L"Cannot write profile file";
        return false;
    }
    UINT32 np = (UINT32)cfg.paths.size(), nm = (UINT32)cfg.modes.size(), na = (UINT32)cfg.adapters.size();
    fwrite(kMagic, 1, 4, f);
    fwrite(&np, 4, 1, f);
    fwrite(&nm, 4, 1, f);
    fwrite(&na, 4, 1, f);
    fwrite(cfg.paths.data(), sizeof(DISPLAYCONFIG_PATH_INFO), np, f);
    fwrite(cfg.modes.data(), sizeof(DISPLAYCONFIG_MODE_INFO), nm, f);
    fwrite(cfg.adapters.data(), sizeof(AdapterRec), na, f);
    for (auto& id : cfg.monitorIds) {
        WCHAR buf[128] = {};
        wcsncpy(buf, id.c_str(), 127);
        fwrite(buf, sizeof(buf), 1, f);
    }
    UINT32 ni = (UINT32)cfg.inputs.size();
    fwrite(kInputsMagic, 1, 4, f);
    fwrite(&ni, 4, 1, f);
    fwrite(cfg.inputs.data(), sizeof(InputRec), ni, f);
    bool ok = !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (!ok) err = L"Cannot write profile file";
    return ok;
}

// Captures the current layout into `cfg`. Each monitor's input is read as it is now, unless `old`
// already has a choice for that monitor (used by "Update with current").
static bool CaptureCurrent(DisplayConfig& cfg, const DisplayConfig* old, std::wstring& err) {
    LONG rc = QueryConfig(QDC_ONLY_ACTIVE_PATHS, cfg);
    if (rc != ERROR_SUCCESS) {
        err = L"QueryDisplayConfig failed (" + std::to_wstring(rc) + L")";
        return false;
    }
    NumberMonitors(IdsByPosition(cfg));
    bool haveOld = old != nullptr;
    auto mons = OpenPhysicalMonitors();
    for (size_t i = 0; i < cfg.paths.size(); ++i) {
        const std::wstring& id = cfg.monitorIds[i];
        if (id.empty()) continue;
        InputRec r = {};
        wcsncpy(r.monitorId, id.c_str(), 127);
        wcsncpy(r.name, MonitorFriendlyName(cfg.paths[i]).c_str(), 63);
        bool kept = false;
        if (haveOld)
            for (auto& o : old->inputs)
                if (_wcsicmp(o.monitorId, r.monitorId) == 0) {
                    r.code = o.code;
                    kept = true;
                }
        if (!kept)
            if (const PhysMon* m = FindPhysMon(mons, r.monitorId)) ReadInput(m->handle, r.code);
        cfg.inputs.push_back(r);
    }
    ClosePhysicalMonitors(mons);
    // Keep choices for monitors this layout turns off ("off in layout" rows of the inputs dialog).
    if (haveOld)
        for (auto& o : old->inputs) {
            if (!o.code) continue;
            bool have = false;
            for (auto& r : cfg.inputs)
                if (_wcsicmp(r.monitorId, o.monitorId) == 0) have = true;
            if (!have) cfg.inputs.push_back(o);
        }
    return true;
}

static bool SaveProfile(const std::wstring& name, std::wstring& err) {
    DisplayConfig cfg;
    return CaptureCurrent(cfg, nullptr, err) && WriteProfile(name, cfg, err);
}

static bool LoadProfile(const std::wstring& name, DisplayConfig& cfg) {
    FILE* f = _wfopen(ProfilePath(name).c_str(), L"rb");
    if (!f) return false;
    char magic[4];
    UINT32 np = 0, nm = 0, na = 0;
    bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, kMagic, 4) == 0 && fread(&np, 4, 1, f) == 1 &&
              fread(&nm, 4, 1, f) == 1 && fread(&na, 4, 1, f) == 1 && np < 256 && nm < 1024 && na < 64;
    cfg.inputs.clear();
    if (ok) {
        cfg.paths.resize(np);
        cfg.modes.resize(nm);
        cfg.adapters.resize(na);
        ok = fread(cfg.paths.data(), sizeof(DISPLAYCONFIG_PATH_INFO), np, f) == np &&
             fread(cfg.modes.data(), sizeof(DISPLAYCONFIG_MODE_INFO), nm, f) == nm &&
             fread(cfg.adapters.data(), sizeof(AdapterRec), na, f) == na;
        cfg.monitorIds.clear();
        for (UINT32 i = 0; ok && i < np; ++i) {
            WCHAR buf[128];
            ok = fread(buf, sizeof(buf), 1, f) == 1;
            buf[127] = 0;
            cfg.monitorIds.push_back(buf);
        }
        // Optional inputs section; a missing or damaged one just means "don't touch inputs".
        UINT32 ni = 0;
        if (ok && fread(magic, 1, 4, f) == 4 && memcmp(magic, kInputsMagic, 4) == 0 && fread(&ni, 4, 1, f) == 1 &&
            ni < 256) {
            cfg.inputs.resize(ni);
            if (fread(cfg.inputs.data(), sizeof(InputRec), ni, f) != ni) cfg.inputs.clear();
            for (auto& r : cfg.inputs) {
                r.monitorId[127] = 0;
                r.name[63] = 0;
            }
        }
    }
    fclose(f);
    return ok;
}

// Adapter LUIDs are regenerated on every boot, so map saved LUIDs to the
// current ones by matching the adapter device path.
static void RemapAdapters(DisplayConfig& saved) {
    DisplayConfig cur;
    if (QueryConfig(QDC_ALL_PATHS, cur) != ERROR_SUCCESS) return;
    auto remap = [&](LUID& luid) {
        for (auto& s : saved.adapters) {
            if (!SameLuid(s.luid, luid)) continue;
            for (auto& c : cur.adapters)
                if (_wcsicmp(c.path, s.path) == 0) {
                    luid = c.luid;
                    return;
                }
            return;
        }
    };
    for (auto& p : saved.paths) {
        remap(p.sourceInfo.adapterId);
        remap(p.targetInfo.adapterId);
    }
    for (auto& m : saved.modes) remap(m.adapterId);
}

// Names of the monitors a layout turns on that are not connected now: while there are any, Windows
// rejects the layout. Monitors the layout only turns off, or only switches inputs on, do not count.
static std::vector<std::wstring> MissingMonitors(const DisplayConfig& cfg,
                                                 const std::vector<ConnectedMonitor>& connected) {
    std::vector<std::wstring> out;
    for (size_t i = 0; i < cfg.paths.size() && i < cfg.monitorIds.size(); ++i) {
        const std::wstring& id = cfg.monitorIds[i];
        if (!(cfg.paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) || id.empty()) continue;
        bool there = false;
        for (auto& c : connected)
            if (_wcsicmp(c.id.c_str(), id.c_str()) == 0) there = true;
        if (there) continue;
        std::wstring name = L"Monitor";
        for (auto& r : cfg.inputs)
            if (_wcsicmp(r.monitorId, id.c_str()) == 0 && r.name[0]) name = r.name;
        if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    }
    return out;
}

// "Display not connected", "DELL U2312HM, Display not connected"; "" when nothing is missing.
static std::wstring MissingText(const std::vector<std::wstring>& names) {
    std::wstring t;
    for (auto& n : names) t += (t.empty() ? L"" : L", ") + n;
    return t.empty() ? t : t + L" not connected";
}

static bool ApplyProfile(const std::wstring& name, std::wstring& err) {
    DisplayConfig cfg;
    if (!LoadProfile(name, cfg)) {
        err = L"Cannot read profile \"" + name + L"\"";
        return false;
    }
    RemapAdapters(cfg);

    // Inputs for monitors this layout turns off must be switched while Windows still drives them:
    // DDC/CI only reaches monitors that are part of the desktop.
    std::vector<InputRec> before, after;
    for (auto& r : cfg.inputs) {
        if (!r.code) continue;
        bool inLayout = false;
        for (auto& id : cfg.monitorIds)
            if (_wcsicmp(id.c_str(), r.monitorId) == 0) inLayout = true;
        (inLayout ? after : before).push_back(r);
    }
    std::wstring inErr;
    bool inOk = true;
    if (!before.empty()) {
        // A monitor that is off right now: extend the desktop onto every connected monitor for a moment.
        bool needExtend = false;
        for (auto& c : ConnectedMonitors())
            for (auto& r : before)
                if (!c.active && _wcsicmp(c.id.c_str(), r.monitorId) == 0) needExtend = true;
        if (needExtend) SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
        inOk = ApplyInputs(before, inErr);
    }

    const UINT32 flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE | SDC_ALLOW_CHANGES;
    LONG rc = SetDisplayConfig((UINT32)cfg.paths.size(), cfg.paths.data(), (UINT32)cfg.modes.size(),
                               cfg.modes.data(), flags);
    if (rc != ERROR_SUCCESS) {
        // Fallback: let the driver pick target timings, keep resolution/position.
        std::vector<DISPLAYCONFIG_PATH_INFO> paths = cfg.paths;
        for (auto& p : paths) p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        rc = SetDisplayConfig((UINT32)paths.size(), paths.data(), (UINT32)cfg.modes.size(), cfg.modes.data(), flags);
    }
    if (rc != ERROR_SUCCESS)
        err = L"Windows rejected the layout (error " + std::to_wstring(rc) +
              L"). Is every monitor in this profile connected and powered?";

    // Inputs go after the layout: a monitor the layout just turned on only answers DDC/CI once it is active.
    // Done even if the layout failed, so a profile can still pull a monitor back to this PC.
    if (!ApplyInputs(after, inErr)) inOk = false;
    if (!inOk) err += (err.empty() ? L"" : L" ") + inErr;
    return rc == ERROR_SUCCESS && inOk;
}

// Signature of a layout: per active monitor, its identity + position + size + rotation.
static std::wstring Signature(const DisplayConfig& cfg) {
    std::vector<std::wstring> parts;
    for (size_t i = 0; i < cfg.paths.size(); ++i) {
        const auto& p = cfg.paths[i];
        if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
        std::wstring s = i < cfg.monitorIds.size() ? cfg.monitorIds[i] : L"";
        UINT32 mi = p.sourceInfo.modeInfoIdx;
        if (mi != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && mi < cfg.modes.size() &&
            cfg.modes[mi].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            const auto& sm = cfg.modes[mi].sourceMode;
            WCHAR b[96];
            swprintf(b, 96, L"|%ld,%ld|%ux%u", sm.position.x, sm.position.y, sm.width, sm.height);
            s += b;
        }
        s += L"|r" + std::to_wstring((int)p.targetInfo.rotation);
        parts.push_back(s);
    }
    std::sort(parts.begin(), parts.end());
    std::wstring out;
    for (auto& s : parts) out += s + L";";
    return out;
}

static std::wstring DescribeProfile(const DisplayConfig& cfg) {
    std::wstring out;
    for (size_t i = 0; i < cfg.paths.size(); ++i) {
        const auto& p = cfg.paths[i];
        if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
        UINT32 mi = p.sourceInfo.modeInfoIdx;
        if (mi < cfg.modes.size() && cfg.modes[mi].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            const auto& sm = cfg.modes[mi].sourceMode;
            WCHAR b[64];
            swprintf(b, 64, L"%ux%u", sm.width, sm.height);
            if (!out.empty()) out += L" + ";
            out += b;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Settings (HKCU\Software\MonitorProfiles)
// ---------------------------------------------------------------------------

static const WCHAR* kSettingsKey = L"Software\\MonitorProfiles";

static DWORD GetSetting(const WCHAR* name, DWORD def) {
    DWORD v = def, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &v, &sz) != ERROR_SUCCESS)
        return def;
    return v;
}

static void SetSetting(const WCHAR* name, DWORD v) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
        RegCloseKey(k);
    }
}

static bool HotkeysEnabled() { return GetSetting(L"HotkeysEnabled", 0) != 0; }  // off by default

// Per-profile hotkeys live in HKCU\Software\MonitorProfiles\Hotkeys, value name = profile name.
// Value format is the hotkey control's: LOBYTE = virtual key, HIBYTE = HOTKEYF_* flags; 0 = none.
// Until the user saves the hotkey dialog once, profiles 1..9 default to Ctrl+Alt+1..9.
static const WCHAR* kHotkeysKey = L"Software\\MonitorProfiles\\Hotkeys";

static bool ReadProfileHotkey(const std::wstring& name, WORD& hk) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kHotkeysKey, name.c_str(), RRF_RT_REG_DWORD, nullptr, &v, &sz) != ERROR_SUCCESS)
        return false;
    hk = (WORD)v;
    return true;
}

static WORD GetProfileHotkey(const std::wstring& name, size_t index) {
    WORD hk = 0;
    if (ReadProfileHotkey(name, hk)) return hk;
    if (!GetSetting(L"HotkeysConfigured", 0) && index < 9)
        return MAKEWORD('1' + index, HOTKEYF_CONTROL | HOTKEYF_ALT);
    return 0;
}

static void SetProfileHotkey(const std::wstring& name, WORD hk) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kHotkeysKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        DWORD v = hk;
        RegSetValueExW(k, name.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
        RegCloseKey(k);
    }
}

static void DeleteProfileHotkey(const std::wstring& name) {
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kHotkeysKey, name.c_str());
}

static UINT HotkeyModifiers(WORD hk) {
    BYTE f = HIBYTE(hk);
    UINT m = 0;
    if (f & HOTKEYF_CONTROL) m |= MOD_CONTROL;
    if (f & HOTKEYF_ALT) m |= MOD_ALT;
    if (f & HOTKEYF_SHIFT) m |= MOD_SHIFT;
    return m;
}

static std::wstring HotkeyText(WORD hk) {
    if (!hk) return L"";
    BYTE vk = LOBYTE(hk), f = HIBYTE(hk);
    std::wstring s;
    if (f & HOTKEYF_CONTROL) s += L"Ctrl+";
    if (f & HOTKEYF_ALT) s += L"Alt+";
    if (f & HOTKEYF_SHIFT) s += L"Shift+";
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        s += (WCHAR)vk;
    } else if (vk >= VK_F1 && vk <= VK_F24) {
        s += L"F" + std::to_wstring(vk - VK_F1 + 1);
    } else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        s += L"Num " + std::to_wstring(vk - VK_NUMPAD0);
    } else {
        LONG lp = (LONG)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16;
        if (f & HOTKEYF_EXT) lp |= 1 << 24;
        WCHAR b[64];
        s += GetKeyNameTextW(lp, b, 64) > 0 ? b : L"?";
    }
    return s;
}

// ---------------------------------------------------------------------------
// Autostart
// ---------------------------------------------------------------------------

static const WCHAR* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const WCHAR* kAppName = L"MonitorProfiles";

static bool AutostartEnabled() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    bool on = RegQueryValueExW(k, kAppName, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(k);
    return on;
}

static void SetAutostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        WCHAR exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring v = L"\"" + std::wstring(exe) + L"\"";
        RegSetValueExW(k, kAppName, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(WCHAR)));
    } else {
        RegDeleteValueW(k, kAppName);
    }
    RegCloseKey(k);
}

// ---------------------------------------------------------------------------
// Simple text input dialog
// ---------------------------------------------------------------------------

struct InputState {
    std::wstring result;
    bool ok = false;
    bool done = false;
    HWND edit = nullptr;
};

static LRESULT CALLBACK InputProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (InputState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            if (LOWORD(wp) == IDOK) {
                WCHAR buf[128];
                GetWindowTextW(st->edit, buf, 128);
                st->result = buf;
                st->ok = true;
            }
            st->done = true;
            DestroyWindow(h);
            return 0;
        }
        break;
    case WM_CLOSE:
        st->done = true;
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Shared helpers for the small hand-built dialogs below.
static int Dpi() {
    HDC dc = GetDC(nullptr);
    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    return dpi;
}

static int S(int v) {
    static int dpi = Dpi();
    return MulDiv(v, dpi, 96);
}

static HFONT DialogFont() {
    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    return CreateFontIndirectW(&ncm.lfMessageFont);
}

static void RegisterDialogClass(const WCHAR* name, WNDPROC proc) {
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSW wc = {};
    if (GetClassInfoW(hi, name, &wc)) return;
    wc.lpfnWndProc = proc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = name;
    wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
}

// Creates a top-most dialog window with the given client size, centred on the monitor under the cursor.
static HWND CreateDialogWindow(const WCHAR* cls, const WCHAR* title, int clientW, int clientH, void* state) {
    RECT rc = {0, 0, clientW, clientH};
    AdjustWindowRectEx(&rc, WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME | WS_EX_TOPMOST);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    POINT pt;
    GetCursorPos(&pt);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    int x = (mi.rcWork.left + mi.rcWork.right - w) / 2, y = std::max<int>(mi.rcWork.top, (mi.rcWork.top + mi.rcWork.bottom - h) / 2);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, cls, title, WS_CAPTION | WS_SYSMENU, x, y, w, h,
                               nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)state);
    return dlg;
}

static HWND AddControl(HWND dlg, const WCHAR* cls, const WCHAR* text, DWORD style, int x, int y, int w, int h,
                       int id, HFONT font, DWORD exStyle = 0) {
    HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), dlg,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

static void RunDialog(HWND dlg, HWND focus, const bool& done) {
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    if (focus) SetFocus(focus);
    MSG m;
    while (!done && GetMessageW(&m, nullptr, 0, 0)) {
        if (!IsDialogMessageW(dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}

static bool PromptText(const WCHAR* title, const WCHAR* label, std::wstring& value) {
    RegisterDialogClass(L"MonitorProfilesInput", InputProc);
    HFONT font = DialogFont();
    InputState st;
    HWND dlg = CreateDialogWindow(L"MonitorProfilesInput", title, S(340), S(120), &st);
    AddControl(dlg, L"STATIC", label, 0, 12, 12, 316, 20, 0, font);
    st.edit = AddControl(dlg, L"EDIT", value.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 12, 36, 316, 26, 0, font,
                         WS_EX_CLIENTEDGE);
    AddControl(dlg, L"BUTTON", L"Save", WS_TABSTOP | BS_DEFPUSHBUTTON, 156, 78, 84, 28, IDOK, font);
    AddControl(dlg, L"BUTTON", L"Cancel", WS_TABSTOP, 244, 78, 84, 28, IDCANCEL, font);
    SendMessageW(st.edit, EM_SETLIMITTEXT, 100, 0);
    SendMessageW(st.edit, EM_SETSEL, 0, -1);
    RunDialog(dlg, st.edit, st.done);
    DeleteObject(font);
    if (st.ok) value = st.result;
    return st.ok;
}

// ---------------------------------------------------------------------------
// Edit layouts dialog
// ---------------------------------------------------------------------------
// One window for everything about saved layouts: what each one contains, rename, update from the
// current setup, delete, hotkey and monitor inputs. Nothing is written until OK.

enum {
    IDC_EL_LIST = 100,
    IDC_EL_RENAME,
    IDC_EL_UPDATE,
    IDC_EL_DELETE,
    IDC_EL_HKCLEAR,
    IDC_EL_HKENABLE,
    IDC_EL_IDENTIFY,
};
static const UINT WM_SCAN_DONE = WM_APP + 10;  // wParam = ScanJob::gen
static const UINT_PTR kDisplayChangeTimer = 1;

struct LayoutEntry {
    std::wstring orig, name;  // file name when the dialog opened / name to save under
    DisplayConfig cfg;
    WORD hotkey = 0;
    bool loaded = false;   // cfg holds the file's content
    bool deleted = false;
    bool dirty = false;    // cfg must be written on OK
    bool updated = false;  // captured from the current setup in this dialog
};

// DDC/CI capabilities can take a second per monitor, so the dialog opens at once and the monitors are
// read on a worker thread. Shared by the dialog and the thread; whichever lets go last frees it.
struct ScanJob {
    LONG refs = 2;
    HWND notify = nullptr;
    int gen = 0;
    std::vector<MonitorScan> result;
};

static void ReleaseScanJob(ScanJob* j) {
    if (InterlockedDecrement(&j->refs) == 0) delete j;
}

static DWORD WINAPI ScanThread(LPVOID p) {
    auto* j = (ScanJob*)p;
    j->result = ScanMonitors();
    PostMessageW(j->notify, WM_SCAN_DONE, (WPARAM)j->gen, 0);  // fails harmlessly if the dialog is already closed
    ReleaseScanJob(j);
    return 0;
}

struct HitBox {
    RECT rc;
    std::wstring id;
};

struct EditDlgState {
    bool done = false, ok = false, hotkeysOn = false;
    std::vector<LayoutEntry> e;
    std::vector<ConnectedMonitor> connected;
    std::vector<MonitorScan> scan;
    bool scanned = false;
    ScanJob* job = nullptr;  // the scan running now, or nullptr
    int scanGen = 0;
    bool rescan = false;     // displays changed during a scan: scan again when it ends
    std::wstring curSig;
    int sel = -1;  // index into e, -1 = none
    HFONT font = nullptr, bigFont = nullptr;
    HWND dlg = nullptr, list = nullptr, picture = nullptr, note = nullptr, rename = nullptr, update = nullptr,
         del = nullptr;
    HWND hotkey = nullptr, hkClear = nullptr, hkEnable = nullptr, inputsHdr = nullptr;
    std::vector<HWND> rowWnds, combos;
    int paneX = 0, paneW = 0, rowsTop = 0, rowCap = 0;  // rowCap: input rows the window has room for
    std::wstring selMon;        // monitor highlighted in the picture and the input rows
    std::vector<HitBox> hits;   // where the picture drew each monitor, for clicks
};

static const int kInputRowH = 32;
static const int kIdcCombo = 200;  // + input row index

static std::wstring MonitorLabel(const DisplayConfig& cfg, const std::wstring& id) {
    if (!id.empty())
        for (auto& r : cfg.inputs)
            if (_wcsicmp(r.monitorId, id.c_str()) == 0 && r.name[0]) return r.name;
    return L"Monitor";
}

// "2560x1440 @ 60 Hz" for an active path.
static std::wstring ModeText(const DisplayConfig& cfg, const DISPLAYCONFIG_PATH_INFO& p) {
    UINT32 si = p.sourceInfo.modeInfoIdx, ti = p.targetInfo.modeInfoIdx;
    if (si >= cfg.modes.size() || cfg.modes[si].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) return L"";
    const auto& sm = cfg.modes[si].sourceMode;
    std::wstring res = std::to_wstring(sm.width) + L"x" + std::to_wstring(sm.height);
    if (ti < cfg.modes.size() && cfg.modes[ti].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
        const auto& vs = cfg.modes[ti].targetMode.targetVideoSignalInfo.vSyncFreq;
        if (vs.Denominator)
            res += L" @ " + std::to_wstring((vs.Numerator + vs.Denominator / 2) / vs.Denominator) + L" Hz";
    }
    return res;
}

// "primary, rotated 90°" (empty if neither).
static std::wstring PathFlagsText(const DisplayConfig& cfg, const DISPLAYCONFIG_PATH_INFO& p) {
    std::wstring s;
    auto add = [&](const WCHAR* t) { s += (s.empty() ? L"" : L", ") + std::wstring(t); };
    UINT32 si = p.sourceInfo.modeInfoIdx;
    if (si < cfg.modes.size() && cfg.modes[si].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE &&
        cfg.modes[si].sourceMode.position.x == 0 && cfg.modes[si].sourceMode.position.y == 0)
        add(L"primary");
    if (p.targetInfo.rotation == DISPLAYCONFIG_ROTATION_ROTATE90) add(L"rotated 90°");
    if (p.targetInfo.rotation == DISPLAYCONFIG_ROTATION_ROTATE180) add(L"rotated 180°");
    if (p.targetInfo.rotation == DISPLAYCONFIG_ROTATION_ROTATE270) add(L"rotated 270°");
    return s;
}

static std::wstring NumberText(const std::wstring& id) {
    DWORD n = MonitorNumber(id);
    return n ? std::to_wstring(n) : L"?";
}

// Input rows in monitor-number order, so they read the same in every layout.
static void SortInputsByNumber(DisplayConfig& cfg) {
    std::stable_sort(cfg.inputs.begin(), cfg.inputs.end(), [](const InputRec& a, const InputRec& b) {
        DWORD na = MonitorNumber(a.monitorId), nb = MonitorNumber(b.monitorId);
        return (na ? na : MAXDWORD) < (nb ? nb : MAXDWORD);
    });
}

// ---- Arrangement picture: the selected layout drawn like Windows Display settings ----

static const WCHAR* kPictureClass = L"MonitorProfilesArrangement";

static void DrawMonitorBox(HDC dc, const EditDlgState* st, RECT r, const std::wstring& number,
                           const std::vector<std::wstring>& lines, bool selected, bool off,
                           const std::vector<int>& prio = {}) {
    COLORREF fill = GetSysColor(off ? COLOR_3DFACE : selected ? COLOR_HIGHLIGHT : COLOR_WINDOW);
    COLORREF text = GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : off ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT);
    if (off && selected) {
        fill = GetSysColor(COLOR_HIGHLIGHT);
        text = GetSysColor(COLOR_HIGHLIGHTTEXT);
    }
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(off && !selected ? PS_DOT : PS_SOLID, 1, GetSysColor(COLOR_WINDOWTEXT));
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);

    SetTextColor(dc, text);
    TEXTMETRICW tm;
    SelectObject(dc, st->font);
    GetTextMetricsW(dc, &tm);
    int lineH = tm.tmHeight;
    SelectObject(dc, st->bigFont);
    GetTextMetricsW(dc, &tm);
    int bigH = number.empty() ? 0 : tm.tmHeight;

    RECT t = r;
    InflateRect(&t, -S(4), -S(2));
    int avail = t.bottom - t.top;
    std::vector<std::wstring> rows = lines;
    // The number goes in the top-left corner; a box too short for it gets "1  Name" instead.
    int numW = 0;
    if (bigH && bigH > avail && !rows.empty()) {
        rows[0] = number + L"  " + rows[0];
        bigH = 0;
    }
    if (bigH) {
        SIZE sz;
        if (GetTextExtentPoint32W(dc, number.c_str(), (int)number.size(), &sz)) numW = sz.cx;
        RECT nr = {t.left + S(2), t.top, t.right, t.top + bigH};
        DrawTextW(dc, number.c_str(), -1, &nr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    }
    // Too many lines: keep the most important (lowest prio; default: in order), shown in their order.
    size_t n = std::min(rows.size(), (size_t)std::max(1, avail / std::max(1, lineH)));
    std::vector<size_t> order(rows.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return (a < prio.size() ? prio[a] : (int)a) < (b < prio.size() ? prio[b] : (int)b);
    });
    order.resize(n);
    std::sort(order.begin(), order.end());

    // Lines are centred in the whole box; those level with the number keep clear of it on both sides.
    int y = t.top + std::max(0, (avail - (int)n * lineH) / 2);
    SelectObject(dc, st->font);
    for (size_t i : order) {
        RECT lr = {t.left, y, t.right, y + lineH};
        if (numW && y < t.top + bigH) InflateRect(&lr, -(numW + S(6)), 0);
        std::wstring s = rows[i];
        SIZE sz;
        size_t code = s.rfind(L" (0x");  // too wide: drop the "(0x0F)" before cutting the text short
        if (code != std::wstring::npos && GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz) &&
            sz.cx > lr.right - lr.left)
            s.erase(code);
        DrawTextW(dc, s.c_str(), -1, &lr, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        y += lineH;
    }
}

static void PaintPicture(EditDlgState* st, HDC dc, const RECT& rc) {
    st->hits.clear();
    FillRect(dc, &rc, GetSysColorBrush(COLOR_APPWORKSPACE));
    FrameRect(dc, &rc, GetSysColorBrush(COLOR_3DSHADOW));
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dc, st->font);
    const LayoutEntry* le = st->sel >= 0 ? &st->e[st->sel] : nullptr;
    if (!le || !le->loaded) {
        RECT t = rc;
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        DrawTextW(dc, le ? L"Cannot read this layout file" : L"No saved layouts", -1, &t,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldFont);
        return;
    }
    const DisplayConfig& cfg = le->cfg;
    auto isConnected = [&](const std::wstring& id) {
        for (auto& c : st->connected)
            if (_wcsicmp(c.id.c_str(), id.c_str()) == 0) return true;
        return false;
    };
    auto inputOf = [&](const std::wstring& id) -> UINT32 {
        for (auto& r : cfg.inputs)
            if (_wcsicmp(r.monitorId, id.c_str()) == 0) return r.code;
        return 0;
    };

    struct Mon {
        std::wstring id;
        LONG x, y;
        LONG w, h;
        std::vector<std::wstring> lines;
        std::vector<int> prio;  // which lines to keep when the box is small: lower first
    };
    std::vector<Mon> on;
    for (size_t i = 0; i < cfg.paths.size(); ++i) {
        const auto& p = cfg.paths[i];
        UINT32 si = p.sourceInfo.modeInfoIdx;
        if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE) || si >= cfg.modes.size() ||
            cfg.modes[si].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            continue;
        const auto& sm = cfg.modes[si].sourceMode;
        Mon m = {i < cfg.monitorIds.size() ? cfg.monitorIds[i] : L"", sm.position.x, sm.position.y,
                 (LONG)sm.width, (LONG)sm.height, {}, {}};
        auto line = [&](const std::wstring& s, int pr) {
            m.lines.push_back(s);
            m.prio.push_back(pr);
        };
        line(MonitorLabel(cfg, m.id), 0);
        line(ModeText(cfg, p), 3);
        std::wstring extra = PathFlagsText(cfg, p);
        auto add = [&](const WCHAR* s) { extra += (extra.empty() ? L"" : L", ") + std::wstring(s); };
        for (auto& o : on)
            if (o.x == m.x && o.y == m.y && o.w == m.w && o.h == m.h) add(L"duplicate");
        if (!isConnected(m.id)) add(L"not connected");
        if (!extra.empty()) line(extra, 2);
        if (UINT32 c = inputOf(m.id)) line(L"→ " + InputName(c, m.id), 1);
        on.push_back(m);
    }
    std::vector<const InputRec*> off;  // monitors this layout turns off
    for (auto& r : cfg.inputs) {
        bool inLayout = false;
        for (auto& id : cfg.monitorIds)
            if (_wcsicmp(id.c_str(), r.monitorId) == 0) inLayout = true;
        if (!inLayout) off.push_back(&r);
    }

    const int pad = S(10), offH = S(38), stripH = off.empty() ? 0 : offH + S(8);
    RECT area = {rc.left + pad, rc.top + pad, rc.right - pad, rc.bottom - pad - stripH};
    if (!on.empty() && area.right > area.left && area.bottom > area.top) {
        LONG x0 = on[0].x, y0 = on[0].y, x1 = on[0].x + on[0].w, y1 = on[0].y + on[0].h;
        for (auto& m : on) {
            x0 = std::min(x0, m.x);
            y0 = std::min(y0, m.y);
            x1 = std::max(x1, m.x + m.w);
            y1 = std::max(y1, m.y + m.h);
        }
        double sc = std::min((double)(area.right - area.left) / std::max<LONG>(1, x1 - x0),
                             (double)(area.bottom - area.top) / std::max<LONG>(1, y1 - y0));
        int ox = area.left + (int)((area.right - area.left - (x1 - x0) * sc) / 2);
        int oy = area.top + (int)((area.bottom - area.top - (y1 - y0) * sc) / 2);
        const int gap = S(2), minSide = S(28), dupStep = S(6);
        for (size_t i = 0; i < on.size(); ++i) {
            const Mon& m = on[i];
            RECT r = {ox + (int)((m.x - x0) * sc) + gap, oy + (int)((m.y - y0) * sc) + gap,
                      ox + (int)((m.x - x0 + m.w) * sc) - gap, oy + (int)((m.y - y0 + m.h) * sc) - gap};
            // Keep tiny monitors (next to a huge one) clickable and readable.
            if (r.right - r.left < minSide) {
                int c = (r.left + r.right) / 2;
                r.left = c - minSide / 2;
                r.right = c + minSide / 2;
            }
            if (r.bottom - r.top < minSide) {
                int c = (r.top + r.bottom) / 2;
                r.top = c - minSide / 2;
                r.bottom = c + minSide / 2;
            }
            // Duplicates (clone mode) sit on the same spot: fan them out so each one shows.
            int dup = 0;
            for (size_t j = 0; j < i; ++j)
                if (on[j].x == m.x && on[j].y == m.y && on[j].w == m.w && on[j].h == m.h) ++dup;
            OffsetRect(&r, dup * dupStep, dup * dupStep);
            DrawMonitorBox(dc, st, r, NumberText(m.id), m.lines, _wcsicmp(st->selMon.c_str(), m.id.c_str()) == 0,
                           false, m.prio);
            st->hits.push_back({r, m.id});
        }
    }
    int x = rc.left + pad;
    const int offW = S(170);
    for (const InputRec* r : off) {
        if (x + offW > rc.right - pad) break;
        RECT b = {x, rc.bottom - pad - offH, x + offW, rc.bottom - pad};
        std::vector<std::wstring> lines = {NumberText(r->monitorId) + L"  " + r->name + L" - off"};
        if (r->code) lines.push_back(L"→ " + InputName(r->code, r->monitorId));
        DrawMonitorBox(dc, st, b, L"", lines, _wcsicmp(st->selMon.c_str(), r->monitorId) == 0, true);
        st->hits.push_back({b, r->monitorId});
        x += offW + S(8);
    }
    SelectObject(dc, oldFont);
}

// Highlights monitor `id` in the picture and moves the focus to its input row.
static void SelectMonitor(EditDlgState* st, const std::wstring& id) {
    st->selMon = id;
    InvalidateRect(st->picture, nullptr, FALSE);
    if (st->sel < 0) return;
    const auto& inputs = st->e[st->sel].cfg.inputs;
    for (size_t i = 0; i < inputs.size() && i < st->combos.size(); ++i)
        if (_wcsicmp(inputs[i].monitorId, id.c_str()) == 0) SetFocus(st->combos[i]);
}

static LRESULT CALLBACK PictureProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (EditDlgState*)GetWindowLongPtrW(GetParent(h), GWLP_USERDATA);
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);  // draw off-screen: no flicker
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        if (st) PaintPicture(st, mem, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (st) {
            POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
            for (size_t i = st->hits.size(); i-- > 0;)  // topmost (drawn last) first
                if (PtInRect(&st->hits[i].rc, pt)) {
                    SelectMonitor(st, st->hits[i].id);
                    break;
                }
        }
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---- Identify: show each screen's number on the screen itself for a few seconds ----

static const WCHAR* kIdentifyClass = L"MonitorProfilesIdentify";

struct IdentifyInfo {
    std::wstring number;
    std::vector<std::wstring> lines;  // name, mode, flags, like the Edit layouts picture
};

static const int kIdentifyNumberH = 140, kIdentifyLineH = 20, kIdentifyW = 240;

static LRESULT CALLBACK IdentifyProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* info = (IdentifyInfo*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
        break;
    case WM_TIMER:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
        DestroyWindow(h);  // closes itself after a few seconds, or when clicked
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        FillRect(dc, &rc, GetSysColorBrush(COLOR_HIGHLIGHT));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(COLOR_HIGHLIGHTTEXT));
        if (info) {
            HFONT numberFont = CreateFontW(-S(kIdentifyNumberH * 4 / 5), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0,
                                           DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            HFONT nameFont = DialogFont();
            RECT nr = {rc.left, rc.top + S(6), rc.right, rc.top + S(kIdentifyNumberH)};
            HGDIOBJ old = SelectObject(dc, numberFont);
            DrawTextW(dc, info->number.c_str(), -1, &nr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, nameFont);
            int y = nr.bottom;
            for (auto& line : info->lines) {
                RECT tr = {rc.left + S(8), y, rc.right - S(8), y + S(kIdentifyLineH)};
                DrawTextW(dc, line.c_str(), -1, &tr,
                          DT_CENTER | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                y += S(kIdentifyLineH);
            }
            SelectObject(dc, old);
            DeleteObject(numberFont);
            DeleteObject(nameFont);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCDESTROY:
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        delete info;
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static BOOL CALLBACK IdentifyMonitorProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    const auto* cur = (const DisplayConfig*)lp;
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hm, &mi)) return TRUE;
    // Every monitor showing this part of the desktop (more than one in duplicate mode).
    auto* info = new IdentifyInfo;
    std::vector<size_t> here;
    for (size_t i = 0; i < cur->paths.size() && i < cur->monitorIds.size(); ++i)
        if (_wcsicmp(SourceGdiName(cur->paths[i]).c_str(), mi.szDevice) == 0) here.push_back(i);
    for (size_t i : here) {
        const auto& p = cur->paths[i];
        std::wstring num = NumberText(cur->monitorIds[i]);
        bool first = info->number.empty();
        info->number += (first ? L"" : L" / ") + num;
        if (!first) info->lines.push_back(L"");  // gap between duplicates
        info->lines.push_back((here.size() > 1 ? num + L":  " : L"") + MonitorFriendlyName(p));
        info->lines.push_back(ModeText(*cur, p));
        std::wstring flags = PathFlagsText(*cur, p);
        if (here.size() > 1) flags += (flags.empty() ? L"" : L", ") + std::wstring(L"duplicate");
        if (!flags.empty()) info->lines.push_back(flags);
    }
    if (info->number.empty()) info->number = L"?";
    const int width = S(kIdentifyW), margin = S(32),
              height = S(kIdentifyNumberH) + (int)info->lines.size() * S(kIdentifyLineH) + S(12);
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kIdentifyClass, L"", WS_POPUP,
                             mi.rcMonitor.left + margin, mi.rcMonitor.bottom - margin - height, width, height,
                             nullptr, nullptr, GetModuleHandleW(nullptr), info);
    if (!w) {
        delete info;
        return TRUE;
    }
    ShowWindow(w, SW_SHOWNOACTIVATE);
    SetTimer(w, 1, 3000, nullptr);
    return TRUE;
}

// Shows the stable number (and name) of every monitor on the desktop, on that monitor.
static void IdentifyMonitors() {
    WNDCLASSW wc = {};
    if (!GetClassInfoW(GetModuleHandleW(nullptr), kIdentifyClass, &wc)) {
        wc.lpfnWndProc = IdentifyProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = kIdentifyClass;
        RegisterClassW(&wc);
    }
    for (int i = 0; i < 64; ++i) {  // pressed again while showing: start over
        HWND w = FindWindowW(kIdentifyClass, nullptr);
        if (!w) break;
        DestroyWindow(w);
    }
    NumberCurrentMonitors();
    DisplayConfig cur;
    if (QueryConfig(QDC_ONLY_ACTIVE_PATHS, cur) != ERROR_SUCCESS) return;
    EnumDisplayMonitors(nullptr, nullptr, IdentifyMonitorProc, (LPARAM)&cur);
}

static const MonitorScan* FindScan(const EditDlgState* st, const WCHAR* id) {
    for (auto& m : st->scan)
        if (_wcsicmp(m.id.c_str(), id) == 0) return &m;
    return nullptr;
}

static void MonitorPresence(const EditDlgState* st, const WCHAR* id, bool& connected, bool& active) {
    connected = active = false;
    for (auto& c : st->connected)
        if (_wcsicmp(c.id.c_str(), id) == 0) {
            connected = true;
            active = c.active;
        }
}

// A laptop's own screen: no input to switch, and no DDC/CI.
static bool IsBuiltInPanel(const DisplayConfig& cfg, const WCHAR* id) {
    for (size_t i = 0; i < cfg.paths.size() && i < cfg.monitorIds.size(); ++i) {
        if (_wcsicmp(cfg.monitorIds[i].c_str(), id) != 0) continue;
        switch (cfg.paths[i].targetInfo.outputTechnology) {
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS:
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:
        case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED:
            return true;
        default:
            break;
        }
    }
    return false;
}

// Known not to answer DDC/CI (a laptop panel, or DDC/CI off in the monitor's menu): read just now if the
// monitor is on, else remembered from when it was on, or a built-in panel.
static bool KnownNoDdc(const EditDlgState* st, const DisplayConfig& cfg, const InputRec& r, const MonitorScan* s) {
    bool connected, active;
    MonitorPresence(st, r.monitorId, connected, active);
    if (connected && active && st->scanned) return !s || !s->current;
    return IsBuiltInPanel(cfg, r.monitorId) || RememberedNoDdc(r.monitorId);
}

static std::wstring InputRowLabel(const EditDlgState* st, const DisplayConfig& cfg, const InputRec& r,
                                  const MonitorScan* s) {
    bool inLayout = false, isConnected, active;
    for (auto& id : cfg.monitorIds)
        if (_wcsicmp(id.c_str(), r.monitorId) == 0) inLayout = true;
    MonitorPresence(st, r.monitorId, isConnected, active);
    std::wstring label = NumberText(r.monitorId) + L"   " + (s ? s->name : std::wstring(r.name));
    if (!inLayout) label += L" - off in layout";
    bool noDdc = KnownNoDdc(st, cfg, r, s);
    if (!isConnected) label += noDdc ? L" (not connected, no DDC/CI)" : L" (not connected)";
    else if (noDdc) label += L" (no DDC/CI)";
    return label;
}

// Choices: what the monitor reports, else the list remembered from when it was last on, else (only when the
// monitor could not be asked, e.g. it is off) the common MCCS codes; plus the saved and current values.
// A monitor that is on and did not answer DDC/CI gets no guessed codes.
static void FillInputCombo(HWND c, const InputRec& r, const MonitorScan* s, bool noDdc) {
    static const UINT32 kCommon[] = {0x0F, 0x10, 0x11, 0x12, 0x03, 0x01};
    std::vector<UINT32> codes = (s && !s->inputs.empty()) ? s->inputs : CachedInputList(r.monitorId);
    if (codes.empty() && !noDdc) codes.assign(std::begin(kCommon), std::end(kCommon));
    for (UINT32 extra : {r.code, s ? s->current : 0u})
        if (extra && std::find(codes.begin(), codes.end(), extra) == codes.end()) codes.push_back(extra);
    auto add = [&](const std::wstring& text, UINT32 code) {
        LRESULT idx = SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)text.c_str());
        SendMessageW(c, CB_SETITEMDATA, idx, code);
        if (code == r.code) SendMessageW(c, CB_SETCURSEL, idx, 0);
    };
    add(L"Don't change", 0);
    for (UINT32 code : codes) add(InputName(code, r.monitorId) + (s && s->current == code ? L"  - now" : L""), code);
}

// Pulls what the user changed in the right-hand pane back into the selected entry.
static void StorePane(EditDlgState* st) {
    if (st->sel < 0) return;
    LayoutEntry& le = st->e[st->sel];
    le.hotkey = (WORD)SendMessageW(st->hotkey, HKM_GETHOTKEY, 0, 0);
    for (size_t i = 0; i < st->combos.size() && i < le.cfg.inputs.size(); ++i) {
        LRESULT sel = SendMessageW(st->combos[i], CB_GETCURSEL, 0, 0);
        UINT32 code = sel == CB_ERR ? 0 : (UINT32)SendMessageW(st->combos[i], CB_GETITEMDATA, sel, 0);
        if (code != le.cfg.inputs[i].code) {
            le.cfg.inputs[i].code = code;
            le.dirty = true;
        }
    }
}

static void ShowPane(EditDlgState* st) {
    for (HWND w : st->rowWnds) DestroyWindow(w);
    st->rowWnds.clear();
    st->combos.clear();

    LayoutEntry* le = st->sel >= 0 ? &st->e[st->sel] : nullptr;
    std::wstring note = L"Click a monitor to pick its input below.";
    std::wstring missing = le && le->loaded ? MissingText(MissingMonitors(le->cfg, st->connected)) : L"";
    if (le && !le->loaded) note = L"Update this layout with the current one, or delete it.";
    else if (le && le->updated) note = L"Updated from the current layout; saved when you press OK.";
    else if (!missing.empty()) note = L"Cannot be applied now: " + missing + L".";
    SetWindowTextW(st->note, le ? note.c_str() : L"");
    InvalidateRect(st->picture, nullptr, FALSE);

    bool hkOn = SendMessageW(st->hkEnable, BM_GETCHECK, 0, 0) == BST_CHECKED;
    EnableWindow(st->rename, le && le->loaded);
    EnableWindow(st->update, le && st->scanned);  // no DDC/CI from two threads at once
    EnableWindow(st->del, le != nullptr);
    EnableWindow(st->hotkey, le && hkOn);
    EnableWindow(st->hkClear, le && hkOn);
    SendMessageW(st->hotkey, HKM_SETHOTKEY, le ? le->hotkey : 0, 0);
    SetWindowTextW(st->inputsHdr, st->scanned
                                      ? L"Switch monitor inputs when this layout is applied (DDC/CI):"
                                      : L"Reading monitors over DDC/CI, please wait...");
    if (!le || !le->loaded) return;

    HWND prev = st->inputsHdr;  // keep the rows in tab order after the header
    for (size_t i = 0; i < le->cfg.inputs.size(); ++i) {
        const InputRec& r = le->cfg.inputs[i];
        const MonitorScan* s = FindScan(st, r.monitorId);
        int y = st->rowsTop + (int)i * kInputRowH;
        HWND l = AddControl(st->dlg, L"STATIC", InputRowLabel(st, le->cfg, r, s).c_str(),
                            SS_ENDELLIPSIS | SS_NOPREFIX, st->paneX, y + 4, 214, 20, 0, st->font);
        HWND c = AddControl(st->dlg, L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, st->paneX + 220,
                            y, st->paneW - 220, 240, kIdcCombo + (int)i, st->font);
        bool noDdc = KnownNoDdc(st, le->cfg, r, s);
        FillInputCombo(c, r, s, noDdc);
        if (SendMessageW(c, CB_GETCOUNT, 0, 0) <= 1) EnableWindow(c, FALSE);  // only "Don't change"
        SetWindowPos(l, prev, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(c, l, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        prev = c;
        st->rowWnds.push_back(l);
        st->rowWnds.push_back(c);
        st->combos.push_back(c);
    }
}

// Rebuilds the layout list (without deleted entries) and keeps st->sel selected, or the first one.
static void FillList(EditDlgState* st) {
    SendMessageW(st->list, LB_RESETCONTENT, 0, 0);
    int selPos = -1;
    for (size_t i = 0; i < st->e.size(); ++i) {
        const LayoutEntry& le = st->e[i];
        if (le.deleted) continue;
        std::wstring t = le.name;
        if (le.loaded && !st->curSig.empty() && Signature(le.cfg) == st->curSig) t += L"  (current)";
        LRESULT pos = SendMessageW(st->list, LB_ADDSTRING, 0, (LPARAM)t.c_str());
        SendMessageW(st->list, LB_SETITEMDATA, pos, (LPARAM)i);
        if ((int)i == st->sel) selPos = (int)pos;
    }
    if (selPos < 0 && SendMessageW(st->list, LB_GETCOUNT, 0, 0) > 0) selPos = 0;
    st->sel = selPos >= 0 ? (int)SendMessageW(st->list, LB_GETITEMDATA, selPos, 0) : -1;
    SendMessageW(st->list, LB_SETCURSEL, selPos, 0);
}

static void EditRename(EditDlgState* st) {
    if (st->sel < 0) return;
    StorePane(st);
    LayoutEntry& le = st->e[st->sel];
    std::wstring name = le.name;
    EnableWindow(st->dlg, FALSE);
    bool ok = PromptText(L"Rename layout", L"New name:", name);
    EnableWindow(st->dlg, TRUE);
    SetForegroundWindow(st->dlg);
    if (!ok) return;
    name = SanitizeName(name);
    if (name.empty() || name == le.name) return;
    for (size_t i = 0; i < st->e.size(); ++i)
        if ((int)i != st->sel && !st->e[i].deleted && _wcsicmp(st->e[i].name.c_str(), name.c_str()) == 0) {
            MessageBoxW(st->dlg, (L"A layout named \"" + st->e[i].name + L"\" already exists.").c_str(),
                        L"Rename layout", MB_OK | MB_ICONWARNING);
            return;
        }
    le.name = name;
    FillList(st);
    ShowPane(st);
}

static void EditUpdate(EditDlgState* st) {
    if (st->sel < 0) return;
    StorePane(st);
    LayoutEntry& le = st->e[st->sel];
    DisplayConfig cfg;
    std::wstring err;
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    bool ok = CaptureCurrent(cfg, le.loaded ? &le.cfg : nullptr, err);  // keeps the input choices shown
    SetCursor(old);
    if (!ok) {
        MessageBoxW(st->dlg, err.c_str(), L"Update layout", MB_OK | MB_ICONWARNING);
        return;
    }
    EnsureInputRecs(cfg, &st->scan, &st->connected);
    SortInputsByNumber(cfg);
    le.cfg = cfg;
    le.loaded = le.dirty = le.updated = true;
    FillList(st);
    ShowPane(st);
}

static void EditDelete(EditDlgState* st) {
    if (st->sel < 0) return;
    StorePane(st);
    st->e[st->sel].deleted = true;
    int next = -1;
    for (int i = st->sel + 1; i < (int)st->e.size() && next < 0; ++i)
        if (!st->e[i].deleted) next = i;
    for (int i = st->sel - 1; i >= 0 && next < 0; --i)
        if (!st->e[i].deleted) next = i;
    st->sel = next;
    FillList(st);
    ShowPane(st);
}

static bool CheckHotkeys(EditDlgState* st) {
    for (size_t i = 0; i < st->e.size(); ++i)
        for (size_t j = i + 1; j < st->e.size(); ++j) {
            const LayoutEntry &a = st->e[i], &b = st->e[j];
            if (a.deleted || b.deleted || !a.hotkey || a.hotkey != b.hotkey) continue;
            MessageBoxW(st->dlg,
                        (HotkeyText(a.hotkey) + L" is used by both \"" + a.name + L"\" and \"" + b.name + L"\".")
                            .c_str(),
                        L"Hotkeys", MB_OK | MB_ICONWARNING);
            st->sel = (int)j;
            FillList(st);
            ShowPane(st);
            SetFocus(st->hotkey);
            return false;
        }
    return true;
}

// Every monitor any layout knows, plus everything connected now: one input row each at most.
static int InputRowsNeeded(const EditDlgState* st) {
    std::vector<std::wstring> ids;
    auto addId = [&](const std::wstring& id) {
        for (auto& x : ids)
            if (_wcsicmp(x.c_str(), id.c_str()) == 0) return;
        ids.push_back(id);
    };
    for (auto& c : st->connected) addId(c.id);
    for (auto& le : st->e)
        for (auto& r : le.cfg.inputs) addId(r.monitorId);
    return std::max<int>(1, (int)ids.size());
}

// Makes the window taller (moving what is below the input rows down) when a new monitor needs a row.
static void EnsureRowRoom(EditDlgState* st) {
    int need = InputRowsNeeded(st);
    if (need <= st->rowCap) return;
    int dy = S((need - st->rowCap) * kInputRowH);
    st->rowCap = need;
    auto moveBy = [&](HWND c, bool grow) {
        RECT r;
        GetWindowRect(c, &r);
        MapWindowPoints(nullptr, st->dlg, (POINT*)&r, 2);
        if (grow)
            SetWindowPos(c, nullptr, 0, 0, r.right - r.left, r.bottom - r.top + dy, SWP_NOMOVE | SWP_NOZORDER);
        else
            SetWindowPos(c, nullptr, r.left, r.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    };
    moveBy(st->list, true);
    moveBy(st->hkEnable, false);
    moveBy(GetDlgItem(st->dlg, IDOK), false);
    moveBy(GetDlgItem(st->dlg, IDCANCEL), false);
    RECT w;
    GetWindowRect(st->dlg, &w);
    SetWindowPos(st->dlg, nullptr, 0, 0, w.right - w.left, w.bottom - w.top + dy, SWP_NOMOVE | SWP_NOZORDER);
}

// Reads every monitor over DDC/CI on a worker thread; WM_SCAN_DONE brings the result back.
static void StartScan(EditDlgState* st) {
    if (st->job) {  // one at a time: DDC/CI from two threads at once confuses monitors
        st->rescan = true;
        return;
    }
    st->scanned = false;
    st->job = new ScanJob;
    st->job->notify = st->dlg;
    st->job->gen = ++st->scanGen;
    HANDLE th = CreateThread(nullptr, 0, ScanThread, st->job, 0, nullptr);
    if (th) {
        CloseHandle(th);
    } else {  // no thread: show what we have
        delete st->job;
        st->job = nullptr;
        st->scanned = true;
    }
}

// Displays were plugged in, unplugged, turned on or off, or rearranged while the dialog is open.
static void OnDisplaysChanged(EditDlgState* st) {
    StorePane(st);  // before the input rows change under the combo boxes
    st->connected = ConnectedMonitors();
    NumberCurrentMonitors();  // a monitor seen for the first time gets its number now
    DisplayConfig cur;
    st->curSig = QueryConfig(QDC_ONLY_ACTIVE_PATHS, cur) == ERROR_SUCCESS ? Signature(cur) : L"";
    for (auto& le : st->e)
        if (le.loaded) {
            EnsureInputRecs(le.cfg, &st->scan, &st->connected);
            SortInputsByNumber(le.cfg);
        }
    EnsureRowRoom(st);
    FillList(st);
    StartScan(st);
    ShowPane(st);
}

static LRESULT CALLBACK EditDlgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (EditDlgState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (msg == WM_SCAN_DONE && st) {
        if (!st->job || (int)wp != st->job->gen) return 0;
        StorePane(st);
        st->scan = st->job->result;  // the thread is done with it
        ReleaseScanJob(st->job);
        st->job = nullptr;
        st->scanned = true;
        if (st->rescan) {
            st->rescan = false;
            StartScan(st);
        }
        ShowPane(st);
        return 0;
    }
    switch (msg) {
    case WM_DEVICECHANGE:  // DBT_DEVNODES_CHANGED: e.g. a monitor plugged in that Windows did not turn on
        if (wp != 0x0007) break;
        [[fallthrough]];
    case WM_DISPLAYCHANGE:
        // These come in bursts while Windows settles; act once it is quiet.
        if (st) SetTimer(h, kDisplayChangeTimer, 800, nullptr);
        break;
    case WM_TIMER:
        if (st && wp == kDisplayChangeTimer) {
            KillTimer(h, kDisplayChangeTimer);
            OnDisplaysChanged(st);
            return 0;
        }
        break;
    case WM_COMMAND:
        if (st && LOWORD(wp) >= kIdcCombo && st->sel >= 0) {
            size_t i = LOWORD(wp) - kIdcCombo;
            const auto& inputs = st->e[st->sel].cfg.inputs;
            if (i < inputs.size() && HIWORD(wp) == CBN_SETFOCUS) {
                st->selMon = inputs[i].monitorId;  // keep the picture in step with the focused row
                InvalidateRect(st->picture, nullptr, FALSE);
            } else if (HIWORD(wp) == CBN_SELCHANGE) {
                StorePane(st);  // show the new target input in the picture right away
                InvalidateRect(st->picture, nullptr, FALSE);
            }
            return 0;
        }
        switch (LOWORD(wp)) {
        case IDC_EL_LIST:
            if (HIWORD(wp) == LBN_SELCHANGE) {
                StorePane(st);
                LRESULT pos = SendMessageW(st->list, LB_GETCURSEL, 0, 0);
                st->sel = pos == LB_ERR ? -1 : (int)SendMessageW(st->list, LB_GETITEMDATA, pos, 0);
                ShowPane(st);
            }
            return 0;
        case IDC_EL_RENAME: EditRename(st); return 0;
        case IDC_EL_UPDATE: EditUpdate(st); return 0;
        case IDC_EL_DELETE: EditDelete(st); return 0;
        case IDC_EL_IDENTIFY: IdentifyMonitors(); return 0;
        case IDC_EL_HKCLEAR:
            SendMessageW(st->hotkey, HKM_SETHOTKEY, 0, 0);
            SetFocus(st->hotkey);
            return 0;
        case IDC_EL_HKENABLE:
            StorePane(st);
            ShowPane(st);
            return 0;
        case IDOK:
            StorePane(st);
            if (!CheckHotkeys(st)) return 0;
            st->hotkeysOn = SendMessageW(st->hkEnable, BM_GETCHECK, 0, 0) == BST_CHECKED;
            st->ok = true;
            st->done = true;
            DestroyWindow(h);
            return 0;
        case IDCANCEL:
            st->done = true;
            DestroyWindow(h);
            return 0;
        }
        break;
    case WM_CLOSE:
        st->done = true;
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Writes what the dialog changed. Returns a description of anything that could not be saved.
static std::wstring CommitLayoutEdits(std::vector<LayoutEntry>& e) {
    std::wstring errs;
    for (auto& x : e) {
        if (x.deleted || !x.loaded || (x.name == x.orig && !x.dirty)) continue;
        if (x.name != x.orig && _wcsicmp(x.name.c_str(), x.orig.c_str()) == 0)  // only the case changed
            MoveFileExW(ProfilePath(x.orig).c_str(), ProfilePath(x.name).c_str(), 0);
        std::wstring err;
        if (!WriteProfile(x.name, x.cfg, err)) {
            errs += (errs.empty() ? L"" : L" ") + x.name + L": " + err + L".";
            x.name = x.orig;  // keep the old file under its old name
        }
    }
    // Files of deleted or renamed layouts, unless another layout now uses that name (contents are in memory
    // and were just written above).
    auto kept = [&](const std::wstring& n) {
        for (auto& x : e)
            if (!x.deleted && _wcsicmp(x.name.c_str(), n.c_str()) == 0) return true;
        return false;
    };
    for (auto& x : e)
        if ((x.deleted || x.name != x.orig) && !kept(x.orig)) DeleteFileW(ProfilePath(x.orig).c_str());

    for (auto& x : e) DeleteProfileHotkey(x.orig);
    for (auto& x : e)
        if (!x.deleted) SetProfileHotkey(x.name, x.hotkey);
    SetSetting(L"HotkeysConfigured", 1);
    return errs;
}

// Shows the Edit layouts window for `profiles` and saves the changes on OK. Returns an error message,
// or "" when everything went through (or the dialog was cancelled).
static std::wstring EditLayouts(const std::vector<std::wstring>& profiles) {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_HOTKEY_CLASS};
    InitCommonControlsEx(&icc);
    RegisterDialogClass(L"MonitorProfilesEdit", EditDlgProc);
    WNDCLASSW pc = {};
    if (!GetClassInfoW(GetModuleHandleW(nullptr), kPictureClass, &pc)) {
        pc.style = CS_HREDRAW | CS_VREDRAW;
        pc.lpfnWndProc = PictureProc;
        pc.hInstance = GetModuleHandleW(nullptr);
        pc.hCursor = LoadCursor(nullptr, IDC_HAND);
        pc.lpszClassName = kPictureClass;
        RegisterClassW(&pc);
    }

    EditDlgState st;
    st.connected = ConnectedMonitors();  // fast (no DDC/CI); enough to size the window and name monitors
    DisplayConfig cur;
    std::vector<std::wstring> numberIds;  // monitors on the desktop now first, left to right
    if (QueryConfig(QDC_ONLY_ACTIVE_PATHS, cur) == ERROR_SUCCESS) {
        st.curSig = Signature(cur);
        numberIds = IdsByPosition(cur);
    }
    for (auto& c : st.connected) numberIds.push_back(c.id);
    for (size_t i = 0; i < profiles.size(); ++i) {
        LayoutEntry le;
        le.orig = le.name = profiles[i];
        le.loaded = LoadProfile(profiles[i], le.cfg);
        if (le.loaded) {
            EnsureInputRecs(le.cfg, nullptr, &st.connected);
            for (auto& id : IdsByPosition(le.cfg)) numberIds.push_back(id);
            for (auto& r : le.cfg.inputs) numberIds.push_back(r.monitorId);
        }
        le.hotkey = GetProfileHotkey(profiles[i], i);
        st.e.push_back(le);
    }
    NumberMonitors(numberIds);
    for (auto& le : st.e) SortInputsByNumber(le.cfg);

    // Size for the biggest case: every monitor any layout knows, plus everything connected now
    // ("Update with current" can only bring in monitors from those). Grows if more are plugged in.
    int rows = st.rowCap = InputRowsNeeded(&st);

    const int W = 720, listW = 200;
    st.paneX = 12 + listW + 12;
    st.paneW = W - 12 - st.paneX;
    int y = 12;
    int picY = y, picH = 200;
    y += picH + 4;
    int noteY = y;
    y += 20 + 6;
    int btnY = y;
    y += 26 + 14;
    int hkY = y;
    y += 24 + 16;
    int hdrY = y;
    y += 26;
    st.rowsTop = y;
    int paneBottom = y + rows * kInputRowH;
    int bottomY = paneBottom + 12;
    int H = bottomY + 28 + 12;

    st.font = DialogFont();
    LOGFONTW lf = {};
    GetObjectW(st.font, sizeof(lf), &lf);
    lf.lfHeight = lf.lfHeight * 9 / 5;
    lf.lfWeight = FW_BOLD;
    st.bigFont = CreateFontIndirectW(&lf);
    st.dlg = CreateDialogWindow(L"MonitorProfilesEdit", L"Edit layouts", S(W), S(H), &st);
    st.list = AddControl(st.dlg, L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 12,
                         12, listW, paneBottom - 12, IDC_EL_LIST, st.font, WS_EX_CLIENTEDGE);
    st.picture = AddControl(st.dlg, kPictureClass, L"", 0, st.paneX, picY, st.paneW, picH, 0, st.font);
    st.note = AddControl(st.dlg, L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS, st.paneX, noteY, st.paneW, 20, 0,
                         st.font);
    st.rename = AddControl(st.dlg, L"BUTTON", L"&Rename...", WS_TABSTOP, st.paneX, btnY, 96, 26, IDC_EL_RENAME,
                           st.font);
    st.update = AddControl(st.dlg, L"BUTTON", L"&Update with current", WS_TABSTOP, st.paneX + 102, btnY, 150, 26,
                           IDC_EL_UPDATE, st.font);
    st.del = AddControl(st.dlg, L"BUTTON", L"&Delete", WS_TABSTOP, st.paneX + 258, btnY, 80, 26, IDC_EL_DELETE,
                        st.font);
    // Not tied to the selected layout: shows the numbers of the screens that are on right now.
    AddControl(st.dlg, L"BUTTON", L"&Identify", WS_TABSTOP, st.paneX + st.paneW - 90, btnY, 90, 26, IDC_EL_IDENTIFY,
               st.font);
    // Label right-aligned so it sits against the box.
    AddControl(st.dlg, L"STATIC", L"Hotkey:", SS_RIGHT, st.paneX, hkY + 3, 50, 20, 0, st.font);
    st.hotkey = AddControl(st.dlg, HOTKEY_CLASSW, L"", WS_TABSTOP, st.paneX + 54, hkY, 150, 24, 0, st.font,
                           WS_EX_CLIENTEDGE);
    // Refuse bare keys and Shift-only combos; Windows would otherwise steal ordinary typing.
    SendMessageW(st.hotkey, HKM_SETRULES, HKCOMB_NONE | HKCOMB_S, MAKELPARAM(HOTKEYF_CONTROL | HOTKEYF_ALT, 0));
    st.hkClear = AddControl(st.dlg, L"BUTTON", L"Clear", WS_TABSTOP, st.paneX + 210, hkY, 68, 24, IDC_EL_HKCLEAR,
                            st.font);
    st.inputsHdr = AddControl(st.dlg, L"STATIC", L"", SS_NOPREFIX, st.paneX, hdrY, st.paneW, 20, 0, st.font);
    st.hkEnable = AddControl(st.dlg, L"BUTTON", L"Enable global &hotkeys", WS_TABSTOP | BS_AUTOCHECKBOX, 12,
                             bottomY + 4, 300, 22, IDC_EL_HKENABLE, st.font);
    SendMessageW(st.hkEnable, BM_SETCHECK, HotkeysEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    AddControl(st.dlg, L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, W - 12 - 84 - 4 - 84, bottomY, 84, 28, IDOK,
               st.font);
    AddControl(st.dlg, L"BUTTON", L"Cancel", WS_TABSTOP, W - 12 - 84, bottomY, 84, 28, IDCANCEL, st.font);

    st.sel = st.e.empty() ? -1 : 0;
    FillList(&st);
    ShowPane(&st);

    Ddc();  // load dxva2.dll here, so the worker thread only reads the function table
    StartScan(&st);
    if (st.scanned) ShowPane(&st);

    RunDialog(st.dlg, st.list, st.done);
    if (st.job) ReleaseScanJob(st.job);  // still scanning: the thread frees it
    DeleteObject(st.font);
    DeleteObject(st.bigFont);
    if (!st.ok) return L"";
    SetSetting(L"HotkeysEnabled", st.hotkeysOn ? 1 : 0);
    return CommitLayoutEdits(st.e);
}

// ---------------------------------------------------------------------------
// Tray app
// ---------------------------------------------------------------------------

#define WM_TRAY (WM_APP + 1)
enum {
    ID_SAVE = 1000,
    ID_AUTOSTART,
    ID_EDIT,
    ID_EXIT,
    ID_APPLY_BASE = 2000,   // + profile index
    HOTKEY_BASE = 100,
};

static HINSTANCE g_inst;
static HWND g_wnd;
static NOTIFYICONDATAW g_nid;
static UINT g_taskbarCreated;
static std::vector<std::wstring> g_profiles;
static std::vector<WORD> g_hotkeys;     // per profile, 0 = none (or hotkeys disabled)
static std::vector<bool> g_hotkeyOk;    // false if another app already owns that combination
static int g_hotkeyIds = 0;             // ids HOTKEY_BASE..+g_hotkeyIds may be registered

static void Notify(const std::wstring& title, const std::wstring& text, bool error = false) {
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    wcsncpy(n.szInfoTitle, title.c_str(), 63);
    wcsncpy(n.szInfo, text.c_str(), 255);
    n.dwInfoFlags = (error ? NIIF_ERROR : NIIF_INFO) | NIIF_RESPECT_QUIET_TIME;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

static void UnregisterHotkeys() {
    for (int i = 0; i < g_hotkeyIds; ++i) UnregisterHotKey(g_wnd, HOTKEY_BASE + i);
    g_hotkeyIds = 0;
}

static void RefreshProfilesAndHotkeys() {
    UnregisterHotkeys();
    g_profiles = ListProfiles();
    g_hotkeys.assign(g_profiles.size(), 0);
    g_hotkeyOk.assign(g_profiles.size(), false);
    if (!HotkeysEnabled()) return;
    g_hotkeyIds = (int)g_profiles.size();
    for (size_t i = 0; i < g_profiles.size(); ++i) {
        WORD hk = g_hotkeys[i] = GetProfileHotkey(g_profiles[i], i);
        if (hk)
            g_hotkeyOk[i] = RegisterHotKey(g_wnd, HOTKEY_BASE + (int)i, HotkeyModifiers(hk) | MOD_NOREPEAT, LOBYTE(hk)) != 0;
    }
}

static void DoApply(size_t idx) {
    if (idx >= g_profiles.size()) return;
    DisplayConfig pc;  // a hotkey for a layout greyed out in the menu: say why instead of trying
    if (LoadProfile(g_profiles[idx], pc)) {
        std::wstring missing = MissingText(MissingMonitors(pc, ConnectedMonitors()));
        if (!missing.empty()) {
            Notify(L"Cannot apply \"" + g_profiles[idx] + L"\"", missing + L".", true);
            return;
        }
    }
    std::wstring err;  // success is visible on screen; only report failures
    if (!ApplyProfile(g_profiles[idx], err))
        Notify(L"Could not apply \"" + g_profiles[idx] + L"\"", err, true);
}

static void DoSave(std::wstring name) {
    name = SanitizeName(name);
    if (name.empty()) return;
    if (GetFileAttributesW(ProfilePath(name).c_str()) != INVALID_FILE_ATTRIBUTES &&
        MessageBoxW(g_wnd, (L"Replace existing profile \"" + name + L"\"?").c_str(), L"Monitor Profiles",
                    MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES)
        return;
    std::wstring err;
    if (SaveProfile(name, err)) {
        RefreshProfilesAndHotkeys();
        Notify(L"Layout saved", name);
    } else {
        Notify(L"Save failed", err, true);
    }
}

// The app sits idle in the tray almost all the time: give its pages back to Windows whenever it goes idle.
// They fault back in (a few ms) the next time the menu opens or a hotkey fires.
static void TrimMemory() {
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static void ShowMenuImpl();
static void ShowMenu() {
    static bool busy = false;  // prevent re-entry while a dialog from the menu is open
    if (busy) return;
    busy = true;
    ShowMenuImpl();
    busy = false;
    TrimMemory();
}

static void ShowMenuImpl() {
    RefreshProfilesAndHotkeys();
    DisplayConfig cur;
    std::wstring curSig;
    if (QueryConfig(QDC_ONLY_ACTIVE_PATHS, cur) == ERROR_SUCCESS) curSig = Signature(cur);

    HMENU m = CreatePopupMenu();
    HMENU opt = CreatePopupMenu();

    // Options submenu: everything that is not "switch to a layout".
    AppendMenuW(opt, MF_STRING, ID_SAVE, L"Save current layout as...");
    AppendMenuW(opt, MF_STRING | (g_profiles.empty() ? MF_GRAYED : 0), ID_EDIT, L"Edit layouts...");
    AppendMenuW(opt, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(opt, MF_STRING | (AutostartEnabled() ? MF_CHECKED : 0), ID_AUTOSTART, L"Start with Windows");

    AppendMenuW(m, MF_POPUP, (UINT_PTR)opt, L"Options");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (g_profiles.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"(no saved layouts yet)");
    }
    auto connected = ConnectedMonitors();
    for (size_t i = 0; i < g_profiles.size(); ++i) {
        DisplayConfig pc;
        std::wstring label = g_profiles[i];
        bool current = false, usable = true;
        if (LoadProfile(g_profiles[i], pc)) {
            current = !curSig.empty() && Signature(pc) == curSig;
            std::wstring missing = MissingText(MissingMonitors(pc, connected));
            usable = missing.empty();
            std::wstring d = usable ? DescribeProfile(pc) : missing;
            if (!d.empty()) label += L"   (" + d + L")";
        }
        if (g_hotkeys[i]) label += L"\t" + HotkeyText(g_hotkeys[i]) + (g_hotkeyOk[i] ? L"" : L" (in use)");
        AppendMenuW(m, MF_STRING | (current ? MF_CHECKED : 0) | (usable ? 0 : MF_GRAYED), ID_APPLY_BASE + i,
                    label.c_str());
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_wnd);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);  // destroys submenus too

    if (cmd == ID_SAVE) {
        std::wstring name = L"Layout " + std::to_wstring(g_profiles.size() + 1);
        if (PromptText(L"Save monitor layout", L"Name for the current monitor layout:", name)) DoSave(name);
    } else if (cmd == ID_AUTOSTART) {
        SetAutostart(!AutostartEnabled());
    } else if (cmd == ID_EDIT) {
        UnregisterHotkeys();  // so pressing a combination in the dialog doesn't trigger it
        std::wstring err = EditLayouts(g_profiles);
        RefreshProfilesAndHotkeys();
        if (!err.empty()) Notify(L"Some changes were not saved", err, true);
    } else if (cmd == ID_EXIT) {
        DestroyWindow(g_wnd);
    } else if (cmd >= ID_APPLY_BASE && cmd < ID_APPLY_BASE + 1000) {
        DoApply(cmd - ID_APPLY_BASE);
    }
}

static void AddTrayIcon() {
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreated && g_taskbarCreated) {
        AddTrayIcon();
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        switch (LOWORD(lp)) {
        case WM_CONTEXTMENU:
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case NIN_KEYSELECT:
            ShowMenu();
            break;
        }
        return 0;
    case WM_HOTKEY:
        if (wp >= HOTKEY_BASE && wp < (WPARAM)(HOTKEY_BASE + g_hotkeyIds)) {
            DoApply(wp - HOTKEY_BASE);
            TrimMemory();
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

static void AttachConsoleOut() {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    }
}

static int RunCli(int argc, wchar_t** argv) {
    std::wstring cmd = argv[1];
    if (cmd == L"--exit") {  // close a running tray instance (used by the installer)
        HWND w = FindWindowExW(HWND_MESSAGE, nullptr, L"MonitorProfilesTray", nullptr);
        if (w) {
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
            SendMessageTimeoutW(w, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 3000, nullptr);
            if (p) {
                WaitForSingleObject(p, 5000);
                CloseHandle(p);
            }
        }
        return 0;
    }
    AttachConsoleOut();
    std::wstring err;
    if ((cmd == L"--save" || cmd == L"-s") && argc >= 3) {
        std::wstring n = SanitizeName(argv[2]);
        if (SaveProfile(n, err)) {
            wprintf(L"\nSaved layout \"%ls\"\n", n.c_str());
            return 0;
        }
    } else if ((cmd == L"--apply" || cmd == L"-a") && argc >= 3) {
        if (ApplyProfile(argv[2], err)) {
            wprintf(L"\nApplied layout \"%ls\"\n", argv[2]);
            return 0;
        }
    } else if (cmd == L"--list" || cmd == L"-l") {
        wprintf(L"\nProfiles in %ls:\n", ProfilesDir().c_str());
        for (auto& p : ListProfiles()) {
            DisplayConfig c;
            wprintf(L"  %ls", p.c_str());
            if (LoadProfile(p, c)) wprintf(L"   (%ls)", DescribeProfile(c).c_str());
            wprintf(L"\n");
        }
        return 0;
    } else if (cmd == L"--monitors" || cmd == L"-m") {
        NumberCurrentMonitors();
        auto scan = ScanMonitors();
        std::stable_sort(scan.begin(), scan.end(), [](const MonitorScan& a, const MonitorScan& b) {
            DWORD na = MonitorNumber(a.id), nb = MonitorNumber(b.id);
            return (na ? na : MAXDWORD) < (nb ? nb : MAXDWORD);
        });
        wprintf(L"\n");
        if (!Ddc().ok) wprintf(L"DDC/CI (dxva2.dll) is not available on this system.\n");
        else if (scan.empty()) wprintf(L"No monitors found.\n");
        for (const auto& m : scan) {
            DWORD n = MonitorNumber(m.id);
            if (n)
                wprintf(L"%-2lu %ls\n", n, m.name.c_str());
            else
                wprintf(L"-  %ls (cannot be told apart from another monitor; use the tray app)\n", m.name.c_str());
            if (!m.current) {
                wprintf(L"     no DDC/CI reply (turn DDC/CI on in the monitor's menu)\n");
                continue;
            }
            wprintf(L"     current:   %ls\n", InputName(m.current, m.id).c_str());
            wprintf(L"     available: ");
            if (m.inputs.empty()) wprintf(L"(not listed by the monitor)");
            for (size_t k = 0; k < m.inputs.size(); ++k)
                wprintf(L"%ls%ls", k ? L", " : L"", InputName(m.inputs[k], m.id).c_str());
            wprintf(L"\n");
        }
        for (auto& c : ConnectedMonitors())
            if (!c.active)
                wprintf(L"%-2lu %ls\n     off in Windows: DDC/CI only reaches monitors on the desktop\n",
                        MonitorNumber(c.id), c.name.c_str());
        return 0;
    } else if ((cmd == L"--input" || cmd == L"-i") && argc >= 4) {
        unsigned long idx = wcstoul(argv[2], nullptr, 10);
        const wchar_t* c = argv[3];
        if (c[0] == L'0' && (c[1] == L'x' || c[1] == L'X')) c += 2;
        wchar_t* end = nullptr;
        unsigned long code = wcstoul(c, &end, 16);
        NumberCurrentMonitors();
        auto mons = OpenPhysicalMonitors();
        const PhysMon* target = nullptr;
        for (auto& m : mons)
            if (idx && MonitorNumber(m.id) == idx) target = &m;
        std::wstring targetId = target ? target->id : L"";
        if (!*c || *end || code == 0 || code > 0xFF)
            err = L"Input code must be a hex number from --monitors, e.g. 0x11";
        else if (!target)
            err = L"No monitor " + std::wstring(argv[2]) + L" on the desktop now; see --monitors";
        else if (!SwitchInput(target->handle, (UINT32)code))
            err = target->name + L" did not accept the input change (is DDC/CI on?)";
        ClosePhysicalMonitors(mons);
        if (err.empty()) {
            wprintf(L"\nSwitched monitor %lu to %ls\n", idx, InputName((UINT32)code, targetId).c_str());
            return 0;
        }
    } else {
        wprintf(L"\nUsage:\n"
                L"  MonitorProfiles.exe                run in system tray\n"
                L"  MonitorProfiles.exe --save NAME    save current monitor layout\n"
                L"  MonitorProfiles.exe --apply NAME   apply a saved layout\n"
                L"  MonitorProfiles.exe --list         list saved layouts\n"
                L"  MonitorProfiles.exe --monitors     list monitors and their inputs (DDC/CI)\n"
                L"  MonitorProfiles.exe --input N CODE switch monitor N to input CODE (hex) now\n");
        return 1;
    }
    fwprintf(stderr, L"\nError: %ls\n", err.c_str());
    return 2;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 2) return RunCli(argc, argv);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\MonitorProfilesTray");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"Monitor Profiles is already running in the system tray.", L"Monitor Profiles",
                    MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    g_inst = inst;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"MonitorProfilesTray";
    RegisterClassW(&wc);
    g_wnd = CreateWindowW(wc.lpszClassName, L"Monitor Profiles", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);

    g_nid = {};
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                    GetSystemMetrics(SM_CYSMICON), 0);
    if (!g_nid.hIcon) g_nid.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wcscpy(g_nid.szTip, L"Monitor Profiles");
    AddTrayIcon();

    RefreshProfilesAndHotkeys();
    if (g_profiles.empty())
        Notify(L"Monitor Profiles is running",
               L"Click the tray icon and choose Options > \"Save current layout as...\" to store your first layout.");

    // Low memory priority: when RAM is tight, Windows evicts this app's pages before anyone else's.
    MEMORY_PRIORITY_INFORMATION mp = {MEMORY_PRIORITY_VERY_LOW};
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mp, sizeof(mp));
    TrimMemory();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    UnregisterHotkeys();
    CloseHandle(mutex);
    return 0;
}
