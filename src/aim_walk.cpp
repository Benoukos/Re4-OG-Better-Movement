// RE4 OG Aim Walk + TPS movement/camera for RE4 UHD (Steam, 32-bit).
// Internal addresses and input action bits are specific to bio4.exe timestamp 0x5A6192E5.
#include <windows.h>
#include <commctrl.h>
#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace {
constexpr uintptr_t kImageBase = 0x00400000;
constexpr uint32_t kExpectedTimestamp = 0x5A6192E5;
constexpr uintptr_t kDispatchVa = 0x007632E0;    // cdecl: player routine dispatcher
constexpr uintptr_t kCamUpdateVa = 0x006F6EF0;   // thiscall(ecx=mgr=0xC702D0, ret): CameraManager::Update
constexpr uintptr_t kLookAtVa = 0x0059E660;      // cdecl(viewBlock): builds view matrix from eye/target/roll
constexpr uintptr_t kPlayerPtrVa = 0x00C57054;   // cPlayer* (Leon)
constexpr uintptr_t kKeyOnVa = 0x00C62F08;       // uint64 Key_btn_on (logical held actions)
constexpr uintptr_t kKeyTrgVa = 0x00C62F10;      // uint64 Key_btn_trg
constexpr uintptr_t kGlobalPtrVa = 0x00C06F3C;   // GLOBAL_WK*
constexpr uintptr_t kCamOverrideVa = 0x00C70520; // scripted camera view override ptr (consumed by 0x59F410)
constexpr uintptr_t kInputManagerPtrVa = 0x0122286C; // input manager* -> [0] = mouseObj (0x6A6D10 poll writes lX/lY floats)
constexpr uintptr_t kOptionsPtrVa = 0x00C06F40;  // options ptr; [*ptr] & 0x80000000 = invert Y
constexpr uint64_t kUp = 0x1, kDown = 0x2, kRight = 0x4, kLeft = 0x8;
constexpr uint64_t kAim = 0x10;
constexpr uint64_t kKnife = 0x1000000000000ull;
constexpr uint64_t kDirections = kUp | kDown | kRight | kLeft;
constexpr int kSettingsToggleMessage = WM_APP + 71;
constexpr int kAimSpeedId = 101, kSensitivityId = 102;
constexpr int kCameraCheckId = 201, kTpsMoveCheckId = 202, kAimWalkCheckId = 203;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kDefaultAimSpeed = 1800.0f;
constexpr float kTpsTurnRate = 540.0f;  // degrees per second
// Linear free camera: Sensitivity=2 -> 0.05 deg per raw DirectInput count (no accel, no curve, no clamp).
constexpr float kFreeDegPerCountAtSens1 = 0.025f;

using DispatchFn = void(__cdecl*)(uint8_t* player);
using CamUpdateFn = void(__fastcall*)(void* mgr);
using LookAtFn = void(__cdecl*)(uint8_t* viewBlock);
DispatchFn g_dispatchOriginal = nullptr;
CamUpdateFn g_camUpdateOriginal = nullptr;
LookAtFn g_lookAt = nullptr;
uintptr_t g_moduleBase = 0;
HMODULE g_self = nullptr;
std::atomic<HWND> g_settingsWindow{nullptr};
std::atomic<HWND> g_gameWindow{nullptr};
std::atomic<bool> g_menuOpen{false};
std::atomic<float> g_aimSpeed{kDefaultAimSpeed};
std::atomic<int> g_mouseSensitivity{5};
std::atomic<int> g_pitchLimitDegrees{45};
std::atomic<bool> g_cameraEnabled{true};
std::atomic<bool> g_tpsMovementEnabled{true};
std::atomic<bool> g_aimWalkEnabled{true};
std::atomic<float> g_viewYaw{0.0f};
std::atomic<bool> g_haveViewYaw{false};
float g_velocityForward = 0.0f, g_velocitySide = 0.0f;
int g_cursorShowAdjustments = 0;
float g_camYaw = 0.0f, g_camPitch = 0.0f, g_pivotHeightOffset = 1550.0f;
bool g_freeCamInit = false;
uint32_t g_lastCamFrame = 0;

uintptr_t AtVa(uintptr_t va) { return g_moduleBase + (va - kImageBase); }
float WrapAngle(float a) {
  while (a > kPi) a -= 2.0f * kPi;
  while (a < -kPi) a += 2.0f * kPi;
  return a;
}

void PluginPath(wchar_t* out, size_t count, const wchar_t* name) {
  if (!out || count == 0) return;
  out[0] = 0;
  if (!GetModuleFileNameW(g_self, out, static_cast<DWORD>(count))) return;
  wchar_t* slash = wcsrchr(out, L'\\');
  if (!slash) { out[0] = 0; return; }
  wcscpy_s(slash + 1, count - static_cast<size_t>(slash + 1 - out), name);
}

void LogLine(const char* message) {
  wchar_t path[MAX_PATH]{};
  PluginPath(path, MAX_PATH, L"RE4OGAimWalk.log");
  if (!path[0]) return;
  HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(file, message, static_cast<DWORD>(strlen(message)), &written, nullptr);
  WriteFile(file, "\r\n", 2, &written, nullptr);
  CloseHandle(file);
}

bool SupportedExe() {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(GetModuleHandleW(nullptr));
  if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(reinterpret_cast<const uint8_t*>(dos) + dos->e_lfanew);
  return nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.TimeDateStamp == kExpectedTimestamp;
}

float FrameSeconds() {
  auto** global = reinterpret_cast<uint8_t**>(AtVa(kGlobalPtrVa));
  if (!global || !*global) return 1.0f / 30.0f;
  const float frames = *reinterpret_cast<float*>(*global + 0x70);
  if (!std::isfinite(frames) || frames <= 0.0f || frames > 4.0f) return 1.0f / 30.0f;
  return frames / 30.0f;
}

uint64_t HeldActions() {
  return *reinterpret_cast<volatile uint64_t*>(AtVa(kKeyOnVa));
}
uint64_t TriggerActions() {
  return *reinterpret_cast<volatile uint64_t*>(AtVa(kKeyTrgVa));
}

void LoadSettings() {
  wchar_t path[MAX_PATH]{};
  PluginPath(path, MAX_PATH, L"RE4OGAimWalk.ini");
  if (!path[0]) return;
  int speed = GetPrivateProfileIntW(L"Movement", L"AimSpeed", static_cast<int>(kDefaultAimSpeed), path);
  // 600 was the old default and was reported as far too slow; migrate that default.
  if (speed == 600) speed = static_cast<int>(kDefaultAimSpeed);
  const int sensitivity = GetPrivateProfileIntW(L"Camera", L"Sensitivity", 2, path);
  const int pitchLimit = GetPrivateProfileIntW(L"Camera", L"PitchLimit", 45, path);
  g_aimSpeed.store(static_cast<float>(std::clamp(speed, 300, 3000)));
  g_mouseSensitivity.store(std::clamp(sensitivity, 1, 20));
  g_pitchLimitDegrees.store(std::clamp(pitchLimit, 5, 80));
  g_cameraEnabled.store(GetPrivateProfileIntW(L"Camera", L"Enabled", 1, path) != 0);
  g_tpsMovementEnabled.store(GetPrivateProfileIntW(L"Movement", L"TpsMovement", 1, path) != 0);
  g_aimWalkEnabled.store(GetPrivateProfileIntW(L"Movement", L"AimWalk", 1, path) != 0);
}

void SaveSettings() {
  wchar_t path[MAX_PATH]{}, value[32]{};
  PluginPath(path, MAX_PATH, L"RE4OGAimWalk.ini");
  if (!path[0]) return;
  swprintf_s(value, L"%d", static_cast<int>(g_aimSpeed.load()));
  WritePrivateProfileStringW(L"Movement", L"AimSpeed", value, path);
  swprintf_s(value, L"%d", g_mouseSensitivity.load());
  WritePrivateProfileStringW(L"Camera", L"Sensitivity", value, path);
  swprintf_s(value, L"%d", g_pitchLimitDegrees.load());
  WritePrivateProfileStringW(L"Camera", L"PitchLimit", value, path);
  WritePrivateProfileStringW(L"Camera", L"Enabled", g_cameraEnabled.load() ? L"1" : L"0", path);
  WritePrivateProfileStringW(L"Movement", L"TpsMovement", g_tpsMovementEnabled.load() ? L"1" : L"0", path);
  WritePrivateProfileStringW(L"Movement", L"AimWalk", g_aimWalkEnabled.load() ? L"1" : L"0", path);
}

BOOL CALLBACK FindGameWindowProc(HWND window, LPARAM) {
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  if (pid == GetCurrentProcessId() && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == nullptr) {
    g_gameWindow.store(window);
    return FALSE;
  }
  return TRUE;
}
HWND FindGameWindow() {
  HWND existing = g_gameWindow.load();
  if (existing && IsWindow(existing)) return existing;
  g_gameWindow.store(nullptr);
  EnumWindows(FindGameWindowProc, 0);
  return g_gameWindow.load();
}
bool GameIsForeground() {
  HWND foreground = GetForegroundWindow();
  DWORD pid = 0;
  if (foreground) GetWindowThreadProcessId(foreground, &pid);
  return pid == GetCurrentProcessId();
}

void EnsureSettingsCursorVisible() {
  CURSORINFO info{};
  info.cbSize = sizeof(info);
  if (GetCursorInfo(&info) && (info.flags & CURSOR_SHOWING)) return;
  for (int i = 0; i < 32; ++i) {
    ++g_cursorShowAdjustments;
    if (ShowCursor(TRUE) >= 0) break;
  }
  SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
}

void OpenSettingsWindow(HWND window) {
  g_menuOpen.store(true);
  ClipCursor(nullptr);
  EnsureSettingsCursorVisible();
  ShowWindow(window, SW_SHOWNORMAL);
  SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  SetForegroundWindow(window);
  SetFocus(window);
  SetTimer(window, 1, 100, nullptr);
}

void CloseSettingsWindow(HWND window) {
  g_menuOpen.store(false);
  KillTimer(window, 1);
  ClipCursor(nullptr);
  ShowWindow(window, SW_HIDE);
  for (int i = 0; i < g_cursorShowAdjustments; ++i) ShowCursor(FALSE);
  g_cursorShowAdjustments = 0;
  HWND game = FindGameWindow();
  if (game) SetForegroundWindow(game);
}

void SetTrackbarLabel(HWND window, int id, const wchar_t* format, int value) {
  wchar_t text[96]{};
  swprintf_s(text, format, value);
  SetWindowTextW(GetDlgItem(window, id + 1000), text);
}
void CreateSettingsControls(HWND window) {
  CreateWindowExW(0, L"STATIC", L"Aim / knife walk speed", WS_CHILD | WS_VISIBLE, 18, 14, 280, 20, window, nullptr, g_self, nullptr);
  HWND speed = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS | TBS_HORZ,
                               18, 36, 330, 36, window, reinterpret_cast<HMENU>(kAimSpeedId), g_self, nullptr);
  SendMessageW(speed, TBM_SETRANGE, TRUE, MAKELONG(300, 3000));
  SendMessageW(speed, TBM_SETTICFREQ, 300, 0);
  SendMessageW(speed, TBM_SETPOS, TRUE, static_cast<LPARAM>(g_aimSpeed.load()));
  CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 350, 43, 70, 20, window, reinterpret_cast<HMENU>(kAimSpeedId + 1000), g_self, nullptr);
  SetTrackbarLabel(window, kAimSpeedId, L"%d", static_cast<int>(g_aimSpeed.load()));

  CreateWindowExW(0, L"STATIC", L"Free camera sensitivity (AIM/KNIFE stays original)", WS_CHILD | WS_VISIBLE, 18, 78, 360, 20, window, nullptr, g_self, nullptr);
  HWND sensitivity = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS | TBS_HORZ,
                                     18, 100, 330, 36, window, reinterpret_cast<HMENU>(kSensitivityId), g_self, nullptr);
  SendMessageW(sensitivity, TBM_SETRANGE, TRUE, MAKELONG(1, 20));
  SendMessageW(sensitivity, TBM_SETTICFREQ, 1, 0);
  SendMessageW(sensitivity, TBM_SETPOS, TRUE, g_mouseSensitivity.load());
  CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 350, 107, 70, 20, window, reinterpret_cast<HMENU>(kSensitivityId + 1000), g_self, nullptr);
  SetTrackbarLabel(window, kSensitivityId, L"%d", g_mouseSensitivity.load());

  HWND camera = CreateWindowExW(0, L"BUTTON", L"Linear free mouse camera (original pivot)", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                18, 152, 360, 24, window, reinterpret_cast<HMENU>(kCameraCheckId), g_self, nullptr);
  HWND tps = CreateWindowExW(0, L"BUTTON", L"Camera-relative TPS movement", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                             18, 180, 340, 24, window, reinterpret_cast<HMENU>(kTpsMoveCheckId), g_self, nullptr);
  HWND aim = CreateWindowExW(0, L"BUTTON", L"Walk while aiming / holding knife", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                             18, 208, 340, 24, window, reinterpret_cast<HMENU>(kAimWalkCheckId), g_self, nullptr);
  SendMessageW(camera, BM_SETCHECK, g_cameraEnabled.load() ? BST_CHECKED : BST_UNCHECKED, 0);
  SendMessageW(tps, BM_SETCHECK, g_tpsMovementEnabled.load() ? BST_CHECKED : BST_UNCHECKED, 0);
  SendMessageW(aim, BM_SETCHECK, g_aimWalkEnabled.load() ? BST_CHECKED : BST_UNCHECKED, 0);
  CreateWindowExW(0, L"STATIC", L"F1 or Esc: close  |  AIM/KNIFE use original game camera", WS_CHILD | WS_VISIBLE, 18, 244, 420, 20, window, nullptr, g_self, nullptr);
}

LRESULT CALLBACK SettingsWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
  switch (message) {
    case WM_CREATE:
      CreateSettingsControls(window);
      return 0;
    case kSettingsToggleMessage:
      if (IsWindowVisible(window)) CloseSettingsWindow(window);
      else OpenSettingsWindow(window);
      return 0;
    case WM_TIMER:
      if (g_menuOpen.load()) { ClipCursor(nullptr); EnsureSettingsCursorVisible(); }
      return 0;
    case WM_SETCURSOR:
      if (g_menuOpen.load()) { SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))); return TRUE; }
      break;
    case WM_KEYDOWN:
      if (wParam == VK_ESCAPE && g_menuOpen.load()) { CloseSettingsWindow(window); return 0; }
      break;
    case WM_HSCROLL: {
      HWND slider = reinterpret_cast<HWND>(lParam);
      const int id = GetDlgCtrlID(slider);
      if (id == kAimSpeedId) g_aimSpeed.store(static_cast<float>(SendMessageW(slider, TBM_GETPOS, 0, 0)));
      if (id == kSensitivityId) g_mouseSensitivity.store(static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0)));
      if (id == kAimSpeedId) SetTrackbarLabel(window, id, L"%d", static_cast<int>(g_aimSpeed.load()));
      if (id == kSensitivityId) SetTrackbarLabel(window, id, L"%d", g_mouseSensitivity.load());
      SaveSettings();
      return 0;
    }
    case WM_COMMAND: {
      const int id = LOWORD(wParam);
      if (id == kCameraCheckId) g_cameraEnabled.store(IsDlgButtonChecked(window, id) == BST_CHECKED);
      else if (id == kTpsMoveCheckId) g_tpsMovementEnabled.store(IsDlgButtonChecked(window, id) == BST_CHECKED);
      else if (id == kAimWalkCheckId) g_aimWalkEnabled.store(IsDlgButtonChecked(window, id) == BST_CHECKED);
      else break;
      SaveSettings();
      return 0;
    }
    case WM_CLOSE:
      CloseSettingsWindow(window);
      return 0;
    default:
      return DefWindowProcW(window, message, wParam, lParam);
  }
  return DefWindowProcW(window, message, wParam, lParam);
}

DWORD WINAPI SettingsThread(void*) {
  INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
  InitCommonControlsEx(&controls);
  WNDCLASSEXW cls{};
  cls.cbSize = sizeof(cls);
  cls.lpfnWndProc = SettingsWndProc;
  cls.hInstance = g_self;
  cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
  cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
  cls.lpszClassName = L"RE4OGAimWalkSettings";
  RegisterClassExW(&cls);
  HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, cls.lpszClassName, L"RE4 OG Movement & Camera",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, CW_USEDEFAULT, CW_USEDEFAULT, 480, 360,
                                nullptr, nullptr, g_self, nullptr);
  if (!window) { LogLine("Could not create settings window."); return 0; }
  g_settingsWindow.store(window);
  ShowWindow(window, SW_HIDE);
  g_gameWindow.store(FindGameWindow());
  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
  return 0;
}

void ToggleSettingsOnF1(bool isLeon) {
  static bool previous = false;
  if (!isLeon) return;
  const bool down = (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
  if (down && !previous) {
    HWND window = g_settingsWindow.load();
    if (window) PostMessageW(window, kSettingsToggleMessage, 0, 0);
  }
  previous = down;
}

void ApplyAimWalk(uint8_t* player, float dt) {
  // The knife binding is a game action, not a physical key: use its logical
  // input bit so remapped controls work. Keep movement active in the weapon
  // routine after AIM. The knife has a distinct aimed state (r1 == 11),
  // confirmed from the in-game trace; it does not use the AIM held bit.
  const bool aimRoutine = player && player[0xFD] == 6;
  const bool knifeAimed = player && player[0xFD] == 11;
  if (!player || player[0xFC] != 0 || !g_aimWalkEnabled.load() || (!aimRoutine && !knifeAimed)) {
    g_velocityForward = g_velocitySide = 0.0f;
    return;
  }
  // Read movement independently of the game's direction bits: mouse aiming can
  // repurpose those bits for its own aim input and make walking stutter.
  const bool w = (GetAsyncKeyState('W') & 0x8000) != 0;
  const bool a = (GetAsyncKeyState('A') & 0x8000) != 0;
  const bool sKey = (GetAsyncKeyState('S') & 0x8000) != 0;
  const bool d = (GetAsyncKeyState('D') & 0x8000) != 0;
  float forward = (w ? 1.0f : 0.0f) - (sKey ? 1.0f : 0.0f);
  float side = (d ? 1.0f : 0.0f) - (a ? 1.0f : 0.0f);
  const float inputLength = std::sqrt(forward * forward + side * side);
  if (inputLength > 1.0f) { forward /= inputLength; side /= inputLength; }
  const float maxSpeed = g_aimSpeed.load();
  // Aim/knife movement should respond directly to the keys, without the
  // acceleration and braking ramp used by the earlier experimental pass.
  g_velocityForward = forward * maxSpeed;
  g_velocitySide = side * maxSpeed;
  const float velocityLength = std::sqrt(g_velocityForward * g_velocityForward + g_velocitySide * g_velocitySide);
  if (velocityLength > maxSpeed) { g_velocityForward *= maxSpeed / velocityLength; g_velocitySide *= maxSpeed / velocityLength; }

  const float facing = *reinterpret_cast<float*>(player + 0xA4);
  float* position = reinterpret_cast<float*>(player + 0x94);
  if (!std::isfinite(facing) || !std::isfinite(position[0]) || !std::isfinite(position[2])) { g_velocityForward = g_velocitySide = 0.0f; return; }
  const float s = std::sin(facing), c = std::cos(facing);
  position[0] += s * g_velocityForward * dt - c * g_velocitySide * dt;
  position[2] += c * g_velocityForward * dt + s * g_velocitySide * dt;
}

void ApplyTpsInput(uint8_t* player, uint64_t held, bool isLeon, float dt) {
  if (!isLeon || !g_tpsMovementEnabled.load() || player[0xFC] != 0 || player[0xFD] > 5 || (held & (kAim | kKnife)) != 0) {
    g_dispatchOriginal(player);
    return;
  }
  float forward = ((held & kUp) ? 1.0f : 0.0f) - ((held & kDown) ? 1.0f : 0.0f);
  float side = ((held & kRight) ? 1.0f : 0.0f) - ((held & kLeft) ? 1.0f : 0.0f);
  const float mag = std::sqrt(forward * forward + side * side);
  if (mag < 0.5f) { g_dispatchOriginal(player); return; }
  if (mag > 1.0f) { forward /= mag; side /= mag; }
  float cameraYaw = g_viewYaw.load();
  if (!g_haveViewYaw.load() || !std::isfinite(cameraYaw)) cameraYaw = *reinterpret_cast<float*>(player + 0xA4);
  const float desiredYaw = WrapAngle(cameraYaw - std::atan2(side, forward));
  float& facing = *reinterpret_cast<float*>(player + 0xA4);
  const float difference = WrapAngle(desiredYaw - facing);
  const float maxTurn = kTpsTurnRate * (kPi / 180.0f) * dt;
  facing = std::fabs(difference) <= maxTurn ? desiredYaw : WrapAngle(facing + std::copysign(maxTurn, difference));

  auto& keyOn = *reinterpret_cast<volatile uint64_t*>(AtVa(kKeyOnVa));
  auto& keyTrg = *reinterpret_cast<volatile uint64_t*>(AtVa(kKeyTrgVa));
  const uint64_t realOn = keyOn, realTrg = keyTrg;
  keyOn = (realOn & ~kDirections) | kUp;
  keyTrg = realTrg & ~kDirections;
  g_dispatchOriginal(player);  // native walk/run animation and root motion carry Leon forward
  keyOn = realOn;
  keyTrg = realTrg;
}

void __cdecl DispatchHook(uint8_t* player) {
  auto mainPlayerPtr = reinterpret_cast<uint8_t* volatile*>(AtVa(kPlayerPtrVa));
  const bool isLeon = player && mainPlayerPtr && player == *mainPlayerPtr;
  const uint64_t held = isLeon ? HeldActions() : 0;
  const uint64_t triggered = isLeon ? TriggerActions() : 0;
  if (isLeon) {
    static uint8_t previousR1 = 0xFF, previousR2 = 0xFF;
    const uint8_t r1 = player[0xFD], r2 = player[0xFC];
    if (r1 != previousR1 || r2 != previousR2) {
      char line[160]{};
      std::snprintf(line, sizeof(line), "Player state: r1=%u r2=%u held=%016llX trg=%016llX",
                    static_cast<unsigned>(r1), static_cast<unsigned>(r2),
                    static_cast<unsigned long long>(held),
                    static_cast<unsigned long long>(triggered));
      LogLine(line);
    }
    previousR1 = r1;
    previousR2 = r2;
  }
  ToggleSettingsOnF1(isLeon);
  if (isLeon && g_menuOpen.load()) {
    g_velocityForward = g_velocitySide = 0.0f;
    return;  // keep game movement/actions from consuming input while the settings UI owns it
  }
  // RE4's r1 state 5 is the dedicated 180-degree quick-turn routine. Cancel
  // that state itself so Q, Shift+S, or any remapped binding is handled equally.
  if (isLeon && player[0xFC] == 0 && player[0xFD] == 5) {
    player[0xFD] = 0;
    player[0xFE] = 0;
  }
  const float dt = FrameSeconds();
  static int s_aimAlignFrames = 0;
  static float s_aimAlignTarget = 0.0f;
  if (isLeon && g_cameraEnabled.load() && g_lastCamFrame != 0 && std::isfinite(g_camYaw)) {
    static uint8_t prevR1Aim = 0xFF;
    const uint8_t r1 = player[0xFD];
    const bool aimNow = (r1 == 6 || r1 == 11);
    const bool aimPrev = (prevR1Aim == 6 || prevR1Aim == 11);
    if (aimNow && !aimPrev) {
      s_aimAlignTarget = WrapAngle(g_camYaw);
      s_aimAlignFrames = 6; // short blend toward camera yaw on aim entry
    }
    if (!aimNow) s_aimAlignFrames = 0;
    prevR1Aim = r1;
  } else {
    s_aimAlignFrames = 0;
  }
  ApplyTpsInput(player, held, isLeon, dt);
  if (isLeon && s_aimAlignFrames > 0 && g_cameraEnabled.load()) {
    float* yaw = reinterpret_cast<float*>(player + 0xA4);
    const float cur = *yaw;
    if (std::isfinite(cur) && std::isfinite(s_aimAlignTarget)) {
      float d = s_aimAlignTarget - cur;
      while (d > kPi) d -= 2.0f * kPi;
      while (d < -kPi) d += 2.0f * kPi;
      const float step = std::clamp(d, -0.35f, 0.35f); // limit per-frame to avoid overturn
      *yaw = WrapAngle(cur + step);
      if (std::fabs(d) < 0.02f) s_aimAlignFrames = 0;
    }
    --s_aimAlignFrames;
  }

  if (isLeon) ApplyAimWalk(player, dt);
  if (isLeon && player[0xFC] == 0 && player[0xFD] == 5) {
    player[0xFD] = 0;
    player[0xFE] = 0;
  }
}

// Non-AIM free camera runs AFTER CameraManager::Update (0x6F6EF0) returns.
// Native mode/blend/smoother state is never touched, so AIM/KNIFE/cutscenes are
// 100% bit-exact vanilla whenever IsFreeCameraActive is false.
// Returns 0 when free camera should apply, otherwise a reason code for logging.
int FreeCamBlockReason(const uint8_t* player, const uint8_t* mgr, const uint8_t* globalWk) {
  if (!g_cameraEnabled.load()) return 1;
  if (g_menuOpen.load()) return 2;
  if (!GameIsForeground()) return 3;
  auto playerSlot = reinterpret_cast<uint8_t* volatile*>(AtVa(kPlayerPtrVa));
  if (!player || !playerSlot || player != *playerSlot) return 4;
  if (player[0xFC] != 0) return 5;                       // r2 must be normal (0)
  if (player[0xFD] > 5) return 6;                        // r1: 6=AIM, 11=knife aimed, etc.
  if ((HeldActions() & (kAim | kKnife)) != 0) return 7;  // AIM/knife binding held
  const unsigned camMode = mgr[0x34];                    // CameraManager+0x34 mode
  if (camMode == 1 || camMode == 2 || camMode >= 11) return 8; // fixed/scripted camera modes
  if ((globalWk && (*reinterpret_cast<const volatile uint32_t*>(globalWk + 0x501C) & 0x40000)) ||
      ((*reinterpret_cast<const volatile uint8_t*>(mgr + 0x28) & 1) == 0) ||
      (globalWk && (*reinterpret_cast<const volatile uint32_t*>(globalWk + 0x170) & 0x40000000))) return 9;
  auto overridePtr = reinterpret_cast<volatile uint32_t*>(AtVa(kCamOverrideVa));
  if (*overridePtr != 0 && (mgr[0x30] & 0x40) == 0) return 10;
  return 0;
}

bool ReadRawMouseDelta(float& dx, float& dy) {
  // Input manager singleton [0x122286C]; [manager+0] is the mouse wrapper (0x80 bytes)
  // whose +0x00/+0x04 floats are raw signed DirectInput DIMOUSESTATE lX/lY written
  // by the game poll 0x6A6D10, before sensitivity curve, deadzone, or +-127 clamp.
  auto managerSlot = reinterpret_cast<uint8_t* volatile*>(AtVa(kInputManagerPtrVa));
  if (!managerSlot) return false;
  uint8_t* manager = *managerSlot;
  if (!manager) return false;
  uint8_t* mouseObj = *reinterpret_cast<uint8_t**>(manager);
  if (!mouseObj) return false;
  const float rx = *reinterpret_cast<volatile float*>(mouseObj + 0x00);
  const float ry = *reinterpret_cast<volatile float*>(mouseObj + 0x04);
  if (!std::isfinite(rx) || !std::isfinite(ry) || std::fabs(rx) > 100000.0f || std::fabs(ry) > 100000.0f) return false;
  dx = rx;
  dy = ry;
  return true;
}

bool InvertYEnabled() {
  auto optSlot = reinterpret_cast<uint8_t* volatile*>(AtVa(kOptionsPtrVa));
  if (!optSlot) return false;
  uint8_t* opt = *optSlot;
  if (!opt) return false;
  return (*reinterpret_cast<volatile uint32_t*>(opt) & 0x80000000u) != 0;
}

void __fastcall CamUpdateHook(void* mgrPtr) {
  // Always run native camera manager first (updates smoother, blend, view block, publish).
  g_camUpdateOriginal(mgrPtr);
  if (!mgrPtr || !g_lookAt) return;
  auto globalSlot = reinterpret_cast<uint8_t* volatile*>(AtVa(kGlobalPtrVa));
  uint8_t* globalWk = globalSlot ? *globalSlot : nullptr;
  auto playerSlot = reinterpret_cast<uint8_t* volatile*>(AtVa(kPlayerPtrVa));
  uint8_t* player = playerSlot ? *playerSlot : nullptr;
  uint8_t* mgr = static_cast<uint8_t*>(mgrPtr);

  static int lastReason = -1;
  static int stateLogCount = 0;
  const int reason = globalWk ? FreeCamBlockReason(player, mgr, globalWk) : 9;
  if (reason != 0) {
    g_freeCamInit = false;
    // Keep native camera yaw available (for aim alignment) even when free cam is inactive.
    float* neye = reinterpret_cast<float*>(mgr + 0x60 + 0xA4);
    float* ntgt = reinterpret_cast<float*>(mgr + 0x60 + 0xB0);
    const float ndx = ntgt[0] - neye[0], ndy = ntgt[1] - neye[1], ndz = ntgt[2] - neye[2];
    const float nd = std::sqrt(ndx * ndx + ndy * ndy + ndz * ndz);
    if (std::isfinite(nd) && nd > 1.0f) {
      g_viewYaw.store(WrapAngle(std::atan2(ndx, ndz)));
      g_haveViewYaw.store(true);
    } else {
      g_haveViewYaw.store(false);
    }
    if (reason != lastReason && stateLogCount < 200) {
      char line[220]{};
      std::snprintf(line, sizeof(line),
                    "FreeCam inactive (reason=%d): r1=%u r2=%u camMode=%u prevMode=%u sub=%u override=%p",
                    reason,
                    player ? static_cast<unsigned>(player[0xFD]) : 255u,
                    player ? static_cast<unsigned>(player[0xFC]) : 255u,
                    static_cast<unsigned>(mgr[0x34]), static_cast<unsigned>(mgr[0x37]),
                    static_cast<unsigned>(mgr[0x35]),
                    reinterpret_cast<void*>(*reinterpret_cast<volatile uint32_t*>(AtVa(kCamOverrideVa))));
      LogLine(line);
      ++stateLogCount;
    }
    lastReason = reason;
    return;
  }

  lastReason = 0;
  uint8_t* viewBlock = mgr + 0x60;  // mgr+0x60 = view block (0xF8 bytes); eye +0xA4, target +0xB0, roll +0xBC, FOV +0xC0
  float* eye0 = reinterpret_cast<float*>(viewBlock + 0xA4);
  float* tgt0 = reinterpret_cast<float*>(viewBlock + 0xB0);
  float* pos94 = reinterpret_cast<float*>(player + 0x94);  // true Leon world position vector

  for (int i = 0; i < 3; ++i) {
    if (!std::isfinite(eye0[i]) || !std::isfinite(tgt0[i]) || !std::isfinite(pos94[i])) {
      g_freeCamInit = false;
      return;
    }
  }
  const float dxT = tgt0[0] - eye0[0], dyT = tgt0[1] - eye0[1], dzT = tgt0[2] - eye0[2];
  const float dist = std::sqrt(dxT * dxT + dyT * dyT + dzT * dzT);
  // RE4 world units are ~1000 per meter; native TPS boom is ~1200-2500 units.
  if (!std::isfinite(dist) || dist <= 0.001f) {
    g_freeCamInit = false;
    return;
  }
  static float s_boomDist = 2400.0f;
  if (!g_freeCamInit) {
    s_boomDist = std::clamp(dist, 1200.0f, 3200.0f);
  }
  // Keep boom stable. Do NOT follow native per-frame dist: native computes collision for its
  // own (different) yaw, so during fast turns it can produce sudden short distances and pull
  // the camera into the player.

  // Native mode-10 local target offset (preset-blended + smoothed by 0x59E130 into 0xC50AE8,
  // then transformed by native matrix M via 0x972540 -> this+0xB0). Only refreshed when
  // camMode == 10 so stale values from other camera modes are never used.
  static float s_localTgt[3] = {0.0f, 1340.0f, 1480.0f};
  if (mgr[0x34] == 10) {
    const volatile float* lt = reinterpret_cast<const volatile float*>(AtVa(0xC50AE8));
    const float lx = lt[0], ly = lt[1], lz = lt[2];
    if (std::isfinite(lx) && std::isfinite(ly) && std::isfinite(lz) &&
        std::fabs(lx) < 1500.0f && ly > 500.0f && ly < 4500.0f && lz > -500.0f && lz < 3500.0f) {
      s_localTgt[0] = lx; s_localTgt[1] = ly; s_localTgt[2] = lz;
    }
  }

  const float origYaw = std::atan2(dxT, dzT);
  const float origPitch = std::asin(std::clamp(dyT / dist, -1.0f, 1.0f));
  const bool wasInit = g_freeCamInit;
  if (!wasInit) {
    g_camYaw = WrapAngle(origYaw);
    g_camPitch = origPitch;  // exact current camera pitch: zero snap when entering/exiting AIM
    g_freeCamInit = true;
    if (stateLogCount < 220) {
      char line[320]{};
      std::snprintf(line, sizeof(line),
                    "FreeCam init: camMode=%u eye=(%.1f,%.1f,%.1f) tgt=(%.1f,%.1f,%.1f) pos94=(%.1f,%.1f,%.1f) localTgt=(%.1f,%.1f,%.1f) dist=%.1f yaw=%.2f pitch=%.2f",
                    static_cast<unsigned>(mgr[0x34]),
                    static_cast<double>(eye0[0]), static_cast<double>(eye0[1]), static_cast<double>(eye0[2]),
                    static_cast<double>(tgt0[0]), static_cast<double>(tgt0[1]), static_cast<double>(tgt0[2]),
                    static_cast<double>(pos94[0]), static_cast<double>(pos94[1]), static_cast<double>(pos94[2]),
                    static_cast<double>(s_localTgt[0]), static_cast<double>(s_localTgt[1]), static_cast<double>(s_localTgt[2]),
                    static_cast<double>(dist),
                    static_cast<double>(g_camYaw * 180.0f / kPi), static_cast<double>(g_camPitch * 180.0f / kPi));
      LogLine(line);
      ++stateLogCount;
    }
  }

  // Apply raw mouse delta at most once per game frame (counter at GLOBAL_WK+0x530C
  // increments right after input poll, before camera tasks run).
  const uint32_t frameNo = *reinterpret_cast<volatile uint32_t*>(globalWk + 0x530C);
  if (frameNo != g_lastCamFrame) {
    g_lastCamFrame = frameNo;
    if (wasInit) {
      float mdx = 0.0f, mdy = 0.0f;
      if (ReadRawMouseDelta(mdx, mdy) && (mdx != 0.0f || mdy != 0.0f)) {
        const float scaleRad = static_cast<float>(g_mouseSensitivity.load()) * kFreeDegPerCountAtSens1 * (kPi / 180.0f);
        // mouse right (dx>0) turns view right -> yaw decreases (matches player+0xA4 convention)
        g_camYaw = WrapAngle(g_camYaw - mdx * scaleRad);
        float newPitch = g_camPitch - (InvertYEnabled() ? -1.0f : 1.0f) * mdy * scaleRad;
        const float lim = static_cast<float>(g_pitchLimitDegrees.load()) * (kPi / 180.0f);
        newPitch = std::clamp(newPitch, -lim, lim);
        g_camPitch = newPitch;

        static int mouseLogCount = 0;
        static uint32_t lastMouseLogFrame = 0;
        if (mouseLogCount < 18 || (mouseLogCount < 60 && frameNo - lastMouseLogFrame >= 600)) {
          char line[200]{};
          std::snprintf(line, sizeof(line), "FreeCam mouse: raw dx=%.0f dy=%.0f -> yaw=%.2f pitch=%.2f (dist=%.1f)",
                        static_cast<double>(mdx), static_cast<double>(mdy),
                        static_cast<double>(g_camYaw * 180.0f / kPi),
                        static_cast<double>(g_camPitch * 180.0f / kPi), static_cast<double>(dist));
          LogLine(line);
          ++mouseLogCount;
          lastMouseLogFrame = frameNo;
        }
      }
    }
  }

  // Pivot follows Leon's true position (pos94) but orientation is OUR yaw/pitch only (mouse).
  // Never use Leon body yaw/matrix rotation and never use native camera yaw after init.
  // Offsets are in the camera-yaw horizontal frame (R = right, up = world up, fw_h = horizontal forward)
  // derived from native mode-10 settled samples: lateral ~+370 (right shoulder), up ~+1340, forward ~+1450.
  // Up/forward offsets vary with pitch (native behavior): looking up raises pivot, looking down lowers it.
  const float cy = std::cos(g_camYaw);
  const float sy = std::sin(g_camYaw);
  const float cosPitch = std::cos(g_camPitch);
  const float fx = sy * cosPitch;
  const float fy = std::sin(g_camPitch);
  const float fz = cy * cosPitch;

  const float pitchDeg = g_camPitch * (180.0f / kPi);
  const float pitchRefDeg = -10.0f;
  const float kPivotSide = 370.0f;    // +right shoulder (native mode-10)
  const float kPivotUp = 1340.0f + (pitchDeg - pitchRefDeg) * 21.5f;
  const float kPivotFwd = 1450.0f + (pitchDeg - pitchRefDeg) * 8.7f;
  const float newTx = pos94[0] + (-cy) * kPivotSide + (sy) * kPivotFwd;
  const float newTy = pos94[1] + kPivotUp;
  const float newTz = pos94[2] + (sy) * kPivotSide + (cy) * kPivotFwd;

  // Use stabilized boom distance (native-dist target, damped) to avoid snap-in on fast turns.
  const float boom = s_boomDist;
  const float newEx = newTx - fx * boom;
  const float newEy = newTy - fy * boom;
  const float newEz = newTz - fz * boom;

  float* eyeOut = reinterpret_cast<float*>(viewBlock + 0xA4);
  float* tgtOut = reinterpret_cast<float*>(viewBlock + 0xB0);
  eyeOut[0] = newEx; eyeOut[1] = newEy; eyeOut[2] = newEz;
  tgtOut[0] = newTx; tgtOut[1] = newTy; tgtOut[2] = newTz;
  // Rebuild view matrix + basis from eye/target/native roll; leaves FOV (+0xC0) untouched.
  g_lookAt(viewBlock);
  // Publish to canonical gameplay/render view block (GLOBAL_WK+0x74) as well.
  std::memcpy(globalWk + 0x74, viewBlock, 0xF8);

  g_viewYaw.store(WrapAngle(g_camYaw));
  g_haveViewYaw.store(true);
}

void Install() {
  g_moduleBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  if (!SupportedExe()) { LogLine("Refused to load: bio4.exe timestamp does not match supported Steam UHD build."); return; }
  LoadSettings();
  g_lookAt = reinterpret_cast<LookAtFn>(AtVa(kLookAtVa));
  if (MH_Initialize() != MH_OK) { LogLine("MinHook initialization failed."); return; }
  void* dispatch = reinterpret_cast<void*>(AtVa(kDispatchVa));
  if (MH_CreateHook(dispatch, reinterpret_cast<void*>(&DispatchHook), reinterpret_cast<void**>(&g_dispatchOriginal)) != MH_OK ||
      MH_EnableHook(dispatch) != MH_OK) {
    LogLine("Could not install player movement hook."); MH_Uninitialize(); return;
  }
  void* camUpdate = reinterpret_cast<void*>(AtVa(kCamUpdateVa));
  const bool camOk = MH_CreateHook(camUpdate, reinterpret_cast<void*>(&CamUpdateHook),
                                   reinterpret_cast<void**>(&g_camUpdateOriginal)) == MH_OK &&
                     MH_EnableHook(camUpdate) == MH_OK;
  if (!camOk) LogLine("ERROR: Could not install CameraManager::Update hook (0x6F6EF0).");
  else {
    char line[200]{};
    std::snprintf(line, sizeof(line),
                  "CameraManager::Update hook installed (mouse-only linear non-AIM cam; vanilla AIM/KNIFE). Sens=%d PitchLimit=%d",
                  g_mouseSensitivity.load(), g_pitchLimitDegrees.load());
    LogLine(line);
  }
  CreateThread(nullptr, 0, SettingsThread, nullptr, 0, nullptr);
  LogLine("Hooks installed. F1 opens settings; AIM/KNIFE use the game's logical bindings.");
}
} // namespace

extern "C" __declspec(dllexport) void InitializeASI() { Install(); }

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) { g_self = instance; DisableThreadLibraryCalls(instance); }
  return TRUE;
}






