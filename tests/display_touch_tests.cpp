#include <cassert>
#include <iostream>
#include <string>
#include <vector>
#include "session_display.hpp"
#include "touch_input.hpp"

int main() {
  using namespace rdpplus;

  // 1. requested_display with DPI hint and encoder cap proportional scaling
  {
    const std::string offer =
        "v=0\r\n"
        "a=x-rdpplus-client:windows\r\n"
        "a=x-rdpplus-display:1920x1080\r\n"
        "a=x-rdpplus-dpi:100\r\n"
        "a=x-rdpplus-match-display:1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n";
    auto req = requested_display(offer, 1920, 1080);
    assert(req.has_value());
    assert(req->width == 1920 && req->height == 1080 && req->dpi_percent == 100);
  }
  {
    const std::string offer =
        "v=0\r\n"
        "a=x-rdpplus-client:windows\r\n"
        "a=x-rdpplus-display:2880x1920\r\n"
        "a=x-rdpplus-dpi:200\r\n"
        "a=x-rdpplus-match-display:1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n";
    auto req = requested_display(offer, 1920, 1080);
    assert(req.has_value());
    // Downscaled to fit 1920x1080 while keeping logical desktop width ~= 1440 DIP
    assert(req->width <= 1920 && req->height <= 1080);
    assert((req->width % 2) == 0 && (req->height % 2) == 0);
    assert(req->dpi_percent >= 100 && req->dpi_percent < 200);
  }
  {
    const std::string bad_dpi =
        "v=0\r\n"
        "a=x-rdpplus-client:windows\r\n"
        "a=x-rdpplus-display:1920x1080\r\n"
        "a=x-rdpplus-dpi:50\r\n"
        "a=x-rdpplus-match-display:1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n";
    assert(!requested_display(bad_dpi).has_value());
  }

  // 2. Aspect fallback (e.g., Surface 3:2 on 16:10 laptop)
  {
    std::optional<DisplaySize> best;
    for (DisplaySize mode : {DisplaySize{2560, 1600}, DisplaySize{1920, 1200}, DisplaySize{1920, 1080}, DisplaySize{1280, 720}}) {
      if (better_aspect_fallback({2880, 1920}, mode, best)) best = mode;
    }
    assert(best.has_value());
    // 16:10 (1.60) is closer to 3:2 (1.50) than 16:9 (1.78)
    assert(best->first == 2560 && best->second == 1600);
  }

  // 3. DPI relative step selection (24" 1080p@100% on 16" laptop whose recommended at 1080p is 125%)
  {
    // minRel = -1 => 100%, rel = 0 => 125%, maxRel = +2 => 175%
    auto rel = select_dpi_scale_rel(1920, 1920, 100, -1, 2);
    assert(rel.has_value() && *rel == -1);
    assert(dpi_percent_for_rel(-1, *rel) == 100);
    // Restoring original 125%
    auto back = rel_for_dpi_percent(-1, 2, 125);
    assert(back.has_value() && *back == 0);
  }
  {
    // 1440p @ 125% (1920 -> 1536 logical? No: 2560/1.25 = 2048 -> picks 100% on 1920x1080)
    auto rel = select_dpi_scale_rel(1920, 2560, 125, -1, 2);
    assert(rel.has_value() && *rel == -1);
  }

  // 4. TouchInjector flags & edge contact rect validation
  {
    DisplayGeometry g{1920, 1080, 0, 0, 1920, 1080};
    TouchInjector inj;
    auto down = inj.build_frame({TouchContact{1, kTouchDown, 0, 0}}, g);
    assert(down.size() == 1);
    assert((down[0].pointerInfo.pointerFlags & POINTER_FLAG_PRIMARY) == 0);
    assert((down[0].pointerInfo.pointerFlags & POINTER_FLAG_DOWN) != 0);
    assert(down[0].rcContact.right > down[0].rcContact.left);
    assert(down[0].rcContact.bottom > down[0].rcContact.top);

    auto up = inj.build_frame({TouchContact{1, kTouchUp, 1919, 1079}}, g);
    assert(up.size() == 1);
    assert((up[0].pointerInfo.pointerFlags & POINTER_FLAG_PRIMARY) == 0);
    assert((up[0].pointerInfo.pointerFlags & POINTER_FLAG_UP) != 0);
    assert(up[0].touchMask == TOUCH_MASK_CONTACTAREA);
    assert(up[0].pressure == 0 && up[0].orientation == 0);
    assert(up[0].pointerInfo.ptPixelLocation.x == 0 && up[0].pointerInfo.ptPixelLocation.y == 0);

    auto edge_down = inj.build_frame({TouchContact{2, kTouchDown, 1919, 1079}}, g);
    assert(edge_down.size() == 1);
    assert(edge_down[0].rcContact.right > edge_down[0].rcContact.left);
    assert(edge_down[0].rcContact.bottom > edge_down[0].rcContact.top);
    assert(edge_down[0].rcContact.right <= 1920 && edge_down[0].rcContact.bottom <= 1080);

    auto cancel = inj.build_frame({TouchContact{2, kTouchCancel, 1919, 1079}}, g);
    assert(cancel.size() == 1);
    assert((cancel[0].pointerInfo.pointerFlags & POINTER_FLAG_CANCELED) != 0);
    assert(cancel[0].touchMask == TOUCH_MASK_CONTACTAREA);

    // Live Win32 check: if touch injection can initialize on this desktop, InjectTouchInput
    // must NOT fail with ERROR_INVALID_PARAMETER (87).
    if (InitializeTouchInjection(UINT32(kMaxTouchContacts), TOUCH_FEEDBACK_NONE)) {
      TouchInjector live;
      auto f_down = live.build_frame({TouchContact{1, kTouchDown, 100, 100}}, g);
      if (!InjectTouchInput(UINT32(f_down.size()), f_down.data())) {
        DWORD err = GetLastError();
        std::cerr << "LIVE_TOUCH_DOWN win32=" << err << '\n';
        assert(err != ERROR_INVALID_PARAMETER);
      } else {
        auto f_up = live.build_frame({TouchContact{1, kTouchUp, 100, 100}}, g);
        if (!InjectTouchInput(UINT32(f_up.size()), f_up.data())) {
          DWORD err = GetLastError();
          std::cerr << "LIVE_TOUCH_UP win32=" << err << '\n';
          assert(err != ERROR_INVALID_PARAMETER);
        }
        std::cout << "LIVE_TOUCH_OK\n";
      }
    } else {
      std::cout << "LIVE_TOUCH_SKIPPED init_win32=" << GetLastError() << '\n';
    }
  }

  std::cout << "display_touch_tests PASSED\n";
  return 0;
}
