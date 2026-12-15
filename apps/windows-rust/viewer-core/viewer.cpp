#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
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
#include "media_path.hpp"
#include "rdpplus/buffer_watch.hpp"
#include "rdpplus/video_stall.hpp"
#include "deadline_transformer.hpp"
#include "rdpplus/media_request.hpp"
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
static std::vector<uint8_t> utf16(const std::string& s){int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),nullptr,0);if(n==0&&!s.empty())throw std::runtime_error("Invalid UTF-8 text");std::vector<uint8_t> v(size_t(n)*2);if(n&&MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),reinterpret_cast<wchar_t*>(v.data()),n)!=n)throw std::runtime_error("UTF-8 conversion failed");return v;}
static std::string utf8(const uint8_t* p,size_t size){if(size%2)throw std::runtime_error("Odd UTF-16 payload");int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,reinterpret_cast<const wchar_t*>(p),int(size/2),nullptr,0,nullptr,nullptr);if(n==0&&size)throw std::runtime_error("Invalid UTF-16 payload");std::string s(n,'\0');if(n&&WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,reinterpret_cast<const wchar_t*>(p),int(size/2),s.data(),n,nullptr,nullptr)!=n)throw std::runtime_error("UTF-16 conversion failed");return s;}
struct rpv_frame {std::atomic<unsigned> references{1};uint32_t width,height,peer;int64_t timestamp;std::vector<uint8_t> rgba;};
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
struct Peer:webrtc::PeerConnectionObserver,webrtc::VideoSinkInterface<webrtc::VideoFrame>,webrtc::RtpReceiverObserverInterface {
 int id=0;webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;webrtc::scoped_refptr<webrtc::VideoTrackInterface> video;
 webrtc::scoped_refptr<webrtc::AudioTrackInterface> audio;bool audio_allowed=false;
 webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver;
 webrtc::scoped_refptr<DeadlineTransformer> deadline;
 std::shared_ptr<rp::CaptureDeadline> capture_clock;
 bool deadline_permitted=false;
 void attach_deadline(){
 if(receiver&&!deadline){deadline=webrtc::make_ref_counted<DeadlineTransformer>(deadline_permitted,capture_clock,[notify=late,n=id](int64_t age,const char* reason){notify(n,age,reason);});deadline->trace=[this](const char* stage,uint32_t rtp,int64_t){trace(stage,rtp);};receiver->SetFrameTransformer(deadline);}
 }
 std::function<void(int,int64_t,std::string)> late;std::function<void(int)> gathered;std::function<void(int,webrtc::PeerConnectionInterface::PeerConnectionState)> connection;
 std::function<void(int,webrtc::scoped_refptr<webrtc::DataChannelInterface>)> channel;std::function<void(int,const webrtc::VideoFrame&)> frame;
 void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState)override{}
 void OnIceCandidate(const webrtc::IceCandidateInterface*)override{}
 void OnIceCandidateError(const std::string&,int,const std::string&,int code,const std::string&)override{std::cerr<<"VIEWER_ICE_ERROR "<<code<<"\n";}
 void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState s)override{if(s==webrtc::PeerConnectionInterface::kIceGatheringComplete)gathered(id);}
 void trace(const char* stage,uint32_t rtp=0){std::cerr<<"VIDEO_RECOVERY peer="<<id<<" stage="<<stage<<" steady_ms="<<now()<<" rtp="<<rtp<<'\n';}
 std::atomic<bool> first_decoded{false};
 void OnFirstPacketReceived(webrtc::MediaType type)override{if(type==webrtc::MediaType::VIDEO)trace("rtp_first");}
 void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState s)override{if(s==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected)trace("connected");connection(id,s);}
 void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> d)override{channel(id,d);}
 void OnTrack(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> t)override{auto track=t->receiver()->track();if(!track)return;if(track->kind()==webrtc::MediaStreamTrackInterface::kVideoKind){
 receiver=t->receiver();receiver->SetObserver(this);if(deadline_permitted)attach_deadline();
 video=static_cast<webrtc::VideoTrackInterface*>(track.get());video->AddOrUpdateSink(this,webrtc::VideoSinkWants());}else if(track->kind()==webrtc::MediaStreamTrackInterface::kAudioKind){
 audio=static_cast<webrtc::AudioTrackInterface*>(track.get());audio->set_enabled(audio_allowed);}}
 void OnFrame(const webrtc::VideoFrame& f)override{if(!first_decoded.exchange(true))trace("decoded",f.rtp_timestamp());frame(id,f);}
 void close(){if(receiver)receiver->SetObserver(nullptr);if(video){video->RemoveSink(this);video=nullptr;}if(audio){audio->set_enabled(false);audio=nullptr;}if(pc){pc->Close();pc=nullptr;}receiver=nullptr;deadline=nullptr;}
};
struct Stats:webrtc::RTCStatsCollectorCallback {
 std::function<void(const webrtc::RTCStatsReport&)> done;explicit Stats(std::function<void(const webrtc::RTCStatsReport&)> f):done(std::move(f)){}
 void OnStatsDelivered(const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& r)override{done(*r);}
};
struct rpv_session {
 std::shared_ptr<viewer_mf::MetricsWindow> metrics=std::make_shared<viewer_mf::MetricsWindow>();rpv_callbacks cb{};std::string handle,quality,network_mode="auto";std::vector<webrtc::PeerConnectionInterface::IceServer> ice;
 bool mf_started=false,signal_started=false;bool relay=false,clipboard=false,audio_enabled=false,view_only=false,started=false,closed=false,welcomed=false;
 rpv_state state=RPV_CONNECTING;uint64_t epoch=0,sequence=0,request_sequence=0,last_delivered=0,last_applied=0;int peer_sequence=0,primary=0,backup=0,media=0,pending=0;
 double previous_jitter_delay=0,previous_target_delay=0,previous_min_delay=0,previous_decode_time=0;uint64_t previous_jitter_count=0,previous_decode_count=0;bool have_video_stage_sample=false;
 std::shared_ptr<rp::CaptureDeadline> capture_clock=std::make_shared<rp::CaptureDeadline>();
 rp::BufferWatch buffer_watch;ViewerMediaPath media_path;uint64_t previous_lost=0,previous_packets=0;bool have_packet_sample=false,primary_sent=false;double loss_percent=-1;int64_t next_backup=0;std::string fresh_action;
 rp::MediaAnswerGate media_answers;
 int backup_attempts=0;bool backup_sent=false,pending_sent=false;std::string pending_mode;int64_t pending_at=0,backup_at=0,lost_at=0,connect_at=0,answer_at=0,next_ping=0,next_stats=0,next_ice=0;
 std::map<uint64_t,std::string> requests;std::map<int,std::unique_ptr<Peer>> peers;
 struct Watched{webrtc::scoped_refptr<webrtc::DataChannelInterface> dc;std::unique_ptr<Channel> observer;int peer;};std::vector<Watched> channels;
 webrtc::scoped_refptr<webrtc::DataChannelInterface> input,input_backup,pointer,pointer_backup,signal,signal_backup,clip;
 std::unique_ptr<webrtc::Thread> net,worker,signaling;webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;webrtc::scoped_refptr<webrtc::AudioDeviceModule> adm;
 webrtc::WinsockInitializer sockets;std::atomic<bool> clock_stop{false};std::thread clock;std::shared_ptr<std::atomic<bool>> lifetime=std::make_shared<std::atomic<bool>>(true);
 std::mutex frame_mutex;rpv_frame* latest=nullptr;bool frame_pending=false;std::atomic<int> active_video{0};std::atomic<uint64_t> received{0},dropped{0};uint64_t presented=0,last_frames=0,last_bytes=0;int64_t last_stats_at=0;
 int displayed_peer=0;
 // RDPT owns desktop video until the host confirms rdpt-fallback. Keep the last
 // picture while switching, then accept frames from the active WebRTC media peer.
 static constexpr int rdpt_peer=0x7FFF0001;
 bool rdpt_channel_created=false,rdpt_ever_active=false,rdpt_recovering=false,rdpt_fallback_switch_attempted=false;int rdpt_attempts=0,rdpt_failures=0;int64_t rdpt_channel_at=0,rdpt_retry_at=0,rdpt_fallback_deadline=0,rdpt_probe_at=0;uint64_t rdpt_last_bytes=0;
 std::atomic<bool> rdpt_fallback_active{false},rdpt_fallback_ready{false},rdpt_fallback_staged{false},rdpt_fallback_frame_seen{false};
 std::vector<std::pair<std::string,uint16_t>> rdpt_stun;RdptViewer::Relay rdpt_relay;
 std::unique_ptr<RdptViewer> rdpt;webrtc::scoped_refptr<webrtc::DataChannelInterface> rdpt_channel;
 void configure_rdpt(const j::Value& info){
   rdpt_stun.clear();rdpt_relay=RdptViewer::Relay{};rdpt_relay.only=relay;
   for(const auto& server:ice){for(const auto& url:server.urls)if(auto s=rp::rdpt::stun_server_from_url(url);s&&std::find(rdpt_stun.begin(),rdpt_stun.end(),*s)==rdpt_stun.end())rdpt_stun.push_back(*s);if(!server.username.empty()&&rdpt_relay.username.empty()){rdpt_relay.username=server.username;rdpt_relay.password=server.password;}}
   if(info.has("rdptRelay")&&info.at("rdptRelay").kind==j::Value::array)for(const auto& e:info.at("rdptRelay").items){if(e.kind!=j::Value::string||rdpt_relay.entries.size()>=2)continue;auto text=e.str();auto colon=text.rfind(':');if(colon==std::string::npos||colon==0)continue;auto host=text.substr(0,colon);if(host.size()>2&&host.front()=='['&&host.back()==']')host=host.substr(1,host.size()-2);else if(host.find(':')!=std::string::npos)continue;if(auto c=rp::rdpt::parse_candidate(host+" "+text.substr(colon+1)))rdpt_relay.entries.push_back(*c);}
 }
 // The one place that turns a stop reason into the sentence the user reads.
 static std::string rdpt_message(const std::string& r){
   if(r=="no_candidates"||r=="socket")return "本机网络无法创建 UDP 通道，无法使用抗丢包线路。";
   if(r=="no_path"||r=="host_no_path")return "无法建立 UDP 通道：直连和服务器中转都不通，当前网络可能屏蔽了 UDP。";
   if(r=="no_answer"||r=="channel")return "主机端没有响应抗丢包线路请求，主机端可能版本过旧。";
   if(r=="host_relay_required")return "主机要求经服务器中转，但中转不可用。";
   if(r=="host_encoder")return "主机端视频编码器启动失败。";
   if(r=="no_relay")return "已设为仅服务器中转，但中转通道不可用。";
   if(r=="no_video")return "抗丢包线路已建立，但画面未能显示，请检查网络后重试。";
   if(r=="decoder")return "抗丢包线路已连通，但画面解码失败。";
   if(r=="fallback_timeout"||r=="fallback_rejected")return "抗丢包线路持续异常，备用视频线路未能恢复，请检查网络后手动重试。";
   if(r=="silent"||r=="host_silent"||r=="client_stall")return "抗丢包线路持续中断，请检查网络后重新连接。";
   if(r=="channel_closed")return "抗丢包线路的控制通道已关闭，请重新连接。";
   if(r.rfind("host_",0)==0)return "主机端拒绝了抗丢包线路（原因："+r.substr(5)+"）。";
   return "抗丢包线路建立失败（"+r+"）。";
 }
 // The host's own refusals will not change on a retry; a stop or silence of the host (host_silent...) may.
 static bool rdpt_definitive(const std::string& r){return r=="no_relay"||(r.rfind("host_",0)==0&&r!="host_silent"&&r!="host_no_path"&&r!="host_channel_closed");}
 void start_rdpt(){
   if(rdpt||!open(rdpt_channel)||closed||state==RPV_FAILED||rdpt_fallback_active.load())return;
   ++rdpt_attempts;rdpt_retry_at=0;rdpt_channel_at=0;event("RDPT_BEGIN attempt="+std::to_string(rdpt_attempts));rdpt_last_bytes=0;
   // Pause WebRTC before each RDPT offer. A later rdpt-fallback explicitly resumes it.
   if(rdpt_channel->Send(webrtc::DataBuffer("rdpt-strict")))event("RDPT_STRICT sent");
   RdptViewer::Hooks hooks;
   hooks.send=[this](const std::string& t){return open(rdpt_channel)&&rdpt_channel->Send(webrtc::DataBuffer(t));};
   hooks.frame=[this](const webrtc::VideoFrame& f){on_frame(rdpt_peer,f);};
   hooks.event=[this](const std::string& e){event(e);std::cerr<<e<<'\n';};
   rdpt=std::make_unique<RdptViewer>(rdpt_stun,rdpt_relay,std::move(hooks));rdpt->begin();
 }
 void stop_rdpt(const std::string& reason,bool tell){if(rdpt){rdpt->stop(reason,tell);finish_rdpt();}}
 void give_up_rdpt(const std::string& reason){rdpt_fallback_ready.store(false);rdpt_fallback_deadline=0;event("RDPT_GIVE_UP reason="+reason);std::cerr<<"RDPT_GIVE_UP reason="<<reason<<'\n';fail(rdpt_message(reason));}
 void finish_rdpt(){
   if(!rdpt)return;
   auto reason=rdpt->reason();const bool was_active=rdpt->ever_active();rdpt.reset();
   if(closed||reason=="close"||reason=="reconnect"||rdpt_fallback_active.load())return;
   if(was_active)rdpt_ever_active=true;
   if(reason=="channel_closed"){give_up_rdpt(reason);return;}
   ++rdpt_failures;
   const int delay=viewer_rdpt::startup_retry_delay_ms(rdpt_ever_active,rdpt_failures,rdpt_definitive(reason));
   if(!delay){request_rdpt_fallback(reason);return;}
   rdpt_retry_at=now()+delay;event("RDPT_RETRY in_ms="+std::to_string(delay)+" attempt="+std::to_string(rdpt_attempts+1)+" reason="+reason);
 }
 void request_rdpt_fallback(const std::string& reason){
   if(closed||rdpt_fallback_active.load())return;
   if(!open(rdpt_channel)){give_up_rdpt("channel");return;}
   rdpt_fallback_active.store(true);rdpt_fallback_ready.store(false);rdpt_fallback_frame_seen.store(false);rdpt_fallback_switch_attempted=false;rdpt_retry_at=0;rdpt_fallback_deadline=now()+10000;rdpt_recovering=true;
   event("RDPT_FALLBACK_BEGIN reason="+reason+" failures="+std::to_string(rdpt_failures));notify(RPV_RECOVERING,"抗丢包线路持续异常，正在恢复备用视频线路");
   if(!rdpt_channel->Send(webrtc::DataBuffer(rdpt?"rdpt-fallback prepare":"rdpt-fallback"))){give_up_rdpt("channel");return;}
 }
 viewer_rdpt::Handover handover_action(bool replacement=false) const {
   return viewer_rdpt::handover(rdpt&&rdpt->active(),rdpt&&rdpt->suspect(),
       rdpt_fallback_active.load(),rdpt_fallback_staged.load(),replacement);
 }
 bool send_handover(const char* text){
   if(open(rdpt_channel)&&rdpt_channel->Send(webrtc::DataBuffer(text)))return true;
   give_up_rdpt("channel");return false;
 }
 void cancel_handover(){
   if(!send_handover("rdpt-fallback cancel"))return;
   rdpt_fallback_ready=false;rdpt_fallback_staged=false;rdpt_fallback_active=false;
   rdpt_fallback_deadline=0;rdpt_recovering=false;
   event("RDPT_FALLBACK_CANCEL reason=rdpt_recovered");notify(RPV_CONNECTED);
 }
 bool deliver_video_frame(rpv_frame* frame){
   // Revalidate on the signaling thread. The media peer or the handover may
   // have changed while the decoder was converting and posting the frame.
   if(state==RPV_FAILED||!viewer_rdpt::accepts_video_frame(frame->peer,rdpt_peer,active_video.load(),
       rdpt_fallback_active.load(),rdpt_fallback_ready.load()))return false;
   if(frame->peer!=rdpt_peer&&!rdpt_fallback_frame_seen.load()){
     auto action=handover_action(true);
     if(action==viewer_rdpt::Handover::cancel){cancel_handover();return false;}
     if(action==viewer_rdpt::Handover::commit){
       if(!send_handover("rdpt-fallback commit"))return false;
       event("RDPT_FALLBACK_COMMIT");
     }
     rdpt_fallback_frame_seen=true;rdpt_fallback_staged=false;
     rdpt_fallback_deadline=0;rdpt_recovering=false;
     stop_rdpt("fallback_confirmed",false);
     event("RDPT_FALLBACK_FRAME media="+media_path.mode);notify(RPV_CONNECTED,"备用视频线路已恢复");
   }
   width=frame->width;height=frame->height;
   if(cb.on_frame)cb.on_frame(cb.user,frame);
   return true;
 }
 void handle_rdpt_message(const std::string& text){
   if(viewer_rdpt::is_fallback_ready(text)){
     if(!rdpt_fallback_active.load()||state==RPV_FAILED||closed)return;
     if(rdpt_fallback_ready.load())return;
     rdpt_fallback_staged=viewer_rdpt::is_staged_fallback_ready(text);
     rdpt_fallback_ready=true;
     if(handover_action()==viewer_rdpt::Handover::cancel){cancel_handover();return;}
     if(!rdpt_fallback_staged.load())rdpt_fallback_deadline=now()+10000+((pending||fresh_action=="media")?15000:0);
     rdpt_probe_at=now()+700;event("RDPT_FALLBACK_READY");return;
   }
   if(text=="rdpt-fallback-rejected"){
     if(rdpt_fallback_active.load()&&!rdpt_fallback_frame_seen.load()){
       if(rdpt&&rdpt->active()&&!rdpt->suspect())cancel_handover();
       else give_up_rdpt("fallback_rejected");
     }
     return;
   }
   if(rdpt)rdpt->control(text);
 }
 void request_rdpt_fallback_media(){
   if(!rdpt_fallback_ready.load()||rdpt_fallback_frame_seen.load()||now()<rdpt_probe_at||rdpt_fallback_switch_attempted||media_path.mode=="tcp"||!has_tcp()||pending||!fresh_action.empty()||(!open(signal)&&!open(signal_backup)))return;
   start_media("tcp");
   if(fresh_action=="media"){rdpt_fallback_switch_attempted=true;if(!rdpt_fallback_staged.load())rdpt_fallback_deadline=now()+25000;}
 }
 // Decoder output time, or the start of a newly activated decoder's watch window.
 std::atomic<int64_t> last_video_at{0};
 uint32_t width=0,height=0;std::deque<double> input_samples;std::map<uint64_t,int64_t> input_times,pings;std::vector<std::string> events;double latest_input=-1,latest_rtt=-1;std::string path="未取得",diagnostics;
 ~rpv_session(){shutdown();}
 static bool open(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& c){return c&&c->state()==webrtc::DataChannelInterface::kOpen;}
 void event(const std::string& e){if(events.size()==48)events.erase(events.begin());events.push_back(std::to_string(now()-connect_at)+"ms "+e);}
 void notify(rpv_state s,const std::string& e=""){state=s;event(e.empty()?"STATE "+std::to_string(s):e);if(s==RPV_FAILED)std::cerr<<"VIEWER_FAILED elapsed_ms="<<now()-connect_at<<" reason="<<e<<'\n';if(cb.on_state)cb.on_state(cb.user,s,bytes(e));}
 void fail(const std::string& e){if(closed||state==RPV_FAILED)return;notify(RPV_FAILED,e);release();}
 void post(std::function<void()> f){auto live=lifetime;signaling->PostTask([this,live,f=std::move(f)]{if(!live->load()||closed)return;try{f();}catch(const std::exception& e){fail(e.what());}});}
 void init(const rpv_config& c){
 cb=c.callbacks;quality=copy(c.quality);if(quality.empty())quality="smooth";if(c.quality.size>32)throw std::runtime_error("Invalid quality");clipboard=c.clipboard_enabled;audio_enabled=c.audio_enabled;view_only=c.view_only;
 auto info=j::parse(copy(c.viewer_info_json));handle=info.at("handle").str();relay=info.at("relay").boolean_value();if(info.has("network"))network_mode=info.at("network").str();
 const auto& servers=info.at("iceServers");if(servers.kind!=j::Value::array)throw std::runtime_error("iceServers must be array");for(const auto& server:servers.items){webrtc::PeerConnectionInterface::IceServer cfg;const auto& urls=server.at("urls");if(urls.kind==j::Value::string)cfg.urls.push_back(urls.str());else if(urls.kind==j::Value::array){for(auto& u:urls.items)cfg.urls.push_back(u.str());}else throw std::runtime_error("Invalid ICE URLs");if(server.has("username"))cfg.username=server.at("username").str();if(server.has("credential"))cfg.password=server.at("credential").str();ice.push_back(std::move(cfg));}
 configure_rdpt(info);
 if(sockets.error())throw std::runtime_error("Winsock unavailable");viewer_mf::check(MFStartup(MF_VERSION),"MFStartup");mf_started=true;static std::once_flag ssl;std::call_once(ssl,[]{if(!webrtc::InitializeSSL())throw std::runtime_error("SSL initialization failed");});
 static std::once_flag trials;std::call_once(trials,[]{webrtc::DeprecatedGlobalFieldTrials::Set("WebRTC-FlexFEC-03/Enabled/WebRTC-FlexFEC-03-Advertised/Enabled/WebRTC-ForcePlayoutDelay/min_ms:0,max_ms:20/WebRTC-ZeroPlayoutDelay/min_pacing:1ms/");});
 net=webrtc::Thread::CreateWithSocketServer();worker=webrtc::Thread::Create();signaling=webrtc::Thread::Create();net->SetName("rpv-network",nullptr);worker->SetName("rpv-worker",nullptr);signaling->SetName("rpv-signaling",nullptr);
 if(!net->Start()||!worker->Start()||!signaling->Start())throw std::runtime_error("WebRTC thread start failed");signal_started=true;
 adm=webrtc::CreateAudioDeviceModule(webrtc::CreateEnvironment(),webrtc::AudioDeviceModule::kWindowsCoreAudio);if(!adm)throw std::runtime_error("Windows audio device unavailable");
 factory=webrtc::CreatePeerConnectionFactory(net.get(),worker.get(),signaling.get(),adm,webrtc::CreateBuiltinAudioEncoderFactory(),webrtc::CreateBuiltinAudioDecoderFactory(),webrtc::CreateBuiltinVideoEncoderFactory(),std::make_unique<viewer_mf::Factory>(metrics),nullptr,nullptr);
 if(!factory)throw std::runtime_error("PeerConnectionFactory unavailable");
 clock=std::thread([this]{while(!clock_stop.load()){std::this_thread::sleep_for(100ms);if(!clock_stop.load())post([this]{tick();});}});
 }
 std::string sdp_attributes(std::string s){
auto at=s.find("\r\nm=");if(at==std::string::npos)throw std::runtime_error("SDP has no media section");std::string display;DEVMODEW mode{};mode.dmSize=sizeof(mode);/* Physical pixels of the primary screen, independent of DPI awareness; the host encodes no larger than this. */if(EnumDisplaySettingsW(nullptr,ENUM_CURRENT_SETTINGS,&mode)&&mode.dmPelsWidth&&mode.dmPelsHeight){auto w=std::max(mode.dmPelsWidth,mode.dmPelsHeight),h=std::min(mode.dmPelsWidth,mode.dmPelsHeight);display="a=x-rdpplus-display:"+std::to_string(w)+"x"+std::to_string(h)+"\r\n";}
s.insert(at+2,"a=x-rdpplus-quality:"+quality+"\r\na=x-rdpplus-client:windows\r\n"+display+(network_mode=="cellular"?std::string("a=x-rdpplus-network:cellular\r\n"):std::string()));return s;}
 void request(const std::string& action,const std::string& sdp=""){if(requests.size()>=8)throw std::runtime_error("Too many signaling requests");uint64_t id=++request_sequence;requests[id]=action;std::string body="{\"action\":"+j::quote(action)+",\"handle\":"+j::quote(handle);if(!sdp.empty())body+=",\"sdp\":"+j::quote(sdp);body+='}';rpv_signal_request req{sizeof(req),id,bytes(body)};if(!cb.on_signal_request)throw std::runtime_error("Signaling callback missing");cb.on_signal_request(cb.user,&req);event("HTTP "+action);}
 bool has_request(const std::string& action){for(auto& [id,a]:requests)if(a==action)return true;return false;}
 bool has_tcp(){for(auto& s:ice)for(auto& u:s.urls)if(u.find("transport=tcp")!=std::string::npos)return true;return false;}
 void sync_audio(){const int active=active_video.load();for(auto& [id,p]:peers){p->audio_allowed=audio_enabled&&id==active;if(p->audio)p->audio->set_enabled(p->audio_allowed);}if(peers.contains(active)&&peers[active]->pc)peers[active]->pc->SetAudioPlayout(audio_enabled);}
 int make_peer(bool tcp,bool video){
 auto p=std::make_unique<Peer>();p->capture_clock=capture_clock;p->deadline_permitted=signal_created;int id=p->id=++peer_sequence;p->gathered=[this](int n){post([this,n]{gathered(n);});};p->connection=[this](int n,auto s){post([this,n,s]{connection(n,s);});};p->channel=[this](int n,auto d){watch(n,d);};p->frame=[this](int n,const auto& f){on_frame(n,f);};p->late=[](int,int64_t,std::string){};/* WebRTC video is paused: no frame deadline may switch media */
 webrtc::PeerConnectionInterface::RTCConfiguration cfg;cfg.sdp_semantics=webrtc::SdpSemantics::kUnifiedPlan;cfg.type=(relay||tcp)?webrtc::PeerConnectionInterface::kRelay:webrtc::PeerConnectionInterface::kAll;
 for(auto server:ice){if(tcp){std::erase_if(server.urls,[](auto& u){return u.find("transport=tcp")==std::string::npos;});}if(!server.urls.empty())cfg.servers.push_back(server);}
 auto result=factory->CreatePeerConnectionOrError(cfg,webrtc::PeerConnectionDependencies(p.get()));if(!result.ok())throw std::runtime_error("Peer connection creation failed");p->pc=result.MoveValue();peers[id]=std::move(p);
 if(video){webrtc::RtpTransceiverInit init;init.direction=webrtc::RtpTransceiverDirection::kRecvOnly;auto t=peers[id]->pc->AddTransceiver(webrtc::MediaType::VIDEO,init);if(!t.ok())throw std::runtime_error("Video transceiver failed");auto codecs=factory->GetRtpReceiverCapabilities(webrtc::MediaType::VIDEO).codecs;std::stable_partition(codecs.begin(),codecs.end(),[](auto& c){return c.name=="H264";});if(!t.value()->SetCodecPreferences(codecs).ok())throw std::runtime_error("H264 codec preference failed");auto headers=t.value()->GetHeaderExtensionsToNegotiate();bool capture_header=false;for(auto& h:headers)if(h.uri==webrtc::RtpExtension::kAbsoluteCaptureTimeUri){h.direction=webrtc::RtpTransceiverDirection::kRecvOnly;capture_header=true;}if(!capture_header)throw std::runtime_error("Absolute capture time capability missing");if(!t.value()->SetHeaderExtensionsToNegotiate(headers).ok())throw std::runtime_error("Absolute capture time negotiation failed");auto a=peers[id]->pc->AddTransceiver(webrtc::MediaType::AUDIO,init);if(!a.ok())throw std::runtime_error("Audio transceiver failed");}
 return id;
 }
 void offer(int id){auto pc=peers.at(id)->pc;auto live=lifetime;auto observer=webrtc::make_ref_counted<RpvCreateDescription>([this,pc,live](auto* sdp){if(!live->load()||closed){delete sdp;return;}if(!sdp){fail("创建会话描述失败");return;}auto set=webrtc::make_ref_counted<RpvSetDescription>([this,live](bool ok){if(live->load()&&!closed&&!ok)fail("设置本机会话描述失败");});pc->SetLocalDescription(set.get(),sdp);});pc->CreateOffer(observer.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());}
 void answer(int id,const std::string& text){if(!peers.contains(id))return;webrtc::SdpParseError error;auto sdp=webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer,text,&error);if(!sdp)throw std::runtime_error("远端会话描述无效");auto live=lifetime;auto observer=webrtc::make_ref_counted<RpvSetDescription>([this,live](bool ok){if(live->load()&&!closed&&!ok)fail("设置远端会话描述失败");});peers[id]->pc->SetRemoteDescription(observer.get(),sdp.release());}
 void start(){if(started)throw std::runtime_error("Session already started");started=true;connect_at=now();next_ping=connect_at+1000;next_stats=connect_at+1000;next_ice=connect_at+3000000;notify(RPV_CONNECTING,"正在建立加密连接");primary=make_peer(false,true);active_video=primary;sync_audio();create_channel(primary,"rdpplus-input-v1");offer(primary);}
 void create_channel(int id,const char* label){webrtc::DataChannelInit cfg;if(std::string(label)=="rdpplus-pointer-v1"){cfg.ordered=false;if(pointer_backup_permitted)cfg.maxRetransmitTime=50;else cfg.maxRetransmits=0;}auto d=peers.at(id)->pc->CreateDataChannelOrError(label,&cfg);if(!d.ok())throw std::runtime_error("Data channel creation failed");watch(id,d.MoveValue());}
 void watch(int id,webrtc::scoped_refptr<webrtc::DataChannelInterface> d){
 auto observer=std::make_unique<Channel>();const std::string label=d->label();auto live=lifetime;
 observer->message=[this,live,d,label](const webrtc::DataBuffer& b){if(!live->load()||closed)return;try{if(label=="rdpplus-rdpt-v1"){if(!b.binary&&b.size()<=4096)handle_rdpt_message(std::string(b.data.cdata<char>(),b.size()));}else if(label=="rdpplus-signal-v1"){if(!b.binary)signal_message(std::string(b.data.cdata<char>(),b.size()));}else if(label=="rdpplus-clipboard-v1"){if(b.binary&&clipboard&&rp::valid_clipboard({b.data.data(),b.size()})){auto s=utf8(b.data.data(),b.size());if(cb.on_clipboard)cb.on_clipboard(cb.user,bytes(s));}}else if(label=="rdpplus-pointer-v1"){
      auto ack=rp::decode({b.data.data(),b.size()});if(b.binary&&ack&&ack->type==rp::Type::pong&&ack->epoch==epoch){auto at=now();auto stamp=rp::get(ack->payload,0,8);if(stamp<=uint64_t(at))pointer_pongs.push_back({at,double(at-int64_t(stamp)),false});while(!pointer_pongs.empty()&&pointer_pongs.front().received<=at-5000)pointer_pongs.pop_front();}
    }else deliver(d,b);}catch(const std::exception& e){fail(e.what());}};
 observer->state=[this,live,d,label]{if(!live->load()||closed)return;event("CHANNEL "+label+" "+std::to_string(d->state()));if(label=="rdpplus-rdpt-v1"){if(open(d))start_rdpt();else if(d->state()==webrtc::DataChannelInterface::kClosed){if(rdpt_fallback_ready.load())event("RDPT_CHANNEL_CLOSED media=webrtc");else if(rdpt)stop_rdpt("channel_closed",false);else give_up_rdpt("channel_closed");}return;}if(label=="rdpplus-clipboard-v1"&&open(d))d->Send(webrtc::DataBuffer(clipboard?"on":"off"));if(epoch&&d->state()==webrtc::DataChannelInterface::kClosed&&(label=="rdpplus-input-v1"||label=="rdpplus-input-tcp-v1")&&!open(input)&&!open(input_backup))fail("输入通道已关闭");};
 if(label=="rdpplus-pointer-v1"){if(id==backup)pointer_backup=d;else pointer=d;}else if(label=="rdpplus-input-v1")input=d;else if(label=="rdpplus-input-tcp-v1")input_backup=d;else if(label=="rdpplus-signal-v1"){if(id==backup)signal_backup=d;else signal=d;}else if(label=="rdpplus-clipboard-v1")clip=d;else if(label=="rdpplus-rdpt-v1")rdpt_channel=d;else{d->Close();return;}
 d->RegisterObserver(observer.get());channels.push_back({d,std::move(observer),id});
 // The observer only hears later changes: a channel that is already open would never start RDPT.
 if(label=="rdpplus-rdpt-v1"){event("RDPT_CHANNEL_CREATED "+std::to_string(d->state()));if(open(d))start_rdpt();}
 }
 void gathered(int id,bool partial=false){if(!peers.contains(id)||!peers[id]->pc)return;auto description=peers[id]->pc->local_description();if(!description||(!partial&&peers[id]->pc->ice_gathering_state()!=webrtc::PeerConnectionInterface::kIceGatheringComplete))return;std::string s;description->ToString(&s);if(partial&&s.find(id==backup?" typ relay":"a=candidate:")==std::string::npos)return;
 if(id==primary&&!primary_sent){primary_sent=true;request("offer",sdp_attributes(s));}else if(id==backup&&!backup_sent){if(send_signal("control-offer\n"+s)){backup_sent=true;event("BACKUP_OFFER");}}else if(id==pending&&!pending_sent){if(send_signal("media-offer "+pending_mode+"\n"+rp::media_request_sdp(sdp_attributes(s),uint64_t(pending)))){pending_sent=true;event("MEDIA_OFFER "+pending_mode);}}
 }
 bool send_signal(const std::string& s){for(auto& d:{signal_backup,signal})if(open(d)&&d->buffered_amount()<65536&&d->Send(webrtc::DataBuffer(s)))return true;return false;}
 void signal_message(const std::string& text){auto n=text.find('\n');auto kind=text.substr(0,n);if(n==std::string::npos)return;auto s=text.substr(n+1);if(kind=="control-answer"&&backup)answer(backup,s);else if(kind=="media-answer"&&pending){if(media_answers.accept(rp::media_request(s)))answer(pending,s);else event("MEDIA_ANSWER_IGNORED pending="+std::to_string(pending)+" reason=duplicate_or_old_request");}else if(kind=="media-reject"&&pending){media_failed("rejected");pending_at=now();}}
 void connection(int id,webrtc::PeerConnectionInterface::PeerConnectionState s){event("ICE peer="+std::to_string(id)+" state="+std::to_string(int(s)));if(s==webrtc::PeerConnectionInterface::PeerConnectionState::kConnected){
 if(id==backup){event("BACKUP_CONNECTED");if(!pending_mode.empty()&&!pending)start_media(pending_mode);}
 if(id==pending){send_signal("media-keyframe\n"+std::to_string(pending));int old=media;media=pending;pending=0;active_video=media;last_video_at=now();if(old)retire(old);sync_audio();lost_at=0;last_bytes=0;have_packet_sample=false;have_video_stage_sample=false;buffer_watch.reset();last_stats_at=0;media_path.switched(now(),pending_mode);event("MEDIA_SWITCHED "+pending_mode);pending_mode.clear();notify(rdpt_recovering?RPV_RECOVERING:RPV_CONNECTED,rdpt_recovering?"抗丢包线路恢复中…":"媒体路径已恢复");}
 if(id==active_video.load()){lost_at=0;if(welcomed&&!rdpt_recovering)notify(RPV_CONNECTED);}
 }else if(s==webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected||s==webrtc::PeerConnectionInterface::PeerConnectionState::kFailed){if(id==active_video.load()){if(!lost_at)lost_at=now();notify(RPV_RECOVERING,"网络中断，正在恢复");if(open(input_backup)&&!pending)start_media("tcp");}}
 }
 void retire(int id){if(!id||!peers.contains(id))return;for(auto it=channels.begin();it!=channels.end();){if(it->peer==id){it->dc->UnregisterObserver();it->dc->Close();it=channels.erase(it);}else ++it;}peers[id]->close();peers.erase(id);}
 void start_backup(){if(backup||backup_attempts>=5||now()<next_backup||!fresh_action.empty()||!has_tcp()||(!open(signal)&&!open(signal_backup)))return;backup_attempts++;fresh_action="backup";request("viewer-info");event("BACKUP_CREATE attempt="+std::to_string(backup_attempts));}
 void create_backup(){backup=make_peer(true,false);backup_at=now();backup_sent=false;create_channel(backup,"rdpplus-input-tcp-v1");create_channel(backup,"rdpplus-signal-v1");if(pointer_backup_permitted)create_channel(backup,"rdpplus-pointer-v1");offer(backup);}
 void start_media(const std::string& mode,bool reset=false){if(pending||!fresh_action.empty()||(!open(signal_backup)&&!open(signal))||(!reset&&mode=="udp"&&media_path.mode=="udp"))return;pending_mode=mode;pending_at=now();fresh_action="media";request("viewer-info");event("MEDIA_SWITCH "+mode);}
 void create_media(){pending=make_peer(pending_mode=="tcp",true);media_answers.start(uint64_t(pending));pending_at=now();pending_sent=false;offer(pending);}
 void media_failed(const std::string& reason){event("MEDIA_SWITCH_FAILED "+pending_mode+" reason="+reason);media_path.failed(now(),pending_mode);retire(pending);pending=0;pending_mode.clear();}
 bool send(rp::Type type,const std::vector<uint8_t>& payload){
 auto movement=open(pointer_backup)?pointer_backup:pointer;
 if(type==rp::Type::move&&open(movement)&&!view_only){if(movement->buffered_amount()>512)return false;auto p=payload;rp::put(p,now(),8);auto b=rp::encode(rp::Type::pointer,epoch,++pointer_sequence,p);return movement->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(b.data(),b.size()),true));}
 if(!epoch||closed||(view_only&&type!=rp::Type::ping&&type!=rp::Type::cursor_subscribe&&type!=rp::Type::release_all))return false;auto b=rp::encode(type,epoch,++sequence,payload);if(b.empty())throw std::runtime_error("Invalid input payload");bool sent=false;for(auto& d:{input,input_backup})if(open(d)&&d->buffered_amount()<65536)sent=d->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(b.data(),b.size()),true))||sent;if(sent&&type!=rp::Type::ping&&type!=rp::Type::cursor_subscribe){input_times[sequence]=now();while(input_times.size()>1024)input_times.erase(input_times.begin());}return sent;}
 void release(){if(epoch&&(!view_only)){if(!send(rp::Type::release_all,{}))event("RELEASE_ALL delivery unavailable");}}
 void deliver(const webrtc::scoped_refptr<webrtc::DataChannelInterface>& d,const webrtc::DataBuffer& b){
 if(!b.binary){std::string text(b.data.cdata<char>(),b.size());if(text=="session-takeover"){d->Send(webrtc::DataBuffer("session-takeover-ack"));fail("会话已被另一台设备接管");}return;}
 auto msg=rp::decode({b.data.data(),b.size()});if(!msg)return;
 if(msg->type==rp::Type::welcome){if(epoch&&epoch!=msg->epoch)throw std::runtime_error("Session epoch changed");epoch=msg->epoch;width=uint32_t(rp::get(msg->payload,0,4));height=uint32_t(rp::get(msg->payload,4,4));if(!welcomed){welcomed=true;create_channel(primary,"rdpplus-clipboard-v1");}if(!rdpt_recovering)notify(RPV_CONNECTED);}
 if(msg->epoch!=epoch)return;
 // Android InputLatency measures every PONG copy before wire deduplication.
 if(msg->type==rp::Type::pong){auto arrived=now();auto stamp=rp::get(msg->payload,0,8);if(stamp<=uint64_t(arrived)){auto rtt=double(arrived-int64_t(stamp));input_pongs.push_back({arrived,rtt,d==input_backup});latest_input=rtt;}while(!input_pongs.empty()&&input_pongs.front().received<=arrived-5000)input_pongs.pop_front();}
 if(msg->type!=rp::Type::welcome&&msg->sequence<=last_delivered)return;last_delivered=msg->sequence;
 if(msg->type==rp::Type::cursor){uint64_t applied=rp::get(msg->payload,0,8);last_applied=applied;auto it=input_times.find(applied);if(it!=input_times.end()){input_samples.push_back(double(now()-it->second));if(input_samples.size()>1024)input_samples.pop_front();input_times.erase(input_times.begin(),std::next(it));}auto capabilities=rp::get(msg->payload,18,2);if((capabilities&16)&&!view_only&&!pointer_created){pointer_backup_permitted=(capabilities&32)!=0;pointer_created=true;create_channel(primary,"rdpplus-pointer-v1");}if((capabilities&4)&&!cursor_subscribed){cursor_subscribed=true;send(rp::Type::cursor_subscribe,{});}if((capabilities&8)&&has_tcp()&&!signal_created){signal_created=true;create_channel(primary,"rdpplus-signal-v1");}if(!(capabilities&64)){event("RDPT_GIVE_UP reason=host_no_capability");fail("这台电脑的主机端版本过旧或不支持抗丢包线路，请升级主机端。");return;}if(!rdpt_channel_created){rdpt_channel_created=true;rdpt_channel_at=now();create_channel(primary,"rdpplus-rdpt-v1");}}
 if(msg->type==rp::Type::pong){auto stamp=rp::get(msg->payload,0,8);auto it=pings.find(stamp);if(it!=pings.end()){latest_rtt=double(now()-it->second);pings.erase(it);}}
 if(cb.on_wire_message){std::string raw(reinterpret_cast<const char*>(b.data.data()),b.size());cb.on_wire_message(cb.user,bytes(raw));}
 }
 struct InputPong {int64_t received;double rtt;bool backup;};
 std::deque<InputPong> input_pongs;
 bool cursor_subscribed=false,signal_created=false,pointer_created=false,pointer_backup_permitted=false;uint64_t pointer_sequence=0;
 std::deque<InputPong> pointer_pongs;
 void on_frame(int id,const webrtc::VideoFrame& f){const bool fallback_frame=viewer_rdpt::accepts_video_frame(id,rdpt_peer,active_video.load(),rdpt_fallback_active.load(std::memory_order_acquire),rdpt_fallback_ready.load(std::memory_order_acquire));if(!lifetime->load()||!fallback_frame)return;last_video_at=now();auto i=f.video_frame_buffer()->ToI420();if(!i||i->width()<1||i->height()<1||i->width()>16384||i->height()>16384)return;
 auto conversion_started=viewer_mf::Clock::now();auto out=new rpv_frame;out->peer=id;out->width=i->width();out->height=i->height();out->timestamp=f.timestamp_us();out->rgba.resize(size_t(out->width)*out->height*4);if(libyuv::I420ToABGR(i->DataY(),i->StrideY(),i->DataU(),i->StrideU(),i->DataV(),i->StrideV(),out->rgba.data(),out->width*4,out->width,out->height)){delete out;post([this]{fail("视频颜色转换失败");});return;}received++;{std::lock_guard lock(metrics->mutex);viewer_mf::record(metrics->samples.convert_ms,viewer_mf::ms(conversion_started),unsigned(received.load()));}
 std::lock_guard lock(frame_mutex);if(latest){rpv_frame_release(latest);dropped++;}latest=out;if(!frame_pending){frame_pending=true;post([this]{rpv_frame* frame;{std::lock_guard lock(frame_mutex);frame=latest;latest=nullptr;frame_pending=false;}if(frame){deliver_video_frame(frame);rpv_frame_release(frame);}});}
 }
 void reply(uint64_t id,uint32_t status,const std::string& body){auto it=requests.find(id);if(it==requests.end())return;auto action=it->second;requests.erase(it);if(status!=200){if(action=="viewer-info"&&!fresh_action.empty()){event("ICE_REFRESH_FAILED "+fresh_action);if(fresh_action=="media")media_failed("ice-refresh");else next_backup=now()+10000;fresh_action.clear();return;}fail("信令请求失败："+action);return;}auto v=j::parse(body);
 if(action=="offer"){if(v.at("status").integer()!=201)throw std::runtime_error("连接请求未获接受");answer_at=now();}
 else if(action=="answer"){int code=v.at("status").integer();if(code==200){answer(primary,v.at("body").str());answer_at=0;}else if(code!=202)throw std::runtime_error("获取连接响应失败");}
 else if(action=="reconnect"){epoch=sequence=0;welcomed=false;cursor_subscribed=signal_created=pointer_created=pointer_backup_permitted=false;pointer_sequence=0;primary=make_peer(false,true);active_video=primary;sync_audio();create_channel(primary,"rdpplus-input-v1");offer(primary);connect_at=now();notify(RPV_CONNECTING,"正在重新连接");}
 else if(action=="viewer-info"){event("ICE_REFRESH");next_ice=now()+3000000;/* New allocations receive credentials before the next offer. */auto servers=v.at("iceServers");ice.clear();for(const auto& s:servers.items){webrtc::PeerConnectionInterface::IceServer cfg;const auto& urls=s.at("urls");if(urls.kind==j::Value::string)cfg.urls.push_back(urls.str());else for(auto& u:urls.items)cfg.urls.push_back(u.str());if(s.has("username"))cfg.username=s.at("username").str();if(s.has("credential"))cfg.password=s.at("credential").str();ice.push_back(std::move(cfg));}configure_rdpt_refresh(v);auto purpose=std::exchange(fresh_action,"");if(purpose=="backup")create_backup();else if(purpose=="media")create_media();}
 }
 void configure_rdpt_refresh(const j::Value& v){if(v.has("rdptRelay")){RdptViewer::Relay keep=rdpt_relay;configure_rdpt(v);if(rdpt_relay.username.empty())rdpt_relay=keep;}}
 void reconnect(){stop_rdpt("reconnect",false);rdpt_channel=nullptr;rdpt_channel_created=false;rdpt_channel_at=0;rdpt_attempts=rdpt_failures=0;rdpt_ever_active=rdpt_recovering=rdpt_fallback_switch_attempted=false;rdpt_retry_at=rdpt_fallback_deadline=0;rdpt_fallback_active.store(false);rdpt_fallback_ready.store(false);rdpt_fallback_staged.store(false);rdpt_fallback_frame_seen.store(false);release();input_times.clear();pings.clear();last_bytes=0;latest_input=latest_rtt=-1;lost_at=0;have_packet_sample=false;have_video_stage_sample=false;last_delivered=last_applied=0;primary_sent=false;fresh_action.clear();pending_mode.clear();media_path=ViewerMediaPath{};next_backup=0;std::vector<int> ids;for(auto& [id,p]:peers)ids.push_back(id);for(auto id:ids)retire(id);input=input_backup=pointer=pointer_backup=signal=signal_backup=clip=nullptr;primary=backup=media=pending=0;active_video=0;requests.clear();backup_attempts=0;request("reconnect");}
 void set_quality(const std::string& value){/* The catalog (quality-tiers.json) is the source of truth; the host maps unknown tiers to smooth. */if(value.empty()||value.size()>32||value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789")!=std::string::npos)throw std::runtime_error("Unknown quality tier");quality=value;event("QUALITY "+quality);/* Initial and subsequent quality use the same authenticated offer semantics. */reconnect();}
 static double percentile(std::vector<double> values,double p){if(values.empty())return -1;std::sort(values.begin(),values.end());return values[size_t(std::ceil(p*values.size()))-1];}
 void stats(const webrtc::RTCStatsReport& r,int id){if(closed||id!=active_video.load())return;rpv_stats s{};s.struct_size=sizeof(s);s.frames_received=received;s.frames_decoded=received;s.frames_presented=presented;s.frames_dropped=dropped;s.rtt_ms=latest_rtt;s.input_rtt_ms=latest_input;s.decode_ms=-1;s.jitter_buffer_ms=-1;s.width=width;s.height=height;s.view_only=view_only;s.input_applied_sequence=last_applied;int64_t t=now();s.fps=last_stats_at?double(received-last_frames)*1000/(t-last_stats_at):0;auto interval_ms=last_stats_at?t-last_stats_at:1000;last_frames=received;last_stats_at=t;
 double buffer_target_ms=-1,buffer_minimum_ms=-1;uint64_t nack_count=0,pli_count=0,fir_count=0;std::map<std::string,const webrtc::RTCStats*> byid;for(auto& stat:r)byid[stat.id()]=&stat;
 for(auto* pair:r.GetStatsOfType<webrtc::RTCIceCandidatePairStats>())if(pair->nominated==true&&pair->state=="succeeded"){if(pair->current_round_trip_time)s.rtt_ms=*pair->current_round_trip_time*1000;bool relayed=false;for(auto& cid:{pair->local_candidate_id,pair->remote_candidate_id})if(cid&&byid.contains(*cid)){auto* candidate=byid[*cid];if(candidate->type()==webrtc::RTCLocalIceCandidateStats::kType){auto* c=static_cast<const webrtc::RTCLocalIceCandidateStats*>(candidate);if(c->candidate_type=="relay")relayed=true;}else if(candidate->type()==webrtc::RTCRemoteIceCandidateStats::kType){auto* c=static_cast<const webrtc::RTCRemoteIceCandidateStats*>(candidate);if(c->candidate_type=="relay")relayed=true;}}s.relayed=relayed;path=relayed?"中继":"直连";}
 for(auto* in:r.GetStatsOfType<webrtc::RTCInboundRtpStreamStats>())if(in->kind=="video"){if(in->nack_count)nack_count=*in->nack_count;if(in->pli_count)pli_count=*in->pli_count;if(in->fir_count)fir_count=*in->fir_count;if(in->packets_received)s.packets_received=*in->packets_received;if(in->packets_lost)s.packets_lost=*in->packets_lost;if(in->jitter_buffer_delay&&in->jitter_buffer_emitted_count){auto delay=*in->jitter_buffer_delay;auto count=*in->jitter_buffer_emitted_count;if(have_video_stage_sample&&count>previous_jitter_count){if(in->jitter_buffer_target_delay)buffer_target_ms=(*in->jitter_buffer_target_delay-previous_target_delay)*1000/(count-previous_jitter_count);if(in->jitter_buffer_minimum_delay)buffer_minimum_ms=(*in->jitter_buffer_minimum_delay-previous_min_delay)*1000/(count-previous_jitter_count);}if(in->jitter_buffer_target_delay)previous_target_delay=*in->jitter_buffer_target_delay;if(in->jitter_buffer_minimum_delay)previous_min_delay=*in->jitter_buffer_minimum_delay;if(have_video_stage_sample&&count>previous_jitter_count&&delay>=previous_jitter_delay)s.jitter_buffer_ms=(delay-previous_jitter_delay)*1000/(count-previous_jitter_count);previous_jitter_delay=delay;previous_jitter_count=count;}
 if(in->total_decode_time&&in->frames_decoded){auto time=*in->total_decode_time;auto count=*in->frames_decoded;if(have_video_stage_sample&&count>previous_decode_count&&time>=previous_decode_time)s.decode_ms=(time-previous_decode_time)*1000/(count-previous_decode_count);previous_decode_time=time;previous_decode_count=count;}have_video_stage_sample=true;if(in->bytes_received){s.mbps=double(*in->bytes_received-last_bytes)*8/1000/interval_ms;last_bytes=*in->bytes_received;}}
 loss_percent=-1;
 if(have_packet_sample&&s.packets_received>=previous_packets&&s.packets_lost>=previous_lost){auto good=s.packets_received-previous_packets,bad=s.packets_lost-previous_lost;if(good+bad)loss_percent=double(bad)*100/(good+bad);}
 previous_packets=s.packets_received;previous_lost=s.packets_lost;have_packet_sample=true;
 // WebRTC media statistics become meaningful after the host confirms video resume.
 if(rdpt&&rdpt->active()){s.rtt_ms=rdpt->rtt_ms();s.relayed=rdpt->relayed();path=std::string("抗丢包线路·")+(s.relayed?"中转":"直连");auto b=rdpt->bytes();s.mbps=rdpt_last_bytes&&b>=rdpt_last_bytes?double(b-rdpt_last_bytes)*8/1000/interval_ms:0;rdpt_last_bytes=b;}else if(rdpt_fallback_ready.load()){path=std::string("备用视频线路·")+(s.relayed?"中转":"直连");rdpt_last_bytes=0;}else{s.mbps=0;rdpt_last_bytes=0;}
 if(rdpt_recovering)path="抗丢包线路恢复中…";
 if(!rdpt_fallback_ready.load()){s.decode_ms=-1;s.jitter_buffer_ms=-1;s.packets_received=s.packets_lost=0;loss_percent=-1;}
 uint64_t audio_packets=0,audio_samples=0;double audio_energy=-1;for(auto* in:r.GetStatsOfType<webrtc::RTCInboundRtpStreamStats>())if(in->kind=="audio"){if(in->packets_received)audio_packets=*in->packets_received;if(in->total_samples_received)audio_samples=*in->total_samples_received;if(in->total_audio_energy)audio_energy=*in->total_audio_energy;}
 double decode50=-1,decode95=-1,read50=-1,read95=-1,convert50=-1,convert95=-1;{std::lock_guard lock(metrics->mutex);auto& m=metrics->samples;convert50=percentile(m.convert_ms,.5);convert95=percentile(m.convert_ms,.95);if(m.frames){decode50=percentile(m.decode_ms,.5);decode95=percentile(m.decode_ms,.95);read50=percentile(m.readback_ms,.5);read95=percentile(m.readback_ms,.95);s.hardware_decoder=m.d3d11;}}
 while(!input_pongs.empty()&&input_pongs.front().received<=t-5000)input_pongs.pop_front();
 std::vector<double> main_pongs,backup_pongs;for(const auto& pong:input_pongs)(pong.backup?backup_pongs:main_pongs).push_back(pong.rtt);
 const auto& inputs=open(input)?main_pongs:backup_pongs;s.input_rtt_ms=inputs.empty()?-1:inputs.back();
 while(!pointer_pongs.empty()&&pointer_pongs.front().received<=t-5000)pointer_pongs.pop_front();std::vector<double> pointer_values;for(auto& pong:pointer_pongs)pointer_values.push_back(pong.rtt);
 std::vector<double> applied(input_samples.begin(),input_samples.end());std::ostringstream text;text<<std::fixed<<std::setprecision(3)<<"RTT "<<s.rtt_ms<<" ms · "<<s.fps<<" FPS · "<<s.mbps<<" Mbps · "<<width<<'x'<<height<<" · "<<path<<"\n"<<"input_rtt_p50_ms="<<percentile(inputs,.5)<<" input_rtt_p95_ms="<<percentile(inputs,.95)<<" decode_p50_ms="<<decode50<<" decode_p95_ms="<<decode95<<" readback_i420_p50_ms="<<read50<<" readback_i420_p95_ms="<<read95<<" i420_rgba_p50_ms="<<convert50<<" i420_rgba_p95_ms="<<convert95<<"\n"<<"input_rtt_samples="<<inputs.size()<<" input_applied_p50_ms="<<percentile(applied,.5)<<" input_applied_p95_ms="<<percentile(applied,.95)<<" input_applied_sequence="<<last_applied<<" loss_percent="<<loss_percent<<" media_mode="<<media_path.mode<<"\n"<<"audio_packets_received="<<audio_packets<<" audio_samples_received="<<audio_samples<<" audio_energy="<<audio_energy<<" audio_playout="<<(adm&&adm->Playing()?1:0)<<"\n"<<"frames_received="<<received<<" frames_presented="<<presented<<" frames_dropped="<<dropped<<" jitter_buffer_ms="<<s.jitter_buffer_ms<<" packets_lost="<<s.packets_lost<<" packets_received="<<s.packets_received<<"\n";
 for(const auto& sample:std::vector<std::pair<const char*,const std::vector<double>*>>{{"primary",&main_pongs},{"backup",&backup_pongs}}){const auto& values=*sample.second;text<<"input_path="<<sample.first<<" input_p50="<<percentile(values,.5)<<" input_p95="<<percentile(values,.95)<<" input_max="<<(values.empty()?-1:*std::max_element(values.begin(),values.end()))<<" input_n="<<values.size()<<" window_ms=5000\n";}
 text<<"input_path=pointer input_p50="<<percentile(pointer_values,.5)<<" input_p95="<<percentile(pointer_values,.95)<<" input_max="<<(pointer_values.empty()?-1:*std::max_element(pointer_values.begin(),pointer_values.end()))<<" input_n="<<pointer_values.size()<<" window_ms=5000 pointer_transport="<<(open(pointer_backup)?"tcp":"udp")<<"\n";if(rdpt)text<<rdpt->sample()<<"\n";text<<"TREND fps="<<s.fps<<" buffer="<<s.jitter_buffer_ms<<"ms decode="<<s.decode_ms<<"ms input_p50="<<percentile(inputs,.5)<<" input_p95="<<percentile(inputs,.95)<<"\n";
 text<<"DROP core_latest_frame_replaced="<<dropped<<" receiver_deadline_drop="<<(peers.at(id)->deadline?peers.at(id)->deadline->dropped.load():0)<<" receiver_waiting_key_drop="<<(peers.at(id)->deadline?peers.at(id)->deadline->waiting_key_dropped.load():0)<<" receiver_capture_missing_drop="<<(peers.at(id)->deadline?peers.at(id)->deadline->capture_missing_dropped.load():0)<<" receiver_capture_time_present="<<(peers.at(id)->deadline?peers.at(id)->deadline->capture_time_present.load():0)<<" receiver_capture_time_missing="<<(peers.at(id)->deadline?peers.at(id)->deadline->capture_time_missing.load():0)<<" receiver_receive_deadline_drop="<<(peers.at(id)->deadline?peers.at(id)->deadline->packet_deadline_dropped.load():0)<<" receiver_receive_time_missing="<<(peers.at(id)->deadline?peers.at(id)->deadline->receive_time_missing.load():0)<<" source=explicit_counters renderer_drop=unknown\n";text<<"jitter_buffer_target_ms="<<buffer_target_ms<<" jitter_buffer_minimum_ms="<<buffer_minimum_ms<<" nack_count="<<nack_count<<" pli_count="<<pli_count<<" fir_count="<<fir_count<<" playout_min_ms=0 playout_max_ms=20\n";for(auto& e:events)text<<e<<'\n';diagnostics=text.str();s.path=bytes(path);s.diagnostics=bytes(diagnostics);if(cb.on_stats)cb.on_stats(cb.user,&s);
 }
 void tick(){if(!started||state==RPV_FAILED)return;const auto t=now();
 if(!rdpt&&rdpt_channel_created&&!rdpt_ever_active&&rdpt_channel_at&&!open(rdpt_channel)&&t-rdpt_channel_at>10000){give_up_rdpt("channel");return;}
 if(rdpt){rdpt->tick();if(rdpt->stopped())finish_rdpt();}else if(!rdpt_fallback_active.load()&&rdpt_channel_created&&t>=rdpt_retry_at)start_rdpt();/* also covers a channel that opened before its observer */if(state==RPV_FAILED)return;
 const auto action=handover_action();
 if(action==viewer_rdpt::Handover::prepare)request_rdpt_fallback("client_stall");
 else if(action==viewer_rdpt::Handover::cancel)cancel_handover();
 if(state==RPV_FAILED)return;
 if(rdpt_fallback_active.load())request_rdpt_fallback_media();
 if(rdpt_fallback_active.load()&&rdpt_fallback_deadline&&t>=rdpt_fallback_deadline&&!rdpt_fallback_frame_seen.load()){if(rdpt&&rdpt->active()&&!rdpt->suspect()){cancel_handover();return;}if(rdpt_fallback_staged.exchange(false)&&!send_handover("rdpt-fallback cancel"))return;give_up_rdpt("fallback_timeout");return;}
 {const bool fallback_waiting=rdpt_fallback_active.load()&&!rdpt_fallback_frame_seen.load();const bool want=fallback_waiting||(rdpt?(rdpt->suspect()||((rdpt_ever_active||rdpt->ever_active())&&!rdpt->active())):(rdpt_ever_active&&!rdpt_fallback_active.load()));/* brief outage or rebuilding: say so, keep the last picture */if(want!=rdpt_recovering){rdpt_recovering=want;if(want)notify(RPV_RECOVERING,"抗丢包线路恢复中…");else if(welcomed&&!lost_at)notify(RPV_CONNECTED);}}
 if(answer_at&&t-answer_at>=500&&!has_request("answer"))request("answer");if(state==RPV_CONNECTING&&t-connect_at>30000)fail("连接超时，请确认远端正在共享且没有其他连接");if(t>=next_ping&&epoch){std::vector<uint8_t> p;rp::put(p,t,8);if(send(rp::Type::ping,p)){pings[t]=t;while(pings.size()>48)pings.erase(pings.begin());}next_ping=t+1000;}
 if(signal_created&&!backup)start_backup();if(backup&&!open(input_backup)&&t-backup_at>10000){retire(backup);backup=0;input_backup=signal_backup=pointer_backup=nullptr;next_backup=t+10000;event("BACKUP_TIMEOUT");}
 if(pending&&t-pending_at>15000)media_failed("timeout");
 if(lost_at){/* A crowded cell stalls for seconds and recovers: cellular rides out 15 s before giving up. */if(t-lost_at>(open(input_backup)?60000:(network_mode=="cellular"?15000:3000)))fail("网络连接已断开");else if(open(input_backup)&&!pending&&t-pending_at>=1000)start_media("tcp");}
 if(!primary_sent&&t-connect_at>=6000)gathered(primary,true);
 if(backup&&peers.contains(backup)&&!backup_sent&&(open(signal)||open(signal_backup)))gathered(backup,t-backup_at>=8000);
 if(pending&&!pending_sent&&(open(signal)||open(signal_backup)))gathered(pending,t-pending_at>=6000);
 if(t>=next_stats&&peers.contains(active_video.load())){int id=active_video.load();auto live=lifetime;auto observer=webrtc::make_ref_counted<Stats>([this,live,id](const auto& r){if(live->load()&&!closed)stats(r,id);});peers[id]->pc->GetStats(observer.get());next_stats=t+1000;}
 if(t>=next_ice&&!has_request("viewer-info"))request("viewer-info");
 }
 void close(){if(closed)return;stop_rdpt("close",true);release();notify(RPV_CLOSED,"会话已结束");closed=true;active_video=0;for(auto& watched:channels){watched.dc->UnregisterObserver();watched.dc->Close();}channels.clear();for(auto& [id,p]:peers){p->close();}peers.clear();input=input_backup=pointer=pointer_backup=signal=signal_backup=clip=nullptr;requests.clear();}
 void shutdown(){clock_stop=true;if(clock.joinable())clock.join();if(signaling&&signal_started){signaling->BlockingCall([this]{close();lifetime->store(false);});}else lifetime->store(false);{std::lock_guard lock(frame_mutex);if(latest){rpv_frame_release(latest);latest=nullptr;}}factory=nullptr;adm=nullptr;if(signaling)signaling->Stop();if(worker)worker->Stop();if(net)net->Stop();if(mf_started){MFShutdown();mf_started=false;}}
};
extern "C" {
uint32_t rpv_abi_version(){return 1;}
rpv_result rpv_create(const rpv_config* c,rpv_session** out){if(!c||!out||c->struct_size!=sizeof(*c)||c->abi_version!=1||c->callbacks.struct_size!=sizeof(rpv_callbacks))return RPV_INVALID_ARGUMENT;*out=nullptr;try{auto s=std::make_unique<rpv_session>();s->init(*c);*out=s.release();return RPV_OK;}catch(const std::exception& e){if(c->callbacks.on_state){std::string error=e.what();c->callbacks.on_state(c->callbacks.user,RPV_FAILED,bytes(error));}return RPV_MEDIA_FAILED;}}
rpv_result rpv_start(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->start();});return RPV_OK;}
rpv_result rpv_signal_reply(rpv_session* s,uint64_t id,uint32_t status,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto v=copy(b);s->post([s,id,status,v=std::move(v)]{s->reply(id,status,v);});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_send_wire(rpv_session* s,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto raw=copy(b);auto m=rp::decode({reinterpret_cast<const uint8_t*>(raw.data()),raw.size()});if(!m)return RPV_INVALID_ARGUMENT;if(s->view_only)return RPV_INVALID_STATE;auto type=m->type;std::vector<uint8_t> payload(m->payload.begin(),m->payload.end());s->post([s,type,payload=std::move(payload)]{if(!s->send(type,payload))s->event("INPUT_SEND unavailable");});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_send_text(rpv_session* s,rpv_bytes b){if(!s||s->view_only)return RPV_INVALID_STATE;try{auto text=utf16(copy(b));s->post([s,text=std::move(text)]{for(size_t at=0;at<text.size();){size_t end=std::min(at+4096,text.size());if(end<text.size()&&text[end-1]>=0xd8&&text[end-1]<=0xdb)end-=2;if(!s->send(rp::Type::text,{text.begin()+at,text.begin()+end}))throw std::runtime_error("文字发送失败");at=end;}});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_set_clipboard(rpv_session* s,uint8_t enabled,rpv_bytes b){if(!s||s->view_only)return RPV_INVALID_STATE;try{auto value=utf16(copy(b));if(!value.empty()&&!rp::valid_clipboard(value))return RPV_INVALID_ARGUMENT;s->post([s,enabled,value=std::move(value)]{s->clipboard=enabled;if(rpv_session::open(s->clip)){if(!s->clip->Send(webrtc::DataBuffer(enabled?"on":"off")))throw std::runtime_error("剪贴板开关发送失败");if(enabled&&!value.empty()&&!s->clip->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(value.data(),value.size()),true)))throw std::runtime_error("剪贴板发送失败");}});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_set_audio(rpv_session* s,uint8_t enabled){if(!s)return RPV_INVALID_ARGUMENT;s->post([s,enabled]{s->audio_enabled=enabled;s->sync_audio();});return RPV_OK;}
rpv_result rpv_release_held_input(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->release();});return RPV_OK;}
rpv_result rpv_set_quality(rpv_session* s,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto q=copy(b);s->post([s,q]{s->set_quality(q);});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_switch_media(rpv_session* s,rpv_bytes b){if(!s)return RPV_INVALID_ARGUMENT;try{auto mode=copy(b);if(mode!="tcp"&&mode!="udp")return RPV_INVALID_ARGUMENT;s->post([s,mode]{s->start_media(mode);});return RPV_OK;}catch(const std::exception&){return RPV_INVALID_ARGUMENT;}}
rpv_result rpv_reconnect(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->reconnect();});return RPV_OK;}
rpv_result rpv_presented(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->presented++;});return RPV_OK;}
rpv_result rpv_presented_peer(rpv_session* s,uint32_t id){if(!s||!id)return RPV_INVALID_ARGUMENT;const auto at=now();s->post([s,at,id]{s->presented++;if(id!=s->displayed_peer){s->displayed_peer=id;std::cerr<<"VIDEO_RECOVERY peer="<<id<<" stage=displayed steady_ms="<<at<<" source=Slint_AfterRendering\n";}});return RPV_OK;}
uint32_t rpv_frame_peer(const rpv_frame* f){return f?f->peer:0;}
rpv_result rpv_close(rpv_session* s){if(!s)return RPV_INVALID_ARGUMENT;s->post([s]{s->close();});return RPV_OK;}
void rpv_destroy(rpv_session* s){delete s;}
void rpv_frame_retain(rpv_frame* f){if(f)f->references++;}void rpv_frame_release(rpv_frame* f){if(f&&!--f->references)delete f;}
rpv_result rpv_frame_describe(const rpv_frame* f,rpv_frame_info* out){if(!f||!out||out->struct_size!=sizeof(*out))return RPV_INVALID_ARGUMENT;*out={};out->struct_size=sizeof(*out);out->width=f->width;out->height=f->height;out->timestamp_us=f->timestamp;out->format=RPV_RGBA8;out->storage=RPV_CPU_PLANES;out->planes[0]=f->rgba.data();out->strides[0]=f->width*4;return RPV_OK;}
}
