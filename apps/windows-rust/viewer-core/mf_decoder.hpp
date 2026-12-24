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
#include <map>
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
struct Metrics {std::vector<double> decode_ms,readback_ms,convert_ms;unsigned frames=0;bool d3d11=false;UINT bind=0,misc=0,array=0;HRESULT direct_shared=E_PENDING;};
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

inline bool probe_hevc_available(){
  HRESULT co=CoInitializeEx(nullptr,COINIT_MULTITHREADED);const bool uninit=(co==S_OK||co==S_FALSE);if(FAILED(co)&&co!=RPC_E_CHANGED_MODE)return false;
  HRESULT startup=MFStartup(MF_VERSION,MFSTARTUP_LITE);if(FAILED(startup)){if(uninit)CoUninitialize();return false;}
  IMFActivate** activates=nullptr;UINT32 count=0;MFT_REGISTER_TYPE_INFO input{MFMediaType_Video,MFVideoFormat_HEVC};
  HRESULT hr=MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,MFT_ENUM_FLAG_HARDWARE|MFT_ENUM_FLAG_SORTANDFILTER,&input,nullptr,&activates,&count);bool found=false;
  if(SUCCEEDED(hr))for(UINT32 i=0;i<count&&!found;++i){ComPtr<IMFTransform> transform;ComPtr<IMFAttributes> attrs;if(SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&transform)))&&SUCCEEDED(transform->GetAttributes(&attrs))){UINT32 aware=FALSE;if(SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE,&aware))&&aware)found=true;}}
  if(activates){for(UINT32 i=0;i<count;++i){activates[i]->ShutdownObject();activates[i]->Release();}CoTaskMemFree(activates);}
  MFShutdown();if(uninit)CoUninitialize();return found;
}

// Viewer-only synchronous Microsoft H264 MFT with a D3D11 device manager.
// Software output is an error: the probe must prove DXVA output, not infer it.
class Decoder final:public webrtc::VideoDecoder {
 public:
  enum class Codec { h264, hevc };
  using RgbaCallback = std::function<void(uint32_t width, uint32_t height, uint32_t rtp_timestamp, int64_t timestamp_us, std::vector<uint8_t> rgba)>;
  static bool hevc_available(){return probe_hevc_available();}
  explicit Decoder(std::shared_ptr<MetricsWindow> window=nullptr):window_(std::move(window)){}
  ~Decoder() override{Release();}
  bool Configure(const Settings&) override {Release();configured_=true;codec_locked_=true;return true;}
  void set_codec(Codec c){if(!codec_locked_&&!transform_)codec_=c;}
  void set_rgba_callback(RgbaCallback cb){rgba_callback_=std::move(cb);}
  Codec codec()const{return codec_;}
  int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* c) override {callback_=c;return WEBRTC_VIDEO_CODEC_OK;}
  DecoderInfo GetDecoderInfo()const override{return {codec_==Codec::h264?"Media Foundation H264 / D3D11":"Media Foundation HEVC / D3D11",hardware_};}
  int32_t Decode(const webrtc::EncodedImage& image,int64_t)override {
    try {
      if(!configured_||(!callback_&&!rgba_callback_))return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
      if(!transform_)open();
      ComPtr<IMFMediaBuffer> buffer;check(MFCreateMemoryBuffer(DWORD(image.size()),&buffer),"MFCreateMemoryBuffer");
      BYTE* data=nullptr;check(buffer->Lock(&data,nullptr,nullptr),"input Lock");memcpy(data,image.data(),image.size());check(buffer->Unlock(),"input Unlock");check(buffer->SetCurrentLength(DWORD(image.size())),"input length");
      ComPtr<IMFSample> sample;check(MFCreateSample(&sample),"MFCreateSample");check(sample->AddBuffer(buffer.Get()),"AddBuffer");
      // RTP timestamp maps exactly to this sample's output; no FIFO guessing.
      const LONGLONG time=LONGLONG(image.RtpTimestamp())*10000000/90000;
      check(sample->SetSampleTime(time),"SetSampleTime");check(sample->SetSampleDuration(10000000/60),"SetSampleDuration");
      if(pending_.size()>=64)throw std::runtime_error("Video decoder output stalled (64 pending samples)");
      pending_[time]={image.RtpTimestamp(),Clock::now()};
      check(transform_->ProcessInput(0,sample.Get(),0),"ProcessInput");
      output();return WEBRTC_VIDEO_CODEC_OK;
    }catch(const std::exception& e){last_error=e.what();std::cerr<<"MF_DECODER_ERROR "<<last_error<<'\n';return WEBRTC_VIDEO_CODEC_ERROR;}
  }
  int32_t Release()override {cleanup_open_state();configured_=false;codec_locked_=false;return WEBRTC_VIDEO_CODEC_OK;}
  std::string last_error;
 private:
  void open(){
    codec_locked_=true;
    try {
    HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);if(hr==S_OK||hr==S_FALSE)com_=true;else if(hr!=RPC_E_CHANGED_MODE)check(hr,"CoInitializeEx");
    ComPtr<IDXGIFactory1> factory;check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"DXGI factory");
    ComPtr<IDXGIAdapter1> adapter;
    for(UINT i=0;;i++){ComPtr<IDXGIAdapter1> a;hr=factory->EnumAdapters1(i,&a);if(hr==DXGI_ERROR_NOT_FOUND)throw std::runtime_error("Hardware DXGI adapter not found");check(hr,"EnumAdapters1");DXGI_ADAPTER_DESC1 d{};check(a->GetDesc1(&d),"GetDesc1");if(!(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)){adapter=a;break;}}
    check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT|D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device_,nullptr,&context_),"D3D11CreateDevice");
    ComPtr<ID3D10Multithread> multi;check(device_.As(&multi),"ID3D10Multithread");multi->SetMultithreadProtected(TRUE);
    UINT reset=0;check(MFCreateDXGIDeviceManager(&reset,&manager_),"MFCreateDXGIDeviceManager");check(manager_->ResetDevice(device_.Get(),reset),"ResetDevice");
    if(codec_==Codec::h264)check(CoCreateInstance(CLSID_CMSH264DecoderMFT,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&transform_)),"CMSH264DecoderMFT");
    else {
      MFT_REGISTER_TYPE_INFO input_info{MFMediaType_Video,MFVideoFormat_HEVC};IMFActivate** activates=nullptr;UINT32 count=0;
      check(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,MFT_ENUM_FLAG_HARDWARE|MFT_ENUM_FLAG_SORTANDFILTER,&input_info,nullptr,&activates,&count),"Enumerate hardware HEVC decoders");
      HRESULT activation_error=MF_E_TOPO_CODEC_NOT_FOUND;
      for(UINT32 i=0;i<count&&!transform_;++i){ComPtr<IMFTransform> candidate;HRESULT candidate_hr=activates[i]->ActivateObject(IID_PPV_ARGS(&candidate));if(SUCCEEDED(candidate_hr)){ComPtr<IMFAttributes> candidate_attrs;UINT32 aware=FALSE;candidate_hr=candidate->GetAttributes(&candidate_attrs);if(SUCCEEDED(candidate_hr))candidate_hr=candidate_attrs->GetUINT32(MF_SA_D3D11_AWARE,&aware);if(SUCCEEDED(candidate_hr)&&aware){transform_=candidate;active_hevc_=activates[i];break;}candidate_hr=MF_E_UNSUPPORTED_D3D_TYPE;}activation_error=candidate_hr;}
      for(UINT32 i=0;i<count;++i){if(!active_hevc_||active_hevc_.Get()!=activates[i])activates[i]->ShutdownObject();activates[i]->Release();}CoTaskMemFree(activates);
      if(!transform_)check(activation_error,"No D3D11-aware hardware HEVC decoder");
    }
    ComPtr<IMFAttributes> attributes;check(transform_->GetAttributes(&attributes),"GetAttributes");UINT aware=0;check(attributes->GetUINT32(MF_SA_D3D11_AWARE,&aware),"D3D11 aware");if(!aware)throw std::runtime_error(codec_==Codec::h264?"H264 MFT not D3D11 aware":"HEVC MFT not D3D11 aware");
    check(attributes->SetUINT32(MF_LOW_LATENCY,TRUE),"MF_LOW_LATENCY");
    check(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,reinterpret_cast<ULONG_PTR>(manager_.Get())),"SET_D3D_MANAGER");
    ComPtr<IMFMediaType> input;check(MFCreateMediaType(&input),"input media type");check(input->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video),"input major");check(input->SetGUID(MF_MT_SUBTYPE,codec_==Codec::h264?MFVideoFormat_H264:MFVideoFormat_HEVC),"input video subtype");check(input->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive),"input progressive");
    check(transform_->SetInputType(0,input.Get(),0),"SetInputType video");
    check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0),"BEGIN_STREAMING");check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0),"START_OF_STREAM");
    } catch (...) { cleanup_open_state(); throw; }
  }
  void cleanup_open_state(){transform_.Reset();if(active_hevc_){active_hevc_->ShutdownObject();active_hevc_.Reset();}manager_.Reset();staging_.Reset();stage_width_=stage_height_=0;context_.Reset();device_.Reset();pending_.clear();hardware_=false;if(com_){CoUninitialize();com_=false;}}
  void select_output(){
    for(DWORD i=0;;++i){ComPtr<IMFMediaType> type;HRESULT hr=transform_->GetOutputAvailableType(0,i,&type);if(hr==MF_E_NO_MORE_TYPES)throw std::runtime_error("No NV12 output type");check(hr,"GetOutputAvailableType");GUID subtype{};check(type->GetGUID(MF_MT_SUBTYPE,&subtype),"output subtype");if(subtype!=MFVideoFormat_NV12)continue;
      check(transform_->SetOutputType(0,type.Get(),0),"SetOutputType NV12");check(MFGetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,&width_,&height_),"output size");MFVideoArea aperture{};UINT32 aperture_size=0;HRESULT aperture_result=type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,reinterpret_cast<UINT8*>(&aperture),sizeof(aperture),&aperture_size);crop_x_=crop_y_=0;if(aperture_result!=MF_E_ATTRIBUTENOTFOUND){check(aperture_result,"display aperture");if(aperture_size!=sizeof(aperture)||aperture.OffsetX.fract||aperture.OffsetY.fract||aperture.OffsetX.value<0||aperture.OffsetY.value<0||aperture.OffsetX.value%2||aperture.OffsetY.value%2||aperture.Area.cx<=0||aperture.Area.cy<=0||UINT(aperture.OffsetX.value+aperture.Area.cx)>width_||UINT(aperture.OffsetY.value+aperture.Area.cy)>height_)throw std::runtime_error("Invalid NV12 display aperture");crop_x_=aperture.OffsetX.value;crop_y_=aperture.OffsetY.value;width_=aperture.Area.cx;height_=aperture.Area.cy;}std::cout<<"MF_VISIBLE_SIZE "<<width_<<"x"<<height_<<"\n";return;}
  }
  void output(){
    for(;;){
      MFT_OUTPUT_DATA_BUFFER out{};DWORD status=0;HRESULT hr=transform_->ProcessOutput(0,1,&out,&status);ComPtr<IMFCollection> events;events.Attach(out.pEvents);
      if(hr==MF_E_TRANSFORM_STREAM_CHANGE||hr==MF_E_TRANSFORM_TYPE_NOT_SET){select_output();continue;}
      if(hr==MF_E_TRANSFORM_NEED_MORE_INPUT)return;
      check(hr,"ProcessOutput");ComPtr<IMFSample> sample;sample.Attach(out.pSample);if(!sample)throw std::runtime_error("MFT returned no sample");
      LONGLONG time=0;check(sample->GetSampleTime(&time),"output timestamp");auto pending=pending_.find(time);if(pending==pending_.end())throw std::runtime_error("Unmatched decoded timestamp");const auto rtp=pending->second.first;const auto decode_started=pending->second.second;pending_.erase(pending);
      ComPtr<IMFMediaBuffer> buffer;check(sample->GetBufferByIndex(0,&buffer),"output buffer");ComPtr<IMFDXGIBuffer> dxgi;check(buffer.As(&dxgi),"hardware IMFDXGIBuffer required");ComPtr<ID3D11Texture2D> texture;check(dxgi->GetResource(IID_PPV_ARGS(&texture)),"D3D11 output texture");UINT subresource=0;check(dxgi->GetSubresourceIndex(&subresource),"output subresource");
      D3D11_TEXTURE2D_DESC desc{};texture->GetDesc(&desc);if(desc.Format!=DXGI_FORMAT_NV12||!(desc.BindFlags&D3D11_BIND_DECODER))throw std::runtime_error("Output is not an NV12 decoder surface");hardware_=true;
      // Let D3D11 Map(READ) synchronize the copy without a per-frame Flush() + spin-wait loop or extra latency.
      const double decode=ms(decode_started);
      std::vector<uint8_t> rgba;
      if(rgba_callback_){
        if(width_<1||height_<1||width_>16384||height_>16384)throw std::runtime_error("Invalid NV12 output size");
        rgba=rgba_pool().acquire(size_t(width_)*height_*4);
      }
      const auto read_started=Clock::now();D3D11_TEXTURE2D_DESC stage=desc;stage.ArraySize=1;stage.MipLevels=1;stage.Usage=D3D11_USAGE_STAGING;stage.BindFlags=0;stage.CPUAccessFlags=D3D11_CPU_ACCESS_READ;stage.MiscFlags=0;
      if(!staging_||stage.Width!=stage_width_||stage.Height!=stage_height_){staging_.Reset();stage_width_=stage.Width;stage_height_=stage.Height;check(device_->CreateTexture2D(&stage,nullptr,&staging_),"staging texture");}
      context_->CopySubresourceRegion(staging_.Get(),0,0,0,0,texture.Get(),subresource,nullptr);
      D3D11_MAPPED_SUBRESOURCE mapped{};check(context_->Map(staging_.Get(),0,D3D11_MAP_READ,0,&mapped),"readback Map");
      if(width_<1||height_<1||width_>16384||height_>16384||desc.Height%2!=0||size_t(crop_x_)+width_>desc.Width||size_t(crop_x_)+width_>mapped.RowPitch||size_t(crop_y_)+height_>desc.Height){context_->Unmap(staging_.Get(),0);throw std::runtime_error("Invalid NV12 surface bounds");}
      auto y=static_cast<const uint8_t*>(mapped.pData);
      const size_t y_stride=size_t(width_);
      const size_t uv_h=(size_t(height_)+1)/2;
      const size_t uv_offset=y_stride*height_;
      const size_t uv_bytes=y_stride*uv_h;
      const size_t cache_needed=uv_offset+uv_bytes;
      if(rgba_callback_){
        // Sequentially copy visible NV12 planes out of uncached write-combined staging memory
        // so libyuv::NV12ToABGR reads from cached RAM (major win on Qualcomm Snapdragon ARM64).
        if(nv12_cache_.size()<cache_needed)nv12_cache_.resize(cache_needed);
        const auto* src_y=y+size_t(crop_y_)*mapped.RowPitch+crop_x_;
        uint8_t* dst_y=nv12_cache_.data();
        for(UINT row=0;row<height_;++row){
          std::memcpy(dst_y+size_t(row)*y_stride,src_y+size_t(row)*mapped.RowPitch,y_stride);
        }
        const auto* src_uv=y+size_t(mapped.RowPitch)*desc.Height+size_t(crop_y_/2)*mapped.RowPitch+crop_x_;
        uint8_t* dst_uv=nv12_cache_.data()+uv_offset;
        const size_t uv_copy=std::min<size_t>(y_stride,mapped.RowPitch-crop_x_);
        for(size_t row=0;row<uv_h;++row){
          std::memcpy(dst_uv+row*y_stride,src_uv+row*mapped.RowPitch,uv_copy);
        }
        context_->Unmap(staging_.Get(),0);
        const auto convert_started=Clock::now();
        int converted=libyuv::NV12ToABGR(dst_y,int(y_stride),dst_uv,int(y_stride),rgba.data(),int(width_*4),int(width_),int(height_));
        const double convert=ms(convert_started);
        if(converted)throw std::runtime_error("NV12ToABGR failed");
        const double readback=std::max(0.0,ms(read_started)-convert);
        {auto& mutex=window_?window_->mutex:metrics_mutex;auto& metrics=window_?window_->samples:viewer_mf::metrics;std::lock_guard lock(mutex);if(metrics.frames==0){ComPtr<IDXGIResource1> shared;hr=texture.As(&shared);HANDLE handle=nullptr;if(SUCCEEDED(hr))hr=shared->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ,nullptr,&handle);metrics.direct_shared=hr;if(handle)CloseHandle(handle);metrics.bind=desc.BindFlags;metrics.misc=desc.MiscFlags;metrics.array=desc.ArraySize;}metrics.frames++;metrics.d3d11=true;record(metrics.decode_ms,decode,metrics.frames);record(metrics.readback_ms,readback,metrics.frames);record(metrics.convert_ms,convert,metrics.frames);}
        rgba_callback_(width_,height_,rtp,time/10,std::move(rgba));
        continue;
      }
      auto pixels=webrtc::I420Buffer::Create(width_,height_);int converted=libyuv::NV12ToI420(y+size_t(crop_y_)*mapped.RowPitch+crop_x_,mapped.RowPitch,y+size_t(mapped.RowPitch)*desc.Height+size_t(crop_y_/2)*mapped.RowPitch+crop_x_,mapped.RowPitch,pixels->MutableDataY(),pixels->StrideY(),pixels->MutableDataU(),pixels->StrideU(),pixels->MutableDataV(),pixels->StrideV(),width_,height_);context_->Unmap(staging_.Get(),0);if(converted)throw std::runtime_error("NV12ToI420 failed");const double readback=ms(read_started);
      {auto& mutex=window_?window_->mutex:metrics_mutex;auto& metrics=window_?window_->samples:viewer_mf::metrics;std::lock_guard lock(mutex);if(metrics.frames==0){ComPtr<IDXGIResource1> shared;hr=texture.As(&shared);HANDLE handle=nullptr;if(SUCCEEDED(hr))hr=shared->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ,nullptr,&handle);metrics.direct_shared=hr;if(handle)CloseHandle(handle);metrics.bind=desc.BindFlags;metrics.misc=desc.MiscFlags;metrics.array=desc.ArraySize;}metrics.frames++;metrics.d3d11=true;record(metrics.decode_ms,decode,metrics.frames);record(metrics.readback_ms,readback,metrics.frames);}
      auto frame=webrtc::VideoFrame::Builder().set_video_frame_buffer(pixels).set_rtp_timestamp(rtp).build();callback_->Decoded(frame);
    }
  }
  std::shared_ptr<MetricsWindow> window_;
  webrtc::DecodedImageCallback* callback_=nullptr;
  RgbaCallback rgba_callback_;
  ComPtr<IMFTransform> transform_;ComPtr<IMFActivate> active_hevc_;ComPtr<IMFDXGIDeviceManager> manager_;ComPtr<ID3D11Device> device_;ComPtr<ID3D11DeviceContext> context_;ComPtr<ID3D11Texture2D> staging_;
  UINT crop_x_=0,crop_y_=0,width_=0,height_=0,stage_width_=0,stage_height_=0;bool com_=false,configured_=false,hardware_=false,codec_locked_=false;Codec codec_=Codec::h264;
  std::map<LONGLONG,std::pair<uint32_t,Clock::time_point>> pending_;
  std::vector<uint8_t> nv12_cache_;
};
class Factory final:public webrtc::VideoDecoderFactory {
 public:
  explicit Factory(std::shared_ptr<MetricsWindow> window=nullptr):window_(std::move(window)){}
  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats()const override{auto formats=builtin_->GetSupportedFormats();formats.push_back(webrtc::SdpVideoFormat("H264",{{"profile-level-id","42e033"},{"level-asymmetry-allowed","1"},{"packetization-mode","1"}}));return formats;}
  std::unique_ptr<webrtc::VideoDecoder> Create(const webrtc::Environment& env,const webrtc::SdpVideoFormat& f)override{if(f.name=="H264")return std::make_unique<Decoder>(window_);return builtin_->Create(env,f);}
 private:std::shared_ptr<MetricsWindow> window_;std::unique_ptr<webrtc::VideoDecoderFactory> builtin_=webrtc::CreateBuiltinVideoDecoderFactory();
};
}
