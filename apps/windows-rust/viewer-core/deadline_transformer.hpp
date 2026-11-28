#pragma once
#include "api/frame_transformer_interface.h"
#include "rdpplus/frame_deadline.hpp"
#include "system_wrappers/include/clock.h"
#include <functional>
#include <mutex>
#include <atomic>
// Discard late complete frames at the receiver's depacketizer boundary,
// before they enter its decode queue. A new media connection restores the stream.
class DeadlineTransformer : public webrtc::FrameTransformerInterface {
 public:
  DeadlineTransformer(bool require_first_key,std::shared_ptr<rdpplus::CaptureDeadline> capture,std::function<void(int64_t,const char*)> late):deadline_(require_first_key),require_capture_(require_first_key&&capture->ready()),capture_(std::move(capture)),late_(std::move(late)){}
  std::atomic<uint64_t> dropped{0};
  std::atomic<uint64_t> packet_deadline_dropped{0},receive_time_missing{0};
  std::atomic<uint64_t> waiting_key_dropped{0};
  std::atomic<uint64_t> capture_time_present{0},capture_time_missing{0};
  std::atomic<uint64_t> capture_missing_dropped{0};
  std::atomic<bool> needs_fresh_media{false};
  std::function<void(const char*,uint32_t,int64_t)> trace;
  void RegisterTransformedFrameCallback(webrtc::scoped_refptr<webrtc::TransformedFrameCallback> c) override {std::lock_guard lock(mutex_);callback_=std::move(c);}
  void RegisterTransformedFrameSinkCallback(webrtc::scoped_refptr<webrtc::TransformedFrameCallback> c,uint32_t) override {RegisterTransformedFrameCallback(std::move(c));}
  void UnregisterTransformedFrameCallback() override {std::lock_guard lock(mutex_);callback_=nullptr;}
  void UnregisterTransformedFrameSinkCallback(uint32_t) override {UnregisterTransformedFrameCallback();}
  void Transform(std::unique_ptr<webrtc::TransformableFrameInterface> f) override {
    webrtc::scoped_refptr<webrtc::TransformedFrameCallback> callback;
    int64_t age,rtp_age,receive_age,capture_age=-1;
    bool report=false;
    bool missing_capture=false;
    {
      std::lock_guard lock(mutex_);
      const auto receive=f->ReceiveTime();
      const auto stamp=receive&&receive->IsFinite()?std::optional<int64_t>(receive->ms()):std::nullopt;
      if(!stamp)receive_time_missing++;
      const auto now=webrtc::Clock::GetRealTimeClock()->TimeInMilliseconds();
      const auto capture=f->CaptureTime();
      if(capture&&capture->IsFinite()){capture_age=capture_->sample(now,capture->ms());capture_time_present++;}
      else capture_time_missing++;
      const bool key=static_cast<webrtc::TransformableVideoFrameInterface*>(f.get())->IsKeyFrame();
      if(key && !first_key_) {first_key_=true;if(trace)trace("key_complete",f->GetTimestamp(),now);}
      const auto result=deadline_.sample(now,f->GetTimestamp(),stamp,key,capture_age,require_capture_);
      age=deadline_.age;
      rtp_age=deadline_.rtp_age;receive_age=deadline_.packet_age;
      if(result!=rdpplus::ReceiverFrameGate::Result::pass){
        if(deadline_.packet_age>rdpplus::FrameDeadline::max_age_ms)packet_deadline_dropped++;
        needs_fresh_media=true;
        if(result==rdpplus::ReceiverFrameGate::Result::waiting_key){waiting_key_dropped++;}
        report=!blocked_;blocked_=true;
        if(result==rdpplus::ReceiverFrameGate::Result::waiting_capture){missing_capture=true;capture_missing_dropped++;}
        dropped++;
      }
      else {blocked_=false;needs_fresh_media=false;callback=callback_;if(!first_pass_){first_pass_=true;if(trace)trace("gate_pass",f->GetTimestamp(),now);}}
    }
    if(report){const auto reason=std::string(missing_capture?"capture_clock_missing":"expired")+" rtp_age_ms="+std::to_string(rtp_age)+" receive_age_ms="+std::to_string(receive_age)+" capture_age_ms="+std::to_string(capture_age);late_(age,reason.c_str());}
    if(callback)callback->OnTransformedFrame(std::move(f));
  }
 private:
  std::mutex mutex_;
  webrtc::scoped_refptr<webrtc::TransformedFrameCallback> callback_;
  rdpplus::ReceiverFrameGate deadline_;
  bool require_capture_;
  std::shared_ptr<rdpplus::CaptureDeadline> capture_;
  std::function<void(int64_t,const char*)> late_;
  bool blocked_=false;
  bool first_key_=false,first_pass_=false;
};
