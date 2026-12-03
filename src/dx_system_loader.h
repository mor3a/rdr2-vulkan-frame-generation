#pragma once
#include <windows.h>
#include <dxgi1_2.h>
#include <d3dcommon.h>

namespace fgvk {

inline HMODULE LoadSystemDxgi() {
  static HMODULE mod = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return mod;
}

inline HMODULE LoadSystemD3D12() {
  static HMODULE mod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return mod;
}

inline HRESULT SystemCreateDXGIFactory1(REFIID riid, void** ppFactory) {
  using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
  static auto fn = []() -> PFN_CreateDXGIFactory1 {
    HMODULE m = LoadSystemDxgi();
    return m ? reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(m, "CreateDXGIFactory1")) : nullptr;
  }();
  if (!fn) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
  return fn(riid, ppFactory);
}

inline HRESULT SystemD3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL minLevel, REFIID riid, void** ppDevice) {
  using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  static auto fn = []() -> PFN_D3D12CreateDevice {
    HMODULE m = LoadSystemD3D12();
    return m ? reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(m, "D3D12CreateDevice")) : nullptr;
  }();
  if (!fn) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
  return fn(pAdapter, minLevel, riid, ppDevice);
}

} // namespace fgvk
