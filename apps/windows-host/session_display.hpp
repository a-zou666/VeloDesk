#pragma once
#include <windows.h>
#include <wtsapi32.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include "rdpplus/quality.hpp"

namespace rdpplus {
using DisplaySize = std::pair<int,int>;

struct DisplayRequest {
  int width = 0;
  int height = 0;
  int dpi_percent = 0; // 0 = unspecified; 100..500 when reported by viewer
  bool operator==(const DisplayRequest&) const = default;
};

constexpr std::array<int, 12> kWindowsDpiSteps = {
  100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500
};

inline std::optional<int> dpi_hint(std::string_view line) {
  constexpr std::string_view prefix = "a=x-rdpplus-dpi:";
  if (!line.starts_with(prefix)) return std::nullopt;
  line.remove_prefix(prefix.size());
  int pct = 0;
  auto r = std::from_chars(line.data(), line.data() + line.size(), pct);
  if (r.ec != std::errc{} || r.ptr != line.data() + line.size()) return std::nullopt;
  if (pct < 100 || pct > 500) return std::nullopt;
  return pct;
}

// Legacy display hints only set encoder limits. Require an explicit session-level request.
// When max_width/max_height are given, scale down proportionally AND scale dpi_percent
// proportionally so the logical desktop density stays matched to the viewer monitor.
inline std::optional<DisplayRequest> requested_display(std::string_view offer,
                                                       int max_width = 0,
                                                       int max_height = 0) {
  std::optional<DisplaySize> target;
  int dpi = 0;
  bool windows = false, adapt = false;
  while (!offer.empty()) {
    auto end = offer.find('\n');
    auto line = offer.substr(0, end);
    if (line.ends_with('\r')) line.remove_suffix(1);
    if (line.starts_with("m=")) break;
    if (line == "a=x-rdpplus-client:windows") windows = true;
    if (line == "a=x-rdpplus-match-display:1") adapt = true;
    if (line.starts_with("a=x-rdpplus-display:")) {
      if (target) return std::nullopt;
      target = display_hint(line);
      if (!target) return std::nullopt;
    } else if (line.starts_with("a=x-rdpplus-dpi:")) {
      auto parsed = dpi_hint(line);
      if (!parsed) return std::nullopt;
      dpi = *parsed;
    }
    if (end == offer.npos) break;
    offer.remove_prefix(end + 1);
  }
  if (!windows || !adapt || !target) return std::nullopt;
  DisplayRequest req{target->first, target->second, dpi};
  if (max_width > 0 && max_height > 0 && (req.width > max_width || req.height > max_height)) {
    const double ratio = std::min(double(max_width) / req.width, double(max_height) / req.height);
    req.width = std::max(640, int(std::floor(req.width * ratio)) & ~1);
    req.height = std::max(360, int(std::floor(req.height * ratio)) & ~1);
    if (req.dpi_percent >= 100) {
      req.dpi_percent = std::clamp(int(std::lround(req.dpi_percent * ratio)), 100, 500);
    }
  }
  return req;
}

inline bool better_mode(DisplaySize target, DisplaySize candidate, std::optional<DisplaySize> best) {
  if (candidate.first * static_cast<long long>(target.second) !=
      candidate.second * static_cast<long long>(target.first))
    return false;
  return !best || std::abs(candidate.first - target.first) < std::abs(best->first - target.first);
}

inline bool better_aspect_fallback(DisplaySize target, DisplaySize candidate,
                                   std::optional<DisplaySize> best) {
  if (target.first <= 0 || target.second <= 0 || candidate.first <= 0 || candidate.second <= 0)
    return false;
  const double target_ar = double(target.first) / target.second;
  const double cand_ar = double(candidate.first) / candidate.second;
  const double cand_ar_err = std::abs(cand_ar - target_ar);
  if (cand_ar_err > 0.20) return false;
  if (!best) return true;
  const double best_ar_err = std::abs(double(best->first) / best->second - target_ar);
  if (std::abs(cand_ar_err - best_ar_err) > 0.02) return cand_ar_err < best_ar_err;
  const bool cand_covers = candidate.first >= target.first && candidate.second >= target.second;
  const bool best_covers = best->first >= target.first && best->second >= target.second;
  if (cand_covers != best_covers) return cand_covers;
  return std::abs(candidate.first - target.first) + std::abs(candidate.second - target.second) <
         std::abs(best->first - target.first) + std::abs(best->second - target.second);
}

// Compute the closest valid Windows relative DPI step so that
// applied_width * 100 / kWindowsDpiSteps[idx] matches target_logical_width.
inline std::optional<int32_t> select_dpi_scale_rel(int applied_width,
                                                   int target_width,
                                                   int target_dpi_percent,
                                                   int32_t min_rel,
                                                   int32_t max_rel) {
  if (applied_width <= 0 || target_width <= 0 || target_dpi_percent < 100) return std::nullopt;
  if (min_rel > max_rel) return std::nullopt;
  const int rec_idx = std::clamp(-int(min_rel), 0, int(kWindowsDpiSteps.size()) - 1);
  const double target_logical_w = double(target_width) * 100.0 / target_dpi_percent;
  std::optional<int32_t> best_rel;
  double best_err = 1e18;
  for (int32_t rel = min_rel; rel <= max_rel; ++rel) {
    const int idx = rec_idx + int(rel);
    if (idx < 0 || idx >= int(kWindowsDpiSteps.size())) continue;
    const double logical_w = double(applied_width) * 100.0 / kWindowsDpiSteps[idx];
    const double err = std::abs(logical_w - target_logical_w);
    if (err < best_err - 0.5 || (std::abs(err - best_err) <= 0.5 && std::abs(rel) < std::abs(best_rel.value_or(99)))) {
      best_err = err;
      best_rel = rel;
    }
  }
  return best_rel;
}

inline int dpi_percent_for_rel(int32_t min_rel, int32_t rel) {
  const int rec_idx = std::clamp(-int(min_rel), 0, int(kWindowsDpiSteps.size()) - 1);
  const int idx = std::clamp(rec_idx + int(rel), 0, int(kWindowsDpiSteps.size()) - 1);
  return kWindowsDpiSteps[idx];
}

inline std::optional<int32_t> rel_for_dpi_percent(int32_t min_rel, int32_t max_rel, int dpi_percent) {
  const int rec_idx = std::clamp(-int(min_rel), 0, int(kWindowsDpiSteps.size()) - 1);
  std::optional<int32_t> best_rel;
  int best_diff = 10000;
  for (int32_t rel = min_rel; rel <= max_rel; ++rel) {
    const int idx = rec_idx + int(rel);
    if (idx < 0 || idx >= int(kWindowsDpiSteps.size())) continue;
    const int diff = std::abs(kWindowsDpiSteps[idx] - dpi_percent);
    if (diff < best_diff) {
      best_diff = diff;
      best_rel = rel;
    }
  }
  return best_rel;
}

namespace detail {
struct DisplayConfigSourceDpiScaleGet {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  int32_t minScaleRel;
  int32_t curScaleRel;
  int32_t maxScaleRel;
};
static_assert(sizeof(DisplayConfigSourceDpiScaleGet) == 32,
              "DISPLAYCONFIG_SOURCE_DPI_SCALE_GET must be 32 bytes");

struct DisplayConfigSourceDpiScaleSet {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  int32_t scaleRel;
};
static_assert(sizeof(DisplayConfigSourceDpiScaleSet) == 24,
              "DISPLAYCONFIG_SOURCE_DPI_SCALE_SET must be 24 bytes");

inline bool running_as_system() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<uint8_t> buf(size);
  bool is_system = false;
  if (size > 0 && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
    is_system = IsWellKnownSid(user->User.Sid, WinLocalSystemSid) != FALSE;
  }
  CloseHandle(token);
  return is_system;
}

class ScopedConsoleUserImpersonation {
  HANDLE token_ = nullptr;
  bool impersonated_ = false;
 public:
  explicit ScopedConsoleUserImpersonation(bool needed) {
    if (!needed) return;
    const DWORD sid = WTSGetActiveConsoleSessionId();
    if (sid == 0xFFFFFFFF) return;
    if (!WTSQueryUserToken(sid, &token_) || !token_) return;
    if (ImpersonateLoggedOnUser(token_)) impersonated_ = true;
  }
  ~ScopedConsoleUserImpersonation() {
    if (impersonated_) RevertToSelf();
    if (token_) CloseHandle(token_);
  }
  bool active() const { return impersonated_; }
};

inline bool primary_source_id(LUID& adapter_id, uint32_t& source_id) {
  UINT32 path_count = 0, mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS ||
      path_count == 0)
    return false;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                         &mode_count, modes.data(), nullptr) != ERROR_SUCCESS)
    return false;
  for (UINT32 i = 0; i < path_count; ++i) {
    const auto& src = paths[i].sourceInfo;
    if (src.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || src.modeInfoIdx >= mode_count)
      continue;
    const auto& pos = modes[src.modeInfoIdx].sourceMode.position;
    if (pos.x == 0 && pos.y == 0) {
      adapter_id = src.adapterId;
      source_id = src.id;
      return true;
    }
  }
  adapter_id = paths[0].sourceInfo.adapterId;
  source_id = paths[0].sourceInfo.id;
  return true;
}

inline bool query_dpi_scale(bool system_host, DisplayConfigSourceDpiScaleGet& out) {
  ScopedConsoleUserImpersonation imp(system_host);
  LUID adapter{};
  uint32_t source_id = 0;
  if (!primary_source_id(adapter, source_id)) return false;
  out = {};
  out.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3);
  out.header.size = sizeof(out);
  out.header.adapterId = adapter;
  out.header.id = source_id;
  return DisplayConfigGetDeviceInfo(&out.header) == ERROR_SUCCESS;
}

inline LONG set_dpi_scale_rel(bool system_host, int32_t rel) {
  ScopedConsoleUserImpersonation imp(system_host);
  LUID adapter{};
  uint32_t source_id = 0;
  if (!primary_source_id(adapter, source_id)) return ERROR_FILE_NOT_FOUND;
  DisplayConfigSourceDpiScaleSet req{};
  req.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4);
  req.header.size = sizeof(req);
  req.header.adapterId = adapter;
  req.header.id = source_id;
  req.scaleRel = rel;
  return DisplayConfigSetDeviceInfo(&req.header);
}

inline bool wait_for_display_settle(DisplaySize expected, int max_wait_ms = 600) {
  const DWORD start = GetTickCount();
  while (int(GetTickCount() - start) < max_wait_ms) {
    if (GetSystemMetrics(SM_CXSCREEN) == expected.first &&
        GetSystemMetrics(SM_CYSCREEN) == expected.second) {
      Sleep(100);
      return true;
    }
    Sleep(30);
  }
  Sleep(100);
  return false;
}
} // namespace detail

class SessionDisplay {
  DEVMODEW original_{};
  DISPLAY_DEVICEW primary_{};
  std::optional<DisplaySize> applied_;
  std::optional<int> original_dpi_percent_;
  std::optional<int> applied_dpi_percent_;
  std::filesystem::path restore_file_;
  bool system_host_ = false;
  static DisplaySize size(const DEVMODEW& m) { return {int(m.dmPelsWidth), int(m.dmPelsHeight)}; }
  bool current(DEVMODEW& m) const {
    m.dmSize = sizeof(m);
    return EnumDisplaySettingsW(primary_.DeviceName, ENUM_CURRENT_SETTINGS, &m) != FALSE;
  }
  void write_restore_file() const {
    if (restore_file_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(restore_file_.parent_path(), ec);
    const auto tmp = restore_file_.wstring() + L".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    char dev_utf8[128]{};
    WideCharToMultiByte(CP_UTF8, 0, primary_.DeviceName, -1, dev_utf8, sizeof(dev_utf8), nullptr, nullptr);
    out << dev_utf8 << '\n'
        << original_.dmPelsWidth << ' ' << original_.dmPelsHeight << ' '
        << original_.dmBitsPerPel << ' ' << original_.dmDisplayFrequency << ' '
        << original_.dmDisplayOrientation << ' ' << original_dpi_percent_.value_or(0) << '\n';
    out.close();
    MoveFileExW(tmp.c_str(), restore_file_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  }
  void clear_restore_file() const {
    if (restore_file_.empty()) return;
    std::error_code ec;
    std::filesystem::remove(restore_file_, ec);
  }
 public:
  SessionDisplay(const SessionDisplay&) = delete;
  SessionDisplay& operator=(const SessionDisplay&) = delete;

  static void recover_previous(const std::filesystem::path& file, bool system_host = false) {
    if (file.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;
    std::ifstream in(file);
    std::string dev_utf8;
    DWORD w = 0, h = 0, bpp = 0, freq = 0, orient = 0;
    int dpi_pct = 0;
    if (!std::getline(in, dev_utf8) || !(in >> w >> h >> bpp >> freq >> orient >> dpi_pct)) {
      std::filesystem::remove(file, ec);
      return;
    }
    in.close();
    if (GetSystemMetrics(SM_REMOTESESSION) == 0 && GetSystemMetrics(SM_CMONITORS) == 1 && !dev_utf8.empty()) {
      wchar_t dev_w[64]{};
      MultiByteToWideChar(CP_UTF8, 0, dev_utf8.c_str(), -1, dev_w, 64);
      DEVMODEW cur{};
      cur.dmSize = sizeof(cur);
      if (EnumDisplaySettingsW(dev_w, ENUM_CURRENT_SETTINGS, &cur) &&
          (cur.dmPelsWidth != w || cur.dmPelsHeight != h)) {
        DEVMODEW restore = cur;
        restore.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        restore.dmPelsWidth = w;
        restore.dmPelsHeight = h;
        if (bpp) { restore.dmFields |= DM_BITSPERPEL; restore.dmBitsPerPel = bpp; }
        if (freq) { restore.dmFields |= DM_DISPLAYFREQUENCY; restore.dmDisplayFrequency = freq; }
        LONG rc = ChangeDisplaySettingsExW(dev_w, &restore, nullptr, 0, nullptr);
        std::cout << "DISPLAY_RECOVER mode=" << w << 'x' << h << " code=" << rc << '\n';
        detail::wait_for_display_settle({int(w), int(h)});
      }
      if (dpi_pct >= 100) {
        detail::DisplayConfigSourceDpiScaleGet dpi_info{};
        if (detail::query_dpi_scale(system_host, dpi_info)) {
          if (auto rel = rel_for_dpi_percent(dpi_info.minScaleRel, dpi_info.maxScaleRel, dpi_pct)) {
            if (*rel != dpi_info.curScaleRel) {
              LONG rc = detail::set_dpi_scale_rel(system_host, *rel);
              std::cout << "DISPLAY_RECOVER dpi=" << dpi_pct << "% code=" << rc << '\n';
            }
          }
        }
      }
    }
    std::filesystem::remove(file, ec);
  }

  explicit SessionDisplay(std::optional<DisplayRequest> request,
                          std::filesystem::path restore_file = {},
                          bool system_host = false)
      : restore_file_(std::move(restore_file)),
        system_host_(system_host || detail::running_as_system()) {
    if (!request) return;
    if (GetSystemMetrics(SM_REMOTESESSION) != 0) {
      std::cerr << "DISPLAY_MATCH skipped=remote_session\n";
      return;
    }
    if (GetSystemMetrics(SM_CMONITORS) != 1) {
      std::cerr << "DISPLAY_MATCH skipped=multiple_monitors\n";
      return;
    }
    primary_.cb = sizeof(primary_);
    for (DWORD i = 0;; ++i) {
      if (!EnumDisplayDevicesW(nullptr, i, &primary_, 0)) {
        std::cerr << "DISPLAY_MATCH failed=primary\n";
        return;
      }
      if (primary_.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) break;
    }
    if (!current(original_)) {
      std::cerr << "DISPLAY_MATCH failed=current_mode\n";
      return;
    }
    detail::DisplayConfigSourceDpiScaleGet orig_dpi_info{};
    if (detail::query_dpi_scale(system_host_, orig_dpi_info)) {
      original_dpi_percent_ = dpi_percent_for_rel(orig_dpi_info.minScaleRel, orig_dpi_info.curScaleRel);
    }

    const DisplaySize target{request->width, request->height};
    DisplaySize effective_size = size(original_);
    bool mode_changed = false;

    if (size(original_) != target) {
      std::optional<DisplaySize> best;
      DEVMODEW mode{};
      mode.dmSize = sizeof(mode);
      for (DWORD i = 0; EnumDisplaySettingsW(primary_.DeviceName, i, &mode); ++i) {
        if (mode.dmBitsPerPel != original_.dmBitsPerPel ||
            mode.dmDisplayOrientation != original_.dmDisplayOrientation ||
            (mode.dmDisplayFlags & DM_INTERLACED))
          continue;
        if (better_mode(target, size(mode), best)) best = size(mode);
      }
      if (!best) {
        mode.dmSize = sizeof(mode);
        for (DWORD i = 0; EnumDisplaySettingsW(primary_.DeviceName, i, &mode); ++i) {
          if (mode.dmBitsPerPel != original_.dmBitsPerPel ||
              mode.dmDisplayOrientation != original_.dmDisplayOrientation ||
              (mode.dmDisplayFlags & DM_INTERLACED))
            continue;
          if (better_aspect_fallback(target, size(mode), best)) best = size(mode);
        }
      }
      if (!best) {
        std::cerr << "DISPLAY_MATCH skipped=no_matching_mode\n";
      } else if (best != size(original_)) {
        write_restore_file();
        DEVMODEW change = original_;
        change.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        change.dmPelsWidth = best->first;
        change.dmPelsHeight = best->second;
        LONG result = DISP_CHANGE_FAILED;
        for (int attempt = 0; attempt < 5; ++attempt) {
          result = ChangeDisplaySettingsExW(primary_.DeviceName, &change, nullptr, CDS_TEST, nullptr);
          if (result == DISP_CHANGE_SUCCESSFUL)
            result = ChangeDisplaySettingsExW(primary_.DeviceName, &change, nullptr, CDS_FULLSCREEN, nullptr);
          if (result != DISP_CHANGE_FAILED || attempt == 4) break;
          Sleep(250);
        }
        if (result == DISP_CHANGE_SUCCESSFUL) {
          applied_ = best;
          effective_size = *best;
          mode_changed = true;
          std::cout << "DISPLAY_MATCH applied=" << best->first << 'x' << best->second << '\n';
          detail::wait_for_display_settle(*best);
        } else {
          std::cerr << "DISPLAY_MATCH failed=change code=" << result << '\n';
        }
      }
    }

    // Match host Windows DPI scaling to the viewer's logical desktop width so a
    // 16" laptop at 125% controlling a 24" 1080p monitor at 100% stays crisp and 1:1.
    if (request->dpi_percent >= 100) {
      detail::DisplayConfigSourceDpiScaleGet dpi_info{};
      if (detail::query_dpi_scale(system_host_, dpi_info)) {
        if (auto target_rel = select_dpi_scale_rel(effective_size.first, request->width,
                                                   request->dpi_percent,
                                                   dpi_info.minScaleRel, dpi_info.maxScaleRel)) {
          const int cur_pct = dpi_percent_for_rel(dpi_info.minScaleRel, dpi_info.curScaleRel);
          const int want_pct = dpi_percent_for_rel(dpi_info.minScaleRel, *target_rel);
          if (!original_dpi_percent_) original_dpi_percent_ = cur_pct;
          if (*target_rel != dpi_info.curScaleRel) {
            if (!mode_changed) write_restore_file();
            LONG rc = detail::set_dpi_scale_rel(system_host_, *target_rel);
            if (rc == ERROR_SUCCESS) {
              applied_dpi_percent_ = want_pct;
              const int lw = int(std::lround(double(effective_size.first) * 100.0 / want_pct));
              const int lh = int(std::lround(double(effective_size.second) * 100.0 / want_pct));
              std::cout << "DISPLAY_DPI_MATCH applied=" << want_pct << "% from=" << cur_pct
                        << "% viewer_dpi=" << request->dpi_percent << "% logical=" << lw << 'x' << lh << '\n';
              Sleep(150);
            } else {
              std::cerr << "DISPLAY_DPI_MATCH failed code=" << rc << " want=" << want_pct << "%\n";
            }
          } else {
            std::cout << "DISPLAY_DPI_MATCH unchanged=" << cur_pct << "% viewer_dpi="
                      << request->dpi_percent << "%\n";
          }
        }
      } else {
        std::cerr << "DISPLAY_DPI_MATCH skipped=query_failed\n";
      }
    }

    if (!applied_ && !applied_dpi_percent_) {
      clear_restore_file();
    }
  }

  ~SessionDisplay() {
    if (!applied_ && !applied_dpi_percent_) return;
    if (applied_) {
      DEVMODEW now{};
      if (!current(now) || size(now) != applied_ || now.dmDisplayOrientation != original_.dmDisplayOrientation) {
        std::cerr << "DISPLAY_RESTORE skipped=display_changed\n";
      } else {
        auto result = ChangeDisplaySettingsExW(primary_.DeviceName, &original_, nullptr, 0, nullptr);
        if (result != DISP_CHANGE_SUCCESSFUL)
          std::cerr << "DISPLAY_RESTORE failed code=" << result << '\n';
        else {
          std::cout << "DISPLAY_RESTORE ok\n";
          detail::wait_for_display_settle(size(original_));
        }
      }
    }
    if (applied_dpi_percent_ && original_dpi_percent_) {
      detail::DisplayConfigSourceDpiScaleGet dpi_info{};
      if (detail::query_dpi_scale(system_host_, dpi_info)) {
        if (auto orig_rel = rel_for_dpi_percent(dpi_info.minScaleRel, dpi_info.maxScaleRel, *original_dpi_percent_)) {
          if (*orig_rel != dpi_info.curScaleRel) {
            LONG rc = detail::set_dpi_scale_rel(system_host_, *orig_rel);
            if (rc != ERROR_SUCCESS)
              std::cerr << "DISPLAY_DPI_RESTORE failed code=" << rc << '\n';
            else
              std::cout << "DISPLAY_DPI_RESTORE ok=" << *original_dpi_percent_ << "%\n";
          }
        }
      } else {
        std::cerr << "DISPLAY_DPI_RESTORE skipped=query_failed\n";
      }
    }
    clear_restore_file();
  }
};
}
