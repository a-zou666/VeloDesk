#pragma once
#include "../../deps/nvcodec/nvEncodeAPI.h"
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "api/video_codecs/sdp_video_format.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include <d3d11.h>
#include <cmath>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include "gpu_capture.hpp"
#include "rdpplus/keyframe_gate.hpp"
#include <atomic>
#include <algorithm>
#include <array>
#include <deque>
#include <utility>

// Highest frame rate the current send rate carries at readable detail. When
// congestion control cuts the rate, capture slows to it so text stays sharp
// instead of every frame of a full-rate stream blurring.
inline std::atomic<int> network_fps{240};
// The send rate congestion control last allowed; the capture side steps its size down on a sustained low rate.
inline std::atomic<uint32_t> network_bps{0};
// Ceiling from the active media path (rdpplus/path_policy.hpp): a relayed path is held at
// 60 FPS / 10 Mbps so a burst on the server hop does not fill the relay queue. 0 bps = no cap.
inline std::atomic<int> path_fps{240};
inline std::atomic<uint32_t> path_bps{0};
// Minimum spacing between receiver-requested IDRs, widened with RTT by the host.
inline std::atomic<int64_t> keyframe_gap_us{rdpplus::KeyframeGate::min_gap_us};
inline int readable_fps(uint32_t bps,int width,int height){
  constexpr double bits_per_pixel=0.028;constexpr int floor_fps=12;
  return std::clamp(int(bps/(bits_per_pixel*std::max(1,width*height))),floor_fps,240);
}

class NvEncoder : public webrtc::VideoEncoder {
 public:
  explicit NvEncoder(std::unique_ptr<webrtc::VideoEncoder> fallback,bool enable_rfi=false):fallback_(std::move(fallback)),enable_rfi_(enable_rfi){}
  ~NvEncoder()override{Release();}
  static bool available(){NvEncoder probe(nullptr);return probe.open();}
  static bool hevc_available(){NvEncoder probe(nullptr);if(!probe.open())return false;NV_ENC_PRESET_CONFIG p{NV_ENC_PRESET_CONFIG_VER};p.presetCfg.version=NV_ENC_CONFIG_VER;return probe.api_.nvEncGetEncodePresetConfigEx(probe.encoder_,NV_ENC_CODEC_HEVC_GUID,NV_ENC_PRESET_P1_GUID,NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,&p)==NV_ENC_SUCCESS;}
  void set_hevc_enabled(bool enabled){hevc_enabled_=enabled;}
  bool is_hevc()const{return hevc_active_;}
  void set_gdr_enabled(bool enabled){gdr_enabled_=enabled;}
  bool gdr_supported()const{return gdr_supported_;}
  bool last_frame_gdr()const{return last_frame_gdr_;}
  void set_temporal_t1_enabled(bool enabled){temporal_t1_enabled_=enabled;}
  bool last_frame_droppable()const{return last_frame_droppable_;}
  bool temporal_t1_supported()const{return temporal_t1_supported_;}
  uint64_t t1_requested()const{return t1_requested_;}
  uint64_t t1_confirmed()const{return t1_confirmed_;}
  int InitEncode(const webrtc::VideoCodec* codec,const Settings& settings)override{
    Release();codec_=*codec;settings_=settings;network_fps=240;int result=initialize();
    if(result!=0&&fallback_){Release();software_=true;std::cerr<<"NVENC unavailable; software H264 fallback\n";return fallback_->InitEncode(codec,settings);}
    return result;
  }
  int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback)override{callback_=callback;if(fallback_)fallback_->RegisterEncodeCompleteCallback(callback);return 0;}
  int32_t Release()override{
    if(encoder_){for(auto& r:registrations_)api_.nvEncUnregisterResource(encoder_,r.handle);registrations_.clear();if(input_)api_.nvEncDestroyInputBuffer(encoder_,input_);if(output_)api_.nvEncDestroyBitstreamBuffer(encoder_,output_);api_.nvEncDestroyEncoder(encoder_);}
    input_=nullptr;output_=nullptr;encoder_=nullptr;device_.Reset();gpu_=nullptr;if(library_)FreeLibrary(library_);library_=nullptr;
    if(fallback_&&software_)fallback_->Release();software_=false;first_=true;hevc_active_=false;hevc_init_failed_=false;encoded_frames_=0;t1_requested_=t1_confirmed_=0;last_frame_gdr_=last_frame_droppable_=false;gdr_supported_=temporal_t1_supported_=false;refs_.clear();ltr_slots_={};pending_use_ltr_slot_=-1;last_marked_ltr_slot_=-1;frames_since_ltr_=0;ltr_enabled_=false;has_acked_=false;last_acked_frame_=0;last_encode_ts_=0;ref_seq_=0;keyframes_gate_.reset();return 0;
  }
  void observe_ack(uint32_t ack_frame){
    last_acked_frame_.store(ack_frame);
    has_acked_.store(true);
  }
  void set_publish_network_stats(bool enabled) { publish_network_stats_ = enabled; }
  void tag_encoded_frame(uint32_t frame_id,bool key){
    if(!enable_rfi_)return;
    if(key){refs_.clear();ltr_slots_={};pending_use_ltr_slot_=-1;frames_since_ltr_=0;}
    refs_.push_back({frame_id,last_encode_ts_});
    while(refs_.size()>64)refs_.pop_front();
    if(last_marked_ltr_slot_>=0&&last_marked_ltr_slot_<2){
      ltr_slots_[size_t(last_marked_ltr_slot_)]={true,frame_id,last_encode_ts_};
      last_marked_ltr_slot_=-1;
    }
  }
  bool invalidate_refs_after(uint32_t last_good_frame_id){
    if(!enable_rfi_||!encoder_||software_||!api_.nvEncInvalidateRefFrames)return false;
    {
      std::lock_guard lock(gpu_->mutex);
      for(auto& s:ltr_slots_){
        if(s.valid&&s.frame_id>last_good_frame_id){
          const NVENCSTATUS st=api_.nvEncInvalidateRefFrames(encoder_,s.ts);
          if(st!=NV_ENC_SUCCESS&&st!=NV_ENC_ERR_INVALID_PARAM)return false;
          s={};
        }
      }
    }
    const size_t short_refs=(ltr_enabled_&&dpb_refs_>2)?size_t(dpb_refs_-2):size_t(dpb_refs_);
    auto is_confirmed_ltr_ts=[&](uint64_t ts){
      for(const auto& s:ltr_slots_)if(s.valid&&s.frame_id<=last_good_frame_id&&s.ts==ts)return true;
      return false;
    };
    auto it=std::find_if(refs_.begin(),refs_.end(),[&](const auto& p){return p.first==last_good_frame_id;});
    if(it!=refs_.end()){
      const size_t idx=size_t(it-refs_.begin());
      const size_t after=refs_.size()-1-idx;
      if(after>0&&after<short_refs){
        std::lock_guard lock(gpu_->mutex);
        for(size_t i=idx+1;i<refs_.size();++i){
          if(is_confirmed_ltr_ts(refs_[i].second))continue;
          const NVENCSTATUS st=api_.nvEncInvalidateRefFrames(encoder_,refs_[i].second);
          if(st!=NV_ENC_SUCCESS&&st!=NV_ENC_ERR_INVALID_PARAM)return false;
        }
        refs_.erase(refs_.begin()+ptrdiff_t(idx+1),refs_.end());
        return true;
      }
    }
    if(ltr_enabled_){
      int best_slot=-1;
      for(int s=0;s<2;++s){
        if(ltr_slots_[size_t(s)].valid&&ltr_slots_[size_t(s)].frame_id<=last_good_frame_id){
          if(best_slot<0||ltr_slots_[size_t(s)].frame_id>ltr_slots_[size_t(best_slot)].frame_id)best_slot=s;
        }
      }
      if(best_slot>=0){
        const uint32_t ltr_fid=ltr_slots_[size_t(best_slot)].frame_id;
        {
          std::lock_guard lock(gpu_->mutex);
          const size_t start=refs_.size()>dpb_refs_?refs_.size()-dpb_refs_:0;
          for(size_t i=start;i<refs_.size();++i){
            if(refs_[i].first>ltr_fid&&refs_[i].second!=ltr_slots_[size_t(best_slot)].ts){
              const NVENCSTATUS st=api_.nvEncInvalidateRefFrames(encoder_,refs_[i].second);
              if(st!=NV_ENC_SUCCESS&&st!=NV_ENC_ERR_INVALID_PARAM)return false;
            }
          }
        }
        pending_use_ltr_slot_=best_slot;
        while(!refs_.empty()&&refs_.back().first>ltr_fid)refs_.pop_back();
        return true;
      }
    }
    return false;
  }
  int32_t Encode(const webrtc::VideoFrame& frame,const std::vector<webrtc::VideoFrameType>* types)override{
    if(software_)return fallback_->Encode(frame,types);
    if(!encoder_||!callback_)return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if(paused_)return WEBRTC_VIDEO_CODEC_OK;
    auto buffer=frame.video_frame_buffer();const D3DFrame* texture=nullptr;
    // Only the GPU capture source produces native buffers in this process.
    if(buffer->type()==webrtc::VideoFrameBuffer::Type::kNative){
      auto candidate=static_cast<const D3DFrame*>(buffer.get());
      if(candidate->magic==D3DFrame::kMagic&&candidate->gpu()==gpu_&&candidate->width()==codec_.width&&candidate->height()==codec_.height)texture=candidate;
    }
    webrtc::scoped_refptr<webrtc::I420BufferInterface> image;
    if(!texture){image=buffer->ToI420();if(!image||image->width()!=codec_.width||image->height()!=codec_.height)return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;}
    const bool requested=types&&std::find(types->begin(),types->end(),webrtc::VideoFrameType::kVideoFrameKey)!=types->end();
    // RdptHost rate-limits client key requests on its own and only forces IDRs on init or queue flush.
    const bool key=enable_rfi_?(first_||requested):keyframes_gate_.want(webrtc::TimeMicros(),requested,first_,keyframe_gap_us.load());
    const uint64_t pic_ts=enable_rfi_?(++ref_seq_):uint64_t(frame.rtp_timestamp());
    last_encode_ts_=pic_ts;
    NV_ENC_PIC_PARAMS pic{NV_ENC_PIC_PARAMS_VER};pic.inputWidth=codec_.width;pic.inputHeight=codec_.height;pic.outputBitstream=output_;pic.pictureStruct=NV_ENC_PIC_STRUCT_FRAME;pic.inputTimeStamp=pic_ts;pic.encodePicFlags=key?(NV_ENC_PIC_FLAG_FORCEIDR|NV_ENC_PIC_FLAG_OUTPUT_SPSPPS):0;
    last_frame_gdr_=!key&&gdr_supported_&&gdr_enabled_&&((encoded_frames_%180u)<30u);
    last_frame_droppable_=false;
    bool t1_requested=false;
    if(!key&&temporal_t1_enabled_&&temporal_t1_supported_&&!last_frame_gdr_&&!ltr_enabled_&&pending_use_ltr_slot_<0&&(encoded_frames_%2u)==1u){
      pic.pictureType=NV_ENC_PIC_TYPE_NONREF_P;
      t1_requested=true;
      ++t1_requested_;
      // With enablePTD==1, NVENC chooses picture type internally; wait to confirm bits.pictureType.
      if(!init_.enablePTD)last_frame_droppable_=true;
    }
    last_marked_ltr_slot_=-1;
    if(key){pending_use_ltr_slot_=-1;frames_since_ltr_=0;}
    else if(ltr_enabled_){
      if(pending_use_ltr_slot_>=0){
        if(hevc_active_){pic.codecPicParams.hevcPicParams.ltrUseFrames=1;pic.codecPicParams.hevcPicParams.ltrUseFrameBitmap=1u<<pending_use_ltr_slot_;pic.codecPicParams.hevcPicParams.ltrUsageMode=0;}
        else{pic.codecPicParams.h264PicParams.ltrUseFrames=1;pic.codecPicParams.h264PicParams.ltrUseFrameBitmap=1u<<pending_use_ltr_slot_;pic.codecPicParams.h264PicParams.ltrUsageMode=0;}
        pending_use_ltr_slot_=-1;
      }else if(!ltr_slots_[0].valid||frames_since_ltr_>=8){
        int slot=!ltr_slots_[0].valid?0:(!ltr_slots_[1].valid?1:-1);
        if(slot<0){
          const bool ack_ok=has_acked_.load();const uint32_t acked=last_acked_frame_.load();
          const bool c0=ack_ok&&ltr_slots_[0].frame_id<=acked;
          const bool c1=ack_ok&&ltr_slots_[1].frame_id<=acked;
          if(c0&&!c1)slot=1;
          else if(!c0&&c1)slot=0;
          else slot=ltr_slots_[0].frame_id<=ltr_slots_[1].frame_id?0:1;
        }
        if(hevc_active_){pic.codecPicParams.hevcPicParams.ltrMarkFrame=1;pic.codecPicParams.hevcPicParams.ltrMarkFrameIdx=uint32_t(slot);}
        else{pic.codecPicParams.h264PicParams.ltrMarkFrame=1;pic.codecPicParams.h264PicParams.ltrMarkFrameIdx=uint32_t(slot);}
        last_marked_ltr_slot_=slot;
        frames_since_ltr_=0;
      }else{
        ++frames_since_ltr_;
      }
    }
    NV_ENC_INPUT_PTR mapped=nullptr;
    {
      std::lock_guard lock(gpu_->mutex);
      if(texture){
        auto registered=register_texture(*texture);if(!registered)return WEBRTC_VIDEO_CODEC_ERROR;
        NV_ENC_MAP_INPUT_RESOURCE map{NV_ENC_MAP_INPUT_RESOURCE_VER};map.registeredResource=registered;
        if(api_.nvEncMapInputResource(encoder_,&map)!=NV_ENC_SUCCESS)return WEBRTC_VIDEO_CODEC_ERROR;
        mapped=map.mappedResource;pic.inputBuffer=mapped;pic.bufferFmt=map.mappedBufferFmt;
      }else{
        NV_ENC_LOCK_INPUT_BUFFER input{NV_ENC_LOCK_INPUT_BUFFER_VER};input.inputBuffer=input_;
        if(api_.nvEncLockInputBuffer(encoder_,&input)!=NV_ENC_SUCCESS)return WEBRTC_VIDEO_CODEC_ERROR;
        auto y=static_cast<uint8_t*>(input.bufferDataPtr),uv=y+input.pitch*codec_.height;
        libyuv::I420ToNV12(image->DataY(),image->StrideY(),image->DataU(),image->StrideU(),image->DataV(),image->StrideV(),y,input.pitch,uv,input.pitch,codec_.width,codec_.height);
        api_.nvEncUnlockInputBuffer(encoder_,input_);pic.inputBuffer=input_;pic.bufferFmt=NV_ENC_BUFFER_FORMAT_NV12;
      }
      NVENCSTATUS encode_status=api_.nvEncEncodePicture(encoder_,&pic);
      if(encode_status==NV_ENC_ERR_INVALID_PARAM&&pic.pictureType==NV_ENC_PIC_TYPE_NONREF_P){temporal_t1_supported_=false;t1_requested=false;pic.pictureType=NV_ENC_PIC_TYPE_P;last_frame_droppable_=false;encode_status=api_.nvEncEncodePicture(encoder_,&pic);}
      if(encode_status!=NV_ENC_SUCCESS){if(mapped)api_.nvEncUnmapInputResource(encoder_,mapped);return WEBRTC_VIDEO_CODEC_ERROR;}
    }
    auto unmap=[&]{if(mapped){std::lock_guard lock(gpu_->mutex);api_.nvEncUnmapInputResource(encoder_,mapped);}};
    NV_ENC_LOCK_BITSTREAM bits{NV_ENC_LOCK_BITSTREAM_VER};bits.outputBitstream=output_;
    if(api_.nvEncLockBitstream(encoder_,&bits)!=NV_ENC_SUCCESS){unmap();return WEBRTC_VIDEO_CODEC_ERROR;}
    webrtc::EncodedImage encoded;encoded.SetEncodedData(webrtc::EncodedImageBuffer::Create(static_cast<uint8_t*>(bits.bitstreamBufferPtr),bits.bitstreamSizeInBytes));
    encoded._encodedWidth=codec_.width;encoded._encodedHeight=codec_.height;encoded.SetRtpTimestamp(frame.rtp_timestamp());encoded.capture_time_ms_=frame.timestamp_us()/1000;encoded.ntp_time_ms_=frame.ntp_time_ms();encoded.rotation_=frame.rotation();
    // Remote desktop frames should be presented promptly after decoding.
    encoded.SetPlayoutDelay(webrtc::VideoPlayoutDelay(webrtc::TimeDelta::Zero(),webrtc::TimeDelta::Millis(20)));
    bool idr=bits.pictureType==NV_ENC_PIC_TYPE_IDR;
    if(idr||bits.pictureType==NV_ENC_PIC_TYPE_INTRA_REFRESH){
      last_frame_droppable_=false;
      if(idr)last_frame_gdr_=false;
    }else if(t1_requested){
      // Verify output bits.pictureType before marking a frame droppable (required when enablePTD==1).
      last_frame_droppable_=!last_frame_gdr_&&(bits.pictureType==NV_ENC_PIC_TYPE_NONREF_P);
      if(last_frame_droppable_)++t1_confirmed_;
    }else{
      last_frame_droppable_=false;
    }
    encoded._frameType=idr?webrtc::VideoFrameType::kVideoFrameKey:webrtc::VideoFrameType::kVideoFrameDelta;encoded.qp_=int(bits.frameAvgQP);
    api_.nvEncUnlockBitstream(encoder_,output_);unmap();first_=false;
    record(frame.timestamp_us(),texture!=nullptr,bits.bitstreamSizeInBytes,idr);++encoded_frames_;
    webrtc::CodecSpecificInfo info{};info.codecType=hevc_active_?webrtc::kVideoCodecH265:webrtc::kVideoCodecH264;if(!hevc_active_){info.codecSpecific.H264.packetization_mode=webrtc::H264PacketizationMode::NonInterleaved;info.codecSpecific.H264.idr_frame=idr;}
    return callback_->OnEncodedImage(encoded,&info).error==webrtc::EncodedImageCallback::Result::OK?0:WEBRTC_VIDEO_CODEC_ERROR;
  }
  void SetRates(const RateControlParameters& rates)override{
    const uint32_t cap_bps=path_bps.load();
    const uint32_t allowed=cap_bps?std::min(rates.bitrate.get_sum_bps(),cap_bps):rates.bitrate.get_sum_bps();
    if(publish_network_stats_&&allowed>0){network_fps=std::min(readable_fps(allowed,codec_.width,codec_.height),path_fps.load());network_bps=allowed;}
    if(software_){fallback_->SetRates(rates);return;}paused_=rates.bitrate.get_sum_bps()==0;if(!encoder_||paused_)return;
    auto bitrate=std::max(uint32_t(100000),allowed);
    // Use the negotiated frame rate so reducing FPS gives each encoded frame
    // its proportional share of the target bitrate.
    auto fps=uint32_t(std::clamp<double>(rates.framerate_fps>0?rates.framerate_fps:double(codec_.maxFramerate),8.0,double(std::max<uint32_t>(8u,codec_.maxFramerate))));
    const auto max_qp=max_qp_for_bitrate(bitrate);
    const uint32_t min_qp=bitrate<1500000?20u:18u;
    const uint32_t vbv_size=vbv_for(bitrate,fps);
    if(config_.rcParams.averageBitRate==bitrate&&init_.frameRateNum==fps&&config_.rcParams.maxQP.qpInterP==max_qp.qpInterP&&config_.rcParams.vbvBufferSize==vbv_size)return;
    auto old=config_;auto oldInit=init_;config_.rcParams.averageBitRate=bitrate;config_.rcParams.maxBitRate=std::max(bitrate,uint32_t(std::min<uint64_t>(50000000ULL,uint64_t(bitrate)*11/10)));config_.rcParams.enableMinQP=1;config_.rcParams.minQP=NV_ENC_QP{min_qp,min_qp,min_qp};config_.rcParams.maxQP=max_qp;config_.rcParams.vbvBufferSize=vbv_size;config_.rcParams.vbvInitialDelay=config_.rcParams.vbvBufferSize;
    init_.frameRateNum=fps;NV_ENC_RECONFIGURE_PARAMS update{NV_ENC_RECONFIGURE_PARAMS_VER};update.reInitEncodeParams=init_;
    if(api_.nvEncReconfigureEncoder(encoder_,&update)!=NV_ENC_SUCCESS){config_=old;init_=oldInit;}
  }
  EncoderInfo GetEncoderInfo()const override{
    if(software_)return fallback_->GetEncoderInfo();EncoderInfo info;info.implementation_name="NVIDIA NVENC H264";info.is_hardware_accelerated=true;info.supports_native_handle=true;info.requested_resolution_alignment=2;info.supports_simulcast=false;info.has_trusted_rate_controller=true;return info;
  }
 private:
  static uint32_t vbv_for(uint32_t bitrate,uint32_t fps){
    const uint32_t vbv_frames_q4=bitrate<1500000?4u:5u; // 1.0x or 1.25x frame budget
    return std::max(12000u,uint32_t(uint64_t(bitrate)*vbv_frames_q4/(4u*std::max(1u,fps))));
  }
  static NV_ENC_QP max_qp_for_bitrate(uint32_t bitrate){
    if(bitrate<1500000)return NV_ENC_QP{46,48,46};
    if(bitrate<3000000)return NV_ENC_QP{40,42,40};
    return NV_ENC_QP{35,37,35};
  }
  // Capture-to-encoded time per 5 s window; the capture timestamp is taken
  // when a desktop frame becomes available, before any conversion. Bitrate
  // fields separate congestion-control cuts from keyframe size spikes.
  void record(int64_t capture_us,bool gpu,size_t bytes,bool key){
    const int64_t now=webrtc::TimeMicros();if(capture_us>0&&now>=capture_us)samples_.push_back(int(now-capture_us));gpu_frames_+=gpu;
    window_bytes_+=bytes;max_frame_=std::max(max_frame_,bytes);keyframes_+=key;min_target_=std::min(min_target_,config_.rcParams.averageBitRate);min_fps_cap_=std::min(min_fps_cap_,network_fps.load());
    if(!window_start_)window_start_=now;if(now-window_start_<5000000||samples_.empty())return;
    std::sort(samples_.begin(),samples_.end());double sum=0;for(int v:samples_)sum+=v;
    auto ms=[](double us){return std::round(us/100)/10;};
    std::cout<<"PIPELINE input="<<(gpu_frames_*2>samples_.size()?"gpu":"cpu")<<" frames="<<samples_.size()<<" capture_to_encoded_ms avg="<<ms(sum/samples_.size())<<" p50="<<ms(samples_[samples_.size()/2])<<" p95="<<ms(samples_[samples_.size()*95/100])<<" max="<<ms(samples_.back())
             <<" target_kbps="<<config_.rcParams.averageBitRate/1000<<" min_target_kbps="<<min_target_/1000<<" out_kbps="<<uint64_t(window_bytes_*8000.0/double(now-window_start_))
             <<" keyframes="<<keyframes_<<" keyframes_deferred="<<keyframes_gate_.deferred()<<" min_fps_cap="<<min_fps_cap_<<" max_frame_kb="<<max_frame_/1024<<" t1_req="<<t1_requested_<<" t1_ok="<<t1_confirmed_<<'\n';
    samples_.clear();gpu_frames_=0;window_start_=now;window_bytes_=0;max_frame_=0;keyframes_=0;min_target_=UINT32_MAX;min_fps_cap_=240;
  }
  NV_ENC_REGISTERED_PTR register_texture(const D3DFrame& frame){
    for(auto& r:registrations_)if(r.id==frame.id())return r.handle;
    if(registrations_.size()>=8){api_.nvEncUnregisterResource(encoder_,registrations_.front().handle);registrations_.erase(registrations_.begin());}
    NV_ENC_REGISTER_RESOURCE resource{NV_ENC_REGISTER_RESOURCE_VER};resource.resourceType=NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;resource.width=frame.width();resource.height=frame.height();resource.pitch=0;
    resource.resourceToRegister=frame.texture();resource.bufferFormat=NV_ENC_BUFFER_FORMAT_NV12;resource.bufferUsage=NV_ENC_INPUT_IMAGE;
    if(api_.nvEncRegisterResource(encoder_,&resource)!=NV_ENC_SUCCESS)return nullptr;
    // Keep the texture alive while NVENC holds a registration for it.
    registrations_.push_back({frame.id(),frame.texture(),resource.registeredResource});return resource.registeredResource;
  }
  bool query_cap(GUID guid,NV_ENC_CAPS cap,int& value){
    if(!encoder_||!api_.nvEncGetEncodeCaps)return false;
    NV_ENC_CAPS_PARAM p{NV_ENC_CAPS_PARAM_VER};p.capsToQuery=cap;value=0;
    return api_.nvEncGetEncodeCaps(encoder_,guid,&p,&value)==NV_ENC_SUCCESS;
  }
  struct Registration{uint64_t id;Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;NV_ENC_REGISTERED_PTR handle;};
  bool open(){
    if(!library_)library_=LoadLibraryExW(L"nvEncodeAPI64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);if(!library_)return false;
    auto create=reinterpret_cast<NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*)>(GetProcAddress(library_,"NvEncodeAPICreateInstance"));
    api_={NV_ENCODE_API_FUNCTION_LIST_VER};if(!create||create(&api_)!=NV_ENC_SUCCESS)return false;
    gpu_=nvidia_gpu();if(!gpu_)return false;device_=gpu_->device;
    if(!device_)return false;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params{NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};params.device=device_.Get();params.deviceType=NV_ENC_DEVICE_TYPE_DIRECTX;params.apiVersion=NVENCAPI_VERSION;
    return api_.nvEncOpenEncodeSessionEx(&params,&encoder_)==NV_ENC_SUCCESS;
  }
  int initialize(){
    if(!open())return WEBRTC_VIDEO_CODEC_ERROR;
    hevc_active_=hevc_enabled_&&!hevc_init_failed_&&hevc_available();
    if(gdr_enabled_&&enable_rfi_)gdr_enabled_=true;
    const GUID codec_guid=hevc_active_?NV_ENC_CODEC_HEVC_GUID:NV_ENC_CODEC_H264_GUID;
    int cap=0;gdr_supported_=query_cap(codec_guid,NV_ENC_CAPS_SUPPORT_INTRA_REFRESH,cap)&&cap!=0;
    int ltr_cap=0;query_cap(codec_guid,NV_ENC_CAPS_NUM_MAX_LTR_FRAMES,ltr_cap);
    NV_ENC_PRESET_CONFIG preset{NV_ENC_PRESET_CONFIG_VER};preset.presetCfg.version=NV_ENC_CONFIG_VER;
    if(api_.nvEncGetEncodePresetConfigEx(encoder_,codec_guid,NV_ENC_PRESET_P1_GUID,NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,&preset)!=NV_ENC_SUCCESS)return WEBRTC_VIDEO_CODEC_ERROR;
    config_=preset.presetCfg;config_.profileGUID=hevc_active_?NV_ENC_HEVC_PROFILE_MAIN_GUID:NV_ENC_H264_PROFILE_HIGH_GUID;config_.gopLength=NVENC_INFINITE_GOPLENGTH;config_.frameIntervalP=1;
    temporal_t1_supported_=config_.frameIntervalP==1&&gdr_supported_;
    config_.rcParams.rateControlMode=NV_ENC_PARAMS_RC_CBR;config_.rcParams.averageBitRate=std::max(100000u,codec_.startBitrate*1000);config_.rcParams.maxBitRate=std::max(config_.rcParams.averageBitRate,uint32_t(std::min<uint64_t>(50000000ULL,uint64_t(config_.rcParams.averageBitRate)*11/10)));
    config_.rcParams.enableLookahead=0;config_.rcParams.zeroReorderDelay=1;config_.rcParams.enableAQ=1;config_.rcParams.aqStrength=6;config_.rcParams.enableMinQP=1;config_.rcParams.minQP=NV_ENC_QP{config_.rcParams.averageBitRate<1500000?20u:18u,config_.rcParams.averageBitRate<1500000?20u:18u,config_.rcParams.averageBitRate<1500000?20u:18u};config_.rcParams.enableMaxQP=1;config_.rcParams.maxQP=max_qp_for_bitrate(config_.rcParams.averageBitRate);config_.rcParams.multiPass=NV_ENC_MULTI_PASS_DISABLED;
    config_.rcParams.vbvBufferSize=vbv_for(config_.rcParams.averageBitRate,codec_.maxFramerate);config_.rcParams.vbvInitialDelay=config_.rcParams.vbvBufferSize;
    const uint32_t mbs=uint32_t(((codec_.width+15)/16)*((codec_.height+15)/16));
    dpb_refs_=enable_rfi_?(mbs>20000?4u:6u):1u;
    if(hevc_active_){
      config_.encodeCodecConfig.hevcConfig.repeatSPSPPS=1;config_.encodeCodecConfig.hevcConfig.idrPeriod=NVENC_INFINITE_GOPLENGTH;config_.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB=dpb_refs_;
      config_.encodeCodecConfig.hevcConfig.enableIntraRefresh=gdr_supported_&&gdr_enabled_?1:0;
      config_.encodeCodecConfig.hevcConfig.intraRefreshPeriod=180;config_.encodeCodecConfig.hevcConfig.intraRefreshCnt=30;
      if(enable_rfi_){config_.encodeCodecConfig.hevcConfig.enableLTR=1;config_.encodeCodecConfig.hevcConfig.ltrTrustMode=0;config_.encodeCodecConfig.hevcConfig.ltrNumFrames=uint32_t(std::clamp(ltr_cap,0,3));}
    }else{
    config_.encodeCodecConfig.h264Config.repeatSPSPPS=1;config_.encodeCodecConfig.h264Config.idrPeriod=NVENC_INFINITE_GOPLENGTH;config_.encodeCodecConfig.h264Config.maxNumRefFrames=dpb_refs_;
    config_.encodeCodecConfig.h264Config.enableIntraRefresh=gdr_supported_&&gdr_enabled_?1:0;config_.encodeCodecConfig.h264Config.intraRefreshPeriod=180;config_.encodeCodecConfig.h264Config.intraRefreshCnt=30;
    if(enable_rfi_){
      config_.encodeCodecConfig.h264Config.enableLTR=1;
      config_.encodeCodecConfig.h264Config.ltrTrustMode=0;
      config_.encodeCodecConfig.h264Config.ltrNumFrames=uint32_t(std::clamp(ltr_cap,0,3));
    }
    }
    init_={NV_ENC_INITIALIZE_PARAMS_VER};init_.encodeGUID=codec_guid;init_.presetGUID=NV_ENC_PRESET_P1_GUID;init_.tuningInfo=NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;init_.encodeWidth=codec_.width;init_.encodeHeight=codec_.height;init_.darWidth=codec_.width;init_.darHeight=codec_.height;init_.maxEncodeWidth=codec_.width;init_.maxEncodeHeight=codec_.height;init_.frameRateNum=codec_.maxFramerate;init_.frameRateDen=1;init_.enablePTD=1;init_.encodeConfig=&config_;
    NVENCSTATUS init_status=api_.nvEncInitializeEncoder(encoder_,&init_);
    if(hevc_active_&&init_status!=NV_ENC_SUCCESS&&enable_rfi_&&config_.encodeCodecConfig.hevcConfig.enableLTR){
      std::cout<<"NVENC HEVC LTR unavailable status="<<int(init_status)<<"; using DPB RFI\n";
      config_.encodeCodecConfig.hevcConfig.enableLTR=0;config_.encodeCodecConfig.hevcConfig.ltrNumFrames=0;
      init_status=api_.nvEncInitializeEncoder(encoder_,&init_);
    }
    if(init_status!=NV_ENC_SUCCESS&&hevc_active_){api_.nvEncDestroyEncoder(encoder_);encoder_=nullptr;hevc_init_failed_=true;hevc_active_=false;return initialize();}
    if(!hevc_active_&&init_status!=NV_ENC_SUCCESS&&enable_rfi_&&config_.encodeCodecConfig.h264Config.enableLTR){
      std::cout<<"NVENC LTR unavailable status="<<int(init_status)<<"; using DPB RFI\n";
      config_.encodeCodecConfig.h264Config.enableLTR=0;config_.encodeCodecConfig.h264Config.ltrNumFrames=0;
      init_status=api_.nvEncInitializeEncoder(encoder_,&init_);
    }
    if(!hevc_active_&&init_status!=NV_ENC_SUCCESS){
      config_.profileGUID=NV_ENC_H264_PROFILE_BASELINE_GUID;
      init_status=api_.nvEncInitializeEncoder(encoder_,&init_);
      if(init_status!=NV_ENC_SUCCESS&&enable_rfi_&&config_.encodeCodecConfig.h264Config.enableLTR){
        std::cout<<"NVENC Baseline LTR unavailable status="<<int(init_status)<<"; using DPB RFI\n";
        config_.encodeCodecConfig.h264Config.enableLTR=0;config_.encodeCodecConfig.h264Config.ltrNumFrames=0;
        init_status=api_.nvEncInitializeEncoder(encoder_,&init_);
      }
    }
    ltr_enabled_=enable_rfi_&&init_status==NV_ENC_SUCCESS&&(hevc_active_?config_.encodeCodecConfig.hevcConfig.enableLTR!=0:config_.encodeCodecConfig.h264Config.enableLTR!=0);
    if(init_status!=NV_ENC_SUCCESS)return WEBRTC_VIDEO_CODEC_ERROR;
    NV_ENC_CREATE_INPUT_BUFFER input{NV_ENC_CREATE_INPUT_BUFFER_VER};input.width=codec_.width;input.height=codec_.height;input.bufferFmt=NV_ENC_BUFFER_FORMAT_NV12;
    if(api_.nvEncCreateInputBuffer(encoder_,&input)!=NV_ENC_SUCCESS)return WEBRTC_VIDEO_CODEC_ERROR;input_=input.inputBuffer;
    NV_ENC_CREATE_BITSTREAM_BUFFER output{NV_ENC_CREATE_BITSTREAM_BUFFER_VER};if(api_.nvEncCreateBitstreamBuffer(encoder_,&output)!=NV_ENC_SUCCESS)return WEBRTC_VIDEO_CODEC_ERROR;output_=output.bitstreamBuffer;
    paused_=false;std::cout<<"ENCODER NVIDIA NVENC H264 "<<codec_.width<<"x"<<codec_.height<<" target="<<codec_.maxFramerate<<'\n';return 0;
  }
  HMODULE library_=nullptr;NV_ENCODE_API_FUNCTION_LIST api_{};void* encoder_=nullptr;NV_ENC_INPUT_PTR input_=nullptr;NV_ENC_OUTPUT_PTR output_=nullptr;
  Microsoft::WRL::ComPtr<ID3D11Device> device_;GpuShared* gpu_=nullptr;std::vector<Registration> registrations_;std::vector<int> samples_;size_t gpu_frames_=0,window_bytes_=0,max_frame_=0,keyframes_=0;uint32_t min_target_=UINT32_MAX;int min_fps_cap_=240;int64_t window_start_=0;rdpplus::KeyframeGate keyframes_gate_;NV_ENC_INITIALIZE_PARAMS init_{};NV_ENC_CONFIG config_{};
  struct LtrSlot{bool valid=false;uint32_t frame_id=0;uint64_t ts=0;};
  webrtc::VideoCodec codec_{};std::optional<Settings> settings_;webrtc::EncodedImageCallback* callback_=nullptr;std::unique_ptr<webrtc::VideoEncoder> fallback_;
  bool software_=false,first_=true,paused_=false,enable_rfi_=false,ltr_enabled_=false,publish_network_stats_=true;
  bool hevc_enabled_=false,hevc_active_=false,hevc_init_failed_=false,gdr_enabled_=true,gdr_supported_=false,last_frame_gdr_=false,temporal_t1_enabled_=false,temporal_t1_supported_=false,last_frame_droppable_=false;
  uint32_t encoded_frames_=0;
  uint64_t t1_requested_=0,t1_confirmed_=0;
  uint32_t dpb_refs_=1,frames_since_ltr_=0;uint64_t ref_seq_=0,last_encode_ts_=0;std::deque<std::pair<uint32_t,uint64_t>> refs_;
  std::array<LtrSlot,2> ltr_slots_{};int pending_use_ltr_slot_=-1,last_marked_ltr_slot_=-1;
  std::atomic<bool> has_acked_{false};std::atomic<uint32_t> last_acked_frame_{0};
};

class HostEncoderFactory : public webrtc::VideoEncoderFactory {
 public:
  HostEncoderFactory():builtin_(webrtc::CreateBuiltinVideoEncoderFactory()),hardware_(NvEncoder::available()){}
  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats()const override{
    auto formats=builtin_->GetSupportedFormats();if(hardware_){
      webrtc::SdpVideoFormat h264("H264",{{"profile-level-id","42e033"},{"level-asymmetry-allowed","1"},{"packetization-mode","1"}});
      formats.insert(formats.begin(),h264);
    }return formats;
  }
  std::unique_ptr<webrtc::VideoEncoder> Create(const webrtc::Environment& env,const webrtc::SdpVideoFormat& format)override{
    auto encoder=builtin_->Create(env,format);
    if(hardware_&&format.name=="H264"&&format.parameters.contains("packetization-mode")&&format.parameters.at("packetization-mode")=="1")return std::make_unique<NvEncoder>(std::move(encoder));
    return encoder;
  }
 private:std::unique_ptr<webrtc::VideoEncoderFactory> builtin_;bool hardware_;
};
