#pragma once
#include "rdpplus/clipboard.hpp"
#include "clipboard_files.hpp"
#include <optional>
#include <vector>

class ClipboardChannel : public webrtc::DataChannelObserver {
 public:
  explicit ClipboardChannel(bool synthetic, bool system_host = false)
      : synthetic_(synthetic), system_host_(system_host) {}
  ~ClipboardChannel() {
    if (channel_) {
      channel_->UnregisterObserver();
      channel_->Close();
    }
    if (owner_) {
      DestroyWindow(owner_);
      owner_ = nullptr;
    }
  }
  bool attach(webrtc::scoped_refptr<webrtc::DataChannelInterface> channel) {
    if (channel_ || !channel->ordered() || !channel->reliable()) return false;
    channel_ = channel;
    channel_->RegisterObserver(this);
    return true;
  }
  void tick() {
    std::lock_guard lock(mutex_);
    if (!enabled_ || !channel_ || channel_->state() != webrtc::DataChannelInterface::kOpen) return;
    if (synthetic_) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < retry_after_) return;
    if (system_host_) follow_input_desktop();
    const DWORD sequence = GetClipboardSequenceNumber();
    if (sequence == sequence_) return;
    if (!OpenClipboard(nullptr)) {
      retry_after_ = now + 25ms;
      return;
    }
    retry_after_ = {};
    const bool has_files = clipboard_has_files();
    const int format_count = CountClipboardFormats();
    std::optional<std::vector<uint8_t>> text;
    if (!has_files && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
      auto data = GetClipboardData(CF_UNICODETEXT);
      if (data) {
        auto size = GlobalSize(data);
        auto p = static_cast<const wchar_t*>(GlobalLock(data));
        if (p) {
          text = rp::sanitize_clipboard_utf16(p, size / sizeof(wchar_t));
          GlobalUnlock(data);
        }
      }
    }
    const DWORD observed = GetClipboardSequenceNumber();
    CloseClipboard();

    if (has_files) {
      // Never transfer files or file path text attached by Explorer/WeChat.
      // Clear previously synced remote text so pasting on the other side won't emit stale text.
      if (has_remote_synced_text_) {
        if (send({})) {
          has_remote_synced_text_ = false;
          last_sent_.clear();
          last_written_.clear();
          sequence_ = observed;
        } else {
          retry_after_ = now + 25ms;
        }
      } else {
        last_sent_.clear();
        last_written_.clear();
        sequence_ = observed;
      }
      return;
    }

    if (text && !text->empty()) {
      if (!rp::valid_clipboard(*text) || *text == last_sent_ || *text == last_written_) {
        sequence_ = observed;
        return;
      }
      if (send(*text)) {
        last_sent_ = std::move(*text);
        last_written_.clear();
        has_remote_synced_text_ = true;
        sequence_ = observed;
      } else {
        retry_after_ = now + 25ms;
      }
      return;
    }

    if (format_count == 0 || (text && text->empty())) {
      if (has_remote_synced_text_) {
        if (send({})) {
          has_remote_synced_text_ = false;
          last_sent_.clear();
          last_written_.clear();
          sequence_ = observed;
        } else {
          retry_after_ = now + 25ms;
        }
      } else {
        sequence_ = observed;
      }
      return;
    }

    // Non-file, non-text format (e.g. image/custom): keep current text state and advance sequence.
    sequence_ = observed;
  }
  void OnMessage(const webrtc::DataBuffer& buffer) override {
    std::lock_guard lock(mutex_);
    if (!buffer.binary) {
      if (buffer.data.size() > 3) return;
      std::string command(buffer.data.cdata<char>(), buffer.data.size());
      if (command == "on") {
        enabled_ = true;
        sequence_ = synthetic_ ? 0 : GetClipboardSequenceNumber();
        last_sent_.clear();
        last_written_.clear();
        has_remote_synced_text_ = false;
        retry_after_ = {};
        if (synthetic_) {
          std::u16string value = u"Remote clipboard \u2713";
          auto p = reinterpret_cast<const uint8_t*>(value.data());
          send(std::vector<uint8_t>(p, p + value.size() * 2));
        }
      } else if (command == "off") {
        enabled_ = false;
        last_sent_.clear();
        last_written_.clear();
        has_remote_synced_text_ = false;
      }
      return;
    }
    auto b = std::span<const uint8_t>(buffer.data.data(), buffer.data.size());
    if (!enabled_ || !rp::valid_clipboard(b)) return;
    if (synthetic_) {
      last_sent_.assign(b.begin(), b.end());
      std::cout << "TEST_CLIPBOARD units=" << b.size() / 2 << '\n';
      return;
    }
    if (system_host_) follow_input_desktop();
    HWND owner = ensure_owner();
    bool opened = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
      if (OpenClipboard(owner)) {
        opened = true;
        break;
      }
      Sleep(5);
    }
    if (!opened) return;

    if (b.empty()) {
      const bool cleared = EmptyClipboard() != FALSE;
      sequence_ = GetClipboardSequenceNumber();
      CloseClipboard();
      if (cleared) {
        last_sent_.clear();
        last_written_.clear();
        has_remote_synced_text_ = false;
      }
      return;
    }

    const auto normalized = rp::normalize_clipboard_crlf_utf16(b);
    auto memory = GlobalAlloc(GMEM_MOVEABLE, normalized.size() + 2);
    if (!memory) {
      CloseClipboard();
      return;
    }
    auto p = static_cast<uint8_t*>(GlobalLock(memory));
    if (!p) {
      GlobalFree(memory);
      CloseClipboard();
      return;
    }
    std::copy(normalized.begin(), normalized.end(), p);
    p[normalized.size()] = p[normalized.size() + 1] = 0;
    GlobalUnlock(memory);

    bool ok = false;
    if (EmptyClipboard()) ok = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
    sequence_ = GetClipboardSequenceNumber();
    CloseClipboard();
    if (!ok) {
      GlobalFree(memory);
    } else {
      last_sent_.assign(b.begin(), b.end());
      last_written_ = normalized;
      has_remote_synced_text_ = false;
    }
  }
  void OnStateChange() override {}
  void OnBufferedAmountChange(uint64_t) override {}

 private:
  HWND ensure_owner() {
    if (!owner_ || !IsWindow(owner_)) {
      owner_ = CreateWindowExW(0, L"STATIC", L"RDPPlus Clipboard", 0, 0, 0, 0, 0, HWND_MESSAGE,
                               nullptr, GetModuleHandle(nullptr), nullptr);
    }
    return owner_;
  }
  bool send(const std::vector<uint8_t>& b) {
    return channel_ && channel_->state() == webrtc::DataChannelInterface::kOpen &&
           channel_->buffered_amount() < 65536 &&
           channel_->Send(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(b.data(), b.size()), true));
  }
  bool synthetic_;
  bool system_host_;
  bool enabled_ = false;
  bool has_remote_synced_text_ = false;
  DWORD sequence_ = 0;
  HWND owner_ = nullptr;
  std::mutex mutex_;
  std::chrono::steady_clock::time_point retry_after_{};
  std::vector<uint8_t> last_sent_;
  std::vector<uint8_t> last_written_;
  webrtc::scoped_refptr<webrtc::DataChannelInterface> channel_;
};
