#include "virtual_mic.hpp"
#include "loopback_audio.hpp"
#include "virtual_camera.hpp"
#include <cassert>
#include <cstring>
#include <iostream>
#include <vector>

#define CHECK(value) do { if (!(value)) { std::cerr << "Failed line " << __LINE__ << '\n'; return 1; } } while (0)

int main() {
  using namespace rdpplus::host;

  // 1) Virtual mic name filter: accepts VB-Cable 2ch input variants, rejects 16ch/output/real speakers.
  CHECK(is_virtual_mic_name(L"CABLE Input (VB-Audio Virtual Cable)"));
  CHECK(is_virtual_mic_name(L"扬声器 (VB-Audio Virtual Cable)"));
  CHECK(is_virtual_mic_name(L"vb-audio point"));
  CHECK(!is_virtual_mic_name(L"CABLE In 16ch (VB-Audio Virtual Cable)"));
  CHECK(!is_virtual_mic_name(L"CABLE In 16 Ch (VB-Audio Virtual Cable)"));
  CHECK(!is_virtual_mic_name(L"CABLE Output (VB-Audio Virtual Cable)"));
  CHECK(!is_virtual_mic_name(L"VoiceMeeter Input (VB-Audio VoiceMeeter VAIO)"));
  CHECK(!is_virtual_mic_name(L"VoiceMeeter Aux Input (VB-Audio VoiceMeeter AUX VAIO)"));
  CHECK(!is_virtual_mic_name(L"Speakers (Realtek High Definition Audio)"));
  CHECK(!is_virtual_mic_name(L"Headphones (Xiaomi Pad)"));
  CHECK(is_virtual_mic_name(L"My Custom Virtual Device", L"custom virtual"));
  CHECK(!is_virtual_mic_name(L"CABLE Input (VB-Audio Virtual Cable)", L"custom virtual"));

  // Loopback capture exclusion filter: must reject all VB-Cable devices and accept real speakers.
  CHECK(is_virtual_audio_device(L"CABLE Input (VB-Audio Virtual Cable)"));
  CHECK(is_virtual_audio_device(L"CABLE In 16ch (VB-Audio Virtual Cable)"));
  CHECK(is_virtual_audio_device(L"CABLE Output (VB-Audio Virtual Cable)"));
  CHECK(is_virtual_audio_device(L"vb-audio point"));
  CHECK(!is_virtual_audio_device(L"Speakers (Realtek(R) Audio)"));
  CHECK(!is_virtual_audio_device(L"Headphones (USB-C Audio)"));
  CHECK(is_deprioritized_virtual_render_device(L"扬声器 (2- ToDesk Virtual Audio)"));
  CHECK(!is_deprioritized_virtual_render_device(L"扬声器 (Realtek(R) Audio)"));

  // Multi-endpoint render fallback selection & round-robin probing.
  {
    std::vector<RenderCandidate> devs = {
      {L"cable-16ch", L"CABLE In 16ch (VB-Audio Virtual Cable)", false, true},
      {L"cable-in",   L"CABLE Input (VB-Audio Virtual Cable)", true, true},
      {L"todesk",     L"扬声器 (2- ToDesk Virtual Audio)", false, true},
      {L"realtek",    L"扬声器 (Realtek(R) Audio)", false, true},
      {L"usb",        L"Headphones (USB-C Audio)", false, true},
    };
    // Strictly skips both VB-Cable endpoints and deprioritizes ToDesk behind real hardware.
    std::vector<std::wstring> avoided;
    int first = select_render_candidate(devs, avoided, L"cable-in");
    CHECK(first == 3); // Realtek
    avoided.push_back(devs[size_t(first)].id);
    int second = select_render_candidate(devs, avoided, L"cable-in");
    CHECK(second == 4); // USB-C
    avoided.push_back(devs[size_t(second)].id);
    int third = select_render_candidate(devs, avoided, L"cable-in");
    CHECK(third == 2); // ToDesk virtual fallback only after all real hardware
    avoided.push_back(devs[size_t(third)].id);
    CHECK(select_render_candidate(devs, avoided, L"cable-in") == -1); // VB-Cable never selected
  }

  // 2) Virtual camera shared-memory ring buffer + OBS layout + I420 -> NV12 conversion.
  const std::wstring map_name = L"RDPPlusTestVirtualCam_Unit";
  HANDLE hm = nullptr;
  const uint8_t* base = nullptr;
  const ObsQueueHeader* hdr = nullptr;
  {
    ObsVirtualCamSink sink(map_name, false, 64, 48);
    const int w = 64, h = 48;
    auto i420 = webrtc::I420Buffer::Create(w, h);
    std::memset(i420->MutableDataY(), 120, size_t(i420->StrideY()) * h);
    std::memset(i420->MutableDataU(), 60, size_t(i420->StrideU()) * (h / 2));
    std::memset(i420->MutableDataV(), 200, size_t(i420->StrideV()) * (h / 2));

    auto frame = webrtc::VideoFrame::Builder()
                     .set_video_frame_buffer(i420)
                     .set_timestamp_us(1234567)
                     .build();
    sink.OnFrame(frame);
    sink.OnFrame(frame);

    hm = OpenFileMappingW(FILE_MAP_READ, FALSE, map_name.c_str());
    CHECK(hm != nullptr);
    base = static_cast<const uint8_t*>(MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0));
    CHECK(base != nullptr);
    hdr = reinterpret_cast<const ObsQueueHeader*>(base);
    CHECK(hdr->state == kObsQueueStateReady);
    CHECK(hdr->cx == 64 && hdr->cy == 48);
    CHECK(hdr->write_idx == 2);
    CHECK(hdr->read_idx == 2);
    CHECK(hdr->interval == 333333);
    const uint8_t* slot = base + hdr->offsets[hdr->read_idx % 3];
    uint64_t ts = 0;
    std::memcpy(&ts, slot, sizeof(ts));
    CHECK(ts == 12345670ULL);
    const uint8_t* y = slot + kObsFrameHeaderSize;
    const uint8_t* uv = y + w * h;
    CHECK(y[0] == 120 && y[w * h - 1] == 120);
    CHECK(uv[0] == 60 && uv[1] == 200);

    // Rotation 180 flips quadrants cleanly.
    auto asym = webrtc::I420Buffer::Create(w, h);
    std::memset(asym->MutableDataY(), 40, size_t(asym->StrideY()) * h);
    for (int ry = 0; ry < 16; ++ry) std::memset(asym->MutableDataY() + size_t(ry) * asym->StrideY(), 210, 16);
    std::memset(asym->MutableDataU(), 128, size_t(asym->StrideU()) * (h / 2));
    std::memset(asym->MutableDataV(), 128, size_t(asym->StrideV()) * (h / 2));
    sink.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(asym).set_rotation(webrtc::kVideoRotation_180).set_timestamp_us(2000).build());
    const uint8_t* rot180_y = base + hdr->offsets[hdr->read_idx % 3] + kObsFrameHeaderSize;
    CHECK(rot180_y[0] == 40 && rot180_y[size_t(h - 1) * w + (w - 1)] == 210);

    // Rotation 90 keeps stable 64x48 landscape canvas with black pillarbox borders (Y=16).
    sink.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(asym).set_rotation(webrtc::kVideoRotation_90).set_timestamp_us(3000).build());
    CHECK(hdr->cx == 64 && hdr->cy == 48);
    const uint8_t* rot90_y = base + hdr->offsets[hdr->read_idx % 3] + kObsFrameHeaderSize;
    CHECK(rot90_y[0] == 16);

    // Active OBS conflict guard refuses without overwriting active sink state.
    ObsVirtualCamSink second(map_name, false, 64, 48);
    second.OnFrame(frame);
    CHECK(hdr->state == kObsQueueStateReady);

    // Idle timeout clears to black and marks stopping.
    sink.tick(std::chrono::milliseconds(0));
    const uint8_t* cleared_y = base + hdr->offsets[hdr->read_idx % 3] + kObsFrameHeaderSize;
    CHECK(cleared_y[size_t(h / 2) * w + (w / 2)] == 16);
    CHECK(hdr->state == kObsQueueStateStopping);
  }
  CHECK(hdr->state == kObsQueueStateStopping);
  UnmapViewOfFile(base);
  CloseHandle(hm);

  // Fixed 1280x720 shared memory stays mapped across dynamic WebRTC resolution changes and clears on close().
  {
    const std::wstring fixed_map = L"RDPPlusTestVirtualCam_Fixed";
    HANDLE fhm = nullptr;
    const uint8_t* fbase = nullptr;
    const ObsQueueHeader* fhdr = nullptr;
    auto push_yuv = [](ObsVirtualCamSink& s, int w, int h, uint8_t yv, int64_t ts_us) {
      auto buf = webrtc::I420Buffer::Create(w, h);
      std::memset(buf->MutableDataY(), yv, size_t(buf->StrideY()) * h);
      std::memset(buf->MutableDataU(), 128, size_t(buf->StrideU()) * (h / 2));
      std::memset(buf->MutableDataV(), 128, size_t(buf->StrideV()) * (h / 2));
      s.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(buf).set_timestamp_us(ts_us).build());
    };
    {
      ObsVirtualCamSink sink(fixed_map, false);
      push_yuv(sink, 1280, 720, 90, 1000);
      fhm = OpenFileMappingW(FILE_MAP_READ, FALSE, fixed_map.c_str());
      CHECK(fhm != nullptr);
      fbase = static_cast<const uint8_t*>(MapViewOfFile(fhm, FILE_MAP_READ, 0, 0, 0));
      CHECK(fbase != nullptr);
      fhdr = reinterpret_cast<const ObsQueueHeader*>(fbase);
      CHECK(fhdr->cx == 1280 && fhdr->cy == 720);

      auto center_y = [&]() -> uint8_t {
        const uint8_t* slot = fbase + fhdr->offsets[fhdr->read_idx % 3] + kObsFrameHeaderSize;
        return slot[size_t(360) * 1280 + 640];
      };
      CHECK(center_y() == 90);
      push_yuv(sink, 640, 360, 110, 2000);
      CHECK(fhdr->cx == 1280 && fhdr->cy == 720 && center_y() == 110);
      push_yuv(sink, 480, 640, 130, 3000);
      CHECK(fhdr->cx == 1280 && fhdr->cy == 720 && center_y() == 130);
      push_yuv(sink, 960, 540, 150, 4000);
      CHECK(fhdr->cx == 1280 && fhdr->cy == 720 && center_y() == 150);
      push_yuv(sink, 1280, 720, 170, 5000);
      CHECK(fhdr->cx == 1280 && fhdr->cy == 720 && fhdr->write_idx == 5 && center_y() == 170);

      sink.close();
      CHECK(center_y() == 16);
      CHECK(fhdr->state == kObsQueueStateStopping);
    }
    UnmapViewOfFile(fbase);
    CloseHandle(fhm);
  }

  // 3) Live WASAPI check if VB-Cable is installed on this host.
  if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
    VirtualMicSink mic;
    std::vector<int16_t> pcm(480 * 2, 100);
    if (mic.write_pcm(pcm.data(), 480, 2)) {
      const std::wstring lower = fold_lower(mic.selected_device_name());
      CHECK(lower.find(L"16ch") == std::wstring::npos);
      CHECK(lower.find(L"cable input") != std::wstring::npos);
    }
    CoUninitialize();
  }

  // 4) Live Process Loopback API verification (Windows 10 2004+ / Windows 11).
  if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
    auto proc_client = LoopbackAudio::open_process_loopback();
    CHECK(proc_client != nullptr);
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    HRESULT hr = proc_client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &fmt, nullptr);
    if (FAILED(hr)) hr = proc_client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &fmt, nullptr);
    CHECK(SUCCEEDED(hr));
    Microsoft::WRL::ComPtr<IAudioCaptureClient> cap;
    CHECK(SUCCEEDED(proc_client->GetService(IID_PPV_ARGS(&cap))) && cap != nullptr);
    CHECK(SUCCEEDED(proc_client->Start()));
    CHECK(SUCCEEDED(proc_client->Stop()));
    CoUninitialize();
  }

  // 5) Pre-DTX monitor and continuous silent-source fallback policy.
  {
    LoopbackAudio::PreDtxMonitor mon;
    mon.observe_packet(true, 0);
    CHECK(mon.packets == 1 && mon.silent_packets == 1 && mon.peak == 0);
    for (unsigned i = 0; i < LoopbackAudio::PreDtxMonitor::kProbeAfterSilentFrames - 1; ++i) {
      mon.observe_frame(0);
      CHECK(!mon.should_start_probe());
    }
    mon.observe_frame(0);
    CHECK(mon.should_start_probe());
    // Continuous probing stays active across silence and signals periodic alternative retry.
    mon.begin_probe();
    CHECK(!mon.should_start_probe());
    for (unsigned i = 0; i < LoopbackAudio::PreDtxMonitor::kAlternativeRetryFrames - 1; ++i) {
      CHECK(!mon.observe_probe(0, 0));
      CHECK(!mon.should_retry_alternative());
    }
    CHECK(mon.probing);
    CHECK(mon.should_retry_alternative());
    // Primary audio resuming during an active probe cancels the probe and prevents false fallback.
    CHECK(!mon.observe_probe(1200, 600));
    CHECK(!mon.probing);
    // Active backup while primary remains silent switches cleanly.
    mon.reset_window();
    for (unsigned i = 0; i < LoopbackAudio::PreDtxMonitor::kProbeAfterSilentFrames; ++i) mon.observe_frame(0);
    CHECK(mon.should_start_probe());
    mon.begin_probe();
    CHECK(mon.observe_probe(1200, 0));
    // Nonzero primary audio resets quiet window.
    mon.reset_window();
    mon.observe_frame(0);
    mon.observe_frame(500);
    CHECK(mon.quiet_frames == 0 && !mon.should_start_probe());
  }

  std::cout << "virtual_av_tests passed\n";
  return 0;
}
