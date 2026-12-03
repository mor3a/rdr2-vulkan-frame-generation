#pragma once
#include <windows.h>
#include <cstdint>

namespace fgvk {

// Matches Win32 RAWINPUT_ALIGN / NEXTRAWINPUTBLOCK without depending on QWORD
// under MinGW headers where QWORD may be undefined.
inline uintptr_t NextRawInputOffset(const RAWINPUT* cur) {
  const uintptr_t align = sizeof(uint64_t);
  const uintptr_t addr = reinterpret_cast<uintptr_t>(cur) + cur->header.dwSize;
  return (addr + align - 1) & ~(align - 1);
}

// Neutralizes foreground mouse and keyboard key-down raw input while keeping
// key-up (RI_KEY_BREAK) and HID/controller packets (RIM_TYPEHID) intact.
inline void SanitizeRawInputBlock(RAWINPUT* raw) {
  if (!raw) return;
  if (raw->header.dwType == RIM_TYPEMOUSE) {
    raw->data.mouse.usFlags &= ~(MOUSE_MOVE_ABSOLUTE | MOUSE_VIRTUAL_DESKTOP);
    raw->data.mouse.lLastX = 0;
    raw->data.mouse.lLastY = 0;
    raw->data.mouse.usButtonFlags = 0;
    raw->data.mouse.usButtonData = 0;
    raw->data.mouse.ulRawButtons = 0;
  } else if (raw->header.dwType == RIM_TYPEKEYBOARD) {
    if ((raw->data.keyboard.Flags & RI_KEY_BREAK) == 0) {
      raw->data.keyboard.MakeCode = 0;
      raw->data.keyboard.VKey = 0;
      raw->data.keyboard.Message = 0;
      raw->data.keyboard.ExtraInformation = 0;
    }
  }
}

// Safely walks packed RAWINPUT records returned by GetRawInputBuffer and
// sanitizes each validated record within [data, data + totalBytes].
inline uint32_t SanitizeRawInputBuffer(PRAWINPUT data, UINT count, UINT totalBytes) {
  if (!data || !count || count == static_cast<UINT>(-1) || totalBytes < sizeof(RAWINPUTHEADER)) {
    return 0;
  }
  const auto* base = reinterpret_cast<const uint8_t*>(data);
  const uint8_t* end = base + totalBytes;
  PRAWINPUT cur = data;
  uint32_t sanitized = 0;
  for (UINT i = 0; i < count; ++i) {
    const auto* curBytes = reinterpret_cast<const uint8_t*>(cur);
    if (curBytes < base || curBytes + sizeof(RAWINPUTHEADER) > end) break;
    const UINT size = cur->header.dwSize;
    if (size < sizeof(RAWINPUTHEADER) || curBytes + size > end) break;
    SanitizeRawInputBlock(cur);
    ++sanitized;
    const auto* nextBytes = reinterpret_cast<const uint8_t*>(NextRawInputOffset(cur));
    if (nextBytes <= curBytes || nextBytes >= end) break;
    cur = reinterpret_cast<PRAWINPUT>(const_cast<uint8_t*>(nextBytes));
  }
  return sanitized;
}

} // namespace fgvk
