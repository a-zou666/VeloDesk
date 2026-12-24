#pragma once
// GPU desktop path: DXGI Desktop Duplication -> D3D11 video processor
// (scale + BGRA to BT.601 limited NV12) -> texture registered with NVENC.
// Pixels never cross to the CPU unless an encoder asks for ToI420().
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include "api/video/i420_buffer.h"
#include "api/video/video_frame_buffer.h"
#include "libyuv.h"
#include "input_desktop.hpp"

// One device on the NVIDIA adapter, shared by capture and NVENC so textures
// need no cross-device copy. The immediate context is not thread-safe; every
// context or NVENC submission holds `mutex` (multithread protection is also on).
struct GpuShared {
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  std::mutex mutex;
};
inline GpuShared* nvidia_gpu() {
  // Intentionally never destroyed: encoders may outlive static destruction order.
  static GpuShared* shared=[]()->GpuShared* {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))return nullptr;
    for(UINT i=0;;++i){
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;if(factory->EnumAdapters1(i,&adapter)==DXGI_ERROR_NOT_FOUND)break;
      DXGI_ADAPTER_DESC1 desc{};if(FAILED(adapter->GetDesc1(&desc))||desc.VendorId!=0x10de)continue;
      auto gpu=new GpuShared;gpu->adapter=adapter;
      if(FAILED(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT|D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&gpu->device,nullptr,&gpu->context))){delete gpu;continue;}
      Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;if(SUCCEEDED(gpu->device.As(&multithread)))multithread->SetMultithreadProtected(TRUE);
      return gpu;
    }
    return nullptr;
  }();
  return shared;
}

// NV12 frame living in a GPU texture. Reference counting is explicit so the
// capture pool can tell when WebRTC and the encoder have released a slot.
class D3DFrame final : public webrtc::VideoFrameBuffer {
 public:
  static constexpr uint32_t kMagic=0x52445033;
  D3DFrame(GpuShared* gpu,Microsoft::WRL::ComPtr<ID3D11Texture2D> texture,int width,int height,uint64_t id):gpu_(gpu),texture_(std::move(texture)),width_(width),height_(height),id_(id){}
  void AddRef()const override{refs_.fetch_add(1,std::memory_order_relaxed);}
  webrtc::RefCountReleaseStatus Release()const override{
    if(refs_.fetch_sub(1,std::memory_order_acq_rel)==1){delete this;return webrtc::RefCountReleaseStatus::kDroppedLastRef;}
    return webrtc::RefCountReleaseStatus::kOtherRefsRemained;
  }
  bool in_use()const{return refs_.load(std::memory_order_acquire)>1;}
  Type type()const override{return Type::kNative;}
  int width()const override{return width_;}
  int height()const override{return height_;}
  // Software encoders and adaptation fall back to a synchronous readback.
  webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420()override{
    D3D11_TEXTURE2D_DESC desc{};texture_->GetDesc(&desc);desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;desc.MiscFlags=0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;if(FAILED(gpu_->device->CreateTexture2D(&desc,nullptr,&staging)))return nullptr;
    auto i420=webrtc::I420Buffer::Create(width_,height_);
    const size_t pitch=desc.Width, uv_offset=pitch*desc.Height;
    std::vector<uint8_t> nv12(uv_offset+pitch*((desc.Height+1)/2));
    UINT row_pitch=0;
    {
      std::lock_guard lock(gpu_->mutex);
      gpu_->context->CopyResource(staging.Get(),texture_.Get());
      D3D11_MAPPED_SUBRESOURCE mapped{};if(FAILED(gpu_->context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)))return nullptr;
      row_pitch=mapped.RowPitch;
      for(UINT row=0;row<desc.Height; ++row)std::memcpy(nv12.data()+size_t(row)*pitch,static_cast<const uint8_t*>(mapped.pData)+size_t(row)*row_pitch,pitch);
      const auto* uv=static_cast<const uint8_t*>(mapped.pData)+size_t(row_pitch)*desc.Height;
      for(UINT row=0;row<(desc.Height+1)/2; ++row)std::memcpy(nv12.data()+uv_offset+size_t(row)*pitch,uv+size_t(row)*row_pitch,pitch);
      gpu_->context->Unmap(staging.Get(),0);
    }
    libyuv::NV12ToI420(nv12.data(),int(pitch),nv12.data()+uv_offset,int(pitch),i420->MutableDataY(),i420->StrideY(),i420->MutableDataU(),i420->StrideU(),i420->MutableDataV(),i420->StrideV(),width_,height_);
    return i420;
  }
  GpuShared* gpu()const{return gpu_;}
  ID3D11Texture2D* texture()const{return texture_.Get();}
  uint64_t id()const{return id_;}
  const uint32_t magic=kMagic;
 private:
  ~D3DFrame()override=default;
  mutable std::atomic<int> refs_{0};
  GpuShared* gpu_;Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;int width_,height_;uint64_t id_;
};

// Unified capture plan published by RdptHost and consumed by DesktopSource so
// resolution scaling happens on the GPU (or single-pass CPU resize) without
// fighting WebRTC's ScaleLadder or triggering ToI420()+I420Scale() readbacks.
struct CapturePlan {
  int encode_width = 0;
  int encode_height = 0;
  int capture_fps = 0;
  uint64_t generation = 0;
  bool active = false;
};

class CapturePlanState {
 public:
  uint64_t publish(int encode_width, int encode_height, int capture_fps) {
    std::lock_guard lock(mutex_);
    if (plan_.active &&
        plan_.encode_width == encode_width &&
        plan_.encode_height == encode_height &&
        plan_.capture_fps == capture_fps) {
      return plan_.generation;
    }
    plan_.encode_width = encode_width;
    plan_.encode_height = encode_height;
    plan_.capture_fps = capture_fps;
    plan_.active = true;
    ++plan_.generation;
    active_.store(true, std::memory_order_release);
    return plan_.generation;
  }
  void clear() {
    std::lock_guard lock(mutex_);
    if (!plan_.active && plan_.encode_width == 0 && plan_.encode_height == 0 && plan_.capture_fps == 0) {
      return;
    }
    const uint64_t next_gen = plan_.generation + 1;
    plan_ = {};
    plan_.generation = next_gen;
    failed_generation_.store(0, std::memory_order_release);
    active_.store(false, std::memory_order_release);
  }
  CapturePlan read() const {
    if (!active_.load(std::memory_order_acquire)) return {};
    std::lock_guard lock(mutex_);
    return plan_;
  }
  bool active() const { return active_.load(std::memory_order_acquire); }
  void report_failed(uint64_t generation) {
    if (generation != 0) failed_generation_.store(generation, std::memory_order_release);
  }
  uint64_t failed_generation() const {
    return failed_generation_.load(std::memory_order_acquire);
  }
 private:
  mutable std::mutex mutex_;
  CapturePlan plan_{};
  std::atomic<bool> active_{false};
  std::atomic<uint64_t> failed_generation_{0};
};

class GpuDesktop {
 public:
  enum class Result{changed,unchanged,timeout,lost,error};
  // width/height: the session's full capture size, which input and cursor positions are mapped
  // with. out_width/out_height: the size actually converted and encoded (see resize()).
  int width=0,height=0,source_width=0,source_height=0,origin_x=0,origin_y=0,out_width=0,out_height=0;
  // Empty result means ready; otherwise the reason the CPU path must be used.
  std::string open(int max_width,int max_height){
    gpu_=nvidia_gpu();if(!gpu_)return "no_nvidia_device";
    if(GetSystemMetrics(SM_CMONITORS)!=1)return "multiple_monitors";
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    for(UINT i=0;;++i){
      Microsoft::WRL::ComPtr<IDXGIOutput> candidate;if(gpu_->adapter->EnumOutputs(i,&candidate)==DXGI_ERROR_NOT_FOUND)break;
      DXGI_OUTPUT_DESC desc{};if(SUCCEEDED(candidate->GetDesc(&desc))&&desc.AttachedToDesktop){if(output)return "multiple_outputs";output=candidate;}
    }
    if(!output)return "display_not_on_nvidia";
    DXGI_OUTPUT_DESC desc{};output->GetDesc(&desc);
    if(desc.Rotation!=DXGI_MODE_ROTATION_IDENTITY&&desc.Rotation!=DXGI_MODE_ROTATION_UNSPECIFIED)return "rotated_display";
    if(FAILED(output.As(&output_)))return "no_output1";
    source_width=desc.DesktopCoordinates.right-desc.DesktopCoordinates.left;source_height=desc.DesktopCoordinates.bottom-desc.DesktopCoordinates.top;
    origin_x=desc.DesktopCoordinates.left;origin_y=desc.DesktopCoordinates.top;
    if(source_width<2||source_height<2)return "empty_display";
    const double ratio=std::min({1.0,double(max_width)/source_width,double(max_height)/source_height});
    width=std::max(2,int(source_width*ratio)&~1);height=std::max(2,int(source_height*ratio)&~1);out_width=width;out_height=height;
    if(!duplicate())return "duplicate_failed";
    if(!processor())return "video_processor_unavailable";
    return {};
  }
  ~GpuDesktop(){release_frame();}
  // Waits up to timeout_ms for a desktop update. `changed` means new pixels
  // were copied; pointer-only updates are `unchanged` because the cursor is drawn by the client.
  Result acquire(UINT timeout_ms){
    release_frame();
    // reopen() fails while a secure desktop (UAC, lock screen) is active; keep reporting lost.
    if(!duplication_&&!duplicate())return Result::lost;
    DXGI_OUTDUPL_FRAME_INFO info{};Microsoft::WRL::ComPtr<IDXGIResource> resource;
    HRESULT hr=duplication_->AcquireNextFrame(timeout_ms,&info,&resource);
    if(hr==DXGI_ERROR_WAIT_TIMEOUT)return Result::timeout;
    if(hr==DXGI_ERROR_ACCESS_LOST||hr==DXGI_ERROR_ACCESS_DENIED||hr==DXGI_ERROR_INVALID_CALL)return Result::lost;
    if(FAILED(hr))return Result::error;
    holding_=true;
    struct FrameGuard { GpuDesktop* self; bool keep=false; ~FrameGuard(){if(!keep)self->release_frame();} } guard{this};
    if(info.LastPresentTime.QuadPart==0)return Result::unchanged;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;if(FAILED(resource.As(&texture)))return Result::error;
    D3D11_TEXTURE2D_DESC desc{};texture->GetDesc(&desc);
    if(desc.Format!=DXGI_FORMAT_B8G8R8A8_UNORM||int(desc.Width)!=source_width||int(desc.Height)!=source_height)return Result::lost;
    std::lock_guard lock(gpu_->mutex);gpu_->context->CopyResource(bgra_.Get(),texture.Get());
    guard.keep=true;
    return Result::changed;
  }
  bool reopen(){release_frame();duplication_.Reset();return duplicate();}
  // Changes only the converted size; the copied desktop image and duplication stay. Frames already
  // handed out keep their own textures. On failure the previous size stays in effect.
  bool resize(int new_width,int new_height){
    if(new_width<2||new_height<2)return false;
    if(new_width==out_width&&new_height==out_height)return true;
    std::lock_guard lock(gpu_->mutex);
    auto old=std::make_tuple(enumerator_,processor_,input_,outputs_,pool_,done_);const int old_width=out_width,old_height=out_height;
    enumerator_.Reset();processor_.Reset();input_.Reset();outputs_.clear();pool_.clear();done_.Reset();
    out_width=new_width;out_height=new_height;
    if(processor()){pending_index_.reset();return true;}
    std::tie(enumerator_,processor_,input_,outputs_,pool_,done_)=old;out_width=old_width;out_height=old_height;
    return false;
  }
  // Test only: replace the copied desktop image with a known BGRA pattern.
  void upload(const uint8_t* bgra,int stride){std::lock_guard lock(gpu_->mutex);gpu_->context->UpdateSubresource(bgra_.Get(),0,nullptr,bgra,UINT(stride),0);}
  // Test only: the previous CPU conversion (libyuv bilinear scale + ARGBToI420)
  // applied to the same copied desktop image, for numeric comparison.
  webrtc::scoped_refptr<webrtc::I420Buffer> reference(){
    D3D11_TEXTURE2D_DESC desc{};bgra_->GetDesc(&desc);desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;desc.MiscFlags=0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;if(FAILED(gpu_->device->CreateTexture2D(&desc,nullptr,&staging)))return nullptr;
    std::lock_guard lock(gpu_->mutex);gpu_->context->CopyResource(staging.Get(),bgra_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};if(FAILED(gpu_->context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped)))return nullptr;
    auto data=static_cast<const uint8_t*>(mapped.pData);int stride=int(mapped.RowPitch);std::vector<uint8_t> scaled;
    if(out_width!=source_width||out_height!=source_height){scaled.resize(size_t(out_width)*out_height*4);libyuv::ARGBScale(data,stride,source_width,source_height,scaled.data(),out_width*4,out_width,out_height,libyuv::kFilterBilinear);data=scaled.data();stride=out_width*4;}
    auto i420=webrtc::I420Buffer::Create(out_width,out_height);
    libyuv::ARGBToI420(data,stride,i420->MutableDataY(),i420->StrideY(),i420->MutableDataU(),i420->StrideU(),i420->MutableDataV(),i420->StrideV(),out_width,out_height);
    gpu_->context->Unmap(staging.Get(),0);return i420;
  }
  // Scales/converts the latest copied desktop into a free NV12 slot. GPU work
  // is polled with a short deadline so capture can recover if the device stalls.
  webrtc::scoped_refptr<D3DFrame> convert(std::chrono::milliseconds poll_budget=std::chrono::milliseconds(250)){
    if(failed_)return nullptr;
    if(!pending_index_){
      size_t index=pool_.size();
      for(size_t i=0;i<pool_.size();++i)if(!pool_[i]->in_use()){index=i;break;}
      if(index==pool_.size())return nullptr;
      {
        std::lock_guard lock(gpu_->mutex);
        D3D11_VIDEO_PROCESSOR_STREAM stream{};stream.Enable=TRUE;stream.pInputSurface=input_.Get();
        if(FAILED(video_context_->VideoProcessorBlt(processor_.Get(),outputs_[index].Get(),0,1,&stream))){failed_=true;return nullptr;}
        gpu_->context->End(done_.Get());gpu_->context->Flush();
      }
      pending_index_=index;
    }
    const auto deadline=std::chrono::steady_clock::now()+poll_budget;
    bool missed=false,sleep_next=false;do{
      BOOL finished=FALSE;HRESULT hr;
      {std::lock_guard lock(gpu_->mutex);hr=gpu_->context->GetData(done_.Get(),&finished,sizeof(finished),0);}
      if(hr==S_OK&&finished){const size_t index=*pending_index_;pending_index_.reset();return pool_[index];}
      if(FAILED(hr)){failed_=true;return nullptr;}
      if(!missed){Sleep(1);missed=true;}else if(sleep_next){Sleep(1);sleep_next=false;}else{std::this_thread::yield();sleep_next=true;}
    }while(std::chrono::steady_clock::now()<deadline);
    return nullptr;
  }
  bool failed()const{return failed_;}
 private:
  void release_frame(){if(holding_&&duplication_)duplication_->ReleaseFrame();holding_=false;}
  bool duplicate(){follow_input_desktop();return SUCCEEDED(output_->DuplicateOutput(gpu_->device.Get(),&duplication_));}
  bool processor(){
    if(FAILED(gpu_->device.As(&video_device_))||FAILED(gpu_->context.As(&video_context_)))return false;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE,{60,1},UINT(source_width),UINT(source_height),{60,1},UINT(out_width),UINT(out_height),D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
    if(FAILED(video_device_->CreateVideoProcessorEnumerator(&content,&enumerator_)))return false;
    UINT in=0,out=0;
    if(FAILED(enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM,&in))||!(in&D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT))return false;
    if(FAILED(enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12,&out))||!(out&D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))return false;
    if(FAILED(video_device_->CreateVideoProcessor(enumerator_.Get(),0,&processor_)))return false;
    if(!bgra_){
      D3D11_TEXTURE2D_DESC bgra{UINT(source_width),UINT(source_height),1,1,DXGI_FORMAT_B8G8R8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,0,0};
      if(FAILED(gpu_->device->CreateTexture2D(&bgra,nullptr,&bgra_)))return false;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input{0,D3D11_VPIV_DIMENSION_TEXTURE2D,{}};input.Texture2D.MipSlice=0;input.Texture2D.ArraySlice=0;
    if(FAILED(video_device_->CreateVideoProcessorInputView(bgra_.Get(),enumerator_.Get(),&input,&input_)))return false;
    static std::atomic<uint64_t> next_id{1};
    for(int i=0;i<4;++i){
      D3D11_TEXTURE2D_DESC nv12{UINT(out_width),UINT(out_height),1,1,DXGI_FORMAT_NV12,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0,0};
      Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;if(FAILED(gpu_->device->CreateTexture2D(&nv12,nullptr,&texture)))return false;
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{D3D11_VPOV_DIMENSION_TEXTURE2D,{}};view.Texture2D.MipSlice=0;
      Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> output;if(FAILED(video_device_->CreateVideoProcessorOutputView(texture.Get(),enumerator_.Get(),&view,&output)))return false;
      // Ids are process-unique, so NVENC registrations never alias a freed texture.
      outputs_.push_back(output);pool_.push_back(webrtc::scoped_refptr<D3DFrame>(new D3DFrame(gpu_,texture,out_width,out_height,next_id++)));
    }
    // Match the previous libyuv ARGBToI420 output: full-range RGB in, BT.601 limited YCbCr out.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE source{};source.RGB_Range=0;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE target{};target.YCbCr_Matrix=0;target.Nominal_Range=D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    RECT from{0,0,source_width,source_height},to{0,0,out_width,out_height};
    video_context_->VideoProcessorSetStreamColorSpace(processor_.Get(),0,&source);
    video_context_->VideoProcessorSetOutputColorSpace(processor_.Get(),&target);
    video_context_->VideoProcessorSetStreamFrameFormat(processor_.Get(),0,D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    video_context_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(),0,FALSE);
    video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(),0,TRUE,&from);
    video_context_->VideoProcessorSetStreamDestRect(processor_.Get(),0,TRUE,&to);
    video_context_->VideoProcessorSetOutputTargetRect(processor_.Get(),TRUE,&to);
    D3D11_QUERY_DESC query{D3D11_QUERY_EVENT,0};
    return SUCCEEDED(gpu_->device->CreateQuery(&query,&done_));
  }
  GpuShared* gpu_=nullptr;bool holding_=false,failed_=false;
  std::optional<size_t> pending_index_;
  Microsoft::WRL::ComPtr<IDXGIOutput1> output_;Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device_;Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_;Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> input_;
  std::vector<Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView>> outputs_;std::vector<webrtc::scoped_refptr<D3DFrame>> pool_;
  Microsoft::WRL::ComPtr<ID3D11Query> done_;
};
