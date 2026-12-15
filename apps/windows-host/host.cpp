#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <io.h>
#include <iomanip>
#include <tuple>
#include <share.h>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "rdpplus/protocol.hpp"
#include "rdpplus/media_request.hpp"
#include "rdpplus/display.hpp"
#include "rdpplus/quality.hpp"
#include "rdpplus/path_policy.hpp"
#include "rdpplus/resilience.hpp"
#include "rdpplus/scale_ladder.hpp"
#include "rdpplus/connection_grace.hpp"
#include "rdpplus/cursor_image.hpp"
#include "unicode_input.hpp"
#include "mouse_input.hpp"
#include "touch_input.hpp"
#include <timeapi.h>
#include "api/create_peerconnection_factory.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video/i420_buffer.h"
#include "api/make_ref_counted.h"
#include "media/base/video_broadcaster.h"
#include "modules/desktop_capture/desktop_capturer.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_capture_types.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "modules/desktop_capture/mouse_cursor.h"
#include "modules/desktop_capture/win/cursor.h"
#include "pc/video_track_source.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/time_utils.h"
#include "rtc_base/win32_socket_init.h"
#include "libyuv.h"
#include "api/audio_options.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtcstats_objects.h"
#include "api/environment/deprecated_global_field_trials.h"
#include "rdpplus/congestion_config.hpp"
#include "rdpplus/pointer_sequence.hpp"
#include "loopback_audio.hpp"
#include "virtual_camera.hpp"
#include "nvenc_encoder.hpp"
#include "fec_controller.hpp"
#include "log_prefix.hpp"

using namespace std::chrono_literals;
namespace rp = rdpplus;
static std::atomic<bool> running{true};
#ifdef RDPPLUS_MEDIA_TEST_HOST
static constexpr bool media_test_host = true;
#else
static constexpr bool media_test_host = false;
#endif
static BOOL WINAPI stop_handler(DWORD) { running=false;return TRUE; }
static int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#include "controller.hpp"
#include "ice_config.hpp"
#include "rdpt_host.hpp"
#include "managed_launch.hpp"
#include "input_desktop.hpp"
#include "system_relay.hpp"
static const bool system_host=running_as_system();

class Http {
 public:
  explicit Http(const std::string& filename) {
    std::ifstream in(filename);std::string address,mode;std::getline(in,address);std::getline(in,token_);std::getline(in,mode);public_=mode=="public";
    if (!address.starts_with("http://127.0.0.1:") || token_.size()!=43) throw std::runtime_error("Invalid host.conf; launch the signal service first");
    const int port=std::stoi(address.substr(17));
    if(port<1||port>65535)throw std::runtime_error("Invalid local signal port");
    session_=WinHttpOpen(L"RDPPlus/0.1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0);
    if(!session_)throw std::runtime_error("WinHttpOpen failed");
    WinHttpSetTimeouts(session_,1000,1000,public_?12000:5000,public_?12000:5000);
    connection_=WinHttpConnect(session_,L"127.0.0.1",INTERNET_PORT(port),0);
    if(!connection_)throw std::runtime_error("WinHttpConnect failed");
  }
  ~Http(){if(connection_)WinHttpCloseHandle(connection_);if(session_)WinHttpCloseHandle(session_);}
  IceConfig ice() {
    if(!public_)return {};
    auto [code,body]=request(L"GET","/v1/ice");
    if(code!=200)throw std::runtime_error("Unable to obtain authenticated TURN credentials");
    return IceConfig::parse(body);
  }
  std::pair<int,std::string> request(const wchar_t* method,const std::string& path,const std::string& body={}) {
    std::wstring wide(path.begin(),path.end());
    HINTERNET req=WinHttpOpenRequest(connection_,method,wide.c_str(),nullptr,nullptr,WINHTTP_DEFAULT_ACCEPT_TYPES,0);
    if(!req)return {0,{}};
    std::string h="Authorization: Bearer "+token_+"\r\nContent-Type: application/sdp\r\n";
    std::wstring headers(h.begin(),h.end());std::pair<int,std::string> result{0,{}};
    if(WinHttpSendRequest(req,headers.c_str(),DWORD(-1),body.empty()?nullptr:const_cast<char*>(body.data()),DWORD(body.size()),DWORD(body.size()),0)&&WinHttpReceiveResponse(req,nullptr)) {
      DWORD status=0,size=sizeof(status);WinHttpQueryHeaders(req,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,nullptr,&status,&size,nullptr);result.first=int(status);
      char buffer[4096];DWORD read=0;
      while(WinHttpReadData(req,buffer,sizeof(buffer),&read)&&read) {
        if(result.second.size()+read>262144){result={0,{}};break;}result.second.append(buffer,read);
      }
    }
    WinHttpCloseHandle(req);return result;
  }
 bool is_public()const{return public_;}
 private:HINTERNET session_=nullptr,connection_=nullptr;std::string token_;bool public_=false;
};

class DesktopSource : public webrtc::VideoTrackSource, public webrtc::DesktopCapturer::Callback {
 public:
  explicit DesktopSource(bool synthetic=false,rp::Quality quality={}):VideoTrackSource(false),synthetic_(synthetic),quality_(quality){network_bps=0;}
  rp::Quality quality()const{return quality_;}
  ~DesktopSource() override { stop(); }
  bool is_screencast() const override {return true;}
  void start(){thread_=std::thread([this]{
    struct TimerResolution{TimerResolution(){timeBeginPeriod(1);}~TimerResolution(){timeEndPeriod(1);}} timer_resolution;
    if(synthetic_){
      const bool full=media_test_host&&std::getenv("RDPPLUS_TEST_FULLHD");const int w=full?1920:640,h=full?1080:360;
      const bool latency=media_test_host&&std::getenv("RDPPLUS_TEST_LATENCY");
      {std::lock_guard lock(geometry_mutex_);geometry_={w,h,0,0,w,h};}
      // Prebuild the benchmark pattern so its generator doesn't throttle the
      // encoder being measured. Buffers are immutable after publication.
      std::vector<webrtc::scoped_refptr<webrtc::I420Buffer>> patterns;
      if(full)for(int phase=0;phase<(latency?32:16);++phase){
        auto b=webrtc::I420Buffer::Create(w,h);
        for(int y=0;y<h;++y)for(int x=0;x<w;++x)b->MutableDataY()[y*b->StrideY()+x]=(latency&&x<64&&y<64)?(phase>=16?235:16):uint8_t(40+((x/8+y/8+phase%16)%160));
        memset(b->MutableDataU(),90,b->StrideU()*h/2);memset(b->MutableDataV(),170,b->StrideV()*h/2);
        if(latency)for(int y=0;y<32;++y){memset(b->MutableDataU()+y*b->StrideU(),128,32);memset(b->MutableDataV()+y*b->StrideV(),128,32);}
        patterns.push_back(b);
      }
      auto deadline=std::chrono::steady_clock::now();
      while(!stopping_){
        auto buffer=full?patterns[frames.load()%16+(latency?test_marker.load()*16:0)]:webrtc::I420Buffer::Create(w,h);
        if(!full){
        memset(buffer->MutableDataY(),80+(frames.load()%80),buffer->StrideY()*h);
        // Distinct frame edges expose cropping/rotation in Android screenshots.
        for(int y=0;y<h;++y)for(int x=0;x<w;++x){
          if(x<12||x>=w-12||y<12||y>=h-12)buffer->MutableDataY()[y*buffer->StrideY()+x]=(x<w/2?220:30);
        }
        memset(buffer->MutableDataU(),90,buffer->StrideU()*h/2);memset(buffer->MutableDataV(),170,buffer->StrideV()*h/2);
        }
        broadcaster_.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(buffer).set_timestamp_us(webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build());
        frames++;deadline+=std::chrono::microseconds(1000000/quality_.fps);auto current=std::chrono::steady_clock::now();if(deadline<current)deadline=current;std::this_thread::sleep_until(deadline);
      }return;
    }
    if(run_gpu())return;
    auto options=webrtc::DesktopCaptureOptions::CreateDefault();options.set_allow_directx_capturer(true);
    options.set_prefer_cursor_embedded(false);
    auto capturer=webrtc::DesktopCapturer::CreateScreenCapturer(options);
    if(!capturer||!capturer->SelectSource(webrtc::kFullDesktopScreenId)){failed=true;return;}
    capturer->Start(this);
    auto deadline=std::chrono::steady_clock::now();
    while(!stopping_){if(system_host)follow_input_desktop();capture_started_us_=webrtc::TimeMicros();capturer->CaptureFrame();deadline+=frame_interval();auto current=std::chrono::steady_clock::now();if(deadline<current)deadline=current;std::this_thread::sleep_until(deadline);}
  });}
  // Event-driven GPU capture. Returns false when the CPU path must take over
  // (unsupported display setup, or duplication that cannot be recovered).
  bool run_gpu(){
    if(const char* mode=std::getenv("RDPPLUS_CAPTURE");mode&&std::string(mode)=="cpu"){std::cout<<"CAPTURE cpu reason=forced\n";return false;}
    if(!NvEncoder::available()){std::cout<<"CAPTURE cpu reason=no_nvenc\n";return false;}
    GpuDesktop gpu;auto reason=gpu.open(quality_.width,quality_.height);
    if(!reason.empty()){std::cout<<"CAPTURE cpu reason="<<reason<<'\n';return false;}
    {std::lock_guard lock(geometry_mutex_);geometry_={gpu.width,gpu.height,gpu.origin_x,gpu.origin_y,gpu.source_width,gpu.source_height};}
    cursor_embedded=false;
    std::cout<<"CAPTURE gpu "<<gpu.width<<"x"<<gpu.height<<" from "<<gpu.source_width<<"x"<<gpu.source_height<<'\n';
    // Benchmark only: convert the last desktop image every interval even when idle.
    const bool bench=std::getenv("RDPPLUS_BENCH_CONVERT")!=nullptr;
    using clock=std::chrono::steady_clock;
    // After a change, keep re-encoding at full rate briefly so NVENC refines
    // the image; then a 10 FPS keepalive bounds keyframe recovery while idle.
    const auto refine=std::chrono::milliseconds(300),keepalive=std::chrono::milliseconds(100);
    webrtc::scoped_refptr<D3DFrame> last;clock::time_point last_change{},last_sent{},next{};
    auto lost_since=clock::time_point{};auto convert_since=clock::time_point{};bool convert_pending=false;int64_t pending_capture_us=0;int applied_level=0;
    auto emit=[&](const webrtc::scoped_refptr<D3DFrame>& frame,int64_t captured_us){
      broadcaster_.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(frame).set_timestamp_us(captured_us).set_rotation(webrtc::kVideoRotation_0).build());
      // Keep a fixed cadence while frames flow; restart it after an idle gap.
      const auto interval=frame_interval();
      frames++;last_sent=clock::now();next+=interval;if(next<last_sent)next=last_sent+interval;
    };
    while(!stopping_){
      if(last&&!convert_pending)std::this_thread::sleep_until(next);
      // Retain the copied desktop and output slot across retries, including the
      // last update before the desktop goes idle. Resize only between frames.
      if(int level=convert_pending?applied_level:scale_step(gpu.width,gpu.height);level!=applied_level){
        // Only the encoded size changes; geometry_ stays the full capture size.
        if(gpu.resize(rp::ScaleLadder::width(gpu.width,level),rp::ScaleLadder::width(gpu.height,level))){
          applied_level=level;
          // Re-send the current image at the new size so an idle desktop does not keep the old one.
          if(last){
            convert_pending=true;convert_since=clock::now();pending_capture_us=webrtc::TimeMicros();
          }
        }else{std::cout<<"SCALE resize_failed level="<<level<<'\n';ladder_->hold(applied_level);}
      }
      auto now=clock::now();
      if(convert_pending){
        if(auto frame=gpu.convert(std::chrono::milliseconds(2))){
          last=frame;last_change=clock::now();emit(frame,pending_capture_us);
          convert_pending=false;convert_since={};lost_since={};
        }else if(gpu.failed()||now-convert_since>std::chrono::seconds(2)){
          std::cout<<"CAPTURE cpu reason=conversion_failed\n";return false;
        }else{
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        continue;
      }
      auto due=!last?now+std::chrono::milliseconds(50):now-last_change<refine?now:last_sent+keepalive;
      auto wait=std::clamp<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(due-now).count(),0,50);
      auto result=gpu.acquire(UINT(wait));
      if(result==GpuDesktop::Result::changed||(bench&&last&&result!=GpuDesktop::Result::lost&&result!=GpuDesktop::Result::error)){
        convert_since=clock::now();convert_pending=true;pending_capture_us=webrtc::TimeMicros();
        continue;
      }
      if(result==GpuDesktop::Result::lost||result==GpuDesktop::Result::error){
        // Desktop switches and mode changes invalidate duplication; retry for 2 s.
        if(lost_since==clock::time_point{})lost_since=clock::now();
        if(clock::now()-lost_since>std::chrono::seconds(2)){std::cout<<"CAPTURE cpu reason=duplication_lost\n";return false;}
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        gpu.reopen();continue;
      }
      if(last&&clock::now()>=due)emit(last,webrtc::TimeMicros());
    }
    return true;
  }
  void stop(){stopping_=true;if(thread_.joinable())thread_.join();}
  void cap_for_software(int max_w,int max_h,int max_fps){sw_cap_w_.store(max_w);sw_cap_h_.store(max_h);sw_cap_fps_.store(max_fps);}
  std::chrono::microseconds frame_interval()const{
    const int sw_fps=sw_cap_fps_.load();
    const int base_fps=sw_fps>0?std::min(quality_.fps,sw_fps):quality_.fps;
    return std::chrono::microseconds(1000000/std::max(1,std::min({base_fps,network_fps.load(),path_fps.load()})));
  }
  void OnCaptureResult(webrtc::DesktopCapturer::Result result,std::unique_ptr<webrtc::DesktopFrame> frame) override {
    if(result!=webrtc::DesktopCapturer::Result::SUCCESS||!frame){if(++errors_>180)failed=true;return;}errors_=0;
    const int sourceW=frame->size().width(),sourceH=frame->size().height();
    const double ratio=std::min({1.0,double(quality_.width)/sourceW,double(quality_.height)/sourceH});
    int baseW=std::max(2,int(sourceW*ratio)&~1),baseH=std::max(2,int(sourceH*ratio)&~1);
    {std::lock_guard lock(geometry_mutex_);geometry_={baseW,baseH,frame->top_left().x(),frame->top_left().y(),sourceW,sourceH};}
    cursor_embedded=frame->may_contain_cursor();
    const int level=scale_step(baseW,baseH);
    int w=rp::ScaleLadder::width(baseW,level),h=rp::ScaleLadder::width(baseH,level);
    const int sw_w=sw_cap_w_.load(),sw_h=sw_cap_h_.load();
    if(sw_w>0&&sw_h>0&&(w>sw_w||h>sw_h)){
      const double sw_scale=std::min(double(sw_w)/w,double(sw_h)/h);
      w=std::max(2,int(w*sw_scale)&~1);
      h=std::max(2,int(h*sw_scale)&~1);
    }
    auto i420=webrtc::I420Buffer::Create(w,h);
    auto data=frame->data();int stride=frame->stride();
    if(w!=sourceW||h!=sourceH){scaled_.resize(size_t(w)*h*4);libyuv::ARGBScale(data,stride,sourceW,sourceH,scaled_.data(),w*4,w,h,libyuv::kFilterBilinear);data=scaled_.data();stride=w*4;}
    libyuv::ARGBToI420(data,stride,i420->MutableDataY(),i420->StrideY(),i420->MutableDataU(),i420->StrideU(),i420->MutableDataV(),i420->StrideV(),w,h);
    auto video=webrtc::VideoFrame::Builder().set_video_frame_buffer(i420).set_timestamp_us(capture_started_us_?capture_started_us_:webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build();
    broadcaster_.OnFrame(video);frames++;
  }
  rp::DisplayGeometry geometry(){std::lock_guard lock(geometry_mutex_);return geometry_;}
  std::atomic<bool> cursor_embedded{false};
  std::atomic<unsigned> test_marker{0};
  std::atomic<bool> failed{false};std::atomic<uint64_t> frames{0};
 protected:webrtc::VideoSourceInterface<webrtc::VideoFrame>* source()override{return &broadcaster_;}
 private:
  // The encoded size follows the send rate (see scale_ladder.hpp); capture thread only.
  int scale_step(int base_width,int base_height){
    if(!ladder_||!ladder_->same_base(base_width,base_height))ladder_.emplace(base_width,base_height,quality_.fps,quality_.bitrate);
    static const uint32_t forced=[]{const char* v=std::getenv("RDPPLUS_TEST_TARGET_KBPS");return v?uint32_t(std::atoi(v))*1000u:0u;}();
    const uint32_t target=forced?forced:network_bps.load();
    const int previous=ladder_->level();
    if(auto level=ladder_->update(now_ms(),target))std::cout<<"SCALE level="<<*level<<' '<<rp::ScaleLadder::percent[*level]<<"% "<<ladder_->width(*level)<<'x'<<ladder_->height(*level)<<" target_kbps="<<target/1000<<" reason="<<(*level<previous?"rate_recovered":"rate_sustained_low")<<'\n';
    return ladder_->level();
  }
  std::optional<rp::ScaleLadder> ladder_;
  std::mutex geometry_mutex_;rp::DisplayGeometry geometry_;webrtc::VideoBroadcaster broadcaster_;std::thread thread_;std::atomic<bool> stopping_{false};std::atomic<int> sw_cap_fps_{0},sw_cap_w_{0},sw_cap_h_{0};bool synthetic_;rp::Quality quality_;int errors_=0;std::vector<uint8_t> scaled_;int64_t capture_started_us_=0;
};

class SetDescription : public webrtc::SetSessionDescriptionObserver {
 public:explicit SetDescription(std::function<void(bool)> done):done_(std::move(done)){}
  void OnSuccess()override{done_(true);}void OnFailure(webrtc::RTCError error)override{std::cerr<<"SDP: "<<error.message()<<'\n';done_(false);}
 private:std::function<void(bool)> done_;
};
class CreateDescription : public webrtc::CreateSessionDescriptionObserver {
 public:explicit CreateDescription(std::function<void(webrtc::SessionDescriptionInterface*)> done):done_(std::move(done)){}
  void OnSuccess(webrtc::SessionDescriptionInterface* sdp)override{done_(sdp);}
  void OnFailure(webrtc::RTCError error)override{std::cerr<<"Answer: "<<error.message()<<'\n';done_(nullptr);}
 private:std::function<void(webrtc::SessionDescriptionInterface*)> done_;
};

#include "clipboard_channel.hpp"

// Forwards one data channel's events to its session.
class ChannelEvents : public webrtc::DataChannelObserver {
 public:
  ChannelEvents(std::function<void(const webrtc::DataBuffer&)> message,std::function<void()> state):message_(std::move(message)),state_(std::move(state)){}
  void OnMessage(const webrtc::DataBuffer& buffer)override{message_(buffer);}
  void OnStateChange()override{state_();}
  void OnBufferedAmountChange(uint64_t)override{}
 private:std::function<void(const webrtc::DataBuffer&)> message_;std::function<void()> state_;
};
// A failed relay allocation explains missing candidates; only the transport and code are logged, never an address.
inline void log_candidate_error(const char* which,const std::string& url,int code){
  std::cout<<"CANDIDATE_ERROR "<<which<<' '<<(url.find("transport=tcp")!=std::string::npos?"TURN_TCP":url.find("transport=udp")!=std::string::npos?"TURN_UDP":"OTHER")<<' '<<code<<'\n';
}
// Events of the TCP-relayed backup connection, which carries input and path signaling.
class BackupEvents : public webrtc::PeerConnectionObserver {
 public:
  std::function<void(webrtc::scoped_refptr<webrtc::DataChannelInterface>)> channel;
  std::function<void()> gathered;
  const char* label="aux";
  std::function<void(webrtc::PeerConnectionInterface::PeerConnectionState)> connection;
  std::function<void(webrtc::scoped_refptr<webrtc::RtpReceiverInterface>)> add_track,remove_track;
  void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> dc)override{channel(dc);}
  void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState state)override{if(state==webrtc::PeerConnectionInterface::kIceGatheringComplete)gathered();}
  void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState state)override{connection(state);}
  void OnAddTrack(webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver,const std::vector<webrtc::scoped_refptr<webrtc::MediaStreamInterface>>& )override{if(add_track)add_track(receiver);}
  void OnRemoveTrack(webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver)override{if(remove_track)remove_track(receiver);}
  void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState)override{}
  void OnIceCandidate(const webrtc::IceCandidateInterface*)override{}
  void OnIceCandidateError(const std::string&,int,const std::string& url,int code,const std::string&)override{log_candidate_error(label,url,code);}
};
// One line of what congestion control sees on the media path, so a low rate
// can be traced to loss, delay or the estimate itself. Holds no session state:
// the report may arrive after the session is gone.
class RateStats : public webrtc::RTCStatsCollectorCallback {
 public:
  explicit RateStats(const char* path,std::shared_ptr<std::atomic<int>> stable={}):path_(path),stable_(std::move(stable)){}
  void OnStatsDelivered(const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report)override{
    std::optional<double> available,rtt,loss,target;std::optional<uint32_t> nack,pli,fir;std::optional<uint64_t> retransmitted_bytes;std::string limit="-";
    std::optional<bool> relayed;
    for(auto* pair:report->GetStatsOfType<webrtc::RTCIceCandidatePairStats>())
      if(pair->nominated.value_or(false)&&pair->state.value_or("")=="succeeded"){
        if(pair->available_outgoing_bitrate)available=pair->available_outgoing_bitrate;
        if(pair->current_round_trip_time)rtt=pair->current_round_trip_time;
        bool relay=false;
        for(const auto& cid:{pair->local_candidate_id,pair->remote_candidate_id}){
          if(!cid)continue;const webrtc::RTCStats* candidate=report->Get(*cid);if(!candidate)continue;
          if(candidate->type()==webrtc::RTCLocalIceCandidateStats::kType){auto* c=static_cast<const webrtc::RTCLocalIceCandidateStats*>(candidate);if(c->candidate_type=="relay")relay=true;}
          else if(candidate->type()==webrtc::RTCRemoteIceCandidateStats::kType){auto* c=static_cast<const webrtc::RTCRemoteIceCandidateStats*>(candidate);if(c->candidate_type=="relay")relay=true;}
        }
        relayed=relay;
      }
    for(auto* out:report->GetStatsOfType<webrtc::RTCOutboundRtpStreamStats>())
      if(out->kind.value_or("")=="video"&&out->active.value_or(true)&&out->target_bitrate){target=out->target_bitrate;limit=out->quality_limitation_reason.value_or("-");nack=out->nack_count;pli=out->pli_count;fir=out->fir_count;retransmitted_bytes=out->retransmitted_bytes_sent;}
    for(auto* in:report->GetStatsOfType<webrtc::RTCRemoteInboundRtpStreamStats>())if(in->kind.value_or("")=="video"&&in->fraction_lost)loss=in->fraction_lost;
    // Only the active media path's report reaches here; keep the last path when the pair is not known yet.
    // Stats arrive once a second on the signaling thread, so the state below is not shared.
    static std::optional<bool> last_relayed;static rp::ResilienceController resilience;static std::string last_state;
    if(relayed)last_relayed=*relayed;
    const auto decision=resilience.update(now_ms(),rtt,loss,target,pli);
    auto cap=rp::path_cap(last_relayed.value_or(false));
    cap.fps=std::min(cap.fps,decision.fps);
    if(decision.bps)cap.bps=cap.bps?std::min(cap.bps,decision.bps):decision.bps;
    keyframe_gap_us=decision.keyframe_gap_us;
    const bool fps_changed=path_fps.exchange(cap.fps)!=cap.fps,bps_changed=path_bps.exchange(cap.bps)!=cap.bps;
    if(fps_changed||bps_changed||last_state!=decision.state){
      last_state=decision.state;
      std::cout<<"PATH_CAP relayed="<<(last_relayed.value_or(false)?1:0)<<" state="<<decision.state<<" fps="<<cap.fps<<" bps="<<cap.bps
               <<" queue_ms="<<int(resilience.queue_delay_ms())<<" keyframe_gap_ms="<<decision.keyframe_gap_us/1000<<'\n';
    }
    if(!target&&!available)return;
    if(stable_ && target && *target>0 && (!loss || *loss<.02))stable_->store(std::max(stable_->load(),int(*target)));
    auto kbps=[](std::optional<double> v){return v?std::to_string(int64_t(*v/1000)):std::string("-");};
    std::ostringstream line;line<<std::fixed<<std::setprecision(1);
    line<<"RATE path="<<path_<<" target_kbps="<<kbps(target)<<" estimate_kbps="<<kbps(available)<<" loss=";
    if(loss)line<<*loss*100<<'%';else line<<'-';
    line<<" rtt_ms=";if(rtt)line<<int(*rtt*1000);else line<<'-';
    line<<" limit="<<limit<<" fps_cap="<<network_fps.load()<<" path_fps="<<path_fps.load()<<" nack_count="<<(nack?std::to_string(*nack):"unknown")<<" pli_count="<<(pli?std::to_string(*pli):"unknown")<<" fir_count="<<(fir?std::to_string(*fir):"unknown")<<" retransmitted_bytes_sent="<<(retransmitted_bytes?std::to_string(*retransmitted_bytes):"unknown")<<" fec_bytes_sent=unavailable source=RTCOutboundRtpStreamStats\n";std::cout<<line.str();
  }
 private:const char* path_;std::shared_ptr<std::atomic<int>> stable_;
};

// RDPT video (rdpt_host.hpp) prefers NVENC and falls back to Media Foundation H.264; RDPPLUS_RDPT=off keeps every session on WebRTC video.
static bool rdpt_supported(){
  static const bool ok=[]{
    const char* v=std::getenv("RDPPLUS_RDPT");if(v&&std::string(v)=="off")return false;
    if(media_test_host&&!std::getenv("RDPPLUS_TEST_RDPT"))return false;
    return NvEncoder::available()||MfH264Encoder::available();
  }();
  return ok;
}
inline std::string rdpt_reason(const std::string& text){
  std::string out;for(char c:text){if(out.size()>=32)break;if((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_')out+=c;}
  return out.empty()?"unknown":out;
}
class HostSession : public webrtc::PeerConnectionObserver, public webrtc::DataChannelObserver {
 public:
  HostSession(webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory,webrtc::scoped_refptr<DesktopSource> desktop,const std::string& offer,const IceConfig& ice={},bool require_rdpt=false):desktop_(std::move(desktop)),factory_(factory),ice_(ice),require_rdpt_(require_rdpt),rdpt_strict_(require_rdpt){
    if(ice_.tcp_only())capabilities_|=8;
    // 64: RDPT video over its own UDP path. Where the account forces relaying, RDPT still runs
    // through the RDPT relay alone (no direct candidates), so only clients that bring one get it.
    if(rdpt_supported())capabilities_|=64;
    webrtc::SdpParseError parse;auto description=webrtc::CreateSessionDescription(webrtc::SdpType::kOffer,offer,&parse);
    if(!description)throw std::runtime_error("Invalid SDP: "+parse.description);
    if(media_test_host){
      int candidates=0,relays=0;std::istringstream lines(offer);std::string line;
      while(std::getline(lines,line))if(line.starts_with("a=candidate:")){candidates++;if(line.find(" typ relay")!=std::string::npos)relays++;}
      std::cout<<"Offer candidates="<<candidates<<" relay="<<relays<<'\n';
    }
    if(BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(&epoch_),sizeof(epoch_),BCRYPT_USE_SYSTEM_PREFERRED_RNG)!=0)throw std::runtime_error("Random generation failed");
    if(!epoch_)epoch_=1;input_sequence_.reset(epoch_);pointer_sequence_.reset(epoch_);
    webrtc::PeerConnectionInterface::RTCConfiguration config;config.sdp_semantics=webrtc::SdpSemantics::kUnifiedPlan;
    ice.apply(config);
    auto result=factory->CreatePeerConnectionOrError(config,webrtc::PeerConnectionDependencies(this));
    if(!result.ok())throw std::runtime_error(result.error().message());pc_=result.MoveValue();
    if(media_test_host)std::cout<<"TEST_PHASE peer created\n";
    auto track=video_track_=factory->CreateVideoTrack(desktop_,"desktop");
    if(media_test_host)std::cout<<"TEST_PHASE track created\n";
    auto added=pc_->AddTrack(track,{"desktop"});if(!added.ok())throw std::runtime_error(added.error().message());
    if(media_test_host)std::cout<<"TEST_PHASE track added\n";
    sender_=added.value();
    if(offer.find("\nm=audio ")!=std::string::npos){
      webrtc::AudioOptions options;options.echo_cancellation=false;options.auto_gain_control=false;options.noise_suppression=false;options.highpass_filter=false;
      auto audio=audio_track_=factory->CreateAudioTrack("system-audio",factory->CreateAudioSource(options).get());
      auto audio_added=pc_->AddTrack(audio,{"desktop"});
      if(!audio_added.ok())throw std::runtime_error("System audio track failed");
      audio_sender_=audio_added.value();
      pc_->SetAudioPlayout(false);
    }
    auto set=webrtc::make_ref_counted<SetDescription>([this](bool ok){
      if(media_test_host)std::cout<<"TEST_PHASE remote description "<<ok<<'\n';
      if(!ok){fail("session_processing_failed");return;}
      auto create=webrtc::make_ref_counted<CreateDescription>([this](webrtc::SessionDescriptionInterface* sdp){
        if(media_test_host)std::cout<<"TEST_PHASE answer created\n";
        if(!sdp){fail("session_processing_failed");return;}
        auto local=webrtc::make_ref_counted<SetDescription>([this](bool done){
          if(!done){fail("session_processing_failed");return;}
          parameters_ready_=true;
          if(media_test_host)std::cout<<"TEST_PHASE local description ready\n";
        });pc_->SetLocalDescription(local.get(),sdp);
      });pc_->CreateAnswer(create.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
    });pc_->SetRemoteDescription(set.get(),description.release());
    if(media_test_host)std::cout<<"TEST_PHASE constructor finished\n";
  }
  ~HostSession(){
    if(remote_cam_track_&&virtual_cam_)remote_cam_track_->RemoveSink(virtual_cam_.get());
    remote_cam_track_=nullptr;remote_mic_track_=nullptr;virtual_cam_.reset();
    if(pointer_){pointer_->UnregisterObserver();pointer_->Close();pointer_=nullptr;}
    if(rdpt_){rdpt_->stop();rdpt_.reset();}
    fail("local_session_close");
    for(auto& dc:{channel_,signal_,backup_,backup_signal_,pointer_,pointer_backup_,rdpt_channel_})if(dc){dc->UnregisterObserver();dc->Close();}
    if(backup_pc_)backup_pc_->Close();
    for(auto* link:{&media_,&pending_})if(*link)(*link)->pc->Close();
    if(pc_)pc_->Close();std::lock_guard lock(input_mutex_);release_all();
  }
  // Credentials for relay allocations made later in a long session.
  // One bounded acknowledgement wait lets SCTP deliver the notice before PC close.
  static constexpr int64_t takeover_ack_ms=1000;
  std::atomic<bool> takeover_ack{false};
  void takeover(){
    std::lock_guard lock(input_mutex_);release_all();fail("session_takeover");
    const std::string notice="session-takeover";
    for(auto& dc:{channel_,backup_})if(open(dc))dc->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(notice.data(),notice.size()),false));
  }
  void update_ice(const IceConfig& ice){ice_=ice;}
  std::string answer(){std::lock_guard lock(answer_mutex_);return answer_;}
  void tick(){
    // Apply sender parameters after SDP's completion callback has unwound.
    // Calling the synchronous sender proxy from that callback can deadlock.
    if(parameters_ready_.exchange(false)){
      if(media_test_host)std::cout<<"TEST_PHASE sender parameters\n";
      if(!apply_quality(pc_,sender_))fail("session_processing_failed");
    }
    clipboard_.tick();
    if(virtual_cam_)virtual_cam_->tick();
    process_signals();
    activate_media();
    process_rdpt();
    if(require_rdpt_&&welcomed_&&!rdpt_channel_&&now_ms()-welcomed_at_>10000){
      std::cout<<"RDPT_REQUIRED_MISSING\n";
      fail("rdpt_required");
      std::lock_guard lock(input_mutex_);release_all();return;
    }
    // While RDPT carries video, WebRTC video stats are idle and must not steer the path caps.
    if(ready&&!rdpt_video_&&!rdpt_strict_&&now_ms()-rate_logged_>=1000){
      rate_logged_=now_ms();
      if(media_)media_->pc->GetStats(webrtc::make_ref_counted<RateStats>(media_->tcp?"tcp":"udp",stable_start_).get());
      else pc_->GetStats(webrtc::make_ref_counted<RateStats>("first",stable_start_).get());
    }
    std::lock_guard lock(input_mutex_);
    if(failed)return;
    if(!media_test_host&&welcomed_)touch_injector_.tick(now_ms(),system_host,[]{return follow_input_desktop();});
    // With the backup open, the client has time to move media to another connection;
    // once media has moved, the first connection only carries a copy of input.
    if(connection_grace_.expired(now_ms(),desktop_->quality().cellular?rp::ConnectionGrace::cellular_ms:rp::ConnectionGrace::fixed_ms)&&(!open(backup_)||(!media_&&now_ms()-media_lost_at_>60000))){fail("connection_recovery_timeout");release_all();return;}
    if(welcomed_&&!open(channel_)&&!open(backup_)){fail("input_channel_closed");release_all();return;}
    if(open(channel_)||(welcomed_&&open(backup_))){
      auto geometry=desktop_->geometry();
      if(!welcomed_&&geometry.width>0){
        geometry_=geometry;
        std::vector<uint8_t> p;rp::put(p,geometry.width,4);rp::put(p,geometry.height,4);send(rp::Type::welcome,p);welcomed_=true;welcomed_at_=now_ms();ready=true;last_received_=now_ms();
      }
      if(welcomed_&&geometry_!=geometry){fail("display_geometry_changed");release_all();return;}
      // Silence first releases held input, then waits out short Wi-Fi/relay stalls before ending the session.
      if(welcomed_&&now_ms()-last_received_>20000){fail("input_heartbeat_timeout");release_all();return;}
      if(welcomed_&&!silence_released_&&now_ms()-last_received_>4500){release_all();silence_released_=true;}
      if(welcomed_){
        if(media_test_host){
          // Synthetic cursor image so client tests can verify the subscription path.
          if(cursor_subscribed_&&!cursor_selected_){
            rp::CursorImage image{0,24,24,3,5,1024,std::vector<uint8_t>(24*24*4)};
            for(size_t i=0;i<image.bgra.size();i+=4){uint8_t a=uint8_t(64+(i/4)%192);image.bgra[i+2]=a;image.bgra[i+3]=a;}
            image.id=rp::cursor_id(image);auto chunks=rp::cursor_image_payloads(image);for(auto& c:chunks)send(rp::Type::cursor_image,c);
            cursor_cache_.insert(image.id);cursor_selected_=image.id;std::cout<<"TEST_CURSOR_IMAGE id="<<image.id<<" chunks="<<chunks.size()<<'\n';
          }
          std::vector<uint8_t> p;rp::put(p,input_sequence_.last(),8);rp::put(p,test_x_,4);rp::put(p,test_y_,4);rp::put(p,0,1);rp::put(p,1,1);rp::put(p,capabilities_,2);send_cursor(p);return;
        }
        CURSORINFO ci{sizeof(ci)};if(GetCursorInfo(&ci)){
          uint8_t shape=0;if(ci.hCursor==LoadCursor(nullptr,IDC_IBEAM))shape=1;else if(ci.hCursor==LoadCursor(nullptr,IDC_HAND))shape=2;else if(ci.hCursor==LoadCursor(nullptr,IDC_CROSS))shape=3;
          int x=geometry.remote_x(ci.ptScreenPos.x),y=geometry.remote_y(ci.ptScreenPos.y);
          bool visible=(ci.flags&CURSOR_SHOWING)&&!desktop_->cursor_embedded;
          if(cursor_subscribed_&&visible&&ci.hCursor)send_cursor_image(ci.hCursor,geometry);
          std::vector<uint8_t> p;rp::put(p,input_sequence_.last(),8);rp::put(p,uint32_t(x),4);rp::put(p,uint32_t(y),4);rp::put(p,shape,1);rp::put(p,visible?1:0,1);rp::put(p,capabilities_,2);send_cursor(p);
        }
      }
    }
  }
  void OnMessage(const webrtc::DataBuffer& buffer)override{
    std::lock_guard lock(input_mutex_);
    if(!buffer.binary && failed && std::string(reinterpret_cast<const char*>(buffer.data.data()),buffer.data.size())=="session-takeover-ack") {
      takeover_ack=true;return;
    }
    auto msg=rp::decode(std::span<const uint8_t>(buffer.data.data(),buffer.data.size()));
    if(failed)return;
    if(!buffer.binary||!msg){fail("invalid_input_message");release_all();return;}
    if(!welcomed_){fail("input_before_welcome");release_all();return;}
    if(geometry_!=desktop_->geometry()){fail("display_geometry_changed");release_all();return;}
    auto arrival=input_sequence_.arrive(*msg);
    if(arrival==rp::InputSequence::Arrival::invalid){fail("input_sequence_mismatch");release_all();return;}
    // Either channel proves the client is alive; the copy that arrives second is dropped.
    last_received_=now_ms();silence_released_=false;if(arrival==rp::InputSequence::Arrival::duplicate)return;
    auto p=msg->payload;
    // Record into a virtual desktop only. Return before every OS input path.
    if(media_test_host){
      switch(msg->type){
        case rp::Type::move:case rp::Type::button:case rp::Type::wheel:{
          int x=int32_t(rp::get(p,0,4)),y=int32_t(rp::get(p,4,4));
          if(!geometry_.contains(x,y)){fail("session_processing_failed");return;}test_x_=x;test_y_=y;
          if(msg->type==rp::Type::button&&p[9]==1&&std::getenv("RDPPLUS_TEST_LATENCY"))desktop_->test_marker.fetch_xor(1);
          std::cout<<"TEST_INPUT "<<int(msg->type)<<" "<<x<<" "<<y;
          if(msg->type==rp::Type::button)std::cout<<" "<<int(p[8])<<" "<<int(p[9]);
          std::cout<<'\n';break;
        }
        case rp::Type::key:std::cout<<"TEST_KEY "<<rp::get(p,0,2)<<" "<<int(p[2])<<'\n';break;
        case rp::Type::text:{
          auto events=unicode_input(p);if(!events){fail("session_processing_failed");return;}
          uint32_t hash=2166136261u;for(auto b:p)hash=(hash^b)*16777619u;
          for(size_t i=0;i<events->size();++i)if((*events)[i].type!=INPUT_KEYBOARD||(*events)[i].ki.wVk!=0||(*events)[i].ki.dwFlags!=(KEYEVENTF_UNICODE|(i%2?KEYEVENTF_KEYUP:0))){fail("session_processing_failed");return;}
          std::cout<<"TEST_TEXT units="<<p.size()/2<<" hash="<<hash<<'\n';break;
        }
        case rp::Type::ping:send(rp::Type::pong,std::vector<uint8_t>(p.begin(),p.end()));break;
        case rp::Type::release_all:std::cout<<"TEST_RELEASE_ALL\n";break;
        case rp::Type::cursor_subscribe:cursor_subscribed_=true;std::cout<<"TEST_CURSOR_SUBSCRIBE\n";break;
        case rp::Type::touch:{
          std::vector<TouchContact> contacts;
          if(!TouchInjector::parse_payload(p,geometry_,contacts)){fail("session_processing_failed");return;}
          std::cout<<"TEST_TOUCH count="<<contacts.size()<<'\n';break;
        }
        default:fail("session_processing_failed");break;
      }return;
    }
    auto position=[&](){
      int x=int32_t(rp::get(p,0,4)),y=int32_t(rp::get(p,4,4));
      if(!geometry_.contains(x,y))return false;
      auto input=absolute_mouse_input(geometry_.native_x(x),geometry_.native_y(y),GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN));
      return input&&inject(1,&*input);
    };
    switch(msg->type){
      case rp::Type::move:if(!position())fail("session_processing_failed");break;
      case rp::Type::button:{
        if(p[8]>4||p[9]>1||!position()){fail("session_processing_failed");break;}
        unsigned index=p[8];bool down=p[9]!=0;if(buttons_[index]==down)break;
        if(mouse_button(index,down))buttons_[index]=down;else fail("session_processing_failed");break;
      }
      case rp::Type::wheel:{
        if(!position()){fail("session_processing_failed");break;}
        for(int axis=0;axis<2;++axis){int32_t delta=int32_t(rp::get(p,8+axis*4,4));if(delta < -12000||delta>12000){fail("session_processing_failed");break;}if(delta){INPUT in{};in.type=INPUT_MOUSE;in.mi.dwFlags=axis?MOUSEEVENTF_WHEEL:MOUSEEVENTF_HWHEEL;in.mi.mouseData=DWORD(delta);if(!inject(1,&in))fail("input_injection_rejected");}}
        break;
      }
      case rp::Type::key:{
        auto code=uint16_t(rp::get(p,0,2));bool down=p[2]!=0,repeat=p[3]!=0;
        if(!(code&0xff)||(code&0xff)>0x7f||code>0x17f||p[2]>1||p[3]>1||(!down&&repeat)){fail("invalid_key_message");break;}
        if(down){if(keys_.contains(code)&&!repeat)break;if(keys_.size()>=64){fail("held_key_limit");break;}if(key(code,true))keys_.insert(code);else fail("session_processing_failed");}
        else if(keys_.contains(code)){if(key(code,false))keys_.erase(code);else fail("session_processing_failed");}break;
      }
      case rp::Type::release_all:release_all();break;
      case rp::Type::text:{
        auto events=unicode_input(p);if(!events){fail("session_processing_failed");break;}
        if(!inject(UINT(events->size()),events->data())){
          for(auto &event:*events)event.ki.dwFlags|=KEYEVENTF_KEYUP;
          inject(UINT(events->size()),events->data());
        }break;
      }
      case rp::Type::ping:send(rp::Type::pong,std::vector<uint8_t>(p.begin(),p.end()));break;
      case rp::Type::cursor_subscribe:cursor_subscribed_=true;break;
      case rp::Type::touch:{
        std::vector<TouchContact> contacts;
        if(!TouchInjector::parse_payload(p,geometry_,contacts)){fail("session_processing_failed");break;}
        if(system_host)follow_input_desktop();
        touch_injector_.inject(contacts,geometry_,system_host,[]{return follow_input_desktop();},now_ms());
        break;
      }
      default:fail("session_processing_failed");break;
    }
    if(failed)release_all();
  }
  void receive_pointer(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& dc,const webrtc::DataBuffer& b){
    std::lock_guard lock(input_mutex_);if(failed||!welcomed_)return;
    auto msg=rp::decode({b.data.data(),b.size()});
    if(!b.binary||!msg||msg->type!=rp::Type::pointer){fail("invalid_pointer_message");return;}
    auto p=msg->payload;const auto sent=int64_t(rp::get(p,8,8));
    const auto result=pointer_sequence_.arrive(msg->epoch,msg->sequence,sent,now_ms());
    if(result==rp::PointerSequence::Arrival::invalid){fail("invalid_pointer_sequence");return;}
    if(result!=rp::PointerSequence::Arrival::fresh)return;
    const auto x=int32_t(rp::get(p,0,4)),y=int32_t(rp::get(p,4,4));
    if(!geometry_.contains(x,y)){fail("invalid_pointer_position");return;}
    if(media_test_host){test_x_=x;test_y_=y;std::cout<<"TEST_POINTER seq="<<msg->sequence<<" x="<<x<<" y="<<y<<'\n';}
    else {auto in=absolute_mouse_input(geometry_.native_x(x),geometry_.native_y(y),GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN));if(!in||!inject(1,&*in)){fail("input_injection_rejected");return;}}
    const auto ack=rp::encode(rp::Type::pong,epoch_,msg->sequence,p.subspan(8,8));
    dc->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(ack.data(),ack.size()),true));
  }
  void OnStateChange()override{if(channel_&&channel_->state()==webrtc::DataChannelInterface::kClosed&&!open(backup_))fail("input_channel_closed");}
  void OnBufferedAmountChange(uint64_t)override{}
  void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState)override{}
  void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> channel)override{
    std::lock_guard lock(input_mutex_);
    if(channel->label()=="rdpplus-rdpt-v1"){
      // Optional: a refused RDPT channel leaves the session on WebRTC video.
      if(!welcomed_||rdpt_channel_||!(capabilities_&64)||!channel->ordered()||!channel->reliable()){channel->Close();return;}
      auto events=std::make_unique<ChannelEvents>([this](const webrtc::DataBuffer& b){
        if(b.binary||b.size()>8192)return;
        std::lock_guard lock(signal_mutex_);if(rdpt_inbox_.size()<16)rdpt_inbox_.emplace_back(b.data.cdata<char>(),b.size());
      },[this,channel]{
        if(channel->state()==webrtc::DataChannelInterface::kClosed){std::lock_guard lock(signal_mutex_);rdpt_inbox_.push_back("rdpt-stop channel_closed");}
      });
      channel->RegisterObserver(events.get());observers_.push_back(std::move(events));rdpt_channel_=channel;
      std::cout<<"RDPT_CHANNEL open\n";return;
    }
    if(channel->label()=="rdpplus-clipboard-v1"){if(!welcomed_||!clipboard_.attach(channel))fail("session_processing_failed");return;}
    if(channel->label()=="rdpplus-signal-v1"){if(!welcomed_||signal_||!(capabilities_&8))fail("session_processing_failed");else signal_=watch(channel,false);return;}
    if(channel->label()=="rdpplus-pointer-v1"){
      const bool bounded = channel->maxRetransmitsOpt()==0 || channel->maxPacketLifeTime()==50;
      if(!welcomed_||pointer_||channel->ordered()||channel->reliable()||!bounded){fail("invalid_pointer_channel");return;}
      auto events=std::make_unique<ChannelEvents>([this,channel](const webrtc::DataBuffer& b){receive_pointer(channel,b);},[]{});
      channel->RegisterObserver(events.get());observers_.push_back(std::move(events));pointer_=channel;return;
    }
    if(channel_||channel->label()!="rdpplus-input-v1"||!channel->ordered()||!channel->reliable()){fail("session_processing_failed");return;}channel_=channel;channel_->RegisterObserver(this);
  }
  void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState state)override{
    if(state==webrtc::PeerConnectionInterface::kIceGatheringComplete){
      std::string s;pc_->local_description()->ToString(&s);
      auto count=[&](const std::string& kind){size_t pos=0;unsigned n=0;const auto token=" typ "+kind;while((pos=s.find(token,pos))!=std::string::npos){++n;pos+=token.size();}return n;};
      std::cout<<"ICE local host="<<count("host")<<" srflx="<<count("srflx")<<" relay="<<count("relay")<<'\n';
      std::lock_guard lock(answer_mutex_);answer_=std::move(s);
    }
  }
  void OnIceCandidate(const webrtc::IceCandidateInterface*)override{}
  void OnAddTrack(webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver,const std::vector<webrtc::scoped_refptr<webrtc::MediaStreamInterface>>& )override{
    auto track=receiver?receiver->track():nullptr;
    if(!track)return;
    if(track->kind()==webrtc::MediaStreamTrackInterface::kAudioKind){
      remote_mic_track_=static_cast<webrtc::AudioTrackInterface*>(track.get());
      pc_->SetAudioPlayout(true);
      std::cout<<"REMOTE_MIC attached\n";
    }else if(track->kind()==webrtc::MediaStreamTrackInterface::kVideoKind){
      if(remote_cam_track_&&virtual_cam_)remote_cam_track_->RemoveSink(virtual_cam_.get());
      if(!virtual_cam_)virtual_cam_=std::make_unique<rp::host::ObsVirtualCamSink>();
      remote_cam_track_=static_cast<webrtc::VideoTrackInterface*>(track.get());
      remote_cam_track_->AddOrUpdateSink(virtual_cam_.get(),webrtc::VideoSinkWants());
      std::cout<<"REMOTE_CAM attached\n";
    }
  }
  void OnRemoveTrack(webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver)override{
    auto track=receiver?receiver->track():nullptr;
    if(!track)return;
    if(track.get()==remote_mic_track_.get()){
      remote_mic_track_=nullptr;
      pc_->SetAudioPlayout(false);
      std::cout<<"REMOTE_MIC detached\n";
    }else if(track.get()==remote_cam_track_.get()){
      if(virtual_cam_){remote_cam_track_->RemoveSink(virtual_cam_.get());virtual_cam_->close();}
      remote_cam_track_=nullptr;
      std::cout<<"REMOTE_CAM detached\n";
    }
  }
  void OnIceCandidateError(const std::string&,int,const std::string& url,int code,const std::string&)override{log_candidate_error("first",url,code);}
  void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState state)override{
    if(failed)return;
    // While the backup carries input, the client moves media to another path instead.
    if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed&&!open(backup_))fail("peer_failed");
    else if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected||state==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed){
      if(connection_grace_.begin(now_ms())){media_lost_at_=now_ms();std::cout<<"CONNECTION_RECOVERY_WAIT "<<(open(backup_)?"60000":"3000")<<"ms\n";}
    }else if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected){
      if(connection_grace_.clear())std::cout<<"CONNECTION_RECOVERED\n";
    }
  }
  std::atomic<bool> failed{false},ready{false};
 private:
  void fail(const char* reason){if(!failed.exchange(true))std::cerr<<"SESSION_END reason="<<reason<<" elapsed_ms="<<(now_ms()-started_)<<'\n';}
  bool inject(UINT count,INPUT* input){
    // A SYSTEM host follows the input desktop so UAC prompts and the lock screen accept input.
    if(system_host)follow_input_desktop();
    SetLastError(ERROR_SUCCESS);UINT sent=SendInput(count,input,sizeof(INPUT));DWORD error=GetLastError();
    if(sent==0&&system_host&&follow_input_desktop()){SetLastError(ERROR_SUCCESS);sent=SendInput(count,input,sizeof(INPUT));error=GetLastError();}
    if(sent!=count){
      if(!failed.load())std::cerr<<"INPUT_REJECTED win32="<<error<<" sent="<<sent<<" requested="<<count<<'\n';
      fail("input_injection_rejected");return false;
    }return true;
  }
  const int64_t started_=now_ms();
  rp::ConnectionGrace connection_grace_;
  ClipboardChannel clipboard_{media_test_host};
  bool key(uint16_t code,bool down){INPUT in{};in.type=INPUT_KEYBOARD;in.ki.wScan=code&0xff;in.ki.dwFlags=KEYEVENTF_SCANCODE|(code&0x100?KEYEVENTF_EXTENDEDKEY:0)|(down?0:KEYEVENTF_KEYUP);return inject(1,&in);}
  bool mouse_button(unsigned index,bool down){
    static const DWORD downs[]={MOUSEEVENTF_LEFTDOWN,MOUSEEVENTF_RIGHTDOWN,MOUSEEVENTF_MIDDLEDOWN,MOUSEEVENTF_XDOWN,MOUSEEVENTF_XDOWN};
    static const DWORD ups[]={MOUSEEVENTF_LEFTUP,MOUSEEVENTF_RIGHTUP,MOUSEEVENTF_MIDDLEUP,MOUSEEVENTF_XUP,MOUSEEVENTF_XUP};
    INPUT in{};in.type=INPUT_MOUSE;in.mi.dwFlags=down?downs[index]:ups[index];if(index>=3)in.mi.mouseData=index==3?XBUTTON1:XBUTTON2;return inject(1,&in);
  }
  void release_all(){for(auto code:keys_)key(code,false);keys_.clear();for(unsigned i=0;i<5;++i)if(buttons_[i]){mouse_button(i,false);buttons_[i]=false;}touch_injector_.cancel_all(system_host,[]{return follow_input_desktop();});}
  // Converts a Windows cursor (color, alpha or monochrome/inverting) with
  // WebRTC's helper, which outlines inverting pixels so they stay visible.
 public:
  static bool cursor_image(HCURSOR handle,const rp::DisplayGeometry& geometry,rp::CursorImage& out){
    HDC dc=GetDC(nullptr);std::unique_ptr<webrtc::MouseCursor> cursor(webrtc::CreateMouseCursorFromHCursor(dc,handle));ReleaseDC(nullptr,dc);
    if(!cursor||!cursor->image())return false;
    const auto* frame=cursor->image();const int w=frame->size().width(),h=frame->size().height();if(w<1||h<1)return false;
    const double shrink=std::max({1.0,double(w)/rp::cursor_max_side,double(h)/rp::cursor_max_side});
    const int tw=std::clamp(int(std::lround(w/shrink)),1,rp::cursor_max_side),th=std::clamp(int(std::lround(h/shrink)),1,rp::cursor_max_side);
    out.width=tw;out.height=th;out.bgra.assign(size_t(tw)*th*4,0);
    if(tw==w&&th==h)for(int y=0;y<h;++y)memcpy(&out.bgra[size_t(y)*w*4],frame->data()+size_t(y)*frame->stride(),size_t(w)*4);
    else libyuv::ARGBScale(frame->data(),frame->stride(),w,h,out.bgra.data(),tw*4,tw,th,libyuv::kFilterBox);
    // The wire format is premultiplied; never let a color channel exceed alpha.
    for(size_t i=0;i<out.bgra.size();i+=4)for(int c=0;c<3;++c)out.bgra[i+c]=std::min(out.bgra[i+c],out.bgra[i+3]);
    out.hot_x=std::clamp(int(cursor->hotspot().x()/shrink),0,tw-1);out.hot_y=std::clamp(int(cursor->hotspot().y()/shrink),0,th-1);
    out.scale_q10=std::clamp(int(std::lround(1024.0*shrink*geometry.width/std::max(1,geometry.native_width))),64,8192);
    out.id=rp::cursor_id(out);return true;
  }
 private:
  void send_cursor_image(HCURSOR handle,const rp::DisplayGeometry& geometry){
    if(handle==cursor_handle_)return;
    rp::CursorImage image;
    if(!cursor_image(handle,geometry,image)){
      // Unconvertible cursor: id 0 returns the client to its built-in shapes.
      if(cursor_selected_)send(rp::Type::cursor_image,rp::cursor_select_payload(0));
      cursor_selected_=0;cursor_handle_=handle;return;
    }
    if(image.id!=cursor_selected_){
      if(cursor_cache_.contains(image.id))send(rp::Type::cursor_image,rp::cursor_select_payload(image.id));
      else{
        auto chunks=rp::cursor_image_payloads(image);size_t bytes=0;for(auto& c:chunks)bytes+=c.size()+rp::header_size;
        // Images are optional; retry on a later tick rather than risk the input backlog limit.
        if(backlog()+bytes>24576)return;
        for(auto& c:chunks)send(rp::Type::cursor_image,c);cursor_cache_.insert(image.id);
      }
      cursor_selected_=image.id;
    }
    cursor_handle_=handle;
  }
  // Every message goes on each open input channel with one number; the client
  // keeps the first copy. A stalled path is skipped while the other one flows.
  void send(rp::Type type,const std::vector<uint8_t>& payload){
    if(!open(channel_)&&!open(backup_))return;
    auto bytes=rp::encode(type,epoch_,++out_sequence_,payload);
    webrtc::DataBuffer buffer(webrtc::CopyOnWriteBuffer(bytes.data(),bytes.size()),true);
    bool sent=false;
    for(auto* dc:{&channel_,&backup_})if(open(*dc)&&(*dc)->buffered_amount()<=32768)sent=(*dc)->Send(buffer)||sent;
    if(!sent)fail("input_send_backlog");
  }
  // Cursor state replaces itself, so it goes only when it changed (or once a second) and
  // only on a channel with little queued. When a mobile path stalls, SCTP drains a few
  // hundred bytes a second; 50 stale positions a second queued ahead of pongs delayed
  // them past the client's 20 s heartbeat. Unsent state is retried on a later tick.
  void send_cursor(const std::vector<uint8_t>& payload){
    if(payload==cursor_sent_&&now_ms()-cursor_sent_at_<1000)return;
    auto bytes=rp::encode(rp::Type::cursor,epoch_,out_sequence_+1,payload);
    webrtc::DataBuffer buffer(webrtc::CopyOnWriteBuffer(bytes.data(),bytes.size()),true);
    bool sent=false;
    for(auto* dc:{&channel_,&backup_})if(open(*dc)&&(*dc)->buffered_amount()<=512)sent=(*dc)->Send(buffer)||sent;
    if(sent){++out_sequence_;cursor_sent_=payload;cursor_sent_at_=now_ms();}
  }
  bool open(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& dc)const{return dc&&dc->state()==webrtc::DataChannelInterface::kOpen;}
  uint64_t backlog()const{
    uint64_t least=0;bool any=false;
    for(auto* dc:{&channel_,&backup_})if(open(*dc)){least=any?std::min(least,(*dc)->buffered_amount()):(*dc)->buffered_amount();any=true;}
    return least;
  }
  webrtc::scoped_refptr<webrtc::DataChannelInterface> watch(webrtc::scoped_refptr<webrtc::DataChannelInterface> dc,bool input){
    auto events=std::make_unique<ChannelEvents>([this,dc,input](const webrtc::DataBuffer& buffer){
      if(input){OnMessage(buffer);return;}
      if(buffer.binary||buffer.size()>65536)return;
      std::lock_guard lock(signal_mutex_);if(signals_.size()<8)signals_.emplace_back(dc,std::string(buffer.data.cdata<char>(),buffer.size()));
    },[dc,input]{
      auto state=dc->state();
      if(state==webrtc::DataChannelInterface::kOpen||state==webrtc::DataChannelInterface::kClosed)
        std::cout<<(input?"BACKUP_INPUT ":"SIGNAL_CHANNEL ")<<(state==webrtc::DataChannelInterface::kOpen?"open":"closed")<<'\n';
    });
    dc->RegisterObserver(events.get());observers_.push_back(std::move(events));return dc;
  }
  void reply(webrtc::scoped_refptr<webrtc::DataChannelInterface> dc,std::string text){std::lock_guard lock(signal_mutex_);replies_.emplace_back(std::move(dc),std::move(text));}
  // Path signaling arrives inside the session; SDP work runs here, outside channel callbacks.
  void process_signals(){
    std::vector<std::pair<webrtc::scoped_refptr<webrtc::DataChannelInterface>,std::string>> incoming,outgoing;
    {std::lock_guard lock(signal_mutex_);incoming.swap(signals_);outgoing.swap(replies_);}
    for(auto& [dc,text]:outgoing)if(open(dc))dc->Send(webrtc::DataBuffer(text));
    for(auto& [dc,text]:incoming){
      auto split=text.find('\n');if(split==std::string::npos||failed)continue;
      auto kind=text.substr(0,split);
      if(kind=="control-offer")start_backup(dc,text.substr(split+1));
      else if(kind=="media-offer tcp"||kind=="media-offer udp")start_media(dc,text.substr(split+1),kind.ends_with("tcp"));
      else if(kind=="media-keyframe") {
        const auto token=text.substr(split+1);
        auto* link=pending_?pending_.get():media_.get();
        if(link && link->request && token==std::to_string(*link->request))link->key_requested=true;
      }
    }
  }
  void close_backup(){
    for(auto* dc:{&backup_,&backup_signal_,&pointer_backup_})if(*dc){(*dc)->UnregisterObserver();(*dc)->Close();*dc=nullptr;}
    if(backup_pc_){backup_pc_->Close();backup_pc_=nullptr;}
  }
  // A second connection relayed over TCP at both ends. It carries a copy of all
  // input and the signaling for media path changes, so UDP throttling of the
  // media path no longer ends the session.
  void start_backup(webrtc::scoped_refptr<webrtc::DataChannelInterface> answer_to,const std::string& offer){
    auto tcp=ice_.tcp_only();
    webrtc::SdpParseError parse;auto description=webrtc::CreateSessionDescription(webrtc::SdpType::kOffer,offer,&parse);
    if(!tcp||!description){std::cout<<"BACKUP_REJECTED\n";return;}
    close_backup();
    webrtc::PeerConnectionInterface::RTCConfiguration config;config.sdp_semantics=webrtc::SdpSemantics::kUnifiedPlan;tcp->apply(config);
    backup_events_=std::make_unique<BackupEvents>();backup_events_->label="backup";
    backup_events_->channel=[this](webrtc::scoped_refptr<webrtc::DataChannelInterface> dc){
      if(dc->label()=="rdpplus-input-tcp-v1"&&!backup_&&dc->ordered()&&dc->reliable())backup_=watch(dc,true);
      else if(dc->label()=="rdpplus-signal-v1"&&!backup_signal_)backup_signal_=watch(dc,false);
      else if(dc->label()=="rdpplus-pointer-v1"&&(capabilities_&32)&&!pointer_backup_&&!dc->ordered()&&dc->maxPacketLifeTime()==50){
        auto events=std::make_unique<ChannelEvents>([this,dc](const webrtc::DataBuffer& b){receive_pointer(dc,b);},[]{});
        dc->RegisterObserver(events.get());observers_.push_back(std::move(events));pointer_backup_=dc;
      }
      else dc->Close();
    };
    backup_events_->gathered=[this,answer_to]{if(backup_pc_){std::string s;backup_pc_->local_description()->ToString(&s);reply(answer_to,"control-answer\n"+s);std::cout<<"BACKUP_ANSWER\n";}};
    backup_events_->connection=[](webrtc::PeerConnectionInterface::PeerConnectionState state){
      if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected)std::cout<<"BACKUP_CONNECTED\n";
      else if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed)std::cout<<"BACKUP_FAILED\n";
    };
    auto result=factory_->CreatePeerConnectionOrError(config,webrtc::PeerConnectionDependencies(backup_events_.get()));
    if(!result.ok()){std::cout<<"BACKUP_REJECTED "<<result.error().message()<<'\n';return;}
    auto pc=backup_pc_=result.MoveValue();
    auto set=webrtc::make_ref_counted<SetDescription>([pc](bool ok){
      if(!ok)return;
      auto create=webrtc::make_ref_counted<CreateDescription>([pc](webrtc::SessionDescriptionInterface* sdp){
        if(sdp)pc->SetLocalDescription(webrtc::make_ref_counted<SetDescription>([](bool){}).get(),sdp);
      });pc->CreateAnswer(create.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
    });pc->SetRemoteDescription(set.get(),description.release());
    std::cout<<"BACKUP_OFFER\n";
  }
  bool apply_quality(const webrtc::scoped_refptr<webrtc::PeerConnectionInterface>& pc,const webrtc::scoped_refptr<webrtc::RtpSenderInterface>& sender,int startup=0,bool key=false){
    auto params=sender->GetParameters();auto quality=desktop_->quality();
    webrtc::BitrateSettings bitrate;bitrate.start_bitrate_bps=startup?startup:rp::start_bitrate(quality);bitrate.max_bitrate_bps=quality.bitrate;if(rp::min_bitrate_bps>0)bitrate.min_bitrate_bps=std::min(rp::min_bitrate_bps,quality.bitrate);pc->SetBitrate(bitrate);
    for(auto& encoding:params.encodings){
      encoding.max_bitrate_bps=quality.bitrate;encoding.max_framerate=quality.fps;
      encoding.request_key_frame=!pause_webrtc_video()&&key;
      if(rdpt_strict_||rdpt_video_)encoding.active=!pause_webrtc_video();
    }
    params.degradation_preference=webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
    auto error=sender->SetParameters(params);if(!error.ok())std::cerr<<"Video parameters: "<<error.message()<<'\n';
    return error.ok();
  }
  // A fresh connection for media, relayed over TCP while UDP is throttled or over the
  // usual path later. An ICE restart would not do: WebRTC keeps a higher-ranked old
  // pair that still answers checks, even while it loses most packets.
  void start_media(webrtc::scoped_refptr<webrtc::DataChannelInterface> answer_to,const std::string& offer,bool tcp){
    webrtc::SdpParseError parse;auto description=webrtc::CreateSessionDescription(webrtc::SdpType::kOffer,offer,&parse);
    auto chosen=tcp?ice_.tcp_only():std::optional<IceConfig>(ice_);
    if(!description||!chosen){reply(answer_to,"media-reject\n");return;}
    if(pending_){pending_->pc->Close();pending_=nullptr;}
    auto link=std::make_unique<MediaLink>();link->tcp=tcp;link->request=rp::media_request(offer);
    auto quality=desktop_->quality();
    link->startup=rp::media_start_bitrate(quality,stable_start_->load());
    webrtc::PeerConnectionInterface::RTCConfiguration config;config.sdp_semantics=webrtc::SdpSemantics::kUnifiedPlan;chosen->apply(config);
    auto* raw=link.get();
    link->events.label=tcp?"media_tcp":"media_udp";
    link->events.channel=[](webrtc::scoped_refptr<webrtc::DataChannelInterface> dc){dc->Close();};
    link->events.gathered=[this,raw,answer_to,request=rp::media_request(offer)]{if(pending_.get()==raw&&!raw->answer_sent){std::string s;raw->pc->local_description()->ToString(&s);if(request)s=rp::media_request_sdp(std::move(s),*request);raw->answer_sent=true;reply(answer_to,"media-answer\n"+s);}};
    link->events.connection=[raw](webrtc::PeerConnectionInterface::PeerConnectionState state){
      if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected)raw->connected=true;
      else if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed)std::cout<<"MEDIA_LINK failed\n";
    };
    link->events.add_track=[this,raw](webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver){
      auto track=receiver?receiver->track():nullptr;
      if(!track)return;
      if(track->kind()==webrtc::MediaStreamTrackInterface::kAudioKind){
        raw->remote_mic=static_cast<webrtc::AudioTrackInterface*>(track.get());
        if(media_.get()==raw){remote_mic_track_=raw->remote_mic;media_->pc->SetAudioPlayout(true);std::cout<<"REMOTE_MIC attached\n";}
      }else if(track->kind()==webrtc::MediaStreamTrackInterface::kVideoKind){
        raw->remote_cam=static_cast<webrtc::VideoTrackInterface*>(track.get());
        if(media_.get()==raw){
          if(remote_cam_track_&&virtual_cam_)remote_cam_track_->RemoveSink(virtual_cam_.get());
          if(!virtual_cam_)virtual_cam_=std::make_unique<rp::host::ObsVirtualCamSink>();
          remote_cam_track_=raw->remote_cam;
          remote_cam_track_->AddOrUpdateSink(virtual_cam_.get(),webrtc::VideoSinkWants());
          std::cout<<"REMOTE_CAM attached\n";
        }
      }
    };
    link->events.remove_track=[this,raw](webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver){
      auto track=receiver?receiver->track():nullptr;
      if(!track)return;
      if(track.get()==raw->remote_mic.get()){
        raw->remote_mic=nullptr;
        if(media_.get()==raw&&track.get()==remote_mic_track_.get()){remote_mic_track_=nullptr;media_->pc->SetAudioPlayout(false);std::cout<<"REMOTE_MIC detached\n";}
      }else if(track.get()==raw->remote_cam.get()){
        raw->remote_cam=nullptr;
        if(media_.get()==raw&&track.get()==remote_cam_track_.get()){
          if(virtual_cam_){remote_cam_track_->RemoveSink(virtual_cam_.get());virtual_cam_->close();}
          remote_cam_track_=nullptr;std::cout<<"REMOTE_CAM detached\n";
        }
      }
    };
    auto result=factory_->CreatePeerConnectionOrError(config,webrtc::PeerConnectionDependencies(&link->events));
    if(!result.ok()){std::cout<<"MEDIA_LINK rejected "<<result.error().message()<<'\n';reply(answer_to,"media-reject\n");return;}
    link->pc=result.MoveValue();
    webrtc::BitrateSettings startup;startup.start_bitrate_bps=link->startup;startup.max_bitrate_bps=quality.bitrate;startup.min_bitrate_bps=std::min(rp::min_bitrate_bps,quality.bitrate);
    link->pc->SetBitrate(startup);
    std::cout<<"MEDIA_START "<<(tcp?"tcp":"udp")<<" start_bitrate_bps="<<link->startup<<" stable_reference_bps="<<stable_start_->load()<<" before_sdp=true\n";
    auto video=link->pc->AddTrack(video_track_,{"desktop"});
    if(!video.ok()||(audio_track_&&!link->pc->AddTrack(audio_track_,{"desktop"}).ok())){link->pc->Close();reply(answer_to,"media-reject\n");return;}
    link->video=video.value();
    link->pc->SetAudioPlayout(false);
    auto pc=link->pc;pending_=std::move(link);
    auto rejected=[this,raw,answer_to]{if(pending_.get()==raw){reply(answer_to,"media-reject\n");std::cout<<"MEDIA_LINK sdp_failed\n";}};
    auto set=webrtc::make_ref_counted<SetDescription>([this,pc,rejected,raw](bool ok){
      if(!ok){rejected();return;}
      auto create=webrtc::make_ref_counted<CreateDescription>([this,pc,rejected,raw](webrtc::SessionDescriptionInterface* sdp){
        if(!sdp){rejected();return;}
        pc->SetLocalDescription(webrtc::make_ref_counted<SetDescription>([this,rejected,raw](bool done){if(!done)rejected();else if(pending_.get()==raw)raw->parameters_ready=true;}).get(),sdp);
      });pc->CreateAnswer(create.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
    });pc->SetRemoteDescription(set.get(),description.release());
    std::cout<<"MEDIA_LINK "<<(tcp?"tcp":"udp")<<'\n';
  }
  // Once the new media connection is up, it alone carries video and audio.
  void activate_media(){
    if(pending_ && pending_->parameters_ready.exchange(false)) {
      if(!apply_quality(pending_->pc,pending_->video,pending_->startup))fail("media_start_parameters_failed");
      // A media connection made later in a strict session starts with its video sender paused (set_video_active runs again at MEDIA_ACTIVE).
      else if(pause_webrtc_video())set_video_active(pending_->video,false);
    }
    if(media_ && media_->key_requested) {
      media_->key_requested=false;
      if(!apply_quality(media_->pc,media_->video,media_->startup,true))fail("media_keyframe_failed");
      else if(pause_webrtc_video())set_video_active(media_->video,false);
      std::cout<<"MEDIA_IDR_REQUEST receiver request="<<(media_->request?std::to_string(*media_->request):"legacy")<<'\n';
    }
    if(!pending_||!pending_->connected)return;
    if(remote_cam_track_&&virtual_cam_)remote_cam_track_->RemoveSink(virtual_cam_.get());
    remote_cam_track_=nullptr;remote_mic_track_=nullptr;
    if(media_)media_->pc->Close();
    else pc_->SetAudioPlayout(false);
    media_=std::move(pending_);
    if(!apply_quality(media_->pc,media_->video,media_->startup,true))fail("media_activation_parameters_failed");
    media_->key_requested=false;
    std::cout<<"MEDIA_IDR_REQUEST connected request="<<(media_->request?std::to_string(*media_->request):"legacy")<<'\n';
    for(auto* sender:{&sender_,&audio_sender_})if(*sender){
      auto params=(*sender)->GetParameters();for(auto& encoding:params.encodings)encoding.active=false;(*sender)->SetParameters(params);
    }
    if(media_->remote_cam){
      if(!virtual_cam_)virtual_cam_=std::make_unique<rp::host::ObsVirtualCamSink>();
      remote_cam_track_=media_->remote_cam;
      remote_cam_track_->AddOrUpdateSink(virtual_cam_.get(),webrtc::VideoSinkWants());
      std::cout<<"REMOTE_CAM migrated\n";
    }else if(virtual_cam_)virtual_cam_->close();
    if(media_->remote_mic){
      remote_mic_track_=media_->remote_mic;
      media_->pc->SetAudioPlayout(true);
      std::cout<<"REMOTE_MIC migrated\n";
    }
    std::cout<<"MEDIA_ACTIVE "<<(media_->tcp?"tcp":"udp")<<'\n';
    // RDPT keeps carrying video across WebRTC path changes; the new link stays paused.
    if(pause_webrtc_video())set_video_active(media_->video,false);
  }
  bool set_video_active(const webrtc::scoped_refptr<webrtc::RtpSenderInterface>& s,bool active){
    if(!s)return false;
    auto params=s->GetParameters();for(auto& e:params.encodings){e.active=active;e.request_key_frame=active;}
    auto r=s->SetParameters(params);if(!r.ok())std::cerr<<"Video pause: "<<r.message()<<'\n';return r.ok();
  }
  void rdpt_send(const std::string& text){if(open(rdpt_channel_))rdpt_channel_->Send(webrtc::DataBuffer(text));}
  bool pause_webrtc_video() const { return (rdpt_strict_||rdpt_video_)&&!fallback_deadline_; }
  bool set_fallback_video(bool active){
    bool ok=set_video_active(media_?media_->video:sender_,active);
    // A pending peer without negotiated encodings will inherit the state in apply_quality.
    if(pending_&&!pending_->video->GetParameters().encodings.empty())
      ok=set_video_active(pending_->video,active)&&ok;
    return ok;
  }
  void cancel_fallback(const char* reason){
    if(!fallback_deadline_)return;
    fallback_deadline_=0;
    if(!set_fallback_video(false))fail("fallback_pause_failed");
    std::cout<<"RDPT_FALLBACK cancelled="<<reason<<'\n';
  }
  void stop_rdpt(const std::string& reason,bool tell){
    if(!rdpt_)return;
    // A terminal encoder failure during handover must leave the resumed sender running.
    if(fallback_deadline_){fallback_deadline_=0;rdpt_strict_=false;}
    // Strict sessions have no WebRTC video to measure: a rebuilt attempt starts near the last RDPT rate, not at the 3 Mbps floor.
    if(rdpt_strict_&&rdpt_->streaming())stable_start_->store(int(uint64_t(rdpt_->rate_bps())*4/5));
    rdpt_->stop();rdpt_.reset();rdpt_start_wanted_=false;
    desktop_->cap_for_software(0,0,0);
    // A strict client takes video from RDPT only: WebRTC video stays paused even when RDPT is down.
    if(rdpt_video_){rdpt_video_=false;if(!rdpt_strict_)set_video_active(media_?media_->video:sender_,true);path_fps=240;path_bps=0;}
    if(tell)rdpt_send("rdpt-stop "+reason);
    std::cout<<"RDPT_STOP reason="<<reason<<'\n';
  }
  // RDPT negotiation (rdpplus/rdpt/control.hpp), on the signaling thread.
  void process_rdpt(){
    std::vector<std::string> inbox;{std::lock_guard lock(signal_mutex_);inbox.swap(rdpt_inbox_);}
    for(auto& text:inbox){
      const auto kind=rp::rdpt::control_kind(text);
      if(kind=="rdpt-offer"){
        cancel_fallback("reoffer");
        stop_rdpt("reoffer",false);
        auto offer=rp::rdpt::decode_offer(text);
        if(!offer||failed){rdpt_send("rdpt-reject invalid_offer");std::cout<<"RDPT_REJECT invalid_offer\n";continue;}
        auto quality=desktop_->quality();
        std::vector<std::pair<std::string,uint16_t>> stun;
        for(const auto& url:ice_.urls)if(auto s=rp::rdpt::stun_server_from_url(url);s&&std::find(stun.begin(),stun.end(),*s)==stun.end())stun.push_back(*s);
        const auto max_bps=uint32_t(std::max(1000000,quality.bitrate));
        const auto recovered_start=uint32_t(std::max(0,stable_start_->load()));
        const auto start=rp::rdpt::rdpt_start_rate_bps(max_bps,recovered_start);
        RdptRelaySetup relay;relay.only=ice_.relay_only;
        if(offer->relay&&!ice_.username.empty()){
          // Only relays on this host's own TURN server/port: a client cannot point the host elsewhere.
          for(const auto& r:offer->relays)for(const auto& s:stun)if(r.port==s.second&&(r.ip.find(':')!=std::string::npos||r.ip==s.first)){relay.relays.push_back(r);break;}
          relay.username=ice_.username;relay.password=ice_.password;
        }
        if(relay.only&&relay.relays.empty()){rdpt_send("rdpt-reject relay_required");std::cout<<"RDPT_REJECT relay_required\n";continue;}
        rdpt_=std::make_unique<RdptHost>(*offer,desktop_.get(),quality.fps,start,max_bps,stun,relay);
        if(!rdpt_->open()){rdpt_.reset();rdpt_send("rdpt-reject socket");std::cout<<"RDPT_REJECT socket\n";continue;}
        std::cout<<"RDPT_OFFER candidates="<<offer->candidates.size()<<" stun_servers="<<stun.size()<<" start_kbps="<<start/1000<<" max_kbps="<<max_bps/1000<<" relays="<<relay.relays.size()<<(relay.only?" relay_only=1":"")<<'\n';
      }else if(kind=="rdpt-start"){
        // The client's proof of the path can arrive after this text; wait for it (dead() bounds the wait).
        if(rdpt_)rdpt_start_wanted_=true;else rdpt_send("rdpt-stop no_path");
      }else if(kind=="rdpt-strict"){
        if(!rdpt_strict_){rdpt_strict_=true;set_video_active(media_?media_->video:sender_,false);if(pending_)set_video_active(pending_->video,false);path_fps=240;path_bps=0;std::cout<<"RDPT_STRICT webrtc_video=paused\n";}
      }else if(kind=="rdpt-active"){
        if(rdpt_&&rdpt_->streaming()&&!rdpt_video_){
          rdpt_video_=true;if(pause_webrtc_video())set_video_active(media_?media_->video:sender_,false);path_fps=240;path_bps=0;
          std::cout<<"RDPT_ACTIVE webrtc_video=paused path="<<rdpt_->peer()<<'\n';
        }
      }else if(kind=="rdpt-second"){
        if(auto cands=rp::rdpt::decode_second(text);cands&&rdpt_){rdpt_->second_network(*cands);std::cout<<"RDPT_SECOND candidates="<<cands->size()<<'\n';}
      }else if(text=="rdpt-fallback prepare"&&rdpt_&&rdpt_->streaming()){
        // Only an upgraded viewer sends prepare. Keep RDPT alive until its WebRTC
        // decoder confirms a frame. A lost commit cannot leave two encoders running.
        if(!fallback_deadline_)fallback_deadline_=now_ms()+12000;
        if(set_fallback_video(true)){
          rdpt_send("rdpt-fallback-ready staged");
          std::cout<<"RDPT_FALLBACK prepared\n";
        }else{
          cancel_fallback("sender");
          rdpt_send("rdpt-fallback-rejected");
        }
      }else if(text=="rdpt-fallback cancel"){
        cancel_fallback("recovered");
      }else if(text=="rdpt-fallback commit"){
        if(fallback_deadline_){
          fallback_deadline_=0;
          // Do not request a second key frame after the first decoded frame.
          stop_rdpt("fallback_confirmed",false);
          rdpt_strict_=false;
          std::cout<<"RDPT_FALLBACK committed\n";
        }
      }else if(text=="rdpt-fallback"||text=="rdpt-fallback prepare"){
        rdpt_strict_=false;
        if(rdpt_)stop_rdpt("client_fallback",false);
        const auto active=set_fallback_video(true);
        path_fps=240;path_bps=0;
        rdpt_send(active?"rdpt-fallback-ready":"rdpt-fallback-rejected");
        std::cout<<"RDPT_FALLBACK video="<<(active?"ready":"unavailable")<<'\n';
      }else if(kind=="rdpt-stop"){
        stop_rdpt("client_"+rdpt_reason(text.size()>10?text.substr(10):""),false);
      }
    }
    if(fallback_deadline_&&now_ms()>=fallback_deadline_){
      cancel_fallback("timeout");
      rdpt_send("rdpt-fallback-rejected");
    }
    if(!rdpt_)return;
    if(auto answer=rdpt_->take_answer())rdpt_send(*answer);
    if(auto ctrl=rdpt_->take_control())rdpt_send(*ctrl);
    if(rdpt_start_wanted_&&rdpt_->locked()){rdpt_start_wanted_=false;rdpt_->start();}
    if(rdpt_->software_fallback())desktop_->cap_for_software(1280,720,30);
    else desktop_->cap_for_software(0,0,0);
    if(rdpt_->failed())stop_rdpt("encoder",true);
    else if(rdpt_->dead())stop_rdpt(rdpt_->locked()?"silent":"no_path",true);
  }
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc_;
  webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender_,audio_sender_;
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> video_track_,remote_cam_track_;
  webrtc::scoped_refptr<webrtc::AudioTrackInterface> audio_track_,remote_mic_track_;
  std::unique_ptr<rp::host::ObsVirtualCamSink> virtual_cam_;
  struct MediaLink{webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;BackupEvents events;webrtc::scoped_refptr<webrtc::RtpSenderInterface> video;webrtc::scoped_refptr<webrtc::VideoTrackInterface> remote_cam;webrtc::scoped_refptr<webrtc::AudioTrackInterface> remote_mic;std::atomic<bool> connected{false},parameters_ready{false};bool tcp=false,answer_sent=false,key_requested=false;int startup=0;std::optional<uint64_t> request;};
  std::shared_ptr<std::atomic<int>> stable_start_=std::make_shared<std::atomic<int>>(0);
  std::unique_ptr<MediaLink> media_,pending_;
  std::atomic<bool> parameters_ready_{false};
  webrtc::scoped_refptr<webrtc::DataChannelInterface> channel_;
  webrtc::scoped_refptr<DesktopSource> desktop_;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory_;
  IceConfig ice_;
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> backup_pc_;
  std::unique_ptr<BackupEvents> backup_events_;
  webrtc::scoped_refptr<webrtc::DataChannelInterface> signal_,backup_,backup_signal_;
  std::vector<std::unique_ptr<ChannelEvents>> observers_;
  webrtc::scoped_refptr<webrtc::DataChannelInterface> rdpt_channel_;
  std::vector<std::string> rdpt_inbox_;
  std::unique_ptr<RdptHost> rdpt_;
  bool require_rdpt_=false,rdpt_video_=false,rdpt_start_wanted_=false,rdpt_strict_=false;
  int64_t fallback_deadline_=0;
  std::mutex signal_mutex_;std::vector<std::pair<webrtc::scoped_refptr<webrtc::DataChannelInterface>,std::string>> signals_,replies_;
  int64_t media_lost_at_=0,rate_logged_=0,welcomed_at_=0;
  std::mutex input_mutex_,answer_mutex_;std::string answer_;
  uint64_t epoch_=0,out_sequence_=0;rp::InputSequence input_sequence_;
  int test_x_=320,test_y_=180;
  // Capabilities: 1 text, 2 clipboard, 4 cursor images.
  // 8: a TCP-relayed backup connection may be added (public mode only).
#ifdef RDPPLUS_TEST_LEGACY_HOST
  uint16_t capabilities_=7;
#else
  uint16_t capabilities_=7|16|32|128;
#endif
  TouchInjector touch_injector_;
  rp::PointerSequence pointer_sequence_;
  webrtc::scoped_refptr<webrtc::DataChannelInterface> pointer_,pointer_backup_;
  std::vector<uint8_t> cursor_sent_;int64_t cursor_sent_at_=0;
  bool cursor_subscribed_=false;HCURSOR cursor_handle_=nullptr;uint32_t cursor_selected_=0;rp::CursorCacheMirror cursor_cache_;
  bool welcomed_=false,silence_released_=false,buttons_[5]={};rp::DisplayGeometry geometry_;std::set<uint16_t> keys_;int64_t last_received_=0;
};

#include "self_test.hpp"

static void clamp_quality_for_mf(rp::Quality& q){
  const char* pref=std::getenv("RDPPLUS_RDPT_ENCODER");
  const bool force_mf=pref&&(std::string(pref)=="mf"||std::string(pref)=="software");
  const bool force_sw=pref&&std::string(pref)=="software";
  if(!force_mf&&NvEncoder::available())return;
  if(!force_sw&&MfH264Encoder::hardware_available()){
    q.fps=std::min(q.fps,60);
    if(q.width>1920||q.height>1080){
      const double scale=std::min(1920.0/q.width,1080.0/q.height);
      q.width=std::max(2,int(q.width*scale)&~1);
      q.height=std::max(2,int(q.height*scale)&~1);
    }
    return;
  }
  q.fps=std::min(q.fps,30);
  if(q.width>1280||q.height>720){
    const double scale=std::min(1280.0/q.width,720.0/q.height);
    q.width=std::max(2,int(q.width*scale)&~1);
    q.height=std::max(2,int(q.height*scale)&~1);
  }
}

int main(int argc,char** argv){
  std::cout.setf(std::ios::unitbuf);std::cerr.setf(std::ios::unitbuf);stamp_log_lines();
  bool relayTest=argc==3&&std::string(argv[1])=="--relay-self-test";
  bool managed=argc==4&&std::string(argv[2])=="--managed-parent";
  if(argc!=2&&!relayTest&&!managed){std::cerr<<"Usage: rdpplus-host.exe <session/host.conf> [--managed-parent PID] | --self-test | --desktop-self-test | --gpu-capture-check | --cursor-check | --relay-self-test <ice.conf>\n";return 2;}
  if(managed) {
    auto launch=managed_launch(std::filesystem::path(argv[1]),argv[3]);if(!launch)return 2;
    const auto& dir=launch->directory;
    if(!SetEnvironmentVariableW(L"RDPPLUS_PARENT_PID",std::to_wstring(launch->parent).c_str()) ||
       !SetEnvironmentVariableW(L"RDPPLUS_STOP_FILE",(dir/L"stop").c_str()) ||
       !SetEnvironmentVariableW(L"RDPPLUS_STATUS_FILE",(dir/L"host-status.txt").c_str()))return 2;
    // Open once with sharing so both streams and live diagnostics can use it.
    // freopen_s exclusively locks the file and a second open aborts startup.
    FILE* log=_wfsopen((dir/L"rdpplus-host.exe.log").c_str(),L"a",_SH_DENYNO);
    if(!log)return 2;
    bool redirected=_dup2(_fileno(log),_fileno(stdout))==0 && _dup2(_fileno(log),_fileno(stderr))==0;
    fclose(log);
    if(!redirected)return 2;
    // Managed launches come from the UAC-approved administrator option. With the
    // helper service installed, the SYSTEM copy does the work and this one waits.
    if(!system_host){
      std::string reason;
      if(auto code=relay_to_system(launch->parent,std::filesystem::path(argv[1]),reason)){std::cout<<"HOST_SYSTEM exited code="<<*code<<'\n';return int(*code);}
      std::cout<<"HOST_SYSTEM unavailable reason="<<reason<<'\n';
    }
  }
  webrtc::WinsockInitializer sockets;
  if(sockets.error()){std::cerr<<"Windows socket initialization failed: "<<sockets.error()<<'\n';return 1;}
  HANDLE permissionToken=nullptr;
  if(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&permissionToken)){
    TOKEN_ELEVATION elevation{};DWORD bytes=0;
    if(GetTokenInformation(permissionToken,TokenElevation,&elevation,sizeof(elevation),&bytes))
      std::cout<<"HOST_PERMISSION elevated="<<(elevation.TokenIsElevated?1:0)<<" system="<<(system_host?1:0)<<'\n';
    CloseHandle(permissionToken);
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);SetConsoleCtrlHandler(stop_handler,TRUE);
  if(argc==2&&std::string(argv[1])=="--gpu-capture-check")return run_gpu_capture_check()?0:1;
  if(argc==2&&std::string(argv[1])=="--cursor-check")return run_cursor_check()?0:1;
  webrtc::InitializeSSL();
  try{
    LauncherController controller;
    auto network=webrtc::Thread::CreateWithSocketServer();auto worker=webrtc::Thread::Create();auto signal=webrtc::Thread::Create();
    network->Start();worker->Start();signal->Start();
    auto audio=webrtc::make_ref_counted<LoopbackAudio>(media_test_host||std::string(argv[1]).find("self-test")!=std::string::npos);
    // FlexFEC repairs scattered loss without waiting a round trip for retransmission.
    // LossBasedBweV2 and recovery probes were selected on one unchanged UDP
    // connection. Ordinary NACK/FEC remain enabled; encoder protection overhead
    // is capped at 25%. The client switches paths after 20% loss for 5 seconds.
    // The packaged library only exports the process-wide setter; the string must outlive the factory.
    webrtc::DeprecatedGlobalFieldTrials::Set(rp::congestion_trials);
    // Same dependencies as CreatePeerConnectionFactory, plus the host FEC controller (fec_controller.hpp).
    webrtc::PeerConnectionFactoryDependencies dependencies;
    dependencies.network_thread=network.get();dependencies.worker_thread=worker.get();dependencies.signaling_thread=signal.get();
    dependencies.socket_factory=network->socketserver();
    dependencies.event_log_factory=std::make_unique<webrtc::RtcEventLogFactory>();
    std::unique_ptr<webrtc::FieldTrialsView> global_trials;dependencies.env=webrtc::CreateEnvironment(std::move(global_trials));
    dependencies.adm=audio;
    dependencies.audio_encoder_factory=webrtc::CreateBuiltinAudioEncoderFactory();dependencies.audio_decoder_factory=webrtc::CreateBuiltinAudioDecoderFactory();
    dependencies.audio_processing_builder=std::make_unique<webrtc::BuiltinAudioProcessingBuilder>();
    dependencies.video_encoder_factory=std::make_unique<HostEncoderFactory>();
    dependencies.video_decoder_factory=std::string(argv[1]).find("self-test")!=std::string::npos&&std::getenv("RDPPLUS_SELFTEST_H264")?std::unique_ptr<webrtc::VideoDecoderFactory>(std::make_unique<SelfTestDecoderFactory>()):webrtc::CreateBuiltinVideoDecoderFactory();
    // RDPPLUS_FEC=webrtc keeps the stock controller for comparison runs.
    if(const char* fec_mode=std::getenv("RDPPLUS_FEC");!fec_mode||std::string(fec_mode)!="webrtc")dependencies.fec_controller_factory=std::make_unique<HostFecControllerFactory>();
    webrtc::EnableMedia(dependencies);
    auto factory=webrtc::CreateModularPeerConnectionFactory(std::move(dependencies));
    if(!factory)throw std::runtime_error("WebRTC factory failed");
    if(relayTest||std::string(argv[1])=="--self-test"||std::string(argv[1])=="--desktop-self-test"){
      IceConfig ice;
      if(relayTest){std::ifstream in(argv[2]);std::string contents((std::istreambuf_iterator<char>(in)),{});ice=IceConfig::parse(contents);ice.relay_only=true;}
      bool ok=run_self_test(factory,signal.get(),!media_test_host&&std::string(argv[1])=="--desktop-self-test",ice);factory=nullptr;
      signal->Stop();worker->Stop();network->Stop();webrtc::CleanupSSL();return ok?0:1;
    }
    Http http(argv[1]);
    controller.status("waiting");
    std::cout<<"RDPPlus LAN host: waiting for a paired client. Ctrl+C stops control.\n";
    std::cout<<"Media path: DesktopCapturer + I420 conversion; NVENC H264 when available, software codec fallback.\n";
    if(media_test_host)std::cout<<"TEST FIXTURE: synthetic 640x360 video, keyboard/mouse injection disabled.\n";
    int poll_error_code=0;int64_t poll_error_logged=0;
    while(controller.active()){
      auto [code,pending]=http.request(L"GET","/v1/pending");
      if(code==200){
        controller.status("connecting");
        auto split=pending.find('\n');if(split==std::string::npos){controller.status("waiting");continue;}
        std::string id=pending.substr(0,split);
        // Relay credentials come from the server; if it is briefly unreachable, refuse this
        // one attempt (the client retries) instead of ending sharing.
        IceConfig ice;
        try{ice=http.ice();}catch(const std::exception& e){
          std::cerr<<"SESSION_SKIPPED reason=ice "<<e.what()<<'\n';
          http.request(L"DELETE","/v1/session?id="+id);controller.status("waiting");
          std::this_thread::sleep_for(1000ms);continue;
        }
        auto quality=rp::quality_from_offer(pending.substr(split+1));
        clamp_quality_for_mf(quality);
        // Long high-rate UDP flows invite carrier throttling; desktop content rarely needs more.
        if(http.is_public())quality.bitrate=std::min(quality.bitrate,12000000);
        auto desktop=webrtc::make_ref_counted<DesktopSource>(media_test_host,quality);desktop->start();
        std::cout<<"CLIENT kind="<<quality.client<<'\n';
        std::cout<<"Video target "<<quality.width<<"x"<<quality.height<<" "<<quality.fps<<" fps, "<<quality.bitrate<<" bps"<<(quality.cellular?", cellular client":"")<<"\n";
        {
          std::unique_ptr<HostSession> session;
          std::exception_ptr failure;
          const bool strict_host=!media_test_host&&rdpt_supported();
          signal->BlockingCall([&]{try{session=std::make_unique<HostSession>(factory,desktop,pending.substr(split+1),ice,strict_host);}catch(...){failure=std::current_exception();}});
          if(failure){desktop->stop();std::rethrow_exception(failure);}
          int64_t start=now_ms(),ice_at=start;bool answered=false;
          std::future<IceConfig> fresh;
          std::future<std::pair<int,std::string>> next_offer;
          int64_t offer_polled=start-1000;
          while(controller.active()&&!session->failed&&!desktop->failed){
            // Keep remote signaling off the input/media tick. The public agent
            // verifies signed offers and replay protection before this returns 200.
            if(!next_offer.valid()&&now_ms()-offer_polled>=1000){
              offer_polled=now_ms();
              next_offer=std::async(std::launch::async,[conf=std::string(argv[1])]{return Http(conf).request(L"GET","/v1/pending");});
            }
            if(next_offer.valid()&&next_offer.wait_for(0s)==std::future_status::ready){
              auto [next_code,next]=next_offer.get();
              if(next_code==200){
                auto split=next.find('\n');
                if(split!=std::string::npos&&next.substr(0,split)!=id){
                  auto next_quality=rp::quality_from_offer(next.substr(split+1));
                  std::cout<<"SESSION_TAKEOVER old_client="<<quality.client<<" new_client="<<next_quality.client<<" old_elapsed_ms="<<now_ms()-start<<'\n';
                  signal->BlockingCall([&]{session->takeover();});
                  const auto deadline=now_ms()+HostSession::takeover_ack_ms;
                  while(!session->takeover_ack&&now_ms()<deadline)std::this_thread::sleep_for(20ms);
                  std::cout<<"TAKEOVER_NOTICE ack="<<session->takeover_ack<<'\n';
                  break;
                }
              }else if(next_code!=204){std::cerr<<"TAKEOVER_POLL status="<<next_code<<'\n';}
            }
            // Relay credentials last three hours; later path changes need current ones.
            if(http.is_public()&&!fresh.valid()&&now_ms()-ice_at>20*60*1000){ice_at=now_ms();fresh=std::async(std::launch::async,[conf=std::string(argv[1])]{return Http(conf).ice();});}
            if(fresh.valid()&&fresh.wait_for(0s)==std::future_status::ready){
              try{auto ice=fresh.get();signal->BlockingCall([&]{session->update_ice(ice);});}catch(const std::exception&){std::cout<<"ICE_REFRESH failed\n";}
            }
            if(!answered){auto answer=session->answer();if(!answer.empty()){answered=http.request(L"PUT","/v1/answer?id="+id,answer).first==204;if(!answered)break;}else if(now_ms()-start>30000)break;}
            if(!session->ready&&now_ms()-start>45000)break;
            signal->BlockingCall([&]{session->tick();});std::this_thread::sleep_for(20ms);
            if(session->ready)controller.status("connected");
          }
          if(fresh.valid())fresh.wait();
          signal->BlockingCall([&]{session.reset();});
        }
        desktop->stop();desktop=nullptr;
        http.request(L"DELETE","/v1/session?id="+id);
        std::cout<<"Session ended; held input released.\n";
        controller.status("waiting");
      }else if(code==401){std::cerr<<"Signal rejected host: "<<code<<'\n';break;}
      else if(code!=204){
        // 502 (server unreachable), 404 (room being renewed), 403 (one bad offer) and
        // timeouts are transient: keep waiting so a network blip never ends sharing.
        if(code!=poll_error_code||now_ms()-poll_error_logged>60000){std::cerr<<"PENDING_POLL status="<<code<<'\n';poll_error_code=code;poll_error_logged=now_ms();}
        std::this_thread::sleep_for(code==0||code==502?2000ms:1000ms);
      }
      std::this_thread::sleep_for(200ms);
    }
    factory=nullptr;
    signal->Stop();worker->Stop();network->Stop();
    controller.status("stopped");
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';webrtc::CleanupSSL();return 1;}
  webrtc::CleanupSSL();return 0;
}
