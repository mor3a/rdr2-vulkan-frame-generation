// Diagnostic only (INI NgxTrace=1): logs how the game locates, verifies and loads the NGX core,
// so a stand-in core for GPUs without NVIDIA's driver can follow the same path. Remove before release.
#include "ngx_trace.h"
#include "log.h"
#include <windows.h>
#include <wintrust.h>
#include <detours.h>
#include <atomic>
#include <cwchar>

namespace fgvk {
namespace {
std::atomic<int> lines{0};
uintptr_t exeBase=0,exeEnd=0;
bool FromGame(void* caller){return uintptr_t(caller)>=exeBase && uintptr_t(caller)<exeEnd;}
bool Wanted(const wchar_t* s,void* caller=nullptr){
  if(!s)return false;
  wchar_t low[520]{};size_t i=0;for(;s[i] && i<519;++i)low[i]=towlower(s[i]);
  if(wcsstr(low,L"ngx"))return true;
  return caller && FromGame(caller) && (wcsstr(low,L"nvlddmkm") || wcsstr(low,L"{4d36e968") || wcsstr(low,L"nvidia"));
}
bool WantedA(const char* s){
  if(!s)return false;wchar_t w[520]{};MultiByteToWideChar(CP_ACP,0,s,-1,w,519);return Wanted(w);
}
bool Budget(){return lines.fetch_add(1)<400;}
void* Caller(){return _ReturnAddress();}

decltype(&LoadLibraryExW) oLoadExW=&LoadLibraryExW;
decltype(&LoadLibraryExA) oLoadExA=&LoadLibraryExA;
decltype(&LoadLibraryW) oLoadW=&LoadLibraryW;
decltype(&LoadLibraryA) oLoadA=&LoadLibraryA;
decltype(&GetFileAttributesW) oAttrW=&GetFileAttributesW;
decltype(&CreateFileW) oCreateW=&CreateFileW;
decltype(&RegOpenKeyExW) oRegOpenW=&RegOpenKeyExW;
decltype(&RegOpenKeyExA) oRegOpenA=&RegOpenKeyExA;
decltype(&RegQueryValueExW) oRegQueryW=&RegQueryValueExW;
decltype(&RegGetValueW) oRegGetW=&RegGetValueW;
using VerifyFn=LONG(WINAPI*)(HWND,GUID*,LPVOID);VerifyFn oVerify{};
using GetModFn=HMODULE(WINAPI*)(LPCWSTR);GetModFn oGetModW=&GetModuleHandleW;

HMODULE WINAPI LoadExW(LPCWSTR n,HANDLE f,DWORD fl){auto r=oLoadExW(n,f,fl);if(Wanted(n)&&Budget())Log("NGXTRACE LoadLibraryExW(%ls, flags=0x%x) = %p err=%lu caller=%p",n,fl,(void*)r,r?0:GetLastError(),Caller());return r;}
HMODULE WINAPI LoadExA(LPCSTR n,HANDLE f,DWORD fl){auto r=oLoadExA(n,f,fl);if(WantedA(n)&&Budget())Log("NGXTRACE LoadLibraryExA(%s, flags=0x%x) = %p caller=%p",n,fl,(void*)r,Caller());return r;}
HMODULE WINAPI LoadW(LPCWSTR n){auto r=oLoadW(n);if(Wanted(n)&&Budget())Log("NGXTRACE LoadLibraryW(%ls) = %p caller=%p",n,(void*)r,Caller());return r;}
HMODULE WINAPI LoadA(LPCSTR n){auto r=oLoadA(n);if(WantedA(n)&&Budget())Log("NGXTRACE LoadLibraryA(%s) = %p caller=%p",n,(void*)r,Caller());return r;}
HMODULE WINAPI GetModW(LPCWSTR n){auto r=oGetModW(n);if(Wanted(n)&&Budget())Log("NGXTRACE GetModuleHandleW(%ls) = %p caller=%p",n,(void*)r,Caller());return r;}
DWORD WINAPI AttrW(LPCWSTR n){auto r=oAttrW(n);if(Wanted(n)&&Budget())Log("NGXTRACE GetFileAttributesW(%ls) = 0x%x caller=%p",n,r,Caller());return r;}
HANDLE WINAPI CreateW(LPCWSTR n,DWORD a,DWORD s,LPSECURITY_ATTRIBUTES sa,DWORD d,DWORD fl,HANDLE t){auto r=oCreateW(n,a,s,sa,d,fl,t);if(Wanted(n)&&Budget())Log("NGXTRACE CreateFileW(%ls, access=0x%x) = %p caller=%p",n,a,(void*)r,Caller());return r;}
LSTATUS WINAPI RegOpenW(HKEY k,LPCWSTR sub,DWORD o,REGSAM sam,PHKEY out){auto r=oRegOpenW(k,sub,o,sam,out);if(Wanted(sub,_ReturnAddress())&&Budget())Log("NGXTRACE RegOpenKeyExW(%p, %ls) = %ld key=%p caller=%p",(void*)k,sub,r,out?(void*)*out:nullptr,Caller());return r;}
LSTATUS WINAPI RegOpenA(HKEY k,LPCSTR sub,DWORD o,REGSAM sam,PHKEY out){auto r=oRegOpenA(k,sub,o,sam,out);if(WantedA(sub)&&Budget())Log("NGXTRACE RegOpenKeyExA(%p, %s) = %ld caller=%p",(void*)k,sub,r,Caller());return r;}
LSTATUS WINAPI RegQueryW(HKEY k,LPCWSTR v,LPDWORD res,LPDWORD type,LPBYTE data,LPDWORD size){
  auto r=oRegQueryW(k,v,res,type,data,size);
  if(v && (Wanted(v)||_wcsicmp(v,L"FullPath")==0||_wcsicmp(v,L"NGXPath")==0) && Budget())Log("NGXTRACE RegQueryValueExW(key=%p, %ls) = %ld type=%lu data=%ls caller=%p",(void*)k,v,r,type?*type:0,(r==ERROR_SUCCESS && data && type && (*type==REG_SZ||*type==REG_EXPAND_SZ||*type==REG_MULTI_SZ))?(const wchar_t*)data:L"-",Caller());
  return r;
}
LSTATUS WINAPI RegGetW(HKEY k,LPCWSTR sub,LPCWSTR v,DWORD fl,LPDWORD type,PVOID data,LPDWORD size){
  auto r=oRegGetW(k,sub,v,fl,type,data,size);
  if((Wanted(sub)||Wanted(v))&&Budget())Log("NGXTRACE RegGetValueW(%p, %ls, %ls) = %ld caller=%p",(void*)k,sub?sub:L"-",v?v:L"-",r,Caller());
  return r;
}
LONG WINAPI Verify(HWND h,GUID* g,LPVOID d){
  auto r=oVerify(h,g,d);
  auto* data=reinterpret_cast<WINTRUST_DATA*>(d);
  const wchar_t* path=(data && data->dwUnionChoice==WTD_CHOICE_FILE && data->pFile)?data->pFile->pcwszFilePath:nullptr;
  if(Wanted(path)&&Budget())Log("NGXTRACE WinVerifyTrust(%ls, action=%u) = 0x%lx caller=%p",path,data?data->dwStateAction:0,r,Caller());
  return r;
}
}
void InstallNgxTrace(){
  {HMODULE exe=GetModuleHandleW(nullptr);auto dos=(IMAGE_DOS_HEADER*)exe;auto nt=(IMAGE_NT_HEADERS*)((char*)exe+dos->e_lfanew);exeBase=uintptr_t(exe);exeEnd=exeBase+nt->OptionalHeader.SizeOfImage;}
  oVerify=reinterpret_cast<VerifyFn>(DetourFindFunction("wintrust.dll","WinVerifyTrust"));
  if(!oVerify){HMODULE w=LoadLibraryW(L"wintrust.dll");if(w)oVerify=reinterpret_cast<VerifyFn>(GetProcAddress(w,"WinVerifyTrust"));}
  if(DetourTransactionBegin()!=NO_ERROR)return;
  DetourUpdateThread(GetCurrentThread());
  DetourAttach(&(PVOID&)oLoadExW,(PVOID)LoadExW);DetourAttach(&(PVOID&)oLoadExA,(PVOID)LoadExA);
  DetourAttach(&(PVOID&)oLoadW,(PVOID)LoadW);DetourAttach(&(PVOID&)oLoadA,(PVOID)LoadA);
  DetourAttach(&(PVOID&)oGetModW,(PVOID)GetModW);
  DetourAttach(&(PVOID&)oAttrW,(PVOID)AttrW);DetourAttach(&(PVOID&)oCreateW,(PVOID)CreateW);
  DetourAttach(&(PVOID&)oRegOpenW,(PVOID)RegOpenW);DetourAttach(&(PVOID&)oRegOpenA,(PVOID)RegOpenA);
  DetourAttach(&(PVOID&)oRegQueryW,(PVOID)RegQueryW);DetourAttach(&(PVOID&)oRegGetW,(PVOID)RegGetW);
  if(oVerify)DetourAttach(&(PVOID&)oVerify,(PVOID)Verify);
  Log("NGXTRACE installed commit=%ld (WinVerifyTrust=%p)",DetourTransactionCommit(),(void*)oVerify);
}
}
