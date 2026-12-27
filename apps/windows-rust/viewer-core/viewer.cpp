#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <mmdeviceapi.h>
#include <atomic>
#include <chrono>
#include <deque>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>
#include <sstream>
#include <iomanip>
#include "include/rdpplus_viewer.h"
#include "json.hpp"
#include "mf_decoder.hpp"
#include "rdpt_viewer.hpp"
#include "rdpt_fallback_policy.hpp"
#include "rdpplus/protocol.hpp"
#include "rdpplus/clipboard.hpp"
#include "api/create_peerconnection_factory.h"
#include "api/audio/create_audio_device_module.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/environment/environment_factory.h"
#include "api/environment/deprecated_global_field_trials.h"
#include "api/stats/rtcstats_objects.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/make_ref_counted.h"
#include "rtc_base/thread.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/win32_socket_init.h"
#include "rtc_base/time_utils.h"
using namespace std::chrono_literals;
namespace rp=rdpplus;
namespace j=rpv_json;
static int64_t now(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
static std::string copy(rpv_bytes b){if(b.size&&(!b.data||b.size>4*1024*1024))throw std::runtime_error("Invalid ABI byte span");return b.size?std::string(reinterpret_cast<const char*>(b.data),b.size):std::string();}
static rpv_bytes bytes(const std::string& s){return {reinterpret_cast<const uint8_t*>(s.data()),s.size()};}
static std::vector<uint8_t> utf16(const std::string& s){if(s.empty())return {};int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),nullptr,0);if(n==0)throw std::runtime_error("Invalid UTF-8 text");std::vector<uint8_t> v(size_t(n)*2);if(MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),reinterpret_cast<wchar_t*>(v.data()),n)!=n)throw std::runtime_error("UTF-8 conversion failed");return v;}
static std::string utf8(const uint8_t* p,size_t size){if(!size)return {};if(size%2)throw std::runtime_error("Odd UTF-16 payload");int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,reinterpret_cast<const wchar_t*>(p),int(size/2),nullptr,0,nullptr,nullptr);if(n==0)throw std::runtime_error("Invalid UTF-16 payload");std::string s(n,'\0');if(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,reinterpret_cast<const wchar_t*>(p),int(size/2),s.data(),n,nullptr,nullptr)!=n)throw std::runtime_error("UTF-16 conversion failed");return s;}
struct rpv_frame {std::atomic<unsigned> references{1};uint32_t width,height,peer;uint64_t generation,sequence;int64_t timestamp;viewer_mf::Pixels rgba;};
struct RpvSetDescription:webrtc::SetSessionDescriptionObserver {
 std::function<void(bool)> done;explicit RpvSetDescription(std::function<void(bool)> f):done(std::move(f)){}
 void OnSuccess()override{done(true);}void OnFailure(webrtc::RTCError error)override{std::cerr<<"VIEWER_SDP_FAILED "<<error.message()<<'\n';done(false);}
};
struct RpvCreateDescription:webrtc::CreateSessionDescriptionObserver {
 std::function<void(webrtc::SessionDescriptionInterface*)> done;explicit RpvCreateDescription(std::function<void(webrtc::SessionDescriptionInterface*)> f):done(std::move(f)){}
 void OnSuccess(webrtc::SessionDescriptionInterface* s)override{done(s);}void OnFailure(webrtc::RTCError)override{done(nullptr);}
};
struct Channel:webrtc::DataChannelObserver {
 std::function<void(const webrtc::DataBuffer&)> message;std::function<void()> state;
 void OnMessage(const webrtc::DataBuffer& b)override{message(b);}void OnStateChange()override{state();}void OnBufferedAmountChange(uint64_t)override{}
};
struct Peer:webrtc::PeerConnectionObserver {
 int id=0;webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
 webrtc::scoped_refptr<webrtc::AudioTrackInterface> audio;bool audio_allowed=false;
 std::function<void(int)> gathered;std::function<void(int,webrtc::PeerConnectionInterface::PeerConnectionState)> connection;
 std::function<void(int,webrtc::scoped_refptr<webrtc::DataChannelInterface>)> channel;
 void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState)override{}
 void OnIceCandidate(const webrtc::IceCandidateInterface*)override{if(gathered)gathered(id);}
 void OnIceCandidateError(const std::string&,int,const std::string&,int code,const std::string&)override{std::cerr<<"VIEWER_ICE_ERROR "<<code<<"\n";}
 void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState s)override{if(s==webrtc::PeerConnectionInterface::kIceGatheringComplete)gathered(id);}
 void trace(const char* stage,uint32_t rtp=0){std::cerr<<"VIDEO_RECOVERY peer="<<id<<" stage="<<stage<<" steady_ms="<<now()<<" rtp="<<rtp<<'\n';}
 void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState s)override{if(s==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected)trace("connected");connection(id,s);}
 void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> d)override{channel(id,d);}
 void OnTrack(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> t)override{auto track=t->receiver()->track();if(!track)return;if(track->kind()==webrtc::MediaStreamTrackInterface::kAudioKind){
 audio=static_cast<webrtc::AudioTrackInterface*>(track.get());audio->set_enabled(audio_allowed);}}
 void close(){if(audio){audio->set_enabled(false);audio=nullptr;}if(pc){pc->Close();pc=nullptr;}}
};
struct Stats:webrtc::RTCStatsCollectorCallback {
 std::function<void(const webrtc::RTCStatsReport&)> done;explicit Stats(std::function<void(const webrtc::RTCStatsReport&)> f):done(std::move(f)){}
 void OnStatsDelivered(const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& r)override{done(*r);}
};
struct RenderStatus {
 bool ready=false,playing=false;
 std::string error;
};
// Used only on the WebRTC worker. Endpoint IDs stay local to the worker.
struct RenderDevice {
 std::wstring endpoint;
 RenderStatus poll(webrtc::AudioDeviceModule& audio,bool want_playout){
   auto failed=[&](const char* operation,long result){
     endpoint.clear(); // retry even when the same device returns
     return RenderStatus{false,audio.Playing(),std::string(operation)+"("+std::to_string(result)+")"};
   };
   const HRESULT init=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
   if(FAILED(init)&&init!=RPC_E_CHANGED_MODE)return failed("CoInitializeEx",init);
   struct Apartment { bool owned;~Apartment(){if(owned)CoUninitialize();} } apartment{SUCCEEDED(init)};
   Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
   HRESULT hr=CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&enumerator));
   if(FAILED(hr))return failed("MMDeviceEnumerator",hr);
   Microsoft::WRL::ComPtr<IMMDevice> device;
   hr=enumerator->GetDefaultAudioEndpoint(eRender,eConsole,&device);
   if(FAILED(hr))return failed("GetDefaultAudioEndpoint",hr);
   LPWSTR id=nullptr;
   hr=device->GetId(&id);
   std::unique_ptr<WCHAR,decltype(&CoTaskMemFree)> storage(id,CoTaskMemFree);
   if(FAILED(hr))return failed("GetId",hr);
   if(endpoint!=id){
     if(audio.Playing()||audio.PlayoutIsInitialized()){
       if(auto rc=audio.StopPlayout())return failed("StopPlayout",rc);
     }
     if(auto rc=audio.SetPlayoutDevice(webrtc::AudioDeviceModule::kDefaultDevice))
       return failed("SetPlayoutDevice",rc);
     if(auto rc=audio.InitSpeaker())return failed("InitSpeaker",rc);
     // Unplugging a device can clear both ADM flags before the next poll.
     // Restore playout from the enabled remote track, even in that case.
     if(want_playout){
       if(auto rc=audio.InitPlayout())return failed("InitPlayout",rc);
       if(auto rc=audio.StartPlayout())return failed("StartPlayout",rc);
     }
     endpoint=id;
   }
   return {true,audio.Playing(),{}};
 }
};
struct rpv_session {
 std::shared_ptr<viewer_mf::MetricsWindow> metrics=std::make_shared<viewer_mf::MetricsWindow>();rpv_callbacks cb{};std::string handle,quality,network_mode="auto",access_ticket,owner_device,grant,exchange_id;
 std::string pending_quality;
 bool mf_started=false,signal_started=false;bool relay=false,clipboard=false,clipboard_opened=false,has_pending_clipboard=false,audio_enabled=false,view_only=false,started=false,closed=false,welcomed=false,pending_release_all=false;
 std::vector<uint8_t> pending_clipboard;
 rpv_state state=RPV_CONNECTING;uint64_t epoch=0,sequence=0,request_sequence=0,last_delivered=0,last_applied=0;int peer_sequence=0,primary=0;
 double previous_jitter_delay=0,previous_target_delay=0,previous_min_delay=0,previous_decode_time=0;uint64_t previous_jitter_count=0,previous_decode_count=0;bool have_video_stage_sample=false;
 std::string media_mode="rdpt";uint64_t previous_lost=0,previous_packets=0;bool have_packet_sample=false,primary_sent=false,active_media_connected=false;double loss_percent=-1;
 static constexpr int64_t kRelayGatherSettleMs=350;
 int64_t lost_at=0,connect_at=0,first_relay_at=0,next_ping=0,next_stats=0;
 std::map<uint64_t,std::string> requests;std::map<int,std::unique_ptr<Peer>> peers;
 struct Watched{webrtc::scoped_refptr<webrtc::DataChannelInterface> dc;std::unique_ptr<Channel> observer;int peer;};std::vector<Watched> channels;
 webrtc::scoped_refptr<webrtc::DataChannelInterface> input,pointer,clip;
 webrtc::scoped_refptr<webrtc::DataChannelInterface> ack_channel;
 int64_t ack_deadline=0;
 enum class AfterAck { retire, reconnect, close } after_ack=AfterAck::retire;
 std::unique_ptr<webrtc::Thread> net,worker,signaling;webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;webrtc::scoped_refptr<webrtc::AudioDeviceModule> adm;
 webrtc::WinsockInitializer sockets;std::atomic<bool> clock_stop{false};std::mutex clock_mutex;std::condition_variable clock_cv;std::thread clock;std::shared_ptr<std::atomic<bool>> lifetime=std::make_shared<std::atomic<bool>>(true);
 std::mutex frame_mutex;rpv_frame* latest=nullptr;std::optional<uint64_t> frame_pending;
 std::atomic<int> active_video{0};std::atomic<uint64_t> video_generation{0},received{0},dropped{0};uint64_t presented=0,last_frames=0,last_bytes=0,frames_at_start=0;int64_t last_stats_at=0;
 viewer_rdpt::FrameWatermark frame_watermark;
 int displayed_peer=0;
 // Commit desktop transport before the first renderer submission and keep it for the session.
 static constexpr int rdpt_peer=0x7FFF0001;
 bool rdpt_channel_retry=false, poll_answer=false;
 bool rdpt_attempted=false,rdpt_committed=false,rdpt_recovering=false;
 static constexpr int64_t rdpt_start_timeout_ms=10000;
 int64_t rdpt_start_deadline=0;uint64_t rdpt_last_bytes=0;
 uint64_t prior_session_bytes=0,accounted_transport_bytes=0,rdpt_prev_packets=0,rdpt_prev_lost=0;
 bool have_rdpt_loss_sample=false;
 std::atomic<bool> rdpt_direct_delivery{false};
 uint64_t idle_revision_seen=0;
 uint32_t idle_epoch_seen=0;
 struct Relays {
   std::vector<webrtc::PeerConnectionInterface::IceServer> ice;
   RdptViewer::Relay rdpt;
 } relays;
 std::unique_ptr<RdptViewer> rdpt;webrtc::scoped_refptr<webrtc::DataChannelInterface> rdpt_channel;
 static void configure_rdpt(const j::Value& info,RdptViewer::Relay& rdpt_relay){
   if (!info.has("rdptRelay") || info.at("rdptRelay").kind != j::Value::array ||
       info.at("rdptRelay").items.empty()) return;
   // The first endpoint is authoritative, including when it is invalid.
   const auto text = info.at("rdptRelay").items.front().str();
   const auto colon = text.rfind(':');
   if (colon == std::string::npos || !colon) return;
   auto host = text.substr(0, colon);
   if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1,host.size()-2);
   else if (host.find(':') != std::string::npos) return;
   if(auto c=rp::rdpt::parse_candidate(host+" "+text.substr(colon+1))) rdpt_relay.entries.push_back(*c);
 }
 // The one place that turns a stop reason into the sentence the user reads.
 static std::string rdpt_message(const std::string& r){
   if(r=="startup_timeout")return "已收到主机欢迎消息，但 RDPT 控制通道在 10 秒内未能启动，请检查主机版本和网络。";
   if(r=="no_candidates"||r=="socket")return "本机网络无法创建 UDP 通道，无法使用抗丢包线路。";
   if(r=="no_path"||r=="host_no_path")return "无法建立 UDP 通道：服务器中转不通，当前网络可能屏蔽了 UDP。";
   if(r=="no_answer"||r=="channel")return "主机端没有响应抗丢包线路请求，主机端可能版本过旧。";
   if(r=="host_relay_required")return "主机要求经服务器中转，但中转不可用。";
   if(r=="host_encoder")return "主机端视频编码器启动失败。";
   if(r=="no_relay")return "服务器中转通道不可用。";
   if(r=="no_video")return "抗丢包线路已建立，但画面未能显示，请检查网络后重试。";
   if(r=="decoder")return "抗丢包线路已连通，但画面解码失败。";
   if(r=="silent"||r=="host_silent"||r=="client_stall")return "抗丢包线路持续中断，请检查网络后重新连接。";
   if(r=="channel_closed")return "抗丢包线路的控制通道已关闭，请重新连接。";
   if(r.rfind("host_",0)==0)return "主机端拒绝了抗丢包线路（原因："+r.substr(5)+"）。";
   return "抗丢包线路建立失败（"+r+"）。";
 }
 void start_rdpt(){
   if(!welcomed||rdpt||rdpt_committed||closed||state==RPV_FAILED)return;
   if(now()>=rdpt_start_deadline){give_up_rdpt("startup_timeout");return;}
   if(rdpt_attempted||!open(rdpt_channel))return;
   rdpt_attempted=true;event("RDPT_BEGIN");rdpt_last_bytes=0;
   accounted_transport_bytes=0;rdpt_prev_packets=0;rdpt_prev_lost=0;have_rdpt_loss_sample=false;
   rdpt_direct_delivery.store(false,std::memory_order_release);
   if (!rdpt_channel->Send(webrtc::DataBuffer("rdpt-strict"))) { give_up_rdpt("channel"); return; }
   event("RDPT_STRICT sent");
   RdptViewer::Hooks hooks;
   hooks.send=[this](const std::string& t){return open(rdpt_channel)&&rdpt_channel->Send(webrtc::DataBuffer(t));};
   const auto generation = video_generation.load();
   hooks.wake = [this,generation] {
     post([this,generation] { if (generation == video_generation.load()) tick(); });
   };
   if (cb.acquire_pixels) hooks.allocate = [this](uint32_t w, uint32_t h) {
     uint8_t* data = nullptr;
     auto lease = cb.acquire_pixels(cb.user, w, h, &data);
     if (!lease) throw std::runtime_error("Slint pixel allocation failed");
     return viewer_mf::Pixels{std::shared_ptr<void>(lease, cb.release_pixels), data};
   };
   hooks.rgba_frame=[this,generation](uint32_t w,uint32_t h,int64_t ts,viewer_mf::Pixels rgba){
     on_rgba_frame(rdpt_peer,generation,w,h,ts,std::move(rgba));
   };
   hooks.event=[this](const std::string& e){event(e);std::cerr<<e<<'\n';};
   rdpt=std::make_unique<RdptViewer>(relays.rdpt,std::move(hooks),metrics);rdpt->begin();
 }
 void fold_transport_bytes(){
   const uint64_t cur=rdpt?rdpt->bytes():last_bytes;
   if(cur>accounted_transport_bytes){prior_session_bytes+=(cur-accounted_transport_bytes);accounted_transport_bytes=cur;}
 }
 void stop_rdpt(const std::string& reason,bool tell){rdpt_direct_delivery.store(false,std::memory_order_release);if(rdpt){fold_transport_bytes();rdpt->stop(reason,tell);finish_rdpt();}}
 void give_up_rdpt(const std::string& reason){rdpt_direct_delivery.store(false,std::memory_order_release);event("RDPT_GIVE_UP reason="+reason);std::cerr<<"RDPT_GIVE_UP reason="<<reason<<'\n';fail(rdpt_message(reason));}
 void finish_rdpt(){
   rdpt_direct_delivery.store(false,std::memory_order_release);
   if(!rdpt)return;
   fold_transport_bytes();
   auto reason=rdpt->reason();rdpt_committed=rdpt_committed||rdpt->committed();
   // Keep the stopped transport available to the terminal diagnostics callback.
   if(closed||reason=="close"||reason=="reconnect"){rdpt.reset();return;}
   give_up_rdpt(reason);
 }
 void stop_publication(){
   std::lock_guard lock(frame_mutex);
   rdpt_direct_delivery=false;
   frame_watermark.stop();
   if(latest){rpv_frame_release(latest);latest=nullptr;}
   frame_pending.reset();
 }
 void publish_frame(rpv_frame* frame){
   std::lock_guard lock(frame_mutex);
   if(!frame_watermark.accept(frame->generation,frame->sequence)){++dropped;return;}
   width.store(frame->width,std::memory_order_relaxed);
   height.store(frame->height,std::memory_order_relaxed);
   if(cb.on_frame)cb.on_frame(cb.user,frame);
 }
 void deliver_video_frame(rpv_frame* frame){
   if (state == RPV_FAILED || frame->generation != video_generation.load() ||
       !viewer_rdpt::accepts_video_frame(frame->peer, rdpt_peer)) return;
   if(frame->peer==rdpt_peer&&!rdpt_committed){
     rdpt_committed=true;
     if(rdpt){rdpt->submitted();if(rdpt->stopped()){finish_rdpt();return;}}
     rdpt_direct_delivery.store(true,std::memory_order_release);
   }
   publish_frame(frame);
 }
 void handle_rdpt_message(const std::string& text){
   if(rdpt)rdpt->control(text);
 }
 std::atomic<uint32_t> width{0},height{0};std::deque<double> input_samples;std::map<uint64_t,int64_t> input_times,pings;std::vector<std::string> events;double latest_input=-1,latest_rtt=-1;std::string path="未取得",diagnostics;
 ~rpv_session(){shutdown();}
 static bool open(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& c){return c&&c->state()==webrtc::DataChannelInterface::kOpen;}
 void event(const std::string& e){if(events.size()==48)events.erase(events.begin());const int64_t elapsed=connect_at>0?(now()-connect_at):0;events.push_back(std::to_string(elapsed)+"ms "+e);}
 void notify(rpv_state s,const std::string& e=""){
   state=s;
   const int64_t elapsed=connect_at>0?(now()-connect_at):0;
   if(s==RPV_FAILED)std::cerr<<"VIEWER_FAILED elapsed_ms="<<elapsed<<" reason="<<e<<'\n';
   else event(e.empty()?"STATE "+std::to_string(s):e);
   if(cb.on_state)cb.on_state(cb.user,s,bytes(e));
 }
 void stream_status(const std::string& error={}){
   if(cb.on_stream)cb.on_stream(cb.user,video_generation.load(),bytes(quality),bytes(error));
 }
 void clear_clipboard(){
   has_pending_clipboard=false;
   pending_clipboard.clear();
 }
 void acknowledge(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& channel,const char* ack){
   if(!open(channel)||!channel->Send(webrtc::DataBuffer(ack))){
     event(std::string(ack)+" send_failed");
     return;
   }
   event(std::string(ack)+" sent");
   ack_channel=channel;
   ack_deadline=now()+200;
   after_ack=AfterAck::retire;
 }
 bool draining_ack(){
   if(!open(ack_channel)||!ack_channel->buffered_amount())return false;
   if(now()<ack_deadline)return true;
   event("SESSION_ACK drain_timeout");
   return false;
 }
 void finish_failure(){
   if(draining_ack())return; // The signaling clock retries without blocking SCTP callbacks.
   ack_channel=nullptr;
   if(after_ack==AfterAck::close)close();
   else if(after_ack==AfterAck::reconnect)reconnect();
   else retire_transport("failed");
 }
 void fail(const std::string& e){
   if(closed||state==RPV_FAILED)return;
   // Release held keys once before closing the send gate. Never retry against
   // a failed peer or carry clipboard contents into a later session.
   release();
   epoch=0;welcomed=false;pending_release_all=false;
   poll_answer=false;requests.clear();pending_quality.clear();
   clear_clipboard();clipboard_opened=false;
   stop_publication();
   event("SESSION_FAILED reason="+e);
   emit_stats(nullptr);
   active_video=0;
   notify(RPV_FAILED,e);
   // A data-channel or SDP observer may be on the stack. Defer destruction
   // until it has returned, and never tear down a subsequent peer.
   post([this,generation=video_generation.load()]{
     if(state==RPV_FAILED && generation==video_generation.load())finish_failure();
   });
 }
  void post(std::function<void()> f){auto live=lifetime;signaling->PostTask([this,live,f=std::move(f)]{if(!live->load()||closed)return;try{f();}catch(const std::exception& e){fail(e.what());}});}
 int viewer_width=0,viewer_height=0,viewer_dpi=0;
 bool match_display=false;
 static Relays read_relays(const j::Value& info) {
   const auto& servers=info.at("iceServers");
   if(servers.kind!=j::Value::array) throw std::runtime_error("iceServers must be array");
   Relays result;
   auto& ice=result.ice;
   for (const auto& server : servers.items) {
     const auto& urls = server.at("urls");
     const auto select = [&](const std::string& url) {
       if (!ice.empty() || (!url.starts_with("turn:") && !url.starts_with("turns:"))) return;
       webrtc::PeerConnectionInterface::IceServer cfg;
       cfg.urls.push_back(url);
       cfg.username = server.at("username").str();
       cfg.password = server.at("credential").str();
       ice.push_back(std::move(cfg));
     };
     if (urls.kind == j::Value::string) select(urls.str());
     else if (urls.kind == j::Value::array) for (auto& url : urls.items) select(url.str());
     else throw std::runtime_error("Invalid ICE URLs");
     if (!ice.empty()) break;
   }
   configure_rdpt(info,result.rdpt);
   if(ice.empty() || ice.front().username.empty() || ice.front().password.empty() ||
      result.rdpt.entries.empty())throw std::runtime_error("服务器中转配置无效");
   result.rdpt.username=ice.front().username;
   result.rdpt.password=ice.front().password;
   return result;
 }
 RenderDevice render_device;
 RenderStatus render;
 int64_t next_render_poll=0;
 bool render_poll_pending=false;
 void update_render(RenderStatus status){
   if(!status.error.empty()&&status.error!=render.error){
     event("AUDIO_RENDER_ERROR "+status.error);
     std::cerr<<"VIEWER_AUDIO error="<<status.error<<'\n';
   }else if(status.ready&&!render.ready&&started)event("AUDIO_RENDER default");
   render=std::move(status);
 }
 void poll_render(int64_t t){
   if(!worker||!adm||render_poll_pending||t<next_render_poll)return;
   next_render_poll=t+1000;
   render_poll_pending=true;
   const auto peer=peers.find(active_video.load());
   const bool enabled=audio_enabled&&peer!=peers.end()&&peer->second->audio;
   worker->PostTask([this,enabled]{
     auto status=render_device.poll(*adm,enabled);
     post([this,status=std::move(status)]{
       render_poll_pending=false;
       update_render(status);
     });
   });
 }
 void init(const rpv_config& c){
 cb=c.callbacks;quality=copy(c.quality);if(quality.empty())quality="smooth";if(c.quality.size>32)throw std::runtime_error("Invalid quality");clipboard=c.clipboard_enabled;audio_enabled=c.audio_enabled;view_only=c.view_only;
   auto info=j::parse(copy(c.viewer_info_json));handle=info.at("handle").str();relay=true;if(info.has("ownerDevice"))owner_device=info.at("ownerDevice").str();if(info.has("grant"))grant=info.at("grant").str();if(info.has("network"))network_mode=info.at("network").str();if(info.has("accessTicket"))access_ticket=info.at("accessTicket").str();else if(info.has("access"))access_ticket=info.at("access").str();
 if(info.has("viewerWidth")&&info.has("viewerHeight")){
   viewer_width=info.at("viewerWidth").integer();
   viewer_height=info.at("viewerHeight").integer();
   if(info.has("viewerDpi"))viewer_dpi=std::clamp(int(info.at("viewerDpi").integer()),0,500);
   match_display=!view_only&&info.has("matchDisplay")&&info.at("matchDisplay").flag;
 }
 relays=read_relays(info);
 if(sockets.error())throw std::runtime_error("Winsock unavailable");viewer_mf::check(MFStartup(MF_VERSION),"MFStartup");mf_started=true;
 static std::once_flag ssl;std::call_once(ssl,[]{if(!webrtc::InitializeSSL())throw std::runtime_error("SSL initialization failed");});
 static std::once_flag trials;std::call_once(trials,[]{webrtc::DeprecatedGlobalFieldTrials::Set("WebRTC-FlexFEC-03/Enabled/WebRTC-FlexFEC-03-Advertised/Enabled/WebRTC-ForcePlayoutDelay/min_ms:0,max_ms:20/WebRTC-ZeroPlayoutDelay/min_pacing:1ms/");});
 net=webrtc::Thread::CreateWithSocketServer();worker=webrtc::Thread::Create();signaling=webrtc::Thread::Create();net->SetName("rpv-network",nullptr);worker->SetName("rpv-worker",nullptr);signaling->SetName("rpv-signaling",nullptr);
 if(!net->Start()||!worker->Start()||!signaling->Start())throw std::runtime_error("WebRTC thread start failed");signal_started=true;
 adm=webrtc::CreateAudioDeviceModule(webrtc::CreateEnvironment(),webrtc::AudioDeviceModule::kWindowsCoreAudio);if(!adm)throw std::runtime_error("Windows audio device unavailable");
 factory=webrtc::CreatePeerConnectionFactory(net.get(),worker.get(),signaling.get(),adm,webrtc::CreateBuiltinAudioEncoderFactory(),webrtc::CreateBuiltinAudioDecoderFactory(),webrtc::CreateBuiltinVideoEncoderFactory(),std::make_unique<viewer_mf::Factory>(metrics),nullptr,nullptr);
 if(!factory)throw std::runtime_error("PeerConnectionFactory unavailable");
 // M144 Windows Core Audio defaults to kDefaultCommunicationDevice, which can
 // route silently to a headset/Bluetooth profile on Surface ARM64. Explicitly
 // select the system default render device on the worker thread.
 update_render(worker->BlockingCall([this]{return render_device.poll(*adm,false);}));
  clock=std::thread([this]{std::unique_lock lock(clock_mutex);while(!clock_stop.load()){clock_cv.wait_for(lock,20ms,[this]{return clock_stop.load();});if(!clock_stop.load())post([this]{tick();});}});
 }
 std::string sdp_attributes(std::string s){
auto at=s.find("\r\nm=");if(at==std::string::npos)throw std::runtime_error("SDP has no media section");std::string display;
if(viewer_width>0&&viewer_height>0){
  display="a=x-rdpplus-display:"+std::to_string(viewer_width)+"x"+std::to_string(viewer_height)+"\r\n";
  if(viewer_dpi>=100&&viewer_dpi<=500)display+="a=x-rdpplus-dpi:"+std::to_string(viewer_dpi)+"\r\n";
  if(match_display)display+="a=x-rdpplus-match-display:1\r\n";
}
s.insert(at+2,"a=x-rdpplus-quality:"+quality+"\r\na=x-rdpplus-client:windows\r\n"+display+(network_mode=="cellular"?std::string("a=x-rdpplus-network:cellular\r\n"):std::string()));return s;}
 uint64_t request(const std::string& action,const std::string& sdp=""){
   if(requests.size()>=8)throw std::runtime_error("Too many signaling requests");
   uint64_t id=++request_sequence;
   requests[id]=action;
   std::string body="{\"action\":"+j::quote(action)+",\"handle\":"+j::quote(handle);
   if(action=="resume-connect"){
     if(!pending_quality.empty())body+=",\"qualityChange\":true";
     if(!owner_device.empty())body+=",\"device\":"+j::quote(owner_device);
      if(!grant.empty())body+=",\"grant\":"+j::quote(grant);
     if(!exchange_id.empty())body+=",\"sessionId\":"+j::quote(exchange_id);
   }
   if(!sdp.empty())body+=",\"sdp\":"+j::quote(sdp);
   if(!access_ticket.empty() && (action=="offer" || action=="answer"))
     body+=",\"accessTicket\":"+j::quote(access_ticket);
   if(action=="answer")body+=",\"prefer\":\"wait=5\"";
   body+='}';
   rpv_signal_request req{sizeof(req),id,bytes(body)};
   if(!cb.on_signal_request)throw std::runtime_error("Signaling callback missing");
   cb.on_signal_request(cb.user,&req);
   event("HTTP "+action);
   return id;
 }
 bool has_request(const std::string& action){for(auto& [id,a]:requests)if(a==action)return true;return false;}
 void sync_audio(){const int active=active_video.load();for(auto& [id,p]:peers){p->audio_allowed=audio_enabled&&id==active;if(p->audio)p->audio->set_enabled(p->audio_allowed);}if(peers.contains(active)&&peers[active]->pc)peers[active]->pc->SetAudioPlayout(audio_enabled);}
 int make_peer(){
 auto p=std::make_unique<Peer>();int id=p->id=++peer_sequence;p->gathered=[this](int n){post([this,n]{gathered(n);});};p->connection=[this](int n,auto s){post([this,n,s]{connection(n,s);});};p->channel=[this](int n,auto d){watch(n,d);};
 webrtc::PeerConnectionInterface::RTCConfiguration cfg;cfg.sdp_semantics=webrtc::SdpSemantics::kUnifiedPlan;cfg.type=webrtc::PeerConnectionInterface::kRelay;
 cfg.servers=relays.ice;
 auto result=factory->CreatePeerConnectionOrError(cfg,webrtc::PeerConnectionDependencies(p.get()));if(!result.ok())throw std::runtime_error("Peer connection creation failed");p->pc=result.MoveValue();peers[id]=std::move(p);
 {webrtc::RtpTransceiverInit init;init.direction=webrtc::RtpTransceiverDirection::kRecvOnly;auto t=peers[id]->pc->AddTransceiver(webrtc::MediaType::VIDEO,init);if(!t.ok())throw std::runtime_error("Video transceiver failed");auto codecs=factory->GetRtpReceiverCapabilities(webrtc::MediaType::VIDEO).codecs;std::stable_partition(codecs.begin(),codecs.end(),[](auto& c){return c.name=="H264";});if(!t.value()->SetCodecPreferences(codecs).ok())throw std::runtime_error("H264 codec preference failed");auto headers=t.value()->GetHeaderExtensionsToNegotiate();bool capture_header=false;for(auto& h:headers)if(h.uri==webrtc::RtpExtension::kAbsoluteCaptureTimeUri){h.direction=webrtc::RtpTransceiverDirection::kRecvOnly;capture_header=true;}if(!capture_header)throw std::runtime_error("Absolute capture time capability missing");if(!t.value()->SetHeaderExtensionsToNegotiate(headers).ok())throw std::runtime_error("Absolute capture time negotiation failed");auto a=peers[id]->pc->AddTransceiver(webrtc::MediaType::AUDIO,init);if(!a.ok())throw std::runtime_error("Audio transceiver failed");}
 return id;
 }
 void offer(int id){auto pc=peers.at(id)->pc;auto live=lifetime;auto observer=webrtc::make_ref_counted<RpvCreateDescription>([this,pc,live,id](auto* sdp){if(!live->load()||closed||id!=primary||state==RPV_FAILED){delete sdp;return;}if(!sdp){fail("创建会话描述失败");return;}auto set=webrtc::make_ref_counted<RpvSetDescription>([this,live,id](bool ok){if(live->load()&&!closed&&id==primary&&!ok)fail("设置本机会话描述失败");});pc->SetLocalDescription(set.get(),sdp);});pc->CreateOffer(observer.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());}
 void answer(int id,const std::string& text){if(!peers.contains(id))return;webrtc::SdpParseError error;auto sdp=webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer,text,&error);if(!sdp)throw std::runtime_error("远端会话描述无效");auto live=lifetime;auto observer=webrtc::make_ref_counted<RpvSetDescription>([this,live,id](bool ok){if(live->load()&&!closed&&id==primary&&!ok)fail("设置远端会话描述失败");});peers[id]->pc->SetRemoteDescription(observer.get(),sdp.release());}
 void begin_peer(bool resume) {
   {std::lock_guard lock(frame_mutex);frame_watermark.begin(++video_generation);}
   stream_status();
   frames_at_start=received.load();
   connect_at=now(); first_relay_at=0; next_ping=next_stats=connect_at+1000;
   epoch=sequence=0; welcomed=false; cursor_subscribed=pointer_created=false; pointer_sequence=0;
   active_media_connected=false; idle_epoch_seen=0; idle_revision_seen=0;
   notify(RPV_CONNECTING,resume ? "正在重新连接" : "正在建立加密连接");
   primary=make_peer(); active_video=primary; sync_audio();
   create_channel(primary,"rdpplus-input-v1");
   rdpt_channel_retry=false; rdpt_start_deadline=0;
   offer(primary);
 }
 void start(){if(started)throw std::runtime_error("Session already started");started=true;begin_peer(false);}
 void create_channel(int id,const char* label){webrtc::DataChannelInit cfg;if(std::string(label)=="rdpplus-pointer-v1"){cfg.ordered=false;cfg.maxRetransmits=0;}auto d=peers.at(id)->pc->CreateDataChannelOrError(label,&cfg);if(!d.ok())throw std::runtime_error("Data channel creation failed");watch(id,d.MoveValue());}
 void watch(int id,webrtc::scoped_refptr<webrtc::DataChannelInterface> d){
 if(closed||state==RPV_FAILED||id!=primary){d->Close();return;}
 auto observer=std::make_unique<Channel>();const std::string label=d->label();auto live=lifetime;
 observer->message=[this,live,d,label,id](const webrtc::DataBuffer& b){if(!live->load()||closed||id!=primary||state==RPV_FAILED)return;try{if(label=="rdpplus-rdpt-v1"){if(d==rdpt_channel&&!b.binary&&b.size()<=4096)handle_rdpt_message(std::string(b.data.cdata<char>(),b.size()));}else if(label=="rdpplus-clipboard-v1"){if(b.binary&&clipboard&&rp::valid_clipboard({b.data.data(),b.size()})){auto s=utf8(b.data.data(),b.size());if(cb.on_clipboard)cb.on_clipboard(cb.user,bytes(s));}}else if(label=="rdpplus-pointer-v1"){
      auto ack=rp::decode({b.data.data(),b.size()});if(b.binary&&ack&&ack->type==rp::Type::pong&&ack->epoch==epoch){auto at=now();auto stamp=rp::get(ack->payload,0,8);if(stamp<=uint64_t(at))pointer_pongs.push_back({at,double(at-int64_t(stamp))});while(!pointer_pongs.empty()&&pointer_pongs.front().received<=at-5000)pointer_pongs.pop_front();}
    }else deliver(d,b);}catch(const std::exception& e){fail(e.what());}};
 observer->state=[this,live,d,label,id]{if(!live->load()||closed||id!=primary||state==RPV_FAILED)return;event("CHANNEL "+label+" "+std::to_string(d->state()));if(label=="rdpplus-rdpt-v1"){
     if(d!=rdpt_channel)return;
     if(open(d))start_rdpt();
     else if(d->state()==webrtc::DataChannelInterface::kClosed) {
        // Re-open the same control channel once if DCEP closes before it opens.
        // The replacement shares the original welcome deadline.
       post([this,id,d]{
         if(id!=primary || d!=rdpt_channel || state==RPV_FAILED)return;
         if(!rdpt_channel_retry && !rdpt_committed &&
             (!rdpt || rdpt->state()==RdptViewer::State::offered)) {
           if(rdpt) { rdpt->stop("early_channel_close", false); rdpt.reset(); }
           rdpt_channel=nullptr; rdpt_attempted=false; rdpt_channel_retry=true;
           event("RDPT_CHANNEL_RETRY");
           if(welcomed)create_channel(primary,"rdpplus-rdpt-v1");
         } else if(rdpt)stop_rdpt("channel_closed",false);
         else give_up_rdpt("channel_closed");
       });
     }
     return;
   }
   if(label=="rdpplus-clipboard-v1"&&open(d))flush_clipboard_channel();if(epoch&&d->state()==webrtc::DataChannelInterface::kClosed&&label=="rdpplus-input-v1"&&!open(input))fail("输入通道已关闭");};
 if(label=="rdpplus-pointer-v1")pointer=d;else if(label=="rdpplus-input-v1")input=d;else if(label=="rdpplus-clipboard-v1")clip=d;else if(label=="rdpplus-rdpt-v1")rdpt_channel=d;else{d->Close();return;}
 d->RegisterObserver(observer.get());channels.push_back({d,std::move(observer),id});
 // The observer only hears later changes: a channel that is already open would never start RDPT or clipboard sync.
 if(label=="rdpplus-rdpt-v1"){event("RDPT_CHANNEL_CREATED "+std::to_string(d->state()));if(open(d))start_rdpt();}
 if(label=="rdpplus-clipboard-v1"){clipboard_opened=false;if(open(d))flush_clipboard_channel();}
 }
 void gathered(int id){
   if(id!=primary||primary_sent||state==RPV_FAILED||!peers.contains(id)||!peers[id]->pc)return;
   const auto& pc=peers[id]->pc;
   auto description=pc->local_description();
   if(!description)return;
   std::string s;description->ToString(&s);
   const bool complete=pc->ice_gathering_state()==webrtc::PeerConnectionInterface::kIceGatheringComplete;
   if(s.find(" typ relay")==std::string::npos){
     if(complete)fail("无法获取中继配置");
     return;
   }
   if(!complete){
     if(!first_relay_at)first_relay_at=now();
     if(now()-first_relay_at<kRelayGatherSettleMs)return;
   }
   first_relay_at=0;
   primary_sent=true; request("offer",sdp_attributes(s));
 }
 void connection(int id,webrtc::PeerConnectionInterface::PeerConnectionState s){event("ICE peer="+std::to_string(id)+" state="+std::to_string(int(s)));if(id!=primary||state==RPV_FAILED)return;if(s==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected){active_media_connected=true;lost_at=0;if(welcomed&&!rdpt_recovering)notify(RPV_CONNECTED);}else if(s==webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected||s==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed){active_media_connected=false;if(!lost_at)lost_at=now();notify(RPV_RECOVERING,"网络中断，正在恢复");}}
 void retire(int id){if(!id||!peers.contains(id))return;for(auto it=channels.begin();it!=channels.end();){if(it->peer==id){it->dc->UnregisterObserver();it->dc->Close();it=channels.erase(it);}else ++it;}peers[id]->close();peers.erase(id);}
 static bool is_input_send(rp::Type type){return type==rp::Type::button||type==rp::Type::key||type==rp::Type::touch||type==rp::Type::move||type==rp::Type::text;}
 static bool is_critical_input(rp::Type type){return type==rp::Type::release_all||type==rp::Type::touch||type==rp::Type::button||type==rp::Type::key;}
 bool send_input_channel(rp::Type type,const std::vector<uint8_t>& payload){
 auto b=rp::encode(type,epoch,++sequence,payload);if(b.empty())throw std::runtime_error("Invalid input payload");
 const size_t limit=type==rp::Type::release_all?262144:(is_critical_input(type)?131072:65536);
 bool sent=open(input)&&input->buffered_amount()<limit&&input->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(b.data(),b.size()),true));
 if(sent&&type!=rp::Type::ping&&type!=rp::Type::cursor_subscribe){input_times[sequence]=now();while(input_times.size()>1024)input_times.erase(input_times.begin());}
 return sent;}
 bool send(rp::Type type,const std::vector<uint8_t>& payload){
 if(!epoch||closed||state==RPV_FAILED||(view_only&&type!=rp::Type::ping&&type!=rp::Type::cursor_subscribe&&type!=rp::Type::release_all))return false;
 if(pending_release_all&&!view_only){
   if(send_input_channel(rp::Type::release_all,{})){
     pending_release_all=false;
     event("RELEASE_ALL recovered");
     if(type==rp::Type::release_all)return true;
   }else if(type==rp::Type::release_all||is_input_send(type)){
     return false;
   }
 }
 auto movement=pointer;
 if(type==rp::Type::move&&open(movement)&&!view_only){if(movement->buffered_amount()>8192)return false;auto p=payload;rp::put(p,now(),8);auto b=rp::encode(rp::Type::pointer,epoch,++pointer_sequence,p);return movement->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(b.data(),b.size()),true));}
 bool sent=send_input_channel(type,payload);
 if(!sent&&is_critical_input(type)&&epoch&&!view_only&&!closed){
   pending_release_all=true;
   event("RELEASE_ALL deferred");
 }
 return sent;}
 void release(){if(epoch&&(!view_only)){if(!send(rp::Type::release_all,{}))event("RELEASE_ALL delivery unavailable");}}
 static std::string session_closed_reason(std::string reason){
  std::string safe;
  safe.reserve(std::min<size_t>(reason.size(),128));
  for(unsigned char c:reason){if(safe.size()>=128)break;safe.push_back(c>=33&&c<=126?char(c):'_');}
  if(safe.empty())safe="unknown";
  if(safe=="capture_failed:rdp_disconnected")return "被控端远程桌面已断开，无法继续采集画面 (session-closed:capture_failed:rdp_disconnected)";
  if(safe=="capture_failed:desktop_unavailable")return "被控端当前桌面不可访问，无法继续采集画面 (session-closed:capture_failed:desktop_unavailable)";
  if(safe=="capture_failed:backend_unavailable")return "被控端抓屏失败，无法继续采集画面 (session-closed:capture_failed:backend_unavailable)";
  if(safe=="host_stopped")return "被控端已停止共享 (session-closed:host_stopped)";
  return "远端会话已关闭 (session-closed:"+safe+")";
 }
 void deliver(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& d,const webrtc::DataBuffer& b){
 if(!b.binary){
   const std::string text(b.data.cdata<char>(),b.size());
   if(text=="session-takeover"){
     acknowledge(d,"session-takeover-ack");
     fail("会话已被另一台设备接管");
   }else if(text.starts_with("session-closed:")){
     acknowledge(d,"session-closed-ack");
     fail(session_closed_reason(text.substr(std::string("session-closed:").size())));
   }
   return;
 }
 auto msg=rp::decode({b.data.data(),b.size()});if(!msg)return;
 if(msg->type==rp::Type::welcome){if(epoch&&epoch!=msg->epoch)throw std::runtime_error("Session epoch changed");epoch=msg->epoch;width.store(uint32_t(rp::get(msg->payload,0,4)),std::memory_order_relaxed);height.store(uint32_t(rp::get(msg->payload,4,4)),std::memory_order_relaxed);if(!welcomed){welcomed=true;
     if(state==RPV_FAILED)return;
     rdpt_start_deadline=now()+rdpt_start_timeout_ms;
     event("RDPT_WELCOME");
     if(!rdpt_channel)create_channel(primary,"rdpplus-rdpt-v1");
     else start_rdpt(); // An incoming channel may already be open.
     if(state==RPV_FAILED)return;
     if(!clip)create_channel(primary,"rdpplus-clipboard-v1");
   }
   if(!rdpt_recovering && state!=RPV_FAILED)notify(RPV_CONNECTED);}
 if(msg->epoch!=epoch)return;
 // Android InputLatency measures every PONG copy before wire deduplication.
 if(msg->type==rp::Type::pong){auto arrived=now();auto stamp=rp::get(msg->payload,0,8);if(stamp<=uint64_t(arrived)){auto rtt=double(arrived-int64_t(stamp));input_pongs.push_back({arrived,rtt});latest_input=rtt;}while(!input_pongs.empty()&&input_pongs.front().received<=arrived-5000)input_pongs.pop_front();}
 if(msg->type!=rp::Type::welcome&&msg->sequence<=last_delivered)return;last_delivered=msg->sequence;
 if(msg->type==rp::Type::cursor){uint64_t applied=rp::get(msg->payload,0,8);last_applied=applied;auto it=input_times.find(applied);if(it!=input_times.end()){input_samples.push_back(double(now()-it->second));if(input_samples.size()>1024)input_samples.pop_front();input_times.erase(input_times.begin(),std::next(it));}auto capabilities=rp::get(msg->payload,18,2);if((capabilities&16)&&!view_only&&!pointer_created){pointer_created=true;create_channel(primary,"rdpplus-pointer-v1");}if((capabilities&4)&&(view_only||cursor_images_requested)&&!cursor_subscribed){
     cursor_subscribed=send(rp::Type::cursor_subscribe,{});
   }
 }
 if(msg->type==rp::Type::pong){auto stamp=rp::get(msg->payload,0,8);auto it=pings.find(stamp);if(it!=pings.end()){latest_rtt=double(now()-it->second);pings.erase(it);}}
 if(cb.on_wire_message){std::string raw(reinterpret_cast<const char*>(b.data.data()),b.size());cb.on_wire_message(cb.user,bytes(raw));}
 }
 struct InputPong {int64_t received;double rtt;};
 std::deque<InputPong> input_pongs;
 bool cursor_images_requested=false,cursor_subscribed=false,pointer_created=false;uint64_t pointer_sequence=0;
 std::deque<InputPong> pointer_pongs;
 void enqueue_frame(uint64_t generation,rpv_frame* out){
   std::lock_guard lock(frame_mutex);
   if(!frame_watermark.active(generation)){rpv_frame_release(out);return;}
   if(latest){rpv_frame_release(latest);++dropped;}
   latest=out;
   if(frame_pending==generation)return;
   frame_pending=generation;
   post([this,generation]{
     rpv_frame* frame;
     {
       std::lock_guard lock(frame_mutex);
       // Only the task that owns this slot may consume or clear it.
       if(frame_pending!=generation)return;
       frame_pending.reset();
       frame=latest;latest=nullptr;
     }
     if(frame){deliver_video_frame(frame);rpv_frame_release(frame);}
   });
 }
 void on_rgba_frame(int id, uint64_t generation, uint32_t w, uint32_t h,
                    int64_t timestamp_us, viewer_mf::Pixels rgba) {
   if(!lifetime->load() || generation!=video_generation.load() ||
      !viewer_rdpt::accepts_video_frame(id,rdpt_peer))return;
   auto out=new rpv_frame;
   out->peer=id;out->generation=generation;out->width=w;out->height=h;
   out->timestamp=timestamp_us;out->rgba=std::move(rgba);out->sequence=++received;
   if(rdpt_direct_delivery.load(std::memory_order_acquire)){
     publish_frame(out);
     rpv_frame_release(out);
   }else enqueue_frame(generation,out);
 }
 // A protected bridge keeps the ticket private and returns the same handle
 // with fresh relay credentials. Older bridges can expose a replacement ticket.
 // Only an unprotected link can acknowledge a simple session deletion.
 void accept_resume(const j::Value& v){
   if(v.has("error"))throw std::runtime_error(v.at("error").str());
   const int code=v.has("status")?v.at("status").integer():0;
   if(v.has("status") && (code<200||code>=300))
     throw std::runtime_error("恢复会话失败 ("+std::to_string(code)+")");
   if(v.has("handle") && v.at("handle").str()!=handle)
     throw std::runtime_error("恢复会话句柄不匹配");
   std::string ticket;
   if(v.has("accessTicket")){
     ticket=v.at("accessTicket").str();
     if(ticket.empty()||ticket==access_ticket||ticket.size()>4096||
        !std::all_of(ticket.begin(),ticket.end(),[](unsigned char c){return c>=33&&c<=126;}))
       throw std::runtime_error("恢复会话授权无效");
   }
   const bool private_ticket=v.has("handle")&&v.has("iceServers");
   const bool unprotected=owner_device.empty()&&access_ticket.empty()&&(code==200||code==204);
   if(ticket.empty()&&!private_ticket&&!unprotected)throw std::runtime_error("缺少恢复会话授权");
   // Validate the entire replacement before changing any working configuration.
   if(v.has("iceServers")||v.has("rdptRelay"))relays=read_relays(v);
   if(!ticket.empty())access_ticket=std::move(ticket);
   if(v.has("freshAdmission")&&v.at("freshAdmission").is_bool()&&v.at("freshAdmission").boolean_value())exchange_id.clear();
 }
 void reject_quality(const std::string& reason){
   pending_quality.clear();
   event("QUALITY_REJECTED");
   stream_status("画质切换失败，已保留原画质。"+reason);
 }
 void reply(uint64_t id,uint32_t status,const std::string& body){
   auto it=requests.find(id);
   if(it==requests.end())return;
   auto action=it->second; requests.erase(it);
   j::Value v;
   try{
     v=j::parse(body);
     if(status!=200){
       // Preserve upstream rejection/revocation through the local HTTP wrapper.
       throw std::runtime_error(v.has("error") ? v.at("error").str() : "信令请求失败 ("+std::to_string(status)+")");
     }
     if(action=="resume-connect")accept_resume(v);
   }catch(const std::exception& e){
     // This refusal applies to a new tier only. Active-peer failures and
     // ordinary resume/offer/answer errors still take the terminal fail path.
     if(action=="resume-connect"&&!pending_quality.empty()){reject_quality(e.what());return;}
     throw;
   }
   if(action=="offer"||action=="answer"){
     const int code=v.at("status").integer();
     if(action=="offer" && code==201) {
       if(v.has("body")) exchange_id=v.at("body").str();
       request("answer");
     }
     else if(action=="answer" && code==200) answer(primary,v.at("body").str());
     else if(action=="answer" && (code==204||code==202)) {
       // A legacy bridge can return immediately even with Prefer: wait=5.
       // Coalesce empty replies onto one tick without delaying the first GET.
       poll_answer=true;
     }
     else fail("信令请求失败 ("+std::to_string(code)+")");
   }else if(action=="resume-connect"){
     if(!pending_quality.empty()){
       quality=std::move(pending_quality);
       pending_quality.clear();
       event("QUALITY "+quality);
       retire_transport("reconnect");
     }
     begin_peer(true);
   }
 }
 void flush_clipboard_channel(){
   if(closed||state==RPV_FAILED||view_only||!open(clip))return;
   if(!clipboard_opened){
     if(clip->Send(webrtc::DataBuffer(clipboard?"on":"off"))){clipboard_opened=true;event("CLIPBOARD_OPEN");}
     else return;
   }
   if(clipboard&&has_pending_clipboard&&clip->buffered_amount()<=65536){
     if(clip->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(pending_clipboard.data(),pending_clipboard.size()),true))){
       clear_clipboard();
     }
   }
 }
 // Signaling thread only. Unregister observers before closing their channels.
 void retire_transport(const std::string& reason){
   ack_channel=nullptr;
   after_ack=AfterAck::retire;
   stop_publication();
   release();
   epoch=0;welcomed=false;pending_release_all=false;
   poll_answer=false;requests.clear();pending_quality.clear();
   active_video=0;primary=0;
   if(rdpt){
     fold_transport_bytes();
     rdpt->stop(reason,reason=="close");
     rdpt.reset();
   }
   rdpt_channel=nullptr;rdpt_start_deadline=0;
   rdpt_attempted=rdpt_committed=rdpt_recovering=false;
   while(!peers.empty())retire(peers.begin()->first);
   input=pointer=clip=nullptr;clipboard_opened=false;
   input_times.clear();pings.clear();input_pongs.clear();pointer_pongs.clear();
   last_bytes=rdpt_last_bytes=accounted_transport_bytes=rdpt_prev_packets=rdpt_prev_lost=0;
   have_rdpt_loss_sample=have_packet_sample=have_video_stage_sample=false;
   audio_packets=audio_samples=0;audio_energy=-1;
   latest_input=latest_rtt=-1;lost_at=0;last_delivered=last_applied=0;
   primary_sent=active_media_connected=false;first_relay_at=0;
 }
 void reconnect(){
   if(draining_ack()){if(after_ack!=AfterAck::close)after_ack=AfterAck::reconnect;return;}
   retire_transport("reconnect");
   // A failed state must be left before a failed resume can be reported.
   state=RPV_CONNECTING;connect_at=now();frames_at_start=received.load();
   request("resume-connect");
 }
 void set_quality(const std::string& value){
   if(value.empty()||value.size()>32||value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789")!=std::string::npos){
     stream_status("画质档位无效");return;
   }
   if(state!=RPV_CONNECTED||!welcomed||has_request("resume-connect")){
     stream_status("当前连接暂时无法切换画质");return;
   }
   if(value==quality){stream_status();return;}
   // Keep rendering and accepting input until this handle has fresh admission.
   pending_quality=value;
   request("resume-connect");
 }
 static double percentile(std::vector<double> values,double p){if(values.empty())return -1;std::sort(values.begin(),values.end());return values[size_t(std::ceil(p*values.size()))-1];}
 uint64_t audio_packets=0,audio_samples=0;
 double audio_energy=-1;
 void stats(const webrtc::RTCStatsReport& report,int id){
   if(closed||state==RPV_FAILED||!id||id!=active_video.load())return;
   emit_stats(&report);
 }
 // A terminal snapshot is synchronous. The peer may already be gone and an
 // asynchronous GetStats callback could arrive after the next generation.
 void emit_stats(const webrtc::RTCStatsReport* report){
   rpv_stats s{};
   s.struct_size=sizeof(s);
   s.frames_received=received.load();s.frames_decoded=s.frames_received;
   s.frames_presented=presented;s.frames_dropped=dropped.load();
   s.rtt_ms=latest_rtt;s.input_rtt_ms=latest_input;s.decode_ms=-1;s.jitter_buffer_ms=-1;
   s.width=width.load(std::memory_order_relaxed);s.height=height.load(std::memory_order_relaxed);
   s.view_only=view_only;s.input_applied_sequence=last_applied;s.loss_percent=-1;
   const int64_t t=now();
   const auto interval_ms=last_stats_at?std::max<int64_t>(1,t-last_stats_at):1000;
   s.fps=last_stats_at?double(s.frames_received-last_frames)*1000/interval_ms:0;
   last_frames=s.frames_received;last_stats_at=t;
   double buffer_target_ms=-1,buffer_minimum_ms=-1;
   uint64_t nack_count=0,pli_count=0,fir_count=0;
   if(report){
     const auto& r=*report;
     audio_packets=audio_samples=0;audio_energy=-1;
     for(auto* in:r.GetStatsOfType<webrtc::RTCInboundRtpStreamStats>())if(in->kind=="audio"){
       if(in->packets_received)audio_packets=*in->packets_received;
       if(in->total_samples_received)audio_samples=*in->total_samples_received;
       if(in->total_audio_energy)audio_energy=*in->total_audio_energy;
     }
     std::map<std::string,const webrtc::RTCStats*> byid;for(auto& stat:r)byid[stat.id()]=&stat;
 for(auto* pair:r.GetStatsOfType<webrtc::RTCIceCandidatePairStats>())if(pair->nominated==true&&pair->state=="succeeded"){if(pair->current_round_trip_time)s.rtt_ms=*pair->current_round_trip_time*1000;bool relayed=false;for(auto& cid:{pair->local_candidate_id,pair->remote_candidate_id})if(cid&&byid.contains(*cid)){auto* candidate=byid[*cid];if(candidate->type()==webrtc::RTCLocalIceCandidateStats::kType){auto* c=static_cast<const webrtc::RTCLocalIceCandidateStats*>(candidate);if(c->candidate_type=="relay")relayed=true;}else if(candidate->type()==webrtc::RTCRemoteIceCandidateStats::kType){auto* c=static_cast<const webrtc::RTCRemoteIceCandidateStats*>(candidate);if(c->candidate_type=="relay")relayed=true;}}s.relayed=relayed;path="服务器中转";}
 for(auto* in:r.GetStatsOfType<webrtc::RTCInboundRtpStreamStats>())if(in->kind=="video"){if(in->nack_count)nack_count=*in->nack_count;if(in->pli_count)pli_count=*in->pli_count;if(in->fir_count)fir_count=*in->fir_count;if(in->packets_received)s.packets_received=*in->packets_received;if(in->packets_lost)s.packets_lost=*in->packets_lost;if(in->jitter_buffer_delay&&in->jitter_buffer_emitted_count){auto delay=*in->jitter_buffer_delay;auto count=*in->jitter_buffer_emitted_count;if(have_video_stage_sample&&count>previous_jitter_count){if(in->jitter_buffer_target_delay)buffer_target_ms=(*in->jitter_buffer_target_delay-previous_target_delay)*1000/(count-previous_jitter_count);if(in->jitter_buffer_minimum_delay)buffer_minimum_ms=(*in->jitter_buffer_minimum_delay-previous_min_delay)*1000/(count-previous_jitter_count);}if(in->jitter_buffer_target_delay)previous_target_delay=*in->jitter_buffer_target_delay;if(in->jitter_buffer_minimum_delay)previous_min_delay=*in->jitter_buffer_minimum_delay;if(have_video_stage_sample&&count>previous_jitter_count&&delay>=previous_jitter_delay)s.jitter_buffer_ms=(delay-previous_jitter_delay)*1000/(count-previous_jitter_count);previous_jitter_delay=delay;previous_jitter_count=count;}
 if(in->total_decode_time&&in->frames_decoded){auto time=*in->total_decode_time;auto count=*in->frames_decoded;if(have_video_stage_sample&&count>previous_decode_count&&time>=previous_decode_time)s.decode_ms=(time-previous_decode_time)*1000/(count-previous_decode_count);previous_decode_time=time;previous_decode_count=count;}have_video_stage_sample=true;if(in->bytes_received){s.mbps=double(*in->bytes_received-last_bytes)*8/1000/interval_ms;last_bytes=*in->bytes_received;}}
 loss_percent=-1;
 if(have_packet_sample&&s.packets_received>=previous_packets&&s.packets_lost>=previous_lost){auto good=s.packets_received-previous_packets,bad=s.packets_lost-previous_lost;if(good+bad)loss_percent=double(bad)*100/(good+bad);}
 previous_packets=s.packets_received;previous_lost=s.packets_lost;have_packet_sample=true;
   }
 // Only RDPT contributes desktop traffic.
 uint64_t rdpt_transport_dropped=0;
 const bool with_transport=rdpt&&(rdpt->active()||!report);
 if(with_transport){
   s.rtt_ms=rdpt->rtt_ms();s.relayed=rdpt->relayed();path="抗丢包线路·服务器中转";
   auto b=rdpt->bytes();
   if(b>accounted_transport_bytes){prior_session_bytes+=(b-accounted_transport_bytes);accounted_transport_bytes=b;}
   s.mbps=rdpt_last_bytes&&b>=rdpt_last_bytes?double(b-rdpt_last_bytes)*8/1000/interval_ms:0;rdpt_last_bytes=b;
   const uint64_t rp=rdpt->packets_received(),rl=rdpt->packets_lost();
   if(have_rdpt_loss_sample&&rp>=rdpt_prev_packets&&rl>=rdpt_prev_lost){
     const uint64_t good=rp-rdpt_prev_packets,bad=rl-rdpt_prev_lost;
     loss_percent=(good+bad)>0?double(bad)*100.0/(good+bad):0.0;
   }
   rdpt_prev_packets=rp;rdpt_prev_lost=rl;have_rdpt_loss_sample=true;
   rdpt_transport_dropped=rdpt->dropped_frames();
   s.packets_received=rp;s.packets_lost=rl;
 }else{s.mbps=0;rdpt_last_bytes=0;}
 if(rdpt_recovering)path="抗丢包线路恢复中…";
 {s.decode_ms=-1;s.jitter_buffer_ms=-1;if(!with_transport){s.packets_received=s.packets_lost=0;loss_percent=-1;}}
 s.total_bytes=prior_session_bytes;
 s.loss_percent=loss_percent;
 s.transport_dropped=dropped.load()+rdpt_transport_dropped;s.generation=video_generation.load();
 if (rdpt) {
   auto idle=rdpt->idle_status();
   if(idle.epoch>=idle_epoch_seen && idle.revision>=idle_revision_seen) {
     s.idle=idle.active; s.idle_epoch=idle.epoch; s.idle_revision=idle.revision;
   }
 }
 bool video_processor=false;
 double decode50=-1,decode95=-1,read50=-1,read95=-1,convert50=-1,convert95=-1;{std::lock_guard lock(metrics->mutex);auto& m=metrics->samples;convert50=percentile(m.convert_ms,.5);convert95=percentile(m.convert_ms,.95);if(m.frames){decode50=percentile(m.decode_ms,.5);decode95=percentile(m.decode_ms,.95);read50=percentile(m.readback_ms,.5);read95=percentile(m.readback_ms,.95);s.hardware_decoder=m.d3d11;video_processor=m.video_processor;}}
 while(!input_pongs.empty()&&input_pongs.front().received<=t-5000)input_pongs.pop_front();
 std::vector<double> inputs;for(const auto& pong:input_pongs)inputs.push_back(pong.rtt);s.input_rtt_ms=inputs.empty()?-1:inputs.back();
 while(!pointer_pongs.empty()&&pointer_pongs.front().received<=t-5000)pointer_pongs.pop_front();std::vector<double> pointer_values;for(auto& pong:pointer_pongs)pointer_values.push_back(pong.rtt);
 std::vector<double> applied(input_samples.begin(),input_samples.end());std::ostringstream text;text<<std::fixed<<std::setprecision(3)<<"RTT "<<s.rtt_ms<<" ms · "<<s.fps<<" FPS · "<<s.mbps<<" Mbps · "<<width<<'x'<<height<<" · "<<path<<"\n"<<"input_rtt_p50_ms="<<percentile(inputs,.5)<<" input_rtt_p95_ms="<<percentile(inputs,.95)<<" decode_p50_ms="<<decode50<<" decode_p95_ms="<<decode95<<" readback_i420_p50_ms="<<read50<<" readback_i420_p95_ms="<<read95<<" i420_rgba_p50_ms="<<convert50<<" i420_rgba_p95_ms="<<convert95<<"\n"<<"input_rtt_samples="<<inputs.size()<<" input_applied_p50_ms="<<percentile(applied,.5)<<" input_applied_p95_ms="<<percentile(applied,.95)<<" input_applied_sequence="<<last_applied<<" loss_percent="<<loss_percent<<" video_processor="<<video_processor<<" media_mode="<<media_mode<<"\n"<<"audio_packets_received="<<audio_packets<<" audio_samples_received="<<audio_samples
     <<" audio_energy="<<std::setprecision(15)<<audio_energy<<std::setprecision(3)
     <<" audio_playout="<<render.playing<<" audio_render="<<(render.ready?"default":"unavailable")
     <<" audio_error="<<(render.error.empty()?"none":render.error)<<"\n"<<"frames_received="<<s.frames_received<<" frames_presented="<<presented<<" frames_dropped="<<dropped<<" jitter_buffer_ms="<<s.jitter_buffer_ms<<" packets_lost="<<s.packets_lost<<" packets_received="<<s.packets_received<<"\n";
 if(!report)text<<"terminal=1 zero_frames="<<(s.frames_received==frames_at_start)<<" generation="<<s.generation<<"\n";
 text<<"input_path=primary input_p50="<<percentile(inputs,.5)<<" input_p95="<<percentile(inputs,.95)<<" input_max="<<(inputs.empty()?-1:*std::max_element(inputs.begin(),inputs.end()))<<" input_n="<<inputs.size()<<" window_ms=5000\n";
 text<<"input_path=pointer input_p50="<<percentile(pointer_values,.5)<<" input_p95="<<percentile(pointer_values,.95)<<" input_max="<<(pointer_values.empty()?-1:*std::max_element(pointer_values.begin(),pointer_values.end()))<<" input_n="<<pointer_values.size()<<" window_ms=5000 pointer_transport="<<"relay"<<"\n";if(rdpt)text<<rdpt->sample()<<"\n";text<<"TREND fps="<<s.fps<<" buffer="<<s.jitter_buffer_ms<<"ms decode="<<s.decode_ms<<"ms input_p50="<<percentile(inputs,.5)<<" input_p95="<<percentile(inputs,.95)<<"\n";
 text<<"DROP core_latest_frame_replaced="<<dropped<<" source=explicit_counters renderer_drop=unknown\n";text<<"jitter_buffer_target_ms="<<buffer_target_ms<<" jitter_buffer_minimum_ms="<<buffer_minimum_ms<<" nack_count="<<nack_count<<" pli_count="<<pli_count<<" fir_count="<<fir_count<<" playout_min_ms=0 playout_max_ms=20\n";for(auto& e:events)text<<e<<'\n';diagnostics=text.str();s.path=bytes(path);s.diagnostics=bytes(diagnostics);if(cb.on_stats)cb.on_stats(cb.user,&s);
 }
 void tick(){
 if(state==RPV_FAILED){if(ack_channel)finish_failure();return;}
 if(!started)return;const auto t=now();
 poll_render(t);
 if(!primary_sent&&first_relay_at>0&&t-first_relay_at>=kRelayGatherSettleMs)gathered(primary);
 if(poll_answer){poll_answer=false;request("answer");}
 if(pending_release_all&&epoch&&!view_only&&!closed)send(rp::Type::release_all,{});
 if(clipboard&&has_pending_clipboard&&open(clip))flush_clipboard_channel();
 if(welcomed&&!rdpt&&!rdpt_committed)start_rdpt(); // Includes the channel startup deadline.
 if(rdpt){rdpt->tick();if(rdpt->stopped())finish_rdpt();}
 if(state==RPV_FAILED)return;
 if(rdpt) {
   const auto idle=rdpt->idle_status();
   if(idle.epoch>=idle_epoch_seen && idle.revision>idle_revision_seen) {
     idle_epoch_seen=idle.epoch; idle_revision_seen=idle.revision; next_stats=0;
   }
   const bool want=rdpt->suspect();
   if(want!=rdpt_recovering){
     rdpt_recovering=want;
     if(want)notify(RPV_RECOVERING,"抗丢包线路恢复中…");
     else if(welcomed&&!lost_at)notify(RPV_CONNECTED);
   }
 }
 if(state==RPV_CONNECTING&&t-connect_at>30000){fail("连接超时，请确认远端正在共享且没有其他连接");return;}
 if(t>=next_ping&&epoch){std::vector<uint8_t> p;rp::put(p,t,8);if(send(rp::Type::ping,p)){pings[t]=t;while(pings.size()>48)pings.erase(pings.begin());}next_ping=t+1000;}
 if(lost_at&&t-lost_at>(network_mode=="cellular"?15000:3000))fail("网络连接已断开");
 if(t>=next_stats&&peers.contains(active_video.load())){int id=active_video.load();auto live=lifetime;auto observer=webrtc::make_ref_counted<Stats>([this,live,id](const auto& r){if(live->load()&&!closed)stats(r,id);});peers[id]->pc->GetStats(observer.get());next_stats=t+1000;}
 }
 void close(){
   if(closed)return;
   if(draining_ack()){after_ack=AfterAck::close;return;}
   retire_transport("close");
   clear_clipboard();
   closed=true;
   notify(RPV_CLOSED,"会话已结束");
 }
 void shutdown(){
   clock_stop=true;clock_cv.notify_one();if(clock.joinable())clock.join();
   if(signaling&&signal_started){
     // Destruction can race the failed-state callback. Keep the signaling
     // thread pumping while the final ACK drains, even after the clock stops.
     while(!signaling->BlockingCall([this]{
       close();
       if(closed)lifetime->store(false);
       return closed;
     }))std::this_thread::sleep_for(10ms);
   }else lifetime->store(false);
   {std::lock_guard lock(frame_mutex);if(latest){rpv_frame_release(latest);latest=nullptr;}}
   // No more polls can be scheduled. Drain an in-flight poll before releasing the ADM.
   if(worker&&signal_started)worker->BlockingCall([]{});
   factory=nullptr;adm=nullptr;
   if(signaling)signaling->Stop();if(worker)worker->Stop();if(net)net->Stop();
   if(mf_started){MFShutdown();mf_started=false;}
 }
};
extern "C" {
uint32_t rpv_abi_version(){return 3;}
rpv_result rpv_create(const rpv_config* c,rpv_session** out){if(!c||!out||c->struct_size!=sizeof(*c)||c->abi_version!=rpv_abi_version()||bool(c->callbacks.acquire_pixels)!=bool(c->callbacks.release_pixels)||c->callbacks.struct_size!=sizeof(rpv_callbacks))return RPV_INVALID_ARGUMENT;*out=nullptr;try{auto s=std::make_unique<rpv_session>();s->init(*c);*out=s.release();return RPV_OK;}catch(const std::exception& e){if(c->callbacks.on_state){std::string error=e.what();c->callbacks.on_state(c->callbacks.user,RPV_FAILED,bytes(error));}return RPV_MEDIA_FAILED;}}
rpv_result rpv_start(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->start();});return RPV_OK;}
rpv_result rpv_signal_reply(rpv_session* s,uint64_t id,uint32_t status,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto v=copy(b);s->post([s,id,status,v=std::move(v)]{s->reply(id,status,v);});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_send_wire(rpv_session* s,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto raw=copy(b);auto m=rp::decode({reinterpret_cast<const uint8_t*>(raw.data()),raw.size()});if(!m)return RPV_INVALID_ARGUMENT;if(s->view_only)return RPV_INVALID_STATE;auto type=m->type;std::vector<uint8_t> payload(m->payload.begin(),m->payload.end());s->post([s,type,payload=std::move(payload)]{
    if(s->state==RPV_FAILED)return;
    // Subscription lasts for the peer lifetime. Retry on capability updates after reconnect.
    if(type==rp::Type::cursor_subscribe){
        s->cursor_images_requested=true;
        if(!s->cursor_subscribed)s->cursor_subscribed=s->send(type,payload);
        return;
    }
    if(!s->send(type,payload))s->event("INPUT_SEND unavailable");});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_send_text(rpv_session* s,rpv_bytes b){if(!s||s->view_only)return RPV_INVALID_STATE;try{auto text=utf16(copy(b));s->post([s,text=std::move(text)]{if(s->state==RPV_FAILED||!s->epoch)return;for(size_t at=0;at<text.size();){size_t end=std::min(at+4096,text.size());if(end<text.size()&&text[end-1]>=0xd8&&text[end-1]<=0xdb)end-=2;if(!s->send(rp::Type::text,{text.begin()+at,text.begin()+end}))throw std::runtime_error("文字发送失败");at=end;}});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_set_clipboard(rpv_session* s,uint8_t enabled,rpv_bytes b){
 if(!s||s->view_only)return RPV_INVALID_STATE;
 try{
   const bool toggle_only=(b.data==nullptr&&b.size==0);
   std::vector<uint8_t> value;
   if(!toggle_only){
     if(b.size>0){
       value=utf16(copy(b));
       if(!rp::valid_clipboard(value))return RPV_INVALID_ARGUMENT;
     }
   }
   s->post([s,enabled,toggle_only,value=std::move(value)]{
     const bool want=enabled!=0;
     if(s->clipboard!=want){s->clipboard=want;s->clipboard_opened=false;}
     if(s->state==RPV_FAILED||(s->started&&!s->primary))return;
     if(!want){
       s->clear_clipboard();
       s->flush_clipboard_channel();
       return;
     }
     if(!toggle_only){
       s->pending_clipboard=value;
       s->has_pending_clipboard=true;
     }
     s->flush_clipboard_channel();
   });
   return RPV_OK;
 }catch(const std::exception&){return RPV_INVALID_ARGUMENT;}
}
rpv_result rpv_set_audio(rpv_session* s,uint8_t enabled){if(!s)return RPV_INVALID_ARGUMENT;s->post([s,enabled]{s->audio_enabled=enabled;s->sync_audio();});return RPV_OK;}
rpv_result rpv_release_held_input(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->release();});return RPV_OK;}
rpv_result rpv_set_quality(rpv_session* s,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto q=copy(b);s->post([s,q]{s->set_quality(q);});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_reconnect(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->reconnect();});return RPV_OK;}
rpv_result rpv_presented(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->presented++;});return RPV_OK;}
rpv_result rpv_presented_peer(rpv_session* s,uint32_t id){if(!s||!id)return RPV_INVALID_ARGUMENT;const auto at=now();s->post([s,at,id]{s->presented++;if(id!=s->displayed_peer){s->displayed_peer=id;std::cerr<<"VIDEO_RECOVERY peer="<<id<<" stage=displayed steady_ms="<<at<<" source=Slint_AfterRendering\n";}});return RPV_OK;}
uint32_t rpv_frame_peer(const rpv_frame* f){return f?f->peer:0;}
rpv_result rpv_close(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->close();});return RPV_OK;}
void rpv_destroy(rpv_session* s){delete s;}
uint64_t rpv_frame_generation(const rpv_frame* f){return f?f->generation:0;}
const void* rpv_frame_pixels(const rpv_frame* f){return f?f->rgba.owner.get():nullptr;}
void rpv_frame_retain(rpv_frame* f){if(f)f->references++;}void rpv_frame_release(rpv_frame* f){if(f&&!--f->references){delete f;}}
rpv_result rpv_frame_describe(const rpv_frame* f,rpv_frame_info* out){if(!f||!out||out->struct_size!=sizeof(*out))return RPV_INVALID_ARGUMENT;*out={};out->struct_size=sizeof(*out);out->width=f->width;out->height=f->height;out->timestamp_us=f->timestamp;out->format=RPV_RGBA8;out->storage=RPV_CPU_PLANES;out->planes[0]=f->rgba.data;out->strides[0]=f->width*4;return RPV_OK;}
}
