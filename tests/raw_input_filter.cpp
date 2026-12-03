#include "raw_input_filter.h"
#include "message_input.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
int g_handled = 0;

LRESULT InputHandler(HWND, UINT msg, WPARAM, LPARAM) {
  if (msg == WM_KEYDOWN) {
    ++g_handled;
    return 0;
  }
  return 1;
}

LRESULT CALLBACK TestWndProc(HWND w, UINT m, WPARAM a, LPARAM b) {
  return DefWindowProcW(w, m, a, b);
}
} // namespace

static void TestSanitizeBlocks() {
  // 1. Relative mouse
  RAWINPUT rel{};
  rel.header.dwType = RIM_TYPEMOUSE;
  rel.header.dwSize = sizeof(RAWINPUT);
  rel.data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
  rel.data.mouse.lLastX = 42;
  rel.data.mouse.lLastY = -17;
  rel.data.mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
  rel.data.mouse.usButtonData = 120;
  rel.data.mouse.ulRawButtons = 0x1;
  fgvk::SanitizeRawInputBlock(&rel);
  assert(rel.data.mouse.lLastX == 0 && rel.data.mouse.lLastY == 0);
  assert(rel.data.mouse.usButtonFlags == 0 && rel.data.mouse.usButtonData == 0);
  assert(rel.data.mouse.ulRawButtons == 0);

  // 2. Absolute mouse flags cleared
  RAWINPUT absMouse{};
  absMouse.header.dwType = RIM_TYPEMOUSE;
  absMouse.header.dwSize = sizeof(RAWINPUT);
  absMouse.data.mouse.usFlags = MOUSE_MOVE_ABSOLUTE | MOUSE_VIRTUAL_DESKTOP;
  absMouse.data.mouse.lLastX = 32768;
  absMouse.data.mouse.lLastY = 32768;
  fgvk::SanitizeRawInputBlock(&absMouse);
  assert((absMouse.data.mouse.usFlags & (MOUSE_MOVE_ABSOLUTE | MOUSE_VIRTUAL_DESKTOP)) == 0);
  assert(absMouse.data.mouse.lLastX == 0 && absMouse.data.mouse.lLastY == 0);

  // 3. Keyboard make vs break
  RAWINPUT keyDown{};
  keyDown.header.dwType = RIM_TYPEKEYBOARD;
  keyDown.header.dwSize = sizeof(RAWINPUT);
  keyDown.data.keyboard.Flags = RI_KEY_MAKE;
  keyDown.data.keyboard.MakeCode = 0x1E;
  keyDown.data.keyboard.VKey = 'A';
  keyDown.data.keyboard.Message = WM_KEYDOWN;
  keyDown.data.keyboard.ExtraInformation = 0xCAFE;
  fgvk::SanitizeRawInputBlock(&keyDown);
  assert(keyDown.data.keyboard.MakeCode == 0);
  assert(keyDown.data.keyboard.VKey == 0);
  assert(keyDown.data.keyboard.Message == 0);
  assert(keyDown.data.keyboard.ExtraInformation == 0);

  RAWINPUT keyUp{};
  keyUp.header.dwType = RIM_TYPEKEYBOARD;
  keyUp.header.dwSize = sizeof(RAWINPUT);
  keyUp.data.keyboard.Flags = RI_KEY_BREAK;
  keyUp.data.keyboard.MakeCode = 0x1E;
  keyUp.data.keyboard.VKey = 'A';
  keyUp.data.keyboard.Message = WM_KEYUP;
  keyUp.data.keyboard.ExtraInformation = 0xBEEF;
  fgvk::SanitizeRawInputBlock(&keyUp);
  assert(keyUp.data.keyboard.MakeCode == 0x1E);
  assert(keyUp.data.keyboard.VKey == 'A');
  assert(keyUp.data.keyboard.Message == WM_KEYUP);
  assert(keyUp.data.keyboard.ExtraInformation == 0xBEEF);

  // 4. HID controller data preserved
  RAWINPUT hid{};
  hid.header.dwType = RIM_TYPEHID;
  hid.header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWHID) + 4;
  hid.data.hid.dwSizeHid = 4;
  hid.data.hid.dwCount = 1;
  hid.data.hid.bRawData[0] = 0xAB;
  fgvk::SanitizeRawInputBlock(&hid);
  assert(hid.data.hid.dwSizeHid == 4 && hid.data.hid.dwCount == 1);
  assert(hid.data.hid.bRawData[0] == 0xAB);
}

static void TestSanitizeBuffer() {
  alignas(8) std::array<uint8_t, 512> storage{};
  auto* first = reinterpret_cast<PRAWINPUT>(storage.data());
  first->header.dwType = RIM_TYPEMOUSE;
  first->header.dwSize = sizeof(RAWINPUT);
  first->data.mouse.lLastX = 100;
  first->data.mouse.lLastY = -50;
  first->data.mouse.usButtonFlags = RI_MOUSE_RIGHT_BUTTON_DOWN;

  PRAWINPUT second = reinterpret_cast<PRAWINPUT>(fgvk::NextRawInputOffset(first));
  second->header.dwType = RIM_TYPEKEYBOARD;
  second->header.dwSize = sizeof(RAWINPUT);
  second->data.keyboard.Flags = RI_KEY_MAKE;
  second->data.keyboard.VKey = 'W';
  second->data.keyboard.Message = WM_KEYDOWN;

  PRAWINPUT third = reinterpret_cast<PRAWINPUT>(fgvk::NextRawInputOffset(second));
  third->header.dwType = RIM_TYPEHID;
  third->header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWHID);
  third->data.hid.dwCount = 3;

  const UINT usedBytes = static_cast<UINT>(
      reinterpret_cast<const uint8_t*>(fgvk::NextRawInputOffset(third)) - storage.data());
  const uint32_t sanitized = fgvk::SanitizeRawInputBuffer(first, 3, usedBytes);
  assert(sanitized == 3);
  assert(first->data.mouse.lLastX == 0 && first->data.mouse.lLastY == 0);
  assert(first->data.mouse.usButtonFlags == 0);
  assert(second->data.keyboard.VKey == 0 && second->data.keyboard.Message == 0);
  assert(third->data.hid.dwCount == 3);

  // Corrupted/truncated dwSize must stop safely without overrunning bounds
  RAWINPUT bad{};
  bad.header.dwType = RIM_TYPEMOUSE;
  bad.header.dwSize = 4; // smaller than RAWINPUTHEADER
  bad.data.mouse.lLastX = 9;
  assert(fgvk::SanitizeRawInputBuffer(&bad, 1, sizeof(bad)) == 0);
  assert(bad.data.mouse.lLastX == 9);
}

static void TestHookPassThroughAndHandles() {
  WNDCLASSW wc{};
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpfnWndProc = TestWndProc;
  wc.lpszClassName = L"FGRawInputFilterFixture";
  assert(RegisterClassW(&wc));
  HWND w = CreateWindowW(wc.lpszClassName, L"Fixture", 0, 0, 0, 20, 20, nullptr, nullptr, wc.hInstance, nullptr);
  assert(w);

  fgvk::menu_input::hook = nullptr;
  fgvk::menu_input::target = nullptr;
  fgvk::menu_input::handler = nullptr;
  assert(fgvk::menu_input::Install(w, wc.hInstance, InputHandler));

  MSG msg{};
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {}

  // WM_INPUT must pass untouched (preserving message and lParam) while WM_KEYDOWN is swallowed
  assert(PostMessageW(w, WM_INPUT, RIM_INPUT, static_cast<LPARAM>(0x12345678)));
  assert(PeekMessageW(&msg, w, 0, 0, PM_REMOVE));
  assert(msg.message == WM_INPUT && msg.wParam == RIM_INPUT && msg.lParam == static_cast<LPARAM>(0x12345678));

  assert(PostMessageW(w, WM_KEYDOWN, VK_INSERT, 0));
  assert(PeekMessageW(&msg, w, 0, 0, PM_REMOVE));
  assert(msg.message == WM_NULL && g_handled == 1);

  const DWORD handlesBefore = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
  for (int i = 0; i < 1000; ++i) {
    assert(PostMessageW(w, WM_INPUT, (i & 1) ? RIM_INPUTSINK : RIM_INPUT, static_cast<LPARAM>(i + 1)));
    assert(PeekMessageW(&msg, w, 0, 0, PM_REMOVE));
    assert(msg.message == WM_INPUT && msg.lParam == static_cast<LPARAM>(i + 1));
    DispatchMessageW(&msg);
  }
  const DWORD handlesAfter = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
  assert(handlesAfter == handlesBefore);

  UnhookWindowsHookEx(fgvk::menu_input::hook);
  DestroyWindow(w);
}

int main() {
  TestSanitizeBlocks();
  TestSanitizeBuffer();
  TestHookPassThroughAndHandles();
  puts("Raw input filter: blocks, buffer bounds, WM_INPUT pass-through, and zero USER handle leak: PASS");
  return 0;
}
