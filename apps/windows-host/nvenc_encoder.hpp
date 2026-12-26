#pragma once
#include "../../deps/nvcodec/nvEncodeAPI.h"
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "api/video_codecs/sdp_video_format.h"
#include "common_video/h264/h264_common.h"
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
#include <span>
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

namespace nvenc_detail {
struct LtrSlot {
  bool valid = false, confirmed = false;
  uint32_t frame_id = 0;
  uint64_t ts = 0;
  bool idr = false;

  void observe_decode(uint32_t decoded) {
    // Feedback samples can skip the IDR itself. Every decoded picture in
    // this GOP requires its IDR, but RFI can bypass an ordinary P picture.
    if (valid && (decoded == frame_id || (idr && int32_t(decoded - frame_id) > 0)))
      confirmed = true;
  }
};

inline int ltr_mark_slot(std::span<const LtrSlot> slots, bool key, bool hevc) {
  if (slots.empty()) return -1;
  // H.264 can mark the IDR itself in slot zero. Keep it through the first
  // feedback round trip, even if several marking intervals elapse.
  if (key) return hevc ? -1 : 0;
  if (slots.size() == 1 && slots.front().idr) return -1;
  auto rank = [](const LtrSlot& slot) {
    // Fill empty slots first, then recycle unconfirmed deltas. Only retire
    // the IDR once a replacement has been confirmed by the decoder.
    const int priority = !slot.valid ? 0 : (slot.confirmed || slot.idr) ? 2 : 1;
    return std::pair{priority, slot.ts};
  };
  const auto it = std::min_element(slots.begin(), slots.end(),
      [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
  return int(it - slots.begin());
}
}  // namespace nvenc_detail

class NvEncoder : public webrtc::VideoEncoder {
 public:
  explicit NvEncoder(std::unique_ptr<webrtc::VideoEncoder> fallback):fallback_(std::move(fallback)){}
  ~NvEncoder()override{Release();}
  static bool available(){NvEncoder probe(nullptr);return probe.open();}
  // Open the actual RDPT session during signaling. Resolution, rate and codec
  // are configured once, after the remote capabilities are known.
  static std::unique_ptr<NvEncoder> prewarm() {
    auto nv = std::make_unique<NvEncoder>(nullptr);
    if (!nv->open()) return {};
    nv->prewarmed_ = true;
    return nv;
  }
  static bool hevc_available(){NvEncoder probe(nullptr);return probe.open() && probe.supports_hevc();}
  bool supports_hevc() const {NV_ENC_PRESET_CONFIG p{NV_ENC_PRESET_CONFIG_VER};p.presetCfg.version=NV_ENC_CONFIG_VER;return encoder_ && api_.nvEncGetEncodePresetConfigEx(encoder_,NV_ENC_CODEC_HEVC_GUID,NV_ENC_PRESET_P1_GUID,NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,&p)==NV_ENC_SUCCESS;}
  void set_hevc_enabled(bool enabled){hevc_enabled_=enabled;}
  bool is_hevc()const{return hevc_active_;}
  bool device_removed() const { return gpu_ && gpu_->removed(); }
  bool device_unavailable() const { return device_unavailable_; }
  void set_gdr_enabled(bool enabled){gdr_enabled_=enabled;}
  bool gdr_supported()const{return gdr_supported_;}
  bool last_frame_gdr()const{return last_frame_gdr_;}
  // Prewarming opens a device before the answer exists. Apply the negotiated
  // reference mode before initializing each encoder, including after a resize.
  void configure_rdpt(bool rfi, bool t1) {
    rdpt_ = true;
    enable_rfi_ = rfi;
    temporal_t1_enabled_ = t1 && !rfi;
  }
  bool last_frame_droppable()const{return last_frame_droppable_;}
  bool temporal_t1_supported()const{return temporal_t1_supported_;}
  uint64_t t1_requested()const{return t1_requested_;}
  uint64_t t1_confirmed()const{return t1_confirmed_;}
  int InitEncode(const webrtc::VideoCodec* codec,const Settings& settings)override{
    if (!prewarmed_) Release();
    prewarmed_ = false;
    codec_=*codec;settings_=settings;network_fps=240;int result=initialize();
    if (result != 0 && fallback_ && device_removed()) {
      Release();
      software_ = true;
      std::cerr << "NVENC device removed, software H264 fallback\n";
      return fallback_->InitEncode(codec, settings);
    }
    return result;
  }
  int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback)override{callback_=callback;if(fallback_)fallback_->RegisterEncodeCompleteCallback(callback);return 0;}
  int32_t Release()override{
    prewarmed_ = device_unavailable_ = false;
    if(encoder_){for(auto& r:registrations_)api_.nvEncUnregisterResource(encoder_,r.handle);registrations_.clear();if(input_)api_.nvEncDestroyInputBuffer(encoder_,input_);if(output_)api_.nvEncDestroyBitstreamBuffer(encoder_,output_);api_.nvEncDestroyEncoder(encoder_);}
    input_=nullptr;output_=nullptr;encoder_=nullptr;device_.Reset();gpu_=nullptr;if(library_)FreeLibrary(library_);library_=nullptr;
    if(fallback_&&software_)fallback_->Release();software_=false;first_=true;hevc_active_=false;hevc_init_failed_=false;encoded_frames_=0;t1_requested_=t1_confirmed_=0;last_frame_gdr_=last_frame_droppable_=false;gdr_supported_=temporal_t1_supported_=false;clear_references();
    ltr_count_ = 0;
    last_encode_ts_ = ref_seq_ = 0;
    keyframes_gate_.reset();
    return 0;
  }

  void observe_ack(uint32_t ack_frame) {
    confirmed_frame_ = ack_frame;
    for (auto& slot : ltr_slots_) slot.observe_decode(ack_frame);
  }

  // Called only for an output accepted by the pacer. Long-term pictures
  // occupy separate DPB slots and must never also be invalidated as short refs.
  void tag_encoded_frame(uint32_t frame_id, bool key) {
    if (!enable_rfi_) return;
    if (key) clear_references();
    if (!last_frame_reference_) return;
    if (last_marked_ltr_slot_ >= 0 && unsigned(last_marked_ltr_slot_) < ltr_count_) {
      ltr_slots_[last_marked_ltr_slot_] = {true, false, frame_id, last_encode_ts_, key};
      frames_since_ltr_ = 0;
    } else {
      refs_.push_back({frame_id, last_encode_ts_});
    }
    const auto occupied = std::count_if(ltr_slots_.begin(), ltr_slots_.end(),
                                        [](const auto& slot) { return slot.valid; });
    while (refs_.size() > dpb_refs_ - occupied) refs_.pop_front();
  }

  bool invalidate_refs_after(uint32_t last_good_frame_id) {
    pending_use_ltr_slot_ = -1;
    if (!enable_rfi_ || !encoder_ || software_ || !api_.nvEncInvalidateRefFrames ||
        !confirmed_frame_ || *confirmed_frame_ != last_good_frame_id) return false;

    // Require a resident, decoder-confirmed anchor. A wall-clock timeout is
    // never evidence that the receiver decoded a marked picture.
    const auto good = std::find_if(refs_.begin(), refs_.end(), [&](const auto& ref) {
      return ref.first == last_good_frame_id;
    });
    uint64_t anchor = good == refs_.end() ? 0 : good->second;
    int use_slot = -1;
    if (!anchor) {
      for (unsigned i = 0; i < ltr_count_; ++i) {
        const auto& slot = ltr_slots_[i];
        if (slot.valid && slot.confirmed && int32_t(last_good_frame_id - slot.frame_id) >= 0 &&
            slot.ts > anchor) {
          anchor = slot.ts;
          use_slot = int(i);
        }
      }
    }
    if (!anchor) return false;

    // Invalidate newest first: invalidating an ancestor may implicitly retire
    // its descendants. Never submit the same picture twice.
    std::vector<uint64_t> invalid;
    for (const auto& ref : refs_) if (ref.second > anchor) invalid.push_back(ref.second);
    for (const auto& slot : ltr_slots_)
      if (slot.valid && slot.ts > anchor) invalid.push_back(slot.ts);
    if (invalid.empty() && use_slot < 0) return false;
    std::sort(invalid.rbegin(), invalid.rend());
    invalid.erase(std::unique(invalid.begin(), invalid.end()), invalid.end());
    {
      std::lock_guard lock(gpu_->mutex);
      for (auto ts : invalid) {
        const auto status = api_.nvEncInvalidateRefFrames(encoder_, ts);
        if (!nv_success(status)) {
          // Partial success cannot be rolled back. Only an IDR can establish
          // a known reference chain again, including after INVALID_PARAM.
          std::cerr << "NVENC invalidation_failed status=" << int(status) << " ts=" << ts << '\n';
          clear_references();
          return false;
        }
      }
    }
    while (!refs_.empty() && refs_.back().second > anchor) refs_.pop_back();
    for (auto& slot : ltr_slots_) if (slot.valid && slot.ts > anchor) slot = {};
    pending_use_ltr_slot_ = use_slot;
    return true;
  }
  int32_t Encode(const webrtc::VideoFrame& frame,const std::vector<webrtc::VideoFrameType>* types)override{
    if(software_)return fallback_->Encode(frame,types);
    if(!encoder_||!callback_)return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if(paused_)return WEBRTC_VIDEO_CODEC_OK;
    auto buffer=frame.video_frame_buffer();const D3DFrame* texture=nullptr;
    // Only the GPU capture source produces native buffers in this process.
    if(buffer->type()==webrtc::VideoFrameBuffer::Type::kNative){
      auto candidate=static_cast<const D3DFrame*>(buffer.get());
      if(candidate->magic==D3DFrame::kMagic&&candidate->gpu()==gpu_.get()&&candidate->width()==codec_.width&&candidate->height()==codec_.height)texture=candidate;
    }
    webrtc::scoped_refptr<webrtc::I420BufferInterface> image;
    if(!texture){image=buffer->ToI420();if(!image||image->width()!=codec_.width||image->height()!=codec_.height)return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;}
    const bool requested=types&&std::find(types->begin(),types->end(),webrtc::VideoFrameType::kVideoFrameKey)!=types->end();
    // RdptHost rate-limits client key requests on its own and only forces IDRs on init or queue flush.
    const bool key=rdpt_?(first_||requested):keyframes_gate_.want(webrtc::TimeMicros(),requested,first_,keyframe_gap_us.load());
    const uint64_t pic_ts=rdpt_?(++ref_seq_):uint64_t(frame.rtp_timestamp());
    last_encode_ts_=pic_ts;
    NV_ENC_PIC_PARAMS pic{NV_ENC_PIC_PARAMS_VER};pic.inputWidth=codec_.width;pic.inputHeight=codec_.height;pic.outputBitstream=output_;pic.pictureStruct=NV_ENC_PIC_STRUCT_FRAME;pic.inputTimeStamp=pic_ts;pic.encodePicFlags=key?(NV_ENC_PIC_FLAG_FORCEIDR|NV_ENC_PIC_FLAG_OUTPUT_SPSPPS):0;
    last_frame_gdr_=!key&&gdr_supported_&&gdr_enabled_&&((encoded_frames_%180u)<30u);
    last_frame_droppable_=false;
    // Explicit IP ordering (no B pictures). Automatic non-reference insertion
    // is rate-control dependent and can leave a whole session reference-only.
    const bool t1_requested = temporal_t1_supported_ && !key && !last_frame_gdr_ &&
                              (encoded_frames_ & 1);
    if (!init_.enablePTD) {
      if (key) picture_index_ = 0;
      pic.pictureType = key ? NV_ENC_PIC_TYPE_IDR : NV_ENC_PIC_TYPE_P;
      if (hevc_active_) {
        auto& video = pic.codecPicParams.hevcPicParams;
        video.displayPOCSyntax = picture_index_;
        video.refPicFlag = !t1_requested;
      } else {
        auto& video = pic.codecPicParams.h264PicParams;
        video.displayPOCSyntax = picture_index_ * 2;
        video.refPicFlag = !t1_requested;
      }
      ++picture_index_;
      if (t1_requested) ++t1_requested_;
    }
    last_marked_ltr_slot_ = -1;
    int requested_mark = -1;
    if (key) pending_use_ltr_slot_ = -1;
    if (ltr_count_) {
      if (pending_use_ltr_slot_ >= 0) {
        const unsigned slot = unsigned(std::exchange(pending_use_ltr_slot_, -1));
        if (slot >= ltr_count_ || !ltr_slots_[slot].valid || !ltr_slots_[slot].confirmed)
          return WEBRTC_VIDEO_CODEC_ERROR;
        auto use = [slot](auto& video) {
          video.ltrUseFrames = 1;
          video.ltrUseFrameBitmap = 1u << slot;
          video.ltrUsageMode = 0;
        };
        if (hevc_active_) use(pic.codecPicParams.hevcPicParams);
        else use(pic.codecPicParams.h264PicParams);
      } else if (key || !ltr_slots_[0].valid || ++frames_since_ltr_ >= 9) {
        requested_mark = nvenc_detail::ltr_mark_slot({ltr_slots_.data(), ltr_count_}, key, hevc_active_);
      }
      if (requested_mark >= 0) {
        auto mark = [requested_mark](auto& video) {
          video.ltrMarkFrame = 1;
          video.ltrMarkFrameIdx = uint32_t(requested_mark);
        };
        if (hevc_active_) mark(pic.codecPicParams.hevcPicParams);
        else mark(pic.codecPicParams.h264PicParams);
      }
    }
    NV_ENC_INPUT_PTR mapped=nullptr;
    {
      std::lock_guard lock(gpu_->mutex);
      if(texture){
        auto registered=register_texture(*texture);if(!registered)return WEBRTC_VIDEO_CODEC_ERROR;
        NV_ENC_MAP_INPUT_RESOURCE map{NV_ENC_MAP_INPUT_RESOURCE_VER};map.registeredResource=registered;
        if(!nv_success(api_.nvEncMapInputResource(encoder_,&map)))return WEBRTC_VIDEO_CODEC_ERROR;
        mapped=map.mappedResource;pic.inputBuffer=mapped;pic.bufferFmt=map.mappedBufferFmt;
      }else{
        NV_ENC_LOCK_INPUT_BUFFER input{NV_ENC_LOCK_INPUT_BUFFER_VER};input.inputBuffer=input_;
        if(!nv_success(api_.nvEncLockInputBuffer(encoder_,&input)))return WEBRTC_VIDEO_CODEC_ERROR;
        auto y=static_cast<uint8_t*>(input.bufferDataPtr),uv=y+input.pitch*codec_.height;
        libyuv::I420ToNV12(image->DataY(),image->StrideY(),image->DataU(),image->StrideU(),image->DataV(),image->StrideV(),y,input.pitch,uv,input.pitch,codec_.width,codec_.height);
        api_.nvEncUnlockInputBuffer(encoder_,input_);pic.inputBuffer=input_;pic.bufferFmt=NV_ENC_BUFFER_FORMAT_NV12;
      }
      NVENCSTATUS encode_status=api_.nvEncEncodePicture(encoder_,&pic);
      if(!nv_success(encode_status)){if(mapped)api_.nvEncUnmapInputResource(encoder_,mapped);return WEBRTC_VIDEO_CODEC_ERROR;}
    }
    auto unmap=[&]{if(mapped){std::lock_guard lock(gpu_->mutex);api_.nvEncUnmapInputResource(encoder_,mapped);}};
    NV_ENC_LOCK_BITSTREAM bits{NV_ENC_LOCK_BITSTREAM_VER};bits.outputBitstream=output_;
    if(!nv_success(api_.nvEncLockBitstream(encoder_,&bits))){unmap();return WEBRTC_VIDEO_CODEC_ERROR;}
    webrtc::EncodedImage encoded;encoded.SetEncodedData(webrtc::EncodedImageBuffer::Create(static_cast<uint8_t*>(bits.bitstreamBufferPtr),bits.bitstreamSizeInBytes));
    encoded._encodedWidth=codec_.width;encoded._encodedHeight=codec_.height;encoded.SetRtpTimestamp(frame.rtp_timestamp());encoded.capture_time_ms_=frame.timestamp_us()/1000;encoded.ntp_time_ms_=frame.ntp_time_ms();encoded.rotation_=frame.rotation();
    // Remote desktop frames should be presented promptly after decoding.
    encoded.SetPlayoutDelay(webrtc::VideoPlayoutDelay(webrtc::TimeDelta::Zero(),webrtc::TimeDelta::Millis(20)));
    bool idr=bits.pictureType==NV_ENC_PIC_TYPE_IDR;
    if (enable_rfi_) {
      // Per-picture LTR requests are advisory, particularly on HEVC.
      // Discard an uncertain replacement instead of reusing the previous mark.
      if (requested_mark >= 0) ltr_slots_[requested_mark] = {};
      if (bits.ltrFrame && bits.ltrFrameIdx < ltr_count_)
        last_marked_ltr_slot_ = int(bits.ltrFrameIdx);
      const bool valid_output = bits.outputTimeStamp == pic_ts &&
                                (!bits.ltrFrame || last_marked_ltr_slot_ >= 0);
      if (!valid_output) clear_references();
      last_frame_reference_ = valid_output &&
          (idr || last_marked_ltr_slot_ >= 0 ||
           ((bits.pictureType == NV_ENC_PIC_TYPE_P || bits.pictureType == NV_ENC_PIC_TYPE_INTRA_REFRESH) &&
            !non_reference_picture(encoded)));
    }
    if(idr||bits.pictureType==NV_ENC_PIC_TYPE_INTRA_REFRESH){
      last_frame_droppable_=false;
      if(idr)last_frame_gdr_=false;
    }else if(t1_requested){
      // A requested P can still be a reference. Check the actual slices before
      // permitting either the transport or decoder to shed this access unit.
      last_frame_droppable_ = (bits.pictureType == NV_ENC_PIC_TYPE_P ||
          bits.pictureType == NV_ENC_PIC_TYPE_NONREF_P) && non_reference_picture(encoded);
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
    if(!rdpt_&&allowed>0){network_fps=std::min(readable_fps(allowed,codec_.width,codec_.height),path_fps.load());network_bps=allowed;}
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
    const auto status=api_.nvEncReconfigureEncoder(encoder_,&update);
    if(!nv_success(status)){
      std::cerr<<"RDPT_ENCODER nvenc_reconfigure_failed status="<<int(status)<<'\n';
      config_=old;init_=oldInit;
    }
  }
  // SetRates is required to keep WebRTC's void override. Expose the value that
  // NVENC actually retained so the host does not account a rejected update as
  // applied bitrate.
  uint32_t applied_bitrate_bps() const { return software_ ? 0 : config_.rcParams.averageBitRate; }
  EncoderInfo GetEncoderInfo()const override{
    if(software_)return fallback_->GetEncoderInfo();EncoderInfo info;info.implementation_name="NVIDIA NVENC H264";info.is_hardware_accelerated=true;info.supports_native_handle=true;info.requested_resolution_alignment=2;info.supports_simulcast=false;info.has_trusted_rate_controller=true;return info;
  }
 private:
  bool nv_success(NVENCSTATUS status) {
    if (status == NV_ENC_ERR_DEVICE_NOT_EXIST && gpu_) gpu_->removed(DXGI_ERROR_DEVICE_REMOVED);
    return status == NV_ENC_SUCCESS;
  }
  void clear_references() {
    refs_.clear();
    confirmed_frame_.reset();
    ltr_slots_ = {};
    pending_use_ltr_slot_ = -1;
    frames_since_ltr_ = 0;
  }
  bool non_reference_picture(const webrtc::EncodedImage& image) const {
    bool saw_slice = false;
    // Both codecs use Annex B start codes. Fail closed on unexpected NALs.
    for (const auto& nal : webrtc::H264::FindNaluIndices({image.data(), image.size()})) {
      if (nal.payload_size < (hevc_active_ ? 3u : 2u)) return false;
      const auto header = image.data()[nal.payload_start_offset];
      if (header & 0x80) return false;
      if (hevc_active_) {
        const auto type = (header >> 1) & 63;
        if (type == 35 || type == 38 || type == 39 || type == 40) continue;
        if (type != 0) return false;  // TRAIL_N
      } else {
        const auto type = header & 31;
        if (type == 6 || type == 9 || type == 12) continue;
        if (type != 1 || (header & 0x60)) return false;  // nal_ref_idc
      }
      saw_slice = true;
    }
    return saw_slice;
  }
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
    if(!nv_success(api_.nvEncRegisterResource(encoder_,&resource)))return nullptr;
    // Keep the texture alive while NVENC holds a registration for it.
    registrations_.push_back({frame.id(),frame.texture(),resource.registeredResource});return resource.registeredResource;
  }
  bool query_cap(GUID guid,NV_ENC_CAPS cap,int& value){
    if(!encoder_||!api_.nvEncGetEncodeCaps)return false;
    NV_ENC_CAPS_PARAM p{NV_ENC_CAPS_PARAM_VER};p.capsToQuery=cap;value=0;
    return nv_success(api_.nvEncGetEncodeCaps(encoder_,guid,&p,&value));
  }
  struct Registration{uint64_t id;Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;NV_ENC_REGISTERED_PTR handle;};
  bool open(){
    if(!library_)library_=LoadLibraryExW(L"nvEncodeAPI64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);if(!library_)return false;
    auto create=reinterpret_cast<NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*)>(GetProcAddress(library_,"NvEncodeAPICreateInstance"));
    api_={NV_ENCODE_API_FUNCTION_LIST_VER};if(!create||create(&api_)!=NV_ENC_SUCCESS)return false;
    gpu_ = nvidia_gpu();
    device_unavailable_ = !gpu_;
    if (!gpu_) return false;
    device_ = gpu_->device;
    if(!device_)return false;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params{NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};params.device=device_.Get();params.deviceType=NV_ENC_DEVICE_TYPE_DIRECTX;params.apiVersion=NVENCAPI_VERSION;
    return nv_success(api_.nvEncOpenEncodeSessionEx(&params,&encoder_));
  }
  int initialize(){
    if(!encoder_ && !open())return WEBRTC_VIDEO_CODEC_ERROR;
    if (device_removed()) return WEBRTC_VIDEO_CODEC_ERROR;
    hevc_active_=hevc_enabled_&&!hevc_init_failed_&&supports_hevc();
    const GUID codec_guid=hevc_active_?NV_ENC_CODEC_HEVC_GUID:NV_ENC_CODEC_H264_GUID;
    int cap=0;gdr_supported_=query_cap(codec_guid,NV_ENC_CAPS_SUPPORT_INTRA_REFRESH,cap)&&cap!=0;
    int ltr_cap = 0;
    ltr_count_ = enable_rfi_ && query_cap(codec_guid, NV_ENC_CAPS_NUM_MAX_LTR_FRAMES, ltr_cap)
        ? unsigned(std::clamp(ltr_cap, 0, int(ltr_slots_.size()))) : 0;
    NV_ENC_PRESET_CONFIG preset{NV_ENC_PRESET_CONFIG_VER};preset.presetCfg.version=NV_ENC_CONFIG_VER;
    if(!nv_success(api_.nvEncGetEncodePresetConfigEx(encoder_,codec_guid,NV_ENC_PRESET_P1_GUID,NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,&preset)))return WEBRTC_VIDEO_CODEC_ERROR;
    config_=preset.presetCfg;config_.profileGUID=hevc_active_?NV_ENC_HEVC_PROFILE_MAIN_GUID:NV_ENC_H264_PROFILE_HIGH_GUID;config_.gopLength=NVENC_INFINITE_GOPLENGTH;config_.frameIntervalP=1;
    temporal_t1_supported_ = temporal_t1_enabled_ && config_.frameIntervalP == 1;
    config_.rcParams.enableNonRefP = 0;
    config_.rcParams.rateControlMode=NV_ENC_PARAMS_RC_CBR;config_.rcParams.averageBitRate=std::max(100000u,codec_.startBitrate*1000);config_.rcParams.maxBitRate=std::max(config_.rcParams.averageBitRate,uint32_t(std::min<uint64_t>(50000000ULL,uint64_t(config_.rcParams.averageBitRate)*11/10)));
    config_.rcParams.enableLookahead=0;config_.rcParams.zeroReorderDelay=1;config_.rcParams.enableAQ=1;config_.rcParams.aqStrength=6;config_.rcParams.enableMinQP=1;config_.rcParams.minQP=NV_ENC_QP{config_.rcParams.averageBitRate<1500000?20u:18u,config_.rcParams.averageBitRate<1500000?20u:18u,config_.rcParams.averageBitRate<1500000?20u:18u};config_.rcParams.enableMaxQP=1;config_.rcParams.maxQP=max_qp_for_bitrate(config_.rcParams.averageBitRate);config_.rcParams.multiPass=NV_ENC_MULTI_PASS_DISABLED;
    config_.rcParams.vbvBufferSize=vbv_for(config_.rcParams.averageBitRate,codec_.maxFramerate);config_.rcParams.vbvInitialDelay=config_.rcParams.vbvBufferSize;
    const uint32_t mbs=uint32_t(((codec_.width+15)/16)*((codec_.height+15)/16));
    dpb_refs_=enable_rfi_?(mbs>20000?4u:6u):1u;
    auto configure_ltr = [this](auto& video) {
      video.enableLTR = ltr_count_ != 0;
      video.ltrTrustMode = 0;
      video.ltrNumFrames = ltr_count_;
    };
    if(hevc_active_){
      config_.encodeCodecConfig.hevcConfig.repeatSPSPPS=1;config_.encodeCodecConfig.hevcConfig.idrPeriod=NVENC_INFINITE_GOPLENGTH;config_.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB=dpb_refs_;
      config_.encodeCodecConfig.hevcConfig.enableIntraRefresh=gdr_supported_&&gdr_enabled_?1:0;
      config_.encodeCodecConfig.hevcConfig.intraRefreshPeriod=180;config_.encodeCodecConfig.hevcConfig.intraRefreshCnt=30;
      configure_ltr(config_.encodeCodecConfig.hevcConfig);
    }else{
      config_.encodeCodecConfig.h264Config.repeatSPSPPS=1;config_.encodeCodecConfig.h264Config.idrPeriod=NVENC_INFINITE_GOPLENGTH;config_.encodeCodecConfig.h264Config.maxNumRefFrames=dpb_refs_;
      config_.encodeCodecConfig.h264Config.enableIntraRefresh=gdr_supported_&&gdr_enabled_?1:0;config_.encodeCodecConfig.h264Config.intraRefreshPeriod=180;config_.encodeCodecConfig.h264Config.intraRefreshCnt=30;
      configure_ltr(config_.encodeCodecConfig.h264Config);
    }
    init_={NV_ENC_INITIALIZE_PARAMS_VER};init_.encodeGUID=codec_guid;init_.presetGUID=NV_ENC_PRESET_P1_GUID;init_.tuningInfo=NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;init_.encodeWidth=codec_.width;init_.encodeHeight=codec_.height;init_.darWidth=codec_.width;init_.darHeight=codec_.height;init_.maxEncodeWidth=codec_.width;init_.maxEncodeHeight=codec_.height;init_.frameRateNum=codec_.maxFramerate;init_.frameRateDen=1;init_.encodeConfig=&config_;
    init_.enablePTD = !temporal_t1_supported_;
    NVENCSTATUS init_status=api_.nvEncInitializeEncoder(encoder_,&init_);
    if (!nv_success(init_status) && ltr_count_ && !device_removed()) {
      std::cerr << "NVENC LTR unavailable status=" << int(init_status) << "; using DPB RFI\n";
      ltr_count_ = 0;
      if (hevc_active_) configure_ltr(config_.encodeCodecConfig.hevcConfig);
      else configure_ltr(config_.encodeCodecConfig.h264Config);
      init_status = api_.nvEncInitializeEncoder(encoder_, &init_);
    }
    if (!nv_success(init_status) && !device_removed()) {
      if (hevc_active_) {
        api_.nvEncDestroyEncoder(encoder_);
        encoder_ = nullptr;
        hevc_init_failed_ = true;
        hevc_active_ = false;
        return initialize();
      }
      config_.profileGUID = NV_ENC_H264_PROFILE_BASELINE_GUID;
      init_status = api_.nvEncInitializeEncoder(encoder_, &init_);
    }
    if (!nv_success(init_status)) return WEBRTC_VIDEO_CODEC_ERROR;
    NV_ENC_CREATE_INPUT_BUFFER input{NV_ENC_CREATE_INPUT_BUFFER_VER};input.width=codec_.width;input.height=codec_.height;input.bufferFmt=NV_ENC_BUFFER_FORMAT_NV12;
    if(!nv_success(api_.nvEncCreateInputBuffer(encoder_,&input)))return WEBRTC_VIDEO_CODEC_ERROR;input_=input.inputBuffer;
    NV_ENC_CREATE_BITSTREAM_BUFFER output{NV_ENC_CREATE_BITSTREAM_BUFFER_VER};if(!nv_success(api_.nvEncCreateBitstreamBuffer(encoder_,&output)))return WEBRTC_VIDEO_CODEC_ERROR;output_=output.bitstreamBuffer;
    paused_=false;std::cout<<"ENCODER NVIDIA NVENC "<<(hevc_active_?"HEVC":"H264")<<" "<<codec_.width<<"x"<<codec_.height<<" target="<<codec_.maxFramerate<<'\n';return 0;
  }
  bool prewarmed_ = false, device_unavailable_ = false;
  HMODULE library_=nullptr;NV_ENCODE_API_FUNCTION_LIST api_{};void* encoder_=nullptr;NV_ENC_INPUT_PTR input_=nullptr;NV_ENC_OUTPUT_PTR output_=nullptr;
  Microsoft::WRL::ComPtr<ID3D11Device> device_;std::shared_ptr<GpuShared> gpu_;std::vector<Registration> registrations_;std::vector<int> samples_;size_t gpu_frames_=0,window_bytes_=0,max_frame_=0,keyframes_=0;uint32_t min_target_=UINT32_MAX;int min_fps_cap_=240;int64_t window_start_=0;rdpplus::KeyframeGate keyframes_gate_;NV_ENC_INITIALIZE_PARAMS init_{};NV_ENC_CONFIG config_{};
  webrtc::VideoCodec codec_{};std::optional<Settings> settings_;webrtc::EncodedImageCallback* callback_=nullptr;std::unique_ptr<webrtc::VideoEncoder> fallback_;
  bool software_=false,first_=true,paused_=false,rdpt_=false,enable_rfi_=false,last_frame_reference_=false;
  bool hevc_enabled_=false,hevc_active_=false,hevc_init_failed_=false,gdr_enabled_=true,gdr_supported_=false,last_frame_gdr_=false,temporal_t1_enabled_=false,temporal_t1_supported_=false,last_frame_droppable_=false;
  uint32_t encoded_frames_=0;
  uint32_t picture_index_ = 0;
  uint64_t t1_requested_=0,t1_confirmed_=0;
  uint32_t dpb_refs_=1,frames_since_ltr_=0;uint64_t ref_seq_=0,last_encode_ts_=0;std::deque<std::pair<uint32_t,uint64_t>> refs_;
  std::array<nvenc_detail::LtrSlot,2> ltr_slots_{};int pending_use_ltr_slot_=-1,last_marked_ltr_slot_=-1;
  unsigned ltr_count_ = 0;
  std::optional<uint32_t> confirmed_frame_;
};

class HostEncoderFactory : public webrtc::VideoEncoderFactory {
 public:
  HostEncoderFactory():builtin_(webrtc::CreateBuiltinVideoEncoderFactory()),hardware_(NvEncoder::available()){}
  bool has_nvenc() const { return hardware_; }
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
