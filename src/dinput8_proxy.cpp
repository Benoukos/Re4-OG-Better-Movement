#include <windows.h>
#include <unknwn.h>

#include <string>

namespace {

HMODULE g_self = nullptr;
HMODULE g_realDInput8 = nullptr;
INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
bool g_exportsOk = false;

using PFN_DirectInput8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using PFN_DllCanUnloadNow = HRESULT(WINAPI*)();
using PFN_DllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using PFN_DllRegisterServer = HRESULT(WINAPI*)();
using PFN_DllUnregisterServer = HRESULT(WINAPI*)();
using PFN_GetdfDIJoystick = void*(WINAPI*)(); // undocumented; returns LPCDIDATAFORMAT

PFN_DirectInput8Create pDirectInput8Create = nullptr;
PFN_DllCanUnloadNow pDllCanUnloadNow = nullptr;
PFN_DllGetClassObject pDllGetClassObject = nullptr;
PFN_DllRegisterServer pDllRegisterServer = nullptr;
PFN_DllUnregisterServer pDllUnregisterServer = nullptr;
PFN_GetdfDIJoystick pGetdfDIJoystick = nullptr;

std::wstring SiblingPath(const wchar_t* leaf) {
  wchar_t path[MAX_PATH]{};
  const DWORD length = GetModuleFileNameW(g_self, path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) return {};
  wchar_t* slash = wcsrchr(path, L'\\');
  if (!slash) return {};
  slash[1] = L'\0';
  std::wstring result(path);
  result += leaf;
  return result;
}

std::wstring ThisModulePath() {
  wchar_t path[MAX_PATH]{};
  const DWORD length = GetModuleFileNameW(g_self, path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) return {};
  return std::wstring(path, path + length);
}

void Log(const wchar_t* message) {
  const std::wstring path = SiblingPath(L"re4bettermovement-loader.log");
  if (path.empty()) return;
  HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;

  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t line[1024]{};
  swprintf_s(line, L"[%04u-%02u-%02u %02u:%02u:%02u] %s\r\n", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond, message);
  DWORD written = 0;
  const DWORD bytes = static_cast<DWORD>(wcslen(line) * sizeof(wchar_t));
  WriteFile(file, line, bytes, &written, nullptr);
  CloseHandle(file);
}

void LogHr(const wchar_t* prefix, DWORD value) {
  wchar_t buf[512]{};
  swprintf_s(buf, L"%s (0x%08lX)", prefix, static_cast<unsigned long>(value));
  Log(buf);
}

HMODULE LoadSystemDInput8() {
  wchar_t sysDir[MAX_PATH]{};
  const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return nullptr;
  std::wstring path(sysDir);
  path += L"\\dinput8.dll";
  return LoadLibraryW(path.c_str());
}

bool SamePath(const std::wstring& a, const std::wstring& b) {
  if (a.empty() || b.empty()) return false;
  return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

HMODULE LoadRealDInput8() {
  // Chain-loading names. This lets the loader coexist with other mods/proxies
  // (e.g. RE4 Co-op) by forwarding to their renamed original DLL.
  static const wchar_t* kCandidates[] = {
      L"RE4CoopDinput8.dll",   // RE4 Co-op (our installer naming)
      L"dinput8_original.dll", // common wrapper convention
      L"dinput8_o.dll",
      L"dinput8ori.dll",
      L"dinput8Hooked.dll",
      L"dinput8_chain.dll",
  };

  const std::wstring self = ThisModulePath();
  for (const wchar_t* name : kCandidates) {
    const std::wstring path = SiblingPath(name);
    if (path.empty() || SamePath(path, self)) continue;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) continue;
    HMODULE mod = LoadLibraryW(path.c_str());
    if (mod) {
      wchar_t msg[512]{};
      swprintf_s(msg, L"Forwarding dinput8 exports to %s", name);
      Log(msg);
      return mod;
    }
    LogHr(L"Found candidate but failed to load it", GetLastError());
  }

  HMODULE sys = LoadSystemDInput8();
  if (sys) {
    Log(L"Forwarding dinput8 exports to system dinput8.dll.");
    return sys;
  }
  LogHr(L"ERROR: Could not load system dinput8.dll", GetLastError());
  return nullptr;
}

bool ResolveExports(HMODULE real) {
  pDirectInput8Create = reinterpret_cast<PFN_DirectInput8Create>(GetProcAddress(real, "DirectInput8Create"));
  pDllCanUnloadNow = reinterpret_cast<PFN_DllCanUnloadNow>(GetProcAddress(real, "DllCanUnloadNow"));
  pDllGetClassObject = reinterpret_cast<PFN_DllGetClassObject>(GetProcAddress(real, "DllGetClassObject"));
  pDllRegisterServer = reinterpret_cast<PFN_DllRegisterServer>(GetProcAddress(real, "DllRegisterServer"));
  pDllUnregisterServer = reinterpret_cast<PFN_DllUnregisterServer>(GetProcAddress(real, "DllUnregisterServer"));
  pGetdfDIJoystick = reinterpret_cast<PFN_GetdfDIJoystick>(GetProcAddress(real, "GetdfDIJoystick"));

  const bool ok = pDirectInput8Create && pDllCanUnloadNow && pDllGetClassObject && pDllRegisterServer &&
                  pDllUnregisterServer && pGetdfDIJoystick;
  if (!ok) Log(L"ERROR: Missing one or more exports in real dinput8.dll.");
  return ok;
}

bool TryLoadOnePlugin(const std::wstring& path, const wchar_t* label) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
  HMODULE mod = LoadLibraryW(path.c_str());
  if (!mod) {
    wchar_t msg[640]{};
    swprintf_s(msg, L"ERROR: Found %s but LoadLibrary failed (err=0x%08lX)", label,
               static_cast<unsigned long>(GetLastError()));
    Log(msg);
    return false;
  }
  using InitializePlugin = void(__cdecl*)();
  auto init = reinterpret_cast<InitializePlugin>(GetProcAddress(mod, "InitializeASI"));
  if (init) {
    init();
    wchar_t msg[640]{};
    swprintf_s(msg, L"Loaded %s and called InitializeASI().", label);
    Log(msg);
  } else {
    // Some plugins self-initialize on DllMain; that's fine.
    wchar_t msg[640]{};
    swprintf_s(msg, L"Loaded %s (no InitializeASI export; relying on DllMain).", label);
    Log(msg);
  }
  return true;
}

void LoadPluginsFromDir(const std::wstring& dir) {
  static const wchar_t* kPatterns[] = {L"\\*.asi", L"\\*.dll"};
  for (const wchar_t* pat : kPatterns) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + pat).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      const std::wstring name = fd.cFileName;
      // Never load ourselves or common dinput8 chain names from a plugins folder.
      if (_wcsicmp(name.c_str(), L"dinput8.dll") == 0) continue;
      if (_wcsicmp(name.c_str(), L"RE4CoopDinput8.dll") == 0) continue;
      if (_wcsicmp(name.c_str(), L"dinput8_original.dll") == 0) continue;
      TryLoadOnePlugin(dir + L"\\" + name, name.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
}

void TryLoadPlugin() {
  bool loadedAny = false;

  // Primary plugin names for this project (game dir). Keep backward-compat.
  static const wchar_t* kNames[] = {
      L"re4bettermovement.dll",
      L"RE4OGAimWalk.asi",
      L"re4bettermovement.asi",
  };
  for (const wchar_t* name : kNames) {
    const std::wstring path = SiblingPath(name);
    if (path.empty()) continue;
    if (TryLoadOnePlugin(path, name)) {
      loadedAny = true;
      break; // avoid double-loading the same plugin under a different name
    }
  }

  // Generic plugin folder: lets this loader host other plugins too.
  const std::wstring pluginsDir = SiblingPath(L"plugins");
  const DWORD attrs = GetFileAttributesW(pluginsDir.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
    Log(L"Scanning plugins\\ for additional plugins...");
    LoadPluginsFromDir(pluginsDir);
    loadedAny = true;
  }

  if (!loadedAny) {
    Log(L"No movement plugin found (re4bettermovement.dll / RE4OGAimWalk.asi). Loader is active for dinput8 forwarding only.");
  }
}

BOOL CALLBACK InitOnceCallback(PINIT_ONCE, PVOID, PVOID*) {
  g_realDInput8 = LoadRealDInput8();
  if (g_realDInput8) g_exportsOk = ResolveExports(g_realDInput8);
  return TRUE;
}

void EnsureInitialized() {
  InitOnceExecuteOnce(&g_initOnce, InitOnceCallback, nullptr, nullptr);
}

DWORD WINAPI InitThread(void*) {
  EnsureInitialized();
  if (g_exportsOk) TryLoadPlugin();
  return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_self = instance;
    DisableThreadLibraryCalls(instance);
    // Start plugin loading in a thread (avoids loader-lock issues for plugin init).
    // Export wrappers call EnsureInitialized() too, so forwarding is safe even if
    // the game calls DirectInput before the thread runs.
    HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else OutputDebugStringW(L"RE4 Better Movement loader: failed to start init thread.\n");
  }
  return TRUE;
}

// ---- dinput8 exports ----

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut,
                                             LPUNKNOWN punkOuter) {
  EnsureInitialized();
  if (!pDirectInput8Create) return E_FAIL;
  return pDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

extern "C" HRESULT WINAPI DllCanUnloadNow() {
  EnsureInitialized();
  if (!pDllCanUnloadNow) return S_FALSE;
  return pDllCanUnloadNow();
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
  EnsureInitialized();
  if (!pDllGetClassObject) return CLASS_E_CLASSNOTAVAILABLE;
  return pDllGetClassObject(rclsid, riid, ppv);
}

extern "C" HRESULT WINAPI DllRegisterServer() {
  EnsureInitialized();
  if (!pDllRegisterServer) return E_FAIL;
  return pDllRegisterServer();
}

extern "C" HRESULT WINAPI DllUnregisterServer() {
  EnsureInitialized();
  if (!pDllUnregisterServer) return E_FAIL;
  return pDllUnregisterServer();
}

extern "C" void* WINAPI GetdfDIJoystick() {
  EnsureInitialized();
  if (!pGetdfDIJoystick) return nullptr;
  return pGetdfDIJoystick();
}
