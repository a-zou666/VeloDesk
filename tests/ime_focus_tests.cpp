#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../apps/windows-host/ime_focus.hpp"
#include <cassert>

#ifdef _WIN32
static void test_click_focus(){
  using namespace ime_focus;
  using namespace std::chrono_literals;
  const auto now=Clock::now();
  HWND window=CreateWindowExW(0,L"Static",L"",WS_POPUP|WS_CAPTION,123,87,900,640,nullptr,nullptr,nullptr,nullptr);
  HWND taskbar=CreateWindowExW(0,L"Static",L"",WS_POPUP,0,730,1200,48,nullptr,nullptr,nullptr,nullptr);
  assert(window && taskbar);
  POINT origin{};
  assert(ClientToScreen(window,&origin));
  GUITHREADINFO info{sizeof(info)};
  info.hwndFocus=info.hwndCaret=window;
  info.flags=GUI_CARETBLINKING;
  info.rcCaret={382,470,384,490};
  const Click inside{{origin.x+383,origin.y+477},window,now};
  const Click sidebar{{origin.x+70,origin.y+477},window,now};
  const Click chat_row{{origin.x+383,origin.y+200},window,now};
  const Click title{{origin.x+383,origin.y-5},window,now};
  const Click switched{inside.point,taskbar,now};
  assert(!matches_input(chat_row,now,info,UiHit::unavailable));
  assert(!matches_input(sidebar,now,info,UiHit::unavailable));
  assert(!matches_input({{450,750},taskbar,now},now,info,UiHit::unavailable));
  assert(!matches_input(switched,now,info,UiHit::inside));
  assert(!matches_input(title,now,info,UiHit::inside));
  assert(matches_input(inside,now,info,UiHit::unavailable));
  assert(!matches_input(inside,now,info,UiHit::pending));
  assert(!matches_input(inside,now,info,UiHit::outside));
  assert(matches_input(inside,now+1500ms,info,UiHit::inside));
  assert(!matches_input(inside,now+1501ms,info,UiHit::inside));
  assert(!matches_input(inside,now+1501ms,info,UiHit::unavailable));
  const RECT input{origin.x+300,origin.y+450,origin.x+700,origin.y+530};
  assert(click_hits_focus_rect(inside.point,input));
  assert(!click_hits_focus_rect({input.left-1,inside.point.y},input));
  assert(!click_hits_focus_rect({input.right,inside.point.y},input));
  info.rcCaret.right=info.rcCaret.left;
  assert(matches_input(inside,now,info,UiHit::unavailable));
  assert(!matches_input(sidebar,now,info,UiHit::unavailable));
  info.rcCaret={};
  assert(!matches_input(sidebar,now,info,UiHit::unavailable));
  assert(matches_input(inside,now,info,UiHit::inside));

  HWND child=CreateWindowExW(0,L"Static",L"",WS_CHILD,300,450,400,80,window,nullptr,nullptr,nullptr);
  assert(child);
  info.hwndCaret=info.hwndFocus=child;
  const Click child_click{inside.point,child,now};
  assert(matches_input(child_click,now,info,UiHit::unavailable));
  assert(!matches_input(sidebar,now,info,UiHit::unavailable));
  HWND edit=CreateWindowExW(0,L"Edit",L"",WS_CHILD,300,450,400,80,window,nullptr,nullptr,nullptr);
  assert(edit);
  info.hwndFocus=info.hwndCaret=edit;
  const Click edit_click{inside.point,edit,now};
  info.flags=0;
  assert(matches_input(edit_click,now,info,UiHit::unavailable));
  assert(!matches_input(edit_click,now+1501ms,info,UiHit::unavailable));
  assert(!matches_input(sidebar,now,info,UiHit::unavailable));
  info.flags=GUI_CARETBLINKING;
  assert(SendMessageW(edit,EM_SETREADONLY,TRUE,0));
  assert(!matches_input(edit_click,now,info,UiHit::unavailable));
  DestroyWindow(window);
  DestroyWindow(taskbar);
}
#endif

int main(){
  assert(is_editable_win32_class(L"Edit"));
  assert(is_editable_win32_class(L"RichEdit20W"));
  assert(is_editable_win32_class(L"Scintilla"));
  assert(is_editable_win32_class(L"ConsoleWindowClass"));
  assert(is_editable_win32_class(L"CASCADIA_HOSTING_WINDOW_CLASS"));
  assert(is_editable_win32_class(L"SearchEditBoxFakeWindow"));
  assert(!is_editable_win32_class(L"Button"));
  constexpr uint16_t base=0x35;
  assert(cursor_capabilities_with_focus(base,true)==uint16_t(base|0x100));
  assert(cursor_capabilities_with_focus(uint16_t(base|0x100),false)==base);
  assert(cursor_capabilities_with_focus(base,false)==base);
  assert(text_focus_signal(true,true,false));
  assert(!text_focus_signal(true,false,false));
  assert(text_focus_signal(false,false,true));
  assert(!text_focus_signal(false,false,false));
  assert(point_in_focus_rect(100,100,100,100,200,200));
  assert(point_in_focus_rect(80,100,100,100,200,200));
  assert(!point_in_focus_rect(75,100,100,100,200,200));
  assert(!point_in_focus_rect(100,100,200,200,100,100));
  AsyncTextFocusDetector detector;
  assert(!detector.editable(0));
  assert(!detector.editable(1));
#ifdef _WIN32
  test_click_focus();
#endif
}
