#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <optional>
#ifdef _WIN32
#include <windows.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#endif

inline bool is_editable_win32_class(std::wstring_view cls) {
  auto eq=[](std::wstring_view a,std::wstring_view b){if(a.size()!=b.size())return false;for(size_t i=0;i<a.size();++i)if(std::towlower(a[i])!=std::towlower(b[i]))return false;return true;};
  auto starts=[&](std::wstring_view p){return cls.size()>=p.size()&&eq(cls.substr(0,p.size()),p);};
  return eq(cls,L"Edit") || starts(L"RichEdit") || eq(cls,L"Scintilla") || eq(cls,L"ConsoleWindowClass") ||
    eq(cls,L"CASCADIA_HOSTING_WINDOW_CLASS") || eq(cls,L"SearchEditBoxFakeWindow");
}
inline uint16_t cursor_capabilities_with_focus(uint16_t base_caps,bool text_editable) {
  return text_editable ? uint16_t(base_caps|uint16_t(1u<<8)) : uint16_t(base_caps&~uint16_t(1u<<8));
}
inline bool text_focus_signal(bool caret,bool caret_blinking,bool editable_class) { return (caret&&caret_blinking)||editable_class; }
inline bool point_in_focus_rect(long px,long py,long left,long top,long right,long bottom,long margin=24){return right>left&&bottom>top&&px>=left-margin&&px<right+margin&&py>=top-margin&&py<bottom+margin;}

#ifdef _WIN32
namespace ime_focus {
using Clock = std::chrono::steady_clock;
struct Click {
  POINT point;
  HWND target;
  Clock::time_point time;

  bool recent(Clock::time_point now) const {
    return now>=time && now-time<=std::chrono::milliseconds(1500);
  }
  bool in_client(HWND window) const {
    RECT bounds{};
    POINT local=point;
    return window && GetClientRect(window,&bounds) && ScreenToClient(window,&local) && PtInRect(&bounds,local);
  }
  bool targets(HWND focus) const {
    HWND root=focus ? GetAncestor(focus,GA_ROOT) : nullptr;
    return root && target && GetAncestor(target,GA_ROOT)==root && in_client(root);
  }
};

inline bool click_hits_focus_rect(POINT point,const RECT& bounds) {
  return point_in_focus_rect(point.x,point.y,bounds.left,bounds.top,bounds.right,bounds.bottom,0);
}

inline bool click_hits_caret(const Click& click,const GUITHREADINFO& info) {
  HWND owner=info.hwndCaret;
  if(!click.in_client(owner) || (click.target!=owner && !IsChild(owner,click.target)))return false;
  const RECT& bounds=info.rcCaret;
  if(bounds.bottom<=bounds.top || bounds.right<bounds.left){
    RECT window{};
    if(owner==GetAncestor(owner,GA_ROOT) || !GetWindowRect(owner,&window))return false;
    const int max_height=MulDiv(160,GetDpiForWindow(owner),96);
    return window.bottom-window.top<=max_height && click_hits_focus_rect(click.point,window);
  }
  POINT start{bounds.left,bounds.top},end{bounds.right,bounds.bottom};
  if(!ClientToScreen(owner,&start) || !ClientToScreen(owner,&end))return false;
  const long horizontal=std::clamp(end.y-start.y,16L,48L);
  const long vertical=horizontal/2;
  return click_hits_focus_rect(click.point,{start.x-horizontal,start.y-vertical,end.x+horizontal,end.y+vertical});
}

enum class UiHit { pending, unavailable, inside, outside };

inline UiHit automation_hit(IUIAutomation* automation,POINT point) {
  using Microsoft::WRL::ComPtr;
  ComPtr<IUIAutomationElement> element;
  CONTROLTYPEID type=0;
  if(!automation || FAILED(automation->GetFocusedElement(&element)) || !element ||
      FAILED(element->get_CurrentControlType(&type)))return UiHit::unavailable;
  if(type!=UIA_EditControlTypeId && type!=UIA_ComboBoxControlTypeId)return UiHit::unavailable;
  ComPtr<IUIAutomationValuePattern> value;
  BOOL read_only=FALSE;
  if(SUCCEEDED(element->GetCurrentPatternAs(UIA_ValuePatternId,IID_PPV_ARGS(&value))) && value){
    if(FAILED(value->get_CurrentIsReadOnly(&read_only)) || read_only)return UiHit::outside;
  }else if(type==UIA_ComboBoxControlTypeId)return UiHit::outside;
  RECT bounds{};
  return SUCCEEDED(element->get_CurrentBoundingRectangle(&bounds)) && click_hits_focus_rect(point,bounds)
      ? UiHit::inside : UiHit::outside;
}

inline bool matches_input(const Click& click,Clock::time_point now,const GUITHREADINFO& info,UiHit automation) {
  HWND focus=info.hwndFocus;
  if(!click.recent(now) || !click.targets(focus) || automation==UiHit::pending || automation==UiHit::outside)return false;
  wchar_t cls[256]{};
  GetClassNameW(focus,cls,256);
  const bool edit=_wcsicmp(cls,L"Edit")==0 || _wcsnicmp(cls,L"RichEdit",8)==0;
  if(edit && (GetWindowLongPtrW(focus,GWL_STYLE)&ES_READONLY))return false;
  if(automation==UiHit::inside)return true;
  const bool control=is_editable_win32_class(cls) && (edit || focus!=GetAncestor(focus,GA_ROOT)) &&
      (click.target==focus || IsChild(focus,click.target)) && click.in_client(focus);
  const bool blinking=(info.flags&GUI_CARETBLINKING)!=0 && click_hits_caret(click,info);
  return text_focus_signal(info.hwndCaret!=nullptr,blinking,control);
}
}
#endif

class AsyncTextFocusDetector {
 public:
  AsyncTextFocusDetector() : state_(std::make_shared<SharedState>()), worker_([state=state_]{run(state);}) {}
  ~AsyncTextFocusDetector(){
    {std::lock_guard lock(state_->m);state_->stop=true;}
    state_->cv.notify_one();
    if(worker_.joinable()){
      std::unique_lock lock(state_->m);
      const bool finished=state_->cv.wait_for(lock,std::chrono::milliseconds(250),[&]{return state_->finished;});
      lock.unlock();
      if(finished)worker_.join();else worker_.detach();
    }
  }
  AsyncTextFocusDetector(const AsyncTextFocusDetector&)=delete;
  void reset(){
#ifdef _WIN32
    std::lock_guard lock(state_->m);
    state_->click.reset();
#endif
  }
  void notify_click(int32_t x,int32_t y){
#ifdef _WIN32
    const POINT point{x,y};
    const ime_focus::Click click{point,WindowFromPoint(point),ime_focus::Clock::now()};
    std::lock_guard lock(state_->m);
    state_->click=click;
    state_->focus=nullptr;
    state_->matched=false;
#endif
  }
  bool editable(uint8_t) {
#ifdef _WIN32
    std::lock_guard lock(state_->m);
    const auto now=ime_focus::Clock::now();
    if(!state_->click || !state_->click->recent(now))return false;
    GUITHREADINFO info{sizeof(info)};
    if(!GetGUIThreadInfo(0,&info) || !info.hwndFocus || (state_->matched && state_->focus!=info.hwndFocus)){
      if(state_->matched)state_->click.reset();
      return false;
    }
    if(state_->focus!=info.hwndFocus){
      state_->focus=info.hwndFocus;
      state_->automation=ime_focus::UiHit::pending;
      ++state_->revision;
      state_->cv.notify_one();
    }
    const bool hit=ime_focus::matches_input(*state_->click,now,info,state_->automation);
    if(hit)state_->matched=true;
    return hit;
#else
    return false;
#endif
  }
 private:
  struct SharedState {
    std::mutex m;
    std::condition_variable cv;
    bool stop=false,finished=false;
#ifdef _WIN32
    std::optional<ime_focus::Click> click;
    HWND focus=nullptr;
    uint64_t revision=0;
    bool matched=false;
    ime_focus::UiHit automation=ime_focus::UiHit::pending;
#endif
  };
  static void run(const std::shared_ptr<SharedState>& state){
#ifdef _WIN32
    const HRESULT initialized=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    Microsoft::WRL::ComPtr<IUIAutomation> automation;
    if(SUCCEEDED(initialized))CoCreateInstance(CLSID_CUIAutomation,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&automation));
    std::unique_lock lock(state->m);
    while(!state->stop){
      state->cv.wait(lock,[&]{return state->stop || (state->focus && state->click && state->click->recent(ime_focus::Clock::now()));});
      if(state->stop)break;
      const auto revision=state->revision;
      const auto point=state->click->point;
      lock.unlock();
      const auto result=ime_focus::automation_hit(automation.Get(),point);
      lock.lock();
      if(!state->click || !state->focus || state->revision!=revision || !state->click->recent(ime_focus::Clock::now()))continue;
      if(state->matched && result==ime_focus::UiHit::outside){
        state->click.reset();
        continue;
      }
      state->automation=result;
      state->cv.wait_for(lock,std::chrono::milliseconds(60),[&]{return state->stop || state->revision!=revision;});
    }
    lock.unlock();
    automation.Reset();
    if(SUCCEEDED(initialized))CoUninitialize();
#endif
    {std::lock_guard done(state->m);state->finished=true;}state->cv.notify_all();
  }
  std::shared_ptr<SharedState> state_;
  std::thread worker_;
};
