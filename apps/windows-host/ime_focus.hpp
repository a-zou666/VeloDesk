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
inline bool text_focus_signal(bool caret,bool caret_blinking,bool editable_class) { return caret||caret_blinking||editable_class; }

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
  void recheck(){ {std::lock_guard l(state_->m);state_->wake=true;} state_->cv.notify_one(); }
  bool editable(uint8_t cursor_shape) {
#ifdef _WIN32
    GUITHREADINFO gti{sizeof(gti)};
    if(GetGUIThreadInfo(0,&gti)){
      HWND h=gti.hwndFocus; wchar_t cls[256]{};if(h)GetClassNameW(h,cls,256);
      if(text_focus_signal(gti.hwndCaret!=nullptr,(gti.flags&GUI_CARETBLINKING)!=0,is_editable_win32_class(cls))){state_->editable=true;return true;}
      if(cursor_shape==1&&h){wchar_t top[256]{};GetClassNameW(GetAncestor(h,GA_ROOT),top,256);if(is_browser(top)){state_->editable=true;recheck();return true;}}
      if(h!=last_focus_){last_focus_=h;recheck();}
    }
#endif
    return state_->editable.load();
  }
 private:
  static bool is_browser(const wchar_t* c){return !_wcsicmp(c,L"Chrome_WidgetWin_1")||!_wcsicmp(c,L"MozillaWindowClass")||!_wcsicmp(c,L"ApplicationFrameWindow");}
  struct SharedState { std::atomic<bool> editable{false};std::mutex m;std::condition_variable cv;bool stop=false,wake=false,finished=false; };
  static void run(const std::shared_ptr<SharedState>& state){
#ifdef _WIN32
    const HRESULT com_hr=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);const bool owns_com=SUCCEEDED(com_hr); IUIAutomation* uia=nullptr;
    CoCreateInstance(CLSID_CUIAutomation,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&uia));
#endif
    std::unique_lock l(state->m);while(!state->stop){state->cv.wait_for(l,std::chrono::milliseconds(80),[&]{return state->stop||state->wake;});state->wake=false;if(state->stop)break;l.unlock();bool value=false;
#ifdef _WIN32
      if(uia){IUIAutomationElement* e=nullptr;if(SUCCEEDED(uia->GetFocusedElement(&e))&&e){CONTROLTYPEID t=0;e->get_CurrentControlType(&t);value=t==UIA_EditControlTypeId||t==UIA_ComboBoxControlTypeId||t==UIA_DocumentControlTypeId;IUIAutomationValuePattern* v=nullptr;if(SUCCEEDED(e->GetCurrentPatternAs(UIA_ValuePatternId,IID_PPV_ARGS(&v)))&&v){BOOL ro=TRUE;if(SUCCEEDED(v->get_CurrentIsReadOnly(&ro))&&!ro)value=true;v->Release();}IUIAutomationTextPattern* p=nullptr;if(SUCCEEDED(e->GetCurrentPatternAs(UIA_TextPatternId,IID_PPV_ARGS(&p)))&&p){value=true;p->Release();}e->Release();}}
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
