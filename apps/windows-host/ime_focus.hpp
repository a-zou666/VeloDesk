#pragma once
#include <atomic>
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
#include <comdef.h>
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

class AsyncTextFocusDetector {
 public:
  AsyncTextFocusDetector() : state_(std::make_shared<SharedState>()), worker_([state=state_]{run(state);}) {}
  ~AsyncTextFocusDetector(){
    {std::lock_guard l(state_->m);state_->stop=true;}
    state_->cv.notify_one();
    if(worker_.joinable()){
      std::unique_lock l(state_->m);
      const bool finished=state_->cv.wait_for(l,std::chrono::milliseconds(250),[&]{return state_->finished;});
      l.unlock();
      if(finished)worker_.join();else worker_.detach();
    }
  }
  AsyncTextFocusDetector(const AsyncTextFocusDetector&)=delete;
  void recheck(){ {std::lock_guard l(state_->m);state_->click.reset();state_->wake=true;} state_->cv.notify_one(); }
  void notify_click(){notify_click(std::nullopt);}
  void notify_click(int32_t x,int32_t y){notify_click(std::pair<long,long>{x,y});}
  bool editable(uint8_t cursor_shape) {
#ifdef _WIN32
    GUITHREADINFO gti{sizeof(gti)};
    if(GetGUIThreadInfo(0,&gti)){
      HWND h=gti.hwndFocus; wchar_t cls[256]{};if(h)GetClassNameW(h,cls,256);
      const bool changed=h!=last_focus_;
      if(changed){state_->editable=false;last_focus_=h;recheck();}
      const bool readonly=(GetWindowLongPtrW(h,GWL_STYLE)&ES_READONLY)!=0;
      const bool edit_control=_wcsicmp(cls,L"Edit")==0||_wcsnicmp(cls,L"RichEdit",8)==0;
      const bool editable_class=is_editable_win32_class(cls)&&(!edit_control||!readonly)&&click_hits(h);
      const bool blinking=gti.hwndCaret!=nullptr&&(gti.flags&GUI_CARETBLINKING)!=0;
      if(text_focus_signal(gti.hwndCaret!=nullptr,blinking,editable_class)){state_->editable=true;return true;}
      if(cursor_shape==1&&h){wchar_t top[256]{};GetClassNameW(GetAncestor(h,GA_ROOT),top,256);if(is_browser(top))recheck();}
    }
#endif
    return state_->editable.load();
  }
 private:
  static bool is_browser(const wchar_t* c){return !_wcsicmp(c,L"Chrome_WidgetWin_1")||!_wcsicmp(c,L"MozillaWindowClass")||!_wcsicmp(c,L"ApplicationFrameWindow");}
  bool click_hits(HWND h){std::lock_guard l(state_->m);if(!state_->click||std::chrono::steady_clock::now()-state_->click_time>std::chrono::milliseconds(1500))return true;RECT r{};return GetWindowRect(h,&r)&&point_in_focus_rect(state_->click->first,state_->click->second,r.left,r.top,r.right,r.bottom);}
  void notify_click(std::optional<std::pair<long,long>> pt){ {std::lock_guard l(state_->m);state_->click=pt;state_->click_time=std::chrono::steady_clock::now();state_->follow_up=std::chrono::steady_clock::now()+std::chrono::milliseconds(45);state_->wake=true;} state_->cv.notify_one(); }
  struct SharedState { std::atomic<bool> editable{false};std::mutex m;std::condition_variable cv;bool stop=false,wake=false,finished=false;std::optional<std::pair<long,long>> click;std::chrono::steady_clock::time_point click_time{};std::chrono::steady_clock::time_point follow_up{}; };
  static void run(const std::shared_ptr<SharedState>& state){
#ifdef _WIN32
    const HRESULT com_hr=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);const bool owns_com=SUCCEEDED(com_hr); IUIAutomation* uia=nullptr;
    CoCreateInstance(CLSID_CUIAutomation,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&uia));
#endif
    std::unique_lock l(state->m);while(!state->stop){auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(80);if(state->follow_up!=std::chrono::steady_clock::time_point{}&&state->follow_up<deadline)deadline=state->follow_up;state->cv.wait_until(l,deadline,[&]{return state->stop||state->wake;});state->wake=false;if(state->stop)break;const bool follow=state->follow_up!=std::chrono::steady_clock::time_point{}&&std::chrono::steady_clock::now()>=state->follow_up;if(follow)state->follow_up={};l.unlock();bool value=false;
#ifdef _WIN32
      if(uia){IUIAutomationElement* e=nullptr;if(SUCCEEDED(uia->GetFocusedElement(&e))&&e){CONTROLTYPEID t=0;e->get_CurrentControlType(&t);IUIAutomationValuePattern* v=nullptr;BOOL has_value=SUCCEEDED(e->GetCurrentPatternAs(UIA_ValuePatternId,IID_PPV_ARGS(&v)))&&v;BOOL ro=FALSE;bool read_only=false;if(has_value&&SUCCEEDED(v->get_CurrentIsReadOnly(&ro)))read_only=ro!=FALSE;value=(t==UIA_EditControlTypeId&&!read_only)||(t==UIA_ComboBoxControlTypeId&&has_value&&!read_only);if(value){RECT rect{};if(SUCCEEDED(e->get_CurrentBoundingRectangle(&rect))){std::lock_guard guard(state->m);if(state->click&&std::chrono::steady_clock::now()-state->click_time<std::chrono::milliseconds(1500)&&!point_in_focus_rect(state->click->first,state->click->second,rect.left,rect.top,rect.right,rect.bottom))value=false;}}if(v)v->Release();e->Release();}}
#endif
      state->editable=value;l.lock();}l.unlock();
#ifdef _WIN32
    if(uia) uia->Release();
    if(owns_com) CoUninitialize();
#endif
    {std::lock_guard done(state->m);state->finished=true;}state->cv.notify_all();
  }
  std::shared_ptr<SharedState> state_;std::thread worker_;
#ifdef _WIN32
  HWND last_focus_=nullptr;
#endif
};
