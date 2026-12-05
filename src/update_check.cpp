#include "update_check.h"
#include "log.h"
#include "update_manifest.h"
#include "update_source.h"
#include "config.h"
#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>
#include <objbase.h>
#include <atomic>
#include <string>
#include <vector>
#include <cstring>
namespace fgvk {
static std::atomic<UpdateState> state{UpdateState::NotStarted};
static UpdateManifest manifest;
static SRWLOCK manifestLock=SRWLOCK_INIT;
static std::atomic<bool> checking{false};
static std::atomic<ULONGLONG> lastAttempt{0};
static std::atomic<bool> browserOpening{false},browserFailed{false};
static char browserURL[256]{}; // Published to the worker after acquiring browserOpening.
struct WinHttpApi {
  decltype(&WinHttpOpen) open{};
  decltype(&WinHttpCloseHandle) closeHandle{};
  decltype(&WinHttpSetTimeouts) setTimeouts{};
  decltype(&WinHttpConnect) connect{};
  decltype(&WinHttpOpenRequest) openRequest{};
  decltype(&WinHttpSetOption) setOption{};
  decltype(&WinHttpSendRequest) sendRequest{};
  decltype(&WinHttpReceiveResponse) receiveResponse{};
  decltype(&WinHttpQueryHeaders) queryHeaders{};
  decltype(&WinHttpReadData) readData{};
  bool ready() const {
    return open && closeHandle && setTimeouts && connect && openRequest &&
           setOption && sendRequest && receiveResponse && queryHeaders && readData;
  }
};
static const WinHttpApi& GetWinHttp(){
  static const WinHttpApi api=[](){
    WinHttpApi out{};
    HMODULE mod=LoadLibraryExW(L"winhttp.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!mod)return out;
    out.open=(decltype(&WinHttpOpen))GetProcAddress(mod,"WinHttpOpen");
    out.closeHandle=(decltype(&WinHttpCloseHandle))GetProcAddress(mod,"WinHttpCloseHandle");
    out.setTimeouts=(decltype(&WinHttpSetTimeouts))GetProcAddress(mod,"WinHttpSetTimeouts");
    out.connect=(decltype(&WinHttpConnect))GetProcAddress(mod,"WinHttpConnect");
    out.openRequest=(decltype(&WinHttpOpenRequest))GetProcAddress(mod,"WinHttpOpenRequest");
    out.setOption=(decltype(&WinHttpSetOption))GetProcAddress(mod,"WinHttpSetOption");
    out.sendRequest=(decltype(&WinHttpSendRequest))GetProcAddress(mod,"WinHttpSendRequest");
    out.receiveResponse=(decltype(&WinHttpReceiveResponse))GetProcAddress(mod,"WinHttpReceiveResponse");
    out.queryHeaders=(decltype(&WinHttpQueryHeaders))GetProcAddress(mod,"WinHttpQueryHeaders");
    out.readData=(decltype(&WinHttpReadData))GetProcAddress(mod,"WinHttpReadData");
    return out;
  }();
  return api;
}
struct InternetHandle {HINTERNET h{};~InternetHandle(){if(h){if(auto fn=GetWinHttp().closeHandle)fn(h);}}};
static bool FetchManifest(UpdateManifest& out){
  const auto& http=GetWinHttp();
  if(!http.ready())return false;
  InternetHandle session{http.open(L"RDR2VulkanFG/2.4NR",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0)};
  // Some networks answer the AAAA query for nexusmods.com only after ~12 s; a 10 s resolve limit timed out (12002).
  if(!session.h || !http.setTimeouts(session.h,30000,10000,15000,20000))return false;
  InternetHandle connection{http.connect(session.h,L"api.nexusmods.com",INTERNET_DEFAULT_HTTPS_PORT,0)};if(!connection.h)return false;
  InternetHandle request{http.openRequest(connection.h,L"POST",L"/v2/graphql",nullptr,WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE)};if(!request.h)return false;
  DWORD redirects=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  if(!http.setOption(request.h,WINHTTP_OPTION_REDIRECT_POLICY,&redirects,sizeof(redirects)))return false;
  char query[512]{};snprintf(query,sizeof(query),"{\"query\":\"{ legacyModsByDomain(ids: [{gameDomain: \\\"reddeadredemption2\\\", modId: %u}]) { nodes { version modId status } } }\"}",kNexusModId);
  DWORD querySize=(DWORD)strlen(query);
  if(!http.sendRequest(request.h,L"Content-Type: application/json\r\nCache-Control: no-cache\r\nPragma: no-cache\r\n",(DWORD)-1,query,querySize,querySize,0)||!http.receiveResponse(request.h,nullptr)){Log("Update check: HTTP send/receive failed, WindowsError=%lu",GetLastError());return false;}
  DWORD code=0,size=sizeof(code);if(!http.queryHeaders(request.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,WINHTTP_HEADER_NAME_BY_INDEX,&code,&size,WINHTTP_NO_HEADER_INDEX)||code!=200){Log("Update check: HTTP status=%lu WindowsError=%lu",code,GetLastError());return false;}
  char body[4097]{};DWORD used=0;ULONGLONG start=GetTickCount64();
  for(;;){DWORD read=0;char chunk[256];if(!http.readData(request.h,chunk,sizeof(chunk),&read))return false;if(!read)break;if(used+read>4096 || GetTickCount64()-start>20000)return false;
    for(DWORD i=0;i<read;++i)if(chunk[i]==0)return false;
    memcpy(body+used,chunk,read);used+=read;
  }
  if(!ParseNexusResponse(body,kNexusModId,out)){Log("Update check: invalid Nexus response: %.512s",body);return false;}return true;
}
// ---- changelog --------------------------------------------------------------------------
static constexpr unsigned kNexusGameId=3024;   // reddeadredemption2 on Nexus GraphQL
static SRWLOCK changelogLock=SRWLOCK_INIT;
static ChangelogSnapshot changelog;
static bool PostGraphQL(const char* query,std::string& body,size_t limit){
  const auto& http=GetWinHttp();
  if(!http.ready())return false;
  InternetHandle session{http.open(L"RDR2VulkanFG/2.4NR",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0)};
  if(!session.h || !http.setTimeouts(session.h,30000,10000,15000,20000))return false;
  InternetHandle connection{http.connect(session.h,L"api.nexusmods.com",INTERNET_DEFAULT_HTTPS_PORT,0)};if(!connection.h)return false;
  InternetHandle request{http.openRequest(connection.h,L"POST",L"/v2/graphql",nullptr,WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE)};if(!request.h)return false;
  DWORD redirects=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;if(!http.setOption(request.h,WINHTTP_OPTION_REDIRECT_POLICY,&redirects,sizeof(redirects)))return false;
  DWORD size=(DWORD)strlen(query);
  if(!http.sendRequest(request.h,L"Content-Type: application/json\r\nCache-Control: no-cache\r\n",(DWORD)-1,(LPVOID)query,size,size,0)||!http.receiveResponse(request.h,nullptr))return false;
  DWORD code=0,codeSize=sizeof(code);if(!http.queryHeaders(request.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,WINHTTP_HEADER_NAME_BY_INDEX,&code,&codeSize,WINHTTP_NO_HEADER_INDEX)||code!=200)return false;
  body.clear();ULONGLONG start=GetTickCount64();
  for(;;){DWORD read=0;char chunk[4096];if(!http.readData(request.h,chunk,sizeof(chunk),&read))return false;if(!read)break;
    if(body.size()+read>limit || GetTickCount64()-start>20000)return false;body.append(chunk,read);}
  return body.find('\0')==std::string::npos;
}
// Reads one JSON string at p (just after the opening quote); returns the position after the closing quote.
static const char* ReadJSONString(const char* p,std::string& out){
  out.clear();
  for(;*p;++p){
    if(*p=='"')return p+1;
    if(*p!='\\'){out+=*p;continue;}
    switch(*++p){
      case 'n':out+='\n';break;case 't':out+=' ';break;case 'r':break;case 'b':case 'f':break;
      case 'u':{unsigned c=0;for(int i=1;i<=4;++i){char h=p[i];c<<=4;if(h>='0'&&h<='9')c|=h-'0';else if(h>='a'&&h<='f')c|=h-'a'+10;else if(h>='A'&&h<='F')c|=h-'A'+10;else return nullptr;}p+=4;
        if(c<0x80)out+=char(c);else if(c<0x800){out+=char(0xC0|(c>>6));out+=char(0x80|(c&0x3F));}else{out+=char(0xE0|(c>>12));out+=char(0x80|((c>>6)&0x3F));out+=char(0x80|(c&0x3F));}break;}
      case 0:return nullptr;
      default:out+=*p;break;
    }
  }
  return nullptr;
}
struct FileEntry { std::string version,category; unsigned long long date{}; std::vector<std::string> lines; };
static bool ParseModFiles(const std::string& body,std::vector<FileEntry>& files){
  if(body.find("\"errors\"")!=std::string::npos)return false;
  size_t at=body.find("\"modFiles\"");if(at==std::string::npos)return false;
  const char* p=body.c_str()+at;std::string text;
  for(;;){
    const char* v=strstr(p,"\"version\":\"");if(!v)break;
    FileEntry e;p=ReadJSONString(v+11,e.version);if(!p)return false;
    const char* c=strstr(p,"\"category\":\"");if(c){p=ReadJSONString(c+12,e.category);if(!p)return false;}
    const char* d=strstr(p,"\"date\":");if(d){d+=7;while(*d>='0'&&*d<='9')e.date=e.date*10+unsigned(*d++-'0');p=d;}
    const char* l=strstr(p,"\"changelogText\":[");if(!l)return false;p=l+17;
    while(*p && *p!=']'){
      if(*p=='"'){p=ReadJSONString(p+1,text);if(!p)return false;
        size_t s=0;while(s<text.size() && (text[s]=='-'||text[s]=='*'||text[s]==' '))++s;   // the menu draws its own bullets
        if(s<text.size() && e.lines.size()<40)e.lines.push_back(text.substr(s,300));}
      else ++p;
    }
    if(*p==']')++p;
    files.push_back(std::move(e));
  }
  return !files.empty();
}
static void FetchChangelog(const char* latest){
  // New uploads can appear without a page version change, so refresh at most every 10 minutes.
  static ULONGLONG lastFetch=0;
  {AcquireSRWLockShared(&changelogLock);const bool fresh=changelog.state==ChangelogState::Ready && lastFetch && GetTickCount64()-lastFetch<600000;ReleaseSRWLockShared(&changelogLock);if(fresh)return;}
  lastFetch=GetTickCount64();
  char query[256]{};snprintf(query,sizeof(query),"{\"query\":\"{ modFiles(modId: %u, gameId: \\\"%u\\\") { version category date changelogText } }\"}",kNexusModId,kNexusGameId);
  std::string body;std::vector<FileEntry> files;ChangelogSnapshot next;
  if(!PostGraphQL(query,body,1u<<20) || !ParseModFiles(body,files)){
    Log("Update check: changelog request failed (WindowsError=%lu)",GetLastError());
    AcquireSRWLockExclusive(&changelogLock);if(changelog.state!=ChangelogState::Ready)changelog.state=ChangelogState::Unavailable;ReleaseSRWLockExclusive(&changelogLock);return;}
  // The newest uploaded file that has a changelog, whatever its category or the page version
  // (a release uploaded as Archived, or a page version not yet updated, still shows).
  const FileEntry* best=nullptr;
  for(const auto& f:files)if(!f.lines.empty() && (!best || f.date>best->date))best=&f;
  snprintf(next.version,sizeof(next.version),"%s",best?best->version.c_str():latest);
  if(best){next.lines=best->lines;next.state=ChangelogState::Ready;}else next.state=ChangelogState::Empty;
  // The release before it: the newest file of another version that has a changelog, older than the latest one.
  const FileEntry* prev=nullptr;
  for(const auto& f:files)if(best && f.version!=best->version && !f.lines.empty() && f.date<=best->date && (!prev || f.date>prev->date))prev=&f;
  if(prev){snprintf(next.prevVersion,sizeof(next.prevVersion),"%s",prev->version.c_str());next.prevLines=prev->lines;}
  Log("Update check: changelog for %s: %zu lines, previous %s: %zu lines, from %zu files",next.version,next.lines.size(),prev?prev->version.c_str():"none",next.prevLines.size(),files.size());
  AcquireSRWLockExclusive(&changelogLock);changelog=std::move(next);ReleaseSRWLockExclusive(&changelogLock);
}
ChangelogSnapshot GetChangelog(){AcquireSRWLockShared(&changelogLock);ChangelogSnapshot copy=changelog;ReleaseSRWLockShared(&changelogLock);return copy;}
static DWORD WINAPI Worker(void*){
  SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
  Log("Update check: starting Nexus mod=%u installed=%s",kNexusModId,kModVersion);
  // Every game start retries a failed check twice before giving up until the menu opens.
  UpdateManifest result;bool fetched=false;
  for(int attempt=1;attempt<=3 && !fetched;++attempt){
    if(attempt>1){Log("Update check: retry %d of 2",attempt-1);Sleep(5000*(attempt-1));}
    fetched=FetchManifest(result);
  }
  if(!fetched){Log("Update check: Nexus request failed; retry scheduled (WindowsError=%lu)",GetLastError());const auto previous=state.load(std::memory_order_acquire);if(previous!=UpdateState::Available && previous!=UpdateState::Current)state.store(UpdateState::Unavailable,std::memory_order_release);checking.store(false,std::memory_order_release);return 0;}
  const bool differs=UpdateVersionDiffers(result.version,kModVersion);
  Log("Update check: Nexus=%s installed=%s mismatch=%u",result.version,kModVersion,(unsigned)differs);
  AcquireSRWLockExclusive(&manifestLock);manifest=result;
  state.store(differs?UpdateState::Available:UpdateState::Current,std::memory_order_release);
  ReleaseSRWLockExclusive(&manifestLock);
  FetchChangelog(result.version);
  checking.store(false,std::memory_order_release);return 0;
}
void StartUpdateCheck(bool menuOpened){
  if(!kNexusModId){state=UpdateState::NotConfigured;return;}
  const auto previous=state.load(std::memory_order_acquire);
  const auto now=GetTickCount64(),last=lastAttempt.load(std::memory_order_relaxed);
  // Once a result has succeeded in this session, don't spawn new HTTP worker
  // threads every time the user toggles the menu; refresh at most every 30 min.
  const bool settled=(previous==UpdateState::Available || previous==UpdateState::Current);
  const ULONGLONG interval=settled?(30ull*60ull*1000ull):(menuOpened?60000ull:60000ull);
  if(last && now-last<interval)return;
  if(checking.exchange(true,std::memory_order_acq_rel))return;
  const auto recent=lastAttempt.load(std::memory_order_relaxed);
  if(recent && now-recent<interval){checking=false;return;}
  lastAttempt.store(now?now:1,std::memory_order_relaxed);
  if(!settled)state=UpdateState::Checking;
  // The module already forbids explicit unload; pin it before a worker uses its code.
  static bool pinned=false;
  if(!pinned){HMODULE self{};if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,reinterpret_cast<LPCWSTR>(&Worker),&self)){state=UpdateState::Unavailable;checking=false;return;}pinned=true;}
  HANDLE thread=CreateThread(nullptr,0,Worker,nullptr,0,nullptr);if(thread)CloseHandle(thread);else{state=UpdateState::Unavailable;checking=false;}
}
UpdateState GetUpdateState(){return state.load(std::memory_order_acquire);}
const char* LatestUpdateVersion(){static thread_local char value[32]{};AcquireSRWLockShared(&manifestLock);snprintf(value,sizeof(value),"%s",GetUpdateState()==UpdateState::Available?manifest.version:"");ReleaseSRWLockShared(&manifestLock);return value;}
const char* UpdateDownloadURL(){static thread_local char value[256]{};AcquireSRWLockShared(&manifestLock);snprintf(value,sizeof(value),"%s",GetUpdateState()==UpdateState::Available?manifest.url:"");ReleaseSRWLockShared(&manifestLock);return value;}
static DWORD WINAPI BrowserWorker(void*){
  HMODULE ole=LoadLibraryExW(L"ole32.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
  HMODULE shell=LoadLibraryExW(L"shell32.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
  auto coInit=ole?(decltype(&CoInitializeEx))GetProcAddress(ole,"CoInitializeEx"):nullptr;
  auto coUninit=ole?(decltype(&CoUninitialize))GetProcAddress(ole,"CoUninitialize"):nullptr;
  auto shellExec=shell?(decltype(&ShellExecuteW))GetProcAddress(shell,"ShellExecuteW"):nullptr;
  const HRESULT com=coInit?coInit(nullptr,COINIT_APARTMENTTHREADED|COINIT_DISABLE_OLE1DDE):E_FAIL;
  wchar_t url[256]{};
  const bool converted=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,browserURL,-1,url,256)>0;
  const auto result=(converted && shellExec)?reinterpret_cast<INT_PTR>(shellExec(nullptr,L"open",url,nullptr,nullptr,SW_SHOWNORMAL)):0;
  if(SUCCEEDED(com) && coUninit)coUninit();
  browserFailed.store(result<=32);browserOpening.store(false);return 0;
}
void OpenUpdateDownload(bool developerPreview){
  char target[256]{};
  if(developerPreview && Cfg().developerMenuTest && kNexusModId)
    snprintf(target,sizeof(target),"https://www.nexusmods.com/reddeadredemption2/mods/%u",kNexusModId);
  else{
    snprintf(target,sizeof(target),"%s",UpdateDownloadURL());
    if(!NexusURL(target))return;
  }
  if(!NexusURL(target))return;
  if(browserOpening.exchange(true))return;
  memcpy(browserURL,target,sizeof(browserURL));
  browserFailed=false;
  HANDLE thread=CreateThread(nullptr,0,BrowserWorker,nullptr,0,nullptr);
  if(thread)CloseHandle(thread);else{browserFailed=true;browserOpening=false;}
}
void OpenSupportPage(){
  if(browserOpening.exchange(true))return;
  snprintf(browserURL,sizeof(browserURL),"%s","https://www.patreon.com/cw/mor3a/membership");
  browserFailed=false;
  HANDLE thread=CreateThread(nullptr,0,BrowserWorker,nullptr,0,nullptr);
  if(thread)CloseHandle(thread);else{browserFailed=true;browserOpening=false;}
}
void OpenDiscordInvite(){
  if(browserOpening.exchange(true))return;
  snprintf(browserURL,sizeof(browserURL),"%s","https://discord.com/invite/9E5jSsQamH");
  browserFailed=false;
  HANDLE thread=CreateThread(nullptr,0,BrowserWorker,nullptr,0,nullptr);
  if(thread)CloseHandle(thread);else{browserFailed=true;browserOpening=false;}
}
bool UpdateBrowserOpening(){return browserOpening.load();}
bool UpdateBrowserFailed(){return browserFailed.load();}
}
