// Out-of-process OpenXR render-size probe (tfocvr_xrprobe.exe).
// Keeps early OpenXR runtime DLLs out of TFOC.exe before dgVoodoo/D3D9 initializes.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <openxr/openxr.h>
#include <algorithm>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

static std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view)
{
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | view, &k) != ERROR_SUCCESS) return L"";
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD type = 0, size = sizeof(buf) - sizeof(wchar_t);
    LSTATUS s = RegQueryValueExW(k, value, nullptr, &type, (BYTE*)buf, &size);
    RegCloseKey(k);
    return s == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) ? buf : L"";
}

static std::wstring DirOf(const std::wstring& path)
{
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"" : path.substr(0, s + 1);
}

static std::string ExtractJsonField(const std::wstring& path, const char* key, char openCh)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return "";
    std::string text;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 65536;) text.append(buf, n);
    fclose(f);
    size_t p = text.find(key);
    if (p == std::string::npos || (p = text.find(openCh, p)) == std::string::npos) return "";
    if ((p = text.find('"', p)) == std::string::npos) return "";
    std::string out;
    for (p++; p < text.size() && text[p] != '"'; p++) {
        if (text[p] == '\\' && p + 1 < text.size()) p++;
        out += text[p];
    }
    return out;
}

static bool Is32BitRuntimeManifest(const std::wstring& json)
{
    std::string lib = ExtractJsonField(json, "\"library_path\"", ':');
    if (lib.empty()) return false;
    int wn = MultiByteToWideChar(CP_UTF8, 0, lib.c_str(), -1, nullptr, 0);
    if (wn <= 1) return false;
    std::wstring path((size_t)wn - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, lib.c_str(), -1, &path[0], wn);
    if (!(path.size() > 1 && (path[1] == L':' || (path[0] == L'\\' && path[1] == L'\\'))))
        path = DirOf(json) + path;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos = {}; IMAGE_FILE_HEADER fh = {};
    DWORD got = 0, sig = 0;
    bool ok = ReadFile(h, &dos, sizeof(dos), &got, nullptr) && got == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
              SetFilePointer(h, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
              ReadFile(h, &sig, sizeof(sig), &got, nullptr) && sig == IMAGE_NT_SIGNATURE &&
              ReadFile(h, &fh, sizeof(fh), &got, nullptr) && got == sizeof(fh) && fh.Machine == IMAGE_FILE_MACHINE_I386;
    CloseHandle(h);
    return ok;
}

static bool UseA32BitRuntime()
{
    wchar_t env[8] = {};
    if (GetEnvironmentVariableW(L"XR_RUNTIME_JSON", env, 8)) return false;
    const wchar_t* kKey = L"SOFTWARE\\Khronos\\OpenXR\\1";
    std::wstring active64 = RegString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime", KEY_WOW64_64KEY);
    std::wstring active32 = RegString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime", KEY_WOW64_32KEY);
    if (!active32.empty() && Is32BitRuntimeManifest(active32)) return false;
    std::vector<std::wstring> cand;
    std::wstring dir = DirOf(active64);
    if (!dir.empty()) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"*.json").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) { do cand.push_back(dir + fd.cFileName); while (FindNextFileW(h, &fd)); FindClose(h); }
    }
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\AvailableRuntimes", 0, KEY_READ | KEY_WOW64_32KEY, &k) == ERROR_SUCCESS) {
        wchar_t name[MAX_PATH * 2];
        for (DWORD i = 0;; i++) {
            DWORD nlen = MAX_PATH * 2, type = 0, val = 1, vlen = sizeof(val);
            if (RegEnumValueW(k, i, name, &nlen, nullptr, &type, (BYTE*)&val, &vlen) != ERROR_SUCCESS) break;
            if (type == REG_DWORD && val == 0) cand.push_back(name);
        }
        RegCloseKey(k);
    }
    wchar_t la[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) {
        std::string svr = ExtractJsonField(std::wstring(la) + L"\\openvr\\openvrpaths.vrpath", "\"runtime\"", '[');
        if (!svr.empty()) {
            int wn = MultiByteToWideChar(CP_UTF8, 0, svr.c_str(), -1, nullptr, 0);
            if (wn > 1) {
                std::wstring w((size_t)wn - 1, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, svr.c_str(), -1, &w[0], wn);
                if (w.back() != L'\\' && w.back() != L'/') w += L'\\';
                cand.push_back(w + L"steamxr_win32.json");
            }
        }
    }
    for (const auto& c : cand) {
        if (Is32BitRuntimeManifest(c)) { SetEnvironmentVariableW(L"XR_RUNTIME_JSON", c.c_str()); return true; }
    }
    return false;
}

int main()
{
    char env[64] = {};
    if (GetEnvironmentVariableA("TFOCVR_PROBE_SIZE", env, sizeof(env)) > 0) {
        int w = 0, h = 0; char sep = 0;
        if (sscanf_s(env, "%d%c%d", &w, &sep, 1, &h) == 3 && (sep == 'x' || sep == 'X') && w >= 640 && h >= 640) {
            printf("%d %d 16384 16384\tEnvOverride\n", w, h);
            return 0;
        }
    }
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ici.applicationInfo.applicationName, "TFOC VR Probe");
    strcpy_s(ici.applicationInfo.engineName, "UnrealEngine3");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    XrInstance inst = XR_NULL_HANDLE;
    XrResult r = xrCreateInstance(&ici, &inst);
    if (r == XR_ERROR_RUNTIME_UNAVAILABLE && UseA32BitRuntime()) r = xrCreateInstance(&ici, &inst);
    if (XR_FAILED(r) || inst == XR_NULL_HANDLE) return 1;

    XrSystemGetInfo sgi = { XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    if (XR_FAILED(xrGetSystem(inst, &sgi, &sys)) || sys == XR_NULL_SYSTEM_ID) { xrDestroyInstance(inst); return 2; }

    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    char name[XR_MAX_SYSTEM_NAME_SIZE] = "";
    if (XR_SUCCEEDED(xrGetSystemProperties(inst, sys, &sp))) {
        sp.systemName[XR_MAX_SYSTEM_NAME_SIZE - 1] = 0;
        strcpy_s(name, sp.systemName);
    }
    for (char* c = name; *c; c++) if (*c == '\t' || *c == '\r' || *c == '\n') *c = ' ';
    if (!*name) strcpy_s(name, "headset");

    XrViewConfigurationView v[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, v)) || !n) {
        xrDestroyInstance(inst); return 3;
    }
    int recW = 0, recH = 0, maxW = 0, maxH = 0;
    for (uint32_t i = 0; i < n && i < 2; i++) {
        recW = std::max(recW, (int)v[i].recommendedImageRectWidth);
        recH = std::max(recH, (int)v[i].recommendedImageRectHeight);
        maxW = std::max(maxW, (int)v[i].maxImageRectWidth);
        maxH = std::max(maxH, (int)v[i].maxImageRectHeight);
    }
    xrDestroyInstance(inst);
    if (recW <= 0 || recH <= 0) return 4;
    printf("%d %d %d %d\t%s\n", recW, recH, maxW, maxH, name);
    fflush(stdout);
    return 0;
}
