#include "../apps/windows-host/ime_focus.hpp"
#include <cassert>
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
}
