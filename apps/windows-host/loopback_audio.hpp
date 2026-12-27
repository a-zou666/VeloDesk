#pragma once
#include "api/audio/audio_device.h"
#include "rtc_base/time_utils.h"
#include "virtual_mic.hpp"
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wtsapi32.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <timeapi.h>
#include <vector>

// Recording uses process loopback when available and selected active render
// endpoints as a fallback. No microphone is opened.
class LoopbackAudio : public webrtc::AudioDeviceModule {
 public:
  explicit LoopbackAudio(bool synthetic):synthetic_(synthetic){}
  ~LoopbackAudio()override{StopRecording();StopPlayout();}
  int32_t ActiveAudioLayer(AudioLayer* layer)const override{*layer=kDummyAudio;return 0;}
  int32_t RegisterAudioCallback(webrtc::AudioTransport* callback)override{
    std::lock_guard registration_lock(callback_registration_mutex_);
    std::unique_lock lock(callback_mutex_);
    callback_=nullptr;
    callback_cv_.wait(lock,[this]{return recording_callbacks_in_flight_==0;});
    callback_=callback;
    new_recording_callback_=true;
    return 0;
  }
  int32_t Init()override{initialized_=true;return 0;}
  int32_t Terminate()override{StopRecording();StopPlayout();initialized_=false;return 0;}
  bool Initialized()const override{return initialized_;}
  int16_t PlayoutDevices()override{return 1;}
  int16_t RecordingDevices()override{return 1;}
  int32_t PlayoutDeviceName(uint16_t,char* name,char* guid)override{strcpy_s(name,webrtc::kAdmMaxDeviceNameSize,"No local playback");guid[0]=0;return 0;}
  int32_t RecordingDeviceName(uint16_t,char* name,char* guid)override{strcpy_s(name,webrtc::kAdmMaxDeviceNameSize,"System output");guid[0]=0;return 0;}
  int32_t SetPlayoutDevice(uint16_t)override{return 0;}
  int32_t SetPlayoutDevice(WindowsDeviceType)override{return 0;}
  int32_t SetRecordingDevice(uint16_t)override{return 0;}
  int32_t SetRecordingDevice(WindowsDeviceType)override{return 0;}
  int32_t PlayoutIsAvailable(bool* v)override{*v=true;return 0;}
  int32_t RecordingIsAvailable(bool* v)override{*v=true;return 0;}
  int32_t InitPlayout()override{play_initialized_=true;return 0;}
  int32_t InitRecording()override{record_initialized_=true;return 0;}
  bool PlayoutIsInitialized()const override{return play_initialized_;}
  bool RecordingIsInitialized()const override{return record_initialized_;}
  int32_t StartPlayout()override{if(playing_.exchange(true))return 0;if(!synthetic_)play_thread_=std::thread([this]{play_run();});return 0;}
  int32_t StopPlayout()override{playing_=false;if(play_thread_.joinable())play_thread_.join();return 0;}
  bool Playing()const override{return playing_;}
  int32_t StartRecording()override{
    std::lock_guard lock(recording_mutex_);
    if(recording_.exchange(true))return 0;
    thread_=std::thread([this]{run();});
    return 0;
  }
  int32_t StopRecording()override{
    std::lock_guard lock(recording_mutex_);
    recording_=false;
    if(thread_.joinable())thread_.join();
    return 0;
  }
  bool Recording()const override{return recording_;}
  int32_t InitSpeaker()override{return 0;}
  bool SpeakerIsInitialized()const override{return true;}
  int32_t InitMicrophone()override{return 0;}
  bool MicrophoneIsInitialized()const override{return true;}
  int32_t SpeakerVolumeIsAvailable(bool* v)override{*v=false;return 0;}
  int32_t MicrophoneVolumeIsAvailable(bool* v)override{*v=false;return 0;}
  int32_t SetSpeakerVolume(uint32_t)override{return -1;}
  int32_t SetMicrophoneVolume(uint32_t)override{return -1;}
  int32_t SpeakerVolume(uint32_t* v)const override{*v=255;return 0;}
  int32_t MicrophoneVolume(uint32_t* v)const override{*v=255;return 0;}
  int32_t MaxSpeakerVolume(uint32_t* v)const override{*v=255;return 0;}
  int32_t MinSpeakerVolume(uint32_t* v)const override{*v=0;return 0;}
  int32_t MaxMicrophoneVolume(uint32_t* v)const override{*v=255;return 0;}
  int32_t MinMicrophoneVolume(uint32_t* v)const override{*v=0;return 0;}
  int32_t SpeakerMuteIsAvailable(bool* v)override{*v=false;return 0;}
  int32_t MicrophoneMuteIsAvailable(bool* v)override{*v=false;return 0;}
  int32_t SetSpeakerMute(bool)override{return -1;}
  int32_t SetMicrophoneMute(bool)override{return -1;}
  int32_t SpeakerMute(bool* v)const override{*v=false;return 0;}
  int32_t MicrophoneMute(bool* v)const override{*v=false;return 0;}
  int32_t StereoPlayoutIsAvailable(bool* v)const override{*v=true;return 0;}
  int32_t StereoRecordingIsAvailable(bool* v)const override{*v=true;return 0;}
  int32_t SetStereoPlayout(bool)override{return 0;}
  int32_t SetStereoRecording(bool enabled)override{stereo_=enabled;return 0;}
  int32_t StereoPlayout(bool* v)const override{*v=true;return 0;}
  int32_t StereoRecording(bool* v)const override{*v=stereo_;return 0;}
  int32_t PlayoutDelay(uint16_t* v)const override{*v=0;return 0;}
  bool BuiltInAECIsAvailable()const override{return false;}
  bool BuiltInAGCIsAvailable()const override{return false;}
  bool BuiltInNSIsAvailable()const override{return false;}
  int32_t EnableBuiltInAEC(bool)override{return -1;}
  int32_t EnableBuiltInAGC(bool)override{return -1;}
  int32_t EnableBuiltInNS(bool)override{return -1;}

  class ProcessLoopbackHandler
      : public Microsoft::WRL::RuntimeClass<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
            Microsoft::WRL::FtmBase,
            IActivateAudioInterfaceCompletionHandler> {
   public:
    ~ProcessLoopbackHandler() override { if (done_) CloseHandle(done_); }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* operation) override {
      if (operation) {
        HRESULT activate_hr = E_FAIL;
        Microsoft::WRL::ComPtr<IUnknown> iface;
        if (SUCCEEDED(operation->GetActivateResult(&activate_hr, &iface)) && SUCCEEDED(activate_hr) && iface) {
          hr_ = iface.As(&client_);
        } else {
          hr_ = FAILED(activate_hr) ? activate_hr : E_FAIL;
        }
      }
      if (done_) SetEvent(done_);
      return S_OK;
    }
    HANDLE done_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT hr_ = E_FAIL;
    Microsoft::WRL::ComPtr<IAudioClient> client_;
  };

  // Captures all host audio except rdpplus-host.exe itself, pre-endpoint volume/mute (Win 10 2004+).
  static Microsoft::WRL::ComPtr<IAudioClient> open_process_loopback() {
    return activate_process_loopback(nullptr);
  }
  struct PreDtxMonitor {
    static constexpr unsigned kProbeAfterSilentFrames=150; // 1.5s at 10ms/frame
    static constexpr unsigned kAlternativeRetryFrames=500; // retry an alternative every 5s
    static constexpr int16_t kSignalThreshold=8;

    uint64_t packets=0;
    uint64_t silent_packets=0;
    int16_t peak=0;
    unsigned quiet_frames=0;
    unsigned alternative_retry_frames=0;
    bool probing=false;

    void reset_window(){
      quiet_frames=0;
      alternative_retry_frames=0;
      probing=false;
    }
    void observe_packet(bool silent_flag,int16_t packet_peak){
      ++packets;
      if(silent_flag)++silent_packets;
      if(packet_peak>peak)peak=packet_peak;
    }
    void observe_frame(int16_t frame_peak_val){
      if(frame_peak_val>kSignalThreshold){
        quiet_frames=0;
        alternative_retry_frames=0;
        return;
      }
      ++quiet_frames;
    }
    bool should_start_probe()const{
      return !probing&&quiet_frames>=kProbeAfterSilentFrames;
    }
    void begin_probe(){
      probing=true;
      alternative_retry_frames=0;
    }
    bool observe_probe(int16_t probe_peak,int16_t primary_peak){
      if(!probing)return false;
      if(primary_peak>kSignalThreshold){probing=false;return false;}
      return probe_peak>kSignalThreshold;
    }
    bool should_retry_alternative(){
      if(!probing)return false;
      return ++alternative_retry_frames>=kAlternativeRetryFrames;
    }
    void cancel_probe(){probing=false;alternative_retry_frames=0;}
  };
  static std::wstring device_id(IMMDevice* device){
    if(!device)return {};
    LPWSTR id=nullptr;std::wstring result;
    if(SUCCEEDED(device->GetId(&id))&&id){result=id;CoTaskMemFree(id);}
    return result;
  }
  static std::wstring virtual_mic_injection_id(IMMDeviceEnumerator* enumerator){
    if(!enumerator)return {};
    Microsoft::WRL::ComPtr<IMMDeviceCollection> coll;
    if(FAILED(enumerator->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,&coll)))return {};
    const wchar_t* configured=_wgetenv(L"RDPPLUS_VIRTUAL_MIC");
    const std::wstring custom=configured?configured:L"";
    std::wstring fallback;
    UINT count=0;coll->GetCount(&count);
    for(UINT i=0;i<count;++i){
      Microsoft::WRL::ComPtr<IMMDevice> candidate;if(FAILED(coll->Item(i,&candidate)))continue;
      const std::wstring name=device_friendly_name(candidate.Get());
      if(!rdpplus::host::is_virtual_mic_name(name,custom))continue;
      const std::wstring lower=rdpplus::host::fold_lower(name);
      const std::wstring id=device_id(candidate.Get());
      if(id.empty())continue;
      if(!custom.empty()||lower.find(L"cable input")!=std::wstring::npos)return id;
      if(fallback.empty())fallback=id;
    }
    return fallback;
  }
 private:
  template<class T>using Com=Microsoft::WRL::ComPtr<T>;
  static Com<IAudioClient> activate_process_loopback(const std::atomic<bool>* recording) {
#ifdef VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    auto handler = Microsoft::WRL::Make<ProcessLoopbackHandler>();
    if (!handler || !handler->done_) return {};
    Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    const HRESULT hr = ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, handler.Get(), &op);
    if (FAILED(hr)) return {};
    // A stop during activation should not have to join a three-second wait.
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
      if (recording && !recording->load()) return {};
      const DWORD wait = WaitForSingleObject(handler->done_, recording ? 10 : 3000);
      if (wait == WAIT_OBJECT_0) break;
      if (wait != WAIT_TIMEOUT || std::chrono::steady_clock::now() >= limit) return {};
    }
    if (FAILED(handler->hr_)) return {};
    return handler->client_;
#else
    return {};
#endif
  }
  static std::wstring device_friendly_name(IMMDevice* device){
    if(!device)return {};
    Com<IPropertyStore> props;
    if(FAILED(device->OpenPropertyStore(STGM_READ,&props)))return {};
    PROPVARIANT var;PropVariantInit(&var);
    static constexpr PROPERTYKEY kName={{0xa45c254e,0xdf1c,0x4efd,{0x80,0x20,0x67,0xd1,0x46,0xa8,0x50,0xe0}},14};
    std::wstring name;
    if(SUCCEEDED(props->GetValue(kName,&var))&&var.vt==VT_LPWSTR&&var.pwszVal)name=var.pwszVal;
    PropVariantClear(&var);
    return name;
  }
  static bool is_endpoint_audible(IMMDevice* device){
    if(!device)return false;
    Com<IAudioEndpointVolume> vol;
    if(FAILED(device->Activate(__uuidof(IAudioEndpointVolume),CLSCTX_ALL,nullptr,reinterpret_cast<void**>(vol.GetAddressOf())))||!vol)return true;
    BOOL muted=FALSE;float level=1.0f;
    if(SUCCEEDED(vol->GetMute(&muted))&&muted)return false;
    if(SUCCEEDED(vol->GetMasterVolumeLevelScalar(&level))&&level<=0.01f)return false;
    return true;
  }
  static Com<IMMDevice> pick_real_render_device(IMMDeviceEnumerator* enumerator,bool& logged_skip,const std::vector<std::wstring>& avoid_ids={}){
    if(!enumerator)return {};
    const std::wstring injection_id=virtual_mic_injection_id(enumerator);
    Com<IMMDevice> def_dev;
    enumerator->GetDefaultAudioEndpoint(eRender,eConsole,&def_dev);
    const std::wstring def_id=device_id(def_dev.Get());
    const std::wstring def_name=device_friendly_name(def_dev.Get());
    const bool default_excluded=!def_id.empty()&&
      ((def_id==injection_id)||rdpplus::host::is_virtual_audio_device(def_name)||
       (std::find(avoid_ids.begin(),avoid_ids.end(),def_id)!=avoid_ids.end()));
    Com<IMMDeviceCollection> coll;
    std::vector<rdpplus::host::RenderCandidate> candidates;
    std::vector<Com<IMMDevice>> devices;
    if(SUCCEEDED(enumerator->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,&coll))){
      UINT count=0;coll->GetCount(&count);
      for(UINT i=0;i<count;++i){
        Com<IMMDevice> cand;if(FAILED(coll->Item(i,&cand)))continue;
        const std::wstring id=device_id(cand.Get());
        const std::wstring name=device_friendly_name(cand.Get());
        if(id.empty())continue;
        candidates.push_back({id,name,!def_id.empty()&&id==def_id,is_endpoint_audible(cand.Get())});
        devices.push_back(std::move(cand));
      }
    }
    Com<IMMDevice> chosen;
    const int idx=rdpplus::host::select_render_candidate(candidates,avoid_ids,injection_id);
    if(idx>=0&&size_t(idx)<devices.size())chosen=devices[size_t(idx)];
    if(!chosen&&!default_excluded&&def_dev&&def_id!=injection_id&&!rdpplus::host::is_virtual_audio_device(def_name)&&
       std::find(avoid_ids.begin(),avoid_ids.end(),def_id)==avoid_ids.end())chosen=def_dev;
    if(default_excluded&&!logged_skip){
      logged_skip=true;
      std::cout<<"LOOPBACK_AUDIO skipped_virtual_default fallback="
               <<rdpplus::host::wide_to_utf8(device_friendly_name(chosen.Get()))<<'\n';
    }
    return chosen;
  }
  struct SessionUserImpersonation {
    HANDLE token = nullptr;
    bool impersonated = false;
    SessionUserImpersonation() {
      DWORD session_id = 0;
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id) || session_id == 0) return;
      if (!WTSQueryUserToken(session_id, &token) || !token) return;
      if (ImpersonateLoggedOnUser(token)) {
        impersonated = true;
        std::cout << "LOOPBACK_AUDIO impersonated_user=1 session=" << session_id << '\n';
      } else {
        CloseHandle(token);
        token = nullptr;
      }
    }
    ~SessionUserImpersonation() {
      if (impersonated) RevertToSelf();
      if (token) CloseHandle(token);
    }
  };
  // One ADM callback is 10 ms at 48 kHz, interleaved L/R before any downmix.
  using CaptureFrame=std::array<int16_t,960>;
  static int dtx_threshold(){
    const auto setting=[](const char* name,int fallback,int maximum){
      const char* value=std::getenv(name);
      if(!value)return fallback;
      const auto end=value+std::strlen(value);
      int number=0;
      const auto result=std::from_chars(value,end,number);
      if(result.ec==std::errc{}&&result.ptr==end&&number>=0&&number<=maximum)return number;
      std::cerr<<"LOOPBACK_AUDIO invalid_setting="<<name<<" default="<<fallback<<'\n';
      return fallback;
    };
    if(!setting("RDPPLUS_AUDIO_DTX",1,1))return -1;
    return setting("RDPPLUS_AUDIO_DTX_THRESHOLD",8,32767); // PCM16 peak, 0 = digital silence only.
  }
  struct SilenceGate {
    static constexpr unsigned kHangoverFrames=500/10;
    const int threshold;
    unsigned quiet_frames=0;
    bool half_packet=false;

    void reset(){
      quiet_frames=0;
      half_packet=false;
    }
    bool quiet(const CaptureFrame& frame)const{
      // Short-circuit on either channel, including a single -32768 sample.
      return threshold>=0&&std::none_of(frame.begin(),frame.end(),[this](int sample){
        return sample > threshold || sample < -threshold;
      });
    }
    bool idle()const{
      // Finish the usual 20 ms Opus packet before pausing. Never strand a
      // 10 ms block in the encoder across a potentially long capture gap.
      return quiet_frames>=kHangoverFrames&&!half_packet;
    }
    bool forward(bool silent){
      if(!silent)quiet_frames=0;
      else if(idle())return false;
      else ++quiet_frames;
      half_packet=!half_packet;
      return true;
    }
  };

  // Keep the existing 100 ms backlog limit without allocating deque blocks
  // for every WASAPI packet, even when the endpoint sends only silence.
  struct CaptureQueue {
    static constexpr size_t kBlock=std::tuple_size_v<CaptureFrame>;
    std::array<int16_t,10*kBlock> samples;
    size_t size=0;
    void clear(){size=0;}
    void discard(size_t count){
      size-=count;
      if(size)std::memmove(samples.data(),samples.data()+count,size*sizeof(int16_t));
    }
    void append(const int16_t* pcm,size_t count){
      if(size+count>samples.size()){
        // On overflow keep the newest 20 ms, as in the original capture loop.
        if(count>=2*kBlock){
          if(pcm)pcm+=count-2*kBlock;
          count=2*kBlock;
          clear();
        }else discard(size+count-2*kBlock);
      }
      if(pcm)std::copy_n(pcm,count,samples.data()+size);
      else std::fill_n(samples.data()+size,count,0);
      size+=count;
    }
    void read(CaptureFrame& out){
      const size_t count=std::min(size,out.size());
      std::copy_n(samples.data(),count,out.data());
      std::fill(out.begin()+count,out.end(),0);
      discard(count);
    }
  };
  static std::string hr_hex(HRESULT hr){
    char buf[16];
    std::snprintf(buf,sizeof(buf),"0x%08lX",static_cast<unsigned long>(hr));
    return buf;
  }
  static int16_t frame_peak(const CaptureFrame& frame){
    int peak=0;
    for(int sample:frame){
      const int mag=sample<0?-sample:sample;
      if(mag>peak)peak=mag;
    }
    return int16_t(std::min(peak,32767));
  }
  void deliver(const CaptureFrame& stereo,SilenceGate& gate){
    const bool silent=gate.quiet(stereo);
    webrtc::AudioTransport* callback=nullptr;
    {
      std::lock_guard lock(callback_mutex_);
      callback=callback_;
      if(!callback)return;
      if(new_recording_callback_){
        gate.reset();
        new_recording_callback_=false;
      }
      if(!gate.forward(silent))return;
      ++recording_callbacks_in_flight_;
    }
    // Timestamp the first sample on WebRTC's clock. Never replay skipped
    // blocks or change the ADM sample count to represent elapsed silence.
    const int64_t capture_ns=webrtc::TimeNanos()-10000000;
    uint32_t level=0;
    if(stereo_)callback->RecordedDataIsAvailable(stereo.data(),480,4,2,48000,10,0,0,false,level,capture_ns);
    else{
      std::array<int16_t,480> mono;
      for(size_t i=0;i<480;++i)mono[i]=(int(stereo[i*2])+stereo[i*2+1])/2;
      callback->RecordedDataIsAvailable(mono.data(),480,2,1,48000,10,0,0,false,level,capture_ns);
    }
    {
      std::lock_guard lock(callback_mutex_);
      if(--recording_callbacks_in_flight_==0)callback_cv_.notify_all();
    }
  }
  static bool open_process_loopback_stream(const std::atomic<bool>* recording,Com<IAudioClient>& out_client,Com<IAudioCaptureClient>& out_capture){
    out_client.Reset();out_capture.Reset();
    const DWORD flags=AUDCLNT_STREAMFLAGS_LOOPBACK|AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM|AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    WAVEFORMATEX format{WAVE_FORMAT_PCM,2,48000,192000,4,16,0};
    for(REFERENCE_TIME duration:{REFERENCE_TIME(0),REFERENCE_TIME(1000000)}){
      if(recording&&!*recording)return false;
      Com<IAudioClient> proc_client=activate_process_loopback(recording);
      if(!proc_client){
        std::cout<<"LOOPBACK_AUDIO process_loopback_activate_failed duration="<<long long(duration)<<'\n';
        return false;
      }
      HRESULT status=proc_client->Initialize(AUDCLNT_SHAREMODE_SHARED,flags,duration,0,&format,nullptr);
      if(FAILED(status)){
        std::cout<<"LOOPBACK_AUDIO process_loopback_init_failed duration="<<long long(duration)<<" hr="<<hr_hex(status)<<'\n';
        continue;
      }
      Com<IAudioCaptureClient> proc_capture;
      status=proc_client->GetService(IID_PPV_ARGS(&proc_capture));
      if(FAILED(status)||!proc_capture){
        std::cout<<"LOOPBACK_AUDIO process_loopback_service_failed hr="<<hr_hex(status)<<'\n';
        return false;
      }
      status=proc_client->Start();
      if(FAILED(status)){
        std::cout<<"LOOPBACK_AUDIO process_loopback_start_failed hr="<<hr_hex(status)<<'\n';
        return false;
      }
      out_client=std::move(proc_client);
      out_capture=std::move(proc_capture);
      return true;
    }
    return false;
  }
  static bool open_render_endpoint_stream(IMMDevice* device,Com<IAudioClient>& out_client,Com<IAudioCaptureClient>& out_capture,bool log_muted){
    out_client.Reset();out_capture.Reset();
    if(!device)return false;
    HRESULT status=device->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,reinterpret_cast<void**>(out_client.GetAddressOf()));
    if(FAILED(status)||!out_client){
      std::cout<<"LOOPBACK_AUDIO endpoint_activate_failed hr="<<hr_hex(status)<<'\n';
      return false;
    }
    WAVEFORMATEX format{WAVE_FORMAT_PCM,2,48000,192000,4,16,0};
    status=out_client->Initialize(AUDCLNT_SHAREMODE_SHARED,AUDCLNT_STREAMFLAGS_LOOPBACK|AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM|AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,1000000,0,&format,nullptr);
    if(FAILED(status)){
      std::cout<<"LOOPBACK_AUDIO endpoint_init_failed hr="<<hr_hex(status)<<'\n';
      out_client.Reset();return false;
    }
    status=out_client->GetService(IID_PPV_ARGS(&out_capture));
    if(FAILED(status)||!out_capture){
      std::cout<<"LOOPBACK_AUDIO endpoint_service_failed hr="<<hr_hex(status)<<'\n';
      out_client.Reset();return false;
    }
    status=out_client->Start();
    if(FAILED(status)){
      std::cout<<"LOOPBACK_AUDIO endpoint_start_failed hr="<<hr_hex(status)<<'\n';
      out_capture.Reset();out_client.Reset();return false;
    }
    if(log_muted&&!is_endpoint_audible(device)){
      std::cout<<"LOOPBACK_AUDIO warning=endpoint_muted device="<<rdpplus::host::wide_to_utf8(device_friendly_name(device))<<'\n';
    }
    return true;
  }
  void run(){
    struct Timer{Timer(){timeBeginPeriod(1);}~Timer(){timeEndPeriod(1);}} timer;
    // When running as SYSTEM inside an interactive session, impersonate the
    // logged-in user before creating WASAPI/MMDevice objects so audio endpoints
    // and process loopback observe the user's audio session.
    SessionUserImpersonation impersonation;
    const HRESULT com=synthetic_?E_FAIL:CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    Com<IMMDeviceEnumerator> enumerator;Com<IAudioClient> client;Com<IAudioCaptureClient> capture;std::wstring endpoint;
    Com<IAudioClient> probe_client;Com<IAudioCaptureClient> probe_capture;std::wstring probe_endpoint,probe_device_name;
    std::vector<std::wstring> probed_ids;
    CaptureQueue probe_pending;
    auto close_probe=[&]{
      if(probe_client)probe_client->Stop();
      probe_capture.Reset();probe_client.Reset();probe_endpoint.clear();probe_device_name.clear();
    };
    int enum_retry_check=0;
    if(!synthetic_){
      const HRESULT hr=CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&enumerator));
      if(FAILED(hr))std::cout<<"LOOPBACK_AUDIO enumerator_init_failed hr="<<hr_hex(hr)<<'\n';
    }
    SilenceGate gate{synthetic_?-1:dtx_threshold()};
    CaptureQueue pending;
    PreDtxMonitor monitor;
    int check=0;uint64_t sample=0;auto deadline=std::chrono::steady_clock::now();
    bool logged_skip=false,using_process_loopback=false,logged_process_loopback=false,logged_active_signal=false;
    unsigned process_read_failures=0;
    auto process_retry_after=std::chrono::steady_clock::time_point{};
    auto probe_retry_at=std::chrono::steady_clock::time_point{};
    auto open_endpoint=[&](const std::vector<std::wstring>& avoid_ids){
      if(!enumerator)return false;
      Com<IMMDevice> device=pick_real_render_device(enumerator.Get(),logged_skip,avoid_ids);
      const std::wstring current=device_id(device.Get());
      if(!device||current.empty())return false;
      if(client&&capture&&endpoint==current)return true;
      if(client)client->Stop();capture.Reset();client.Reset();pending.clear();endpoint=current;
      if(!open_render_endpoint_stream(device.Get(),client,capture,true)){
        endpoint.clear();
        return false;
      }
      std::cout<<"LOOPBACK_AUDIO mode=render_endpoint device="<<rdpplus::host::wide_to_utf8(device_friendly_name(device.Get()))<<'\n';
      using_process_loopback=false;
      logged_active_signal=false;
      probed_ids.clear();
      return true;
    };
    auto start_probe=[&](){
      if(!enumerator)return false;
      std::vector<std::wstring> avoid=probed_ids;
      if(!using_process_loopback&&!endpoint.empty()&&
         std::find(avoid.begin(),avoid.end(),endpoint)==avoid.end()){
        avoid.push_back(endpoint);
      }
      Com<IMMDevice> device=pick_real_render_device(enumerator.Get(),logged_skip,avoid);
      if(!device&&!probed_ids.empty()){
        // All candidate endpoints have been tried in this round; wrap around.
        probed_ids.clear();
        avoid.clear();
        if(!using_process_loopback&&!endpoint.empty())avoid.push_back(endpoint);
        device=pick_real_render_device(enumerator.Get(),logged_skip,avoid);
      }
      const std::wstring current=device_id(device.Get());
      if(!device||current.empty()||!open_render_endpoint_stream(device.Get(),probe_client,probe_capture,false))return false;
      if(std::find(probed_ids.begin(),probed_ids.end(),current)==probed_ids.end())probed_ids.push_back(current);
      probe_endpoint=current;
      probe_device_name=device_friendly_name(device.Get());
      std::cout<<"LOOPBACK_AUDIO probe_start device="<<rdpplus::host::wide_to_utf8(probe_device_name)<<'\n';
      probe_pending.clear();
      monitor.begin_probe();
      probe_retry_at=std::chrono::steady_clock::now()+std::chrono::seconds(5);
      return true;
    };
    auto retry_process_when_silent=[&]{
      if(using_process_loopback||!capture||process_retry_after==std::chrono::steady_clock::time_point{}||
         std::chrono::steady_clock::now()<process_retry_after||monitor.quiet_frames<PreDtxMonitor::kProbeAfterSilentFrames)return;
      Com<IAudioClient> process_client;Com<IAudioCaptureClient> process_capture;
      if(!open_process_loopback_stream(&recording_,process_client,process_capture)){
        process_retry_after=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        return;
      }
      close_probe();probe_pending.clear();
      if(client)client->Stop();
      client=std::move(process_client);capture=std::move(process_capture);endpoint.clear();using_process_loopback=true;
      logged_active_signal=false;probed_ids.clear();
      process_read_failures=0;process_retry_after={};monitor.reset_window();
      std::cout<<"LOOPBACK_AUDIO mode=process_loopback retry=1 exclude_pid="<<GetCurrentProcessId()<<'\n';
    };
    while(recording_){
      CaptureFrame frame;
      if(synthetic_){for(int i=0;i<480;++i){auto value=int16_t(std::sin(double(sample++)*6.283185307179586*440/48000)*6000);frame[i*2]=frame[i*2+1]=value;}}
      else{
        if(!enumerator&&enum_retry_check++%200==0){
          const HRESULT hr=CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&enumerator));
          if(FAILED(hr))std::cout<<"LOOPBACK_AUDIO enumerator_retry_failed hr="<<hr_hex(hr)<<'\n';
        }
        const auto current_time=std::chrono::steady_clock::now();
        if(!using_process_loopback&&check++%100==0){
          if(!capture&&current_time>=process_retry_after){
            if(open_process_loopback_stream(&recording_,client,capture)){
              pending.clear();endpoint.clear();
              using_process_loopback=true;
              logged_active_signal=false;probed_ids.clear();
              process_read_failures=0;process_retry_after={};
              monitor.reset_window();
              if(!logged_process_loopback){
                logged_process_loopback=true;
                std::cout<<"LOOPBACK_AUDIO mode=process_loopback exclude_pid="<<GetCurrentProcessId()<<'\n';
              }
            }else{
              process_retry_after=current_time+std::chrono::seconds(1);
            }
          }
          if(!using_process_loopback&&!capture)open_endpoint({});
        }
        if(capture){UINT32 count=0;HRESULT status=capture->GetNextPacketSize(&count);
          while(recording_&&SUCCEEDED(status)&&count){BYTE* bytes=nullptr;UINT32 frames=0;DWORD flags=0;
            status=capture->GetBuffer(&bytes,&frames,&flags,nullptr,nullptr);
            if(FAILED(status)||status==AUDCLNT_S_BUFFER_EMPTY||!frames)break;
            const bool silent_flag=(flags&AUDCLNT_BUFFERFLAGS_SILENT)!=0;
            const auto pcm=silent_flag?nullptr:reinterpret_cast<const int16_t*>(bytes);
            int16_t pkt_peak=0;
            if(pcm){
              const size_t n=size_t(frames)*2;
              for(size_t i=0;i<n;++i){const int mag=pcm[i]<0?-int(pcm[i]):int(pcm[i]);if(mag>pkt_peak)pkt_peak=int16_t(std::min(mag,32767));}
            }
            monitor.observe_packet(silent_flag,pkt_peak);
            pending.append(pcm,size_t(frames)*2);
            status=capture->ReleaseBuffer(frames);
            if(FAILED(status))break;
            if(using_process_loopback)process_read_failures=0;
            status=capture->GetNextPacketSize(&count);
          }
          if(FAILED(status)){
            const bool process_source=using_process_loopback;
            if(process_source){
              ++process_read_failures;
              process_retry_after=std::chrono::steady_clock::now()+std::chrono::seconds(30);
            }
            std::cout<<"LOOPBACK_AUDIO capture_error mode="<<(process_source?"process_loopback":"render_endpoint")
                     <<" hr="<<hr_hex(status)<<" consecutive_failures="<<(process_source?process_read_failures:0)<<'\n';
            if(client)client->Stop();capture.Reset();client.Reset();pending.clear();using_process_loopback=false;
            close_probe();probe_pending.clear();monitor.cancel_probe();check=0;
            if(process_source)open_endpoint({});
          }
        }
        // A delayed WASAPI poll may return silence and an onset together.
        // In DTX consume only the quiet prefix, never delay the first sound.
        do{pending.read(frame);}while(pending.size&&gate.idle()&&gate.quiet(frame));
        const int16_t primary_peak=frame_peak(frame);
        if(!logged_active_signal&&primary_peak>PreDtxMonitor::kSignalThreshold){
          logged_active_signal=true;
          std::cout<<"LOOPBACK_AUDIO active_signal mode="<<(using_process_loopback?"process_loopback":"render_endpoint")
                   <<" peak="<<primary_peak<<'\n';
        }
        monitor.observe_frame(primary_peak);
        retry_process_when_silent();
        if(primary_peak>PreDtxMonitor::kSignalThreshold&&monitor.probing){
          close_probe();probe_pending.clear();monitor.cancel_probe();
        }else if(monitor.should_start_probe()&&enumerator){
          if(!start_probe())monitor.quiet_frames=0;
        }
        if(monitor.probing&&probe_capture){
          int16_t probe_peak=0;UINT32 count=0;HRESULT status=probe_capture->GetNextPacketSize(&count);
          while(recording_&&SUCCEEDED(status)&&count){BYTE* bytes=nullptr;UINT32 frames=0;DWORD flags=0;
            status=probe_capture->GetBuffer(&bytes,&frames,&flags,nullptr,nullptr);
            if(FAILED(status)||status==AUDCLNT_S_BUFFER_EMPTY||!frames)break;
            const auto pcm=(flags&AUDCLNT_BUFFERFLAGS_SILENT)==0&&bytes?reinterpret_cast<const int16_t*>(bytes):nullptr;
            probe_pending.append(pcm,size_t(frames)*2);
            if(pcm){
              const size_t n=size_t(frames)*2;
              for(size_t i=0;i<n;++i){const int mag=pcm[i]<0?-int(pcm[i]):int(pcm[i]);if(mag>probe_peak)probe_peak=int16_t(std::min(mag,32767));}
            }
            status=probe_capture->ReleaseBuffer(frames);
            if(FAILED(status))break;
            status=probe_capture->GetNextPacketSize(&count);
          }
          if(FAILED(status)){
            std::cout<<"LOOPBACK_AUDIO probe_error hr="<<hr_hex(status)<<'\n';
            close_probe();probe_pending.clear();monitor.cancel_probe();
          }else if(primary_peak>PreDtxMonitor::kSignalThreshold){
            close_probe();probe_pending.clear();monitor.cancel_probe();
          }else if(monitor.observe_probe(probe_peak,primary_peak)){
            std::cout<<"LOOPBACK_AUDIO fallback=render_endpoint reason=silent_process_loopback device="<<rdpplus::host::wide_to_utf8(probe_device_name)<<" peak="<<probe_peak<<'\n';
            if(client)client->Stop();
            client=std::move(probe_client);
            capture=std::move(probe_capture);
            endpoint=std::move(probe_endpoint);
            probe_device_name.clear();
            pending.clear();pending.append(probe_pending.samples.data(),probe_pending.size);probe_pending.clear();
            using_process_loopback=false;
            logged_active_signal=true;
            probed_ids.clear();
            process_retry_after=std::chrono::steady_clock::now()+std::chrono::seconds(30);
            monitor.reset_window();
          }else if(monitor.should_retry_alternative()&&std::chrono::steady_clock::now()>=probe_retry_at){
            close_probe();probe_pending.clear();monitor.cancel_probe();
            if(!start_probe())monitor.quiet_frames=0;
          }
        }
      }
      if(!recording_)break;
      deliver(frame,gate);
      deadline+=std::chrono::milliseconds(10);auto now=std::chrono::steady_clock::now();if(deadline<now)deadline=now;std::this_thread::sleep_until(deadline);
    }
    close_probe();
    if(client)client->Stop();capture.Reset();client.Reset();enumerator.Reset();if(SUCCEEDED(com))CoUninitialize();
  }
  void play_run(){
    struct Timer{Timer(){timeBeginPeriod(1);}~Timer(){timeEndPeriod(1);}} timer;
    const HRESULT com=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    rdpplus::host::VirtualMicSink sink;
    std::array<int16_t,960> pcm{};
    auto deadline=std::chrono::steady_clock::now();
    while(playing_){
      size_t n_samples=0;
      {
        std::lock_guard lock(callback_mutex_);
        if(callback_){
          int64_t elapsed=0,ntp=0;
          callback_->NeedMorePlayData(480,4,2,48000,pcm.data(),n_samples,&elapsed,&ntp);
        }
      }
      if(n_samples>0)sink.write_pcm(pcm.data(),std::min<size_t>(n_samples,480),2);
      deadline+=std::chrono::milliseconds(10);
      auto now=std::chrono::steady_clock::now();
      if(deadline<now)deadline=now;
      std::this_thread::sleep_until(deadline);
    }
    sink.close();
    if(SUCCEEDED(com))CoUninitialize();
  }
  bool synthetic_,initialized_=false,play_initialized_=false,record_initialized_=false;
  std::atomic<bool> playing_{false},recording_{false},stereo_{true};
  std::thread thread_,play_thread_;
  std::mutex recording_mutex_;
  std::mutex callback_registration_mutex_;
  std::mutex callback_mutex_;
  std::condition_variable callback_cv_;
  size_t recording_callbacks_in_flight_=0;
  bool new_recording_callback_=false;
  webrtc::AudioTransport* callback_=nullptr;
};
