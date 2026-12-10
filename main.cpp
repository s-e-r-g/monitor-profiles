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
// Optional global hotkeys (off by default; set up in tray menu > Options > Hotkeys...).
// Until customised, Ctrl+Alt+1..9 apply profiles 1..9 (menu order).

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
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

// MCCS 2.2 names for VCP 0x60 values. Vendors add their own above 0x12 (e.g. USB-C is often 0x1B).
static std::wstring InputName(UINT32 code) {
    static const WCHAR* names[] = {nullptr,       L"VGA 1",       L"VGA 2",       L"DVI 1",       L"DVI 2",
                                   L"Composite 1", L"Composite 2", L"S-Video 1",   L"S-Video 2",   L"Tuner 1",
                                   L"Tuner 2",     L"Tuner 3",     L"Component 1", L"Component 2", L"Component 3",
                                   L"DisplayPort 1", L"DisplayPort 2", L"HDMI 1",  L"HDMI 2"};
    WCHAR hex[16];
    swprintf(hex, 16, L"0x%02X", code);
    if (code < sizeof(names) / sizeof(names[0]) && names[code]) return std::wstring(names[code]) + L" (" + hex + L")";
    return std::wstring(L"Input ") + hex;
}

struct MonitorScan {
    std::wstring id, name;
    UINT32 current = 0;            // 0 = could not read
    std::vector<UINT32> inputs;    // from the capabilities string; may be empty
};

// Input lists seen earlier, per monitor (HKCU\Software\MonitorProfiles\InputLists, value = monitor id).
// Windows only talks DDC/CI to monitors that are part of the desktop, so for one that is off right now
// the dialog shows the list remembered from the last time it was on.
static const WCHAR* kInputListsKey = L"Software\\MonitorProfiles\\InputLists";

static void CacheInputList(const std::wstring& id, const std::vector<UINT32>& codes) {
    if (id.empty() || codes.empty()) return;
    std::vector<BYTE> b;
    for (UINT32 c : codes) b.push_back((BYTE)c);
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kInputListsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        RegSetValueExW(k, id.c_str(), 0, REG_BINARY, b.data(), (DWORD)b.size());
        RegCloseKey(k);
    }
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
        CacheInputList(s.id, s.inputs);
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
        err += std::wstring(r->name) + L": could not switch to " + InputName(r->code) + L".";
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

// Saves the current layout. Each monitor's input is captured as it is now, unless `keepInputs`
// and the existing profile already has a choice for that monitor (used by "Update layout").
static bool SaveProfile(const std::wstring& name, std::wstring& err, bool keepInputs = false) {
    DisplayConfig cfg;
    LONG rc = QueryConfig(QDC_ONLY_ACTIVE_PATHS, cfg);
    if (rc != ERROR_SUCCESS) {
        err = L"QueryDisplayConfig failed (" + std::to_wstring(rc) + L")";
        return false;
    }
    DisplayConfig old;
    bool haveOld = keepInputs && LoadProfile(name, old);
    auto mons = OpenPhysicalMonitors();
    for (size_t i = 0; i < cfg.paths.size(); ++i) {
        const std::wstring& id = cfg.monitorIds[i];
        if (id.empty()) continue;
        InputRec r = {};
        wcsncpy(r.monitorId, id.c_str(), 127);
        wcsncpy(r.name, MonitorFriendlyName(cfg.paths[i]).c_str(), 63);
        bool kept = false;
        if (haveOld)
            for (auto& o : old.inputs)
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
        for (auto& o : old.inputs) {
            if (!o.code) continue;
            bool have = false;
            for (auto& r : cfg.inputs)
                if (_wcsicmp(r.monitorId, o.monitorId) == 0) have = true;
            if (!have) cfg.inputs.push_back(o);
        }
    return WriteProfile(name, cfg, err);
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

static void RenameProfileHotkey(const std::wstring& from, const std::wstring& to) {
    WORD hk;
    if (!ReadProfileHotkey(from, hk)) return;
    SetProfileHotkey(to, hk);
    DeleteProfileHotkey(from);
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
// Hotkey setup dialog
// ---------------------------------------------------------------------------

enum { IDC_HK_ENABLE = 100, IDC_HK_CLEAR_BASE = 200 };

struct HotkeyDlgState {
    bool done = false;
    bool ok = false;
    bool enabled = false;
    HWND enable = nullptr;
    std::vector<HWND> keys, clears;
    std::vector<WORD> result;
};

static void UpdateHotkeyDlgEnabled(HotkeyDlgState* st) {
    BOOL on = SendMessageW(st->enable, BM_GETCHECK, 0, 0) == BST_CHECKED;
    for (HWND k : st->keys) EnableWindow(k, on);
    for (HWND c : st->clears) EnableWindow(c, on);
}

static LRESULT CALLBACK HotkeyDlgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (HotkeyDlgState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDOK) {
            st->enabled = SendMessageW(st->enable, BM_GETCHECK, 0, 0) == BST_CHECKED;
            st->result.clear();
            for (HWND k : st->keys) st->result.push_back((WORD)SendMessageW(k, HKM_GETHOTKEY, 0, 0));
            for (size_t i = 0; i < st->result.size(); ++i)
                for (size_t j = i + 1; j < st->result.size(); ++j)
                    if (st->result[i] && st->result[i] == st->result[j]) {
                        MessageBoxW(h, (HotkeyText(st->result[i]) + L" is assigned to more than one layout.").c_str(),
                                    L"Hotkeys", MB_OK | MB_ICONWARNING);
                        SetFocus(st->keys[j]);
                        return 0;
                    }
            st->ok = true;
        }
        if (id == IDOK || id == IDCANCEL) {
            st->done = true;
            DestroyWindow(h);
            return 0;
        }
        if (id == IDC_HK_ENABLE) {
            UpdateHotkeyDlgEnabled(st);
            return 0;
        }
        size_t i = (size_t)(id - IDC_HK_CLEAR_BASE);
        if (id >= IDC_HK_CLEAR_BASE && i < st->keys.size()) {
            SendMessageW(st->keys[i], HKM_SETHOTKEY, 0, 0);
            SetFocus(st->keys[i]);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        st->done = true;
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Shows the hotkey dialog for `profiles` (current hotkeys in `keys`). On OK, writes the new settings.
static bool SetupHotkeys(const std::vector<std::wstring>& profiles, const std::vector<WORD>& keys) {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_HOTKEY_CLASS};
    InitCommonControlsEx(&icc);
    RegisterDialogClass(L"MonitorProfilesHotkeys", HotkeyDlgProc);
    HFONT font = DialogFont();

    const int rowH = 32, top = 72;
    int rows = std::max<int>(1, (int)profiles.size());
    int listBottom = top + rows * rowH;
    HotkeyDlgState st;
    HWND dlg = CreateDialogWindow(L"MonitorProfilesHotkeys", L"Hotkeys", S(420), S(listBottom + 48), &st);

    st.enable = AddControl(dlg, L"BUTTON", L"&Enable global hotkeys", WS_TABSTOP | BS_AUTOCHECKBOX, 12, 12, 396, 22,
                           IDC_HK_ENABLE, font);
    SendMessageW(st.enable, BM_SETCHECK, HotkeysEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    AddControl(dlg, L"STATIC", L"Click a box and press a key combination with Ctrl and/or Alt.", 0, 12, 40, 396, 20,
               0, font);

    if (profiles.empty())
        AddControl(dlg, L"STATIC", L"(no saved layouts yet)", 0, 12, top + 4, 396, 20, 0, font);
    for (size_t i = 0; i < profiles.size(); ++i) {
        int y = top + (int)i * rowH;
        AddControl(dlg, L"STATIC", profiles[i].c_str(), SS_ENDELLIPSIS | SS_NOPREFIX, 12, y + 3, 186, 20, 0, font);
        HWND k = AddControl(dlg, HOTKEY_CLASSW, L"", WS_TABSTOP, 204, y, 130, 24, 0, font, WS_EX_CLIENTEDGE);
        // Refuse bare keys and Shift-only combos; Windows would otherwise steal ordinary typing.
        SendMessageW(k, HKM_SETRULES, HKCOMB_NONE | HKCOMB_S, MAKELPARAM(HOTKEYF_CONTROL | HOTKEYF_ALT, 0));
        SendMessageW(k, HKM_SETHOTKEY, i < keys.size() ? keys[i] : 0, 0);
        st.keys.push_back(k);
        st.clears.push_back(AddControl(dlg, L"BUTTON", L"Clear", WS_TABSTOP, 340, y, 68, 24,
                                       IDC_HK_CLEAR_BASE + (int)i, font));
    }
    AddControl(dlg, L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 236, listBottom + 8, 84, 28, IDOK, font);
    AddControl(dlg, L"BUTTON", L"Cancel", WS_TABSTOP, 324, listBottom + 8, 84, 28, IDCANCEL, font);
    UpdateHotkeyDlgEnabled(&st);

    RunDialog(dlg, st.enable, st.done);
    DeleteObject(font);
    if (!st.ok) return false;

    SetSetting(L"HotkeysEnabled", st.enabled ? 1 : 0);
    for (size_t i = 0; i < profiles.size(); ++i) SetProfileHotkey(profiles[i], st.result[i]);
    SetSetting(L"HotkeysConfigured", 1);
    return true;
}

// ---------------------------------------------------------------------------
// Monitor inputs dialog (per profile)
// ---------------------------------------------------------------------------

struct InputsDlgState {
    bool done = false;
    bool ok = false;
    std::vector<HWND> combos;
    std::vector<UINT32> result;
};

static LRESULT CALLBACK InputsDlgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (InputsDlgState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            st->result.clear();
            for (HWND c : st->combos) {
                LRESULT sel = SendMessageW(c, CB_GETCURSEL, 0, 0);
                st->result.push_back(sel == CB_ERR ? 0 : (UINT32)SendMessageW(c, CB_GETITEMDATA, sel, 0));
            }
            st->ok = true;
        }
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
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

// Lets the user pick, per monitor of profile `name`, which input to select when the profile is applied.
static bool SetupInputs(const std::wstring& name, std::wstring& err) {
    DisplayConfig cfg;
    if (!LoadProfile(name, cfg)) {
        err = L"Cannot read profile \"" + name + L"\"";
        return false;
    }
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    std::vector<MonitorScan> scan = ScanMonitors();
    std::vector<ConnectedMonitor> connected = ConnectedMonitors();
    SetCursor(old);
    EnsureInputRecs(cfg, &scan, &connected);

    RegisterDialogClass(L"MonitorProfilesInputs", InputsDlgProc);
    HFONT font = DialogFont();
    const int rowH = 34, top = 64;
    int rows = std::max<int>(1, (int)cfg.inputs.size());
    int listBottom = top + rows * rowH;
    InputsDlgState st;
    HWND dlg = CreateDialogWindow(L"MonitorProfilesInputs", (L"Monitor inputs - " + name).c_str(), S(540),
                                  S(listBottom + 48), &st);
    AddControl(dlg, L"STATIC",
               L"Input to switch each monitor to when this layout is applied, including monitors the layout "
               L"turns off. Needs DDC/CI turned on in the monitor's own menu.",
               0, 12, 10, 516, 44, 0, font);
    if (cfg.inputs.empty())
        AddControl(dlg, L"STATIC", L"(no monitors connected)", 0, 12, top + 4, 516, 20, 0, font);

    static const UINT32 kCommon[] = {0x0F, 0x10, 0x11, 0x12, 0x03, 0x01};
    for (size_t i = 0; i < cfg.inputs.size(); ++i) {
        const InputRec& r = cfg.inputs[i];
        const MonitorScan* s = nullptr;
        for (auto& m : scan)
            if (_wcsicmp(m.id.c_str(), r.monitorId) == 0) s = &m;

        bool inLayout = false, isConnected = false;
        for (auto& id : cfg.monitorIds)
            if (_wcsicmp(id.c_str(), r.monitorId) == 0) inLayout = true;
        for (auto& cm : connected)
            if (_wcsicmp(cm.id.c_str(), r.monitorId) == 0) isConnected = true;

        std::wstring label = s ? s->name : r.name;
        if (!inLayout) label += L" - off in layout";
        if (!isConnected && !s) label += L" (not connected)";
        else if (s && !s->current) label += L" (no DDC/CI)";
        int y = top + (int)i * rowH;
        AddControl(dlg, L"STATIC", label.c_str(), SS_ENDELLIPSIS | SS_NOPREFIX, 12, y + 4, 260, 20, 0, font);
        HWND c = AddControl(dlg, L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 278, y, 250, 240, 0,
                            font);

        // Choices: what the monitor reports, else the common MCCS codes; plus the saved and current values.
        std::vector<UINT32> codes;
        if (s && !s->inputs.empty())
            codes = s->inputs;
        else
            codes = CachedInputList(r.monitorId);  // monitor is off now: list from when it was last on
        if (codes.empty()) codes.assign(std::begin(kCommon), std::end(kCommon));
        for (UINT32 extra : {r.code, s ? s->current : 0u})
            if (extra && std::find(codes.begin(), codes.end(), extra) == codes.end()) codes.push_back(extra);

        auto add = [&](const std::wstring& text, UINT32 code) {
            LRESULT idx = SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)text.c_str());
            SendMessageW(c, CB_SETITEMDATA, idx, code);
            if (code == r.code) SendMessageW(c, CB_SETCURSEL, idx, 0);
        };
        add(L"Don't change", 0);
        for (UINT32 code : codes)
            add(InputName(code) + (s && s->current == code ? L"  - now" : L""), code);
        st.combos.push_back(c);
    }
    AddControl(dlg, L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 356, listBottom + 8, 84, 28, IDOK, font);
    AddControl(dlg, L"BUTTON", L"Cancel", WS_TABSTOP, 444, listBottom + 8, 84, 28, IDCANCEL, font);

    RunDialog(dlg, st.combos.empty() ? nullptr : st.combos[0], st.done);
    DeleteObject(font);
    if (!st.ok) return true;
    for (size_t i = 0; i < cfg.inputs.size() && i < st.result.size(); ++i) cfg.inputs[i].code = st.result[i];
    return WriteProfile(name, cfg, err);
}

// ---------------------------------------------------------------------------
// Tray app
// ---------------------------------------------------------------------------

#define WM_TRAY (WM_APP + 1)
enum {
    ID_SAVE = 1000,
    ID_AUTOSTART,
    ID_HOTKEY_SETUP,
    ID_EXIT,
    ID_APPLY_BASE = 2000,   // + profile index
    ID_DELETE_BASE = 3000,  // + profile index
    ID_RENAME_BASE = 4000,  // + profile index
    ID_OVERWRITE_BASE = 5000,
    ID_INPUTS_BASE = 6000,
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
    HMENU del = CreatePopupMenu();
    HMENU ren = CreatePopupMenu();
    HMENU ovr = CreatePopupMenu();
    HMENU inp = CreatePopupMenu();

    // Options submenu: everything that is not "switch to a layout".
    UINT sub = g_profiles.empty() ? MF_GRAYED : 0;
    AppendMenuW(opt, MF_STRING, ID_SAVE, L"Save current layout as...");
    AppendMenuW(opt, MF_POPUP | sub, (UINT_PTR)ovr, L"Update layout with current");
    AppendMenuW(opt, MF_POPUP | sub, (UINT_PTR)inp, L"Monitor inputs");
    AppendMenuW(opt, MF_POPUP | sub, (UINT_PTR)ren, L"Rename");
    AppendMenuW(opt, MF_POPUP | sub, (UINT_PTR)del, L"Delete");
    AppendMenuW(opt, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(opt, MF_STRING, ID_HOTKEY_SETUP, L"Hotkeys...");
    AppendMenuW(opt, MF_STRING | (AutostartEnabled() ? MF_CHECKED : 0), ID_AUTOSTART, L"Start with Windows");

    AppendMenuW(m, MF_POPUP, (UINT_PTR)opt, L"Options");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (g_profiles.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"(no saved layouts yet)");
    }
    for (size_t i = 0; i < g_profiles.size(); ++i) {
        DisplayConfig pc;
        std::wstring label = g_profiles[i];
        bool current = false;
        if (LoadProfile(g_profiles[i], pc)) {
            current = !curSig.empty() && Signature(pc) == curSig;
            std::wstring d = DescribeProfile(pc);
            if (!d.empty()) label += L"   (" + d + L")";
        }
        if (g_hotkeys[i]) label += L"\t" + HotkeyText(g_hotkeys[i]) + (g_hotkeyOk[i] ? L"" : L" (in use)");
        AppendMenuW(m, MF_STRING | (current ? MF_CHECKED : 0), ID_APPLY_BASE + i, label.c_str());
        AppendMenuW(del, MF_STRING, ID_DELETE_BASE + i, g_profiles[i].c_str());
        AppendMenuW(ren, MF_STRING, ID_RENAME_BASE + i, g_profiles[i].c_str());
        AppendMenuW(ovr, MF_STRING, ID_OVERWRITE_BASE + i, g_profiles[i].c_str());
        AppendMenuW(inp, MF_STRING, ID_INPUTS_BASE + i, (g_profiles[i] + L"...").c_str());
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
    } else if (cmd == ID_HOTKEY_SETUP) {
        std::vector<std::wstring> profiles = g_profiles;
        std::vector<WORD> keys;
        for (size_t i = 0; i < profiles.size(); ++i) keys.push_back(GetProfileHotkey(profiles[i], i));
        UnregisterHotkeys();  // so pressing a combination in the dialog doesn't trigger it
        SetupHotkeys(profiles, keys);
        RefreshProfilesAndHotkeys();
    } else if (cmd == ID_EXIT) {
        DestroyWindow(g_wnd);
    } else if (cmd >= ID_APPLY_BASE && cmd < ID_APPLY_BASE + 1000) {
        DoApply(cmd - ID_APPLY_BASE);
    } else if (cmd >= ID_DELETE_BASE && cmd < ID_DELETE_BASE + 1000) {
        const auto& n = g_profiles[cmd - ID_DELETE_BASE];
        if (MessageBoxW(g_wnd, (L"Delete layout \"" + n + L"\"?").c_str(), L"Monitor Profiles",
                        MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) == IDYES) {
            DeleteFileW(ProfilePath(n).c_str());
            DeleteProfileHotkey(n);
            RefreshProfilesAndHotkeys();
        }
    } else if (cmd >= ID_RENAME_BASE && cmd < ID_RENAME_BASE + 1000) {
        std::wstring old = g_profiles[cmd - ID_RENAME_BASE], name = old;
        if (PromptText(L"Rename layout", L"New name:", name)) {
            name = SanitizeName(name);
            if (!name.empty() && name != old) {
                if (MoveFileExW(ProfilePath(old).c_str(), ProfilePath(name).c_str(), 0)) {
                    RenameProfileHotkey(old, name);
                    RefreshProfilesAndHotkeys();
                }
                else
                    Notify(L"Rename failed", L"A layout with that name may already exist.", true);
            }
        }
    } else if (cmd >= ID_OVERWRITE_BASE && cmd < ID_OVERWRITE_BASE + 1000) {
        std::wstring err, n = g_profiles[cmd - ID_OVERWRITE_BASE];
        if (SaveProfile(n, err, true))
            Notify(L"Layout updated", n);
        else
            Notify(L"Save failed", err, true);
    } else if (cmd >= ID_INPUTS_BASE && cmd < ID_INPUTS_BASE + 1000) {
        std::wstring err, n = g_profiles[cmd - ID_INPUTS_BASE];
        if (!SetupInputs(n, err)) Notify(L"Could not change monitor inputs", err, true);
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
        auto scan = ScanMonitors();
        wprintf(L"\n");
        if (!Ddc().ok) wprintf(L"DDC/CI (dxva2.dll) is not available on this system.\n");
        else if (scan.empty()) wprintf(L"No monitors found.\n");
        for (size_t i = 0; i < scan.size(); ++i) {
            const auto& m = scan[i];
            wprintf(L"%zu  %ls\n", i + 1, m.name.c_str());
            if (!m.current) {
                wprintf(L"     no DDC/CI reply (turn DDC/CI on in the monitor's menu)\n");
                continue;
            }
            wprintf(L"     current:   %ls\n", InputName(m.current).c_str());
            wprintf(L"     available: ");
            if (m.inputs.empty()) wprintf(L"(not listed by the monitor)");
            for (size_t k = 0; k < m.inputs.size(); ++k)
                wprintf(L"%ls%ls", k ? L", " : L"", InputName(m.inputs[k]).c_str());
            wprintf(L"\n");
        }
        for (auto& c : ConnectedMonitors())
            if (!c.active)
                wprintf(L"-  %ls\n     off in Windows: DDC/CI only reaches monitors on the desktop\n", c.name.c_str());
        return 0;
    } else if ((cmd == L"--input" || cmd == L"-i") && argc >= 4) {
        unsigned long idx = wcstoul(argv[2], nullptr, 10);
        const wchar_t* c = argv[3];
        if (c[0] == L'0' && (c[1] == L'x' || c[1] == L'X')) c += 2;
        wchar_t* end = nullptr;
        unsigned long code = wcstoul(c, &end, 16);
        auto mons = OpenPhysicalMonitors();
        if (!*c || *end || code == 0 || code > 0xFF)
            err = L"Input code must be a hex number from --monitors, e.g. 0x11";
        else if (idx == 0 || idx > mons.size())
            err = L"No monitor " + std::wstring(argv[2]) + L"; see --monitors";
        else if (!SwitchInput(mons[idx - 1].handle, (UINT32)code))
            err = mons[idx - 1].name + L" did not accept the input change (is DDC/CI on?)";
        ClosePhysicalMonitors(mons);
        if (err.empty()) {
            wprintf(L"\nSwitched monitor %lu to %ls\n", idx, InputName((UINT32)code).c_str());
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
