#pragma once
// In-process end-to-end test. Synthetic video by default; an explicit desktop
// mode exercises capture too. Sends only ping; never injects keyboard/mouse.

// Benchmark fixture only (RDPPLUS_SELFTEST_H264): the bundled libwebrtc has no
// H264 decoder, so the receiving test peer acknowledges each H264 frame with a
// black frame of the encoded size. The host capture/encode/packetize path is unchanged.
class NullH264Decoder : public webrtc::VideoDecoder {
 public:
  bool Configure(const Settings&)override{return true;}
  int32_t Decode(const webrtc::EncodedImage& image,int64_t)override{
    if(!callback_)return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    // Keyframes carry the SPS size; delta frames reuse it.
    if(image._encodedWidth&&image._encodedHeight){width_=int(image._encodedWidth);height_=int(image._encodedHeight);}
    auto frame=webrtc::VideoFrame::Builder().set_video_frame_buffer(webrtc::I420Buffer::Create(width_,height_)).set_rtp_timestamp(image.RtpTimestamp()).build();
    callback_->Decoded(frame);return WEBRTC_VIDEO_CODEC_OK;
  }
  int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback)override{callback_=callback;return 0;}
  int32_t Release()override{return 0;}
 private:webrtc::DecodedImageCallback* callback_=nullptr;int width_=2,height_=2;
};
class SelfTestDecoderFactory : public webrtc::VideoDecoderFactory {
 public:
  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats()const override{
    auto formats=builtin_->GetSupportedFormats();
    formats.push_back(webrtc::SdpVideoFormat("H264",{{"profile-level-id","42e033"},{"level-asymmetry-allowed","1"},{"packetization-mode","1"}}));
    return formats;
  }
  std::unique_ptr<webrtc::VideoDecoder> Create(const webrtc::Environment& env,const webrtc::SdpVideoFormat& format)override{
    if(format.name=="H264")return std::make_unique<NullH264Decoder>();
    return builtin_->Create(env,format);
  }
 private:std::unique_ptr<webrtc::VideoDecoderFactory> builtin_=webrtc::CreateBuiltinVideoDecoderFactory();
};
class TestPeer : public webrtc::PeerConnectionObserver, public webrtc::DataChannelObserver,
                 public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
 public:
  explicit TestPeer(webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory,bool desktop,const IceConfig& ice):desktop_(desktop){
    webrtc::PeerConnectionInterface::RTCConfiguration config;config.sdp_semantics=webrtc::SdpSemantics::kUnifiedPlan;
    ice.apply(config);
    auto result=factory->CreatePeerConnectionOrError(config,webrtc::PeerConnectionDependencies(this));
    if(!result.ok())throw std::runtime_error("Test peer creation failed");pc_=result.MoveValue();
    webrtc::RtpTransceiverInit init;init.direction=webrtc::RtpTransceiverDirection::kRecvOnly;
    auto transceiver=pc_->AddTransceiver(webrtc::MediaType::VIDEO,init);
    if(!transceiver.ok())throw std::runtime_error("Receive transceiver failed");
    // Benchmarks prefer H264 like the real clients, so NVENC is exercised.
    if(std::getenv("RDPPLUS_SELFTEST_H264")){
      auto codecs=factory->GetRtpReceiverCapabilities(webrtc::MediaType::VIDEO).codecs;
      std::stable_partition(codecs.begin(),codecs.end(),[](const auto& c){return c.name=="H264";});
      if(!transceiver.value()->SetCodecPreferences(codecs).ok())throw std::runtime_error("Codec preference failed");
    }
    webrtc::DataChannelInit dc;
    auto channel=pc_->CreateDataChannelOrError("rdpplus-input-v1",&dc);if(!channel.ok())throw std::runtime_error("Test channel failed");
    channel_=channel.MoveValue();channel_->RegisterObserver(this);
    auto observer=webrtc::make_ref_counted<CreateDescription>([this](webrtc::SessionDescriptionInterface* sdp){
      if(!sdp){failed=true;return;}auto set=webrtc::make_ref_counted<SetDescription>([this](bool ok){if(!ok)failed=true;});pc_->SetLocalDescription(set.get(),sdp);
    });pc_->CreateOffer(observer.get(),webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
  }
  ~TestPeer(){if(video_)video_->RemoveSink(this);channel_->UnregisterObserver();channel_->Close();pc_->Close();}
  std::string offer(){std::lock_guard lock(mutex_);return offer_;}
  void answer(const std::string& sdp){
    webrtc::SdpParseError error;auto description=webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer,sdp,&error);
    if(!description){failed=true;return;}
    auto observer=webrtc::make_ref_counted<SetDescription>([this](bool ok){if(!ok)failed=true;});pc_->SetRemoteDescription(observer.get(),description.release());
  }
  void OnFrame(const webrtc::VideoFrame& frame)override{
    bool valid=desktop_?(frame.width()>0&&frame.width()<=1920&&frame.height()>0&&frame.height()<=1080):(frame.width()==640&&frame.height()==360);
    if(valid)frames++;else failed=true;
  }
  void OnTrack(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver)override{
    auto track=transceiver->receiver()->track();
    if(track&&track->kind()==webrtc::MediaStreamTrackInterface::kVideoKind){video_=static_cast<webrtc::VideoTrackInterface*>(track.get());video_->AddOrUpdateSink(this,webrtc::VideoSinkWants());}
  }
  void OnMessage(const webrtc::DataBuffer& buffer)override{
    if(!buffer.binary && std::string(reinterpret_cast<const char*>(buffer.data.data()),buffer.data.size())=="session-takeover") {
      takeover=true;
      const std::string ack="session-takeover-ack";
      if(!channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(ack.data(),ack.size()),false)))failed=true;
      return;
    }
    auto message=rp::decode(std::span<const uint8_t>(buffer.data.data(),buffer.data.size()));
    if(!message){failed=true;return;}
    if(message->type==rp::Type::welcome){
      epoch_=message->epoch;std::vector<uint8_t> p;rp::put(p,99,8);
      auto encoded=rp::encode(rp::Type::ping,epoch_,1,p);
      if(!channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(encoded.data(),encoded.size()),true)))failed=true;
    }else if(message->type==rp::Type::pong&&message->epoch==epoch_&&rp::get(message->payload,0,8)==99){pong=true;}
  }
  // Benchmarks keep the host's 4.5 s input heartbeat satisfied.
  void ping(){
    if(!epoch_)return;std::vector<uint8_t> p;rp::put(p,98,8);
    auto encoded=rp::encode(rp::Type::ping,epoch_,++sequence_,p);
    if(!channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(encoded.data(),encoded.size()),true)))failed=true;
  }
  void OnStateChange()override{}
  void OnBufferedAmountChange(uint64_t)override{}
  void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState)override{}
  void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface>)override{}
  void OnIceCandidate(const webrtc::IceCandidateInterface*)override{}
  void OnIceCandidateError(const std::string&,int,const std::string& url,int code,const std::string& text)override{
    std::cout<<"Test ICE candidate error: "<<url<<" code="<<code<<" "<<text<<'\n';
  }
  void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState state)override{
    if(state==webrtc::PeerConnectionInterface::kIceGatheringComplete){std::string s;pc_->local_description()->ToString(&s);std::lock_guard lock(mutex_);offer_=std::move(s);}
  }
  std::atomic<bool> failed{false},pong{false},takeover{false};std::atomic<int> frames{0};
 private:webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc_;webrtc::scoped_refptr<webrtc::DataChannelInterface> channel_;
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> video_;std::mutex mutex_;std::string offer_;uint64_t epoch_=0,sequence_=1;bool desktop_;
};

inline bool run_self_test(webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory,webrtc::Thread* signal,bool actual_desktop=false,const IceConfig& ice={}){
  // Optional benchmark: RDPPLUS_SELFTEST_QUALITY=fast and RDPPLUS_SELFTEST_SECONDS=N keep
  // the in-process loopback running; frames never leave this process.
  const char* preset=std::getenv("RDPPLUS_SELFTEST_QUALITY");const char* seconds=std::getenv("RDPPLUS_SELFTEST_SECONDS");
  auto quality=preset?rp::quality_from_offer(std::string("a=x-rdpplus-quality:")+preset):rp::Quality{};
  const int bench=seconds?std::clamp(std::atoi(seconds),0,600):0;
  auto desktop=webrtc::make_ref_counted<DesktopSource>(!actual_desktop,quality);desktop->start();
  std::unique_ptr<TestPeer> client;std::unique_ptr<HostSession> host;
  signal->BlockingCall([&]{client=std::make_unique<TestPeer>(factory,actual_desktop,ice);});
  bool answered=false,ok=false,fec=false;auto start=now_ms();
  while(now_ms()-start<(!ice.urls.empty()?60000:25000)&&!client->failed){
    if(!host){auto offer=client->offer();if(!offer.empty())signal->BlockingCall([&]{host=std::make_unique<HostSession>(factory,desktop,offer,ice);});}
    if(desktop->failed)break;
    if(host){
      if(host->failed)break;
      if(!answered){auto answer=host->answer();if(!answer.empty()){fec=answer.find(" flexfec-03/")!=std::string::npos;signal->BlockingCall([&]{client->answer(answer);});answered=true;}}
      signal->BlockingCall([&]{host->tick();});
      if(client->frames>=5&&client->pong){
        // Inject state notifications on a real synthetic peer; no network settings change.
        signal->BlockingCall([&]{
          host->OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected);
          host->tick();ok=!host->failed;
          host->OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState::kConnected);
          host->tick();ok=ok&&!host->failed;
        });
        for(auto until=now_ms()+bench*1000,next_ping=now_ms()+1000;ok&&now_ms()<until&&!host->failed&&!client->failed&&!desktop->failed;std::this_thread::sleep_for(20ms)){
          const bool ping=now_ms()>=next_ping;if(ping)next_ping+=1000;
          signal->BlockingCall([&]{host->tick();if(ping)client->ping();});
        }
        // Loss repair must stay negotiated; it depends on process-wide field trials.
        ok=ok&&fec&&!host->failed&&!client->failed&&!desktop->failed;
        if(ok && !actual_desktop && bench==0) {
          signal->BlockingCall([&]{host->takeover();});
          for(auto deadline=now_ms()+HostSession::takeover_ack_ms;!host->takeover_ack&&now_ms()<deadline;std::this_thread::sleep_for(10ms)){}
          ok=client->takeover&&host->takeover_ack&&!client->failed;
          std::cout<<"Takeover encrypted input notice="<<client->takeover<<" ack="<<host->takeover_ack<<" result="<<(ok?"PASS":"FAIL")<<'\n';
        }
        break;
      }
    }
    std::this_thread::sleep_for(20ms);
  }
  std::cout<<"WebRTC loopback ("<<(!ice.urls.empty()?"TURN relay only":actual_desktop?"desktop":"synthetic")<<"): decoded="<<client->frames<<", encrypted-channel-pong="<<client->pong<<", flexfec="<<fec<<", result="<<(ok?"PASS":"FAIL")<<'\n';
  signal->BlockingCall([&]{client.reset();host.reset();});desktop->stop();return ok;
}

// Numeric check of the GPU conversion against the previous CPU conversion of
// the same desktop image. Prints statistics only; no pixels are stored.
inline bool run_gpu_capture_check(){
  bool all=true;double native_mean=-1;
  for(auto [label,max_w,max_h]:{std::tuple{"native",16384,16384},std::tuple{"scaled",1920,1080}}){
    GpuDesktop gpu;auto reason=gpu.open(max_w,max_h);
    if(!reason.empty()){std::cout<<"GPU_CAPTURE_CHECK unavailable reason="<<reason<<'\n';return false;}
    GpuDesktop::Result result=GpuDesktop::Result::timeout;
    for(int i=0;i<40&&result!=GpuDesktop::Result::changed;++i)result=gpu.acquire(50);
    if(result!=GpuDesktop::Result::changed){std::cout<<"GPU_CAPTURE_CHECK "<<label<<" no_frame\n";return false;}
    // Diagnostic patterns (RDPPLUS_GPU_CHECK_PATTERN=stripes|gray) isolate scaler behaviour from desktop content.
    if(const char* pattern=std::getenv("RDPPLUS_GPU_CHECK_PATTERN")){
      std::vector<uint8_t> pixels(size_t(gpu.source_width)*gpu.source_height*4);
      for(int y=0;y<gpu.source_height;++y)for(int x=0;x<gpu.source_width;++x){uint8_t v=std::string(pattern)=="stripes"?(x%2?255:0):128;auto p=&pixels[(size_t(y)*gpu.source_width+x)*4];p[0]=p[1]=p[2]=v;p[3]=255;}
      gpu.upload(pixels.data(),gpu.source_width*4);
    }
    auto frame=gpu.convert();auto expected=gpu.reference();auto actual=frame?frame->ToI420():nullptr;
    if(!expected||!actual){std::cout<<"GPU_CAPTURE_CHECK "<<label<<" readback_failed\n";return false;}
    double mean=0;for(int y=0;y<gpu.height;++y)for(int x=0;x<gpu.width;++x)mean+=actual->DataY()[y*actual->StrideY()+x];mean/=double(gpu.width)*gpu.height;
    auto plane=[](const uint8_t* a,int sa,const uint8_t* b,int sb,int w,int h){
      double se=0,bias=0;for(int y=0;y<h;++y)for(int x=0;x<w;++x){double d=double(a[y*sa+x])-double(b[y*sb+x]);se+=d*d;bias+=d;}
      const double n=double(w)*h,mse=se/n;return std::pair{mse>0?10*std::log10(255.0*255.0/mse):99.0,bias/n};
    };
    auto [py,by]=plane(actual->DataY(),actual->StrideY(),expected->DataY(),expected->StrideY(),gpu.width,gpu.height);
    auto [pu,bu]=plane(actual->DataU(),actual->StrideU(),expected->DataU(),expected->StrideU(),(gpu.width+1)/2,(gpu.height+1)/2);
    auto [pv,bv]=plane(actual->DataV(),actual->StrideV(),expected->DataV(),expected->StrideV(),(gpu.width+1)/2,(gpu.height+1)/2);
    // Unscaled output must match libyuv's matrix/range exactly (wrong ones show as large bias).
    // libyuv's bilinear downscale truncates (about -1 level), so the scaled reference allows
    // more bias, and scaling must instead preserve the unscaled mean brightness.
    const bool native=std::string(label)=="native";if(native)native_mean=mean;
    const double min_psnr=native?40:30,max_bias=native?0.5:2.5;
    bool ok=py>=min_psnr&&pu>=min_psnr&&pv>=min_psnr&&std::abs(by)<max_bias&&std::abs(bu)<max_bias&&std::abs(bv)<max_bias&&(native||std::abs(mean-native_mean)<0.5);all=all&&ok;
    std::cout<<std::fixed<<std::setprecision(2)<<"GPU_CAPTURE_CHECK "<<label<<' '<<gpu.width<<'x'<<gpu.height<<" mean_y="<<mean<<" psnr_y="<<py<<" psnr_u="<<pu<<" psnr_v="<<pv<<" bias_y="<<by<<" bias_u="<<bu<<" bias_v="<<bv<<" result="<<(ok?"PASS":"FAIL")<<'\n';
  }
  return all;
}

// Converts the standard Windows cursors and reports geometry and alpha form.
// `straight` counts pixels whose color exceeds alpha before clamping; a
// premultiplied source must report zero.
inline bool run_cursor_check(){
  const rp::DisplayGeometry geometry{1728,1080,0,0,2560,1600};bool ok=true;
  // Standard OCR_* resource ids paired with expected wire CursorShape values.
  const std::tuple<int,const char*,rp::CursorShape> cursors[]={
    {32512,"arrow",rp::CursorShape::arrow},
    {32513,"ibeam",rp::CursorShape::ibeam},
    {32649,"hand",rp::CursorShape::hand},
    {32515,"cross",rp::CursorShape::cross},
    {32644,"size_we",rp::CursorShape::size_we},
    {32645,"size_ns",rp::CursorShape::size_ns},
    {32642,"size_nwse",rp::CursorShape::size_nwse},
    {32643,"size_nesw",rp::CursorShape::size_nesw},
    {32646,"size_all",rp::CursorShape::size_all},
    {32514,"wait",rp::CursorShape::wait},
    {32650,"appstarting",rp::CursorShape::appstarting},
    {32648,"no",rp::CursorShape::no},
    {32651,"help",rp::CursorShape::help},
  };
  for(auto [resource,name,expected_shape]:cursors){
    HCURSOR handle=LoadCursorW(nullptr,MAKEINTRESOURCEW(resource));
    const uint8_t actual_shape=HostSession::cursor_shape_from_hcursor(handle);
    const bool shape_ok=actual_shape==uint8_t(expected_shape);
    HDC dc=GetDC(nullptr);std::unique_ptr<webrtc::MouseCursor> raw(webrtc::CreateMouseCursorFromHCursor(dc,handle));ReleaseDC(nullptr,dc);
    size_t straight=0;
    if(raw&&raw->image())for(int y=0;y<raw->image()->size().height();++y){auto row=raw->image()->data()+size_t(y)*raw->image()->stride();for(int x=0;x<raw->image()->size().width();++x){auto p=row+x*4;if(p[0]>p[3]||p[1]>p[3]||p[2]>p[3])straight++;}}
    rp::CursorImage image;bool converted=HostSession::cursor_image(handle,geometry,image);
    size_t opaque=0,partial=0;for(size_t i=3;i<image.bgra.size();i+=4){if(image.bgra[i]==255)opaque++;else if(image.bgra[i])partial++;}
    bool valid=shape_ok&&converted&&rp::valid_cursor_image(image)&&opaque>0&&!rp::cursor_image_payloads(image).empty();ok=ok&&valid;
    std::cout<<"CURSOR_CHECK "<<name<<" shape="<<int(actual_shape)<<" expected_shape="<<int(expected_shape)
             <<" source="<<(raw&&raw->image()?raw->image()->size().width():0)<<'x'<<(raw&&raw->image()?raw->image()->size().height():0)
             <<" wire="<<image.width<<'x'<<image.height<<" hot="<<image.hot_x<<','<<image.hot_y<<" scale_q10="<<image.scale_q10
             <<" opaque="<<opaque<<" partial="<<partial<<" straight="<<straight<<" result="<<(valid?"PASS":"FAIL")<<'\n';
  }
  return ok;
}
