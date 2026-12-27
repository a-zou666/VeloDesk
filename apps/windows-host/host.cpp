#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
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
#include "rdpplus/display.hpp"
#include "rdpplus/quality.hpp"
#include "session_display.hpp"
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
#include "modules/desktop_capture/win/screen_capturer_win_directx.h"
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
#include "ime_focus.hpp"

using namespace std::chrono_literals;
namespace rp = rdpplus;
#ifndef RDPPLUS_HOST_VERSION
#define RDPPLUS_HOST_VERSION "dev"
#endif
static constexpr const char* kHostVersion = RDPPLUS_HOST_VERSION;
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
    std::ifstream in(filename);std::string address,mode;std::getline(in,address);std::getline(in,token_);std::getline(in,mode);
    if (!address.starts_with("http://127.0.0.1:") || token_.size()!=43 || mode!="public") throw std::runtime_error("Invalid relay host.conf; launch the signal service first");
    const int port=std::stoi(address.substr(17));
    if(port<1||port>65535)throw std::runtime_error("Invalid local signal port");
    session_=WinHttpOpen(L"RDPPlus/0.1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0);
    if(!session_)throw std::runtime_error("WinHttpOpen failed");
    WinHttpSetTimeouts(session_,1000,1000,12000,12000);
    connection_=WinHttpConnect(session_,L"127.0.0.1",INTERNET_PORT(port),0);
    if(!connection_)throw std::runtime_error("WinHttpConnect failed");
  }
  ~Http(){if(connection_)WinHttpCloseHandle(connection_);if(session_)WinHttpCloseHandle(session_);}
  IceConfig ice() {
    auto [code,body]=request(L"GET","/v1/ice");
    if(code!=200)throw std::runtime_error("Unable to obtain authenticated TURN credentials");
    return IceConfig::parse(body);
  }
  std::pair<int,std::string> request(const wchar_t* method,const std::string& path,const std::string& body={}) {
    std::wstring wide(path.begin(),path.end());
    HINTERNET req=WinHttpOpenRequest(connection_,method,wide.c_str(),nullptr,nullptr,WINHTTP_DEFAULT_ACCEPT_TYPES,0);
    if(!req)return {0,{}};
    std::string h="Authorization: Bearer "+token_+"\r\nContent-Type: application/sdp\r\n";
    // The authenticated local agent forwards this to /h/v1/pending?room=...
    if (path.starts_with("/v1/pending")) h += "Prefer: wait=5\r\n";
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
 private:HINTERNET session_=nullptr,connection_=nullptr;std::string token_;
};

// Latched notifications let a signal arriving between tick() and wait()
// survive. A bounded wait remains for cursor polling and session watchdogs.
class SessionEvents {
 public:
  void notify(bool activity = false) {
    {
      std::lock_guard lock(mutex_);
      ready_ = true;
      activity_ |= activity;
    }
    cv_.notify_one();
  }
  bool take_activity() {
    std::lock_guard lock(mutex_);
    return std::exchange(activity_, false);
  }
  void wait(std::chrono::milliseconds limit) {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, limit, [&]{ return ready_; });
    ready_ = false;
  }
 private:
  std::condition_variable cv_;
  std::mutex mutex_;
  bool ready_ = false, activity_ = false;
};

class DesktopSource : public webrtc::VideoTrackSource, public webrtc::DesktopCapturer::Callback {
 public:
  explicit DesktopSource(bool synthetic=false,rp::Quality quality={},bool nvenc_available=NvEncoder::available())
      :VideoTrackSource(false),nvenc_available_(nvenc_available),synthetic_(synthetic),quality_(quality){
    network_bps=0;
    const char* configured_floor=std::getenv("RDPPLUS_RDPT_MIN_RESOLUTION");
    if(configured_floor&&*configured_floor)
      if(auto parsed=rdpt_host_detail::parse_resolution_floor(configured_floor)){rdpt_min_resolution_=*parsed;has_env_min_resolution_=true;}
  }
  std::shared_ptr<SessionEvents> events = std::make_shared<SessionEvents>();
  void input_activity() {
    events->notify(true);
    {
      std::lock_guard lock(capture_mutex_);
      capture_requested_ = true;
    }
    capture_cv_.notify_one();
  }
  void RequestRefreshFrame() override { refresh_ = true; }
  void request_keyframe(){keyframe_requested_.store(true,std::memory_order_release);events->notify();}
  bool take_keyframe_request(){return keyframe_requested_.exchange(false,std::memory_order_acq_rel);}
  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink,
                       const webrtc::VideoSinkWants& wants) override {
    webrtc::VideoTrackSource::AddOrUpdateSink(sink, wants);
    // WebRTC can attach after the last DXGI present. RDPT consumes the
    // immutable cache directly, without asking capture to repeat the frame.
    if (!rdpt_active_) refresh_ = true;
  }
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
        publish(webrtc::VideoFrame::Builder().set_video_frame_buffer(buffer).set_timestamp_us(webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build());
        frames++;deadline+=std::chrono::microseconds(1000000/quality_.fps);auto current=std::chrono::steady_clock::now();if(deadline<current)deadline=current;wait_capture(deadline);
      }return;
    }
    while(!stopping_){
      bool allow_directx=GetSystemMetrics(SM_REMOTESESSION)==0;
      if(run_gpu(allow_directx))return;
      if(!allow_directx){
        if(run_gdi()&&!stopping_)continue;
        return;
      }
      break;
    }
    std::cout<<"CAPTURE cpu_backend=directx\n";
    run_directx_capture(false);
  });}
  // Event-driven GPU capture. Returns false when the CPU path must take over
  // (unsupported display setup, or duplication that cannot be recovered).
  bool run_gpu(bool& allow_directx){
    if(const char* mode=std::getenv("RDPPLUS_CAPTURE");mode&&std::string(mode)=="cpu"){std::cout<<"CAPTURE cpu reason=forced\n";return false;}
    if(!allow_directx){std::cout<<"CAPTURE cpu reason=remote_session\n";return false;}
    if(!nvenc_available_){std::cout<<"CAPTURE cpu reason=no_nvenc\n";return false;}
    // A removed device invalidates every view, query, comparison hash and
    // pending conversion. Re-enter with an entirely new capture generation.
    int resets = 0;
    while (!stopping_) {
      GpuDesktop gpu;
      const auto started = std::chrono::steady_clock::now();
      if (run_gpu_device(gpu, allow_directx, resets != 0)) return true;
      if (!gpu.device_removed()) return false;
      if (std::chrono::steady_clock::now() - started > std::chrono::seconds(5)) resets = 0;
      if (++resets > 3) {
        std::cerr << "CAPTURE cpu reason=device_recovery_exhausted\n";
        allow_directx = false;
        return false;
      }
      std::cerr << "CAPTURE device_removed rebuilding attempt=" << resets << '\n';
      std::this_thread::sleep_for(std::chrono::milliseconds(50 * resets));
    }
    return true;
  }
  bool run_gpu_device(GpuDesktop& gpu, bool& allow_directx, bool rebuilding) {
    std::string reason;
    int open_attempt = 0;
    for (; open_attempt < 30; ++open_attempt) {
      reason = gpu.open(quality_.width, quality_.height);
      if (reason.empty()) break;
      if (gpu.device_removed()) return false;
      if (reason != "duplicate_failed" && reason != "empty_display" &&
          !(rebuilding && reason == "no_nvidia_device")) break;
      if (stopping_) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!reason.empty()) {
      if (reason == "duplicate_failed" || (rebuilding && reason == "no_nvidia_device")) allow_directx = false;
      std::cout << "CAPTURE cpu reason=" << reason << " retries=" << open_attempt << '\n';
      return false;
    }
    if (open_attempt > 0) std::cout << "CAPTURE gpu_open_retry count=" << open_attempt << '\n';
    {std::lock_guard lock(geometry_mutex_);geometry_={gpu.width,gpu.height,gpu.origin_x,gpu.origin_y,gpu.source_width,gpu.source_height};}
    cursor_embedded=false;
    std::cout<<"CAPTURE gpu "<<gpu.width<<"x"<<gpu.height<<" from "<<gpu.source_width<<"x"<<gpu.source_height<<'\n';
    // Benchmark only: convert the last desktop image every interval even when idle.
    const bool bench=std::getenv("RDPPLUS_BENCH_CONVERT")!=nullptr;
    using clock=std::chrono::steady_clock;
    webrtc::scoped_refptr<D3DFrame> last;
    auto lost_since=clock::time_point{};auto convert_since=clock::time_point{};bool convert_pending=false;int64_t pending_capture_us=0;int applied_level=0;
    int applied_out_w=gpu.width,applied_out_h=gpu.height;uint64_t failed_plan_gen=0;
    auto emit=[&](const webrtc::scoped_refptr<D3DFrame>& frame,int64_t captured_us){
      publish(webrtc::VideoFrame::Builder().set_video_frame_buffer(frame).set_timestamp_us(captured_us).set_rotation(webrtc::kVideoRotation_0).build());
       ++frames;note_capture_success();
    };
    while(!stopping_){
      if (gpu.device_removed()) return false;
      // Retain the copied desktop and output slot across retries, including the
      // last update before the desktop goes idle. Resize only between frames.
      if(!convert_pending){
        const CapturePlan plan=capture_plan_?capture_plan_->read():CapturePlan{};
        if(plan.active){
          if(plan.encode_width>0&&plan.encode_height>0&&plan.generation!=failed_plan_gen){
            const int target_w=std::clamp(plan.encode_width&~1,2,std::max(2,gpu.width));
            const int target_h=std::clamp(plan.encode_height&~1,2,std::max(2,gpu.height));
            if(target_w!=applied_out_w||target_h!=applied_out_h){
              // Only the encoded size changes; geometry_ stays the full logical session size.
              if(gpu.resize(target_w,target_h)){
                applied_out_w=target_w;applied_out_h=target_h;applied_level=0;
                std::cout<<"CAPTURE_PLAN resize "<<target_w<<"x"<<target_h<<" fps="<<plan.capture_fps<<" gen="<<plan.generation<<'\n';
                if(last){
                  convert_pending=true;convert_since=clock::now();pending_capture_us=webrtc::TimeMicros();
                }
              }else{
                failed_plan_gen=plan.generation;
                if(capture_plan_)capture_plan_->report_failed(plan.generation);
                std::cout<<"CAPTURE_PLAN resize_failed "<<target_w<<"x"<<target_h<<" gen="<<plan.generation<<'\n';
              }
            }
          }
        }else{
          const int level=scale_step(gpu.width,gpu.height);
          const int target_w=rp::ScaleLadder::width(gpu.width,level),target_h=rp::ScaleLadder::width(gpu.height,level);
          if(level!=applied_level||target_w!=applied_out_w||target_h!=applied_out_h){
            // Only the encoded size changes; geometry_ stays the full capture size.
            if(gpu.resize(target_w,target_h)){
              applied_level=level;applied_out_w=target_w;applied_out_h=target_h;
              // Re-send the current image at the new size so an idle desktop does not keep the old one.
              if(last){
                convert_pending=true;convert_since=clock::now();pending_capture_us=webrtc::TimeMicros();
              }
            }else{std::cout<<"SCALE resize_failed level="<<level<<'\n';ladder_->hold(applied_level);}
          }
        }
      }
      auto now=clock::now();
      if(convert_pending){
        if(auto frame=gpu.convert(std::chrono::milliseconds(2))){
          last=frame;emit(frame,pending_capture_us);
          convert_pending=false;convert_since={};lost_since={};
        }else if(gpu.failed()||now-convert_since>std::chrono::seconds(2)){
          if (gpu.device_removed()) return false;
          std::cout<<"CAPTURE cpu reason=conversion_failed\n";return false;
        }else{
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        continue;
      }
      // AcquireNextFrame wakes immediately on presents and pointer events.
      // Its timeout bounds shutdown and resize discovery, never video cadence.
      auto result=gpu.acquire(bench ? 1 : 12);
      // Pointer position and shape use the independent cursor channel. They
      // wake the session tick so the cursor can be sent, but never wake RDPT
      // video out of its static idle state.
      if(gpu.cursor_changed())events->notify();
      if(result==GpuDesktop::Result::changed||(bench&&last&&result!=GpuDesktop::Result::lost&&result!=GpuDesktop::Result::error)){
        convert_since=clock::now();convert_pending=true;pending_capture_us=webrtc::TimeMicros();
        continue;
      }
      if(result!=GpuDesktop::Result::lost&&result!=GpuDesktop::Result::error)lost_since={};
      if(result==GpuDesktop::Result::lost||result==GpuDesktop::Result::error){
        // Desktop switches and mode changes invalidate duplication; retry for 2 s.
        if(lost_since==clock::time_point{})lost_since=clock::now();
        if(clock::now()-lost_since>std::chrono::seconds(2)){allow_directx=false;std::cout<<"CAPTURE cpu reason=duplication_lost\n";return false;}
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!gpu.reopen() && gpu.device_removed()) return false;
        continue;
      }
      if(last && refresh_.exchange(false) && !rdpt_active_) emit(last,webrtc::TimeMicros());
    }
    return true;
  }
  void stop(){
    {std::lock_guard lock(capture_mutex_);stopping_=true;}
    capture_cv_.notify_all();
    if(thread_.joinable())thread_.join();
  }
  void set_rdpt_active(bool active){if(!active&&capture_plan_)capture_plan_->clear();rdpt_active_.store(active,std::memory_order_release);scale_reset_requested_.store(true,std::memory_order_release);}
  std::shared_ptr<CapturePlanState> capture_plan()const{return capture_plan_;}
  void cap_for_software(int max_w,int max_h,int max_fps){sw_cap_w_.store(max_w);sw_cap_h_.store(max_h);sw_cap_fps_.store(max_fps);}
  std::chrono::microseconds frame_interval()const{
    if(rdpt_active_)return std::chrono::microseconds(1000000/std::max(60,quality_.fps));
    const int sw_fps=sw_cap_fps_.load();
    const int base_fps=sw_fps>0?std::min(quality_.fps,sw_fps):quality_.fps;
    return std::chrono::microseconds(1000000/std::max(1,std::min({base_fps,network_fps.load(),path_fps.load()})));
  }
  // Native Win32 GDI capture bypasses WebRTC ScreenCapturerWinGdi::HasActiveDisplay(),
  // which rejects RDP sessions where EnumDisplayDevicesW reports zero adapters.
  // Returns true when the session was reattached to the physical console so the
  // caller can retry GPU capture.
  bool run_directx_capture(bool probe){
    if(probe&&!webrtc::ScreenCapturerWinDirectx::IsCurrentSessionSupported()){
      std::cout<<"CAPTURE directx_probe unsupported_session\n";
      return false;
    }
    auto options=webrtc::DesktopCaptureOptions::CreateDefault();
    options.set_allow_directx_capturer(true);
    options.set_prefer_cursor_embedded(false);
    auto capturer=webrtc::DesktopCapturer::CreateScreenCapturer(options);
    if(!capturer){
      std::cerr<<"CAPTURE directx_create_failed probe="<<(probe?1:0)<<'\n';
      if(!probe)set_capture_failed();
      return false;
    }
    if(!capturer->SelectSource(webrtc::kFullDesktopScreenId)){
      std::cerr<<"CAPTURE directx_select_failed probe="<<(probe?1:0)<<'\n';
      if(!probe)set_capture_failed();
      return false;
    }
    directx_probe_active_=probe;
    directx_probe_frame_=false;
    directx_probe_permanent_=false;
    capturer->Start(this);
    auto deadline=std::chrono::steady_clock::now();
    const auto probe_budget=capture_recovery_since_==std::chrono::steady_clock::time_point{}
      ?std::chrono::milliseconds(1000)
      :std::min(std::chrono::milliseconds(1000),std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::seconds(8)-(deadline-capture_recovery_since_)));
    if(probe&&probe_budget<=std::chrono::milliseconds(0)){directx_probe_active_=false;return false;}
    const auto probe_deadline=deadline+(probe?probe_budget:std::chrono::milliseconds(1000));
    while(!stopping_&&(!probe||(!directx_probe_frame_&&!directx_probe_permanent_&&std::chrono::steady_clock::now()<probe_deadline))){
      if(!follow_input_desktop(system_host))note_desktop_rebind_failure();
      capture_started_us_=webrtc::TimeMicros();
      capturer->CaptureFrame();
      if(failed||directx_probe_frame_||directx_probe_permanent_)break;
      deadline+=frame_interval();
      auto current=std::chrono::steady_clock::now();
      if(deadline<current)deadline=current;
      if(probe&&deadline>probe_deadline)deadline=probe_deadline;
      wait_capture(deadline);
    }
    directx_probe_active_=false;
    if(probe)return directx_probe_frame_;
    return !failed;
  }
  bool run_gdi(){
    std::cout<<"CAPTURE cpu_backend=native_gdi\n";
    struct GdiResources {
      HDC mem_dc=nullptr;
      HBITMAP dib=nullptr;
      HGDIOBJ old_obj=nullptr;
      void* bits=nullptr;
      int w=0,h=0;
      void reset_dib(){
        if(mem_dc&&old_obj){SelectObject(mem_dc,old_obj);old_obj=nullptr;}
        if(dib){DeleteObject(dib);dib=nullptr;}
        bits=nullptr;w=h=0;
      }
      void reset_all(){
        reset_dib();
        if(mem_dc){DeleteDC(mem_dc);mem_dc=nullptr;}
      }
      ~GdiResources(){reset_all();}
    } gdi;
    auto deadline=std::chrono::steady_clock::now();
    auto pace=[&]{
      deadline+=frame_interval();
      auto current=std::chrono::steady_clock::now();
      if(deadline<current)deadline=current;
      wait_capture(deadline);
    };
    struct SessionSignature {
      DWORD process_session_id=WTS_CURRENT_SESSION;
      bool remote=false;
      WTS_CONNECTSTATE_CLASS wts_state=WTSDisconnected;
      bool wts_succeeded=false;
      DWORD console_session_id=0xFFFFFFFFu;
    };
    auto query_signature=[&]{
      SessionSignature result;
      ProcessIdToSessionId(GetCurrentProcessId(),&result.process_session_id);
      result.remote=GetSystemMetrics(SM_REMOTESESSION)!=0;
      const auto wts=query_wts_connect_state();
      result.wts_state=wts.state;result.wts_succeeded=wts.succeeded;
      if(wts.succeeded)result.process_session_id=wts.session_id;
      result.console_session_id=WTSGetActiveConsoleSessionId();
      return result;
    };
    SessionSignature last_signature=query_signature();
    bool was_remote_or_disconnected=last_signature.remote||
      (last_signature.wts_succeeded&&last_signature.wts_state==WTSDisconnected);
    auto last_signature_poll=std::chrono::steady_clock::now();
    struct BitBltOutage {
      bool active=false;
      DWORD first_error=ERROR_SUCCESS,retry_error=ERROR_SUCCESS;
      uint64_t total_failures=0,suppressed=0;
      std::chrono::steady_clock::time_point last_log{};
    } bitblt_outage;
    auto summarize_bitblt_failure=[&](DWORD first_error,DWORD retry_error,bool retry_failed){
      const auto now=std::chrono::steady_clock::now();
      if(!bitblt_outage.active){
        bitblt_outage.active=true;bitblt_outage.first_error=first_error;bitblt_outage.total_failures=0;
        bitblt_outage.suppressed=0;bitblt_outage.last_log={};
      }
      bitblt_outage.retry_error=retry_error;
      bitblt_outage.total_failures+=1+(retry_failed?1:0);
      last_wts_state_=query_wts_connect_state();
      note_capture_failure();
      if(bitblt_outage.last_log==std::chrono::steady_clock::time_point{}||
         now-bitblt_outage.last_log>=std::chrono::seconds(5)){
        std::cerr<<"CAPTURE_GDI_OUTAGE first_error="<<bitblt_outage.first_error
                 <<" retry_error="<<bitblt_outage.retry_error
                 <<" wts_state="<<(last_wts_state_.succeeded?wts_connect_state_name(last_wts_state_.state):"query_failed")
                 <<" session_id="<<last_wts_state_.session_id
                 <<" total_failures="<<bitblt_outage.total_failures
                 <<" suppressed="<<bitblt_outage.suppressed<<'\n';
        bitblt_outage.last_log=now;bitblt_outage.suppressed=0;
      }else ++bitblt_outage.suppressed;
    };
    auto retry_after_failure=[&](const char* operation,DWORD error,bool desktop_issue=false,bool bitblt_reported=false){
      if(!bitblt_reported)record_capture_failure(operation,error,desktop_issue);
      const auto& wts=last_wts_state_;
      const bool remote=GetSystemMetrics(SM_REMOTESESSION)!=0;
      const bool connected=wts.succeeded&&(wts.state==WTSActive||wts.state==WTSConnected);
      if(capture_recovery_expired()){set_capture_failed();return false;}
      if(remote&&connected&&!directx_probe_attempted_for_outage_){
        directx_probe_attempted_for_outage_=true;
        // This is a bounded capture-health probe only. Keep rdpt-strict as the
        // sole transport and return to the native GDI path after the probe.
        if(run_directx_capture(true)){
          std::cout<<"CAPTURE directx_probe recovered\n";
        }
      }
      if(capture_recovery_expired()){set_capture_failed();return false;}
      pace();
      return true;
    };
    while(!stopping_){
      const auto signature_now=std::chrono::steady_clock::now();
      if(signature_now-last_signature_poll>=std::chrono::milliseconds(250)){
        last_signature_poll=signature_now;
        last_signature=query_signature();
        const bool active_console=!last_signature.remote&&last_signature.wts_succeeded&&
          last_signature.wts_state==WTSActive&&
          last_signature.console_session_id==last_signature.process_session_id;
        if(was_remote_or_disconnected&&active_console){
          gdi.reset_all();
          request_keyframe();
          std::cout<<"CAPTURE backend_switch=console process_session="<<last_signature.process_session_id<<'\n';
          return true;
        }
        was_remote_or_disconnected=last_signature.remote||
          (last_signature.wts_succeeded&&last_signature.wts_state==WTSDisconnected);
      }
      if(!follow_input_desktop(system_host))note_desktop_rebind_failure();
      const int ox=GetSystemMetrics(SM_XVIRTUALSCREEN),oy=GetSystemMetrics(SM_YVIRTUALSCREEN);
      const int sw=GetSystemMetrics(SM_CXVIRTUALSCREEN),sh=GetSystemMetrics(SM_CYVIRTUALSCREEN);
      if(sw<2||sh<2){
        if(!retry_after_failure("GetSystemMetrics",ERROR_INVALID_WINDOW_HANDLE))return false;
        continue;
      }
      SetLastError(ERROR_SUCCESS);
      HDC screen_dc=GetDC(nullptr);
      if(!screen_dc){
        const DWORD error=GetLastError();
        if(!retry_after_failure("GetDC",error))return false;
        continue;
      }
      if(!gdi.mem_dc){
        SetLastError(ERROR_SUCCESS);
        gdi.mem_dc=CreateCompatibleDC(screen_dc);
        if(!gdi.mem_dc){
          const DWORD error=GetLastError();
          ReleaseDC(nullptr,screen_dc);gdi.reset_all();
          if(!retry_after_failure("CreateCompatibleDC",error))return false;
          continue;
        }
      }
      if(gdi.mem_dc&&(sw!=gdi.w||sh!=gdi.h||!gdi.dib)){
        gdi.reset_dib();
        BITMAPINFO bi{};
        bi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth=sw;
        bi.bmiHeader.biHeight=-sh;
        bi.bmiHeader.biPlanes=1;
        bi.bmiHeader.biBitCount=32;
        bi.bmiHeader.biCompression=BI_RGB;
        SetLastError(ERROR_SUCCESS);
        gdi.dib=CreateDIBSection(screen_dc,&bi,DIB_RGB_COLORS,&gdi.bits,nullptr,0);
        const DWORD dib_error=GetLastError();
        if(!gdi.dib||!gdi.bits){
          gdi.reset_dib();ReleaseDC(nullptr,screen_dc);
          if(!retry_after_failure("CreateDIBSection",dib_error))return false;
          continue;
        }
        SetLastError(ERROR_SUCCESS);
        gdi.old_obj=SelectObject(gdi.mem_dc,gdi.dib);
        const DWORD select_error=GetLastError();
        if(gdi.old_obj==HGDI_ERROR){
          gdi.reset_dib();ReleaseDC(nullptr,screen_dc);
          if(!retry_after_failure("SelectObject",select_error))return false;
          continue;
        }
        gdi.w=sw;gdi.h=sh;
      }
      bool ok=false;
      if(gdi.mem_dc&&gdi.dib&&gdi.bits){
        capture_started_us_=webrtc::TimeMicros();
        SetLastError(ERROR_SUCCESS);
        ok=BitBlt(gdi.mem_dc,0,0,sw,sh,screen_dc,ox,oy,SRCCOPY|CAPTUREBLT)!=FALSE;
        if(!ok){
          const DWORD first_error=GetLastError();
          SetLastError(ERROR_SUCCESS);
          ok=BitBlt(gdi.mem_dc,0,0,sw,sh,screen_dc,ox,oy,SRCCOPY)!=FALSE;
          if(!ok){
            const DWORD retry_error=GetLastError();
            summarize_bitblt_failure(first_error,retry_error,true);
            ReleaseDC(nullptr,screen_dc);gdi.reset_all();
            if(system_host&&reattach_disconnected_session_to_console(true)){
              std::this_thread::sleep_for(std::chrono::milliseconds(300));
              return true;
            }
            if(!retry_after_failure("BitBlt(SRCCOPY)",retry_error,false,true))return false;
            continue;
          }
          summarize_bitblt_failure(first_error,ERROR_SUCCESS,false);
        }
      }else{
        ReleaseDC(nullptr,screen_dc);
        if(!retry_after_failure("GDI resources",ERROR_INVALID_HANDLE))return false;
        continue;
      }
      ReleaseDC(nullptr,screen_dc);
      GdiFlush();
      emit_bgra_frame(static_cast<const uint8_t*>(gdi.bits),sw*4,sw,sh,ox,oy,false);
      note_capture_success();
      bitblt_outage={};
      pace();
    }
    return false;
  }
  void OnCaptureResult(webrtc::DesktopCapturer::Result result,std::unique_ptr<webrtc::DesktopFrame> frame) override {
    if(result==webrtc::DesktopCapturer::Result::ERROR_PERMANENT){
      if(directx_probe_active_){directx_probe_permanent_=true;return;}
      set_capture_failed();
      return;
    }
    // ERROR_TEMPORARY uses the same monotonic outage budget as native GDI.
    if(result==webrtc::DesktopCapturer::Result::ERROR_TEMPORARY||
       result!=webrtc::DesktopCapturer::Result::SUCCESS||!frame){
      note_capture_failure();
      if(!directx_probe_active_&&capture_recovery_expired())set_capture_failed();
      return;
    }
    note_capture_success();
    if(directx_probe_active_){directx_probe_frame_=true;return;}
    emit_bgra_frame(frame->data(),frame->stride(),frame->size().width(),frame->size().height(),frame->top_left().x(),frame->top_left().y(),frame->may_contain_cursor());
  }
  void emit_bgra_frame(const uint8_t* data,int stride,int sourceW,int sourceH,int originX,int originY,bool embedded_cursor){
    // When a software encoder is active (outside CapturePlan), discard captures before allocating or
    // converting a full desktop frame. Capture cadence can exceed its capacity.
    const CapturePlan plan=capture_plan_?capture_plan_->read():CapturePlan{};
    const int sw_fps=(rdpt_active_||plan.active)?0:sw_cap_fps_.load(std::memory_order_acquire);
    const int64_t now=webrtc::TimeMicros();
    // Allow 2ms scheduler jitter so a slightly early callback doesn't skip a full frame interval.
    if(sw_fps>0&&last_software_emit_us_&&now-last_software_emit_us_<std::max(0,1000000/sw_fps-2000))return;
    if(sw_fps>0)last_software_emit_us_=now;
    const double ratio=std::min({1.0,double(quality_.width)/sourceW,double(quality_.height)/sourceH});
    int baseW=std::max(2,int(sourceW*ratio)&~1),baseH=std::max(2,int(sourceH*ratio)&~1);
    {std::lock_guard lock(geometry_mutex_);geometry_={baseW,baseH,originX,originY,sourceW,sourceH};}
    cursor_embedded=embedded_cursor;
    int w=baseW,h=baseH;
    if(plan.active){
      if(plan.encode_width>0&&plan.encode_height>0){
        w=std::clamp(plan.encode_width&~1,2,baseW);
        h=std::clamp(plan.encode_height&~1,2,baseH);
      }
    }else{
      const int level=scale_step(baseW,baseH);
      w=rp::ScaleLadder::width(baseW,level);
      h=rp::ScaleLadder::width(baseH,level);
      const int sw_w=sw_cap_w_.load(),sw_h=sw_cap_h_.load();
      if(sw_w>0&&sw_h>0&&(w>sw_w||h>sw_h)){
        const double sw_scale=std::min(double(sw_w)/w,double(sw_h)/h);
        w=std::max(2,int(w*sw_scale)&~1);
        h=std::max(2,int(h*sw_scale)&~1);
      }
    }
    auto i420=webrtc::I420Buffer::Create(w,h);
    if(w!=sourceW||h!=sourceH){scaled_.resize(size_t(w)*h*4);libyuv::ARGBScale(data,stride,sourceW,sourceH,scaled_.data(),w*4,w,h,libyuv::kFilterBilinear);data=scaled_.data();stride=w*4;}
    libyuv::ARGBToI420(data,stride,i420->MutableDataY(),i420->StrideY(),i420->MutableDataU(),i420->StrideU(),i420->MutableDataV(),i420->StrideV(),w,h);
    auto video=webrtc::VideoFrame::Builder().set_video_frame_buffer(i420).set_timestamp_us(capture_started_us_?capture_started_us_:webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build();
    publish(video);frames++;
  }
  rp::DisplayGeometry geometry(){std::lock_guard lock(geometry_mutex_);return geometry_;}
  std::atomic<bool> cursor_embedded{false};
  std::atomic<unsigned> test_marker{0};
  std::atomic<bool> failed{false};std::atomic<uint64_t> frames{0};
  std::string failure_reason() const {
    std::lock_guard lock(failure_reason_mutex_);
    return failure_reason_.empty()?"capture_failed:backend_unavailable":failure_reason_;
  }
 protected:webrtc::VideoSourceInterface<webrtc::VideoFrame>* source()override{return &broadcaster_;}
 private:
  void log_capture_win32_failure(const char* operation,DWORD error){
    const auto now=std::chrono::steady_clock::now();
    const std::string key=std::string(operation)+":"+std::to_string(error);
    if(key!=last_capture_log_key_||last_capture_log_at_==std::chrono::steady_clock::time_point{}||now-last_capture_log_at_>=std::chrono::seconds(1)){
      std::cerr<<"CAPTURE_GDI "<<operation<<" failed err="<<error<<'\n';
      last_capture_log_key_=key;last_capture_log_at_=now;
    }
  }
  void log_capture_wts_state(){
    const auto now=std::chrono::steady_clock::now();
    const std::string key=std::to_string(last_wts_state_.session_id)+":"+
      (last_wts_state_.succeeded?wts_connect_state_name(last_wts_state_.state):"query_failed")+":"+
      std::to_string(last_wts_state_.error);
    if(key!=last_capture_wts_log_key_||last_capture_wts_log_at_==std::chrono::steady_clock::time_point{}||now-last_capture_wts_log_at_>=std::chrono::seconds(1)){
      std::cerr<<"CAPTURE_GDI wts_session="<<last_wts_state_.session_id;
      if(last_wts_state_.succeeded)std::cerr<<" wts_state="<<wts_connect_state_name(last_wts_state_.state);
      else std::cerr<<" wts_query_failed err="<<last_wts_state_.error;
      std::cerr<<'\n';
      last_capture_wts_log_key_=key;last_capture_wts_log_at_=now;
    }
  }
  void note_capture_failure(bool desktop_issue=false){
    if(capture_recovery_since_==std::chrono::steady_clock::time_point{})capture_recovery_since_=std::chrono::steady_clock::now();
    if(desktop_issue)desktop_rebind_failed_=true;
  }
  void note_desktop_rebind_failure(){
    note_capture_failure(true);
    last_wts_state_=query_wts_connect_state();
    log_capture_wts_state();
  }
  void record_capture_failure(const char* operation,DWORD error,bool desktop_issue=false){
    log_capture_win32_failure(operation,error);
    last_wts_state_=query_wts_connect_state();
    log_capture_wts_state();
    note_capture_failure(desktop_issue);
  }
  bool capture_recovery_expired()const{
    return capture_recovery_since_!=std::chrono::steady_clock::time_point{}&&
      std::chrono::steady_clock::now()-capture_recovery_since_>=std::chrono::seconds(8);
  }
  void note_capture_success(){
    capture_recovery_since_={};
    desktop_rebind_failed_=false;
    directx_probe_attempted_for_outage_=false;
  }
  void set_capture_failed(){
    last_wts_state_=query_wts_connect_state();
    std::string reason;
    if(last_wts_state_.succeeded&&last_wts_state_.state==WTSDisconnected)reason="capture_failed:rdp_disconnected";
    else if(desktop_rebind_failed_)reason="capture_failed:desktop_unavailable";
    else reason="capture_failed:backend_unavailable";
    bool first=false;
    {
      std::lock_guard lock(failure_reason_mutex_);
      if(failure_reason_.empty()){failure_reason_=reason;first=true;}
    }
    failed.store(true);
    if(first)std::cerr<<"CAPTURE_FAILED reason="<<reason<<'\n';
  }
  void publish(const webrtc::VideoFrame& frame) {
    capture_plan_->retain(frame);
    broadcaster_.OnFrame(frame);
    if (!frames.load()) events->notify();
  }
  void wait_capture(std::chrono::steady_clock::time_point& deadline) {
    std::unique_lock lock(capture_mutex_);
    if (capture_cv_.wait_until(lock, deadline, [&]{return stopping_ || capture_requested_;})) {
      capture_requested_ = false;
      deadline = std::chrono::steady_clock::now();
    }
  }
  std::condition_variable capture_cv_;
  std::mutex capture_mutex_;
  bool capture_requested_ = false;
  std::atomic<bool> refresh_{false},keyframe_requested_{false};
  const bool nvenc_available_;
  // The encoded size follows the send rate (see scale_ladder.hpp); capture thread only.
  int scale_step(int base_width,int base_height){
    if(quality_.lock_resolution&&!has_env_min_resolution_&&sw_cap_w_.load()==0&&sw_cap_h_.load()==0)return 0;
    if(scale_reset_requested_.exchange(false,std::memory_order_acq_rel))ladder_.reset();
    if(!ladder_||!ladder_->same_base(base_width,base_height))ladder_.emplace(base_width,base_height,quality_.fps,quality_.bitrate);
    static const uint32_t forced=[]{const char* v=std::getenv("RDPPLUS_TEST_TARGET_KBPS");return v?uint32_t(std::atoi(v))*1000u:0u;}();
    const uint32_t target=forced?forced:network_bps.load();
    const int previous=ladder_->level();
    ladder_->update(now_ms(),target);
    int level=ladder_->level();
    if(rdpt_active_.load(std::memory_order_acquire)){
      const int sw_w=sw_cap_w_.load(),sw_h=sw_cap_h_.load();
      const int maximum=rdpt_host_detail::maximum_scale_level_at_resolution_floor(
          base_width,base_height,rdpt_min_resolution_,sw_w,sw_h,rp::ScaleLadder::levels,
          [&](int candidate){return std::pair{rp::ScaleLadder::width(base_width,candidate),rp::ScaleLadder::width(base_height,candidate)};});
      if(level>maximum){ladder_->hold(maximum);level=maximum;}
    }
    if(level!=previous)std::cout<<"SCALE level="<<level<<' '<<rp::ScaleLadder::percent[level]<<"% "<<ladder_->width(level)<<'x'<<ladder_->height(level)<<" target_kbps="<<target/1000<<" reason="<<(level<previous?"rate_recovered":"rate_sustained_low")<<'\n';
    return level;
  }
  std::optional<rp::ScaleLadder> ladder_;
  rdpt_host_detail::ResolutionFloor rdpt_min_resolution_;
  bool has_env_min_resolution_=false;
  std::shared_ptr<CapturePlanState> capture_plan_=std::make_shared<CapturePlanState>();
  std::atomic<bool> rdpt_active_{false},scale_reset_requested_{false};
  std::mutex geometry_mutex_;rp::DisplayGeometry geometry_;webrtc::VideoBroadcaster broadcaster_;std::thread thread_;std::atomic<bool> stopping_{false};std::atomic<int> sw_cap_fps_{0},sw_cap_w_{0},sw_cap_h_{0};bool synthetic_;rp::Quality quality_;std::vector<uint8_t> scaled_;int64_t capture_started_us_=0,last_software_emit_us_=0;
  mutable std::mutex failure_reason_mutex_;std::string failure_reason_;
  WtsConnectStateQuery last_wts_state_{};
  std::chrono::steady_clock::time_point capture_recovery_since_{};
  std::chrono::steady_clock::time_point last_capture_log_at_{},last_capture_wts_log_at_{};
  std::string last_capture_log_key_,last_capture_wts_log_key_;
  bool desktop_rebind_failed_=false,directx_probe_attempted_for_outage_=false;
  std::atomic<bool> directx_probe_active_{false},directx_probe_frame_{false},directx_probe_permanent_{false};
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

// RDPT video prefers NVENC and uses Media Foundation H.264 when needed.
static bool rdpt_supported(){
  static const bool ok=[]{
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
  HostSession(webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory,webrtc::scoped_refptr<DesktopSource> desktop,const std::string& offer,const IceConfig& ice={},bool require_rdpt=false,std::unique_ptr<NvEncoder> warm_nvenc={}):desktop_(std::move(desktop)),factory_(factory),ice_(ice),warm_nvenc_(std::move(warm_nvenc)),require_rdpt_(require_rdpt),rdpt_strict_(require_rdpt){
    // 64: RDPT desktop video through the configured server relay.
    if(require_rdpt || rdpt_supported())capabilities_|=64;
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
    // Construction failures do not run ~HostSession. Detach the observer
    // before unwinding any members, on the signaling thread that owns the PC.
    struct CloseOnFailure {
      webrtc::PeerConnectionInterface* pc;
      ~CloseOnFailure() { if (pc) pc->Close(); }
    } constructing{pc_.get()};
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
          parameters_ready_=true;desktop_->events->notify();
          if(media_test_host)std::cout<<"TEST_PHASE local description ready\n";
        });pc_->SetLocalDescription(local.get(),sdp);
      });pc_->CreateAnswer(create.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
    });pc_->SetRemoteDescription(set.get(),description.release());
    if(media_test_host)std::cout<<"TEST_PHASE constructor finished\n";
    constructing.pc = nullptr;
  }
  ~HostSession(){
    if(remote_cam_track_&&virtual_cam_)remote_cam_track_->RemoveSink(virtual_cam_.get());
    remote_cam_track_=nullptr;remote_mic_track_=nullptr;virtual_cam_.reset();
    if(pointer_){pointer_->UnregisterObserver();pointer_->Close();pointer_=nullptr;}
    if(rdpt_){rdpt_->stop();rdpt_.reset();}
    desktop_->set_rdpt_active(false);
    fail("local_session_close");
    for(auto& dc:{channel_,pointer_,rdpt_channel_})if(dc){dc->UnregisterObserver();dc->Close();}
    if(pc_)pc_->Close();std::lock_guard lock(input_mutex_);release_all();
  }
  // Credentials for relay allocations made later in a long session.
  // One bounded acknowledgement wait lets SCTP deliver the notice before PC close.
  static constexpr int64_t takeover_ack_ms=1000;
  std::atomic<bool> takeover_ack{false};
  void takeover(){
    std::lock_guard lock(input_mutex_);release_all();fail("session_takeover");
    const std::string notice="session-takeover";
    if(open(channel_))channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(notice.data(),notice.size()),false));
  }
  void close_with_reason(const std::string& reason,bool notify_peer){
    if(!notify_peer){fail(reason);return;}
    if(close_pending_.active)return;
    close_pending_.active=true;close_pending_.reason=reason;close_pending_.started=now_ms();close_pending_.ack=false;
    close_pending_.sent=false;
    if(open(channel_)){
      const std::string notice="session-closed:"+reason;
      close_pending_.sent=channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(notice.data(),notice.size()),false));
    }
    desktop_->events->notify();
  }
  void update_ice(const IceConfig& ice){ice_=ice;}
  std::string answer(){std::lock_guard lock(answer_mutex_);return answer_;}
  void tick(){
    if(close_pending_.active){
      const auto elapsed=std::max<int64_t>(0,now_ms()-close_pending_.started);
      if(close_pending_.ack||!open(channel_)||elapsed>=800){
        std::cout<<"SESSION_CLOSE_NOTICE sent="<<(close_pending_.sent?1:0)
                 <<" ack="<<(close_pending_.ack?1:0)<<" elapsed_ms="<<elapsed<<'\n';
        const auto reason=close_pending_.reason;close_pending_.active=false;
        fail(reason);
        if(channel_)channel_->Close();
        if(pc_)pc_->Close();
      }
      return;
    }
    // Apply sender parameters after SDP's completion callback has unwound.
    // Calling the synchronous sender proxy from that callback can deadlock.
    if(parameters_ready_.exchange(false)){
      if(media_test_host)std::cout<<"TEST_PHASE sender parameters\n";
      if(!apply_quality(pc_,sender_))fail("session_processing_failed");
    }
    if(first_relay_at_>0&&now_ms()-first_relay_at_>=kRelayGatherSettleMs){
      std::lock_guard lock(answer_mutex_);
      if(answer_.empty()&&pc_){
        auto local=pc_->local_description();
        if(local){
          std::string s;local->ToString(&s);
          if(s.find(" typ relay")!=std::string::npos){
            answer_=std::move(s);
            first_relay_at_=0;
            desktop_->events->notify();
          }
        }
      }else{
        first_relay_at_=0;
      }
    }
    if(desktop_->take_keyframe_request()&&!pause_webrtc_video()){
      if(!apply_quality(pc_,sender_,0,true))fail("keyframe_request_failed");
    }
    clipboard_.tick();
    if(virtual_cam_)virtual_cam_->tick();
    process_rdpt();
    if (desktop_->events->take_activity() && rdpt_) rdpt_->notify_activity();
    if(require_rdpt_&&welcomed_&&!rdpt_channel_&&now_ms()-welcomed_at_>10000){
      std::cout<<"RDPT_REQUIRED_MISSING\n";
      fail("rdpt_required");
      std::lock_guard lock(input_mutex_);release_all();return;
    }
    // While RDPT carries video, WebRTC video stats are idle and must not steer the path caps.
    if(ready&&!rdpt_video_&&!rdpt_strict_&&now_ms()-rate_logged_>=1000){
      rate_logged_=now_ms();
      pc_->GetStats(webrtc::make_ref_counted<RateStats>("relay",stable_start_).get());
    }
    std::lock_guard lock(input_mutex_);
    if(failed)return;
    if(!media_test_host&&welcomed_)touch_injector_.tick(now_ms(),system_host,[]{return follow_input_desktop();});
    if(connection_grace_.expired(now_ms(),desktop_->quality().cellular?rp::ConnectionGrace::cellular_ms:rp::ConnectionGrace::fixed_ms)){fail("connection_recovery_timeout");release_all();return;}
    if(welcomed_&&!open(channel_)){fail("input_channel_closed");release_all();return;}
    if(open(channel_)){
      auto geometry=desktop_->geometry();
      if(!welcomed_&&geometry.width>0){
        geometry_=geometry;
        std::vector<uint8_t> p;rp::put(p,geometry.width,4);rp::put(p,geometry.height,4);send(rp::Type::welcome,p);welcomed_=true;welcomed_at_=now_ms();ready=true;last_received_=now_ms();
        // An RDPT channel may have queued its offer before welcome. Process it
        // on this same signaling turn now that protocol ordering is satisfied.
        process_rdpt();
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
          auto caps=cursor_capabilities_with_focus(capabilities_,ime_focus_detector_.editable(0));
          log_session_caps(caps);
          std::vector<uint8_t> p;rp::put(p,input_sequence_.last(),8);rp::put(p,test_x_,4);rp::put(p,test_y_,4);rp::put(p,0,1);rp::put(p,1,1);rp::put(p,caps,2);send_cursor(p);return;
        }
        if(system_host)follow_input_desktop();
        CURSORINFO ci{sizeof(ci)};
        if(GetCursorInfo(&ci)){
          uint8_t shape=cursor_shape_from_hcursor(ci.hCursor);
          int x=geometry.remote_x(ci.ptScreenPos.x),y=geometry.remote_y(ci.ptScreenPos.y);
          bool showing=(ci.flags&CURSOR_SHOWING)!=0;
          RECT clip{};
          const bool clip_valid=GetClipCursor(&clip)!=0;
          const int vx=GetSystemMetrics(SM_XVIRTUALSCREEN),vy=GetSystemMetrics(SM_YVIRTUALSCREEN);
          const RECT virtual_rect{vx,vy,vx+GetSystemMetrics(SM_CXVIRTUALSCREEN),vy+GetSystemMetrics(SM_CYVIRTUALSCREEN)};
          const bool was_locked=cursor_locked_;
          cursor_locked_=cursor_lock_detector_.update(showing,clip_valid,clip,virtual_rect,ci.ptScreenPos,now_ms());
          if(cursor_locked_!=was_locked)std::cerr<<"CURSOR_LOCK "<<(cursor_locked_?"on":"off")<<" host="<<kHostVersion<<'\n';
          bool visible=showing&&!desktop_->cursor_embedded;
          bool image_ready=false;
          if(cursor_subscribed_&&ci.hCursor)image_ready=send_cursor_image(ci.hCursor,geometry);
          if(shape==uint8_t(rp::CursorShape::custom)){
            if(image_ready)cursor_wire_shape_=shape;
            else shape=cursor_wire_shape_;
          }else cursor_wire_shape_=shape;
          if(!ci.hCursor)cursor_handle_=nullptr;
          auto caps=cursor_capabilities_with_focus(capabilities_,ime_focus_detector_.editable(shape));
          if(cursor_locked_)caps=uint16_t(caps|rp::kCapabilityCursorLocked);
          log_session_caps(caps);
          std::vector<uint8_t> p;rp::put(p,input_sequence_.last(),8);rp::put(p,uint32_t(x),4);rp::put(p,uint32_t(y),4);rp::put(p,shape,1);rp::put(p,visible?1:0,1);rp::put(p,caps,2);send_cursor(p);
        }else if(cursor_locked_){
          // GetCursorInfo may fail across UAC/Winlogon transitions; notify the client so it unlocks too.
          cursor_locked_=false;
          cursor_lock_detector_.reset();
          std::cerr<<"CURSOR_LOCK off source=cursor_info_unavailable host="<<kHostVersion<<'\n';
          auto caps=cursor_capabilities_with_focus(capabilities_,false);
          int x=geometry.width/2,y=geometry.height/2;
          if(cursor_sent_.size()>=16){x=int32_t(rp::get(cursor_sent_,8,4));y=int32_t(rp::get(cursor_sent_,12,4));}
          std::vector<uint8_t> p;rp::put(p,input_sequence_.last(),8);rp::put(p,uint32_t(x),4);rp::put(p,uint32_t(y),4);rp::put(p,0,1);rp::put(p,0,1);rp::put(p,caps,2);send_cursor(p);
        }
      }
    }
  }
  void OnMessage(const webrtc::DataBuffer& buffer)override{
    std::lock_guard lock(input_mutex_);
    if(!buffer.binary){
      const std::string text(reinterpret_cast<const char*>(buffer.data.data()),buffer.data.size());
      if(text=="session-closed-ack"){
        if(close_pending_.active){close_pending_.ack=true;desktop_->events->notify();}
        return;
      }
      if(failed && text=="session-takeover-ack") {
        takeover_ack=true;desktop_->events->notify();return;
      }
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
    switch(msg->type) {
      case rp::Type::button: case rp::Type::wheel: case rp::Type::key: case rp::Type::text:
      case rp::Type::touch: case rp::Type::release_all:
        ime_focus_detector_.reset();
        desktop_->input_activity();
        break;
      default: break;
    }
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
        case rp::Type::relative_move:
          std::cout<<"TEST_RELATIVE "<<int32_t(rp::get(p,0,4))<<" "<<int32_t(rp::get(p,4,4))<<'\n';break;
        case rp::Type::mouse_mode:set_relative_mode(p[0]!=0,"mouse_mode");std::cout<<"TEST_MOUSE_MODE "<<int(p[0])<<'\n';break;
        case rp::Type::host_info_request:{
          std::ostringstream info;info<<kHostVersion<<" caps=0x"<<std::hex<<capabilities_<<" input="<<((capabilities_&512)?"relative":"absolute");
          auto text=info.str();send(rp::Type::host_info,std::vector<uint8_t>(text.begin(),text.end()));
          std::cout<<"TEST_HOST_INFO "<<text<<'\n';break;
        }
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
      case rp::Type::move:if(relative_mode_)break;if(!position())fail("session_processing_failed");break;
      case rp::Type::relative_move:{
        const int32_t dx=int32_t(rp::get(p,0,4)),dy=int32_t(rp::get(p,4,4));
        auto in=relative_mouse_input(dx,dy);
        if(!in){if(dx||dy){fail("session_processing_failed");break;}break;}
        // Ignore late relative packets once the client switched back to absolute mode.
        if(!relative_mode_)break;
        if(!inject(1,&*in))fail("input_injection_rejected");break;
      }
      case rp::Type::mouse_mode:
        if(p[0]>1){fail("session_processing_failed");break;}
        set_relative_mode(p[0]!=0,"mouse_mode");break;
      case rp::Type::host_info_request:{
        std::ostringstream info;info<<kHostVersion<<" caps=0x"<<std::hex<<capabilities_<<" input="<<((capabilities_&512)?"relative":"absolute");
        auto text=info.str();send(rp::Type::host_info,std::vector<uint8_t>(text.begin(),text.end()));break;
      }
      case rp::Type::button:{
        // In relative mode the pointer is wherever the game or Windows put
        // it; warping to the client's last tracked pixel would inject a raw
        // delta and kick the camera off target.
        if(p[8]>4||p[9]>1||(!relative_mode_&&!position())){fail("session_processing_failed");break;}
        unsigned index=p[8];bool down=p[9]!=0;if(buttons_[index]==down)break;
        if(!mouse_button(index,down)){fail("session_processing_failed");break;}
        buttons_[index]=down;
        if(index==0 && !down && !relative_mode_){
          ime_focus_detector_.notify_click(geometry_.native_x(int32_t(rp::get(p,0,4))),
                                           geometry_.native_y(int32_t(rp::get(p,4,4))));
        }
        break;
      }
      case rp::Type::wheel:{
        if(!relative_mode_&&!position()){fail("session_processing_failed");break;}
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
        const auto& contact=contacts.front();
        if(contacts.size()!=1 || contact.state==kTouchCancel){
          touch_tap_.reset();
        }else if(contact.state==kTouchDown && !touch_fallback_ && !touch_injector_.active_count()){
          touch_tap_=contact;
        }else if(touch_tap_ && (contact.id!=touch_tap_->id || contact.state==kTouchDown ||
                 (!touch_fallback_ && touch_injector_.primary_id()!=contact.id) ||
                 std::hypot(double(contact.x-touch_tap_->x),double(contact.y-touch_tap_->y))>12.0)){
          touch_tap_.reset();
        }
        // Native touch is always preferred; when InjectTouchInput fails, degrade this
        // contact sequence to tap=left-click and swipe=natural wheel scroll (never
        // left-button text-selection drag). Once active, keep routing this contact
        // sequence through fallback until UP/CANCEL, then retry native next sequence.
        if(!touch_fallback_){
          if(!touch_injector_.inject(contacts,geometry_,system_host,[]{return follow_input_desktop();},now_ms())&&!contacts.empty()){
            const auto& first=contacts.front();
            touch_fallback_=TouchFallback{first.id,first.x,first.y,first.x,first.y,false};
            std::cerr<<"TOUCH_MOUSE_FALLBACK active id="<<first.id<<'\n';
          }
        }
        if(touch_fallback_){
          auto& fb=*touch_fallback_;
          bool seen=false;
          for(const auto& c:contacts)if(c.id==fb.id){
            seen=true;
            if(c.state==kTouchDown){
              fb.down_x=fb.last_x=c.x;fb.down_y=fb.last_y=c.y;fb.scrolled=false;
              auto in=absolute_mouse_input(geometry_.native_x(c.x),geometry_.native_y(c.y),GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN));
              if(in&&!inject(1,&*in))fail("touch_mouse_fallback_failed");
            }else if(c.state==kTouchUpdate){
              const double dist=std::hypot(double(c.x-fb.down_x),double(c.y-fb.down_y));
              if(!fb.scrolled&&dist>=10.0){fb.scrolled=true;touch_tap_.reset();}
              if(fb.scrolled){
                const int32_t dx=std::clamp((fb.last_x-c.x)*3,-12000,12000);
                const int32_t dy=std::clamp((c.y-fb.last_y)*3,-12000,12000);
                if(dx||dy){
                  auto pos=absolute_mouse_input(geometry_.native_x(fb.down_x),geometry_.native_y(fb.down_y),GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN));
                  if(pos&&!inject(1,&*pos)){fail("touch_mouse_fallback_failed");break;}
                  if(dx){INPUT in{};in.type=INPUT_MOUSE;in.mi.dwFlags=MOUSEEVENTF_HWHEEL;in.mi.mouseData=DWORD(dx);if(!inject(1,&in)){fail("touch_mouse_fallback_failed");break;}}
                  if(dy){INPUT in{};in.type=INPUT_MOUSE;in.mi.dwFlags=MOUSEEVENTF_WHEEL;in.mi.mouseData=DWORD(dy);if(!inject(1,&in)){fail("touch_mouse_fallback_failed");break;}}
                  fb.last_x=c.x;fb.last_y=c.y;
                }
              }
            }else if(c.state==kTouchUp){
              if(!fb.scrolled){
                auto pos=absolute_mouse_input(geometry_.native_x(c.x),geometry_.native_y(c.y),GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN));
                if(!pos||!inject(1,&*pos))fail("touch_mouse_fallback_failed");
                else if(!mouse_button(0,true)||!mouse_button(0,false))fail("touch_mouse_fallback_failed");
              }
              touch_fallback_.reset();
            }else{
              touch_fallback_.reset();
            }
            break;
          }
          if(!seen)touch_fallback_.reset();
        }
        if(touch_tap_ && contact.state==kTouchUp){
          if(!failed)ime_focus_detector_.notify_click(geometry_.native_x(contact.x),geometry_.native_y(contact.y));
          touch_tap_.reset();
        }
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
    // While the client owns a relative pointer, an absolute report is stale
    // (it left the device before the mode switch) and warping for it would be
    // read by a locked game as a huge raw delta.
    if(relative_mode_||(relative_exited_at_&&now_ms()-relative_exited_at_<500))return;
    if(media_test_host){test_x_=x;test_y_=y;std::cout<<"TEST_POINTER seq="<<msg->sequence<<" x="<<x<<" y="<<y<<'\n';}
    else {auto in=absolute_mouse_input(geometry_.native_x(x),geometry_.native_y(y),GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN));if(!in||!inject(1,&*in)){fail("input_injection_rejected");return;}}
    const auto ack=rp::encode(rp::Type::pong,epoch_,msg->sequence,p.subspan(8,8));
    dc->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(ack.data(),ack.size()),true));
  }
  void OnStateChange()override{
    desktop_->events->notify();
    if(channel_&&channel_->state()==webrtc::DataChannelInterface::kClosed){
      if(close_pending_.active)return;
      fail("input_channel_closed");
    }
  }
  void OnBufferedAmountChange(uint64_t)override{}
  void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState)override{}
  void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> channel)override{
    std::lock_guard lock(input_mutex_);
    if(channel->label()=="rdpplus-rdpt-v1"){
      // Validate and register RDPT as soon as SCTP opens it. The client may
      // create this channel before the input channel has supplied geometry.
      // Messages remain queued until welcomed_ so early-open peers follow the
      // same protocol ordering as late-open peers.
      if(rdpt_channel_||!(capabilities_&64)||!channel->ordered()||!channel->reliable()){channel->Close();return;}
      auto events=std::make_unique<ChannelEvents>([this](const webrtc::DataBuffer& b){
        if(b.binary||b.size()>8192)return;
        std::lock_guard lock(signal_mutex_);if(rdpt_inbox_.size()<16)rdpt_inbox_.emplace_back(b.data.cdata<char>(),b.size());
        desktop_->events->notify();
      },[this,channel]{
        if(channel->state()!=webrtc::DataChannelInterface::kClosed)return;
        // A retired channel must never clear a replacement accepted in the
        // meantime. All channel callbacks run on the signaling thread.
        if(rdpt_channel_!=channel)return;
        rdpt_channel_=nullptr;
        std::lock_guard lock(signal_mutex_);rdpt_inbox_.push_back("rdpt-stop channel_closed");desktop_->events->notify();
      });
      rdpt_channel_=channel;channel->RegisterObserver(events.get());observers_.push_back(std::move(events));
      std::cout<<"RDPT_CHANNEL open\n";return;
    }
    if(channel->label()=="rdpplus-clipboard-v1"){if(!welcomed_||!clipboard_.attach(channel))fail("session_processing_failed");return;}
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
      if(ice_.urls.empty()||s.find(" typ relay")!=std::string::npos){std::lock_guard lock(answer_mutex_);if(answer_.empty())answer_=std::move(s);first_relay_at_=0;desktop_->events->notify();}
    }
  }
  void OnIceCandidate(const webrtc::IceCandidateInterface* candidate)override{
    if(ice_.urls.empty()||!candidate)return;
    std::string line;candidate->ToString(&line);
    if(line.find(" typ relay")==std::string::npos)return;
    // Wait briefly after the first relay candidate so all TURN UDP/TCP
    // relay candidates across m-lines are included in the one-shot SDP answer.
    int64_t expected=0;
    if(first_relay_at_.compare_exchange_strong(expected,now_ms()))
      desktop_->events->notify();
  }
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
    if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed)fail("peer_failed");
    else if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected){
      if(connection_grace_.begin(now_ms()))std::cout<<"CONNECTION_RECOVERY_WAIT\n";
    }else if(state==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected){
      if(connection_grace_.clear())std::cout<<"CONNECTION_RECOVERED\n";
    }
  }
  std::atomic<bool> failed{false},ready{false};
 private:
  void fail(const std::string& reason){
    const bool first=!failed.exchange(true);
    if(first){
      {
        std::lock_guard lock(reason_mutex_);
        if(first_reason_.empty())first_reason_=reason;
      }
      std::cerr<<"SESSION_END reason="<<reason<<" elapsed_ms="<<(now_ms()-started_)<<'\n';
    }
  }
  void fail(const char* reason){fail(std::string(reason));}
  bool inject(UINT count,INPUT* input){
    // A SYSTEM host follows the input desktop so UAC prompts and the lock screen accept input.
    if(system_host)follow_input_desktop();
    SetLastError(ERROR_SUCCESS);UINT sent=SendInput(count,input,sizeof(INPUT));DWORD error=GetLastError();
    if(sent==0&&system_host&&follow_input_desktop()){SetLastError(ERROR_SUCCESS);sent=SendInput(count,input,sizeof(INPUT));error=GetLastError();}
    if(sent!=count){
      if(error==ERROR_ACCESS_DENIED&&system_host){
        const int64_t t=now_ms();
        if(!inject_denied_since_){
          inject_denied_since_=t;
          std::cerr<<"INPUT_REJECTED_TRANSIENT win32=5 sent="<<sent<<" requested="<<count<<'\n';
          if(is_session_disconnected())reattach_disconnected_session_to_console(true);
        }
        if(t-inject_denied_since_<2000)return false;
      }
      if(!failed.load())std::cerr<<"INPUT_REJECTED win32="<<error<<" sent="<<sent<<" requested="<<count<<'\n';
      fail("input_injection_rejected");return false;
    }
    inject_denied_since_=0;
    return true;
  }
  const int64_t started_=now_ms();
  rp::ConnectionGrace connection_grace_;
  ClipboardChannel clipboard_{media_test_host,system_host};
  bool key(uint16_t code,bool down){INPUT in{};in.type=INPUT_KEYBOARD;in.ki.wScan=code&0xff;in.ki.dwFlags=KEYEVENTF_SCANCODE|(code&0x100?KEYEVENTF_EXTENDEDKEY:0)|(down?0:KEYEVENTF_KEYUP);return inject(1,&in);}
  bool mouse_button(unsigned index,bool down){
    static const DWORD downs[]={MOUSEEVENTF_LEFTDOWN,MOUSEEVENTF_RIGHTDOWN,MOUSEEVENTF_MIDDLEDOWN,MOUSEEVENTF_XDOWN,MOUSEEVENTF_XDOWN};
    static const DWORD ups[]={MOUSEEVENTF_LEFTUP,MOUSEEVENTF_RIGHTUP,MOUSEEVENTF_MIDDLEUP,MOUSEEVENTF_XUP,MOUSEEVENTF_XUP};
    INPUT in{};in.type=INPUT_MOUSE;in.mi.dwFlags=down?downs[index]:ups[index];if(index>=3)in.mi.mouseData=index==3?XBUTTON1:XBUTTON2;return inject(1,&in);
  }
  void release_all(){
    ime_focus_detector_.reset();
    touch_tap_.reset();
    follow_input_desktop(system_host);
    for(auto code:keys_)pending_release_keys_.insert(code);
    std::vector<uint16_t> released_keys;
    for(auto code:pending_release_keys_)if(key(code,false))released_keys.push_back(code);
    for(auto code:released_keys){pending_release_keys_.erase(code);keys_.erase(code);}
    for(unsigned i=0;i<5;++i)if(buttons_[i])pending_release_buttons_.insert(i);
    std::vector<unsigned> released_buttons;
    for(auto index:pending_release_buttons_)if(mouse_button(index,false))released_buttons.push_back(index);
    for(auto index:released_buttons){pending_release_buttons_.erase(index);buttons_[index]=false;}
    touch_fallback_.reset();
    touch_injector_.cancel_all(system_host,[]{return follow_input_desktop();});
  }
  // One line a user can quote when a client still falls back to absolute input.
  void log_session_caps(uint16_t caps){
    if(caps_logged_)return;
    caps_logged_=true;
    std::cerr<<"INPUT caps=0x"<<std::hex<<caps<<std::dec<<" relative="<<((caps&512)?"on":"off")<<" host="<<kHostVersion<<'\n';
  }
  // Input mode is a property of the client's pointer, not of held buttons; a
  // silence release must not silently drop it back to absolute positioning.
  void set_relative_mode(bool on,const char* source){
    if(relative_mode_==on)return;
    relative_mode_=on;
    relative_exited_at_=on?0:now_ms();
    std::cerr<<"INPUT_MODE "<<(on?"relative":"absolute")<<" source="<<source<<" host="<<kHostVersion<<'\n';
  }
  // Converts a Windows cursor (color, alpha or monochrome/inverting) with
  // WebRTC's helper, which outlines inverting pixels so they stay visible.
 public:
  using CursorMaskSignature=std::array<uint8_t,16*16>;
  static std::optional<WORD> cursor_resource_id(HCURSOR handle){
    if(!handle)return {};
    ICONINFOEXW info{};info.cbSize=sizeof(info);
    if(!GetIconInfoExW(handle,&info))return {};
    const WORD id=info.wResID;
    if(info.hbmColor)DeleteObject(info.hbmColor);
    if(info.hbmMask)DeleteObject(info.hbmMask);
    return id?std::optional<WORD>(id):std::nullopt;
  }
  static std::optional<CursorMaskSignature> normalized_cursor_mask(HCURSOR handle){
    if(!handle)return {};
    ICONINFOEXW info{};info.cbSize=sizeof(info);
    if(!GetIconInfoExW(handle,&info))return {};
    if(info.hbmColor){
      DeleteObject(info.hbmColor);
      if(info.hbmMask)DeleteObject(info.hbmMask);
      return {};
    }
    BITMAP bitmap{};
    const bool valid=info.hbmMask&&GetObjectW(info.hbmMask,sizeof(bitmap),&bitmap)==sizeof(bitmap);
    if(!valid||bitmap.bmWidth<1||bitmap.bmHeight<1||bitmap.bmWidth>4096||bitmap.bmHeight>8192){
      if(info.hbmColor)DeleteObject(info.hbmColor);if(info.hbmMask)DeleteObject(info.hbmMask);return {};
    }
    const int height=bitmap.bmHeight/2;
    const int stride=bitmap.bmWidthBytes>0?bitmap.bmWidthBytes:((bitmap.bmWidth+31)/32)*4;
    const size_t bytes=size_t(stride)*bitmap.bmHeight;
    std::vector<uint8_t> raw(bytes);
    const bool copied=GetBitmapBits(info.hbmMask,LONG(bytes),raw.data())==LONG(bytes);
    CursorMaskSignature result{};
    if(copied&&height>0){
      for(int y=0;y<16;++y){
        const int sy=std::min(height-1,(y*height)/16);
        const auto* and_row=raw.data()+size_t(sy)*stride;
        const auto* xor_row=raw.data()+size_t(sy+height)*stride;
        for(int x=0;x<16;++x){
          const int sx=std::min(bitmap.bmWidth-1,(x*bitmap.bmWidth)/16);
          const uint8_t and_bit=(and_row[sx>>3]>>(7-(sx&7)))&1;
          const uint8_t xor_bit=uint8_t((xor_row[sx>>3]>>(7-(sx&7)))&1);
          result[size_t(y)*16+x]=uint8_t(and_bit|(xor_bit<<1));
        }
      }
    }
    if(info.hbmColor)DeleteObject(info.hbmColor);if(info.hbmMask)DeleteObject(info.hbmMask);
    if(!copied||height<=0)return {};
    return result;
  }
  static uint8_t cursor_shape_from_hcursor(HCURSOR handle){
    if(!handle)return uint8_t(rp::CursorShape::arrow);
    static const std::pair<LPCTSTR,rp::CursorShape> table[]={
      {IDC_ARROW,rp::CursorShape::arrow},
      {IDC_UPARROW,rp::CursorShape::arrow},
      {IDC_IBEAM,rp::CursorShape::ibeam},
      {IDC_HAND,rp::CursorShape::hand},
      {IDC_CROSS,rp::CursorShape::cross},
      {IDC_SIZEWE,rp::CursorShape::size_we},
      {IDC_SIZENS,rp::CursorShape::size_ns},
      {IDC_SIZENWSE,rp::CursorShape::size_nwse},
      {IDC_SIZENESW,rp::CursorShape::size_nesw},
      {IDC_SIZEALL,rp::CursorShape::size_all},
      {IDC_WAIT,rp::CursorShape::wait},
      {IDC_APPSTARTING,rp::CursorShape::appstarting},
      {IDC_NO,rp::CursorShape::no},
      {IDC_HELP,rp::CursorShape::help},
    };
    if(const auto id=cursor_resource_id(handle)){
      for(const auto& [resource,shape]:table){
        if(*id==LOWORD(reinterpret_cast<ULONG_PTR>(resource)))return uint8_t(shape);
      }
    }
    for(const auto& [id,shape]:table){
      if(handle==LoadCursor(nullptr,id))return uint8_t(shape);
    }
    if(const auto mask=normalized_cursor_mask(handle)){
      for(const auto& [id,shape]:table){
        if(const auto standard=normalized_cursor_mask(LoadCursor(nullptr,id));standard&&*standard==*mask)
          return uint8_t(shape);
      }
    }
    return uint8_t(rp::CursorShape::custom);
  }
  static bool cursor_image(HCURSOR handle,const rp::DisplayGeometry& geometry,rp::CursorImage& out){
    if(!handle)return false;
    bool monochrome=false;
    ICONINFOEXW icon{};icon.cbSize=sizeof(icon);
    if(GetIconInfoExW(handle,&icon)){
      monochrome=icon.hbmColor==nullptr;
      if(icon.hbmColor)DeleteObject(icon.hbmColor);
      if(icon.hbmMask)DeleteObject(icon.hbmMask);
    }
    HDC dc=GetDC(nullptr);
    if(!dc)return false;
    std::unique_ptr<webrtc::MouseCursor> cursor(webrtc::CreateMouseCursorFromHCursor(dc,handle));
    ReleaseDC(nullptr,dc);
    if(!cursor||!cursor->image())return false;
    const auto* frame=cursor->image();const int w=frame->size().width(),h=frame->size().height();if(w<1||h<1)return false;
    const double shrink=std::max({1.0,double(w)/rp::cursor_max_side,double(h)/rp::cursor_max_side});
    const int tw=std::clamp(int(std::lround(w/shrink)),1,rp::cursor_max_side),th=std::clamp(int(std::lround(h/shrink)),1,rp::cursor_max_side);
    out.width=tw;out.height=th;out.bgra.assign(size_t(tw)*th*4,0);
    if(tw==w&&th==h)for(int y=0;y<h;++y)memcpy(&out.bgra[size_t(y)*w*4],frame->data()+size_t(y)*frame->stride(),size_t(w)*4);
    else if(libyuv::ARGBScale(frame->data(),frame->stride(),w,h,out.bgra.data(),tw*4,tw,th,monochrome?libyuv::kFilterNone:libyuv::kFilterBox)!=0)return false;
    // The wire format is premultiplied; never let a color channel exceed alpha.
    for(size_t i=0;i<out.bgra.size();i+=4)for(int c=0;c<3;++c)out.bgra[i+c]=std::min(out.bgra[i+c],out.bgra[i+3]);
    out.hot_x=std::clamp(int(std::lround(double(cursor->hotspot().x())/shrink)),0,tw-1);out.hot_y=std::clamp(int(std::lround(double(cursor->hotspot().y())/shrink)),0,th-1);
    out.scale_q10=std::clamp(int(std::lround(1024.0*shrink*geometry.width/std::max(1,geometry.native_width))),64,8192);
    out.id=rp::cursor_id(out);return true;
  }
 private:
  bool send_cursor_image(HCURSOR handle,const rp::DisplayGeometry& geometry){
    const auto now=now_ms();
    if(handle==cursor_handle_ && now<cursor_refresh_at_)return cursor_selected_!=0;
    if(backlog()+rp::header_size+rp::cursor_header_size>24576)return cursor_selected_!=0;
    rp::CursorImage image;
    if(!cursor_image(handle,geometry,image)){
      cursor_handle_=handle;
      cursor_refresh_at_=now+100;
      return cursor_selected_!=0;
    }
    auto send_cursor_payload=[&](const std::vector<uint8_t>& payload){
      if(!open(channel_)||channel_->buffered_amount()>32768)return false;
      send(rp::Type::cursor_image,payload);
      return !failed;
    };
    if(image.id!=cursor_selected_){
      if(cursor_cache_.contains(image.id)){
        if(!send_cursor_payload(rp::cursor_select_payload(image.id)))return cursor_selected_!=0;
      }
      else{
        auto chunks=rp::cursor_image_payloads(image);size_t bytes=0;for(auto& c:chunks)bytes+=c.size()+rp::header_size;
        // Images are optional; retry on a later tick rather than risk the input backlog limit.
        if(backlog()+bytes>24576)return cursor_selected_!=0;
        for(auto& c:chunks)if(!send_cursor_payload(c))return cursor_selected_!=0;
        cursor_cache_.insert(image.id);
      }
      cursor_selected_=image.id;
    }
    cursor_handle_=handle;
    cursor_refresh_at_=now+1000;
    return true;
  }
  // All control messages use the original relay connection.
  void send(rp::Type type,const std::vector<uint8_t>& payload){
    if(!open(channel_))return;
    auto bytes=rp::encode(type,epoch_,++out_sequence_,payload);
    webrtc::DataBuffer buffer(webrtc::CopyOnWriteBuffer(bytes.data(),bytes.size()),true);
    bool sent=false;
    if(open(channel_)&&channel_->buffered_amount()<=32768)sent=channel_->Send(buffer);
    if(!sent)fail("input_send_backlog");
  }
  // Cursor state replaces itself, so it goes only when it changed (or once a second) and
  // only on a channel with little queued. When a mobile path stalls, SCTP drains a few
  // hundred bytes a second; 50 stale positions a second queued ahead of pongs delayed
  // them past the client's 20 s heartbeat. Unsent state is retried on a later tick.
  void send_cursor(const std::vector<uint8_t>& payload){
    // Exclude the acknowledged input sequence. Heartbeats advance it too.
    if(payload==cursor_sent_&&now_ms()-cursor_sent_at_<1000)return;
    auto bytes=rp::encode(rp::Type::cursor,epoch_,out_sequence_+1,payload);
    webrtc::DataBuffer buffer(webrtc::CopyOnWriteBuffer(bytes.data(),bytes.size()),true);
    bool sent=false;
    if(open(channel_)&&channel_->buffered_amount()<=512)sent=channel_->Send(buffer);
    if(sent){++out_sequence_;cursor_sent_=payload;cursor_sent_at_=now_ms();}
  }
  bool open(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& dc)const{return dc&&dc->state()==webrtc::DataChannelInterface::kOpen;}
  uint64_t backlog()const{return open(channel_)?channel_->buffered_amount():0;}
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
  bool set_video_active(const webrtc::scoped_refptr<webrtc::RtpSenderInterface>& s,bool active){
    if(!s)return false;
    auto params=s->GetParameters();for(auto& e:params.encodings){e.active=active;e.request_key_frame=active;}
    auto r=s->SetParameters(params);if(!r.ok())std::cerr<<"Video pause: "<<r.message()<<'\n';return r.ok();
  }
  void rdpt_send(const std::string& text){if(open(rdpt_channel_))rdpt_channel_->Send(webrtc::DataBuffer(text));}
  bool pause_webrtc_video() const { return rdpt_strict_||rdpt_ever_active_; }
  void stop_rdpt(const std::string& reason,bool tell){
    if(!rdpt_)return;
    if(rdpt_->streaming())stable_start_->store(int(uint64_t(rdpt_->rate_bps())*4/5));
    rdpt_->stop();rdpt_.reset();rdpt_start_wanted_=false;desktop_->set_rdpt_active(false);
    desktop_->cap_for_software(0,0,0);rdpt_video_=false;path_fps=240;path_bps=0;
    if(tell)rdpt_send("rdpt-stop "+reason);
    std::cout<<"RDPT_STOP reason="<<reason<<'\n';
  }
  // RDPT negotiation (rdpplus/rdpt/control.hpp), on the signaling thread.
  void process_rdpt(){
    if(!welcomed_)return;
    std::vector<std::string> inbox;{std::lock_guard lock(signal_mutex_);inbox.swap(rdpt_inbox_);}
    for(auto& text:inbox){
      const auto kind=rp::rdpt::control_kind(text);
      if(kind=="rdpt-offer"){
        if(rdpt_ever_active_||webrtc_selected_){rdpt_send("rdpt-reject session_locked");continue;}
        stop_rdpt("reoffer",false);
        auto offer=rp::rdpt::decode_offer(text);
        if(!offer||failed){rdpt_send("rdpt-reject invalid_offer");std::cout<<"RDPT_REJECT invalid_offer\n";continue;}
        auto quality=desktop_->quality();
        const auto max_bps=uint32_t(std::max(1000000,quality.bitrate));
        const auto recovered_start=uint32_t(std::max(0,stable_start_->load()));
        const auto start=rp::rdpt::rdpt_start_rate_bps(max_bps,recovered_start);
        RdptRelaySetup relay;
        if(!ice_.username.empty()){
          if(auto selected=ice_.selected_relay(*offer)) relay.relays.push_back(*selected);
          relay.username=ice_.username;relay.password=ice_.password;
        }
        if(relay.relays.empty()){rdpt_send("rdpt-reject relay_required");std::cout<<"RDPT_REJECT relay_required\n";continue;}
        desktop_->set_rdpt_active(true);
        const auto geo=desktop_->geometry();
        rdpt_=std::make_unique<RdptHost>(*offer,desktop_.get(),quality.fps,start,max_bps,relay,desktop_->capture_plan(),geo.width,geo.height,
            std::move(warm_nvenc_),[events=desktop_->events]{events->notify();});
        rdpt_->set_lock_resolution(quality.lock_resolution);
        if(!rdpt_->open()){rdpt_.reset();desktop_->set_rdpt_active(false);rdpt_send("rdpt-reject socket");std::cout<<"RDPT_REJECT socket\n";continue;}
        std::cout<<"RDPT_OFFER start_kbps="<<start/1000<<" max_kbps="<<max_bps/1000<<" relays="<<relay.relays.size()<<'\n';
      }else if(kind=="rdpt-start"){
        // The client's proof of the path can arrive after this text; wait for it (dead() bounds the wait).
        if(rdpt_)rdpt_start_wanted_=true;else rdpt_send("rdpt-stop no_path");
      }else if(kind=="rdpt-strict"){
        if(!webrtc_selected_){rdpt_strict_=true;if(!set_video_active(sender_,false))fail("rdpt_pause_failed");path_fps=240;path_bps=0;}
      }else if(kind=="rdpt-active"){
        if(!webrtc_selected_&&rdpt_&&rdpt_->streaming()){
          rdpt_video_=true;rdpt_ever_active_=true;rdpt_strict_=true;
          if(!set_video_active(sender_,false))fail("rdpt_pause_failed");path_fps=240;path_bps=0;
          std::cout<<"RDPT_ACTIVE webrtc_video=paused path="<<rdpt_->peer()<<'\n';
        }
      }else if(text=="rdpt-fallback"){
        if(rdpt_ever_active_){rdpt_send("rdpt-fallback-rejected");continue;}
        stop_rdpt("startup_compatibility",false);rdpt_strict_=false;
        const auto active=set_video_active(sender_,true);webrtc_selected_=active;path_fps=240;path_bps=0;
        rdpt_send(active?"rdpt-fallback-ready":"rdpt-fallback-rejected");
        std::cout<<"RDPT_STARTUP_COMPATIBILITY video="<<(active?"ready":"unavailable")<<'\n';
      }else if(kind=="rdpt-stop"){
        stop_rdpt("client_"+rdpt_reason(text.size()>10?text.substr(10):""),false);
      }
    }
    if(!rdpt_)return;
    if(auto answer=rdpt_->take_answer())rdpt_send(*answer);
    while(auto ctrl=rdpt_->take_control())rdpt_send(*ctrl);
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
  std::shared_ptr<std::atomic<int>> stable_start_=std::make_shared<std::atomic<int>>(0);
  std::atomic<bool> parameters_ready_{false};
  webrtc::scoped_refptr<webrtc::DataChannelInterface> channel_;
  webrtc::scoped_refptr<DesktopSource> desktop_;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory_;
  IceConfig ice_;
  std::vector<std::unique_ptr<ChannelEvents>> observers_;
  webrtc::scoped_refptr<webrtc::DataChannelInterface> rdpt_channel_;
  std::vector<std::string> rdpt_inbox_;
  std::unique_ptr<NvEncoder> warm_nvenc_;
  std::unique_ptr<RdptHost> rdpt_;
  bool require_rdpt_=false,rdpt_video_=false,rdpt_start_wanted_=false,rdpt_strict_=false,rdpt_ever_active_=false,webrtc_selected_=false;
  std::mutex signal_mutex_;
  int64_t rate_logged_=0,welcomed_at_=0;
  static constexpr int64_t kRelayGatherSettleMs=350;
  std::atomic<int64_t> first_relay_at_{0};
  std::mutex input_mutex_,answer_mutex_;std::string answer_;
  uint64_t epoch_=0,out_sequence_=0;rp::InputSequence input_sequence_;
  int test_x_=320,test_y_=180;
  // Capabilities: 1 text, 2 clipboard, 4 cursor images, 512 relative mouse, 1024 host info.
#ifdef RDPPLUS_TEST_LEGACY_HOST
  uint16_t capabilities_=7;
#else
  uint16_t capabilities_=7|16|128|512|1024;
#endif
  TouchInjector touch_injector_;
  AsyncTextFocusDetector ime_focus_detector_;
  std::optional<TouchContact> touch_tap_;
  rp::PointerSequence pointer_sequence_;
  webrtc::scoped_refptr<webrtc::DataChannelInterface> pointer_;
  std::vector<uint8_t> cursor_sent_;int64_t cursor_sent_at_=0;
  bool cursor_subscribed_=false;HCURSOR cursor_handle_=nullptr;uint32_t cursor_selected_=0;uint8_t cursor_wire_shape_=uint8_t(rp::CursorShape::arrow);rp::CursorCacheMirror cursor_cache_;
  int64_t cursor_refresh_at_=0;
  int64_t relative_exited_at_=0,inject_denied_since_=0;
  struct TouchFallback { uint16_t id=0; int32_t down_x=0,down_y=0,last_x=0,last_y=0; bool scrolled=false; };
  bool welcomed_=false,silence_released_=false,relative_mode_=false,cursor_locked_=false,buttons_[5]={};std::optional<TouchFallback> touch_fallback_;rp::DisplayGeometry geometry_;std::set<uint16_t> keys_,pending_release_keys_;std::set<unsigned> pending_release_buttons_;int64_t last_received_=0;
  CursorLockDetector cursor_lock_detector_;
  bool caps_logged_=false,relative_logged_=false;
  struct ClosePending { bool active=false,sent=false,ack=false; int64_t started=0; std::string reason; } close_pending_;
  std::mutex reason_mutex_;std::string first_reason_;
};

#include "self_test.hpp"

static bool run_custom_cursor_check(){
  std::array<uint8_t,32*4> and_mask{},xor_mask{};
  and_mask.fill(0xff);
  for(int row=6;row<26;++row)xor_mask[row*4+2]=0x80;
  xor_mask[16*4+1]=xor_mask[16*4+2]=0xff;
  HCURSOR handle=CreateCursor(GetModuleHandleW(nullptr),16,16,32,32,and_mask.data(),xor_mask.data());
  if(!handle)return false;
  const auto shape=HostSession::cursor_shape_from_hcursor(handle);
  rp::CursorImage image;
  const bool converted=HostSession::cursor_image(handle,{800,600,0,0,800,600},image);
  DestroyCursor(handle);
  size_t black=0,white=0,transparent=0;
  for(size_t offset=0;offset<image.bgra.size();offset+=4){
    if(!image.bgra[offset+3])++transparent;
    else if(image.bgra[offset]==0)++black;
    else if(image.bgra[offset]==255)++white;
  }
  const bool valid=shape==uint8_t(rp::CursorShape::custom) && converted && rp::valid_cursor_image(image) &&
      image.hot_x==16 && image.hot_y==16 && black && white && transparent && !rp::cursor_image_payloads(image).empty();
  std::cout<<"CURSOR_CHECK custom_xor shape="<<int(shape)<<" black="<<black<<" white="<<white
           <<" transparent="<<transparent<<" result="<<(valid?"PASS":"FAIL")<<'\n';
  HCURSOR resize=CopyCursor(LoadCursor(nullptr,IDC_SIZENESW));
  if(!resize)return false;
  const auto resize_shape=HostSession::cursor_shape_from_hcursor(resize);
  rp::CursorImage resize_image;
   const bool resize_valid=resize_shape==uint8_t(rp::CursorShape::size_nwse) &&
      HostSession::cursor_image(resize,{800,600,0,0,800,600},resize_image) &&
      rp::valid_cursor_image(resize_image) && !rp::cursor_image_payloads(resize_image).empty();
  DestroyCursor(resize);
  std::cout<<"CURSOR_CHECK custom_resize shape="<<int(resize_shape)<<" result="<<(resize_valid?"PASS":"FAIL")<<'\n';
  return valid && resize_valid;
}

static void clamp_quality_for_mf(rp::Quality& q, bool has_nvenc){
  const char* pref=std::getenv("RDPPLUS_RDPT_ENCODER");
  const bool force_mf=pref&&(std::string(pref)=="mf"||std::string(pref)=="software");
  const bool force_sw=pref&&std::string(pref)=="software";
  if(!force_mf&&has_nvenc)return;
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
  std::cerr<<"VeloDesk host "<<kHostVersion<<" input-relative=1\n";
  if(argc==2&&(std::string(argv[1])=="--version"||std::string(argv[1])=="-v")){std::cout<<kHostVersion<<'\n';return 0;}
  bool relayTest=argc==3&&std::string(argv[1])=="--relay-self-test";
  bool managed=argc==4&&std::string(argv[2])=="--managed-parent";
  if(argc!=2&&!relayTest&&!managed){std::cerr<<"Usage: rdpplus-host.exe <session/host.conf> [--managed-parent PID] | --version | --self-test | --desktop-self-test | --gpu-capture-check | --cursor-check | --relay-self-test <ice.conf>\n";return 2;}
  std::filesystem::path display_restore_file;
  if(managed) {
    auto launch=managed_launch(std::filesystem::path(argv[1]),argv[3]);if(!launch)return 2;
    const auto& dir=launch->directory;
    display_restore_file=launch->directory.parent_path()/L"display-restore.txt";
    if(!SetEnvironmentVariableW(L"RDPPLUS_PARENT_PID",std::to_wstring(launch->parent).c_str()) ||
       !SetEnvironmentVariableW(L"RDPPLUS_STOP_FILE",(dir/L"stop").c_str()) ||
       !SetEnvironmentVariableW(L"RDPPLUS_STATUS_FILE",(dir/L"host-status.txt").c_str()))return 2;
    // Open once with sharing so both streams and live diagnostics can use it.
    // freopen_s exclusively locks the file and a second open aborts startup.
    FILE* log=managed_io::open_log(dir);
    if(!log)return 2;
    const int log_fd=_fileno(log);
    bool redirected=false;
    if(log_fd>=0){
      const int stdout_fd=_fileno(stdout),stderr_fd=_fileno(stderr);
      // CREATE_NO_WINDOW can leave a CRT stream without a descriptor. Never
      // pass that sentinel to _dup2. The validated log handle is still used
      // directly for the startup marker in that case.
      const int out_target=stdout_fd>=0?stdout_fd:1;
      const int err_target=stderr_fd>=0?stderr_fd:2;
      redirected=out_target>=0&&err_target>=0&&_dup2(log_fd,out_target)==0&&_dup2(log_fd,err_target)==0;
    }
    const char* marker="VeloDesk managed host log ready\n";
    if(std::fwrite(marker,1,std::strlen(marker),log)!=std::strlen(marker)||std::fflush(log)!=0)redirected=false;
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
  if(argc==2&&std::string(argv[1])=="--cursor-check")return run_cursor_check() && run_custom_cursor_check()?0:1;
  webrtc::InitializeSSL();
  try{
    LauncherController controller;
    auto network=webrtc::Thread::CreateWithSocketServer();auto worker=webrtc::Thread::Create();auto signal=webrtc::Thread::Create();
    network->Start();worker->Start();signal->Start();
    auto audio=webrtc::make_ref_counted<LoopbackAudio>(media_test_host||std::string(argv[1]).find("self-test")!=std::string::npos);
    // FlexFEC repairs scattered loss without waiting a round trip for retransmission.
    // LossBasedBweV2 and recovery probes operate on the configured TURN relay.
    // Ordinary NACK/FEC remain enabled; encoder protection overhead is capped at 25%.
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
    auto video_factory=std::make_unique<HostEncoderFactory>();
    const bool has_nvenc=video_factory->has_nvenc();
    dependencies.video_encoder_factory=std::move(video_factory);
    dependencies.video_decoder_factory=std::string(argv[1]).find("self-test")!=std::string::npos&&std::getenv("RDPPLUS_SELFTEST_H264")?std::unique_ptr<webrtc::VideoDecoderFactory>(std::make_unique<SelfTestDecoderFactory>()):webrtc::CreateBuiltinVideoDecoderFactory();
    // RDPPLUS_FEC=webrtc keeps the stock controller for comparison runs.
    if(const char* fec_mode=std::getenv("RDPPLUS_FEC");!fec_mode||std::string(fec_mode)!="webrtc")dependencies.fec_controller_factory=std::make_unique<HostFecControllerFactory>();
    webrtc::EnableMedia(dependencies);
    auto factory=webrtc::CreateModularPeerConnectionFactory(std::move(dependencies));
    if(!factory)throw std::runtime_error("WebRTC factory failed");
    if(relayTest||std::string(argv[1])=="--self-test"||std::string(argv[1])=="--desktop-self-test"){
      IceConfig ice;
      if(relayTest){std::ifstream in(argv[2]);std::string contents((std::istreambuf_iterator<char>(in)),{});ice=IceConfig::parse(contents);}
      bool ok=run_self_test(factory,signal.get(),!media_test_host&&std::string(argv[1])=="--desktop-self-test",ice);factory=nullptr;
      signal->Stop();worker->Stop();network->Stop();webrtc::CleanupSSL();return ok?0:1;
    }
    Http http(argv[1]);
    if(!media_test_host){
      if(display_restore_file.empty())display_restore_file=std::filesystem::temp_directory_path()/L"rdpplus-display-restore.txt";
      rp::SessionDisplay::recover_previous(display_restore_file,system_host);
    }
    controller.status("waiting");
    std::cout<<"VeloDesk relay host: waiting for a paired client. Ctrl+C stops control.\n";
    std::cout<<"Media path: DesktopCapturer + I420 conversion; NVENC H264 when available, software codec fallback.\n";
    if(media_test_host)std::cout<<"TEST FIXTURE: synthetic 640x360 video, keyboard/mouse injection disabled.\n";
    int poll_error_code=0;int64_t poll_error_logged=0;
    // One outstanding long poll survives session teardown. A replacement
    // already authenticated by the agent is handed directly to the next loop.
    using PollResult = std::pair<int,std::string>;
    std::future<PollResult> next_offer;
    std::optional<PollResult> replacement;
    std::optional<rp::SessionDisplay> display;
    std::optional<rp::DisplayRequest> display_request;
    int64_t restore_at=0;
    auto poll=[conf=std::string(argv[1])](std::shared_ptr<SessionEvents> events={},std::string exclude={}){
      return std::async(std::launch::async,[conf,events,exclude=std::move(exclude)]{
        std::string path="/v1/pending";
        if(!exclude.empty())path+="?exclude="+exclude;
        auto result=Http(conf).request(L"GET",path);
        if(events)events->notify();
        return result;
      });
    };
    while(controller.active()){
      if(!replacement){
        if(!next_offer.valid())next_offer=poll();
        if(next_offer.wait_for(50ms)!=std::future_status::ready){
          if(display&&now_ms()>=restore_at)display.reset();
          continue;
        }
      }
      auto [code,pending]=replacement?std::move(*replacement):next_offer.get();
      replacement.reset();
      if(display && (code!=200 || now_ms()>=restore_at))display.reset();
      if(code==200){
        controller.status("connecting");
        auto split=pending.find('\n');if(split==std::string::npos){controller.status("waiting");continue;}
        std::string id=pending.substr(0,split);
        webrtc::scoped_refptr<DesktopSource> desktop;
        std::unique_ptr<HostSession> session;
        rp::Quality quality{};
        const char* phase = "prepare";
        auto reject = [&](const char* error) {
          std::cerr << "SESSION_SKIPPED reason=" << phase << " error=" << error << '\n';
          if (desktop) desktop->stop();
          desktop = nullptr;
          display.reset();
          display_request.reset();
          restore_at = 0;
          const auto status = http.request(L"DELETE", "/v1/session?id=" + id).first;
          if (status != 204 && status != 404)
            std::cerr << "SESSION_REJECT failed status=" << status << '\n';
          controller.status("waiting");
        };
        try {
          // The local public agent has already authenticated this offer.
          // Start credentials and the D3D/NVENC session before display matching.
          auto credentials=std::async(std::launch::async,[&http]{return http.ice();});
          auto warming=std::async(std::launch::async,[has_nvenc]{
            const auto* pref=std::getenv("RDPPLUS_RDPT_ENCODER");
            if(has_nvenc && (!pref || (std::string_view(pref)!="mf" && std::string_view(pref)!="software")))
              return NvEncoder::prewarm();
            return std::unique_ptr<NvEncoder>{};
          });
          quality=rp::quality_from_offer(pending.substr(split+1));
          clamp_quality_for_mf(quality,has_nvenc);
          quality.bitrate=std::min(quality.bitrate,12000000);
          if(!media_test_host&&is_session_disconnected()){
            reattach_disconnected_session_to_console(system_host);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
          }
          if(!media_test_host){
            auto requested=rp::requested_display(std::string_view(pending).substr(split+1),quality.width,quality.height);
            if(!display || requested!=display_request || !display->can_reuse()){
              display.reset();
              display.emplace(requested,display_restore_file,system_host);
              display_request=requested;
            }
          }
          desktop=webrtc::make_ref_counted<DesktopSource>(media_test_host,quality,has_nvenc);
          desktop->start();
          phase = "ice";
          auto ice = credentials.get();
          phase = "prewarm";
          auto warm_nvenc=warming.get();
          std::cout<<"CLIENT kind="<<quality.client<<'\n';
          std::cout<<"Video target "<<quality.width<<"x"<<quality.height<<" "<<quality.fps<<" fps, "<<quality.bitrate<<" bps"<<(quality.cellular?", cellular client":"")<<"\n";
          phase = "construct";
          std::exception_ptr failure;
          const bool strict_host = !media_test_host && (warm_nvenc || rdpt_supported());
          signal->BlockingCall([&] {
            try {
              session = std::make_unique<HostSession>(factory, desktop, pending.substr(split+1),
                                                      ice, strict_host, std::move(warm_nvenc));
            } catch (...) {
              failure = std::current_exception();
            }
          });
          if (failure) std::rethrow_exception(failure);
        } catch (const std::exception& e) {
          reject(e.what());
          continue;
        } catch (...) {
          reject("unknown session construction exception");
          continue;
        }
        {
          int64_t start=now_ms(),ice_at=start;bool answered=false;
          std::future<IceConfig> fresh;
          // Keep a replacement poll outstanding while ICE is gathering. The
          // signal service excludes this exchange and wakes as soon as a new
          // offer arrives, allowing the current preparation to be abandoned
          // before a late answer is published.
          if(!next_offer.valid())next_offer=poll(desktop->events,id);
          while(controller.active()&&!session->failed&&!desktop->failed){
            if(next_offer.valid()&&next_offer.wait_for(0s)==std::future_status::ready){
              auto [next_code,next]=next_offer.get();
              if(next_code==200){
                auto split=next.find('\n');
                if(split!=std::string::npos&&next.substr(0,split)!=id){
                  auto next_quality=rp::quality_from_offer(next.substr(split+1));
                  std::cout<<"SESSION_TAKEOVER old_client="<<quality.client<<" new_client="<<next_quality.client<<" old_elapsed_ms="<<now_ms()-start<<'\n';
                  replacement.emplace(next_code,std::move(next));
                  signal->BlockingCall([&]{session->takeover();});
                  const auto deadline=now_ms()+HostSession::takeover_ack_ms;
                  while(!session->takeover_ack&&now_ms()<deadline)desktop->events->wait(10ms);
                  std::cout<<"TAKEOVER_NOTICE ack="<<session->takeover_ack<<'\n';
                  break;
                }
                // A compliant signal service honors exclude=. Treat a same-ID
                // response as stale and immediately reissue the excluded poll.
                if(!next_offer.valid())next_offer=poll(desktop->events,id);
              }else if(next_code!=204){std::cerr<<"TAKEOVER_POLL status="<<next_code<<'\n';}
              if(!next_offer.valid())next_offer=poll(desktop->events,id);
            }
            // Renew relay credentials for authenticated allocations in later sessions.
            if(!fresh.valid()&&now_ms()-ice_at>20*60*1000){ice_at=now_ms();fresh=std::async(std::launch::async,[conf=std::string(argv[1])]{return Http(conf).ice();});}
            if(fresh.valid()&&fresh.wait_for(0s)==std::future_status::ready){
              try{auto ice=fresh.get();signal->BlockingCall([&]{session->update_ice(ice);});}catch(const std::exception&){std::cout<<"ICE_REFRESH failed\n";}
            }
            if(!answered){auto answer=session->answer();if(!answer.empty()){answered=http.request(L"PUT","/v1/answer?id="+id,answer).first==204;if(!answered)break;}else if(now_ms()-start>30000)break;}
            if(!session->ready&&now_ms()-start>45000)break;
            signal->BlockingCall([&]{session->tick();});
            desktop->events->wait(10ms);
            if(session->ready)controller.status("connected");
          }
          if(fresh.valid())fresh.wait();
          if(desktop->failed){
            const auto reason=desktop->failure_reason();
            signal->BlockingCall([&]{session->close_with_reason(reason,true);});
          }else if(!controller.active()){
            signal->BlockingCall([&]{session->close_with_reason("host_stopped",true);});
          }
          const auto close_deadline=now_ms()+900;
          while(session&&!session->failed&&now_ms()<close_deadline){
            signal->BlockingCall([&]{session->tick();});
            desktop->events->wait(10ms);
          }
          signal->BlockingCall([&]{session.reset();});
        }
        desktop->stop();desktop=nullptr;
        // Preserve the original restore point through a brief reconnect.
        // A different request always restores before applying the new mode.
        restore_at=now_ms()+750;
        if(!controller.active())display.reset();
        http.request(L"DELETE","/v1/session?id="+id);
        std::cout<<"Session ended; held input released.\n";
        controller.status("waiting");
      }else if(code==401){std::cerr<<"Signal rejected host: "<<code<<'\n';break;}
      else if(code!=204){
        // 502 (server unreachable), 404 (room being renewed), 403 (one bad offer) and
        // timeouts are transient: keep waiting so a network blip never ends sharing.
        if(code!=poll_error_code||now_ms()-poll_error_logged>60000){std::cerr<<"PENDING_POLL status="<<code<<'\n';poll_error_code=code;poll_error_logged=now_ms();}
      }
    }
    display.reset();
    factory=nullptr;
    signal->Stop();worker->Stop();network->Stop();
    controller.status("stopped");
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';webrtc::CleanupSSL();return 1;}
  webrtc::CleanupSSL();return 0;
}
