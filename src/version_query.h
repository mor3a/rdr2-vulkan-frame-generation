#pragma once
#include <windows.h>
#include <vector>

namespace fgvk {

struct VersionApi {
  using SizeAFn = DWORD(WINAPI*)(LPCSTR, LPDWORD);
  using InfoAFn = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
  using QueryAFn = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
  using SizeWFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
  using InfoWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
  using QueryWFn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

  SizeAFn sizeA{};
  InfoAFn infoA{};
  QueryAFn queryA{};
  SizeWFn sizeW{};
  InfoWFn infoW{};
  QueryWFn queryW{};
};

inline const VersionApi& GetVersionApi() {
  static const VersionApi api = []() {
    VersionApi out{};
    HMODULE mod = LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return out;
    out.sizeA = reinterpret_cast<VersionApi::SizeAFn>(GetProcAddress(mod, "GetFileVersionInfoSizeA"));
    out.infoA = reinterpret_cast<VersionApi::InfoAFn>(GetProcAddress(mod, "GetFileVersionInfoA"));
    out.queryA = reinterpret_cast<VersionApi::QueryAFn>(GetProcAddress(mod, "VerQueryValueA"));
    out.sizeW = reinterpret_cast<VersionApi::SizeWFn>(GetProcAddress(mod, "GetFileVersionInfoSizeW"));
    out.infoW = reinterpret_cast<VersionApi::InfoWFn>(GetProcAddress(mod, "GetFileVersionInfoW"));
    out.queryW = reinterpret_cast<VersionApi::QueryWFn>(GetProcAddress(mod, "VerQueryValueW"));
    return out;
  }();
  return api;
}

inline bool QueryFileVersionA(const char* path, VS_FIXEDFILEINFO& out) {
  out = {};
  if (!path || !path[0]) return false;
  const auto& api = GetVersionApi();
  if (!api.sizeA || !api.infoA || !api.queryA) return false;
  DWORD ignored = 0;
  const DWORD size = api.sizeA(path, &ignored);
  if (!size || size >= 1024u * 1024u) return false;
  std::vector<unsigned char> buffer(size);
  if (!api.infoA(path, 0, size, buffer.data())) return false;
  VS_FIXEDFILEINFO* info = nullptr;
  UINT bytes = 0;
  if (!api.queryA(buffer.data(), "\\", reinterpret_cast<void**>(&info), &bytes) || !info || bytes < sizeof(*info)) {
    return false;
  }
  out = *info;
  return true;
}

inline bool QueryFileVersionW(const wchar_t* path, VS_FIXEDFILEINFO& out) {
  out = {};
  if (!path || !path[0]) return false;
  const auto& api = GetVersionApi();
  if (!api.sizeW || !api.infoW || !api.queryW) return false;
  DWORD ignored = 0;
  const DWORD size = api.sizeW(path, &ignored);
  if (!size || size >= 1024u * 1024u) return false;
  std::vector<unsigned char> buffer(size);
  if (!api.infoW(path, 0, size, buffer.data())) return false;
  VS_FIXEDFILEINFO* info = nullptr;
  UINT bytes = 0;
  if (!api.queryW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &bytes) || !info || bytes < sizeof(*info)) {
    return false;
  }
  out = *info;
  return true;
}

} // namespace fgvk
