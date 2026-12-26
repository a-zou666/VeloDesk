#pragma once
#include "api/audio/audio_device.h"
#include "rtc_base/time_utils.h"
#include "virtual_mic.hpp"
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <timeapi.h>

// The only recording source is the default render endpoint (WASAPI loopback).
// No microphone is opened, including on endpoint or format failures.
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
  static Com<IMMDevice> pick_real_render_device(IMMDeviceEnumerator* enumerator,bool& logged_skip){
    Com<IMMDevice> def_dev;
    if(SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender,eConsole,&def_dev))){
      const std::wstring def_name=device_friendly_name(def_dev.Get());
      const bool vbcable=rdpplus::host::is_virtual_audio_device(def_name)||rdpplus::host::is_virtual_mic_name(def_name);
      const bool voicemeeter=rdpplus::host::is_voicemeeter_device(def_name);
      if(!vbcable&&!voicemeeter)return def_dev;
      Com<IMMDeviceCollection> coll;
      Com<IMMDevice> chosen,audible;std::wstring chosen_name,audible_name;
      if(SUCCEEDED(enumerator->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,&coll))){
        UINT count=0;coll->GetCount(&count);
        for(UINT i=0;i<count;++i){
          Com<IMMDevice> cand;if(FAILED(coll->Item(i,&cand)))continue;
          const std::wstring name=device_friendly_name(cand.Get());
          if(!rdpplus::host::is_virtual_audio_device(name)&&!rdpplus::host::is_virtual_mic_name(name)&&!rdpplus::host::is_voicemeeter_device(name)){
            if(!chosen){chosen=cand;chosen_name=name;}
            if(is_endpoint_audible(cand.Get())){audible=cand;audible_name=name;break;}
          }
        }
      }
      if(audible){chosen=audible;chosen_name=audible_name;}
      if(!logged_skip){
        logged_skip=true;
        std::cout<<"LOOPBACK_AUDIO skipped_virtual_default="<<rdpplus::host::wide_to_utf8(def_name)
                 <<" fallback="<<(chosen_name.empty()?(voicemeeter?"voicemeeter":"none"):rdpplus::host::wide_to_utf8(chosen_name))<<'\n';
      }
      return vbcable?chosen:(chosen?chosen:def_dev);
    }
    return {};
  }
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
  void run(){
    struct Timer{Timer(){timeBeginPeriod(1);}~Timer(){timeEndPeriod(1);}} timer;
    const HRESULT com=synthetic_?E_FAIL:CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    Com<IMMDeviceEnumerator> enumerator;Com<IAudioClient> client;Com<IAudioCaptureClient> capture;std::wstring endpoint;
    if(!synthetic_)CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&enumerator));
    SilenceGate gate{synthetic_?-1:dtx_threshold()};
    CaptureQueue pending;
    int check=0;uint64_t sample=0;auto deadline=std::chrono::steady_clock::now();
    bool logged_skip=false,using_process_loopback=false,logged_process_loopback=false;
    while(recording_){
      CaptureFrame frame;
      if(synthetic_){for(int i=0;i<480;++i){auto value=int16_t(std::sin(double(sample++)*6.283185307179586*440/48000)*6000);frame[i*2]=frame[i*2+1]=value;}}
      else{
        if(!using_process_loopback&&check++%100==0){
          if(!capture){
            Com<IAudioClient> proc_client=activate_process_loopback(&recording_);
            if(!recording_)break;
            if(proc_client){
              WAVEFORMATEX format{WAVE_FORMAT_PCM,2,48000,192000,4,16,0};
              const DWORD flags=AUDCLNT_STREAMFLAGS_LOOPBACK|AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM|AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
              HRESULT status=proc_client->Initialize(AUDCLNT_SHAREMODE_SHARED,flags,0,0,&format,nullptr);
              if(FAILED(status))status=proc_client->Initialize(AUDCLNT_SHAREMODE_SHARED,flags,1000000,0,&format,nullptr);
              Com<IAudioCaptureClient> proc_capture;
              if(SUCCEEDED(status)&&SUCCEEDED(proc_client->GetService(IID_PPV_ARGS(&proc_capture)))&&SUCCEEDED(proc_client->Start())){
                client=std::move(proc_client);
                capture=std::move(proc_capture);
                pending.clear();endpoint.clear();
                using_process_loopback=true;
                if(!logged_process_loopback){
                  logged_process_loopback=true;
                  std::cout<<"LOOPBACK_AUDIO mode=process_loopback exclude_pid="<<GetCurrentProcessId()<<'\n';
                }
              }
            }
          }
          if(!using_process_loopback&&enumerator){
            Com<IMMDevice> device=pick_real_render_device(enumerator.Get(),logged_skip);
            LPWSTR id=nullptr;std::wstring current;
            if(device&&SUCCEEDED(device->GetId(&id))){current=id;CoTaskMemFree(id);}
            if((!device&&client)||(!current.empty()&&(!client||endpoint!=current))){
              if(client)client->Stop();capture.Reset();client.Reset();pending.clear();endpoint=current;
              if(device&&SUCCEEDED(device->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,reinterpret_cast<void**>(client.GetAddressOf())))){
                WAVEFORMATEX format{WAVE_FORMAT_PCM,2,48000,192000,4,16,0};
                HRESULT status=client->Initialize(AUDCLNT_SHAREMODE_SHARED,AUDCLNT_STREAMFLAGS_LOOPBACK|AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM|AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,1000000,0,&format,nullptr);
                if(FAILED(status)||FAILED(client->GetService(IID_PPV_ARGS(&capture)))||FAILED(client->Start())){capture.Reset();client.Reset();}
                else if(!is_endpoint_audible(device.Get())){
                  std::cout<<"LOOPBACK_AUDIO warning=endpoint_muted device="<<rdpplus::host::wide_to_utf8(device_friendly_name(device.Get()))<<'\n';
                }
              }
            }
          }
        }
        if(capture){UINT32 count=0;HRESULT status=capture->GetNextPacketSize(&count);
          while(recording_&&SUCCEEDED(status)&&count){BYTE* bytes=nullptr;UINT32 frames=0;DWORD flags=0;
            status=capture->GetBuffer(&bytes,&frames,&flags,nullptr,nullptr);
            if(FAILED(status)||status==AUDCLNT_S_BUFFER_EMPTY||!frames)break;
            const auto pcm=(flags&AUDCLNT_BUFFERFLAGS_SILENT)?nullptr:reinterpret_cast<const int16_t*>(bytes);
            pending.append(pcm,size_t(frames)*2);
            status=capture->ReleaseBuffer(frames);
            if(FAILED(status))break;
            status=capture->GetNextPacketSize(&count);
          }
          if(FAILED(status)){if(client)client->Stop();capture.Reset();client.Reset();pending.clear();using_process_loopback=false;check=0;}
        }
        // A delayed WASAPI poll may return silence and an onset together.
        // In DTX consume only the quiet prefix, never delay the first sound.
        do{pending.read(frame);}while(pending.size&&gate.idle()&&gate.quiet(frame));
      }
      if(!recording_)break;
      deliver(frame,gate);
      deadline+=std::chrono::milliseconds(10);auto now=std::chrono::steady_clock::now();if(deadline<now)deadline=now;std::this_thread::sleep_until(deadline);
    }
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
