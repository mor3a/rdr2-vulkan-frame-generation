#include "menu.h"
#include "ffx_upscaler.h"
#include "ngx_standin.h"
#include "xess_provider.h"
#include "anr_provider.h"
#include "fsr_native.h"
#include "experiment_metrics.h"
#include "core_diagnostics.h"
#include "camera_frame.h"
#include "render_reprojection.h"
#include "message_input.h"
#include "raw_input_filter.h"
#include "menu_hook_transaction.h"
#include "log.h"
#include "config.h"
#include "turing_unlock.h"
#include "ampere_boot.h"
#include "fps_meter.h"
#include "update_check.h"
#include "runtime_errors.h"
#include "slboot.h"
#include "native_restart.h"
#include "preset_selection.h"
#include "fg_preset.h"
#include "dlss_nr.h"
#include <string>
#include <string>
#include "menu_error_preview.h"
#include "../vendor/intel-xess/inc/xess_fg/xefg_swapchain.h"
#include <cmath>
#include <algorithm>
#include <windows.h>
#include <detours.h>
#include <atomic>
#include <mutex>
#include <array>
#include <cstdio>
#include <cstring>
#include "imgui.h"
#include "imgui_impl_win32.h"
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND,UINT,WPARAM,LPARAM);
namespace fgvk {
static std::atomic<uint32_t> request{0},runtime{2},maximum{1},status{0};
static std::atomic<float> ratio{1},renderedFPS{0},displayedFPS{0};
static std::atomic<ULONGLONG> lastSample{0};
static std::atomic<bool> displayedValid{false},generationActive{false},open{false};
struct MenuFonts {ImFont *body{},*bold{},*small{},*caption{},*title{},*heading{},*update{};};
static constexpr float kScaleSteps[5]={1.0f,1.25f,1.5f,2.0f,2.5f};
static MenuFonts fontSizes[5];static ImFont* fpsFonts[5]{};
static ImGuiStyle unscaledStyle;static int scaleIndex=0,fpsScaleIndex=0;
static int ScaleToIndex(float s){return s>=2.25f?4:s>=1.75f?3:s>=1.375f?2:s>=1.125f?1:0;}
static ImFont* boldFont{};
static bool devForceUpdate{},devVramWarning{},devTelemetryWarning{};
static MenuErrorPreview simulatedErrors;
static ImFont *smallFont{},*captionFont{},*titleFont{},*headingFont{},*updateFont{};
static ImVec4 HTMLColor(unsigned rgb,float alpha=1.0f){return {float((rgb>>16)&255)/255,float((rgb>>8)&255)/255,float(rgb&255)/255,alpha};}
static void SmallNote(const char* text){ImGui::PushFont(smallFont);ImGui::PushTextWrapPos(0);ImGui::TextDisabled("%s",text);ImGui::PopTextWrapPos();ImGui::PopFont();}

static const char* ErrorDescription(RuntimeErrors::Code code){return RuntimeErrors::Description(code);}
static std::atomic<bool> rendererAvailable{false};
static FPSMeter fpsMeter;
static const char* XeSSResultName(int32_t code){
  switch(code){
  case XEFG_SWAPCHAIN_RESULT_SUCCESS:return "OK";
  case XEFG_SWAPCHAIN_RESULT_WARNING_TOO_FEW_FRAMES:return "HISTORY NOT READY";
  case XEFG_SWAPCHAIN_RESULT_WARNING_FRAMES_ID_MISMATCH:return "FRAME ID MISMATCH";
  case XEFG_SWAPCHAIN_RESULT_WARNING_MISSING_PRESENT_STATUS:return "STATUS NOT READY";
  case XEFG_SWAPCHAIN_RESULT_WARNING_RESOURCE_SIZES_MISMATCH:return "INPUT SIZE MISMATCH";
  case XEFG_SWAPCHAIN_RESULT_ERROR_INCORRECT_INPUT_RESOURCES:return "INSUFFICIENT INPUT";
  default:return code<0?"SDK ERROR":"SDK WARNING";
  }
}
static std::atomic<HWND> presentationWindow{nullptr};
void MenuBindWindow(void* window){presentationWindow.store(static_cast<HWND>(window));}
static HWND game{};static HHOOK messageHook{};static bool initialized{},showFPS{};
// Base size of the 100% menu. Fonts are rasterized at this size, never stretched.
static constexpr float kMenuBase=0.9f;
static int nextProvider{};static int fpsCapSetting{};static bool antiTearingSetting{};static bool vrrModeSetting{};static bool dynamicFGSetting{};static int dynamicTargetSetting{};static float menuScale{kMenuBase};static bool scaleChanged{true};static std::atomic<bool> captureMenuKey{false};
static void ApplyMenuScale(){
  if(!scaleChanged)return;
  scaleIndex=(std::clamp)(scaleIndex,0,4);
  menuScale=kMenuBase*kScaleSteps[scaleIndex];
  ImGui::GetStyle()=unscaledStyle;ImGui::GetStyle().ScaleAllSizes(menuScale);
  auto& f=fontSizes[scaleIndex];ImGui::GetIO().FontDefault=f.body;ImGui::GetIO().FontGlobalScale=1.0f;
  boldFont=f.bold;smallFont=f.small;captionFont=f.caption;titleFont=f.title;headingFont=f.heading;updateFont=f.update;
  scaleChanged=false;
}
struct Message {UINT id;WPARAM w;LPARAM l;};
static std::mutex inputMutex;
static std::array<Message,256> messages{};static size_t messageCount=0;
static void QueueInput(UINT id,WPARAM w,LPARAM l){
  std::lock_guard<std::mutex> lock(inputMutex);
  if(id==WM_MOUSEMOVE && messageCount && messages[messageCount-1].id==WM_MOUSEMOVE){messages[messageCount-1]={id,w,l};return;}
  if(messageCount<messages.size())messages[messageCount++]={id,w,l};
}
static decltype(&SetCursorPos) originalSetCursorPos=SetCursorPos;
static decltype(&ClipCursor) originalClipCursor=ClipCursor;
static decltype(&GetRawInputData) originalGetRawInputData=GetRawInputData;
static decltype(&GetRawInputBuffer) originalGetRawInputBuffer=GetRawInputBuffer;
static POINT savedCursor{};static RECT desiredClip{};static bool hasClip{};
// The game (and OptiScaler) hold the OS cursor, so it never moves while the menu is open.
// A single process-lifetime WH_MOUSE_LL hook uses lock-free atomics (never blocking on
// mutexes or reinstalling per toggle), with hook-free GetCursorPos/GetAsyncKeyState fallback.
struct LlMouseEvent {UINT id;WPARAM w;LPARAM l;};
static constexpr uint32_t kLlRingCap=128; // power of two
static std::array<LlMouseEvent,kLlRingCap> llRing{};
static std::atomic<uint32_t> llHead{0},llTail{0};
static std::atomic<LONG> llMouseDx{0},llMouseDy{0};
static std::atomic<DWORD> mouseThread{0};static std::atomic<bool> mouseHooked{false},rawInputHooked{false};
static std::atomic<uint64_t> rawInputSanitized{0};
static std::atomic<ULONGLONG> lastToggleTick{0};
static std::atomic<DWORD> lastUserHandles{0};
static std::mutex toggleMutex;
static void ResetMouseTracking(){
  llMouseDx.store(0,std::memory_order_relaxed);
  llMouseDy.store(0,std::memory_order_relaxed);
  llTail.store(llHead.load(std::memory_order_acquire),std::memory_order_release);
}
static void PushLlEvent(UINT id,WPARAM w,LPARAM l){
  const uint32_t head=llHead.load(std::memory_order_relaxed);
  const uint32_t next=(head+1u)&(kLlRingCap-1u);
  if(next==llTail.load(std::memory_order_acquire))return;
  llRing[head]={id,w,l};
  llHead.store(next,std::memory_order_release);
}
static LRESULT CALLBACK MenuMouseHook(int code,WPARAM w,LPARAM l){
  if(code==HC_ACTION && open.load(std::memory_order_acquire) && GetForegroundWindow()==game){
    const auto* info=reinterpret_cast<const MSLLHOOKSTRUCT*>(l);
    switch(w){
      case WM_MOUSEMOVE:{
        POINT now{};
        if(GetCursorPos(&now)){
          const LONG dx=info->pt.x-now.x,dy=info->pt.y-now.y;
          if(dx)llMouseDx.fetch_add(dx,std::memory_order_relaxed);
          if(dy)llMouseDy.fetch_add(dy,std::memory_order_relaxed);
        }
        return 1;
      }
      case WM_LBUTTONDOWN:case WM_LBUTTONUP:case WM_RBUTTONDOWN:case WM_RBUTTONUP:case WM_MBUTTONDOWN:case WM_MBUTTONUP:
      case WM_XBUTTONDOWN:case WM_XBUTTONUP:case WM_MOUSEWHEEL:case WM_MOUSEHWHEEL:
        PushLlEvent((UINT)w,(WPARAM)(info->mouseData&0xFFFF0000u),0);return 1;
      default:break;
    }
  }
  return CallNextHookEx(nullptr,code,w,l);
}
static DWORD WINAPI MenuMouseThread(void*){
  // MSLLHOOKSTRUCT::pt is per-monitor physical; read GetCursorPos in the same space.
  using SetDpi=DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
  if(auto set=reinterpret_cast<SetDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"),"SetThreadDpiAwarenessContext")))set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  MSG msg{};PeekMessageW(&msg,nullptr,WM_USER,WM_USER,PM_NOREMOVE);
  HMODULE self{};GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(&MenuMouseHook),&self);
  mouseThread=GetCurrentThreadId();
  HHOOK hook=SetWindowsHookExW(WH_MOUSE_LL,MenuMouseHook,self,0);
  mouseHooked.store(hook!=nullptr,std::memory_order_release);
  if(!hook){
    const DWORD err=GetLastError();
    const DWORD userHandles=GetGuiResources(GetCurrentProcess(),GR_USEROBJECTS);
    const DWORD gdiHandles=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    lastUserHandles.store(userHandles,std::memory_order_relaxed);
    Log("Menu mouse hook failed at startup: error=%lu; userHandles=%lu gdiHandles=%lu; hook-free mouse fallback active",err,userHandles,gdiHandles);
  }else{
    Log("Menu mouse hook installed (lock-free persistent hook)");
  }
  while(GetMessageW(&msg,nullptr,0,0)>0){}
  if(hook){UnhookWindowsHookEx(hook);mouseHooked.store(false,std::memory_order_release);}
  return 0;
}
static BOOL WINAPI CursorPosition(int x,int y){if(open && GetForegroundWindow()==game)return TRUE;return originalSetCursorPos(x,y);}
static BOOL WINAPI CursorClip(const RECT* rect){
  if(open && GetForegroundWindow()==game){std::lock_guard<std::mutex> lock(inputMutex);hasClip=rect!=nullptr;if(rect)desiredClip=*rect;return originalClipCursor(nullptr);}
  return originalClipCursor(rect);
}
static UINT WINAPI HookedGetRawInputData(HRAWINPUT hRawInput,UINT uiCommand,LPVOID pData,PUINT pcbSize,UINT cbSizeHeader){
  const UINT result=originalGetRawInputData(hRawInput,uiCommand,pData,pcbSize,cbSizeHeader);
  if(pData && uiCommand==RID_INPUT && result!=(UINT)-1 && result>=sizeof(RAWINPUTHEADER) && open.load(std::memory_order_acquire) && GetForegroundWindow()==game){
    SanitizeRawInputBlock(reinterpret_cast<RAWINPUT*>(pData));
    rawInputSanitized.fetch_add(1,std::memory_order_relaxed);
  }
  return result;
}
static UINT WINAPI HookedGetRawInputBuffer(PRAWINPUT pData,PUINT pcbSize,UINT cbSizeHeader){
  const UINT count=originalGetRawInputBuffer(pData,pcbSize,cbSizeHeader);
  if(pData && pcbSize && count>0 && count!=(UINT)-1 && open.load(std::memory_order_acquire) && GetForegroundWindow()==game){
    const uint32_t n=SanitizeRawInputBuffer(pData,count,*pcbSize);
    if(n)rawInputSanitized.fetch_add(n,std::memory_order_relaxed);
  }
  return count;
}
static std::atomic<bool> clearInputsOnClose{false};
static void Toggle(bool value){
  std::lock_guard<std::mutex> toggleLock(toggleMutex);
  if(open.exchange(value)==value)return;
  lastToggleTick.store(GetTickCount64(),std::memory_order_relaxed);
  ResetMouseTracking();
  uint64_t sanitizedDelta=0;
  if(value){
    rawInputSanitized.store(0,std::memory_order_relaxed);
    StartUpdateCheck(true);
  }else{
    sanitizedDelta=rawInputSanitized.exchange(0,std::memory_order_relaxed);
    clearInputsOnClose.store(true);
    std::lock_guard<std::mutex> lock(inputMutex);
    messageCount=0;
  }
  const DWORD userHandles=GetGuiResources(GetCurrentProcess(),GR_USEROBJECTS);
  lastUserHandles.store(userHandles,std::memory_order_relaxed);
  Log("Menu %s (hook=%u rawHook=%u userHandles=%lu rawSanitized=%llu)",value?"opened":"closed",(unsigned)mouseHooked.load(),(unsigned)rawInputHooked.load(),userHandles,(unsigned long long)sanitizedDelta);
  if(value){
    POINT cur{};RECT clip{};
    GetCursorPos(&cur);GetClipCursor(&clip);
    {std::lock_guard<std::mutex> lock(inputMutex);savedCursor=cur;desiredClip=clip;hasClip=true;}
    originalClipCursor(nullptr);
    // Park the blocked OS cursor mid-window so movement toward any edge still reports a delta.
    RECT client{};if(GetClientRect(game,&client)){POINT center{(client.left+client.right)/2,(client.top+client.bottom)/2};if(ClientToScreen(game,&center))originalSetCursorPos(center.x,center.y);}
  }else{
    POINT restoreCur{};
    {std::lock_guard<std::mutex> lock(inputMutex);restoreCur=savedCursor;hasClip=false;}
    originalClipCursor(nullptr);
    if(GetForegroundWindow()==game)originalSetCursorPos(restoreCur.x,restoreCur.y);
  }
}
static const char* KeyName(int vk){
  switch(vk){
    case VK_INSERT:return "Insert";case VK_DELETE:return "Delete";case VK_HOME:return "Home";case VK_END:return "End";
    case VK_PRIOR:return "Page Up";case VK_NEXT:return "Page Down";case VK_PAUSE:return "Pause";case VK_SCROLL:return "Scroll Lock";
    case VK_MULTIPLY:return "Numpad *";case VK_F1:return "F1";case VK_F2:return "F2";case VK_F3:return "F3";case VK_F4:return "F4";
    case VK_F5:return "F5";case VK_F6:return "F6";case VK_F7:return "F7";case VK_F8:return "F8";case VK_F9:return "F9";
    case VK_F10:return "F10";case VK_F11:return "F11";case VK_F12:return "F12";
    default:break;
  }
  static char buffer[24]{};
  if((vk>='A' && vk<='Z') || (vk>='0' && vk<='9'))snprintf(buffer,sizeof(buffer),"%c",vk);
  else snprintf(buffer,sizeof(buffer),"VK 0x%X",vk);
  return buffer;
}
static LRESULT ProcessGameMessage(HWND w,UINT m,WPARAM a,LPARAM b){
  if(captureMenuKey && m==WM_KEYDOWN){if((int)a!=VK_ESCAPE)SaveMenuKey((int)a);captureMenuKey=false;return 0;}
  if(m==WM_KEYDOWN && (int)a==Rt().menuKey.load() && rendererAvailable){
    if(!(b&(1LL<<30)) && GetTickCount64()-lastToggleTick.load(std::memory_order_relaxed)>=120ull)Toggle(!open);
    return 0;
  }
  if(m==WM_KEYUP && (int)a==Rt().menuKey.load())return 0;
  if(m==WM_KILLFOCUS)Toggle(false);
  if(m==WM_KILLFOCUS || m==WM_SETFOCUS)QueueInput(m,a,b);
  if(m==WM_KEYUP || m==WM_SYSKEYUP){
    if(open){QueueInput(m,a,b);return 1;}
  }
  if(m==WM_MOUSEMOVE || (m>=WM_LBUTTONDOWN && m<=WM_MOUSEHWHEEL) || m==WM_KEYDOWN || m==WM_CHAR || m==WM_SYSKEYDOWN){
    if(open){QueueInput(m,a,b);return 0;}
  }
  return 1;
}
static BOOL CALLBACK FindGame(HWND w,LPARAM out){DWORD pid{};GetWindowThreadProcessId(w,&pid);wchar_t title[128]{};GetWindowTextW(w,title,128);if(pid==GetCurrentProcessId() && wcscmp(title,L"Red Dead Redemption 2")==0){*reinterpret_cast<HWND*>(out)=w;return FALSE;}return TRUE;}
static BOOL CALLBACK FindFallbackGame(HWND w,LPARAM out){
  DWORD process{};GetWindowThreadProcessId(w,&process);
  if(process!=GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w,GW_OWNER))return TRUE;
  RECT size{},previous{};GetClientRect(w,&size);auto& best=*reinterpret_cast<HWND*>(out);if(best)GetClientRect(best,&previous);
  if(size.right>=640 && size.bottom>=360 && (long long)size.right*size.bottom>(long long)previous.right*previous.bottom)best=w;
  return TRUE;
}
bool MenuIsOpen(){return open;}
void MenuInstallCursorHooks(){
  static bool cursorAttempted=false;
  if(cursorAttempted)return;
  cursorAttempted=true;
  LONG result=DetourTransactionBegin();
  if(result==NO_ERROR)result=DetourUpdateThread(GetCurrentThread());
  if(result==NO_ERROR)result=DetourAttach(&(PVOID&)originalSetCursorPos,(PVOID)CursorPosition);
  if(result==NO_ERROR)result=DetourAttach(&(PVOID&)originalClipCursor,(PVOID)CursorClip);
  if(result==NO_ERROR)result=DetourTransactionCommit();
  else DetourTransactionAbort();
  if(result!=NO_ERROR){RuntimeErrors::ReportError(RuntimeErrors::Code::CursorHook,"Optional cursor detours were not committed; original cursor APIs retained",(int)result);Log("Menu cursor hooks declined safely: result=%ld",result);}
  else RuntimeErrors::ClearError(RuntimeErrors::Code::CursorHook);

  LONG rawResult=DetourTransactionBegin();
  if(rawResult==NO_ERROR)rawResult=DetourUpdateThread(GetCurrentThread());
  if(rawResult==NO_ERROR)rawResult=DetourAttach(&(PVOID&)originalGetRawInputData,(PVOID)HookedGetRawInputData);
  if(rawResult==NO_ERROR)rawResult=DetourAttach(&(PVOID&)originalGetRawInputBuffer,(PVOID)HookedGetRawInputBuffer);
  if(rawResult==NO_ERROR)rawResult=DetourTransactionCommit();
  else DetourTransactionAbort();
  rawInputHooked.store(rawResult==NO_ERROR,std::memory_order_release);
  Log("Menu raw input hooks: commit=%ld",rawResult);
}
void MenuRendererAvailable(bool available){rendererAvailable=available;if(!available)Toggle(false);}
void StartMenu(){}
void SetFPSGenerationActive(bool active){if(generationActive.exchange(active)!=active){fpsMeter.ResetDisplayed();displayedValid=false;}}
void RecordDisplayedFrames(uint32_t n){fpsMeter.AddDisplayed(n);}
void RecordGamePresent(){experiment::RecordPresent();auto now=GetTickCount64();if(fpsMeter.Present(now)){renderedFPS=fpsMeter.realFPS;displayedFPS=fpsMeter.outputFPS;displayedValid=fpsMeter.outputValid;lastSample=now;}}
void UpdateMenuRuntime(bool off,uint32_t frames){runtime=(frames<<1)|(off?1:0);}
void UpdateMenuStats(uint32_t max,uint32_t s,float r){maximum=max;status=s;ratio=r;}
bool ConsumeMenuRequest(bool& off,uint32_t& frames){auto r=request.exchange(0);if(!r)return false;off=(r&1)!=0;frames=(r>>1)&63;return true;}
bool MenuInitializeUI(){
  HWND selected=presentationWindow.load();DWORD pid{};
  if(!selected || !IsWindow(selected) || !GetWindowThreadProcessId(selected,&pid) || pid!=GetCurrentProcessId())selected=nullptr;
  if(initialized && (!selected || selected==game) && IsWindow(game))return true;
  if(initialized){
    // A fullscreen/settings transition can replace HWND or its input thread.
    // Rebind only the platform backend; font and renderer objects stay intact.
    Toggle(false);
    if(messageHook)UnhookWindowsHookEx(messageHook);
    messageHook=nullptr;menu_input::hook=nullptr;menu_input::target=nullptr;menu_input::handler=nullptr;
    if(ImGui::GetIO().BackendPlatformUserData)ImGui_ImplWin32_Shutdown();
    game=selected;if(!game)EnumWindows(FindGame,reinterpret_cast<LPARAM>(&game));
    if(!game)EnumWindows(FindFallbackGame,reinterpret_cast<LPARAM>(&game));
    if(!game)return false;
    if(!ImGui_ImplWin32_Init(game))return false;
    HMODULE self{};GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(&ProcessGameMessage),&self);
    messageHook=menu_input::Install(game,self,ProcessGameMessage)?menu_input::hook:nullptr;
    if(messageHook)RuntimeErrors::ClearError(RuntimeErrors::Code::MenuInput);
    else RuntimeErrors::ReportError(RuntimeErrors::Code::MenuInput,"Window changed; polling input fallback active",int(GetLastError()));
    Log("Menu input rebound to presentation HWND=%p thread=%lu",game,GetWindowThreadProcessId(game,nullptr));return true;
  }
  game=selected;
  if(!game)EnumWindows(FindGame,reinterpret_cast<LPARAM>(&game));
  if(!game)EnumWindows(FindFallbackGame,reinterpret_cast<LPARAM>(&game));
  if(!game){static bool noted=false;if(!noted){noted=true;Log("Menu waiting: game window with expected title not found; pid=%lu",GetCurrentProcessId());}return false;}
  IMGUI_CHECKVERSION();ImGui::CreateContext();auto& io=ImGui::GetIO();io.IniFilename=nullptr;io.ConfigFlags|=ImGuiConfigFlags_NoMouseCursorChange;
  io.ConfigInputTrickleEventQueue=false; // the menu cursor position must win over the backend's OS-cursor fallback
  if(!mouseThread.load()){static bool started=false;if(!started){started=true;HANDLE thread=CreateThread(nullptr,0,MenuMouseThread,nullptr,0,nullptr);if(thread)CloseHandle(thread);}}
  // Pre-rasterize every supported size. Changing UI scale never stretches a small atlas.
  ImFontGlyphRangesBuilder glyphBuilder;glyphBuilder.AddRanges(io.Fonts->GetGlyphRangesDefault());
  glyphBuilder.AddChar(0x2197);glyphBuilder.AddChar(0x2190);glyphBuilder.AddChar(0x00B7);glyphBuilder.AddChar(0x26A0);
  static ImVector<ImWchar> glyphRanges;glyphBuilder.BuildRanges(&glyphRanges);
  wchar_t windowsPath[MAX_PATH]{};GetWindowsDirectoryW(windowsPath,MAX_PATH);
  char regular[MAX_PATH]{},bold[MAX_PATH]{};
  snprintf(regular,sizeof(regular),"%ls\\Fonts\\segoeui.ttf",windowsPath);
  snprintf(bold,sizeof(bold),"%ls\\Fonts\\segoeuib.ttf",windowsPath);
  auto load=[&](const char* path,float size){
    ImFontConfig cfg;cfg.SizePixels=std::round(size);cfg.OversampleH=1;cfg.OversampleV=1;cfg.PixelSnapH=true;cfg.GlyphRanges=glyphRanges.Data;
    ImFont* font=nullptr;if(GetFileAttributesA(path)!=INVALID_FILE_ATTRIBUTES)font=io.Fonts->AddFontFromFileTTF(path,cfg.SizePixels,&cfg);
    return font?font:io.Fonts->AddFontDefault(&cfg);
  };
  for(int i=0;i<5;++i){float scale=1.25f*kMenuBase*kScaleSteps[i];auto& f=fontSizes[i];
    f.body=load(regular,16*scale);f.bold=load(bold,16*scale);f.small=load(regular,13*scale);
    f.caption=load(regular,12*scale);f.title=load(regular,14*scale);f.heading=load(bold,15*scale);f.update=load(bold,14*scale);
    fpsFonts[i]=load(regular,18.0f*kScaleSteps[i]);
  }
  ImGui::StyleColorsDark();auto& style=ImGui::GetStyle();
  style.WindowPadding={16,14};style.FramePadding={10,7};style.ItemSpacing={8,8};style.ItemInnerSpacing={12,4};
  style.WindowRounding=14;style.ChildRounding=12;style.FrameRounding=8;style.PopupRounding=10;style.ScrollbarRounding=8;style.GrabRounding=8;
  style.WindowBorderSize=1;style.FrameBorderSize=0;style.PopupBorderSize=1;
  auto& colors=style.Colors;
  colors[ImGuiCol_WindowBg]={.045f,.06f,.085f,.97f};colors[ImGuiCol_ChildBg]={.075f,.095f,.13f,.72f};colors[ImGuiCol_PopupBg]={.06f,.08f,.11f,.98f};
  colors[ImGuiCol_Border]={.25f,.55f,.78f,.38f};colors[ImGuiCol_FrameBg]={.11f,.145f,.19f,1};colors[ImGuiCol_FrameBgHovered]={.15f,.21f,.28f,1};colors[ImGuiCol_FrameBgActive]={.18f,.28f,.38f,1};
  colors[ImGuiCol_TitleBg]={.055f,.075f,.105f,1};colors[ImGuiCol_TitleBgActive]={.07f,.11f,.16f,1};colors[ImGuiCol_TitleBgCollapsed]={.05f,.07f,.10f,1};
  colors[ImGuiCol_CheckMark]={.35f,.78f,1,1};colors[ImGuiCol_SliderGrab]={.30f,.72f,1,1};colors[ImGuiCol_SliderGrabActive]={.48f,.85f,1,1};
  colors[ImGuiCol_Button]={.13f,.28f,.42f,1};colors[ImGuiCol_ButtonHovered]={.18f,.40f,.60f,1};colors[ImGuiCol_ButtonActive]={.22f,.52f,.78f,1};
  colors[ImGuiCol_Header]={.12f,.25f,.36f,1};colors[ImGuiCol_HeaderHovered]={.16f,.34f,.48f,1};colors[ImGuiCol_HeaderActive]={.20f,.43f,.60f,1};
  colors[ImGuiCol_Separator]={.25f,.55f,.78f,.28f};colors[ImGuiCol_Text]={.92f,.95f,.98f,1};colors[ImGuiCol_TextDisabled]={.70f,.77f,.85f,1};
  // Colors and geometry are taken from menu-preview-0.35.html.
  colors[ImGuiCol_WindowBg]=HTMLColor(0x0b0f16);colors[ImGuiCol_ChildBg]=HTMLColor(0x131a23);
  colors[ImGuiCol_TitleBg]=colors[ImGuiCol_TitleBgActive]=HTMLColor(0x121c29);
  colors[ImGuiCol_Border]=HTMLColor(0x408db5,97.0f/255);colors[ImGuiCol_Separator]=HTMLColor(0x408db5,72.0f/255);
  colors[ImGuiCol_Text]=HTMLColor(0xebf2fa);colors[ImGuiCol_TextDisabled]=HTMLColor(0xb3c4d9);
  colors[ImGuiCol_FrameBg]=HTMLColor(0x1c2938);colors[ImGuiCol_Button]=HTMLColor(0x213447);
  colors[ImGuiCol_ButtonHovered]=HTMLColor(0x2c5376);colors[ImGuiCol_Header]=HTMLColor(0x1f405c);
  colors[ImGuiCol_CheckMark]=colors[ImGuiCol_SliderGrab]=HTMLColor(0x59c7ff);
  unscaledStyle=style;
  scaleIndex=ScaleToIndex(LoadMenuScale());fpsScaleIndex=ScaleToIndex(LoadFPSScale());scaleChanged=true;ApplyMenuScale();
  io.ConfigWindowsMoveFromTitleBarOnly=true;
  if(!ImGui_ImplWin32_Init(game)){ImGui::DestroyContext();return false;}
  HMODULE self{};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(&ProcessGameMessage),&self);
  const DWORD thread=GetWindowThreadProcessId(game,nullptr);
  messageHook=menu_input::Install(game,self,ProcessGameMessage)?menu_input::hook:nullptr;
  if(!messageHook){const auto error=GetLastError();RuntimeErrors::ReportError(RuntimeErrors::Code::MenuInput,"WH_GETMESSAGE installation failed; keyboard/mouse polling enabled",(int)error);Log("Menu input hook failed: error=%lu thread=%lu; polling fallback active",error,thread);}
  else {RuntimeErrors::ClearError(RuntimeErrors::Code::MenuInput);Log("Menu input: WH_GETMESSAGE thread=%lu; game WndProc unchanged",thread);}
  showFPS=LoadFPSCounter();fpsCapSetting=(int)LoadFPSCap();Rt().fpsCap=(uint32_t)fpsCapSetting;antiTearingSetting=ReadStabilityOption("AntiTearing",false);vrrModeSetting=Cfg().vrrMode;dynamicFGSetting=Cfg().dynamicFG;dynamicTargetSetting=(int)Cfg().dynamicTargetFPS;experiment::SetEnabled(Cfg().diagnostics);SetCoreIntervalTracing(Cfg().intervalLogging);ImGui::GetIO().FontGlobalScale=1.0f;nextProvider=Cfg().provider==FGProvider::XeSS?1:IsNativeFsr(Cfg().provider)?2:IsNativeAnr(Cfg().provider)?3:0;initialized=true;
  RuntimeErrors::ClearError(RuntimeErrors::Code::MenuInit);StartUpdateCheck();StartFGPresetMonitor();
  Log("Menu ready: native Vulkan overlay, Insert toggles game UI; no secondary window");return true;
}
static void PollFallbackInput(){
  if(!initialized)return;
  static bool keyDown=false,escDown=false;
  const bool foreground=GetForegroundWindow()==game;
  const int key=Rt().menuKey.load();
  const bool emergencyPoll=!messageHook || (lastUserHandles.load(std::memory_order_relaxed)>=9500 && GetTickCount64()-lastToggleTick.load(std::memory_order_relaxed)>250ull);
  const bool down=foreground && emergencyPoll && (GetAsyncKeyState(key)&0x8000)!=0;
  // Emergency/fallback toggle: active only if WH_GETMESSAGE is unavailable or handles are critical.
  if(down && !keyDown && rendererAvailable)Toggle(!open);
  keyDown=down;
  if(!foreground){if(open)Toggle(false);escDown=false;return;}
  const bool esc=open && !captureMenuKey && emergencyPoll && (GetAsyncKeyState(VK_ESCAPE)&0x8000)!=0;
  if(esc && !escDown){
    if(!ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopupId))Toggle(false);
  }
  escDown=esc;
  if(!messageHook && captureMenuKey){
    for(int k=VK_BACK;k<256;++k)if(k!=key && (GetAsyncKeyState(k)&0x8000)){if(k!=VK_ESCAPE)SaveMenuKey(k);captureMenuKey=false;break;}
  }
  const int buttons[]={VK_LBUTTON,VK_RBUTTON,VK_MBUTTON,VK_XBUTTON1,VK_XBUTTON2};
  static bool pressed[5]{};
  const bool needButtonPoll=!messageHook || !mouseHooked.load(std::memory_order_relaxed);
  for(int i=0;i<5;++i){
    const bool current=open && needButtonPoll && (GetAsyncKeyState(buttons[i])&0x8000)!=0;
    if(current!=pressed[i])ImGui::GetIO().AddMouseButtonEvent(i,current);
    pressed[i]=current;
  }
}
bool MenuHasDrawing(){
  const auto nested=menu_input::nestedCallbacks.exchange(0,std::memory_order_relaxed);
  if(nested){RuntimeErrors::ReportError(RuntimeErrors::Code::MenuInputRecursion,"Nested WH_GETMESSAGE callbacks bypassed; host messages preserved",(int)nested);Log("UI-105: nested menu input callbacks bypassed=%u; game WndProc unchanged",nested);}
  PollFallbackInput();return open || showFPS;
}
void MenuResetUI(){
  MenuRendererAvailable(false);
  if(messageHook)UnhookWindowsHookEx(messageHook);
  messageHook=nullptr;menu_input::hook=nullptr;menu_input::target=nullptr;menu_input::handler=nullptr;
  if(ImGui::GetCurrentContext()){
    if(ImGui::GetIO().BackendPlatformUserData)ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
  }
  initialized=false;scaleChanged=true;
  std::lock_guard<std::mutex> lock(inputMutex);messageCount=0;
}
void MenuBuildUI(){
  StartUpdateCheck(); // Background request only when due; never waits for network.
  if(open && GetForegroundWindow()!=game)Toggle(false);
  if(open && !captureMenuKey && ImGui::IsKeyPressed(ImGuiKey_Escape,false) && !ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopupId))Toggle(false);
  std::array<Message,256> pending;size_t pendingCount=0;
  {std::lock_guard<std::mutex> lock(inputMutex);pendingCount=messageCount;std::copy_n(messages.begin(),pendingCount,pending.begin());messageCount=0;}
  static ImVec2 menuMouse{};static bool menuMouseReady=false;
  RECT client{};GetClientRect(game,&client);
  const float clientW=(float)(std::max)(1L,client.right-client.left),clientH=(float)(std::max)(1L,client.bottom-client.top);
  if(!open)menuMouseReady=false;
  else if(!menuMouseReady){menuMouse={std::floor(clientW/2),std::floor(clientH/2)};menuMouseReady=true;}
  if(clearInputsOnClose.exchange(false)){
    auto& io=ImGui::GetIO();
    io.ClearInputKeys();
    io.ClearInputMouse();
  }
  // Drain lock-free WH_MOUSE_LL deltas and events, or hook-free GetCursorPos fallback if WH_MOUSE_LL failed.
  if(open){
    auto& io=ImGui::GetIO();
    if(mouseHooked.load(std::memory_order_acquire)){
      const LONG dx=llMouseDx.exchange(0,std::memory_order_relaxed);
      const LONG dy=llMouseDy.exchange(0,std::memory_order_relaxed);
      if(dx || dy){
        menuMouse.x=std::clamp(menuMouse.x+(float)dx,0.f,clientW-1);
        menuMouse.y=std::clamp(menuMouse.y+(float)dy,0.f,clientH-1);
      }
      uint32_t tail=llTail.load(std::memory_order_relaxed);
      const uint32_t head=llHead.load(std::memory_order_acquire);
      while(tail!=head){
        const LlMouseEvent m=llRing[tail];
        tail=(tail+1u)&(kLlRingCap-1u);
        switch(m.id){
          case WM_LBUTTONDOWN: io.AddMouseButtonEvent(0,true); break;
          case WM_LBUTTONUP: io.AddMouseButtonEvent(0,false); break;
          case WM_RBUTTONDOWN: io.AddMouseButtonEvent(1,true); break;
          case WM_RBUTTONUP: io.AddMouseButtonEvent(1,false); break;
          case WM_MBUTTONDOWN: io.AddMouseButtonEvent(2,true); break;
          case WM_MBUTTONUP: io.AddMouseButtonEvent(2,false); break;
          case WM_XBUTTONDOWN: io.AddMouseButtonEvent(HIWORD(m.w)==1?3:4,true); break;
          case WM_XBUTTONUP: io.AddMouseButtonEvent(HIWORD(m.w)==1?3:4,false); break;
          case WM_MOUSEWHEEL: io.AddMouseWheelEvent(0.f,(float)(short)HIWORD(m.w)/120.f); break;
          case WM_MOUSEHWHEEL: io.AddMouseWheelEvent(-(float)(short)HIWORD(m.w)/120.f,0.f); break;
          default: break;
        }
      }
      llTail.store(tail,std::memory_order_release);
    }else if(GetForegroundWindow()==game){
      POINT center{(client.left+client.right)/2,(client.top+client.bottom)/2};
      POINT centerScreen=center,now{};
      if(ClientToScreen(game,&centerScreen) && GetCursorPos(&now)){
        const LONG dx=now.x-centerScreen.x,dy=now.y-centerScreen.y;
        if(dx || dy){
          menuMouse.x=std::clamp(menuMouse.x+(float)dx,0.f,clientW-1);
          menuMouse.y=std::clamp(menuMouse.y+(float)dy,0.f,clientH-1);
          originalSetCursorPos(centerScreen.x,centerScreen.y);
        }
      }
    }
    io.AddMousePosEvent(menuMouse.x,menuMouse.y);
  }else{
    ResetMouseTracking();
  }
  for(size_t i=0;i<pendingCount;++i){auto& m=pending[i];
    auto& io=ImGui::GetIO();
    switch(m.id){
      case WM_MOUSEMOVE: if(!mouseHooked.load(std::memory_order_relaxed))break; break;
      case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(0,true); break;
      case WM_LBUTTONUP: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(0,false); break;
      case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(1,true); break;
      case WM_RBUTTONUP: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(1,false); break;
      case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(2,true); break;
      case WM_MBUTTONUP: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(2,false); break;
      case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(HIWORD(m.w)==1?3:4,true); break;
      case WM_XBUTTONUP: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseButtonEvent(HIWORD(m.w)==1?3:4,false); break;
      case WM_MOUSEWHEEL: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseWheelEvent(0.f,(float)(short)HIWORD(m.w)/120.f); break;
      case WM_MOUSEHWHEEL: if(!mouseHooked.load(std::memory_order_relaxed))io.AddMouseWheelEvent(-(float)(short)HIWORD(m.w)/120.f,0.f); break;
      default: ImGui_ImplWin32_WndProcHandler(game,m.id,m.w,m.l); break;
    }
  }
  ApplyMenuScale();
  ImGui_ImplWin32_NewFrame();
  if(open)ImGui::GetIO().AddMousePosEvent(menuMouse.x,menuMouse.y);
  {static bool reported=false;if(!open)reported=false;else if(!reported){reported=true;Log("Menu cursor: own cursor at %.0f,%.0f in %.0fx%.0f (%s)",menuMouse.x,menuMouse.y,clientW,clientH,mouseHooked.load()?"WH_MOUSE_LL":"hook-free fallback");}}
  // Monitor Windows USER handle pressure (limit is 10000 per process) without touching handle tables every frame.
  {
    static ULONGLONG lastCheck=0;static DWORD highestMilestone=0;
    const ULONGLONG now=GetTickCount64();
    if(now-lastCheck>=5000ull){
      lastCheck=now;
      const DWORD uh=GetGuiResources(GetCurrentProcess(),GR_USEROBJECTS);
      lastUserHandles.store(uh,std::memory_order_relaxed);
      const DWORD m=uh>=9500?9500:uh>=8000?8000:uh>=5000?5000:uh>=2000?2000:0;
      if(m>highestMilestone){
        highestMilestone=m;
        Log("WARNING: Windows USER handles high (%lu/10000, gdiHandles=%lu)",uh,GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS));
      }
    }
  }
  ImGui::GetIO().MouseDrawCursor=false;ImGui::NewFrame();
  const bool fpsFresh=GetTickCount64()-lastSample.load()<2000;
  const float fpsReal=renderedFPS,fpsOutput=displayedFPS;
  if(showFPS){
    const int fsi=(std::clamp)(fpsScaleIndex,0,4);
    const float fs=kScaleSteps[fsi];
    ImGui::PushFont(fpsFonts[fsi]?fpsFonts[fsi]:fpsFonts[0]);
    char text[64]{};
    if(!fpsFresh)snprintf(text,sizeof(text),"-- FPS");
    else if(displayedValid && fpsOutput>fpsReal*1.15f && !Rt().fgUserOff)snprintf(text,sizeof(text),"%.0f / %.0f FPS",fpsReal,fpsOutput);
    else if(!displayedValid && generationActive && !Rt().fgUserOff)snprintf(text,sizeof(text),"%.0f / -- FPS",fpsReal);
    else snprintf(text,sizeof(text),"%.0f FPS",fpsReal);
    auto* draw=ImGui::GetForegroundDrawList();auto size=ImGui::CalcTextSize(text);
    const float padX=6*fs,padY=3*fs,round=8*fs;
    ImVec2 p{std::floor(ImGui::GetIO().DisplaySize.x-size.x-16*fs),std::floor(14*fs)};
    draw->AddRectFilled({p.x-padX,p.y-padY},{p.x+size.x+padX,p.y+size.y+padY},IM_COL32(5,10,17,195),round);
    draw->AddRect({p.x-padX,p.y-padY},{p.x+size.x+padX,p.y+size.y+padY},IM_COL32(90,180,240,85),round);
    draw->AddText({p.x+1,p.y+1},IM_COL32(0,0,0,230),text);draw->AddText(p,IM_COL32(240,245,250,255),text);ImGui::PopFont();
  }
  if(open){
    const float menuWidth=(std::min)(600*menuScale,ImGui::GetIO().DisplaySize.x-32);
    ImGui::SetNextWindowPos({std::floor((ImGui::GetIO().DisplaySize.x-menuWidth)/2),std::floor((ImGui::GetIO().DisplaySize.y-510*menuScale)/2)},ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints({menuWidth,0},{menuWidth,ImGui::GetIO().DisplaySize.y-32});
    ImGui::PushFont(titleFont);
    char title[160]{};
    const char* vrrSuffix=IsDisplayVrrActive()?"  |  VRR Active":"";
    if(!fpsFresh)snprintf(title,sizeof(title),"RDR2 Vulkan Frame Generation - %s%s###fgvkmenu",kModVersion,vrrSuffix);
    else if(displayedValid && fpsOutput>fpsReal*1.15f && !Rt().fgUserOff)snprintf(title,sizeof(title),"RDR2 Vulkan Frame Generation - %s  |  %.0f / %.0f FPS%s###fgvkmenu",kModVersion,fpsReal,fpsOutput,vrrSuffix);
    else if(!displayedValid && generationActive && !Rt().fgUserOff)snprintf(title,sizeof(title),"RDR2 Vulkan Frame Generation - %s  |  %.0f / -- FPS%s###fgvkmenu",kModVersion,fpsReal,vrrSuffix);
    else snprintf(title,sizeof(title),"RDR2 Vulkan Frame Generation - %s  |  %.0f FPS%s###fgvkmenu",kModVersion,fpsReal,vrrSuffix);
    bool visible=true;ImGui::Begin(title,&visible,ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopFont();
    ImGui::SetWindowFontScale(1.0f);
    // Changelog is its own page: the button at the top right swaps the whole menu body for it.
    static bool changelogPage=false;
    ImGui::PushFont(headingFont?headingFont:smallFont);ImGui::AlignTextToFramePadding();ImGui::TextDisabled("%s",GPUName());ImGui::PopFont();
    ImGui::PushFont(smallFont);
    {const char* pageLabel=changelogPage?"\xE2\x86\x90 Back###clpage":"Changelog###clpage";const float w=104*menuScale;const float dw=78*menuScale;const float gap=6*menuScale;
      ImGui::SameLine();ImGui::SetCursorPosX(ImGui::GetWindowWidth()-w-dw-gap-ImGui::GetStyle().WindowPadding.x);
      ImGui::PushStyleColor(ImGuiCol_Button,ImVec4{0,0,0,0});ImGui::PushStyleColor(ImGuiCol_ButtonHovered,HTMLColor(0x5865F2,110.0f/255));
      ImGui::PushStyleColor(ImGuiCol_Border,HTMLColor(0x5865F2,160.0f/255));ImGui::PushStyleColor(ImGuiCol_Text,HTMLColor(0xB9C0FF));
      ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,6*menuScale);
      if(ImGui::Button("Discord###discordbtn",{dw,0}))OpenDiscordInvite();
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Join our Discord server for support, updates, and nvngx_dlssnr.dll.");
      ImGui::PopStyleVar(2);ImGui::PopStyleColor(4);
      ImGui::SameLine(0,gap);
      ImGui::PushStyleColor(ImGuiCol_Button,changelogPage?HTMLColor(0x1c4466):ImVec4{0,0,0,0});ImGui::PushStyleColor(ImGuiCol_ButtonHovered,HTMLColor(0x24557f));
      ImGui::PushStyleColor(ImGuiCol_Border,HTMLColor(0x6bccff,110.0f/255));ImGui::PushStyleColor(ImGuiCol_Text,HTMLColor(0x9fdcff));
      ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,6*menuScale);
      if(ImGui::Button(pageLabel,{w,0}))changelogPage=!changelogPage;
      ImGui::PopStyleVar(2);ImGui::PopStyleColor(4);}
    ImGui::PopFont();
    ImGui::Separator();
    if(changelogPage){
      const auto log=GetChangelog();
      ImGui::Spacing();
      ImGui::PushFont(smallFont);ImGui::TextColored(HTMLColor(0x6bccff),"CHANGELOG");ImGui::PopFont();ImGui::Separator();ImGui::Spacing();
      // One card per release: the newest is gold, the one before it is the same card in quieter colors.
      auto releaseCard=[&](const char* id,const char* version,const char* tag,const std::vector<std::string>* lines,const char* status,bool newest){
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{14*menuScale,12*menuScale});
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,8*menuScale);
        ImGui::PushStyleColor(ImGuiCol_ChildBg,newest?HTMLColor(0x1a1712):HTMLColor(0x141820));
        ImGui::BeginChild(id,{0,0},ImGuiChildFlags_AlwaysUseWindowPadding|ImGuiChildFlags_AutoResizeY);
        if(version && version[0]){
          ImGui::PushFont(titleFont);ImGui::TextColored(newest?HTMLColor(0xffe199):HTMLColor(0xc9d6e3),"%s",version);ImGui::PopFont();
          ImGui::SameLine(0,10*menuScale);ImGui::PushFont(smallFont);
          ImGui::TextColored(newest?HTMLColor(0xcdbb91):HTMLColor(0x8a9aab),"\xC2\xB7 %s%s",tag,strcmp(version,kModVersion)==0?" \xC2\xB7 installed":"");
          ImGui::PopFont();ImGui::Spacing();
        }
        ImGui::PushFont(smallFont);
        if(lines){
          if(!newest)ImGui::PushStyleColor(ImGuiCol_Text,HTMLColor(0xb4c0cc));
          ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{8*menuScale,7*menuScale});
          ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+(std::max)(240.f*menuScale,ImGui::GetContentRegionAvail().x-4*menuScale));
          for(const auto& line:*lines){ImGui::Bullet();ImGui::TextUnformatted(line.c_str());}
          ImGui::PopTextWrapPos();ImGui::PopStyleVar();
          if(!newest)ImGui::PopStyleColor();
        }else ImGui::TextDisabled("%s",status);
        ImGui::PopFont();
        ImGui::EndChild();
        {auto mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();ImGui::GetWindowDrawList()->AddRectFilled(mn,{mn.x+3,mx.y},newest?IM_COL32(237,191,83,255):IM_COL32(110,130,150,255),2);}
        ImGui::PopStyleColor();ImGui::PopStyleVar(2);
        ImGui::Spacing();
      };
      const bool known=log.state==ChangelogState::Ready || log.state==ChangelogState::Empty;
      releaseCard("ChangelogLatest",known?log.version:"","Latest on Nexus Mods",log.state==ChangelogState::Ready?&log.lines:nullptr,
        log.state==ChangelogState::Empty?"No changelog was published for this release.":log.state==ChangelogState::Unavailable?"Changelog could not be loaded from Nexus Mods.":"Loading changelog from Nexus Mods...",true);
      if(known && log.prevVersion[0])releaseCard("ChangelogPrevious",log.prevVersion,"Previous release",&log.prevLines,"",false);
      ImGui::PushFont(captionFont);ImGui::TextDisabled("From the newest release on Nexus Mods.");
      ImGui::SameLine();ImGui::SetCursorPosX(ImGui::GetWindowWidth()-ImGui::CalcTextSize("made by mor3a").x-16*menuScale);ImGui::TextDisabled("made by mor3a");
      ImGui::PopFont();
      ImGui::End();if(!visible)Toggle(false);
    }else{
    if(GetUpdateState()==UpdateState::Available || (Cfg().developerMenuTest && devForceUpdate)){
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{12*menuScale,6*menuScale});
      ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,8*menuScale);
      ImGui::PushStyleColor(ImGuiCol_ChildBg,HTMLColor(0x211c12));
      ImGui::BeginChild("UpdateNotice",{0,40*menuScale},ImGuiChildFlags_AlwaysUseWindowPadding);
      auto screen=ImGui::GetWindowPos();auto extent=ImGui::GetWindowSize();
      ImGui::GetWindowDrawList()->AddRectFilledMultiColor(screen,{screen.x+extent.x,screen.y+extent.y},IM_COL32(57,45,18,136),IM_COL32(33,28,18,102),IM_COL32(33,28,18,102),IM_COL32(57,45,18,136));
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{8*menuScale,5*menuScale});
      ImGui::PushFont(titleFont);ImGui::AlignTextToFramePadding();ImGui::TextColored(HTMLColor(0xffe199),"Update available");ImGui::PopFont();
      ImGui::SameLine(0,10*menuScale);
      ImGui::PushFont(smallFont);ImGui::TextColored(HTMLColor(0xcdbb91),"%s \xC2\xB7 Nexus Mods",LatestUpdateVersion()[0]?LatestUpdateVersion():"9.99 (test)");ImGui::PopFont();
      ImGui::SameLine();ImGui::SetCursorPosX(extent.x-130*menuScale);
      ImGui::PushFont(smallFont);ImGui::PushStyleColor(ImGuiCol_Button,{0,0,0,0});
      ImGui::PushStyleColor(ImGuiCol_Border,HTMLColor(0xbd954f,102.0f/255));ImGui::PushStyleColor(ImGuiCol_Text,HTMLColor(0xf3ce7b));
      ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);
      ImGui::BeginDisabled(UpdateBrowserOpening());if(ImGui::Button("View update \xE2\x86\x97",{118*menuScale,28*menuScale}))OpenUpdateDownload(Cfg().developerMenuTest && devForceUpdate);ImGui::EndDisabled();
      ImGui::PopStyleVar();ImGui::PopStyleColor(3);ImGui::PopFont();
      ImGui::PopStyleVar();
      ImGui::EndChild();
      {auto mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();ImGui::GetWindowDrawList()->AddRectFilled(mn,{mn.x+3,mx.y},IM_COL32(237,191,83,255),2);}
      ImGui::PopStyleColor();ImGui::PopStyleVar(2);
      if(UpdateBrowserFailed())SmallNote("Could not open browser");
    }
    auto errors=RuntimeErrors::SnapshotErrors();
    if(Cfg().developerMenuTest)errors=simulatedErrors.Merge(errors);
    for(size_t i=0;i<errors.count;++i){const auto& error=errors.entries[i];
      if(error.code==RuntimeErrors::Code::CursorHook){
        ImGui::PushFont(smallFont);
        ImGui::TextColored({.91f,.78f,.48f,1},"%s: optional cursor routing unavailable",error.id);
        if(ImGui::IsItemHovered()){ImGui::BeginTooltip();ImGui::TextWrapped("%s (Windows %d). Frame generation is independent.",error.detail.data(),error.native);ImGui::EndTooltip();}
        ImGui::PopFont();continue;
      }
      ImGui::PushID((int)error.code);
      ImGui::PushStyleColor(ImGuiCol_ChildBg,HTMLColor(0x2b161a));
      ImGui::PushStyleColor(ImGuiCol_Border,HTMLColor(0xd75d68,136.0f/255));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{12*menuScale,8*menuScale});
      ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,8*menuScale);
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{8*menuScale,4*menuScale});
      ImGui::BeginChild("ErrorCard",{0,0},ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY);
      ImGui::PopStyleVar(3);
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{8*menuScale,4*menuScale});
      if(boldFont)ImGui::PushFont(boldFont);
      ImGui::TextColored({1,.57f,.61f,1},"\xE2\x9A\xA0  %s",error.title);
      if(boldFont)ImGui::PopFont();
      ImGui::PushFont(smallFont);
      ImGui::SameLine();ImGui::SetCursorPosX(ImGui::GetWindowWidth()-ImGui::CalcTextSize(error.id).x-30*menuScale);
      ImGui::PushStyleColor(ImGuiCol_Button,ImVec4{.65f,.21f,.27f,.35f});
      ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);
      ImGui::SmallButton(error.id);ImGui::PopStyleVar();ImGui::PopStyleColor();ImGui::PopFont();
      ImGui::TextWrapped("%s",ErrorDescription(error.code));
      ImGui::PushFont(smallFont);
      if(ImGui::TreeNode("Error details and next steps")){
        ImGui::PushTextWrapPos(0);ImGui::TextColored(HTMLColor(0xd4a5aa),"%s",RuntimeErrors::AffectsGeneration(error.code)?"Check generation status and details below.":"This affects the menu; frame generation is managed independently.");ImGui::PopTextWrapPos();
        ImGui::TextWrapped("%s",error.action);
        ImGui::TextWrapped("%s",error.detail.data());
        ImGui::Text("Native result: %d | Occurrences: %llu",error.native,(unsigned long long)error.count);
        ImGui::TextWrapped("Include RDR2VulkanFG.log in your report.");ImGui::TreePop();
      }
      ImGui::PopFont();ImGui::EndChild();ImGui::PopStyleVar();ImGui::PopStyleColor(2);ImGui::PopID();
    }
    bool generationError=false;for(size_t i=0;i<errors.count;++i)generationError|=RuntimeErrors::AffectsGeneration(errors.entries[i].code);
    const auto fg=GetFGSnapshot();const auto warnings=RuntimeErrors::GetWarnings() | (Cfg().developerMenuTest && devVramWarning?1u:0u) | (Cfg().developerMenuTest && devTelemetryWarning?2u:0u);
    const DWORD curUserHandles=lastUserHandles.load(std::memory_order_relaxed);
    ImGui::PushFont(captionFont);ImGui::PushTextWrapPos(0);
    if(curUserHandles>=8000)ImGui::TextColored({1.f,.68f,.30f,1},"Windows USER handles high (%lu/10000) - fallback input active.",curUserHandles);
    if(warnings & (uint32_t)RuntimeErrors::Warning::VRAM)ImGui::TextColored({.91f,.78f,.48f,1},"VRAM budget exceeded. Consider reducing GPU memory usage.");
    if(warnings & (uint32_t)RuntimeErrors::Warning::Telemetry)ImGui::TextColored({.91f,.78f,.48f,1},"Displayed FPS measurement unavailable. See Details and log.");
    ImGui::PopTextWrapPos();ImGui::PopFont();
    auto pendingRequest=request.load();auto r=pendingRequest?(pendingRequest&127):runtime.load();bool enabled=(r&1)==0;int mode=int(r>>1)-1;
    ImGui::PushFont(smallFont);ImGui::TextColored(HTMLColor(0x6bccff),"GENERATION");ImGui::PopFont();ImGui::Separator();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{14*menuScale,12*menuScale});
      ImGui::BeginChild("GenerationCard",{0,0},ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY);
      ImGui::PopStyleVar();
    if(ImGui::Checkbox("Enable frame generation",&enabled))request=0x100|((mode+1)<<1)|(enabled?0:1);
    {bool pauseOnFocus=PauseOnFocusLoss();
      if(ImGui::Checkbox("Pause when the game loses focus",&pauseOnFocus))SetPauseOnFocusLoss(pauseOnFocus);
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Stops generation while another window is in front.\nIt resumes when you return to the game. Applies live.");}
    const char* stateText=!enabled?"OFF":generationError?"ERROR":Cfg().provider!=FGProvider::DLSSG?(generationActive?(displayedValid?"GENERATING":"MEASUREMENT UNAVAILABLE"):"WAITING"):
      fg.state==FGState::Generating?"GENERATING":fg.state==FGState::Error?"ERROR":fg.state==FGState::EnabledUnmeasured?(fg.measuredRatio>=.99f?"ENABLED - NO GAIN MEASURED":(warnings&(unsigned)RuntimeErrors::Warning::Telemetry)?"MEASUREMENT UNAVAILABLE":"MEASURING"):"WAITING";
    if(ActiveProvider()==FGProvider::XeSS && enabled && !generationError)stateText=generationActive.load()?(ratio.load()>1.f?"GENERATING":status.load()?XeSSResultName((int32_t)status.load()):"ENABLED - NATIVE FRAME"):"WAITING FOR INPUTS";
    ImGui::PushFont(captionFont);
    const float statusX=ImGui::GetWindowWidth()-ImGui::CalcTextSize(stateText).x-14*menuScale;
    if(statusX>ImGui::GetItemRectMax().x-ImGui::GetWindowPos().x+12*menuScale){ImGui::SameLine();ImGui::SetCursorPosX(statusX);}
    ImGui::TextColored(!enabled?ImVec4{.7f,.77f,.85f,1}:generationError?ImVec4{1,.62f,.35f,1}:(stateText[0]=='G'?ImVec4{.4f,.87f,.59f,1}:ImVec4{.91f,.78f,.48f,1}),"%s",stateText);
    ImGui::PopFont();
    const bool xess=ActiveProvider()==FGProvider::XeSS,bridge=ActiveProvider()==FGProvider::DLSSGBridge;
    if(xess && enabled && !generationError && !generationActive.load())
      SmallNote("Waiting for 3D gameplay / DLSS inputs (enable DLSS or FSR 2 in RDR2 settings if already in-game).");
    const char* providers[]={"DLSS-G","XeSS FG","FSR FG","ANR FG","Off"};
    const bool fsr=IsNativeFsr(ActiveProvider()),anr=IsNativeAnr(ActiveProvider()),legacy=ActiveProvider()==FGProvider::DLSSG;
    static bool useDlssgBridge=!Cfg().nativeDLSSGBackend;
    const bool wantNativeDLSSG=!useDlssgBridge && !Cfg().experimentalRTX20 && !IsRtx30Graphics();
    auto providerAt=[&](int index){return index==1?FGProvider::XeSS:index==2?FGProvider::FSR3:index==3?FGProvider::ANR:(wantNativeDLSSG?FGProvider::DLSSG:FGProvider::DLSSGBridge);};
    const int currentProvider=xess?1:fsr?2:anr?3:0;int selection=!enabled?4:nextProvider;
    // Native DLSS-G, native FSR FG, and native ANR FG own the game's Vulkan device from startup.
    if(nextProvider==1 && !OnlyAmdGraphics() && !IsGtxGraphics()){
      static bool tensorEnabled=Cfg().xessTensorCores;
      if(ImGui::Checkbox("XeFG Tensor Cores (NVIDIA RTX)",&tensorEnabled))
        SaveStabilityOption("XeSSTensorCores",tensorEnabled);
      if(tensorEnabled!=Cfg().xessTensorCores)SmallNote("Restart the game to apply XeFG Tensor Cores.");
    }
    if(nextProvider==0 && !OnlyAmdGraphics() && !IsGtxGraphics() && !Cfg().experimentalRTX20 && !IsRtx30Graphics()){
      if(ImGui::Checkbox("Use DX12 Bridge for DLSS-G",&useDlssgBridge)){
        SaveDLSSGBackend(!useDlssgBridge);
        SaveNextProvider(useDlssgBridge?FGProvider::DLSSGBridge:FGProvider::DLSSG);
      }
      if(ImGui::IsItemHovered())ImGui::SetTooltip(
        "Off (Default - Native Vulkan): Best stability and lowest latency; runs DLSS-G natively in Vulkan.\n"
        "On (DX12 Bridge): Routes DLSS-G through the DX12 bridge. Useful for live switching with XeSS FG\n"
        "or if Native Vulkan DLSS-G has compatibility issues on your setup.\n"
        "Requires a game restart to apply.");
      if(useDlssgBridge==Cfg().nativeDLSSGBackend)SmallNote("Restart the game to switch between Native Vulkan and DX12 Bridge.");
    }
    ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
    if(ImGui::Combo("Provider",&selection,providers,5)){
      if(selection==4)request=0x100|((mode+1)<<1)|1;
      else{nextProvider=selection;SaveNextProvider(providerAt(selection));
        if(selection==currentProvider)request=0x100|((mode+1)<<1);
        // Hot switch inside the DX12 bridge only when DLSS-G also runs via the bridge cleanly.
        else if(IsDX12Bridge(ActiveProvider()) && selection<2 && !(selection==0 && (wantNativeDLSSG || NgxStandinActive()))){request=0x100|((mode+1)<<1);RequestBridgeRestart(providerAt(selection),ReadDLSSGPreset());}}
    }
    if(ImGui::IsItemHovered())ImGui::SetTooltip("DLSS-G: NVIDIA RTX.\nXeSS FG: any GPU, DX12 bridge.\nFSR FG: AMD FidelityFX FG, native Vulkan, any GPU (2x).\nANR FG: Apex Neural Rendering FG, native Vulkan, AMD & NVIDIA.");
    const bool providerNeedsGameRestart=nextProvider!=currentProvider && (legacy || fsr || anr || nextProvider==2 || nextProvider==3 || (nextProvider==0 && (wantNativeDLSSG || NgxStandinActive())));
    ImGui::PushFont(smallFont);
    if(nextProvider!=currentProvider){ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1,.76f,.3f,1));ImGui::TextWrapped(providerNeedsGameRestart?"Restart game to apply %s":BridgeRestartPending()?"Switching to %s...":"Restart FG below to apply %s",providers[nextProvider]);ImGui::PopStyleColor();}
    ImGui::PopFont();
    // The upscaler in use for this session: FSR takes the DLSS slot, so the DLSS preset is hidden.
    const bool fsrSession=LiveGameUpscaler()==GameUpscaler::FSR || NgxStandinActive();
    if(!fsrSession){
      const auto sr=GetSrPresetStatus();
      const int srValues[]={0,10,11,12,13};
      const char* srChoices[]={"Game default","Preset J","Preset K","Preset L","Preset M"};
      int srIndex=0;for(int i=0;i<5;++i)if(srValues[i]==int(sr.requested))srIndex=i;
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      if(ImGui::Combo("DLSS preset",&srIndex,srChoices,5)){SaveDLSSPreset(srValues[srIndex]);RequestSrPreset(unsigned(srValues[srIndex]));}
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Applies live. The DLSS image rebuilds its history for a moment.");
      if(sr.failed){ImGui::PushFont(smallFont);ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));ImGui::TextWrapped("Preset change failed; the previous preset stays active.");ImGui::PopStyleColor();ImGui::PopFont();}
      {
        // Read on the preset monitor thread (NVAPI every 2 s, driver profile once); the menu only copies it.
        const auto active=GetFGPresetSnapshot();char letter[16]{};
        ImGui::PushFont(smallFont);
        if(active.srOverride){
          FGPresetName(active.srReported?active.srPreset:active.srOverridePreset,letter,sizeof(letter));
          ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));
          ImGui::TextWrapped("Active DLSS preset: %s (NVIDIA App override)",letter);ImGui::PopStyleColor();
          if(ImGui::IsItemHovered())ImGui::SetTooltip("The NVIDIA App's DLSS Override - Model presets is on for this game and overrides the mod's choice. Set it to Use the 3D application setting to let this menu control it.");
        }else if(active.srReported){
          FGPresetName(active.srPreset,letter,sizeof(letter));
          ImGui::TextDisabled("Active DLSS preset: %s (driver)",letter);
        }else if(sr.active && sr.requested){
          FGPresetName(sr.applied,letter,sizeof(letter));
          ImGui::TextDisabled("Active DLSS preset: %s (sent by the mod)",letter);
        }else ImGui::TextDisabled(sr.requested?"Active DLSS preset: waiting for DLSS":"Active DLSS preset: game default");
        ImGui::PopFont();
      }
    }
    {
      static const int sessionScale=ReadResolutionScale();
      int scaleChoice=LiveResolutionScale();
      const char* dlssScales[]={"Game default","DLAA (100%)","Ultra Quality (77%)","Quality (67%)","Balanced (58%)","Performance (50%)","Ultra Performance (33%)"};
      const char* fsrScales[]={"Game default","FSRAA (100%)","Ultra Quality (77%)","Quality (67%)","Balanced (58%)","Performance (50%)","Ultra Performance (33%)"};
      const char** scaleItems=fsrSession?fsrScales:dlssScales;
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      if(ImGui::Combo("Resolution scale",&scaleChoice,scaleItems,7))SaveResolutionScale(scaleChoice);
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Overrides internal render resolution for both DLSS (DLAA) and FSR (FSRAA).");
      if(scaleChoice!=sessionScale){
        ImGui::PushFont(smallFont);ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));
        ImGui::TextWrapped("Re-apply DLSS/FSR quality in RDR2 graphics settings (or restart) to apply.");
        ImGui::PopStyleColor();ImGui::PopFont();
      }
    }
    {
      // FSR: the game keeps its DLSS setting and the mod records the FidelityFX upscaler in its place.
      // Applies live: the next DLSS evaluate runs the chosen upscaler with a history reset.
      int upscaler=int(LiveGameUpscaler());
      const char* upscalers[]={"Auto","DLSS","FSR (latest FSR)"};
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      ImGui::BeginDisabled(NgxStandinActive());
      if(ImGui::Combo("Game upscaler",&upscaler,upscalers,3))SaveGameUpscaler(GameUpscaler(upscaler));
      ImGui::EndDisabled();
      if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip(OnlyAmdGraphics()?"On AMD GPUs, enable AMD FSR 2 in RDR2's graphics settings (upgraded live to FSR 3.1 / 4) to feed frame generation.":NgxStandinActive()?"This PC has no NVIDIA DLSS; FSR always runs in the DLSS slot.":"Applies live. Keep DLSS on in the game menu; with FSR the game's DLSS quality setting outputs FSR.\nFSR runs FSR 4 where the GPU supports it, else FSR 3.1. Auto = the game's own choice.");
      if(fsrSession){
        // FSR 3 and newer only, as offered by AMD's SDK for this GPU. Applies live.
        char requested[32]{};FfxUpscaleRequestedVersion(requested,sizeof(requested));
        const size_t count=(std::min)(FfxUpscaleVersionCount(),size_t(8));
        char names[8][32]{};char labels[9][48]{};const char* items[9]{};
        snprintf(labels[0],sizeof(labels[0]),"Best available");items[0]=labels[0];
        int current=0,shown=1;int source[9]{-1,-1,-1,-1,-1,-1,-1,-1,-1};
        for(size_t i=0;i<count;++i)if(FfxUpscaleVersionName(i,names[i],sizeof(names[i]))){
          snprintf(labels[shown],sizeof(labels[shown]),"FSR %s",names[i]);items[shown]=labels[shown];source[shown]=int(i);
          if(requested[0] && strcmp(requested,names[i])==0)current=shown;
          ++shown;
        }
        if(requested[0] && current==0 && shown<9){snprintf(labels[shown],sizeof(labels[shown]),"FSR %s (not offered)",requested);items[shown]=labels[shown];current=shown++;}
        ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
        if(ImGui::Combo("FSR version",&current,items,shown)){
          if(current==0)FfxUpscaleRequestVersion("");
          else if(source[current]>=0)FfxUpscaleRequestVersion(names[source[current]]);
        }
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Applies live; FSR rebuilds its history for a moment.\nOnly FSR 3 and newer are listed, as AMD's SDK offers them for this GPU.\nFSR 4 shows up on GPUs that AMD supports for it.");
        ImGui::PushFont(smallFont);
        if(count==0)ImGui::TextDisabled("FSR versions appear once DLSS or AMD FSR 2 is running.");
        else if(FfxUpscaleFellBack()){ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));ImGui::TextWrapped("The chosen version could not start; %s runs instead.",FfxUpscaleActiveName());ImGui::PopStyleColor();}
        ImGui::PopFont();
      }
    }
    if((legacy || bridge) && nextProvider==currentProvider && enabled){
      static PresetSelection presetSelection(ReadDLSSGPreset());
      presetSelection.Applied(Rt().appliedPreset.load());
      int requestedPreset=presetSelection.Saved();
      const char* presetChoices[]={"NVIDIA profile / default","Preset A (Quality)","Preset B","Preset C (Fast / Lite)"};
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      if(ImGui::Combo("Preset",&requestedPreset,presetChoices,4)){SaveDLSSGPreset(requestedPreset);presetSelection.Save(requestedPreset);}
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Preset A gives the cleanest foliage, wires and screen edges.\nPreset C (FG Lite) trades foliage/edge quality for lower GPU overhead.");
      if(presetSelection.Pending()){ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));ImGui::TextWrapped(TuringUnlock040LoadedPreset()>=0?"Preset saved. Restart the game to apply this preset.":"Preset saved. Restart FG below to apply; confirm effective preset in the feedback below.");ImGui::PopStyleColor();}
    }
    const int modeCount=fsr?1:int((std::min)(xess?3u:IsDX12Bridge(Cfg().provider)?32u:5u,(std::max)(1u,maximum.load())));
    mode=(std::max)(0,(std::min)(mode,modeCount-1));
    const bool canDynamic=(legacy || bridge)?(Rt().dynamicMfgSupported.load() || (legacy && modeCount>=2)):(!fsr && modeCount>=2);
    if(fsr && dynamicFGSetting){dynamicFGSetting=false;SaveDynamicFG(false);}
    ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
    char selectedMode[48]{};
    if(dynamicFGSetting && canDynamic)snprintf(selectedMode,sizeof(selectedMode),"Dynamic");
    else snprintf(selectedMode,sizeof(selectedMode),xess&&mode>0?"%dx (Experimental)":"%dx",mode+2);
    ImGui::BeginDisabled(fsr);
    if(ImGui::BeginCombo("Multiplier",selectedMode)){
      if(canDynamic){
        if(ImGui::Selectable("Dynamic",dynamicFGSetting)){dynamicFGSetting=true;SaveDynamicFG(true);}
        if(dynamicFGSetting)ImGui::SetItemDefaultFocus();
      }
      for(int i=0;i<modeCount;++i){
        char label[32]{};snprintf(label,sizeof(label),xess&&i>0?"%dx (Experimental)":"%dx",i+2);
        const bool isSel=!(dynamicFGSetting && canDynamic) && mode==i;
        if(ImGui::Selectable(label,isSel)){dynamicFGSetting=false;SaveDynamicFG(false);mode=i;request=0x100|((mode+1)<<1)|(enabled?0:1);}
        if(isSel)ImGui::SetItemDefaultFocus();
      }
      ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)){
      if(fsr)ImGui::SetTooltip("AMD FidelityFX FSR FG in Vulkan supports 2x only (fixed by FFX SDK).\nDynamic multiplier is available on DLSSG Bridge, XeSS FG, and ANR FG.");
      else if(bridge && !Rt().dynamicMfgSupported.load())ImGui::SetTooltip("Hardware Dynamic MFG requires MFG-Unlocker v1.7.1 eDynamic support on DLSSG Bridge (D3D12).\nFixed 2x-%ux runs cleanly.",modeCount+1);
      else if(legacy && !Rt().dynamicMfgSupported.load())ImGui::SetTooltip("Dynamic multiplier (2x-%ux) powered by MFG-Unlocker dynamic controller on Native Vulkan DLSS-G.",modeCount+1);
      else if(legacy || bridge)ImGui::SetTooltip("Hardware Dynamic MFG unlocked via MFG-Unlocker v1.7.1 (NVIDIA SL eDynamic).");
      else if(xess || anr)ImGui::SetTooltip("Dynamic multiplier powered by MFG-Unlocker v1.7.1 XeMFG dynamic controller.");
    }
    if(dynamicFGSetting && canDynamic){
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      if(ImGui::SliderInt("Dynamic target FPS",&dynamicTargetSetting,0,360,"%d")){
        if(dynamicTargetSetting>0 && dynamicTargetSetting<30)dynamicTargetSetting=30;
        SaveDynamicTargetFPS((uint32_t)dynamicTargetSetting);
      }
      if(dynamicTargetSetting==0){
        const uint32_t hz=EffectiveRefreshRateHz();
        if(vrrModeSetting)ImGui::SameLine(),ImGui::TextDisabled("Auto VRR (%u FPS)",VrrSafeOutputCapHz(hz));
        else ImGui::SameLine(),ImGui::TextDisabled("Auto (%u Hz)",hz);
      }
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Target output FPS handled internally by Dynamic FG (0 = match monitor refresh rate).");
    }
    if(IsDX12Bridge(ActiveProvider())){
      const bool pending=BridgeRestartPending();ImGui::BeginDisabled(pending || providerNeedsGameRestart);
      if(ImGui::Button(pending?"Restarting FG...":"Restart FG / Apply changes")){
        const auto selected=nextProvider==1?FGProvider::XeSS:FGProvider::DLSSGBridge;
        if(nextProvider!=currentProvider)request=0x100|((mode+1)<<1);
        RequestBridgeRestart(selected,ReadDLSSGPreset());
      }
      ImGui::EndDisabled();
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Rebuilds the FG context and presentation through the game's normal swapchain recovery.\nApplies saved provider/preset settings. Brief recovery is expected; GPU/driver failures may require restarting the game.");
    }
    if(legacy){
      const bool pending=NativeRestartPending();ImGui::BeginDisabled(pending || providerNeedsGameRestart);
      if(ImGui::Button(pending?"Restarting FG...":"Restart FG / Apply changes"))RequestNativeRestart(unsigned(ReadDLSSGPreset()));
      ImGui::EndDisabled();
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Resets Native DLSS-G resources and applies the saved preset.\nA brief pause is expected. Provider changes require restarting the game.");
    }
    if(anr){
      const bool pending=AnrRestartPending();ImGui::BeginDisabled(pending || providerNeedsGameRestart);
      if(ImGui::Button(pending?"Restarting FG...":"Restart FG / Apply changes"))RequestAnrRestart();
      ImGui::EndDisabled();
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Rebuilds ANR FG resources and resets frame history.\nA brief pause is expected. Provider changes require restarting the game.");
    }
    if(fsr){
      const bool pending=FsrRestartPending();ImGui::BeginDisabled(pending || providerNeedsGameRestart);
      if(ImGui::Button(pending?"Restarting FG...":"Restart FG / Apply changes"))RequestFsrRestart();
      ImGui::EndDisabled();
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Rebuilds the FSR FG interpolation context and resets frame history.\nA brief pause is expected. Provider changes require restarting the game.");
    }
    if((legacy || bridge) && nextProvider==currentProvider && enabled){
      if(ImGui::TreeNode("Advanced FG options")){
        float threshold=Rt().depthSeparation.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(160*menuScale);
        if(ImGui::SliderFloat("Depth separation (Experimental)",&threshold,1.f,80.f,"%.1f",ImGuiSliderFlags_Logarithmic))Rt().depthSeparation=threshold;
        if(ImGui::IsItemDeactivatedAfterEdit())SaveDepthSeparation(threshold);
        if(ImGui::IsItemHovered())ImGui::SetTooltip("NVIDIA's linear-depth separation heuristic. Smaller values distinguish closer depth surfaces.\nMod default: 10. NVIDIA default: 40. Applies to the next FG inputs.");
        static bool menuDetection=ReadFullscreenMenuDetection();
        if(ImGui::Checkbox("Pause FG on detected fullscreen menus",&menuDetection))SaveExperimentSetting("FullscreenMenuDetection",menuDetection?"1":"0");
        if(ImGui::IsItemHovered())ImGui::SetTooltip("NVIDIA Streamline's fullscreen-menu detector. Off by default because it can false-positive in very dark scenes/caves and dark cutscene transitions; the mod already pauses FG in menus when DLSS-SR stops. Press Restart FG to apply.");
        static bool hudProtection=ReadStabilityOption("NativeHUDProtection",true);
        if(ImGui::Checkbox("DLSS-G HUD protection (HUD-less)",&hudProtection))SaveStabilityOption("NativeHUDProtection",hudProtection);
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Sends a pre-HUD snapshot to DLSS-G to keep HUD sharp.\nDisable if screen corners or parts of the image look stuck at base FPS (requires game restart).");
        if(hudProtection!=Cfg().nativeHudProtection)SmallNote("Restart the game to apply the HUD protection setting.");
        float mvecTest=MvecTestScale();
        ImGui::SetNextItemWidth(160*menuScale);
        if(ImGui::SliderFloat("Motion scale test",&mvecTest,.25f,3.f,"%.2f"))SetMvecTestScale(mvecTest);
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Diagnostic. Changes only the motion strength sent to frame generation. Applies live.\nNormal value: 1.00.");
        bool pacing=Rt().presentPacing;
        if(ImGui::Checkbox("Frame pacing for 3x and above",&pacing)){Rt().presentPacing=pacing;SaveExperimentSetting("PresentPacing",pacing?"1":"0");}
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Waits for GPU frame work before PresentStart on Native DLSS-G.\nRecommended ON on laptops/GPU-bound systems to smooth 2x/3x/4x pacing. Applies live.");
        static int cameraChoice=Cfg().cameraSource==CameraSource::Derived?1:0;
        const char* cameraChoices[]={"Neutral","Derived (Experimental)"};
        ImGui::SetNextItemWidth(160*menuScale);
        if(ImGui::Combo("Camera source",&cameraChoice,cameraChoices,2))SaveExperimentSetting("CameraSource",cameraChoice?"Derived":"Neutral");
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Derived measures the camera from depth and motion vectors, including FOV.\nNeutral sends nominal camera data and relies on motion vectors only.");
        if((cameraChoice==1)!=(Cfg().cameraSource==CameraSource::Derived))SmallNote("Restart the game to apply the camera source.");
        if(Cfg().cameraSource==CameraSource::Derived){
          int matrixMode=CameraMatrixMode();const char* matrixChoices[]={"Off (identity)","Measured","Measured, swapped"};
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::Combo("Camera matrix",&matrixMode,matrixChoices,3))SetCameraMatrixMode(matrixMode);
          if(ImGui::IsItemHovered())ImGui::SetTooltip("Compare the same camera turn with each option. Applies live.");
        }
        ImGui::TreePop();
      }
    }
    ImGui::EndChild();
    if(!OnlyAmdGraphics() && !IsGtxGraphics() && !SimulateAmd()){
      ImGui::Spacing();ImGui::PushFont(smallFont);ImGui::TextColored(HTMLColor(0x6bccff),"DLSS 5 (NEURAL RENDERING)");ImGui::PopFont();ImGui::Separator();
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{14*menuScale,12*menuScale});
      ImGui::BeginChild("Dlss5Card",{0,0},ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY);
      ImGui::PopStyleVar();
      DlssNrSettings nr=LiveDlssNrSettings();
      const DlssNrStatus nrStatus=GetDlssNrStatus();
      const bool dlss5Missing=!DlssNrDllPresent() || nrStatus.state==DlssNrState::DllMissing || nrStatus.state==DlssNrState::BridgeMissing;
      bool nrChanged=false;
      bool nrCheckVal=dlss5Missing?false:nr.enabled;
      ImGui::BeginDisabled(dlss5Missing);
      if(ImGui::Checkbox("Enable DLSS 5 (Neural Rendering)",&nrCheckVal)){nr.enabled=nrCheckVal;nrChanged=true;}
      ImGui::EndDisabled();
      if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)){
        if(dlss5Missing)ImGui::SetTooltip("DLSS 5 requires nvngx_dlssnr.dll (not found).\nYou can download it from our Discord server (click the Discord button at the top right)\nand place it in RDR2VulkanFG\\DLSSNR\\ or the game folder.");
        else ImGui::SetTooltip("Runs NVIDIA DLSS 5 (DLSS-NR) neural rendering on RTX GPUs.\nRequires nvngx_dlssnr.dll inside RDR2VulkanFG\\DLSSNR\\ or the game folder.");
      }
      if(nr.enabled && nr.beforeAfterMode && !dlss5Missing){
        const bool bypassed=Rt().dlssNrTempBypass.load(std::memory_order_relaxed);
        ImGui::SameLine();
        if(ImGui::SmallButton(bypassed?"Original ('-')":"DLSS 5 ('-')")){
          Rt().dlssNrTempBypass.store(!bypassed,std::memory_order_relaxed);
        }
      }
      ImGui::PushFont(smallFont);
      if(nrStatus.state==DlssNrState::DllMissing || nrStatus.state==DlssNrState::BridgeMissing || nrStatus.state==DlssNrState::OptiScalerActive){
        ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));
        ImGui::TextWrapped("%s",nrStatus.statusText);
        ImGui::PopStyleColor();
      }else if(nrStatus.state==DlssNrState::Failed || nrStatus.state==DlssNrState::UnsupportedFormat ||
               nrStatus.state==DlssNrState::PerformancePaused){
        ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.62f,.35f,1.f));
        ImGui::TextWrapped("%s",nrStatus.statusText);
        ImGui::PopStyleColor();
      }else if(nr.enabled){
        ImGui::TextDisabled("%s",nrStatus.statusText[0]?nrStatus.statusText:"Waiting for upscaler frame...");
      }
      ImGui::PopFont();
      ImGui::BeginDisabled(dlss5Missing);
      const bool nrTreeOpen=ImGui::TreeNode("DLSS 5 settings");
      if(dlss5Missing && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("DLSS 5 requires nvngx_dlssnr.dll (not found).\nYou can download it from our Discord server (click the Discord button at the top right)\nand place it in RDR2VulkanFG\\DLSSNR\\ or the game folder.");
      if(nrTreeOpen){
        bool nrEditedLive=false;
        const char* placements[]={"Pre-DLSS (Before upscaler)","Post-DLSS (After upscaler)","Finished Picture (Pre-HUD)"};
        const char* presets[]={"Auto (Recommended)","Preset A (Main)","Preset B (Small / Fast)"};
        const char* styles[]={"Standard","Natural","Cinematic"};
        const char* passChoices[]={"1x (Standard / Fastest)","2x (Double Pass)","3x (Triple Pass / Heavy)"};
        const char* maskBlendModes[]={"Default (Smooth)","Tight (Focused)","Strong (Pronounced)"};
        const char* scaleModes[]={"Custom (Slider)","Native (100%)","Ultra Quality (77%)","Quality (67%)","Balanced (58%)","Performance (50%)"};
        const float comboW=(std::min)(260*menuScale,ImGui::GetContentRegionAvail().x*.62f);
        ImGui::SetNextItemWidth(comboW);
        if(ImGui::Combo("Pipeline stage",&nr.placement,placements,3))nrChanged=true;
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Pre-DLSS: enhances low-res HDR Color before DLSS/FSR.\nPost-DLSS: enhances HDR output right after DLSS/FSR.\nFinished Picture: enhances the final frame before HUD.");
        ImGui::BeginDisabled(nr.placement!=int(DlssNrPlacement::FinishedPicture));
        if(ImGui::Checkbox("Direct Finished output (Experimental)",&nr.directFinish))nrChanged=true;
        ImGui::EndDisabled();
        if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
          ImGui::SetTooltip("Experimental (Finished Picture only): outputs DLSS 5 directly via Matched Residual\nwithout HDR MaxRatio shadow/highlight clamping.\nAt default look settings, runs via Direct Native Passthrough with zero extra compute shaders.\nPreserves deeper shadows, facial shading, and full Intensity (>1.0) strength.");
        if(ImGui::Checkbox("Before / After compare ('-' instant bypass)",&nr.beforeAfterMode))nrChanged=true;
        if(ImGui::IsItemHovered())
          ImGui::SetTooltip("When enabled, pressing '-' temporarily bypasses DLSS 5 output for instant\nBefore / After comparison without unloading the model or stuttering.");
        if(nr.enabled && nr.beforeAfterMode){
          const bool bypassed=Rt().dlssNrTempBypass.load(std::memory_order_relaxed);
          if(ImGui::Button(bypassed?"Compare: Showing Original (Switch to DLSS 5)":"Compare: Showing DLSS 5 (Switch to Original)")){
            Rt().dlssNrTempBypass.store(!bypassed,std::memory_order_relaxed);
          }
        }
        ImGui::SetNextItemWidth(comboW);
        if(ImGui::Combo("Model preset",&nr.preset,presets,3))nrChanged=true;
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Auto selects Preset B (Small / Fast) on <=8 GB VRAM GPUs to prevent VRAM spills.\nPreset B uses ~30-40%% less VRAM and compute than Preset A.");
        ImGui::SetNextItemWidth(comboW);
        if(ImGui::Combo("Style",&nr.style,styles,3))nrChanged=true;
        ImGui::SetNextItemWidth(comboW);
        if(ImGui::Combo("DLSS 5 resolution scale",&nr.scaleMode,scaleModes,6))nrChanged=true;
        if(ImGui::IsItemHovered())ImGui::SetTooltip("Runs the DLSS 5 neural network at a lower internal resolution while compositing at full resolution.\nQuality (67%%) or Balanced (58%%) cuts DLSS 5 GPU time and VRAM by ~55-66%%.");
        static float draftWorkingScale=-1.0f;
        if(draftWorkingScale<0.50f || !ImGui::IsAnyItemActive())draftWorkingScale=nr.workingScale;
        ImGui::SetNextItemWidth(160*menuScale);
        if(nr.scaleMode==0){
          ImGui::SliderFloat("Working scale",&draftWorkingScale,0.50f,1.00f,"%.2f");
          if(ImGui::IsItemDeactivatedAfterEdit()){
            nr.workingScale=draftWorkingScale;
            nrChanged=true;
          }
        }else{
          ImGui::BeginDisabled();
          float presetScale=DlssNrEffectiveScale(nr);
          ImGui::SliderFloat("Working scale",&presetScale,0.50f,1.00f,"%.2f");
          ImGui::EndDisabled();
        }
        ImGui::SetNextItemWidth(160*menuScale);
        if(ImGui::SliderFloat("Intensity",&nr.intensity,0.00f,2.00f,"%.2f"))nrEditedLive=true;
        if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
        if(ImGui::IsItemHovered())ImGui::SetTooltip("0.00-1.00 controls DLSS 5 neural weight.\n1.00-2.00 applies highlight-safe overdrive amplification in the composer.");
        if(ImGui::TreeNode("Advanced DLSS 5 settings")){
          ImGui::SetNextItemWidth(comboW);
          int passIdx=(std::clamp)(nr.passes-1,0,2);
          if(ImGui::Combo("Passes",&passIdx,passChoices,3)){nr.passes=passIdx+1;nrChanged=true;}
          if(ImGui::IsItemHovered())ImGui::SetTooltip("Runs 1x, 2x, or 3x sequential DLSS 5 neural passes without extra model VRAM.\n2x deepens skin/detail refinement; 3x is heavy on GPU frame time.");
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Local structure",&nr.localStructure,0.00f,2.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Local tone",&nr.localTone,0.00f,2.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Skin structure",&nr.skinStructure,-1.00f,2.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          if(ImGui::IsItemHovered())ImGui::SetTooltip("Controls facial/skin micro-detail when Auto mask is enabled (1.3-1.8 enhances character faces).\nValues below 0 follow Local structure automatically.");
          if(ImGui::Checkbox("Auto mask",&nr.autoMask))nrChanged=true;
          if(ImGui::IsItemHovered())ImGui::SetTooltip("Runs DLSS 5's automatic detail mask. Disabling saves ~10-15%% DLSS 5 frame time.");
          ImGui::SetNextItemWidth(comboW);
          if(ImGui::Combo("Mask blend mode",&nr.maskBlendMode,maskBlendModes,3))nrChanged=true;
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Transfer strength",&nr.transferStrength,0.00f,1.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Color strength",&nr.colourStrength,0.00f,1.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Exposure bias",&nr.exposureBias,0.25f,4.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          if(ImGui::IsItemHovered())ImGui::SetTooltip("HDR stage exposure divisor (Pre-DLSS / Post-DLSS only).\n1.00 = neutral (recommended); lower brightens input to DLSS 5, higher darkens it.");
          const char* wpModes[]={"Auto (Metered)","Fixed (1.0)"};
          ImGui::SetNextItemWidth(comboW);
          if(ImGui::Combo("White point source",&nr.whitePointMode,wpModes,2))nrChanged=true;
          if(ImGui::IsItemHovered())ImGui::SetTooltip("Auto (Metered) adapts to scene brightness; Fixed (1.0) locks HDR white point to 1.0 for maximum consistency.");
          ImGui::SetNextItemWidth(160*menuScale);
          if(ImGui::SliderFloat("Max brightness ratio",&nr.maxRatio,1.00f,8.00f,"%.2f"))nrEditedLive=true;
          if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
          if(ImGui::IsItemHovered())ImGui::SetTooltip("Clamps maximum brightness amplification over the original pixel to prevent highlight halos.");
          if(ImGui::TreeNode("Look / Color grading")){
            ImGui::SetNextItemWidth(160*menuScale);
            if(ImGui::SliderFloat("Brightness",&nr.lookBrightness,0.50f,1.50f,"%.2f"))nrEditedLive=true;
            if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
            ImGui::SetNextItemWidth(160*menuScale);
            if(ImGui::SliderFloat("Contrast",&nr.lookContrast,0.50f,1.50f,"%.2f"))nrEditedLive=true;
            if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
            ImGui::SetNextItemWidth(160*menuScale);
            if(ImGui::SliderFloat("Saturation",&nr.lookSaturation,0.00f,2.00f,"%.2f"))nrEditedLive=true;
            if(ImGui::IsItemDeactivatedAfterEdit())nrChanged=true;
            ImGui::TreePop();
          }
          ImGui::TreePop();
        }
        if(nrStatus.vramMB>0 && nrStatus.vramMB<=9000 && nr.enabled &&
           (nr.preset==1 || nr.passes>=3 || (DlssNrEffectiveScale(nr)>0.90f && nr.passes>=2))){
          ImGui::PushFont(smallFont);ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.f,.76f,.3f,1.f));
          ImGui::TextWrapped("8 GB GPU tip: use Preset B + Quality (67%%) or Balanced (58%%) to keep cutscene FPS smooth.");
          ImGui::PopStyleColor();ImGui::PopFont();
        }
        if(ImGui::Button("Reset DLSS 5 defaults")){
          const bool wasEnabled=nr.enabled;
          nr=DlssNrSettings{};
          nr.enabled=wasEnabled;
          draftWorkingScale=nr.workingScale;
          nrChanged=true;
        }
        if(nrEditedLive && !nrChanged)SetLiveDlssNrSettings(nr);
        ImGui::TreePop();
      }
      ImGui::EndDisabled();
      if(nrChanged)SaveDlssNrSettings(nr);
      ImGui::EndChild();
    }
    ImGui::Spacing();
    ImGui::PushFont(titleFont);
    const bool displayOpen=ImGui::CollapsingHeader("Display");ImGui::PopFont();
    if(displayOpen){
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{14*menuScale,12*menuScale});
      ImGui::BeginChild("DisplayCard",{0,0},ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY);
      ImGui::PopStyleVar();
      if(ImGui::Checkbox("Show FPS counter",&showFPS))SaveFPSCounter(showFPS);
      if(ImGui::Checkbox("Anti-tearing (VSync / FIFO)",&antiTearingSetting))SaveStabilityOption("AntiTearing",antiTearingSetting);
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Forces FIFO swapchain presentation (restart required).\nNote: on Vulkan DLSS-G, NVIDIA Streamline reports VSync-with-FG unsupported (vsyncSupport=0).\nFor tear-free Vulkan DLSS-G, use G-Sync/VRR + NVIDIA Control Panel VSync = On (not Fast) + cap rendered FPS slightly below refresh rate, or use ANR FG / XeSS FG with Anti-tearing.");
      if(antiTearingSetting!=Cfg().antiTearing)SmallNote("Restart the game to apply Anti-tearing (VSync).");
      if(ImGui::Checkbox("VRR compatibility (FreeSync / Adaptive-Sync)",&vrrModeSetting))SaveVRRMode(vrrModeSetting);
      if(vrrModeSetting){
        const uint32_t hz=EffectiveRefreshRateHz();
        ImGui::SameLine();
        ImGui::TextDisabled("Cap: %u FPS",VrrSafeOutputCapHz(hz));
      }else if(IsDisplayVrrActive()){
        ImGui::SameLine();
        ImGui::TextColored({.4f,.87f,.59f,1},"VRR Active");
      }
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Keeps output FPS inside your display's VRR range without needing G-Sync.\nAutomatically caps total output FPS and Dynamic FG target safely below max refresh rate\n(e.g. 116 FPS @ 120 Hz, 138 FPS @ 144 Hz) to prevent tearing and VSync stutter on FreeSync,\nHDMI VRR, and Adaptive-Sync displays. Applies live.");
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));if(ImGui::SliderInt("Rendered FPS limit",&fpsCapSetting,0,240,"%d")){if(fpsCapSetting<0)fpsCapSetting=0;SaveFPSCap((uint32_t)fpsCapSetting);}
      if(fpsCapSetting==0)ImGui::SameLine(),ImGui::TextDisabled("Unlimited");
      if(ImGui::IsItemHovered())ImGui::SetTooltip("Limits the game's base rendered FPS cleanly at frame boundaries (0 = unlimited).");
      const char* scales[]={"100%","125%","150%","200%","250%"};
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      if(ImGui::Combo("Menu scale",&scaleIndex,scales,5)){scaleChanged=true;SaveMenuScale(kScaleSteps[(std::clamp)(scaleIndex,0,4)]);}
      ImGui::SetNextItemWidth((std::min)(310*menuScale,ImGui::GetContentRegionAvail().x*.68f));
      if(ImGui::Combo("FPS counter scale",&fpsScaleIndex,scales,5)){SaveFPSScale(kScaleSteps[(std::clamp)(fpsScaleIndex,0,4)]);}
      ImGui::EndChild();
    }
    ImGui::Spacing();
    ImGui::PushFont(titleFont);
    const bool detailsOpen=ImGui::CollapsingHeader("Details");ImGui::PopFont();
    if(detailsOpen){
      ImGui::PushFont(smallFont);
      ImGui::TextDisabled("State");ImGui::SameLine(170*menuScale);ImGui::Text("%s",stateText);
      {const char* upscaler=FfxUpscaleActiveName();
       ImGui::TextDisabled("FSR upscaler");ImGui::SameLine(170*menuScale);
       const bool fsrChosen=LiveGameUpscaler()==GameUpscaler::FSR || OnlyAmdGraphics();ImGui::TextUnformatted(fsrChosen && upscaler[0]?upscaler:fsrChosen?"Waiting for AMD FSR 2 / DLSS (enable FSR 2 or DLSS in the game menu)":"Not active (Game upscaler: DLSS)");}
      if(xess){ImGui::TextDisabled("XeSS SDK result");ImGui::SameLine(170*menuScale);ImGui::Text("%d (%s)",(int32_t)status.load(),XeSSResultName((int32_t)status.load()));}
      else if(legacy || fsr){ImGui::TextDisabled("Provider results");ImGui::SameLine(170*menuScale);ImGui::Text("Options %d / State %d",fg.optionsResult,fg.queryResult);
      ImGui::TextDisabled("State queries");ImGui::SameLine(170*menuScale);ImGui::Text("%llu OK / %llu warn / %llu failed",(unsigned long long)fg.querySuccess,(unsigned long long)fg.queryWarnings,(unsigned long long)fg.queryErrors);}
      if(bridge){ImGui::TextDisabled("Bridge result");ImGui::SameLine(170*menuScale);ImGui::Text("%d",(int32_t)status.load());}
      if(legacy){const auto preset=GetFGPresetSnapshot();char name[32]{};
        ImGui::TextDisabled("Preset query");ImGui::SameLine(170*menuScale);ImGui::Text("NVAPI %d / flags 0x%llx",preset.result,(unsigned long long)preset.feedback);
        ImGui::TextDisabled("Loaded DLSS-G");ImGui::SameLine(170*menuScale);ImGui::Text("%s",preset.dllVersion[0]?preset.dllVersion:"not loaded");
        ImGui::TextDisabled("DLSS-G preset");ImGui::SameLine(170*menuScale);
        if(preset.providerRead)ImGui::Text("%s (provider read)",FGPresetName(preset.providerPreset,name,sizeof(name)));
        else if(preset.reported)ImGui::Text("%s (driver)",FGPresetName(preset.preset,name,sizeof(name)));
        else ImGui::TextUnformatted("not reported");
        ImGui::TextDisabled("DLSS preset (driver)");ImGui::SameLine(170*menuScale);
        if(preset.srReported)ImGui::Text("%s",FGPresetName(preset.srPreset,name,sizeof(name)));else ImGui::TextUnformatted("not reported");}
      ImGui::TextDisabled("Latest presented");ImGui::SameLine(170*menuScale);ImGui::Text("%u frames",IsDX12Bridge(Cfg().provider)?(uint32_t)(std::max)(0.f,ratio.load()):fg.lastPresented);
      ImGui::TextDisabled("Debug logging");ImGui::SameLine(170*menuScale);ImGui::TextUnformatted(DebugLoggingEnabled()?"Enabled":"Disabled");
      if(xess){
        ImGui::TextDisabled("Game frame rate");ImGui::SameLine(170*menuScale);ImGui::Text("%.0f FPS",renderedFPS.load());
        ImGui::TextDisabled("Output FPS (SDK)");ImGui::SameLine(170*menuScale);if(displayedValid)ImGui::Text("%.0f FPS",displayedFPS.load());else ImGui::TextUnformatted("--");
        ImGui::TextDisabled("Output source");ImGui::SameLine(170*menuScale);ImGui::TextUnformatted("XeSS queued frames");
      }else{ImGui::TextDisabled("Frame rate");ImGui::SameLine(170*menuScale);if(displayedValid)ImGui::Text("%.0f to %.0f FPS",renderedFPS.load(),displayedFPS.load());else ImGui::Text("%.0f FPS",renderedFPS.load());
        ImGui::TextDisabled("Output source");ImGui::SameLine(170*menuScale);ImGui::TextUnformatted(legacy?"Streamline Vulkan output":anr?"ANR Vulkan output":"DLSS-G bridge SDK output");}
      ImGui::TextDisabled("Measured ratio");ImGui::SameLine(170*menuScale);if(!legacy){if(displayedValid && renderedFPS.load()>0)ImGui::Text("%.2fx",displayedFPS.load()/renderedFPS.load());else ImGui::TextUnformatted("--");}else if(fg.measuredRatio>0)ImGui::Text("%.2fx",fg.measuredRatio);else ImGui::TextUnformatted("--");
      ImGui::TextDisabled("Active provider");ImGui::SameLine(170*menuScale);ImGui::Text("%s",providers[currentProvider]);
      ImGui::TextDisabled("Rendered FPS limit");ImGui::SameLine(170*menuScale);if(fpsCapSetting)ImGui::Text("%d FPS",fpsCapSetting);else ImGui::Text("Unlimited");
      if(!fsr){ImGui::TextDisabled("Max multiplier");ImGui::SameLine(170*menuScale);ImGui::Text("%dx",modeCount+1);}
      if(legacy && GPUFamily()==GpuFamily::RTX20)ImGui::TextWrapped("RTX 20 support is experimental and hardware untested.");
      ImGui::PopFont();
    }
    ImGui::Spacing();
    if(Cfg().developerMenuTest && ImGui::CollapsingHeader("Developer test")){
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{14*menuScale,12*menuScale});
      ImGui::BeginChild("DeveloperCard",{0,0},ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY);
      ImGui::PopStyleVar();
      ImGui::Checkbox("Simulate update notice",&devForceUpdate);
      if(ImGui::Button("Camera error")){simulatedErrors.Set(RuntimeErrors::Code::CameraMissing);}
      ImGui::SameLine();if(ImGui::Button("Input error")){simulatedErrors.Set(RuntimeErrors::Code::InputState);}
      ImGui::SameLine();if(ImGui::Button("Provider error")){simulatedErrors.Set(RuntimeErrors::Code::ProviderInit);}
      if(ImGui::Button("Present error")){simulatedErrors.Set(RuntimeErrors::Code::PresentFailed);}
      ImGui::SameLine();if(ImGui::Button("Stall error")){simulatedErrors.Set(RuntimeErrors::Code::GenerationStalled);}
      ImGui::Checkbox("VRAM warning",&devVramWarning);
      ImGui::SameLine();ImGui::Checkbox("Telemetry warning",&devTelemetryWarning);
      if(ImGui::Button("Clear simulated")){
        devForceUpdate=false;
        simulatedErrors.Clear();devVramWarning=false;devTelemetryWarning=false;
      }
      SmallNote("Simulated entries are marked as test data in the error details.");
      ImGui::EndChild();
    }
    if(captureMenuKey){ImGui::TextColored({1,.78f,.32f,1},"Press a key for the menu shortcut (Esc cancels)");}
    ImGui::PushFont(titleFont);
    char keyLabel[64]{};snprintf(keyLabel,sizeof(keyLabel),"Menu key: %s",KeyName(Rt().menuKey.load()));
    if(ImGui::Button(keyLabel,{190*menuScale,34*menuScale}))captureMenuKey=true;
    // Patreon support link, in Patreon's coral so it reads as a separate, optional action.
    ImGui::SameLine(0,8*menuScale);
    ImGui::PushStyleColor(ImGuiCol_Button,HTMLColor(0xf96854,0.16f));ImGui::PushStyleColor(ImGuiCol_ButtonHovered,HTMLColor(0xf96854,0.32f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,HTMLColor(0xf96854,0.45f));ImGui::PushStyleColor(ImGuiCol_Border,HTMLColor(0xf96854,0.6f));
    ImGui::PushStyleColor(ImGuiCol_Text,HTMLColor(0xffb3a6));ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);
    ImGui::BeginDisabled(UpdateBrowserOpening());
    if(ImGui::Button("Support me \xE2\x86\x97",{150*menuScale,34*menuScale}))OpenSupportPage();
    ImGui::EndDisabled();
    ImGui::PopStyleVar();ImGui::PopStyleColor(5);
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip("Opens my Patreon page in your browser.");
    ImGui::PopFont();ImGui::PushFont(captionFont);
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button,{.13f,.34f,.55f,1});ImGui::PushStyleColor(ImGuiCol_ButtonHovered,{.18f,.46f,.72f,1});
    ImGui::SetCursorPosX(ImGui::GetWindowWidth()-ImGui::CalcTextSize("made by mor3a").x-16*menuScale);ImGui::TextDisabled("made by mor3a");
    ImGui::PopStyleColor(2);ImGui::PopFont();
    ImGui::End();if(!visible)Toggle(false);
    }
  }
  // Own arrow cursor: drawn as geometry, independent of the font atlas and the OS cursor.
  if(open){
    const ImVec2 p=ImGui::GetIO().MousePos;
    if(ImGui::IsMousePosValid(&p)){
      const float s=1.25f*menuScale;
      static constexpr ImVec2 arrow[7]={{0,0},{0,17},{4.5f,13},{7.5f,19.5f},{10,18.5f},{7,12},{12.5f,12}};
      ImVec2 points[7];for(int i=0;i<7;++i)points[i]={std::floor(p.x)+arrow[i].x*s,std::floor(p.y)+arrow[i].y*s};
      auto* draw=ImGui::GetForegroundDrawList();
      draw->AddConcavePolyFilled(points,7,IM_COL32(255,255,255,255));
      draw->AddPolyline(points,7,IM_COL32(0,0,0,255),ImDrawFlags_Closed,1.5f*s);
    }
  }
  ImGui::Render();
}
}

