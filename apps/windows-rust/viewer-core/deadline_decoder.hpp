#pragma once
#include "rdpplus/frame_deadline.hpp"
#include "system_wrappers/include/clock.h"
#include "modules/video_coding/include/video_error_codes.h"
// Returning a decode error invokes WebRTC's existing keyframe/PLI path. The
// decoder stops accepting delta frames until a fresh keyframe arrives.
class DeadlineDecoder final : public webrtc::VideoDecoder {
 public:
  explicit DeadlineDecoder(std::unique_ptr<webrtc::VideoDecoder> decoder):decoder_(std::move(decoder)){}
  bool Configure(const Settings& s) override {settings_=s;deadline_.reset();waiting_=false;return decoder_->Configure(s);}
  int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* c) override {return decoder_->RegisterDecodeCompleteCallback(c);}
  DecoderInfo GetDecoderInfo() const override {return decoder_->GetDecoderInfo();}
  int32_t Release() override {return decoder_->Release();}
  int32_t Decode(const webrtc::EncodedImage& image,int64_t render) override {
    const auto age=deadline_.age(webrtc::Clock::GetRealTimeClock()->TimeInMilliseconds(),image.RtpTimestamp());
    if(age>rdpplus::FrameDeadline::max_age_ms){
      if(!waiting_)std::cerr<<"FRAME_DEADLINE age_ms="<<age<<" action=discard_request_keyframe\n";
      waiting_=true;return WEBRTC_VIDEO_CODEC_ERROR;
    }
    if(waiting_){
      if(image._frameType!=webrtc::VideoFrameType::kVideoFrameKey)return WEBRTC_VIDEO_CODEC_ERROR;
      decoder_->Release();if(!decoder_->Configure(settings_))return WEBRTC_VIDEO_CODEC_ERROR;
      waiting_=false;
    }
    return decoder_->Decode(image,render);
  }
 private:
  std::unique_ptr<webrtc::VideoDecoder> decoder_;
  Settings settings_;
  rdpplus::FrameDeadline deadline_;
  bool waiting_=false;
};
