#pragma once
#include "desktop_activity.hpp"
// Media Foundation H.264 encoder for RDPT when NVENC is unavailable: prefers hardware MFTs (Intel QSV / AMD AMF)
// and falls back cleanly to CPU-bounded CMSH264EncoderMFT software encoding.
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <oleauto.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include "nvenc_encoder.hpp"
#include "rtc_base/time_utils.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Measure runs of attempted frames without a successful output callback.
// Polling, capture pauses and pacing skips do not count as encode attempts.
class EncoderProgress {
 public:
  bool stalled(int64_t now) {
    if (!attempts_ || now - last_ > 750000) { since_ = now; attempts_ = 0; }
    last_ = now;
    return ++attempts_ >= 3 && now - since_ >= 1000000;
  }
  void output() { attempts_ = 0; }
 private:
  int64_t since_ = 0, last_ = 0;
  unsigned attempts_ = 0;
};

class MfH264Encoder final : public webrtc::VideoEncoder {
 public:
  explicit MfH264Encoder(bool gate_keyframes = false, bool force_software = false)
      : gate_keyframes_(gate_keyframes), force_software_(force_software) {}
  ~MfH264Encoder() override { Release(); }

  bool is_software() const { return !hardware_; }
  bool device_removed() const {
    return device_lost_ || (d3d_dev_ && d3d_device_lost(d3d_dev_->GetDeviceRemovedReason()));
  }
  bool fell_back_to_software() const { return fell_back_to_software_; }
  void set_publish_network_stats(bool enabled) { publish_network_stats_ = enabled; }
  const char* encoder_mode_label() const { return hardware_ ? "mf_hw" : "mf_sw"; }
  double encode_ms_ewma() const { return encode_ms_ewma_.load(std::memory_order_relaxed); }
  int recommended_fps_cap() const { const double ewma = encode_ms_ewma_.load(std::memory_order_relaxed); return hardware_ || ewma < 12.0 ? 60 : (ewma > 28.0 ? 24 : (ewma > 20.0 ? 30 : int(init_fps_))); }
  bool last_frame_droppable() const { return false; }
  bool last_frame_gdr() const { return false; }
  static bool temporal_t1_supported() { return false; }
  bool is_hevc() const { return is_hevc_; }
  void set_hevc_enabled(bool enabled) { std::lock_guard<std::mutex> lock(hevc_mutex_); if (!session_started_) hevc_requested_ = enabled; }

  static bool software_available() {
    const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = (hr_com == S_OK || hr_com == S_FALSE);
    if (FAILED(hr_com) && hr_com != RPC_E_CHANGED_MODE) return false;
    const HRESULT hr_mf = MFStartup(MF_VERSION);
    bool ok = false;
    if (SUCCEEDED(hr_mf)) {
      Microsoft::WRL::ComPtr<IMFTransform> mft;
      ok = SUCCEEDED(CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft)));
      mft.Reset();
      MFShutdown();
    }
    if (com_owned) CoUninitialize();
    return ok;
  }

  static bool hardware_available() {
    static const bool ok = []() -> bool {
      const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      const bool com_owned = (hr_com == S_OK || hr_com == S_FALSE);
      if (FAILED(hr_com) && hr_com != RPC_E_CHANGED_MODE) return false;
      const HRESULT hr_mf = MFStartup(MF_VERSION);
      bool found = false;
      if (SUCCEEDED(hr_mf)) {
        MFT_REGISTER_TYPE_INFO out_reg{MFMediaType_Video, MFVideoFormat_H264};
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &out_reg, &activates, &count))) {
          for (UINT32 i = 0; i < count; ++i) {
            if (!activates[i]) continue;
            Microsoft::WRL::ComPtr<IMFTransform> mft;
            if (!found && SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&mft)))) {
              found = true;
              mft.Reset();
              activates[i]->ShutdownObject();
            }
            activates[i]->Release();
          }
          CoTaskMemFree(activates);
        }
        MFShutdown();
      }
      if (com_owned) CoUninitialize();
      return found;
    }();
    return ok;
  }

  static bool available() { return hardware_available() || software_available(); }

  static bool hevc_hardware_available() {
    const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = hr_com == S_OK || hr_com == S_FALSE;
    if (FAILED(hr_com) && hr_com != RPC_E_CHANGED_MODE) return false;
    const HRESULT hr_mf = MFStartup(MF_VERSION);
    bool found = false;
    if (SUCCEEDED(hr_mf)) {
      MFT_REGISTER_TYPE_INFO out_reg{MFMediaType_Video, MFVideoFormat_HEVC};
      IMFActivate** acts = nullptr; UINT32 count = 0;
      if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out_reg, &acts, &count))) {
        for (UINT32 i = 0; i < count; ++i) {
          if (!acts[i]) continue;
          if (!found) { Microsoft::WRL::ComPtr<IMFTransform> m; found = SUCCEEDED(acts[i]->ActivateObject(IID_PPV_ARGS(&m))); if (found) { m.Reset(); acts[i]->ShutdownObject(); } }
          acts[i]->Release();
        }
        CoTaskMemFree(acts);
      }
      MFShutdown();
    }
    if (com_owned) CoUninitialize();
    return found;
  }

  int InitEncode(const webrtc::VideoCodec* codec, const Settings&) override {
    Release();
    if (!codec || codec->width < 2 || codec->height < 2) return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    codec_ = *codec;
    // This implementation's output parser and WebRTC metadata are H.264-specific.
    // Keep the session on H.264 until a complete HEVC output path is available.
    { std::lock_guard<std::mutex> lock(hevc_mutex_); is_hevc_ = false; session_started_ = true; }
    encode_ms_ewma_.store(0.0, std::memory_order_relaxed);
    if (publish_network_stats_) network_fps = 240;

    const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr_com == S_OK || hr_com == S_FALSE) com_ = true;
    else if (FAILED(hr_com) && hr_com != RPC_E_CHANGED_MODE) return WEBRTC_VIDEO_CODEC_ERROR;

    if (FAILED(MFStartup(MF_VERSION))) {
      Release();
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    mf_ = true;

    init_fps_ = std::clamp<uint32_t>(codec_.maxFramerate, 1, 60);
    fps_ = init_fps_;
    bitrate_ = std::max<uint32_t>(300000, codec_.startBitrate * 1000);
    applied_mft_bps_ = bitrate_;

    fell_back_to_software_ = false;
    const char* pref = std::getenv("RDPPLUS_RDPT_ENCODER");
    const bool force_sw = force_software_ || (pref && std::string(pref) == "software");
    device_lost_ = false;
    if (!force_sw) {
      if (init_hardware()) return 0;
      // A present MFT that rejects our types or configuration is an error.
      // Do not silently conceal it by switching encoders.
      if (device_removed() || !no_hardware_mft_) {
        std::cerr << "RDPT_ENCODER hardware_init_failed device_removed=" << device_removed() << '\n';
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
    }
    reset_transform_state();
    if (init_software()) {
      fell_back_to_software_ = !force_sw;
      return 0;
    }
    Release();
    return WEBRTC_VIDEO_CODEC_ERROR;
  }

  int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback) override {
    callback_ = callback;
    return 0;
  }

  int32_t Release() override {
    reset_transform_state();
    { std::lock_guard<std::mutex> lock(hevc_mutex_); session_started_ = false; is_hevc_ = false; }
    max_qp_update_disabled_ = false;
    if (mf_) { MFShutdown(); mf_ = false; }
    if (com_) { CoUninitialize(); com_ = false; }
    return 0;
  }

  int32_t Encode(const webrtc::VideoFrame& frame, const std::vector<webrtc::VideoFrameType>* types) override {
    if (!transform_ || !callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if (paused_) return WEBRTC_VIDEO_CODEC_OK;
    const auto encode_started = std::chrono::steady_clock::now();
    struct EncodeTimer { MfH264Encoder* self; std::chrono::steady_clock::time_point start; ~EncodeTimer() { if (!self->hardware_) { const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); const double prev = self->encode_ms_ewma_.load(std::memory_order_relaxed); self->encode_ms_ewma_.store(prev == 0.0 ? ms : prev * 0.85 + ms * 0.15, std::memory_order_relaxed); } } } timer{this, encode_started};

    auto i420 = frame.video_frame_buffer()->ToI420();
    if (!i420 || i420->width() != codec_.width || i420->height() != codec_.height) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    const bool requested = types && std::find(types->begin(), types->end(), webrtc::VideoFrameType::kVideoFrameKey) != types->end();
    const bool want_key = gate_keyframes_
                              ? keyframes_gate_.want(webrtc::TimeMicros(), requested, first_, keyframe_gap_us.load())
                              : (first_ || requested);
    if (want_key) pending_key_ = true;

    if (progress_.stalled(webrtc::TimeMicros())) {
      std::cout << "RDPT_ENCODER output_stalled hardware=" << hardware_ << '\n';
      return WEBRTC_VIDEO_CODEC_ENCODER_FAILURE;
    }
    if (is_async_) {
      const int32_t rc = wait_for_async_input(50);
      if (rc != WEBRTC_VIDEO_CODEC_OK) return rc;
    }

    Microsoft::WRL::ComPtr<IMFSample> sample;
    if (dxgi_mgr_) {
      const auto rc = build_dxgi_sample(i420.get(), sample);
      if (rc != WEBRTC_VIDEO_CODEC_OK) return rc;
    } else {
      sample = build_input_sample(i420.get());
      if (!sample) return WEBRTC_VIDEO_CODEC_ERROR;
    }
    if (pending_key_ && failed(set_u32(CODECAPI_AVEncVideoForceKeyFrame, 1)))
      return WEBRTC_VIDEO_CODEC_ERROR;

    const LONGLONG dur = 10000000LL / LONGLONG(std::max(1u, init_fps_));
    if (sample_time_ > std::numeric_limits<LONGLONG>::max() - dur) {
      if (!pending_meta_.empty()) return WEBRTC_VIDEO_CODEC_ERROR;
      sample_time_ = 0;
    }
    const LONGLONG ts = sample_time_;
    sample_time_ += dur;
    sample->SetSampleTime(ts);
    sample->SetSampleDuration(dur);

    pending_meta_.push_back({ts, {frame.rtp_timestamp(), frame.timestamp_us() / 1000, frame.ntp_time_ms(), frame.rotation(), webrtc::TimeMicros(), input_submission_}});
    if (pending_meta_.size() > 128) return WEBRTC_VIDEO_CODEC_ENCODER_FAILURE;

    const auto input_hr = transform_->ProcessInput(in_id_, sample.Get(), 0);
    if (failed(input_hr)) {
      if (!pending_meta_.empty() && pending_meta_.back().first == ts) pending_meta_.pop_back();
      return input_hr == MF_E_NOTACCEPTING ? WEBRTC_VIDEO_CODEC_NO_OUTPUT : WEBRTC_VIDEO_CODEC_ERROR;
    }
    pending_key_ = false;
    first_ = false;
    if (is_async_) {
      if (need_input_ > 0) --need_input_;
      if (!wait_for_async_output(3)) return WEBRTC_VIDEO_CODEC_ERROR;
    }
    return drain_output();
  }

  void SetRates(const RateControlParameters& rates) override {
    const uint32_t cap_bps = path_bps.load();
    const uint32_t allowed = cap_bps ? std::min(rates.bitrate.get_sum_bps(), cap_bps) : rates.bitrate.get_sum_bps();
    if (publish_network_stats_ && allowed > 0) {
      network_fps = std::min(readable_fps(allowed, codec_.width, codec_.height), path_fps.load());
      network_bps = allowed;
    }
    paused_ = rates.bitrate.get_sum_bps() == 0;
    if (!transform_ || paused_) return;
    const uint32_t target = std::max(100000u, allowed);
    if (!max_qp_update_disabled_) {
      const HRESULT qp_hr = set_u32(CODECAPI_AVEncVideoMaxQP, target < 1500000u ? 50u : 40u);
      if (FAILED(qp_hr)) {
        max_qp_update_disabled_ = true;
        std::cerr << "MFT rejected runtime AVEncVideoMaxQP update; disabling further updates (HRESULT=" << std::hex << qp_hr << std::dec << ")\n";
      }
    }
    const uint32_t min_fps = std::min(8u, init_fps_);
    const uint32_t eff_fps = std::clamp<uint32_t>(uint32_t(std::clamp(rates.framerate_fps, 1.0, double(init_fps_))), min_fps, init_fps_);
    fps_ = eff_fps;
    // MFT paces per-frame bits by init_fps_; scale its mean bitrate so reduced fps gets full target/eff_fps bits.
    const uint32_t scaled_bps = uint32_t(std::clamp<uint64_t>(uint64_t(target) * init_fps_ / eff_fps, 100000ULL, 50000000ULL));
    bitrate_ = target;
    apply_rate_config(scaled_bps, target);
    if (scaled_bps != applied_mft_bps_) {
      if (SUCCEEDED(set_u32(CODECAPI_AVEncCommonMeanBitRate, scaled_bps))) applied_mft_bps_ = scaled_bps;
    }
  }

  EncoderInfo GetEncoderInfo() const override {
    EncoderInfo info;
    info.implementation_name = hardware_ ? "Media Foundation Hardware H264" : "Media Foundation H264";
    info.is_hardware_accelerated = hardware_;
    info.supports_native_handle = false;
    info.requested_resolution_alignment = 2;
    info.supports_simulcast = false;
    info.has_trusted_rate_controller = true;
    return info;
  }

  void set_submission(rdpt_host_detail::FrameSubmission frame) { input_submission_ = frame; }
  const auto& output_submission() const { return output_submission_; }
  bool awaiting_output() const { return !pending_meta_.empty(); }
  bool is_async() const { return is_async_; }
  int32_t poll() {
    if (!transform_ || !callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if (paused_) return WEBRTC_VIDEO_CODEC_OK;
    // A static screen may have no further Encode calls to detect a stalled MFT.
    if (!pending_meta_.empty() && webrtc::TimeMicros() - pending_meta_.front().second.submitted_us > 1000000) {
      std::cerr << "RDPT_ENCODER stalled_output generation=" << pending_meta_.front().second.submission.generation << '\n';
      return WEBRTC_VIDEO_CODEC_ENCODER_FAILURE;
    }
    if (!is_async_) return WEBRTC_VIDEO_CODEC_OK;
    return drain_output();
  }

 private:
  bool failed(HRESULT hr) {
    if (d3d_device_lost(hr)) device_lost_ = true;
    return FAILED(hr);
  }

  // SetAllocator holds this object until the last MFT reference is released.
  // The callback owns only its own texture, never the encoder or a slot index
  // that a replacement transform might already have reused.
  class InputSlot final : public Microsoft::WRL::RuntimeClass<
      Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> {
   public:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    std::atomic<bool> busy{false};
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult*) override {
      busy.store(false, std::memory_order_release);
      return S_OK;
    }
  };

  bool device_lost_ = false, no_hardware_mft_ = false;
  bool max_qp_update_disabled_ = false;
  struct FrameMeta { uint32_t rtp_ts; int64_t capture_ms; int64_t ntp_ms; webrtc::VideoRotation rotation; int64_t submitted_us; rdpt_host_detail::FrameSubmission submission; };
  rdpt_host_detail::FrameSubmission input_submission_{}, output_submission_{};

  void apply_rate_config(uint32_t scaled_bps, uint32_t target_bps) {
    set_u32(CODECAPI_AVEncCommonMaxBitRate,
            uint32_t(std::min<uint64_t>(50000000ULL, uint64_t(target_bps) * 5 / 4)));
    // H.264 CODECAPI_AVEncCommonBufferSize is in bytes; scaled_bps / 32 is ~250 ms of VBV.
    set_u32(CODECAPI_AVEncCommonBufferSize, std::max<uint32_t>(8192, scaled_bps / 32));
    if (!hardware_) {
      // Windows CodecAPI: 0 is fastest/lowest complexity; 100 is highest quality/heaviest CPU.
      // Favor speed under heavy software load or at 1080p+, and sharp text when lightweight.
      const double encode_ms = encode_ms_ewma_.load(std::memory_order_relaxed);
      set_u32(CODECAPI_AVEncCommonQualityVsSpeed,
              encode_ms >= 12.0 || codec_.width >= 1920 || codec_.height >= 1080 ? 30u : 60u);
    }
  }

  void reset_transform_state() {
    if (transform_) {
      transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
      transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    event_gen_.Reset();
    codec_api_.Reset();
    transform_.Reset();
    if (activate_) {
      activate_->ShutdownObject();
      activate_.Reset();
    }
    dxgi_mgr_.Reset();
    d3d_staging_.Reset();
    for (auto& tex : d3d_tex_pool_) tex.Reset();
    d3d_ctx_.Reset();
    d3d_dev_.Reset();
    out_info_ = {};
    in_id_ = 0;
    out_id_ = 0;
    is_async_ = false;
    hardware_ = false;
    pending_key_ = false;
    need_input_ = 0;
    have_output_ = 0;
    progress_ = {};
    sps_pps_.clear();
    pending_meta_.clear();
    first_ = true;
    paused_ = false;
    sample_time_ = 0;
    keyframes_gate_.reset();
  }

  void set_gop_size() {
    if (FAILED(set_u32(CODECAPI_AVEncMPVGOPSize, 60000)))
      if (FAILED(set_u32(CODECAPI_AVEncMPVGOPSize, 3600)))
        set_u32(CODECAPI_AVEncMPVGOPSize, 300);
  }

  bool configure_common_types_and_start() {
    transform_.As(&codec_api_);
    set_bool(CODECAPI_AVLowLatencyMode, true);
    set_bool(CODECAPI_AVEncCommonLowLatency, true);
    set_u32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    set_gop_size();

    const std::array<DWORD, 3> hardware_profiles{eAVEncH264VProfile_High, eAVEncH264VProfile_Main, eAVEncH264VProfile_Base};
    const std::array<DWORD, 1> software_profiles{eAVEncH264VProfile_Base};
    bool out_ok = false;
    for (DWORD i = 0; !out_ok; ++i) {
      Microsoft::WRL::ComPtr<IMFMediaType> avail;
      HRESULT hr = transform_->GetOutputAvailableType(out_id_, i, &avail);
      if (FAILED(hr)) break;
      GUID subtype{};
      if (SUCCEEDED(avail->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_H264) {
        avail->SetUINT32(MF_MT_AVG_BITRATE, applied_mft_bps_);
        avail->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(avail.Get(), MF_MT_FRAME_SIZE, codec_.width, codec_.height);
        MFSetAttributeRatio(avail.Get(), MF_MT_FRAME_RATE, init_fps_, 1);
        const DWORD* profiles = hardware_ ? hardware_profiles.data() : software_profiles.data();
        const size_t profile_count = hardware_ ? hardware_profiles.size() : software_profiles.size();
        for (size_t profile = 0; profile < profile_count && !out_ok; ++profile) {
          if (SUCCEEDED(avail->SetUINT32(MF_MT_MPEG2_PROFILE, profiles[profile])) &&
              SUCCEEDED(transform_->SetOutputType(out_id_, avail.Get(), 0))) out_ok = true;
        }
      }
    }
    if (!out_ok) {
      Microsoft::WRL::ComPtr<IMFMediaType> out_type;
      const DWORD* profiles = hardware_ ? hardware_profiles.data() : software_profiles.data();
      const size_t profile_count = hardware_ ? hardware_profiles.size() : software_profiles.size();
      if (SUCCEEDED(MFCreateMediaType(&out_type)) &&
          SUCCEEDED(out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) &&
          SUCCEEDED(out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264)) &&
          SUCCEEDED(out_type->SetUINT32(MF_MT_AVG_BITRATE, applied_mft_bps_)) &&
          SUCCEEDED(out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) &&
          SUCCEEDED(MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, codec_.width, codec_.height)) &&
          SUCCEEDED(MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, init_fps_, 1))) {
        for (size_t profile = 0; profile < profile_count && !out_ok; ++profile) {
          if (SUCCEEDED(out_type->SetUINT32(MF_MT_MPEG2_PROFILE, profiles[profile])) &&
              SUCCEEDED(transform_->SetOutputType(out_id_, out_type.Get(), 0))) out_ok = true;
        }
      }
    }
    if (!out_ok) return false;

    bool in_ok = false;
    for (DWORD i = 0; !in_ok; ++i) {
      Microsoft::WRL::ComPtr<IMFMediaType> avail;
      HRESULT hr = transform_->GetInputAvailableType(in_id_, i, &avail);
      if (FAILED(hr)) break;
      GUID subtype{};
      if (SUCCEEDED(avail->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
        avail->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(avail.Get(), MF_MT_FRAME_SIZE, codec_.width, codec_.height);
        MFSetAttributeRatio(avail.Get(), MF_MT_FRAME_RATE, init_fps_, 1);
        avail->SetUINT32(MF_MT_DEFAULT_STRIDE, UINT32(codec_.width));
        if (SUCCEEDED(transform_->SetInputType(in_id_, avail.Get(), 0))) in_ok = true;
      }
    }
    if (!in_ok) {
      Microsoft::WRL::ComPtr<IMFMediaType> in_type;
      if (SUCCEEDED(MFCreateMediaType(&in_type)) &&
          SUCCEEDED(in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) &&
          SUCCEEDED(in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)) &&
          SUCCEEDED(in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) &&
          SUCCEEDED(MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, codec_.width, codec_.height)) &&
          SUCCEEDED(MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, init_fps_, 1)) &&
          SUCCEEDED(in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, UINT32(codec_.width))) &&
          SUCCEEDED(transform_->SetInputType(in_id_, in_type.Get(), 0))) {
        in_ok = true;
      }
    }
    if (!in_ok) return false;

    if (FAILED(set_u32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR)))
      set_u32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
    apply_rate_config(applied_mft_bps_, applied_mft_bps_);
    set_bool(CODECAPI_AVLowLatencyMode, true);
    set_bool(CODECAPI_AVEncCommonLowLatency, true);
    if (FAILED(set_u32(CODECAPI_AVEncCommonMeanBitRate, applied_mft_bps_))) return false;
    set_u32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    set_gop_size();
    set_u32(CODECAPI_AVEncVideoMaxQP, 40);

    if (failed(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) ||
        failed(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
      return false;
    }
    if (FAILED(transform_->GetOutputStreamInfo(out_id_, &out_info_))) {
      return false;
    }
    if (is_async_ && !pump_events()) return false;
    paused_ = false;
    first_ = true;
    sample_time_ = 0;
    sps_pps_.clear();
    load_sequence_header();
    pending_meta_.clear();
    keyframes_gate_.reset();
    return true;
  }

  bool setup_d3d11_manager(IMFActivate* act) {
    LUID target_luid{};
    UINT32 luid_bytes = sizeof(target_luid);
    const bool have_luid = act && SUCCEEDED(act->GetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<UINT8*>(&target_luid), luid_bytes, &luid_bytes)) &&
                           luid_bytes == sizeof(LUID);
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> chosen;
    for (UINT i = 0;; ++i) {
      Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
      if (failed(factory->EnumAdapters1(i, &ad))) break;
      DXGI_ADAPTER_DESC1 d{};
      if (FAILED(ad->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
      if (have_luid) {
        if (d.AdapterLuid.HighPart == target_luid.HighPart && d.AdapterLuid.LowPart == target_luid.LowPart) {
          chosen = ad;
          break;
        }
      } else {
        chosen = ad;
        break;
      }
    }
    if (!chosen) return false;
    if (failed(D3D11CreateDevice(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 nullptr, 0, D3D11_SDK_VERSION, &d3d_dev_, nullptr, &d3d_ctx_))) {
      return false;
    }
    Microsoft::WRL::ComPtr<ID3D10Multithread> multi;
    if (SUCCEEDED(d3d_dev_.As(&multi))) multi->SetMultithreadProtected(TRUE);
    UINT reset_token = 0;
    if (failed(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr_)) ||
        failed(dxgi_mgr_->ResetDevice(d3d_dev_.Get(), reset_token))) {
      return false;
    }
    if (failed(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgi_mgr_.Get())))) {
      dxgi_mgr_.Reset();
      d3d_ctx_.Reset();
      d3d_dev_.Reset();
      return false;
    }
    D3D11_TEXTURE2D_DESC td{UINT(codec_.width), UINT(codec_.height), 1, 1, DXGI_FORMAT_NV12, {1, 0},
                            D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bool textures_ok = !failed(d3d_dev_->CreateTexture2D(&sd, nullptr, &d3d_staging_));
    for (size_t i = 0; textures_ok && i < kD3dPoolSize; ++i) {
      auto& slot = d3d_tex_pool_[i];
      slot = Microsoft::WRL::Make<InputSlot>();
      textures_ok = slot && !failed(d3d_dev_->CreateTexture2D(&td, nullptr, &slot->texture));
    }
    if (!textures_ok) {
      for (auto& tex : d3d_tex_pool_) tex.Reset();
      d3d_staging_.Reset();
      dxgi_mgr_.Reset();
      d3d_ctx_.Reset();
      d3d_dev_.Reset();
      return false;
    }
    return true;
  }

  static std::string activate_friendly_name(IMFActivate* act) {
    if (!act) return "Hardware H264";
    UINT32 len = 0;
    if (FAILED(act->GetStringLength(MFT_FRIENDLY_NAME_Attribute, &len)) || len == 0) return "Hardware H264";
    std::wstring ws(len + 1, L'\0');
    if (FAILED(act->GetString(MFT_FRIENDLY_NAME_Attribute, ws.data(), UINT32(ws.size()), &len))) return "Hardware H264";
    ws.resize(len);
    const int need = WideCharToMultiByte(CP_UTF8, 0, ws.data(), int(ws.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return "Hardware H264";
    std::string out(size_t(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), int(ws.size()), out.data(), need, nullptr, nullptr);
    return out;
  }

  bool try_activate_hardware(IMFActivate* act) {
    reset_transform_state();
    if (!act || failed(act->ActivateObject(IID_PPV_ARGS(&transform_)))) return false;
    activate_ = act;
    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    UINT32 d3d_aware = 0;
    if (SUCCEEDED(transform_->GetAttributes(&attrs))) {
      UINT32 async_val = 0;
      if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_val)) && async_val) {
        if (FAILED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE)) || FAILED(transform_.As(&event_gen_))) {
          reset_transform_state();
          return false;
        }
        is_async_ = true;
      }
      attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
      attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d_aware);
    }
    if (FAILED(transform_->GetStreamIDs(1, &in_id_, 1, &out_id_))) {
      in_id_ = 0;
      out_id_ = 0;
    }
    hardware_ = true;
    bool started = configure_common_types_and_start();
    if (!started && d3d_aware && !device_removed()) {
      if (setup_d3d11_manager(act)) {
        started = configure_common_types_and_start();
      }
    }
    if (!started || device_removed()) {
      device_lost_ = device_removed();
      reset_transform_state();
      return false;
    }
    hardware_ = true;
    std::cout << "ENCODER MediaFoundation Hardware H264 (" << activate_friendly_name(act) << ") "
              << codec_.width << "x" << codec_.height << " target=" << fps_
              << (is_async_ ? " async" : " sync") << '\n';
    return true;
  }

  bool init_hardware() {
    MFT_REGISTER_TYPE_INFO out_reg{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    no_hardware_mft_ = false;
    if (failed(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &out_reg, &activates, &count))) return false;
    no_hardware_mft_ = count == 0;
    bool ok = false;
    for (UINT32 i = 0; i < count; ++i) {
      if (!ok && !device_lost_ && activates[i]) {
        ok = try_activate_hardware(activates[i]);
      }
      if (activates[i]) activates[i]->Release();
    }
    CoTaskMemFree(activates);
    return ok;
  }

  bool init_software() {
    reset_transform_state();
    if (FAILED(CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&transform_)))) {
      return false;
    }
    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(transform_->GetAttributes(&attrs))) attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    in_id_ = 0;
    out_id_ = 0;
    is_async_ = false;
    hardware_ = false;
    const unsigned hw_threads = std::thread::hardware_concurrency();
    const uint32_t workers = std::clamp<uint32_t>(hw_threads ? hw_threads / 2 : 2u, 2u, 6u);
    set_u32(CODECAPI_AVEncNumWorkerThreads, workers);
    if (!configure_common_types_and_start()) {
      reset_transform_state();
      return false;
    }
    std::cout << "ENCODER MediaFoundation Software H264 " << codec_.width << "x" << codec_.height
              << " target=" << fps_ << " threads=" << workers << '\n';
    return true;
  }

  int32_t build_dxgi_sample(webrtc::I420BufferInterface* i420, Microsoft::WRL::ComPtr<IMFSample>& sample) {
    // Only the encode thread claims slots. Only the MF callback releases them.
    const auto available = std::find_if(d3d_tex_pool_.begin(), d3d_tex_pool_.end(),
        [](const auto& slot) { return slot && !slot->busy.load(std::memory_order_acquire); });
    if (available == d3d_tex_pool_.end()) return WEBRTC_VIDEO_CODEC_NO_OUTPUT;
    const auto& slot = *available;
    const DWORD w = codec_.width, h = codec_.height;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (failed(d3d_ctx_->Map(d3d_staging_.Get(), 0, D3D11_MAP_WRITE, 0, &mapped)))
      return WEBRTC_VIDEO_CODEC_ERROR;
    auto* dst = static_cast<uint8_t*>(mapped.pData);
    const int cvt = libyuv::I420ToNV12(i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(),
                                       i420->DataV(), i420->StrideV(), dst, int(mapped.RowPitch),
                                       dst + size_t(mapped.RowPitch) * h, int(mapped.RowPitch), int(w), int(h));
    d3d_ctx_->Unmap(d3d_staging_.Get(), 0);
    if (cvt != 0) return WEBRTC_VIDEO_CODEC_ERROR;
    d3d_ctx_->CopyResource(slot->texture.Get(), d3d_staging_.Get());
    d3d_ctx_->Flush();
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    Microsoft::WRL::ComPtr<IMFTrackedSample> tracked;
    if (device_removed() ||
        failed(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), slot->texture.Get(), 0, FALSE, &buffer)) ||
        failed(buffer->SetCurrentLength(w * h * 3 / 2)) ||
        failed(MFCreateTrackedSample(&tracked)) || failed(tracked.As(&sample)) ||
        failed(sample->AddBuffer(buffer.Get())) || failed(tracked->SetAllocator(slot.Get(), nullptr)))
      return WEBRTC_VIDEO_CODEC_ERROR;
    // Both tracked and sample are still strong references at this point.
    slot->busy.store(true, std::memory_order_release);
    return WEBRTC_VIDEO_CODEC_OK;
  }

  Microsoft::WRL::ComPtr<IMFSample> build_input_sample(webrtc::I420BufferInterface* i420) {
    const DWORD w = codec_.width, h = codec_.height;
    const DWORD nv12_bytes = w * h * 3 / 2;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(nv12_bytes, &buf))) return nullptr;
    BYTE* dst = nullptr;
    if (FAILED(buf->Lock(&dst, nullptr, nullptr))) return nullptr;
    const int cvt = libyuv::I420ToNV12(i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(),
                                       i420->DataV(), i420->StrideV(), dst, int(w), dst + size_t(w) * h, int(w),
                                       int(w), int(h));
    buf->Unlock();
    if (cvt != 0 || FAILED(buf->SetCurrentLength(nv12_bytes))) return nullptr;
    Microsoft::WRL::ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || FAILED(sample->AddBuffer(buf.Get()))) return nullptr;
    return sample;
  }

  bool pump_events() {
    if (!event_gen_) return true;
    for (;;) {
      Microsoft::WRL::ComPtr<IMFMediaEvent> ev;
      const HRESULT hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
      if (hr == MF_E_NO_EVENTS_AVAILABLE) return true;
      if (failed(hr) || !ev) return false;
      MediaEventType type = MEUnknown;
      HRESULT status = S_OK;
      if (failed(ev->GetStatus(&status)) || failed(status) || failed(ev->GetType(&type)) ||
          type == MEError) return false;
      if (type == METransformNeedInput) ++need_input_;
      else if (type == METransformHaveOutput) ++have_output_;
    }
  }

  int32_t wait_for_async_input(int max_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
    for (;;) {
      if (!pump_events()) return WEBRTC_VIDEO_CODEC_ERROR;
      if (have_output_ > 0) {
        const auto rc = drain_output();
        if (rc != WEBRTC_VIDEO_CODEC_OK) return rc;
      }
      if (need_input_ > 0) return WEBRTC_VIDEO_CODEC_OK;
      if (std::chrono::steady_clock::now() >= deadline) return WEBRTC_VIDEO_CODEC_NO_OUTPUT;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  bool wait_for_async_output(int max_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
    for (;;) {
      if (!pump_events()) return false;
      if (have_output_ > 0 || std::chrono::steady_clock::now() >= deadline) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  HRESULT set_u32(const GUID& prop, uint32_t value) {
    if (!codec_api_) return E_NOINTERFACE;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = value;
    const HRESULT hr = codec_api_->SetValue(&prop, &v);
    VariantClear(&v);
    if (d3d_device_lost(hr)) device_lost_ = true;
    return hr;
  }

  HRESULT set_bool(const GUID& prop, bool value) {
    if (!codec_api_) return E_NOINTERFACE;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    const HRESULT hr = codec_api_->SetValue(&prop, &v);
    VariantClear(&v);
    if (d3d_device_lost(hr)) device_lost_ = true;
    return hr;
  }

  int32_t drain_output() {
    for (;;) {
      if (is_async_) {
        if (!pump_events()) return WEBRTC_VIDEO_CODEC_ERROR;
        if (have_output_ <= 0) return WEBRTC_VIDEO_CODEC_OK;
      }
      MFT_OUTPUT_DATA_BUFFER out{};
      out.dwStreamID = out_id_;
      Microsoft::WRL::ComPtr<IMFSample> alloc_sample;
      const bool mft_provides = (out_info_.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
      if (!mft_provides) {
        const DWORD cap = std::max<DWORD>(out_info_.cbSize, DWORD(codec_.width) * codec_.height * 2);
        Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateMemoryBuffer(cap, &buf)) || FAILED(MFCreateSample(&alloc_sample)) ||
            FAILED(alloc_sample->AddBuffer(buf.Get()))) {
          return WEBRTC_VIDEO_CODEC_ERROR;
        }
        out.pSample = alloc_sample.Get();
      }
      DWORD status = 0;
      const HRESULT hr = transform_->ProcessOutput(0, 1, &out, &status);
      if (is_async_ && have_output_ > 0) --have_output_;
      Microsoft::WRL::ComPtr<IMFCollection> events;
      events.Attach(out.pEvents);
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (FAILED(transform_->GetOutputStreamInfo(out_id_, &out_info_))) return WEBRTC_VIDEO_CODEC_ERROR;
        load_sequence_header();
        continue;
      }
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return WEBRTC_VIDEO_CODEC_OK;
      if (failed(hr)) return WEBRTC_VIDEO_CODEC_ERROR;

      Microsoft::WRL::ComPtr<IMFSample> sample;
      if (mft_provides) sample.Attach(out.pSample);
      else sample = alloc_sample;
      if (!sample) continue;

      Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
      if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return WEBRTC_VIDEO_CODEC_ERROR;
      BYTE* data = nullptr;
      DWORD len = 0;
      if (FAILED(buf->Lock(&data, nullptr, &len))) return WEBRTC_VIDEO_CODEC_ERROR;
      std::vector<uint8_t> bytes(data, data + len);
      buf->Unlock();
      if (bytes.empty()) continue;

      bool has_sps = false, has_idr = false;
      size_t sps_pos = bytes.size();
      update_sps_pps_and_flags(bytes, has_sps, has_idr, sps_pos);
      UINT32 clean_point = 0;
      const bool is_clean = SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_point)) && clean_point != 0;
      const bool idr = has_idr || is_clean;

      if (has_sps && sps_pos > 0) {
        bytes.erase(bytes.begin(), bytes.begin() + ptrdiff_t(sps_pos));
      } else if (idr && !has_sps && !sps_pps_.empty()) {
        std::vector<uint8_t> combined;
        combined.reserve(sps_pps_.size() + bytes.size());
        combined.insert(combined.end(), sps_pps_.begin(), sps_pps_.end());
        combined.insert(combined.end(), bytes.begin(), bytes.end());
        bytes.swap(combined);
      }

      FrameMeta meta{};
      LONGLONG out_ts = -1;
      bool matched = false;
      const bool timestamped = SUCCEEDED(sample->GetSampleTime(&out_ts));
      if (timestamped) {
        for (auto it = pending_meta_.begin(); it != pending_meta_.end(); ++it) {
          if (it->first == out_ts) {
            meta = it->second;
            pending_meta_.erase(pending_meta_.begin(), std::next(it));
            matched = true;
            break;
          }
        }
      }
      // Low-latency mode disables B pictures. FIFO is safe only if this
      // transform omitted the timestamp, never for an unknown explicit PTS.
      if (!matched && (timestamped || pending_meta_.empty())) {
        std::cerr << "RDPT_ENCODER unmatched_output timestamp=" << out_ts << '\n';
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
      if (!matched) {
        meta = pending_meta_.front().second;
        pending_meta_.pop_front();
      }

      webrtc::EncodedImage encoded;
      encoded.SetEncodedData(webrtc::EncodedImageBuffer::Create(bytes.data(), bytes.size()));
      encoded._encodedWidth = codec_.width;
      encoded._encodedHeight = codec_.height;
      encoded.SetRtpTimestamp(meta.rtp_ts);
      encoded.capture_time_ms_ = meta.capture_ms;
      encoded.ntp_time_ms_ = meta.ntp_ms;
      encoded.rotation_ = meta.rotation;
      encoded.SetPlayoutDelay(webrtc::VideoPlayoutDelay(webrtc::TimeDelta::Zero(), webrtc::TimeDelta::Millis(20)));
      encoded._frameType = idr ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;

      webrtc::CodecSpecificInfo info{};
      info.codecType = webrtc::kVideoCodecH264;
      info.codecSpecific.H264.packetization_mode = webrtc::H264PacketizationMode::NonInterleaved;
      info.codecSpecific.H264.idr_frame = idr;
      output_submission_ = meta.submission;
      if (callback_->OnEncodedImage(encoded, &info).error != webrtc::EncodedImageCallback::Result::OK) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
      progress_.output();
    }
  }

  static size_t find_start_code(const std::vector<uint8_t>& data, size_t from, size_t& sc_len) {
    for (size_t i = from; i + 3 < data.size(); ++i) {
      if (data[i] == 0 && data[i + 1] == 0) {
        if (data[i + 2] == 1) { sc_len = 3; return i; }
        if (i + 4 < data.size() && data[i + 2] == 0 && data[i + 3] == 1) { sc_len = 4; return i; }
      }
    }
    if (from + 2 < data.size()) {
      for (size_t i = std::max(from, data.size() > 3 ? data.size() - 3 : 0); i + 2 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) { sc_len = 3; return i; }
      }
    }
    return data.size();
  }

  void load_sequence_header() {
    if (!transform_) return;
    Microsoft::WRL::ComPtr<IMFMediaType> cur;
    if (FAILED(transform_->GetOutputCurrentType(out_id_, &cur))) return;
    UINT32 blob_size = 0;
    if (FAILED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blob_size)) || blob_size < 4 || blob_size > 4096) return;
    std::vector<uint8_t> hdr(blob_size);
    if (FAILED(cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, hdr.data(), blob_size, &blob_size))) return;
    hdr.resize(blob_size);
    bool has_sps = false, has_idr = false;
    size_t sps_pos = hdr.size();
    update_sps_pps_and_flags(hdr, has_sps, has_idr, sps_pos);
  }

  void update_sps_pps_and_flags(const std::vector<uint8_t>& bytes, bool& has_sps, bool& has_idr, size_t& sps_pos) {
    size_t sc_len = 0;
    size_t pos = find_start_code(bytes, 0, sc_len);
    std::vector<uint8_t> new_param_sets;
    while (pos < bytes.size()) {
      const size_t nal_start = pos + sc_len;
      size_t next_sc = 0;
      const size_t next = find_start_code(bytes, nal_start, next_sc);
      if (nal_start < next) {
        const uint8_t nal_type = bytes[nal_start] & 0x1F;
        if (nal_type == 7) {
          if (!has_sps) { has_sps = true; sps_pos = pos; }
          new_param_sets.insert(new_param_sets.end(), bytes.begin() + ptrdiff_t(pos), bytes.begin() + ptrdiff_t(next));
        } else if (nal_type == 8) {
          new_param_sets.insert(new_param_sets.end(), bytes.begin() + ptrdiff_t(pos), bytes.begin() + ptrdiff_t(next));
        } else if (nal_type == 5) {
          has_idr = true;
        }
      }
      pos = next;
      sc_len = next_sc;
    }
    if (!new_param_sets.empty()) sps_pps_.swap(new_param_sets);
  }

  static constexpr size_t kD3dPoolSize = 4;
  bool gate_keyframes_ = false, force_software_ = false;
  Microsoft::WRL::ComPtr<IMFActivate> activate_;
  Microsoft::WRL::ComPtr<IMFTransform> transform_;
  Microsoft::WRL::ComPtr<IMFMediaEventGenerator> event_gen_;
  Microsoft::WRL::ComPtr<ICodecAPI> codec_api_;
  Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgi_mgr_;
  Microsoft::WRL::ComPtr<ID3D11Device> d3d_dev_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_ctx_;
  std::array<Microsoft::WRL::ComPtr<InputSlot>, kD3dPoolSize> d3d_tex_pool_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_staging_;
  MFT_OUTPUT_STREAM_INFO out_info_{};
  DWORD in_id_ = 0, out_id_ = 0;
  webrtc::VideoCodec codec_{};
  webrtc::EncodedImageCallback* callback_ = nullptr;
  rdpplus::KeyframeGate keyframes_gate_;
  std::vector<uint8_t> sps_pps_;
  std::deque<std::pair<LONGLONG, FrameMeta>> pending_meta_;
  LONGLONG sample_time_ = 0;
  uint32_t init_fps_ = 60, fps_ = 60, bitrate_ = 4000000, applied_mft_bps_ = 0;
  int need_input_ = 0, have_output_ = 0;
  bool com_ = false, mf_ = false, first_ = true, paused_ = false, publish_network_stats_ = true;
  EncoderProgress progress_;
  bool hardware_ = false, is_async_ = false;
  bool pending_key_ = false, fell_back_to_software_ = false;
  mutable std::mutex hevc_mutex_;
  bool hevc_requested_ = false, is_hevc_ = false, session_started_ = false;
  std::atomic<double> encode_ms_ewma_{0.0};
};
