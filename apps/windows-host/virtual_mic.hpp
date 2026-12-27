#pragma once
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cwctype>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace rdpplus::host {

inline std::wstring fold_lower(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t ch : s) out.push_back(static_cast<wchar_t>(std::towlower(ch)));
  return out;
}

inline std::string wide_to_utf8(std::wstring_view s) {
  if (s.empty()) return {};
  const int need = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), need, nullptr, nullptr);
  return out;
}

// True for any VB-Cable virtual endpoint (input, 16ch, output). Loopback capture must skip these
// so tablet uplink PCM written to CABLE Input is never looped back to Android speakers as echo.
inline bool is_virtual_audio_device(std::wstring_view name) {
  const std::wstring lower = fold_lower(name);
  return lower.find(L"vb-audio") != std::wstring::npos ||
         lower.find(L"cable in") != std::wstring::npos ||
         lower.find(L"cable out") != std::wstring::npos;
}

// True for third-party remote-desktop virtual audio devices that should be
// deprioritized behind real hardware speakers when choosing a loopback fallback.
inline bool is_deprioritized_virtual_render_device(std::wstring_view name) {
  const std::wstring lower = fold_lower(name);
  return lower.find(L"todesk") != std::wstring::npos ||
         lower.find(L"sunlogin") != std::wstring::npos ||
         lower.find(L"teamviewer") != std::wstring::npos ||
         lower.find(L"parsec") != std::wstring::npos ||
         lower.find(L"anydesk") != std::wstring::npos;
}

struct RenderCandidate {
  std::wstring id;
  std::wstring name;
  bool is_default = false;
  bool audible = true;
};

// Pure selection policy for loopback render fallback:
// 1) audible default real hardware device
// 2) audible non-default real hardware device
// 3) non-audible default/real hardware device
// 4) deprioritized third-party virtual render device (audible preferred) as last resort
// Strictly excludes VB-Cable/virtual-mic devices and any id in avoid_ids.
inline int select_render_candidate(const std::vector<RenderCandidate>& candidates,
                                   const std::vector<std::wstring>& avoid_ids,
                                   const std::wstring& injection_id = L"") {
  auto is_avoided = [&](const std::wstring& id) {
    if (id.empty()) return true;
    if (!injection_id.empty() && id == injection_id) return true;
    return std::find(avoid_ids.begin(), avoid_ids.end(), id) != avoid_ids.end();
  };
  int def_audible_real = -1;
  int audible_real = -1;
  int def_real = -1;
  int any_real = -1;
  int def_audible_virt = -1;
  int audible_virt = -1;
  int any_virt = -1;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const auto& c = candidates[i];
    if (is_avoided(c.id)) continue;
    if (is_virtual_audio_device(c.name)) continue;
    const int idx = static_cast<int>(i);
    if (is_deprioritized_virtual_render_device(c.name)) {
      if (c.is_default && c.audible && def_audible_virt < 0) def_audible_virt = idx;
      if (c.audible && audible_virt < 0) audible_virt = idx;
      if (any_virt < 0) any_virt = idx;
    } else {
      if (c.is_default && c.audible && def_audible_real < 0) def_audible_real = idx;
      if (c.audible && audible_real < 0) audible_real = idx;
      if (c.is_default && def_real < 0) def_real = idx;
      if (any_real < 0) any_real = idx;
    }
  }
  if (def_audible_real >= 0) return def_audible_real;
  if (audible_real >= 0) return audible_real;
  if (def_real >= 0) return def_real;
  if (any_real >= 0) return any_real;
  if (def_audible_virt >= 0) return def_audible_virt;
  if (audible_virt >= 0) return audible_virt;
  return any_virt;
}

inline bool is_voicemeeter_device(std::wstring_view name) {
  return fold_lower(name).find(L"voicemeeter") != std::wstring::npos;
}

// Matches a virtual audio cable render endpoint (never a real speaker, preventing acoustic feedback).
inline bool is_virtual_mic_name(std::wstring_view name, std::wstring_view custom_filter = L"") {
  const std::wstring lower = fold_lower(name);
  if (!custom_filter.empty()) return lower.find(fold_lower(custom_filter)) != std::wstring::npos;
  // Skip the 16-channel VB-Cable endpoint and Voicemeeter playback routers (which feed real speakers).
  if (lower.find(L"16ch") != std::wstring::npos || lower.find(L"16 ch") != std::wstring::npos ||
      lower.find(L"cable output") != std::wstring::npos || is_voicemeeter_device(lower)) {
    return false;
  }
  return lower.find(L"cable input") != std::wstring::npos || lower.find(L"vb-audio") != std::wstring::npos;
}

class VirtualMicSink {
 public:
  ~VirtualMicSink() { close(); }

  const std::wstring& selected_device_name() const { return selected_name_; }

  bool write_pcm(const int16_t* samples, size_t frames, int channels) {
    if (!samples || frames == 0 || (channels != 1 && channels != 2)) return false;
    if (!ensure_open()) return false;

    UINT32 buffer_frames = 0;
    UINT32 padding = 0;
    if (FAILED(client_->GetBufferSize(&buffer_frames)) || FAILED(client_->GetCurrentPadding(&padding))) {
      close();
      return false;
    }
    const UINT32 avail = buffer_frames > padding ? buffer_frames - padding : 0;
    if (avail < frames) return false;

    BYTE* data = nullptr;
    HRESULT hr = render_->GetBuffer(static_cast<UINT32>(frames), &data);
    if (FAILED(hr) || !data) {
      close();
      return false;
    }
    int peak = 0;
    const size_t sample_count = frames * static_cast<size_t>(channels);
    for (size_t i = 0; i < sample_count; ++i) {
      const int v = samples[i] < 0 ? -static_cast<int>(samples[i]) : static_cast<int>(samples[i]);
      if (v > peak) peak = v;
    }
    auto* dst = reinterpret_cast<int16_t*>(data);
    if (channels == 2) {
      std::copy_n(samples, frames * 2, dst);
    } else {
      for (size_t i = 0; i < frames; ++i) {
        dst[i * 2] = samples[i];
        dst[i * 2 + 1] = samples[i];
      }
    }
    hr = render_->ReleaseBuffer(static_cast<UINT32>(frames), 0);
    if (FAILED(hr)) {
      close();
      return false;
    }
    if (peak > 0) {
      const auto now = std::chrono::steady_clock::now();
      if (last_pcm_log_ == std::chrono::steady_clock::time_point{} ||
          now - last_pcm_log_ >= std::chrono::seconds(5)) {
        last_pcm_log_ = now;
        std::cout << "VIRTUAL_MIC_PCM frames=" << frames << " ch=" << channels << " peak=" << peak << '\n';
      }
    }
    return true;
  }

  void close() {
    if (client_) client_->Stop();
    render_.Reset();
    client_.Reset();
    selected_name_.clear();
  }

 private:
  template <class T>
  using Com = Microsoft::WRL::ComPtr<T>;

  static void unmute_endpoint(IMMDevice* dev, const char* tag) {
    if (!dev) return;
    Com<IAudioEndpointVolume> ep_vol;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(ep_vol.GetAddressOf()))) &&
        ep_vol) {
      BOOL muted = FALSE;
      if (SUCCEEDED(ep_vol->GetMute(&muted)) && muted) {
        ep_vol->SetMute(FALSE, nullptr);
        std::cout << "VIRTUAL_MIC " << tag << "=1\n";
      }
    }
  }

  bool ensure_open() {
    if (client_ && render_) return true;
    const auto now = std::chrono::steady_clock::now();
    if (last_attempt_ != std::chrono::steady_clock::time_point{} &&
        now - last_attempt_ < std::chrono::seconds(3)) {
      return false;
    }
    last_attempt_ = now;

    Com<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
      return false;
    }
    Com<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection))) {
      return false;
    }
    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) return false;

    std::wstring custom;
    if (const wchar_t* env = _wgetenv(L"RDPPLUS_VIRTUAL_MIC"); env && *env) custom = env;

    Com<IMMDevice> matched;
    std::wstring matched_name;
    Com<IMMDevice> fallback;
    std::wstring fallback_name;
    for (UINT i = 0; i < count; ++i) {
      Com<IMMDevice> dev;
      if (FAILED(collection->Item(i, &dev))) continue;
      Com<IPropertyStore> props;
      if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) continue;
      PROPVARIANT var;
      PropVariantInit(&var);
      static constexpr PROPERTYKEY kDeviceFriendlyName = {
          {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
      if (SUCCEEDED(props->GetValue(kDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
        const std::wstring name = var.pwszVal;
        if (is_virtual_mic_name(name, custom)) {
          if (!custom.empty() || fold_lower(name).find(L"cable input") != std::wstring::npos) {
            matched = dev;
            matched_name = name;
            PropVariantClear(&var);
            break;
          }
          if (!fallback) {
            fallback = dev;
            fallback_name = name;
          }
        }
      }
      PropVariantClear(&var);
    }
    if (!matched && fallback) {
      matched = std::move(fallback);
      matched_name = std::move(fallback_name);
    }

    if (!matched) {
      if (!logged_missing_) {
        logged_missing_ = true;
        std::cout << "VIRTUAL_MIC status=missing hint=install_vbcable\n";
      }
      return false;
    }

    if (FAILED(matched->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(client_.GetAddressOf())))) {
      client_.Reset();
      return false;
    }
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    HRESULT hr = client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
        1000000, 0, &fmt, nullptr);
    if (FAILED(hr) || FAILED(client_->GetService(IID_PPV_ARGS(&render_))) || FAILED(client_->Start())) {
      close();
      return false;
    }
    selected_name_ = matched_name;
    if (custom.empty()) {
      // Unmute only our dedicated virtual cable render/capture endpoints so tablet mic audio reaches apps.
      unmute_endpoint(matched.Get(), "endpoint_unmuted");
      Com<IMMDeviceCollection> cap_coll;
      if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &cap_coll)) && cap_coll) {
        UINT cap_count = 0;
        cap_coll->GetCount(&cap_count);
        static constexpr PROPERTYKEY kCapFriendlyName = {
            {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
        for (UINT i = 0; i < cap_count; ++i) {
          Com<IMMDevice> cap_dev;
          if (FAILED(cap_coll->Item(i, &cap_dev))) continue;
          Com<IPropertyStore> cap_props;
          if (FAILED(cap_dev->OpenPropertyStore(STGM_READ, &cap_props))) continue;
          PROPVARIANT cap_var;
          PropVariantInit(&cap_var);
          if (SUCCEEDED(cap_props->GetValue(kCapFriendlyName, &cap_var)) &&
              cap_var.vt == VT_LPWSTR && cap_var.pwszVal) {
            const std::wstring cap_lower = fold_lower(cap_var.pwszVal);
            if (cap_lower.find(L"cable output") != std::wstring::npos &&
                cap_lower.find(L"vb-audio") != std::wstring::npos) {
              unmute_endpoint(cap_dev.Get(), "capture_unmuted");
            }
          }
          PropVariantClear(&cap_var);
        }
      }
    }
    logged_missing_ = false;
    if (!logged_ready_) {
      logged_ready_ = true;
      std::cout << "VIRTUAL_MIC status=ready device=" << wide_to_utf8(selected_name_) << '\n';
    }
    return true;
  }

  Com<IAudioClient> client_;
  Com<IAudioRenderClient> render_;
  std::wstring selected_name_;
  std::chrono::steady_clock::time_point last_attempt_{};
  std::chrono::steady_clock::time_point last_pcm_log_{};
  bool logged_missing_ = false;
  bool logged_ready_ = false;
};

}  // namespace rdpplus::host
