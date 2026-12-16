#include "../apps/windows-rust/viewer-core/rdpt_fallback_policy.hpp"
using namespace viewer_rdpt;
static_assert(can_request_startup_fallback(false,false));
static_assert(!can_request_startup_fallback(true,false));
static_assert(!can_request_startup_fallback(false,true));
static_assert(!can_request_startup_fallback(true,true));
// Android RdptPolicy permits compatibility selection only for startup failures
// that do not indicate a broken control channel or malformed negotiation.
static_assert(!can_request_startup_fallback(true,false));
static_assert(can_request_startup_fallback(false,false));
// Original WebRTC frames remain hidden until the host acknowledges startup selection.
static_assert(!accepts_video_frame(2,99,2,false,false));
static_assert(!accepts_video_frame(2,99,2,true,false));
static_assert(accepts_video_frame(2,99,2,true,true));
static_assert(!accepts_video_frame(1,99,2,true,true));
static_assert(accepts_video_frame(99,99,2,false,false));
static_assert(!accepts_video_frame(99,99,2,true,true));
static_assert(is_fallback_ready("rdpt-fallback-ready"));
static_assert(!is_fallback_ready("rdpt-fallback-ready staged"));
static_assert(!is_fallback_ready("rdpt-fallback-rejected"));
int main() {}
