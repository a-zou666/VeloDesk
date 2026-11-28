#pragma once
#include <cstdint>
#include <optional>
#include <algorithm>
#include <mutex>
namespace rdpplus {
// RTP capture time has a different origin from the receiver's monotonic clock.
// Anchor their difference at the fastest observed frame; never compare origins.
class FrameDeadline {
 public:
  int64_t age(int64_t receive_ms, uint32_t rtp) {
    if (!last_) { last_=rtp; unwrapped_=rtp; }
    else { unwrapped_+=int32_t(rtp-*last_); last_=rtp; }
    const auto offset=receive_ms-unwrapped_/90;
    if (!minimum_ || offset<*minimum_) minimum_=offset;
    return offset-*minimum_;
  }
  void reset() { last_.reset();minimum_.reset();unwrapped_=0; }
  static constexpr int64_t max_age_ms=100;
 private:
  std::optional<uint32_t> last_;
  std::optional<int64_t> minimum_;
  int64_t unwrapped_=0;
};

// ReceiveTime uses the local WebRTC Clock when available. It does not prove
// the first packet time of a complete frame; keep the shared capture clock
// baseline to detect an old first frame on a new connection.
class ReceiverFrameGate {
 public:
  enum class Result { pass, expired, waiting_key, waiting_capture };
  explicit ReceiverFrameGate(bool require_first_key=false):waiting_key_(require_first_key){}
  Result sample(int64_t now, uint32_t rtp, std::optional<int64_t> receive_stamp, bool key, int64_t capture_age=-1, bool require_capture=false) {
    rtp_age=rtp_.age(now,rtp);
    packet_age=receive_stamp&&*receive_stamp<=now?now-*receive_stamp:-1;
    age=std::max({rtp_age,packet_age,capture_age});
    if(require_capture&&capture_age<0)return Result::waiting_capture;
    if(age>FrameDeadline::max_age_ms){waiting_key_=true;return Result::expired;}
    if(waiting_key_&&!key)return Result::waiting_key;
    if(key)waiting_key_=false;
    return Result::pass;
  }
  int64_t age=0,rtp_age=0,packet_age=-1;
 private:
  FrameDeadline rtp_;
  bool waiting_key_;
};
// Absolute capture timestamps preserve the capturer clock across RTP streams.
// Only clock differences are used; sender and receiver epochs need not agree.
class CaptureDeadline {
 public:
  int64_t sample(int64_t now,int64_t capture) {
    std::lock_guard lock(mutex_);
    const auto offset=now-capture;
    if(!minimum_||offset<*minimum_)minimum_=offset;
    return offset-*minimum_;
  }
  bool ready(){std::lock_guard lock(mutex_);return minimum_.has_value();}
 private:
  std::mutex mutex_;
  std::optional<int64_t> minimum_;
};
}
