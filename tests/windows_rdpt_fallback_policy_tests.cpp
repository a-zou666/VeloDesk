#include "../apps/windows-rust/viewer-core/rdpt_fallback_policy.hpp"

using namespace viewer_rdpt;
static_assert(handover(true, false, false, false, false) == Handover::wait);
static_assert(handover(true, true, false, false, false) == Handover::prepare);
static_assert(handover(true, true, true, false, false) == Handover::wait);
static_assert(handover(true, true, true, true, false) == Handover::wait);
static_assert(handover(true, true, true, true, true) == Handover::commit);
static_assert(handover(true, false, true, true, true) == Handover::cancel);
static_assert(handover(false, false, true, true, true) == Handover::commit);
static_assert(startup_retry_delay_ms(false, 1, false) == 500);
static_assert(startup_retry_delay_ms(false, 2, false) == 1500);
static_assert(startup_retry_delay_ms(false, 3, false) == 0);
static_assert(startup_retry_delay_ms(false, 1, true) == 0);
static_assert(startup_retry_delay_ms(true, 1, false) == 0);
// An old host that ignores the resume request must never expose paused RTP
// frames as successful fallback. The caller bounds waiting for ready/first frame.
static_assert(!accepts_video_frame(2, 99, 2, true, false));
static_assert(!accepts_video_frame(2, 99, 2, false, true));
static_assert(accepts_video_frame(2, 99, 2, true, true));
static_assert(!accepts_video_frame(1, 99, 2, true, true));
static_assert(accepts_video_frame(99, 99, 2, false, false));
static_assert(!accepts_video_frame(99, 99, 2, true, true));
static_assert(is_fallback_ready("rdpt-fallback-ready"));
static_assert(is_fallback_ready("rdpt-fallback-ready staged"));
static_assert(!is_fallback_ready("rdpt-fallback-rejected"));
static_assert(is_staged_fallback_ready("rdpt-fallback-ready staged"));
static_assert(!is_staged_fallback_ready("rdpt-fallback-ready"));
int main() {}
