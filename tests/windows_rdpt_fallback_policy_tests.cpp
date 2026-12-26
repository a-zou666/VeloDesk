#include "../apps/windows-rust/viewer-core/rdpt_fallback_policy.hpp"
using namespace viewer_rdpt;
// C1 fixes RDPT as the only carrier, including before the first frame.
static_assert(!can_request_startup_fallback(false,false));
static_assert(!can_request_startup_fallback(true,false));
static_assert(!can_request_startup_fallback(false,true));
static_assert(!can_request_startup_fallback(true,true));
// A startup failure cannot select a second carrier, even with healthy control.
static_assert(!can_request_startup_fallback(true,false));
static_assert(!can_request_startup_fallback(false,false));
// Neither an acknowledgement nor a stale fallback flag authorizes a switch.
static_assert(!accepts_video_frame(2,99,2,false,true));
static_assert(accepts_video_frame(99,99,2,false,true));
static_assert(!accepts_video_frame(2,99,2,false,false));
static_assert(!accepts_video_frame(2,99,2,true,false));
static_assert(!accepts_video_frame(2,99,2,true,true));
static_assert(!accepts_video_frame(1,99,2,true,true));
static_assert(accepts_video_frame(99,99,2,false,false));
static_assert(!accepts_video_frame(99,99,2,true,true));
static_assert(!is_fallback_ready("rdpt-fallback-ready"));
static_assert(!is_fallback_ready("rdpt-fallback-ready staged"));
static_assert(!is_fallback_ready("rdpt-fallback-rejected"));
int main() {}
