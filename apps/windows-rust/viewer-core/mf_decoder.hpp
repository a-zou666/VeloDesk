#pragma once
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <d3d11_1.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include "frame_progress.hpp"
#include <memory>
#include <functional>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video/i420_buffer.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "libyuv.h"
namespace viewer_mf {
using Microsoft::WRL::ComPtr;
inline void check(HRESULT h,const char* operation){if(FAILED(h)){std::ostringstream s;s<<operation<<" HRESULT=0x"<<std::hex<<uint32_t(h);throw std::runtime_error(s.str());}}
using Clock=std::chrono::steady_clock;
inline double ms(Clock::time_point t){return std::chrono::duration<double,std::milli>(Clock::now()-t).count();}
struct Metrics {std::vector<double> decode_ms,readback_ms,convert_ms;unsigned frames=0;bool d3d11=false,video_processor=false;UINT bind=0,misc=0,array=0;HRESULT direct_shared=E_PENDING;};
inline std::mutex metrics_mutex;
inline Metrics metrics;
struct MetricsWindow{std::mutex mutex;Metrics samples;};
inline void record(std::vector<double>& values,double value,unsigned count){if(values.size()<1024)values.push_back(value);else values[(count-1)%1024]=value;}

// Small thread-safe buffer pool so 1080p/1600p RGBA frames avoid 500 MB/s VirtualAlloc/zero-fill churn.
class RgbaPool {
 public:
  std::vector<uint8_t> acquire(size_t bytes) {
    std::lock_guard lock(mutex_);
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      if (it->capacity() >= bytes) {
        std::vector<uint8_t> buf = std::move(*it);
        free_.erase(it);
        buf.resize(bytes);
        return buf;
      }
    }
    return std::vector<uint8_t>(bytes);
  }
  void release(std::vector<uint8_t>&& buf) {
    if (buf.capacity() < 64 * 1024 || buf.capacity() > 64 * 1024 * 1024) return;
    std::lock_guard lock(mutex_);
    if (free_.size() < 4) {
      buf.clear();
      free_.push_back(std::move(buf));
    }
  }
 private:
  std::mutex mutex_;
  std::vector<std::vector<uint8_t>> free_;
};
inline RgbaPool& rgba_pool() {
  static RgbaPool pool;
  return pool;
}

struct Pixels {
  std::shared_ptr<void> owner;
  uint8_t* data = nullptr;
};
using AllocatePixels = std::function<Pixels(uint32_t, uint32_t)>;
inline Pixels pooled_pixels(uint32_t w, uint32_t h) {
  auto storage = std::shared_ptr<std::vector<uint8_t>>(
      new std::vector<uint8_t>(rgba_pool().acquire(size_t(w) * h * 4)),
      [](std::vector<uint8_t>* p) { rgba_pool().release(std::move(*p)); delete p; });
  return {storage, storage->data()};
}

// Viewer-only synchronous Microsoft H264 MFT with a D3D11 device manager.
// Software output is an error: the probe must prove DXVA output, not infer it.
class Decoder final:public webrtc::VideoDecoder {
 public:
  enum class Codec { h264, hevc };
  using RgbaCallback = std::function<void(uint32_t, uint32_t, int64_t, Pixels)>;
  using OutputFilter = std::function<bool(uint32_t, bool)>;
  // Hardware HEVC transforms require MF_TRANSFORM_ASYNC_UNLOCK and an
  // event-driven input/output loop. This decoder only drives synchronous MFTs.
  static constexpr bool hevc_available() { return false; }
  explicit Decoder(std::shared_ptr<MetricsWindow> window=nullptr):window_(std::move(window)){}
  void prewarm(Codec codec) {
    Release();
    set_codec(codec);
    Configure(Settings());
    open();
  }
  void set_allocator(AllocatePixels alloc) { allocate_ = std::move(alloc); }
  void set_output_filter(OutputFilter filter) { filter_ = std::move(filter); }
  int32_t decode_rdpt(const webrtc::EncodedImage& image, uint32_t frame_id, bool final_static) {
    return decode_sample(image, frame_id, final_static);
  }
  ~Decoder() override{Release();}
  bool Configure(const Settings&) override {Release();configured_=true;codec_locked_=true;return true;}
  void set_codec(Codec c){if(!codec_locked_&&!transform_)codec_=c;}
  void set_rgba_callback(RgbaCallback cb){rgba_callback_=std::move(cb);}
  Codec codec()const{return codec_;}
  int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* c) override {callback_=c;return WEBRTC_VIDEO_CODEC_OK;}
  DecoderInfo GetDecoderInfo()const override{return {"Media Foundation H264 / D3D11",hardware_};}
  int32_t Decode(const webrtc::EncodedImage& image,int64_t)override {
    return decode_sample(image, std::nullopt, false);
  }
  int32_t decode_sample(const webrtc::EncodedImage& image, std::optional<uint32_t> frame_id, bool final_static) {
    try {
      if(!configured_||(!callback_&&!rgba_callback_))return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
      if(!transform_)open();
      ComPtr<IMFMediaBuffer> buffer;check(MFCreateMemoryBuffer(DWORD(image.size()),&buffer),"MFCreateMemoryBuffer");
      BYTE* data=nullptr;check(buffer->Lock(&data,nullptr,nullptr),"input Lock");memcpy(data,image.data(),image.size());check(buffer->Unlock(),"input Unlock");check(buffer->SetCurrentLength(DWORD(image.size())),"input length");
      ComPtr<IMFSample> sample;check(MFCreateSample(&sample),"MFCreateSample");check(sample->AddBuffer(buffer.Get()),"AddBuffer");
      // Do not derive RDPT PTS from a wrapping 32-bit RTP clock.
      const LONGLONG time = frame_id ? (++sample_seq_ * 10000000 / 60)
                                     : LONGLONG(image.RtpTimestamp()) * 10000000 / 90000;
      check(sample->SetSampleTime(time),"SetSampleTime");
      check(sample->SetSampleDuration(10000000/60),"SetSampleDuration");
      const auto started = Clock::now();
      check(transform_->ProcessInput(0,sample.Get(),0),"ProcessInput");
      pending_.push({time, image.RtpTimestamp(), frame_id, final_static, started});
      if (++without_output_ > 64) throw std::runtime_error("MF stalled for 64 inputs, need key frame");
      output();return WEBRTC_VIDEO_CODEC_OK;
    }catch(const std::exception& e){last_error=e.what();std::cerr<<"MF_DECODER_ERROR "<<last_error<<'\n';return WEBRTC_VIDEO_CODEC_ERROR;}
  }
  int32_t Release()override {cleanup_open_state();configured_=false;codec_locked_=false;return WEBRTC_VIDEO_CODEC_OK;}
  std::string last_error;
 private:
  void open(){
    if(codec_!=Codec::h264)throw std::runtime_error("Asynchronous HEVC decoding is unsupported");
    codec_locked_=true;
    try {
    HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);if(hr==S_OK||hr==S_FALSE)com_=true;else if(hr!=RPC_E_CHANGED_MODE)check(hr,"CoInitializeEx");
    ComPtr<IDXGIFactory1> factory;check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"DXGI factory");
    ComPtr<IDXGIAdapter1> adapter;
    for(UINT i=0;;i++){ComPtr<IDXGIAdapter1> a;hr=factory->EnumAdapters1(i,&a);if(hr==DXGI_ERROR_NOT_FOUND)throw std::runtime_error("Hardware DXGI adapter not found");check(hr,"EnumAdapters1");DXGI_ADAPTER_DESC1 d{};check(a->GetDesc1(&d),"GetDesc1");if(!(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)){adapter=a;break;}}
    check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT|D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device_,nullptr,&context_),"D3D11CreateDevice");
    ComPtr<ID3D10Multithread> multi;check(device_.As(&multi),"ID3D10Multithread");multi->SetMultithreadProtected(TRUE);
    UINT reset=0;check(MFCreateDXGIDeviceManager(&reset,&manager_),"MFCreateDXGIDeviceManager");check(manager_->ResetDevice(device_.Get(),reset),"ResetDevice");
    check(CoCreateInstance(CLSID_CMSH264DecoderMFT,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&transform_)),"CMSH264DecoderMFT");
    ComPtr<IMFAttributes> attributes;check(transform_->GetAttributes(&attributes),"GetAttributes");UINT aware=0;check(attributes->GetUINT32(MF_SA_D3D11_AWARE,&aware),"D3D11 aware");if(!aware)throw std::runtime_error("H264 MFT not D3D11 aware");
    check(attributes->SetUINT32(MF_LOW_LATENCY,TRUE),"MF_LOW_LATENCY");
    check(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,reinterpret_cast<ULONG_PTR>(manager_.Get())),"SET_D3D_MANAGER");
    ComPtr<IMFMediaType> input;check(MFCreateMediaType(&input),"input media type");check(input->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video),"input major");check(input->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_H264),"input video subtype");check(input->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive),"input progressive");
    check(transform_->SetInputType(0,input.Get(),0),"SetInputType video");
    check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0),"BEGIN_STREAMING");check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0),"START_OF_STREAM");
    } catch (...) { cleanup_open_state(); throw; }
  }
  void cleanup_open_state(){transform_.Reset();manager_.Reset();reset_video_processor();vp_disabled_=false;staging_={};without_output_=0;context_.Reset();device_.Reset();pending_.clear();hardware_=false;if(com_){CoUninitialize();com_=false;}}
  void select_output(){
    for(DWORD i=0;;++i){ComPtr<IMFMediaType> type;HRESULT hr=transform_->GetOutputAvailableType(0,i,&type);if(hr==MF_E_NO_MORE_TYPES)throw std::runtime_error("No NV12 output type");check(hr,"GetOutputAvailableType");GUID subtype{};check(type->GetGUID(MF_MT_SUBTYPE,&subtype),"output subtype");if(subtype!=MFVideoFormat_NV12)continue;
      check(transform_->SetOutputType(0,type.Get(),0),"SetOutputType NV12");check(MFGetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,&width_,&height_),"output size");MFVideoArea aperture{};UINT32 aperture_size=0;HRESULT aperture_result=type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,reinterpret_cast<UINT8*>(&aperture),sizeof(aperture),&aperture_size);crop_x_=crop_y_=0;if(aperture_result!=MF_E_ATTRIBUTENOTFOUND){check(aperture_result,"display aperture");if(aperture_size!=sizeof(aperture)||aperture.OffsetX.fract||aperture.OffsetY.fract||aperture.OffsetX.value<0||aperture.OffsetY.value<0||aperture.OffsetX.value%2||aperture.OffsetY.value%2||aperture.Area.cx<=0||aperture.Area.cy<=0||UINT(aperture.OffsetX.value+aperture.Area.cx)>width_||UINT(aperture.OffsetY.value+aperture.Area.cy)>height_)throw std::runtime_error("Invalid NV12 display aperture");crop_x_=aperture.OffsetX.value;crop_y_=aperture.OffsetY.value;width_=aperture.Area.cx;height_=aperture.Area.cy;}std::cout<<"MF_VISIBLE_SIZE "<<width_<<"x"<<height_<<"\n";return;}
  }
  struct Stage {
    ComPtr<ID3D11Texture2D> texture;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  };
  struct Mapping {
    ID3D11DeviceContext* context;
    ID3D11Texture2D* texture;
    D3D11_MAPPED_SUBRESOURCE view{};
    Mapping(ID3D11DeviceContext* c, ID3D11Texture2D* t) : context(c), texture(t) {
      check(c->Map(t, 0, D3D11_MAP_READ, 0, &view), "Map video readback");
    }
    ~Mapping() { context->Unmap(texture, 0); }
  };
  void copy_stage(Stage& stage, ID3D11Texture2D* src, UINT index) {
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    if (!stage.texture || stage.width != d.Width || stage.height != d.Height || stage.format != d.Format) {
      d.ArraySize = d.MipLevels = 1;
      d.Usage = D3D11_USAGE_STAGING; d.BindFlags = d.MiscFlags = 0;
      d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      stage.texture.Reset();
      check(device_->CreateTexture2D(&d, nullptr, &stage.texture), "Video staging");
      stage.width = d.Width; stage.height = d.Height; stage.format = d.Format;
    }
    context_->CopySubresourceRegion(stage.texture.Get(), 0, 0, 0, 0, src, index, nullptr);
  }
  void reset_video_processor() {
    vp_out_.Reset(); bgra_.Reset(); vp_.Reset(); vp_enum_.Reset();
    video_context_.Reset(); video_device_.Reset();
  }
  void blit_bgra(ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc, UINT slice) {
    const std::array<UINT, 6> geometry{desc.Width, desc.Height, crop_x_, crop_y_, width_, height_};
    if (!vp_ || geometry != vp_geometry_) {
      reset_video_processor();
      check(device_.As(&video_device_), "D3D11 video device");
      check(context_.As(&video_context_), "D3D11 video context");
      D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
      content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      content.InputFrameRate = content.OutputFrameRate = {60, 1};
      content.InputWidth = desc.Width; content.InputHeight = desc.Height;
      content.OutputWidth = width_; content.OutputHeight = height_;
      content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
      check(video_device_->CreateVideoProcessorEnumerator(&content, &vp_enum_), "VideoProcessor enumerator");
      UINT flags = 0;
      check(vp_enum_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &flags), "VP NV12 support");
      if (!(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) throw std::runtime_error("VP lacks NV12 input");
      check(vp_enum_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &flags), "VP BGRA support");
      if (!(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) throw std::runtime_error("VP lacks BGRA output");
      check(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_), "VideoProcessor");
      D3D11_TEXTURE2D_DESC out{};
      out.Width = width_; out.Height = height_; out.MipLevels = out.ArraySize = out.SampleDesc.Count = 1;
      out.Format = DXGI_FORMAT_B8G8R8A8_UNORM; out.BindFlags = D3D11_BIND_RENDER_TARGET;
      check(device_->CreateTexture2D(&out, nullptr, &bgra_), "VP BGRA texture");
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
      ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      check(video_device_->CreateVideoProcessorOutputView(bgra_.Get(), vp_enum_.Get(), &ov, &vp_out_), "VP output");
      const RECT src{LONG(crop_x_), LONG(crop_y_), LONG(crop_x_+width_), LONG(crop_y_+height_)};
      const RECT dst{0, 0, LONG(width_), LONG(height_)};
      video_context_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
      video_context_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src);
      video_context_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst);
      video_context_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst);
      video_context_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
      video_context_->VideoProcessorSetOutputAlphaFillMode(vp_.Get(), D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE, 0);
      vp_geometry_ = geometry;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    iv.Texture2D.ArraySlice = slice;
    ComPtr<ID3D11VideoProcessorInputView> input;
    check(video_device_->CreateVideoProcessorInputView(texture, vp_enum_.Get(), &iv, &input), "VP input");
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE; stream.pInputSurface = input.Get();
    check(video_context_->VideoProcessorBlt(vp_.Get(), vp_out_.Get(), 0, 1, &stream), "VideoProcessorBlt");
  }
  void output(){
    for(;;){
      MFT_OUTPUT_DATA_BUFFER out{};DWORD status=0;HRESULT hr=transform_->ProcessOutput(0,1,&out,&status);ComPtr<IMFCollection> events;events.Attach(out.pEvents);
      if(hr==MF_E_TRANSFORM_STREAM_CHANGE||hr==MF_E_TRANSFORM_TYPE_NOT_SET){select_output();continue;}
      if(hr==MF_E_TRANSFORM_NEED_MORE_INPUT)return;
      check(hr,"ProcessOutput");ComPtr<IMFSample> sample;sample.Attach(out.pSample);if(!sample)throw std::runtime_error("MFT returned no sample");
      LONGLONG time=0;
      check(sample->GetSampleTime(&time),"output timestamp");
      const auto pending = pending_.take(time);
      // Never guess from FIFO order. The caller resets and requests an IDR on
      // a missing/unknown timestamp, so even a broken MFT can resynchronize.
      if (!pending) throw std::runtime_error("Unmatched MF output PTS, need key frame");
      without_output_ = 0;
      const auto rtp = pending->rtp;
      const auto decode_started = pending->started;
      ComPtr<IMFMediaBuffer> buffer;check(sample->GetBufferByIndex(0,&buffer),"output buffer");ComPtr<IMFDXGIBuffer> dxgi;check(buffer.As(&dxgi),"hardware IMFDXGIBuffer required");ComPtr<ID3D11Texture2D> texture;check(dxgi->GetResource(IID_PPV_ARGS(&texture)),"D3D11 output texture");UINT subresource=0;check(dxgi->GetSubresourceIndex(&subresource),"output subresource");
      D3D11_TEXTURE2D_DESC desc{};texture->GetDesc(&desc);if(desc.Format!=DXGI_FORMAT_NV12||!(desc.BindFlags&D3D11_BIND_DECODER))throw std::runtime_error("Output is not an NV12 decoder surface");hardware_=true;
      if (!width_ || !height_ || width_ > 16384 || height_ > 16384 || desc.Height % 2 ||
          size_t(crop_x_) + width_ > desc.Width || size_t(crop_y_) + height_ > desc.Height ||
          desc.MipLevels != 1 || subresource >= desc.ArraySize)
        throw std::runtime_error("Invalid NV12 surface bounds");
      const double decode = ms(decode_started);
      const auto read_started = Clock::now();
      auto& stage = staging_[stage_index_++ % staging_.size()];
      auto visible = [&] {
        return !pending->frame_id || !filter_ || filter_(*pending->frame_id, pending->final_static);
      };
      if (rgba_callback_) {
        auto rgba = allocate_ ? allocate_(width_, height_) : pooled_pixels(width_, height_);
        if (!rgba.data || !rgba.owner) throw std::runtime_error("Missing pixel buffer");
        bool bgra = false;
        if (!vp_disabled_) {
          try {
            blit_bgra(texture.Get(), desc, subresource);
            copy_stage(stage, bgra_.Get(), 0);
            bgra = true;
          } catch (const std::exception& error) {
            // A driver can decode NV12 but lack VP input/output view support.
            // Retry this same frame through the CPU and remember the failure.
            std::cerr << "MF_VIDEO_PROCESSOR_FALLBACK " << error.what() << '\n';
            reset_video_processor();
            vp_disabled_ = true;
          }
        }
        if (!bgra) copy_stage(stage, texture.Get(), subresource);
        double convert;
        {
          Mapping mapped(context_.Get(), stage.texture.Get());
          const auto convert_started = Clock::now();
          const auto* base = static_cast<const uint8_t*>(mapped.view.pData);
          const int stride = int(mapped.view.RowPitch);
          if (mapped.view.RowPitch < (bgra ? width_*4 : desc.Width))
            throw std::runtime_error("Invalid video row pitch");
          // Slint expects byte-order RGBA. Swizzle directly into its writable
          // lease during readback, without an intermediate CPU image.
          const int result = bgra
              ? libyuv::ARGBToABGR(base, stride, rgba.data, width_*4, width_, height_)
              : libyuv::NV12ToABGR(base + size_t(crop_y_)*stride + crop_x_, stride,
                    base + size_t(desc.Height + crop_y_/2)*stride + crop_x_, stride,
                    rgba.data, width_*4, width_, height_);
          if (result) throw std::runtime_error("Video pixel transfer failed");
          convert = ms(convert_started);
        }
        const double readback = std::max(0.0, ms(read_started)-convert);
        {
          auto& mutex = window_ ? window_->mutex : metrics_mutex;
          auto& m = window_ ? window_->samples : viewer_mf::metrics;
          std::lock_guard lock(mutex);
          ++m.frames; m.d3d11 = true; m.video_processor = bgra;
          m.bind = desc.BindFlags; m.misc = desc.MiscFlags; m.array = desc.ArraySize;
          record(m.decode_ms, decode, m.frames);
          record(m.readback_ms, readback, m.frames);
          record(m.convert_ms, convert, m.frames);
        }
        if (visible()) rgba_callback_(width_, height_, time/10, std::move(rgba));
        continue;
      }
      auto pixels = webrtc::I420Buffer::Create(width_, height_);
      copy_stage(stage, texture.Get(), subresource);
      {
        Mapping mapped(context_.Get(), stage.texture.Get());
        const auto* y = static_cast<const uint8_t*>(mapped.view.pData);
        const int stride = int(mapped.view.RowPitch);
        if (mapped.view.RowPitch < desc.Width ||
            libyuv::NV12ToI420(y+size_t(crop_y_)*stride+crop_x_, stride,
                y+size_t(desc.Height+crop_y_/2)*stride+crop_x_, stride,
                pixels->MutableDataY(), pixels->StrideY(), pixels->MutableDataU(), pixels->StrideU(),
                pixels->MutableDataV(), pixels->StrideV(), width_, height_))
          throw std::runtime_error("NV12ToI420 failed");
      }
      if (!visible()) continue;
      const double readback=ms(read_started);
      {auto& mutex=window_?window_->mutex:metrics_mutex;auto& metrics=window_?window_->samples:viewer_mf::metrics;std::lock_guard lock(mutex);if(metrics.frames==0){ComPtr<IDXGIResource1> shared;hr=texture.As(&shared);HANDLE handle=nullptr;if(SUCCEEDED(hr))hr=shared->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ,nullptr,&handle);metrics.direct_shared=hr;if(handle)CloseHandle(handle);metrics.bind=desc.BindFlags;metrics.misc=desc.MiscFlags;metrics.array=desc.ArraySize;}metrics.frames++;metrics.d3d11=true;record(metrics.decode_ms,decode,metrics.frames);record(metrics.readback_ms,readback,metrics.frames);}
      auto frame=webrtc::VideoFrame::Builder().set_video_frame_buffer(pixels).set_rtp_timestamp(rtp).build();callback_->Decoded(frame);
    }
  }
  std::shared_ptr<MetricsWindow> window_;
  webrtc::DecodedImageCallback* callback_=nullptr;
  RgbaCallback rgba_callback_;
  ComPtr<IMFTransform> transform_;ComPtr<IMFDXGIDeviceManager> manager_;ComPtr<ID3D11Device> device_;ComPtr<ID3D11DeviceContext> context_;
  std::array<Stage, 2> staging_{};
  size_t stage_index_ = 0;
  std::array<UINT, 6> vp_geometry_{};
  ComPtr<ID3D11VideoDevice> video_device_;
  ComPtr<ID3D11VideoContext> video_context_;
  ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
  ComPtr<ID3D11VideoProcessor> vp_;
  ComPtr<ID3D11VideoProcessorOutputView> vp_out_;
  ComPtr<ID3D11Texture2D> bgra_;
  bool vp_disabled_ = false;
  AllocatePixels allocate_;
  OutputFilter filter_;
  UINT crop_x_=0,crop_y_=0,width_=0,height_=0;bool com_=false,configured_=false,hardware_=false,codec_locked_=false;Codec codec_=Codec::h264;
  viewer_rdpt::SampleRing pending_;
  int64_t sample_seq_ = 0;
  unsigned without_output_ = 0;
};
class Factory final:public webrtc::VideoDecoderFactory {
 public:
  explicit Factory(std::shared_ptr<MetricsWindow> window=nullptr):window_(std::move(window)){}
  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats()const override{
    auto formats=builtin_->GetSupportedFormats();
    std::erase_if(formats,[](const auto& f){return f.name=="H265"||f.name=="HEVC";});
    formats.push_back(webrtc::SdpVideoFormat("H264",{
        {"profile-level-id","42e033"},{"level-asymmetry-allowed","1"},{"packetization-mode","1"}}));
    return formats;
  }
  std::unique_ptr<webrtc::VideoDecoder> Create(const webrtc::Environment& env,const webrtc::SdpVideoFormat& f)override{if(f.name=="H264")return std::make_unique<Decoder>(window_);return builtin_->Create(env,f);}
 private:std::shared_ptr<MetricsWindow> window_;std::unique_ptr<webrtc::VideoDecoderFactory> builtin_=webrtc::CreateBuiltinVideoDecoderFactory();
};
}
