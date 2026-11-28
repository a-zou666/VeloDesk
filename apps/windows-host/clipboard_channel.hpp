#pragma once
#include "rdpplus/clipboard.hpp"
#include <optional>

class ClipboardChannel : public webrtc::DataChannelObserver {
 public:
  explicit ClipboardChannel(bool synthetic):synthetic_(synthetic){}
  ~ClipboardChannel(){if(channel_){channel_->UnregisterObserver();channel_->Close();}}
  bool attach(webrtc::scoped_refptr<webrtc::DataChannelInterface> channel){
    if(channel_||!channel->ordered()||!channel->reliable())return false;
    channel_=channel;channel_->RegisterObserver(this);return true;
  }
  void tick(){
    std::lock_guard lock(mutex_);
    if(!enabled_||!channel_||channel_->state()!=webrtc::DataChannelInterface::kOpen)return;
    auto now=std::chrono::steady_clock::now();if(now-last_poll_<250ms)return;last_poll_=now;
    if(synthetic_)return;
    auto sequence=GetClipboardSequenceNumber();if(sequence==sequence_)return;
    if(!OpenClipboard(nullptr))return;
    std::optional<std::vector<uint8_t>> text;
    auto data=GetClipboardData(CF_UNICODETEXT);
    if(data){auto size=GlobalSize(data);auto p=static_cast<const wchar_t*>(GlobalLock(data));
      if(p){size_t n=0;while(n<size/2&&n<=32768&&p[n])++n;
        if(n<size/2&&n<=32768){auto b=reinterpret_cast<const uint8_t*>(p);text=std::vector<uint8_t>(b,b+n*2);}GlobalUnlock(data);}}
    auto observed=GetClipboardSequenceNumber();CloseClipboard();
    if(!text||!rp::valid_clipboard(*text)||*text==last_)sequence_=observed;
    else if(send(*text)){last_=std::move(*text);sequence_=observed;}
  }
  void OnMessage(const webrtc::DataBuffer& buffer)override{
    std::lock_guard lock(mutex_);
    if(!buffer.binary){
      if(buffer.data.size()>3)return;
      std::string command(buffer.data.cdata<char>(),buffer.data.size());
      if(command=="on"){
        enabled_=true;sequence_=synthetic_?0:GetClipboardSequenceNumber();last_.clear();
        if(synthetic_){std::u16string value=u"Remote clipboard \u2713";auto p=reinterpret_cast<const uint8_t*>(value.data());send(std::vector<uint8_t>(p,p+value.size()*2));}
      }else if(command=="off"){enabled_=false;last_.clear();}
      return;
    }
    auto b=std::span<const uint8_t>(buffer.data.data(),buffer.data.size());
    if(!enabled_||!rp::valid_clipboard(b))return;
    if(synthetic_){last_.assign(b.begin(),b.end());std::cout<<"TEST_CLIPBOARD units="<<b.size()/2<<'\n';return;}
    auto now=std::chrono::steady_clock::now();
    auto memory=GlobalAlloc(GMEM_MOVEABLE,b.size()+2);if(!memory)return;
    auto p=static_cast<uint8_t*>(GlobalLock(memory));if(!p){GlobalFree(memory);return;}
    std::copy(b.begin(),b.end(),p);p[b.size()]=p[b.size()+1]=0;GlobalUnlock(memory);
    auto owner=CreateWindowExW(0,L"STATIC",L"RDPPlus Clipboard",0,0,0,0,0,HWND_MESSAGE,nullptr,GetModuleHandle(nullptr),nullptr);
    bool ok=false;if(owner&&OpenClipboard(owner)){if(EmptyClipboard())ok=SetClipboardData(CF_UNICODETEXT,memory)!=nullptr;sequence_=GetClipboardSequenceNumber();CloseClipboard();}
    if(owner)DestroyWindow(owner);if(!ok)GlobalFree(memory);else{last_.assign(b.begin(),b.end());last_write_=now;}
  }
  void OnStateChange()override{}
  void OnBufferedAmountChange(uint64_t)override{}
 private:
  bool send(const std::vector<uint8_t>& b){return channel_&&channel_->state()==webrtc::DataChannelInterface::kOpen&&channel_->buffered_amount()<65536&&channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(b.data(),b.size()),true));}
  bool synthetic_,enabled_=false;DWORD sequence_=0;std::mutex mutex_;
  std::chrono::steady_clock::time_point last_poll_{},last_write_{};
  std::vector<uint8_t> last_;webrtc::scoped_refptr<webrtc::DataChannelInterface> channel_;
};
