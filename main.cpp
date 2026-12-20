#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <winsvc.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <thread>
#include <chrono>
#include <filesystem>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include <utility>

#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;

static std::wstring g_backupDir, g_logFile, g_steamPath, g_presetFile;
static int g_activePreset = 1;
static HWND g_hwnd, g_logEdit, g_status;
static HBRUSH g_bgBrush;

static std::string g_originalPowerGuid;
static bool g_powerPlanSwitched = false;
static std::vector<std::pair<DWORD, DWORD>> g_throttled;

enum {
    ID_BTN_APPLY_ALL = 100,
    ID_BTN_REVERT_ALL,
    ID_BTN_DETECT_HW,
    ID_BTN_PVP_GUIDE,
    ID_BTN_PVP_APPLY
};

// ============================================
// helpers
// ============================================
static std::string W2A(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
}
static std::wstring A2W(const std::string& a) {
    if (a.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, a.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(len - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, a.c_str(), -1, out.data(), len);
    return out;
}
static void AppendLogUI(const std::wstring& line) {
    if (!g_logEdit) return;
    int len = GetWindowTextLengthW(g_logEdit);
    SendMessageW(g_logEdit, EM_SETSEL, len, len);
    std::wstring tmp = line + L"\r\n";
    SendMessageW(g_logEdit, EM_REPLACESEL, FALSE, (LPARAM)tmp.c_str());
    SendMessageW(g_logEdit, EM_SCROLLCARET, 0, 0);
}
static void Log(const std::string& msg) {
    std::ofstream f(g_logFile, std::ios::app);
    if (f) {
        SYSTEMTIME st; GetLocalTime(&st);
        char buf[40];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        f << buf << msg << "\n";
    }
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t ts[40];
    swprintf(ts, 40, L"[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    AppendLogUI(std::wstring(ts) + A2W(msg));
}
static void SetStatus(const std::wstring& s) { if (g_status) SetWindowTextW(g_status, s.c_str()); }
static bool RegSetDWORD(HKEY root, const wchar_t* sub, const wchar_t* name, DWORD val) {
    HKEY h;
    if (RegCreateKeyExW(root, sub, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(h, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
    RegCloseKey(h); return r == ERROR_SUCCESS;
}
static DWORD FindProcess(const std::wstring& name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) }; DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) do { if (_wcsicmp(pe.szExeFile, name.c_str()) == 0) { pid = pe.th32ProcessID; break; } } while (Process32NextW(snap, &pe));
    CloseHandle(snap); return pid;
}
static bool BoostPriority(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_SET_INFORMATION, FALSE, pid);
    if (!h) return false; bool ok = SetPriorityClass(h, HIGH_PRIORITY_CLASS); CloseHandle(h); return ok;
}
static bool TrimWorkingSet(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!h) return false; bool ok = SetProcessWorkingSetSize(h, (SIZE_T)-1, (SIZE_T)-1); CloseHandle(h); return ok;
}
static void KillByName(const std::wstring& name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{ sizeof(pe) };
    if (Process32FirstW(snap, &pe)) do {
        if (_wcsicmp(pe.szExeFile, name.c_str()) == 0) {
            HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
            if (h) { TerminateProcess(h, 0); CloseHandle(h); }
        }
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
}
static std::string RunPS(const std::string& ps) {
    std::string cmd = "powershell -NoProfile -Command \"" + ps + "\"";
    FILE* p = _popen(cmd.c_str(), "r");
    if (!p) return {};
    char buf[512]; std::string out;
    while (fgets(buf, sizeof(buf), p)) out += buf;
    _pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) out.erase(out.begin());
    return out;
}

// ============================================
// Steam / hardware / preset
// ============================================
static void FindSteam() {
    HKEY h; wchar_t buf[MAX_PATH]; DWORD sz = sizeof(buf), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_QUERY_VALUE, &h) == ERROR_SUCCESS) {
        if (RegQueryValueExW(h, L"SteamPath", nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS) g_steamPath = buf;
        RegCloseKey(h);
    }
    if (g_steamPath.empty()) {
        sz = sizeof(buf);
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Valve\\Steam", 0, KEY_QUERY_VALUE, &h) == ERROR_SUCCESS) {
            if (RegQueryValueExW(h, L"InstallPath", nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS) g_steamPath = buf;
            RegCloseKey(h);
        }
    }
}
static std::string GetVRAM_GB() {
    HKEY hClass;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
        0, KEY_ENUMERATE_SUB_KEYS, &hClass) == ERROR_SUCCESS) {
        wchar_t sub[64]; DWORD idx = 0;
        while (RegEnumKeyW(hClass, idx++, sub, 64) == ERROR_SUCCESS) {
            std::wstring path = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\";
            path += sub;
            HKEY hDev;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE, &hDev) == ERROR_SUCCESS) {
                ULONGLONG bytes = 0; DWORD sz = sizeof(bytes), type = 0;
                LONG r = RegQueryValueExW(hDev, L"HardwareInformation.qwMemorySize", nullptr, &type, (BYTE*)&bytes, &sz);
                RegCloseKey(hDev);
                if (r == ERROR_SUCCESS && bytes > 0) {
                    RegCloseKey(hClass);
                    double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
                    char buf[32]; snprintf(buf, sizeof(buf), "%.0f", gb);
                    return std::string(buf);
                }
            }
        }
        RegCloseKey(hClass);
    }
    return RunPS("[math]::Round((Get-CimInstance Win32_VideoController | Select-Object -First 1).AdapterRAM/1GB,0)");
}
struct HWInfo { std::string cpu, gpu, ramGB, vramGB, os; };
static HWInfo DetectHardware() {
    HWInfo info;
    info.cpu    = RunPS("(Get-CimInstance Win32_Processor | Select-Object -First 1).Name");
    info.gpu    = RunPS("(Get-CimInstance Win32_VideoController | Select-Object -First 1).Name");
    info.ramGB  = RunPS("[math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory/1GB,0)");
    info.vramGB = GetVRAM_GB();
    info.os     = RunPS("(Get-CimInstance Win32_OperatingSystem).Caption");
    return info;
}
struct PresetKey { const char* key; const char* val; };

static std::wstring FindClientCfg() {
    if (g_steamPath.empty()) return {};
    fs::path root = fs::path(g_steamPath) / L"steamapps" / L"common" / L"Rust" / L"cfg";
    if (!fs::exists(root)) return {};
    fs::path cfg = root / L"client.cfg";
    if (fs::exists(cfg)) return cfg.wstring();
    try {
        for (auto& e : fs::recursive_directory_iterator(root)) {
            if (e.is_regular_file() && e.path().filename() == L"client.cfg") return e.path().wstring();
        }
    } catch (...) {}
    return {};
}
static void UpdateCfgKey(const std::wstring& path, const std::string& key, const std::string& val) {
    std::ifstream in(path, std::ios::binary);
    std::string content, line;
    if (in) {
        while (std::getline(in, line)) {
            size_t start = line.find_first_not_of(" \t");
            if (start != std::string::npos) {
                std::string trimmed = line.substr(start);
                if (trimmed.rfind(key + " ", 0) == 0 || trimmed.rfind(key + "\t", 0) == 0) continue;
            }
            content += line; content += "\n";
        }
    }
    content += key + " " + val + "\n";
    std::ofstream out(path, std::ios::binary); out << content;
}
static void ApplyPreset(int which) {
    std::wstring cfg = FindClientCfg();
    if (cfg.empty()) { Log("client.cfg not found - launch Rust once"); return; }
    std::wstring bak = g_backupDir + L"\\client.cfg.bak";
    if (!fs::exists(bak)) { std::error_code ec; fs::copy_file(cfg, bak, ec); if (!ec) Log("Backed up client.cfg"); }
    std::vector<PresetKey> keys;
    if (which == 0) keys = {
        {"graphics.shadowdistance", "50"}, {"graphics.shadowlights", "1"},
        {"graphics.af", "1"}, {"graphics.antialiasing", "0"},
        {"graphics.grass.displacement", "0"}, {"graphics.grass.quality", "0"},
        {"graphics.itemmeshquality", "0"}, {"graphics.texturequality", "0"},
        {"graphics.shaderlod", "1"}, {"graphics.occlusionculling", "1"},
        {"graphics.rendering", "0"}, {"graphics.parallax", "0"},
        {"graphics.waterreflection", "0"}, {"graphics.watersim", "0"},
    };
    else if (which == 1) keys = {
        {"graphics.shadowdistance", "100"}, {"graphics.shadowlights", "2"},
        {"graphics.af", "2"}, {"graphics.antialiasing", "1"},
        {"graphics.grass.displacement", "1"}, {"graphics.grass.quality", "1"},
        {"graphics.itemmeshquality", "1"}, {"graphics.texturequality", "1"},
        {"graphics.shaderlod", "2"}, {"graphics.occlusionculling", "1"},
        {"graphics.rendering", "1"}, {"graphics.parallax", "1"},
        {"graphics.waterreflection", "1"}, {"graphics.watersim", "1"},
    };
    else keys = {
        {"graphics.shadowdistance", "200"}, {"graphics.shadowlights", "4"},
        {"graphics.af", "4"}, {"graphics.antialiasing", "2"},
        {"graphics.grass.displacement", "2"}, {"graphics.grass.quality", "2"},
        {"graphics.itemmeshquality", "2"}, {"graphics.texturequality", "2"},
        {"graphics.shaderlod", "3"}, {"graphics.occlusionculling", "1"},
        {"graphics.rendering", "2"}, {"graphics.parallax", "2"},
        {"graphics.waterreflection", "2"}, {"graphics.watersim", "2"},
    };
    for (auto& k : keys) UpdateCfgKey(cfg, k.key, k.val);
    const char* names[] = { "Competitive", "Balanced", "Quality" };
    Log(std::string("Preset applied: ") + names[which]);
}
static void ApplyExtendedCfg() {
    std::wstring cfg = FindClientCfg();
    if (cfg.empty()) { Log("client.cfg not found"); return; }
    std::vector<PresetKey> keys = {
        {"graphics.motionblur", "0"}, {"graphics.bloom", "0"},
        {"graphics.dof", "0"}, {"graphics.vignette", "0"},
        {"graphics.ambientocclusion", "0"}, {"graphics.contactshadows", "0"},
        {"graphics.detailshadows", "0"}, {"graphics.softshadows", "0"},
        {"graphics.pssm", "0"}, {"graphics.volumetrics", "0"},
        {"graphics.fog", "0"}, {"graphics.lightshafts", "0"},
    };
    for (auto& k : keys) UpdateCfgKey(cfg, k.key, k.val);
    Log("Extended client.cfg applied (+12)");
}
static void ApplyExtraCfg() {
    std::wstring cfg = FindClientCfg();
    if (cfg.empty()) { Log("client.cfg not found"); return; }
    std::vector<PresetKey> keys = {
        {"graphics.objectquality", "0"},
        {"graphics.treequality", "0"},
        {"graphics.shadowcascades", "0"},
        {"graphics.shadowmode", "0"},
        {"graphics.particlequality", "0"},
        {"graphics.effects.motionblur", "0"},
        {"graphics.effects.bloom", "0"},
        {"graphics.effects.antialiasing", "0"},
        {"water.quality", "0"},
        {"water.reflections", "0"},
        {"grass.quality", "0"},
        {"graphics.grassshadows", "0"},
        {"graphics.drawdistance", "1500"},
        {"physics.maxgibs", "0"},
    };
    for (auto& k : keys) UpdateCfgKey(cfg, k.key, k.val);
    Log("Extra client.cfg applied (+14 keys)");
}
static void ApplyPvpPreset() {
    std::wstring cfg = FindClientCfg();
    if (cfg.empty()) { Log("client.cfg not found - launch Rust once"); return; }
    std::vector<PresetKey> keys = {
        {"graphics.shadowlights", "0"}, {"graphics.shadowdistance", "50"},
        {"graphics.detailshadows", "0"}, {"graphics.softshadows", "0"},
        {"graphics.contactshadows", "0"}, {"graphics.pssm", "0"},
        {"graphics.grass.displacement", "0"}, {"graphics.grass.quality", "0"},
        {"graphics.motionblur", "0"}, {"graphics.bloom", "0"},
        {"graphics.dof", "0"}, {"graphics.vignette", "0"},
        {"graphics.ambientocclusion", "0"}, {"graphics.waterreflection", "0"},
        {"graphics.watersim", "0"}, {"graphics.volumetrics", "0"},
        {"graphics.fog", "0"}, {"graphics.lightshafts", "0"},
        {"graphics.parallax", "0"}, {"graphics.drawdistance", "1500"},
        {"graphics.texturequality", "0"}, {"graphics.itemmeshquality", "1"},
        {"graphics.shaderlod", "1"}, {"graphics.antialiasing", "0"},
        {"graphics.af", "1"}, {"graphics.occlusionculling", "1"},
        {"graphics.rendering", "0"}, {"gc.incremental_milliseconds", "1"},
    };
    for (auto& k : keys) UpdateCfgKey(cfg, k.key, k.val);
    Log("PvP preset applied (" + std::to_string(keys.size()) + " keys)");
}
static void SetDynamicGcBuffer() {
    std::string ramStr = RunPS("[math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory/1GB,0)");
    int ramGB = 0;
    try { ramGB = std::stoi(ramStr); } catch (...) {}
    int gcBuffer = 2048;
    if (ramGB >= 32) gcBuffer = 4096;
    else if (ramGB >= 16) gcBuffer = 2048;
    else gcBuffer = 1024;
    std::wstring cfg = FindClientCfg();
    if (cfg.empty()) { Log("client.cfg not found"); return; }
    UpdateCfgKey(cfg, "gc.buffer", std::to_string(gcBuffer));
    UpdateCfgKey(cfg, "gc.incremental_milliseconds", "1");
    Log("Dynamic gc.buffer=" + std::to_string(gcBuffer) + " MB (RAM " + std::to_string(ramGB) + " GB)");
}
static void RestoreClientCfg() {
    std::wstring bak = g_backupDir + L"\\client.cfg.bak";
    std::wstring cfg = FindClientCfg();
    if (cfg.empty()) { Log("client.cfg not found"); return; }
    if (!fs::exists(bak)) { Log("No client.cfg backup"); return; }
    std::error_code ec; fs::copy_file(bak, cfg, fs::copy_options::overwrite_existing, ec);
    if (ec) Log(std::string("Restore failed: ") + ec.message());
    else Log("client.cfg restored from backup");
}
static void AutoApplyRecommendedPreset() {
    if (fs::exists(g_presetFile)) {
        std::ifstream pf(g_presetFile);
        int v = -1;
        if (pf >> v && v >= 0 && v <= 2) { g_activePreset = v; return; }
    }
    Log("First run - detecting hardware for recommended preset...");
    HWInfo hw = DetectHardware();
    int ram = 0, vram = 0;
    try { ram = std::stoi(hw.ramGB); } catch (...) {}
    try { vram = std::stoi(hw.vramGB); } catch (...) {}
    std::string gl = hw.gpu;
    for (auto& ch : gl) ch = (char)tolower((unsigned char)ch);
    bool weak = gl.find("gtx 9") != std::string::npos || gl.find("gtx 10") != std::string::npos ||
                gl.find("rx 4") != std::string::npos || gl.find("rx 5") != std::string::npos ||
                gl.find("intel") != std::string::npos || gl.find("uhd") != std::string::npos;
    bool strong = gl.find("rtx 30") != std::string::npos || gl.find("rtx 40") != std::string::npos ||
                  gl.find("rx 6") != std::string::npos || gl.find("rx 7") != std::string::npos;
    int rec = 1;
    if (ram < 16 || weak || (vram > 0 && vram < 4)) rec = 0;
    else if (strong && ram >= 32 && (vram == 0 || vram >= 8)) rec = 2;
    g_activePreset = rec;
    std::ofstream pf(g_presetFile); pf << rec;
    const char* names[] = { "Competitive", "Balanced", "Quality" };
    Log(std::string("Recommended preset: ") + names[rec]);
}
static void InitPaths() {
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    fs::path exeDir = fs::path(exePath).parent_path();
    g_backupDir = (exeDir / L"rustopt_backup").wstring();
    g_logFile = g_backupDir + L"\\optimizer.log";
    g_presetFile = g_backupDir + L"\\active_preset.txt";
    std::error_code ec; fs::create_directories(g_backupDir, ec);
    FindSteam();
    Log("Session started");
    if (!g_steamPath.empty()) Log("Steam: " + W2A(g_steamPath));
    else Log("Steam not found");
    AutoApplyRecommendedPreset();
}

// ============================================
// game bar / visual / hags
// ============================================
static void DisableGameBar() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_Enabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"ShowStartupPanel", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"UseNexusForGameBarEnabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_HistoricalCaptureEnabled", 0);
    KillByName(L"GameBar.exe"); KillByName(L"GameBarFTServer.exe"); KillByName(L"XboxGameBarWidgets.exe");
    Log("Game Bar disabled");
}
static void EnableGameBar() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_Enabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"ShowStartupPanel", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"UseNexusForGameBarEnabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_HistoricalCaptureEnabled", 1);
    Log("Game Bar enabled");
}
static void ApplyVisualTweaks() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VisualEffects", L"VisualFXSetting", 2);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\PushNotifications", L"ToastEnabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\BackgroundAccessApplications", L"GlobalUserDisabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"AutoGameModeEnabled", 1);
    Log("Visual tweaks applied");
}
static void RevertVisualTweaks() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VisualEffects", L"VisualFXSetting", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\PushNotifications", L"ToastEnabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\BackgroundAccessApplications", L"GlobalUserDisabled", 0);
    Log("Visual restored");
}
static void SetHags(bool enable) {
    DWORD val = enable ? 2 : 1;
    bool ok = RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode", val);
    Log(std::string("HAGS ") + (enable ? "enabled" : "disabled") + (ok ? "" : " (needs admin)"));
}

// ============================================
// smoothness
// ============================================
static void ApplyNagleOff() {
    HKEY hI;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces", 0, KEY_ENUMERATE_SUB_KEYS, &hI) != ERROR_SUCCESS) return;
    wchar_t name[256]; DWORD idx = 0; int count = 0;
    while (RegEnumKeyW(hI, idx++, name, 256) == ERROR_SUCCESS) {
        std::wstring sub = L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\"; sub += name;
        RegSetDWORD(HKEY_LOCAL_MACHINE, sub.c_str(), L"TcpAckFrequency", 1);
        RegSetDWORD(HKEY_LOCAL_MACHINE, sub.c_str(), L"TCPNoDelay", 1);
        RegSetDWORD(HKEY_LOCAL_MACHINE, sub.c_str(), L"TcpDelAckTicks", 0);
        count++;
    }
    RegCloseKey(hI);
    Log("Nagle disabled (" + std::to_string(count) + " interfaces)");
}
static void RevertNagle() {
    HKEY hI;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces", 0, KEY_ENUMERATE_SUB_KEYS, &hI) != ERROR_SUCCESS) return;
    wchar_t name[256]; DWORD idx = 0;
    while (RegEnumKeyW(hI, idx++, name, 256) == ERROR_SUCCESS) {
        std::wstring sub = L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\"; sub += name;
        RegDeleteValueW(HKEY_LOCAL_MACHINE, sub.c_str(), L"TcpAckFrequency");
        RegDeleteValueW(HKEY_LOCAL_MACHINE, sub.c_str(), L"TCPNoDelay");
        RegDeleteValueW(HKEY_LOCAL_MACHINE, sub.c_str(), L"TcpDelAckTicks");
    }
    RegCloseKey(hI);
    Log("Nagle restored");
}
static void ApplyPriorityTweaks() {
    bool ok = RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\PriorityControl", L"Win32PrioritySeparation", 38);
    Log(std::string("Win32PrioritySeparation -> 38 ") + (ok ? "(ok)" : "(needs admin)"));
}
static void RevertPriority() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\PriorityControl", L"Win32PrioritySeparation", 2);
    Log("Win32PrioritySeparation -> 2");
}
static void ApplyMultimediaTweaks() {
    bool ok = true;
    ok &= RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile", L"SystemResponsiveness", 0);
    ok &= RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile", L"NetworkThrottlingIndex", 0xFFFFFFFF);
    ok &= RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"GPU Priority", 8);
    ok &= RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"Priority", 6);
    ok &= RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"Scheduling Category", 0);
    ok &= RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"SFIO Priority", 0);
    Log(std::string("Multimedia tweaks ") + (ok ? "(ok)" : "(partial)"));
}
static void RevertMultimedia() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile", L"SystemResponsiveness", 20);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile", L"NetworkThrottlingIndex", 10);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"Priority", 2);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"Scheduling Category", 2);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Multimedia\\SystemProfile\\Tasks\\Games", L"SFIO Priority", 2);
    Log("Multimedia restored");
}
static void ApplyMouseTweaks() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseThreshold1", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseThreshold2", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseSpeed", 0);
    Log("Mouse accel disabled");
}
static void RevertMouse() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseThreshold1", 6);
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseThreshold2", 10);
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseSpeed", 1);
    Log("Mouse accel restored");
}
static void ApplyFsOptOff() {
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_FSEBehavior", 2);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_HonorUserFSEBehaviorMode", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_DXGIHonorFSEWindowsCompatible", 1);
    Log("FSO disabled (global)");
}
static void RevertFsOpt() {
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_FSEBehavior", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_HonorUserFSEBehaviorMode", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_DXGIHonorFSEWindowsCompatible", 0);
    Log("FSO restored");
}
static void ApplyAnimationTweaks() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\WindowMetrics", L"MinAnimate", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"DragFullWindows", 0);
    Log("Animations disabled");
}
static void RevertAnimations() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\WindowMetrics", L"MinAnimate", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"DragFullWindows", 1);
    Log("Animations restored");
}
static void ApplyDefenderExclusion() {
    if (g_steamPath.empty()) { Log("Defender exclusion: steam path unknown"); return; }
    std::wstring rustPath = g_steamPath + L"\\steamapps\\common\\Rust";
    std::error_code ec;
    if (!fs::exists(rustPath, ec)) { Log("Defender exclusion: Rust folder not found"); return; }
    std::string ps = "Add-MpPreference -ExclusionPath '" + W2A(rustPath) + "' -ErrorAction SilentlyContinue; Add-MpPreference -ExclusionProcess 'RustClient.exe' -ErrorAction SilentlyContinue";
    system(("powershell -NoProfile -Command \"" + ps + "\" >nul 2>&1").c_str());
    Log("Defender exclusions added");
}
static void RevertDefenderExclusion() {
    if (g_steamPath.empty()) return;
    std::wstring rustPath = g_steamPath + L"\\steamapps\\common\\Rust";
    std::string ps = "Remove-MpPreference -ExclusionPath '" + W2A(rustPath) + "' -ErrorAction SilentlyContinue; Remove-MpPreference -ExclusionProcess 'RustClient.exe' -ErrorAction SilentlyContinue";
    system(("powershell -NoProfile -Command \"" + ps + "\" >nul 2>&1").c_str());
    Log("Defender exclusions removed");
}
static void ApplySmoothnessTweaks() {
    ApplyNagleOff(); ApplyPriorityTweaks(); ApplyMultimediaTweaks();
    ApplyMouseTweaks(); ApplyFsOptOff(); ApplyAnimationTweaks(); ApplyDefenderExclusion();
    Log("Smoothness tweaks applied");
}
static void RevertSmoothnessTweaks() {
    RevertNagle(); RevertPriority(); RevertMultimedia(); RevertMouse();
    RevertFsOpt(); RevertAnimations(); RevertDefenderExclusion();
    Log("Smoothness reverted");
}

// ============================================
// Advanced Windows tweaks
// ============================================
static void DisablePowerThrottling() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Power\\PowerThrottling", L"PowerThrottlingOff", 1);
    Log("Power Throttling disabled");
}
static void RevertPowerThrottling() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Power\\PowerThrottling", L"PowerThrottlingOff", 0);
    Log("Power Throttling restored");
}
static void DisableCortana() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Windows Search", L"AllowCortana", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Search", L"CortanaConsent", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Search", L"BingSearchEnabled", 0);
    KillByName(L"Cortana.exe");
    Log("Cortana + Bing search disabled");
}
static void RevertCortana() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Windows Search", L"AllowCortana", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Search", L"CortanaConsent", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Search", L"BingSearchEnabled", 1);
    Log("Cortana + Bing search restored");
}
static void DisableTipsAndSuggestions() {
    const wchar_t* key = L"Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager";
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SubscribedContent-338389Enabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SubscribedContent-353698Enabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SystemPaneSuggestionsEnabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SoftLandingEnabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"RotatingLockScreenEnabled", 0);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SilentInstalledAppsEnabled", 0);
    Log("Tips & Suggestions disabled");
}
static void RevertTipsAndSuggestions() {
    const wchar_t* key = L"Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager";
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SubscribedContent-338389Enabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SubscribedContent-353698Enabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SystemPaneSuggestionsEnabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SoftLandingEnabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"RotatingLockScreenEnabled", 1);
    RegSetDWORD(HKEY_CURRENT_USER, key, L"SilentInstalledAppsEnabled", 1);
    Log("Tips & Suggestions restored");
}
static void DisableDeliveryOptimization() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\DeliveryOptimization", L"DODownloadMode", 0);
    Log("Delivery Optimization (P2P) disabled");
}
static void RevertDeliveryOptimization() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\DeliveryOptimization", L"DODownloadMode", 1);
    Log("Delivery Optimization restored");
}
static void DisableFastStartup() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power", L"HiberbootEnabled", 0);
    Log("Fast Startup disabled");
}
static void RevertFastStartup() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power", L"HiberbootEnabled", 1);
    Log("Fast Startup restored");
}
static void DisableHibernate() {
    system("powercfg /h off >nul 2>&1");
    Log("Hibernate disabled (frees hiberfil.sys)");
}
static void RevertHibernate() {
    system("powercfg /h on >nul 2>&1");
    Log("Hibernate re-enabled");
}
static void DisableStorageSense() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\StorageSense\\Parameters\\StoragePolicy", L"01", 0);
    Log("Storage Sense disabled");
}
static void RevertStorageSense() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\StorageSense\\Parameters\\StoragePolicy", L"01", 1);
    Log("Storage Sense restored");
}
static void DisableLocationTracking() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\location", L"Value", 0);
    Log("Location tracking disabled");
}
static void RevertLocationTracking() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\location", L"Value", 1);
    Log("Location tracking restored");
}
static void DisableSpeechRecognition() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Speech_OneCore\\Settings\\OnlineSpeechRecognition", L"HasAccepted", 0);
    Log("Online speech recognition disabled");
}
static void RevertSpeechRecognition() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Speech_OneCore\\Settings\\OnlineSpeechRecognition", L"HasAccepted", 1);
    Log("Online speech recognition restored");
}
static void DisableHotspot2() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\icssvc\\Settings", L"PeerlessEnabled", 0);
    Log("Hotspot 2.0 disabled");
}
static void RevertHotspot2() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\icssvc\\Settings", L"PeerlessEnabled", 1);
    Log("Hotspot 2.0 restored");
}
static void ApplyAdvancedWinTweaks() {
    DisablePowerThrottling();
    DisableCortana();
    DisableTipsAndSuggestions();
    DisableDeliveryOptimization();
    DisableFastStartup();
    DisableHibernate();
    DisableStorageSense();
    DisableLocationTracking();
    DisableSpeechRecognition();
    DisableHotspot2();
    Log("Advanced Windows tweaks applied (+10)");
}
static void RevertAdvancedWinTweaks() {
    RevertPowerThrottling();
    RevertCortana();
    RevertTipsAndSuggestions();
    RevertDeliveryOptimization();
    RevertFastStartup();
    RevertHibernate();
    RevertStorageSense();
    RevertLocationTracking();
    RevertSpeechRecognition();
    RevertHotspot2();
    Log("Advanced Windows tweaks reverted");
}

// ============================================
// IFEO / GPU pref / NIC / QoS
// ============================================
static void SetIfeoPriority() {
    std::wstring key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\RustClient.exe";
    bool ok = RegSetDWORD(HKEY_LOCAL_MACHINE, key.c_str(), L"CpuPriorityClass", 3);
    Log(std::string("IFEO CpuPriorityClass=3 ") + (ok ? "(ok)" : "(needs admin)"));
}
static void RevertIfeoPriority() {
    std::wstring key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\RustClient.exe";
    HKEY h;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
        RegDeleteValueW(h, L"CpuPriorityClass");
        RegCloseKey(h);
        Log("IFEO priority removed");
    }
}
static void SetGpuPreference() {
    if (g_steamPath.empty()) { Log("GPU pref: steam path unknown"); return; }
    std::wstring exePath = g_steamPath + L"\\steamapps\\common\\Rust\\RustClient.exe";
    std::error_code ec;
    if (!fs::exists(exePath, ec)) { Log("GPU pref: RustClient.exe not found"); return; }
    HKEY h;
    const wchar_t* sub = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS) {
        Log("GPU pref: failed to open reg key"); return;
    }
    std::wstring val = L"GpuPreference=2;";
    LONG r = RegSetValueExW(h, exePath.c_str(), 0, REG_SZ, (const BYTE*)val.c_str(), (DWORD)((val.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    Log(std::string("GPU preference -> discrete ") + (r == ERROR_SUCCESS ? "(ok)" : "(failed)"));
}
static void RevertGpuPreference() {
    if (g_steamPath.empty()) return;
    std::wstring exePath = g_steamPath + L"\\steamapps\\common\\Rust\\RustClient.exe";
    HKEY h;
    const wchar_t* sub = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
    if (RegOpenKeyExW(HKEY_CURRENT_USER, sub, 0, KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
        RegDeleteValueW(h, exePath.c_str());
        RegCloseKey(h);
        Log("GPU preference removed");
    }
}
static void DisableNicPowerSaving() {
    const char* ps = "Get-NetAdapter | Where-Object {$_.Status -eq 'Up'} | ForEach-Object { "
                     "Set-NetAdapterAdvancedProperty -Name $_.Name -DisplayName 'Energy Efficient Ethernet' -DisplayValue 'Disabled' -ErrorAction SilentlyContinue; "
                     "Set-NetAdapterPowerManagement -Name $_.Name -WakeOnMagicPacket Disabled -ErrorAction SilentlyContinue }";
    std::string cmd = std::string("powershell -NoProfile -Command \"") + ps + "\" >nul 2>&1";
    system(cmd.c_str());
    Log("NIC power saving disabled (needs admin)");
}
static void SetQosDscp() {
    const char* ps = "New-NetQosPolicy -Name 'RustDSCP46' -AppPathNameMatchCondition 'RustClient.exe' -DSCPAction 46 -NetworkProfile All -ErrorAction SilentlyContinue | Out-Null";
    std::string cmd = std::string("powershell -NoProfile -Command \"") + ps + "\" >nul 2>&1";
    system(cmd.c_str());
    Log("QoS DSCP 46 policy for RustClient.exe (needs admin)");
}
static void RevertQosPolicy() {
    system("powershell -NoProfile -Command \"Remove-NetQosPolicy -Name 'RustDSCP46' -Confirm:$false -ErrorAction SilentlyContinue\" >nul 2>&1");
    Log("QoS policy removed");
}

// ============================================
// services
// ============================================
struct SvcBackup { std::wstring name; DWORD startType; };
static std::vector<SvcBackup> g_svcBackups;
static void SaveServiceBackup() {
    std::vector<SvcBackup> existing;
    {
        std::ifstream f(g_backupDir + L"\\services_backup.txt");
        std::string line;
        while (std::getline(f, line)) {
            size_t eq = line.find('='); if (eq == std::string::npos) continue;
            try { existing.push_back({ A2W(line.substr(0, eq)), (DWORD)std::stoul(line.substr(eq + 1)) }); } catch (...) {}
        }
    }
    for (auto& b : g_svcBackups) {
        bool found = false;
        for (auto& e : existing) if (_wcsicmp(e.name.c_str(), b.name.c_str()) == 0) { found = true; break; }
        if (!found) existing.push_back(b);
    }
    std::ofstream f(g_backupDir + L"\\services_backup.txt");
    for (auto& b : existing) f << W2A(b.name) << "=" << b.startType << "\n";
}
static void LoadServiceBackup() {
    std::ifstream f(g_backupDir + L"\\services_backup.txt");
    if (!f) return;
    g_svcBackups.clear(); std::string line;
    while (std::getline(f, line)) {
        size_t eq = line.find('='); if (eq == std::string::npos) continue;
        try { g_svcBackups.push_back({ A2W(line.substr(0, eq)), (DWORD)std::stoul(line.substr(eq + 1)) }); } catch (...) {}
    }
}
static void DisableServices() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) { Log("Services: run as administrator"); return; }
    const wchar_t* names[] = { L"DiagTrack", L"dmwappushservice", L"SysMain", L"WSearch", L"XblAuthManager", L"XblGameSave", L"XboxGipSvc", L"XboxNetApiSvc" };
    g_svcBackups.clear();
    for (auto n : names) {
        SC_HANDLE svc = OpenServiceW(scm, n, SERVICE_CHANGE_CONFIG | SERVICE_QUERY_CONFIG);
        if (!svc) continue;
        LPQUERY_SERVICE_CONFIGW cfg = nullptr; DWORD needed = 0;
        QueryServiceConfigW(svc, nullptr, 0, &needed);
        if (needed) {
            cfg = (LPQUERY_SERVICE_CONFIGW)LocalAlloc(LPTR, needed);
            if (QueryServiceConfigW(svc, cfg, needed, &needed)) g_svcBackups.push_back({ n, cfg->dwStartType });
            LocalFree(cfg);
        }
        ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    SaveServiceBackup();
    Log("Services disabled (" + std::to_string(g_svcBackups.size()) + ")");
}
static void DisableExtraServices() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) { Log("Extra services: run as administrator"); return; }
    const wchar_t* names[] = {
        L"PrintNotify", L"Fax", L"RemoteRegistry", L"TermService",
        L"WMPNetworkSvc", L"WindowsInsiderService", L"TapiSrv", L"WerSvc",
        L"TabletInputService", L"lmhosts", L"SCardSvr", L"TrkWks",
        L"lltdsvc", L"p2psvc", L"p2pimsvc", L"PNRPsvc", L"WpcMonSvc",
        L"RetailDemo", L"MapsBroker"
    };
    g_svcBackups.clear();
    for (auto n : names) {
        SC_HANDLE svc = OpenServiceW(scm, n, SERVICE_CHANGE_CONFIG | SERVICE_QUERY_CONFIG);
        if (!svc) continue;
        LPQUERY_SERVICE_CONFIGW cfg = nullptr; DWORD needed = 0;
        QueryServiceConfigW(svc, nullptr, 0, &needed);
        if (needed) {
            cfg = (LPQUERY_SERVICE_CONFIGW)LocalAlloc(LPTR, needed);
            if (QueryServiceConfigW(svc, cfg, needed, &needed)) g_svcBackups.push_back({ n, cfg->dwStartType });
            LocalFree(cfg);
        }
        ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    SaveServiceBackup();
    Log("Extra services disabled (" + std::to_string(g_svcBackups.size()) + ")");
}
static void RestoreServices() {
    LoadServiceBackup();
    if (g_svcBackups.empty()) { Log("No services backup"); return; }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) { Log("Services restore: run as administrator"); return; }
    int restored = 0;
    for (auto& b : g_svcBackups) {
        SC_HANDLE svc = OpenServiceW(scm, b.name.c_str(), SERVICE_CHANGE_CONFIG);
        if (svc) {
            ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, b.startType, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
            CloseServiceHandle(svc);
            restored++;
        }
    }
    CloseServiceHandle(scm);
    Log("Services restored (" + std::to_string(restored) + ")");
}

// ============================================
// OneDrive / Copilot / Widgets / VBS
// ============================================
static void DisableOneDrive() {
    KillByName(L"OneDrive.exe");
    system("taskkill /f /im OneDrive.exe >nul 2>&1");
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"OneDrive", 0);
    system("schtasks /change /tn \"OneDriveStandaloneUpdater\" /disable >nul 2>&1");
    system("schtasks /change /tn \"OneDriveReportingTask\" /disable >nul 2>&1");
    Log("OneDrive disabled");
}
static void RevertOneDrive() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"OneDrive", 1);
    system("schtasks /change /tn \"OneDriveStandaloneUpdater\" /enable >nul 2>&1");
    system("schtasks /change /tn \"OneDriveReportingTask\" /enable >nul 2>&1");
    Log("OneDrive re-enabled");
}
static void DisableCopilot() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Policies\\Microsoft\\Windows\\WindowsCopilot", L"TurnOffWindowsCopilot", 1);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"ShowCopilotButton", 0);
    KillByName(L"Copilot.exe");
    Log("Copilot disabled");
}
static void RevertCopilot() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Policies\\Microsoft\\Windows\\WindowsCopilot", L"TurnOffWindowsCopilot", 0);
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"ShowCopilotButton", 1);
    Log("Copilot re-enabled");
}
static void DisableWidgets() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"TaskbarDa", 0);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Dsh", L"AllowNewsAndInterests", 0);
    Log("Widgets disabled");
}
static void RevertWidgets() {
    RegSetDWORD(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"TaskbarDa", 1);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Dsh", L"AllowNewsAndInterests", 1);
    Log("Widgets re-enabled");
}
static void EnableUltimatePerformance() {
    system("powercfg -duplicatescheme e9a42b02-d5df-448d-aa00-03f14749eb61 >nul 2>&1");
    int r = system("powercfg /setactive e9a42b02-d5df-448d-aa00-03f14749eb61 >nul 2>&1");
    if (r == 0) Log("Power plan -> Ultimate Performance");
    else { system("powercfg /setactive SCHEME_MIN >nul 2>&1"); Log("Power plan -> High Performance"); }
}
static void DisableVBS() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity", L"Enabled", 0);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard", L"EnableVirtualizationBasedSecurity", 0);
    system("bcdedit /set hypervisorlaunchtype off >nul 2>&1");
    Log("VBS / Memory Integrity disabled (reboot required)");
}
static void RevertVBS() {
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity", L"Enabled", 1);
    RegSetDWORD(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard", L"EnableVirtualizationBasedSecurity", 1);
    system("bcdedit /set hypervisorlaunchtype auto >nul 2>&1");
    Log("VBS re-enabled (reboot required)");
}

// ============================================
// shaders / power / background
// ============================================
static void ClearShaderCaches() {
    if (!g_steamPath.empty()) {
        fs::path cacheDir = fs::path(g_steamPath) / L"steamapps" / L"workshop" / L"content" / L"252490";
        std::error_code ec;
        if (fs::exists(cacheDir, ec)) { fs::remove_all(cacheDir, ec); if (!ec) Log("Workshop cache cleared"); }
    }
    system("del /q /f \"%LOCALAPPDATA%\\D3DSCache\\*\" >nul 2>&1");
    system("del /q /f \"%LOCALAPPDATA%\\NVIDIA\\DXCache\\*\" >nul 2>&1");
    system("del /q /f \"%LOCALAPPDATA%\\AMD\\DxCache\\*\" >nul 2>&1");
    system("del /q /f \"%LOCALAPPDATA%\\AMD\\GLCache\\*\" >nul 2>&1");
    Log("Shader caches cleared");
}
static std::string GetActivePowerGuid() {
    FILE* p = _popen("powercfg /getactivescheme", "r");
    if (!p) return {};
    char buf[512]; std::string out;
    while (fgets(buf, sizeof(buf), p)) out += buf;
    _pclose(p);
    size_t pos = out.find("GUID: ");
    if (pos == std::string::npos) return {};
    pos += 6;
    if (out.size() < pos + 36) return {};
    return out.substr(pos, 36);
}
static void SwitchPowerPlanHighPerf() {
    if (g_powerPlanSwitched) return;
    std::string cur = GetActivePowerGuid();
    if (!cur.empty() && cur != "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c" && cur != "e9a42b02-d5df-448d-aa00-03f14749eb61") {
        g_originalPowerGuid = cur;
    }
    if (system("powercfg /setactive e9a42b02-d5df-448d-aa00-03f14749eb61 >nul 2>&1") != 0) {
        system("powercfg /setactive SCHEME_MIN >nul 2>&1");
    }
    g_powerPlanSwitched = true;
    Log("Power plan -> High/Ultimate Performance");
}
static void RestorePowerPlan() {
    if (!g_powerPlanSwitched) return;
    if (!g_originalPowerGuid.empty()) {
        std::string cmd = "powercfg /setactive " + g_originalPowerGuid + " >nul 2>&1";
        system(cmd.c_str());
        Log("Power plan restored");
    } else {
        system("powercfg /setactive SCHEME_BALANCED >nul 2>&1");
        Log("Power plan -> Balanced");
    }
    g_powerPlanSwitched = false;
}
static void RevertPowerTweaks() {
    system("powercfg /setactive SCHEME_BALANCED >nul 2>&1");
    system("powercfg /setacvalueindex SCHEME_CURRENT SUB_SLEEP BD3B718A-0680-4D9D-8AB2-E1D2B4AC806D 1 >nul 2>&1");
    system("powercfg /setdcvalueindex SCHEME_CURRENT SUB_SLEEP BD3B718A-0680-4D9D-8AB2-E1D2B4AC806D 1 >nul 2>&1");
    system("powercfg /setactive SCHEME_CURRENT >nul 2>&1");
    Log("Power restored");
}
static void ThrottleBackgroundApps() {
    g_throttled.clear();
    const wchar_t* names[] = { L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe",
                               L"opera.exe", L"EpicGamesLauncher.exe", L"Battle.net.exe", L"Discord.exe" };
    for (auto n : names) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        PROCESSENTRY32W pe{ sizeof(pe) };
        if (Process32FirstW(snap, &pe)) do {
            if (_wcsicmp(pe.szExeFile, n) == 0) {
                HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pe.th32ProcessID);
                if (h) {
                    DWORD orig = GetPriorityClass(h);
                    SetPriorityClass(h, BELOW_NORMAL_PRIORITY_CLASS);
                    g_throttled.push_back({ pe.th32ProcessID, orig });
                    CloseHandle(h);
                }
            }
        } while (Process32NextW(snap, &pe));
        CloseHandle(snap);
    }
    if (!g_throttled.empty()) Log("Throttled " + std::to_string(g_throttled.size()) + " bg processes");
}
static void RestoreBackgroundApps() {
    if (g_throttled.empty()) return;
    for (auto& p : g_throttled) {
        HANDLE h = OpenProcess(PROCESS_SET_INFORMATION, FALSE, p.first);
        if (h) { SetPriorityClass(h, p.second); CloseHandle(h); }
    }
    Log("Restored " + std::to_string(g_throttled.size()) + " bg processes");
    g_throttled.clear();
}

// ============================================
// Steam launch options
// ============================================
static std::string GetLaunchOptionsAdaptive() {
    std::string ramStr = RunPS("[math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory/1GB,0)");
    int ramGB = 16;
    try { ramGB = std::stoi(ramStr); } catch (...) {}
    int maxMem = ramGB * 1024 * 3 / 4;
    if (maxMem < 2048) maxMem = 2048;
    if (maxMem > 24576) maxMem = 24576;
    char buf[512];
    snprintf(buf, sizeof(buf),
        "-high -maxMem=%d -malloc=system -force-d3d11-no-singlethreaded "
        "-gc.buffer 4096 -window-mode exclusive -nolog",
        maxMem);
    return std::string(buf);
}
static bool IsSteamRunning() {
    return FindProcess(L"steam.exe") != 0 || FindProcess(L"steamwebhelper.exe") != 0;
}
static bool SetSteamLaunchOptions(const std::string& options) {
    if (IsSteamRunning()) {
        Log("WARN: Steam is running - localconfig.vdf may be overwritten on exit");
    }
    if (g_steamPath.empty()) { Log("Steam path unknown"); return false; }
    fs::path userdata = fs::path(g_steamPath) / L"userdata";
    if (!fs::exists(userdata)) { Log("Steam userdata not found"); return false; }
    for (auto& entry : fs::directory_iterator(userdata)) {
        fs::path vdf = entry.path() / L"config" / L"localconfig.vdf";
        if (!fs::exists(vdf)) continue;
        std::ifstream in(vdf, std::ios::binary);
        std::stringstream ss; ss << in.rdbuf();
        std::string content = ss.str();
        in.close();
        size_t appPos = content.find("\"252490\"");
        if (appPos == std::string::npos) {
            Log("252490 section not in localconfig.vdf - open Rust properties once");
            continue;
        }
        size_t loPos = content.find("\"LaunchOptions\"", appPos);
        size_t searchEnd = std::min(content.size(), appPos + 8192);
        bool replaced = false;
        if (loPos != std::string::npos && loPos < searchEnd) {
            size_t q1 = content.find('"', loPos + 16);
            size_t q2 = (q1 != std::string::npos) ? content.find('"', q1 + 1) : std::string::npos;
            if (q2 != std::string::npos) { content.replace(q1 + 1, q2 - q1 - 1, options); replaced = true; }
        }
        if (!replaced) {
            size_t brace = content.find('{', appPos);
            if (brace == std::string::npos) continue;
            std::string insert = "\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"" + options + "\"";
            content.insert(brace + 1, insert);
        }
        fs::path backup = fs::path(g_backupDir) / L"localconfig.vdf.bak";
        if (!fs::exists(backup)) {
            std::error_code ec; fs::copy_file(vdf, backup, ec);
            if (!ec) Log("Backed up localconfig.vdf");
        }
        std::ofstream out(vdf, std::ios::binary);
        out << content;
        out.close();
        std::ifstream v(vdf, std::ios::binary);
        std::stringstream vss; vss << v.rdbuf();
        v.close();
        if (vss.str().find(options) != std::string::npos) {
            Log("Steam launch options set + verified: " + options);
            return true;
        }
        Log("Steam launch options: write failed");
        return false;
    }
    Log("localconfig.vdf not found");
    return false;
}
static bool RevertSteamLaunchOptions() {
    if (g_steamPath.empty()) return false;
    fs::path backup = fs::path(g_backupDir) / L"localconfig.vdf.bak";
    if (!fs::exists(backup)) { Log("No localconfig.vdf backup"); return false; }
    fs::path userdata = fs::path(g_steamPath) / L"userdata";
    for (auto& entry : fs::directory_iterator(userdata)) {
        fs::path vdf = entry.path() / L"config" / L"localconfig.vdf";
        if (fs::exists(vdf)) {
            std::error_code ec; fs::copy_file(backup, vdf, fs::copy_options::overwrite_existing, ec);
            if (!ec) { Log("localconfig.vdf restored"); return true; }
        }
    }
    return false;
}

// ============================================
// autostart
// ============================================
static void CreateAutostart() {
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::string cmd = "schtasks /create /tn \"RustOptimizer\" /tr \"\\\"" + W2A(exePath) + "\\\"\" /sc onlogon /f >nul 2>&1";
    int r = system(cmd.c_str());
    Log(std::string("Autostart ") + (r == 0 ? "created" : "failed (needs admin?)"));
}
static void RemoveAutostart() {
    int r = system("schtasks /delete /tn \"RustOptimizer\" /f >nul 2>&1");
    Log(std::string("Autostart ") + (r == 0 ? "removed" : "not found"));
}

// ============================================
// GPU monitor
// ============================================
static void ShowGpuMonitor() {
    std::string ps =
        "Add-Type -AssemblyName System.Windows.Forms\n"
        "$form = New-Object System.Windows.Forms.Form\n"
        "$form.Text = 'GPU Monitor'\n"
        "$form.Size = New-Object System.Drawing.Size(420, 200)\n"
        "$form.StartPosition = 'CenterScreen'\n"
        "$lbl = New-Object System.Windows.Forms.Label\n"
        "$lbl.Font = New-Object System.Drawing.Font('Consolas', 12)\n"
        "$lbl.Location = New-Object System.Drawing.Point(10, 10)\n"
        "$lbl.Size = New-Object System.Drawing.Size(390, 140)\n"
        "$form.Controls.Add($lbl)\n"
        "$timer = New-Object System.Windows.Forms.Timer\n"
        "$timer.Interval = 1000\n"
        "$timer.Add_Tick({\n"
        "  try {\n"
        "    $gpu = (Get-Counter '\\GPU Engine(*)\\Utilization Percentage' -ErrorAction SilentlyContinue).CounterSamples | Measure-Object CookedValue -Maximum\n"
        "    $cpu = (Get-Counter '\\Processor(_Total)\\% Processor Time' -ErrorAction SilentlyContinue).CounterSamples.CookedValue\n"
        "    $mem = [math]::Round((Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory/1024,0)\n"
        "    $lbl.Text = 'GPU: ' + [math]::Round($gpu.Maximum,1) + ' %' + [Environment]::NewLine + 'CPU: ' + [math]::Round($cpu,1) + ' %' + [Environment]::NewLine + 'Free RAM: ' + $mem + ' MB'\n"
        "  } catch {}\n"
        "})\n"
        "$timer.Start()\n"
        "[void]$form.ShowDialog()\n";
    std::wstring scriptPath = g_backupDir + L"\\gpu_monitor.ps1";
    std::ofstream f(scriptPath);
    f << ps; f.close();
    std::wstring cmd = L"start powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + scriptPath + L"\"";
    _wsystem(cmd.c_str());
    Log("GPU monitor launched");
}

// ============================================
// PvP GUIDE
// ============================================
static void ShowPvpGuide() {
    Log("=== ГАЙД: PvP ГРАФИКА В RUST ===");
    Log("--- В ИГРЕ (Settings -> Graphics) ---");
    Log("Object Quality:      Low   -> САМЫЙ ВАЖНЫЙ, может удвоить FPS");
    Log("Shadow Quality:      0     -> +22% FPS");
    Log("Shadow Cascades:     No Cascades -> +12% FPS");
    Log("Max Shadow Lights:   0     -> +8% FPS");
    Log("Grass Displacement:  Off   -> +10% FPS");
    Log("Tree Quality:        Low   -> +12% FPS");
    Log("Water Quality:       0     -> +15% FPS");
    Log("Water Reflections:   0");
    Log("Draw Distance:       1500");
    Log("Motion Blur:         Off");
    Log("Depth of Field:      Off");
    Log("VSync:               Off");
    Log("Anti-Aliasing:       Off");
    Log("Texture Quality:     Low");
    Log("Model Quality:       Medium");
    Log("Shader LOD:          1");
    Log("Screen Mode:         Exclusive Fullscreen");
    Log("Max Framerate:       = герцовка монитора");
    Log("--- NVIDIA REFLEX ---");
    Log("Settings -> Graphics -> NVIDIA Reflex: On + Boost");
    Log("--- DLSS (RTX) ---");
    Log("Quality -> +10-12% FPS");
    Log("--- В КОНСОЛИ (F1) ---");
    Log("perf 1");
    Log("fps.limit 0");
    Log("bind p \"gc.collect;pool.clear_assets;pool.clear_memory;pool.clear_prefabs\"");
    Log("--- NVIDIA CONTROL PANEL ---");
    Log("Low Latency Mode: Ultra");
    Log("Power Management: Prefer Maximum Performance");
    Log("Shader Cache Size: 10 GB");
    Log("Texture Filtering: High Performance");
    Log("Vertical Sync: Off");
    Log("--- WINDOWS ---");
    Log("Pagefile: 16-32 GB на NVMe SSD (фиксированный)");
    Log("HAGS: попробуй ВКЛ для сравнения");
    Log("=== КОНЕЦ ГАЙДА ===");
    SetStatus(L"PvP гайд в логе");
}

// ============================================
// APPLY ALL
// ============================================
static void ApplyFullOpt() {
    Log("=== ЗАПУСК ПОЛНОЙ ОПТИМИЗАЦИИ ===");

    DisableGameBar();
    ApplyVisualTweaks();
    ApplySmoothnessTweaks();
    ApplyAdvancedWinTweaks();
    SetHags(false);
    DisableServices();
    DisableExtraServices();
    DisableOneDrive();
    DisableCopilot();
    DisableWidgets();
    SetIfeoPriority();
    SetGpuPreference();
    DisableNicPowerSaving();
    SetQosDscp();
    ClearShaderCaches();

    EnableUltimatePerformance();
    system("powercfg /setacvalueindex SCHEME_CURRENT SUB_SLEEP BD3B718A-0680-4D9D-8AB2-E1D2B4AC806D 0 >nul 2>&1");
    system("powercfg /setdcvalueindex SCHEME_CURRENT SUB_SLEEP BD3B718A-0680-4D9D-8AB2-E1D2B4AC806D 0 >nul 2>&1");
    system("powercfg /setactive SCHEME_CURRENT >nul 2>&1");

    DisableVBS();

    SetSteamLaunchOptions(GetLaunchOptionsAdaptive());

    ApplyPreset(g_activePreset);
    ApplyExtendedCfg();
    ApplyExtraCfg();
    ApplyPvpPreset();
    SetDynamicGcBuffer();
    CreateAutostart();

    Log("=== ПОЛНАЯ ОПТИМИЗАЦИЯ ЗАВЕРШЕНА - перезагрузка рекомендуется ===");
    SetStatus(L"Оптимизация применена - рекомендуется перезагрузка");
}

// ============================================
// REVERT ALL
// ============================================
static void RevertAll() {
    Log("=== ВОЗВРАТ ВСЕХ НАСТРОЕК ===");

    RevertSmoothnessTweaks();
    RevertAdvancedWinTweaks();
    RevertVisualTweaks();
    EnableGameBar();
    SetHags(true);
    RestoreServices();
    RevertOneDrive();
    RevertCopilot();
    RevertWidgets();
    RevertVBS();
    RevertPowerTweaks();
    RevertIfeoPriority();
    RevertGpuPreference();
    RevertQosPolicy();
    RestoreBackgroundApps();
    RestoreClientCfg();
    RevertSteamLaunchOptions();
    RemoveAutostart();

    Log("=== ВСЁ ВОЗВРАЩЕНО - перезагрузка рекомендуется ===");
    SetStatus(L"Все настройки возвращены - рекомендуется перезагрузка");
}

// ============================================
// info
// ============================================
static void ShowHardwareInfo() {
    Log("Определение характеристик...");
    HWInfo hw = DetectHardware();
    Log("CPU:   " + (hw.cpu.empty() ? "unknown" : hw.cpu));
    Log("GPU:   " + (hw.gpu.empty() ? "unknown" : hw.gpu));
    Log("VRAM:  " + (hw.vramGB.empty() ? "unknown" : hw.vramGB + " GB"));
    Log("RAM:   " + (hw.ramGB.empty() ? "unknown" : hw.ramGB + " GB"));
    Log("OS:    " + (hw.os.empty() ? "unknown" : hw.os));
    const char* names[] = { "Competitive", "Balanced", "Quality" };
    Log(std::string("Активный пресет: ") + names[g_activePreset]);
    Log("Launch options (адаптив): " + GetLaunchOptionsAdaptive());
    SetStatus(L"Характеристики определены - смотри лог");
}

// ============================================
// watcher
// ============================================
static void WatcherThread() {
    DWORD lastPid = 0;
    while (true) {
        DWORD pid = FindProcess(L"RustClient.exe");
        if (pid && pid != lastPid) {
            BoostPriority(pid);
            TrimWorkingSet(pid);
            Log("Rust запущен (pid " + std::to_string(pid) + ") - приоритет поднят");
            SwitchPowerPlanHighPerf();
            ThrottleBackgroundApps();
            ApplyPreset(g_activePreset);
            ApplyPvpPreset();
            SetSteamLaunchOptions(GetLaunchOptionsAdaptive());
            lastPid = pid;
        } else if (!pid && lastPid != 0) {
            Log("Rust закрыт - возврат настроек");
            RestorePowerPlan();
            RestoreBackgroundApps();
            lastPid = 0;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}

// ============================================
// GUI
// ============================================
static HWND MakeButton(HWND parent, const wchar_t* text, int id, int x, int y, int w, int h) {
    return CreateWindowExW(0, L"BUTTON", text, WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
                           x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
}
static HWND MakeGroup(HWND parent, const wchar_t* text, int x, int y, int w, int h) {
    return CreateWindowExW(0, L"BUTTON", text, WS_VISIBLE | WS_CHILD | BS_GROUPBOX,
                           x, y, w, h, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_hwnd = h;
        g_bgBrush = CreateSolidBrush(RGB(30, 30, 35));
        HFONT font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT bold = CreateFontW(-22, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

        HWND title = CreateWindowExW(0, L"STATIC", L"Rust Optimizer", WS_VISIBLE | WS_CHILD,
                                     20, 10, 500, 36, h, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(title, WM_SETFONT, (WPARAM)bold, TRUE);

        MakeGroup(h, L"Оптимизация", 20, 55, 550, 130);
        MakeButton(h, L"Запустить оптимизацию (Полная оптимизация)", ID_BTN_APPLY_ALL, 40, 85, 510, 40);
        MakeButton(h, L"Вернуть всё обратно", ID_BTN_REVERT_ALL, 40, 130, 510, 40);

        MakeGroup(h, L"Информация", 20, 200, 550, 190);
        MakeButton(h, L"Узнать характеристики", ID_BTN_DETECT_HW, 40, 230, 510, 40);
        MakeButton(h, L"Гайд: PvP графика (в лог)", ID_BTN_PVP_GUIDE, 40, 280, 510, 40);
        MakeButton(h, L"Применить PvP-пресет", ID_BTN_PVP_APPLY, 40, 330, 510, 40);

        g_logEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_VISIBLE | WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
            590, 55, 1300, 850, h, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_logEdit, WM_SETFONT, (WPARAM)font, TRUE);

        g_status = CreateWindowExW(0, L"STATIC", L"Готов", WS_VISIBLE | WS_CHILD,
                                   20, 920, 1870, 28, h, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)font, TRUE);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w;
        SetTextColor(dc, RGB(230, 230, 230));
        SetBkColor(dc, RGB(30, 30, 35));
        return (LRESULT)g_bgBrush;
    }
    case WM_COMMAND: {
        int id = LOWORD(w);
        switch (id) {
        case ID_BTN_APPLY_ALL: ApplyFullOpt(); break;
        case ID_BTN_REVERT_ALL: RevertAll(); break;
        case ID_BTN_DETECT_HW: {
            ShowHardwareInfo();
            int r = MessageBoxW(h, L"Запустить GPU-монитор?", L"GPU Monitor", MB_YESNO | MB_ICONQUESTION);
            if (r == IDYES) ShowGpuMonitor();
            break;
        }
        case ID_BTN_PVP_GUIDE: ShowPvpGuide(); break;
        case ID_BTN_PVP_APPLY: ApplyPvpPreset(); SetStatus(L"PvP пресет применён"); break;
        }
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    InitCommonControls();
    InitPaths();

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(30, 30, 35));
    wc.lpszClassName = L"RustOptWnd";
    RegisterClassExW(&wc);

    HWND h = CreateWindowExW(0, L"RustOptWnd", L"Rust Optimizer",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1920, 1080, nullptr, nullptr, hi, nullptr);
    ShowWindow(h, show);
    ShowWindow(h, SW_MAXIMIZE);
    UpdateWindow(h);

    std::thread(WatcherThread).detach();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
