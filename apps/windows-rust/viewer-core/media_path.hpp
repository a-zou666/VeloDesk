#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <algorithm>
#include <optional>
#include <cmath>
// Same policy as Android MediaPath: 20% loss for 5 observed seconds, then
// 2/5/15/30 minute UDP retry waits, reset after 10 minutes stable.
struct ViewerMediaPath {
  enum class Action { none, tcp, udp };
  std::string mode = "udp";
  int backoff = 0;
  int64_t bad_ms = 0;
  std::optional<int64_t> last_bad;
  int64_t since = 0, retry_at = INT64_MAX, blocked_until = 0;
  static constexpr std::array<int64_t,4> waits{120000,300000,900000,1800000};
  Action sample(int64_t time, double loss) {
    if(time < blocked_until) return Action::none;
    if(mode == "tcp") return time >= retry_at ? Action::udp : Action::none;
    if(!std::isfinite(loss)||loss<0){last_bad.reset();return Action::none;}
    if(loss<20){bad_ms=0;last_bad.reset();return Action::none;}
    if(last_bad&&time>*last_bad&&time-*last_bad<=1500)bad_ms+=time-*last_bad;
    last_bad=time;
    return bad_ms>=5000 ? Action::tcp : Action::none;
  }
  void switched(int64_t time, const std::string& next) {
    if(next==mode)return;
    if(next == "tcp" && mode == "udp") {
      backoff = since && time-since < 600000 ? std::min(backoff+1,3) : 0;
      retry_at = time + waits[backoff];
    }
    if(next == "udp") retry_at = INT64_MAX;
    mode = next; since = time; bad_ms = 0; last_bad.reset();
  }
  void failed(int64_t time, const std::string& attempted) {
    bad_ms = 0; last_bad.reset();
    if(attempted == "udp") retry_at = time + waits[backoff];
    else blocked_until = time + 10000;
  }
};
