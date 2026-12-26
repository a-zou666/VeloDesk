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
  return false;
}

inline bool query_dpi_scale(bool system_host, DisplayConfigSourceDpiScaleGet& out) {
  ScopedConsoleUserImpersonation imp(system_host);
  if (system_host && !imp.active()) return false;
  LUID adapter{};
  uint32_t source_id = 0;
  if (!primary_source_id(adapter, source_id)) return false;
  out = {};
  out.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3);
  out.header.size = sizeof(out);
  out.header.adapterId = adapter;
  out.header.id = source_id;
  return DisplayConfigGetDeviceInfo(&out.header) == ERROR_SUCCESS &&
         out.minScaleRel <= 0 && out.maxScaleRel >= 0 &&
         out.minScaleRel <= out.curScaleRel && out.curScaleRel <= out.maxScaleRel &&
         int64_t(out.curScaleRel) - out.minScaleRel < int64_t(kWindowsDpiSteps.size());
}

inline LONG set_dpi_scale_rel(bool system_host, int32_t rel) {
  ScopedConsoleUserImpersonation imp(system_host);
  if (system_host && !imp.active()) return ERROR_ACCESS_DENIED;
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
  int consecutive = 0;
  while (int(GetTickCount() - start) < max_wait_ms) {
    if (GetSystemMetrics(SM_CXSCREEN) == expected.first &&
        GetSystemMetrics(SM_CYSCREEN) == expected.second) {
      if (++consecutive >= 3) return true;
    } else consecutive = 0;
    Sleep(12);
  }
  std::cerr << "DISPLAY_SETTLE timeout=" << expected.first << 'x' << expected.second << '\n';
  return false;
}
inline bool wait_for_dpi(bool system_host, int expected) {
  const DWORD start = GetTickCount();
  int matches = 0;
  do {
    Sleep(15);
    DisplayConfigSourceDpiScaleGet info{};
    if (query_dpi_scale(system_host, info) &&
        dpi_percent_for_rel(info.minScaleRel, info.curScaleRel) == expected) {
      if (++matches == 2) return true;
    } else matches = 0;
  } while (GetTickCount() - start < 150);
  std::cerr << "DISPLAY_DPI_SETTLE timeout=" << expected << '\n';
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
  bool record_written_ = false;
  std::string monitor_id_;
  static DisplaySize size(const DEVMODEW& m) { return {int(m.dmPelsWidth), int(m.dmPelsHeight)}; }
  bool current(DEVMODEW& m) const {
    m.dmSize = sizeof(m);
    return EnumDisplaySettingsW(primary_.DeviceName, ENUM_CURRENT_SETTINGS, &m) != FALSE;
  }
  static std::string monitor_id(const wchar_t* device) {
    DISPLAY_DEVICEW monitor{};
    monitor.cb = sizeof(monitor);
    for (DWORD i = 0; EnumDisplayDevicesW(device, i, &monitor, EDD_GET_DEVICE_INTERFACE_NAME); ++i) {
      if (!(monitor.StateFlags & DISPLAY_DEVICE_ACTIVE)) continue;
      char id[512]{};
      if (WideCharToMultiByte(CP_UTF8, 0, monitor.DeviceID, -1, id, sizeof(id), nullptr, nullptr))
        return id;
    }
    return {};
  }

  static bool validate_display(const wchar_t* device, const std::string& identity, DEVMODEW& mode) {
    if (GetSystemMetrics(SM_REMOTESESSION) != 0 || GetSystemMetrics(SM_CMONITORS) != 1)
      return false;
    DISPLAY_DEVICEW primary{};
    primary.cb = sizeof(primary);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &primary, 0); ++i) {
      if (!(primary.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) continue;
      if (wcscmp(device, primary.DeviceName) != 0 ||
          (!identity.empty() && identity != monitor_id(device))) return false;
      mode = {};
      mode.dmSize = sizeof(mode);
      return EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode) != FALSE;
    }
    return false;
  }

  // Startup recovery and normal teardown must prove the same postconditions.
  // A failed query, transient topology change or unrelated new mode is not
  // evidence that the user intentionally replaced this display.
  static bool restore_verified(const wchar_t* device, const std::string& identity,
                               const DEVMODEW& original, int dpi, bool system_host,
                               std::optional<DisplaySize> expected, int expected_dpi) {
    DEVMODEW mode{};
    auto original_mode = [&] {
      return size(mode) == size(original) && mode.dmDisplayOrientation == original.dmDisplayOrientation &&
             (!original.dmBitsPerPel || mode.dmBitsPerPel == original.dmBitsPerPel) &&
             (!original.dmDisplayFrequency || mode.dmDisplayFrequency == original.dmDisplayFrequency);
    };
    if (!validate_display(device, identity, mode) ||
        mode.dmDisplayOrientation != original.dmDisplayOrientation ||
        (expected && size(mode) != *expected && size(mode) != size(original))) {
      std::cerr << "DISPLAY_RESTORE deferred=display_validation\n";
      return false;
    }
    if (!original_mode()) {
      DEVMODEW change = mode;
      change.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
      change.dmPelsWidth = original.dmPelsWidth;
      change.dmPelsHeight = original.dmPelsHeight;
      if (original.dmBitsPerPel) {
        change.dmFields |= DM_BITSPERPEL;
        change.dmBitsPerPel = original.dmBitsPerPel;
      }
      if (original.dmDisplayFrequency) {
        change.dmFields |= DM_DISPLAYFREQUENCY;
        change.dmDisplayFrequency = original.dmDisplayFrequency;
      }
      const LONG rc = ChangeDisplaySettingsExW(device, &change, nullptr, 0, nullptr);
      if (rc != DISP_CHANGE_SUCCESSFUL) {
        std::cerr << "DISPLAY_RESTORE failed code=" << rc << '\n';
        return false;
      }
    }
    if (!detail::wait_for_display_settle(size(original)) ||
        !validate_display(device, identity, mode) || !original_mode()) return false;
    if (dpi) {
      detail::DisplayConfigSourceDpiScaleGet info{};
      if (!detail::query_dpi_scale(system_host, info)) return false;
      const auto current = dpi_percent_for_rel(info.minScaleRel, info.curScaleRel);
      if (current != dpi) {
        if (expected_dpi && current != expected_dpi) return false;
        const auto rel = rel_for_dpi_percent(info.minScaleRel, info.maxScaleRel, dpi);
        if (!rel || dpi_percent_for_rel(info.minScaleRel, *rel) != dpi) return false;
        const LONG rc = detail::set_dpi_scale_rel(system_host, *rel);
        if (rc != ERROR_SUCCESS) {
          std::cerr << "DISPLAY_DPI_RESTORE failed code=" << rc << '\n';
          return false;
        }
      }
      if (!detail::wait_for_dpi(system_host, dpi)) return false;
    }
    return validate_display(device, identity, mode) && original_mode();
  }

  bool write_restore_file(DisplaySize expected, int expected_dpi = 0) {
    if (restore_file_.empty()) return true;
    std::error_code ec;
    std::filesystem::create_directories(restore_file_.parent_path(), ec);
    const auto tmp = restore_file_.wstring() + L".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) {
      std::cerr << "DISPLAY_MATCH skipped=restore_file_open_failed\n";
      return false;
    }
    char dev_utf8[128]{};
    WideCharToMultiByte(CP_UTF8, 0, primary_.DeviceName, -1, dev_utf8, sizeof(dev_utf8), nullptr, nullptr);
    out << dev_utf8 << '\n'
        << original_.dmPelsWidth << ' ' << original_.dmPelsHeight << ' '
        << original_.dmBitsPerPel << ' ' << original_.dmDisplayFrequency << ' '
        << original_.dmDisplayOrientation << ' ' << original_dpi_percent_.value_or(0) << '\n'
        << expected.first << ' ' << expected.second << ' ' << expected_dpi << '\n'
        << monitor_id_ << '\n';
    out.close();
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (record_written_ ? MOVEFILE_REPLACE_EXISTING : 0);
    if (!out || !MoveFileExW(tmp.c_str(), restore_file_.c_str(), flags)) {
      std::cerr << "DISPLAY_MATCH skipped=restore_file_write_failed\n";
      return false;
    }
    record_written_ = true;
    return true;
  }

  static void clear_restore_file(const std::filesystem::path& file) {
    if (file.empty()) return;
    std::error_code ec;
    std::filesystem::remove(file, ec);
    if (ec) std::cerr << "DISPLAY_RESTORE cleanup_failed code=" << ec.value() << '\n';
  }
 public:
  SessionDisplay(const SessionDisplay&) = delete;
  SessionDisplay& operator=(const SessionDisplay&) = delete;

  static void recover_previous(const std::filesystem::path& file, bool system_host = false) {
    if (file.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;
    std::ifstream in(file);
    std::string dev_utf8, identity;
    DEVMODEW original{};
    int dpi = 0, expected_dpi = 0;
    std::optional<DisplaySize> expected;
    wchar_t device[64]{};
    if (!std::getline(in, dev_utf8) || dev_utf8.empty() || dev_utf8.find('\0') != std::string::npos ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dev_utf8.c_str(), -1, device, 64) ||
        !(in >> original.dmPelsWidth >> original.dmPelsHeight >> original.dmBitsPerPel >>
          original.dmDisplayFrequency >> original.dmDisplayOrientation >> dpi) ||
        !original.dmPelsWidth || !original.dmPelsHeight || original.dmDisplayOrientation > DMDO_270 ||
        (dpi && (dpi < 100 || dpi > 500))) {
      std::cerr << "DISPLAY_RECOVER deferred=invalid_record\n";
      return;
    }
    // Older records end after the original mode and DPI.
    in >> std::ws;
    if (!in.eof()) {
      DisplaySize applied;
      std::string rest;
      if (!(in >> applied.first >> applied.second >> expected_dpi) || applied.first <= 0 ||
          applied.second <= 0 || (expected_dpi && (expected_dpi < 100 || expected_dpi > 500)) ||
          !std::getline(in, rest) || !rest.empty() || !std::getline(in, identity)) {
        std::cerr << "DISPLAY_RECOVER deferred=invalid_target\n";
        return;
      }
      expected = applied;
    }
    in.close();
    if (!restore_verified(device, identity, original, dpi, system_host, expected, expected_dpi)) {
      std::cerr << "DISPLAY_RECOVER deferred=unverified\n";
      return;
    }
    clear_restore_file(file);
    std::cout << "DISPLAY_RECOVER ok\n";
  }

  explicit SessionDisplay(std::optional<DisplayRequest> request,
                          std::filesystem::path restore_file = {},
                          bool system_host = false)
      : restore_file_(std::move(restore_file)),
        system_host_(system_host || detail::running_as_system()) {
    if (!request) return;
    if (!restore_file_.empty()) {
      recover_previous(restore_file_, system_host_);
      std::error_code ec;
      if (std::filesystem::exists(restore_file_, ec) || ec) {
        std::cerr << "DISPLAY_MATCH skipped=pending_restore\n";
        return;
      }
    }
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
    monitor_id_ = monitor_id(primary_.DeviceName);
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
        if (!write_restore_file(*best)) return;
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
          Sleep(25u << attempt);
        }
        if (result == DISP_CHANGE_SUCCESSFUL) {
          applied_ = best;
          effective_size = *best;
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
          if (!original_dpi_percent_) {
            if (applied_) {
              std::cerr << "DISPLAY_DPI_MATCH skipped=original_scale_unknown\n";
              return;
            }
            original_dpi_percent_ = cur_pct;
          }
          if (*target_rel != dpi_info.curScaleRel) {
            if (!write_restore_file(effective_size, want_pct)) return;
            LONG rc = detail::set_dpi_scale_rel(system_host_, *target_rel);
            if (rc == ERROR_SUCCESS) {
              applied_dpi_percent_ = want_pct;
              const int lw = int(std::lround(double(effective_size.first) * 100.0 / want_pct));
              const int lh = int(std::lround(double(effective_size.second) * 100.0 / want_pct));
              std::cout << "DISPLAY_DPI_MATCH applied=" << want_pct << "% from=" << cur_pct
                        << "% viewer_dpi=" << request->dpi_percent << "% logical=" << lw << 'x' << lh << '\n';
              detail::wait_for_dpi(system_host_, want_pct);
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
  }

  bool can_reuse() const {
    if ((!applied_ && !applied_dpi_percent_) || GetSystemMetrics(SM_REMOTESESSION) != 0 ||
        GetSystemMetrics(SM_CMONITORS) != 1) return false;
    DEVMODEW mode{};
    if (!validate_display(primary_.DeviceName, monitor_id_, mode) || size(mode) != applied_.value_or(size(original_)) ||
        mode.dmDisplayOrientation != original_.dmDisplayOrientation) return false;
    if (!applied_dpi_percent_) return true;
    detail::DisplayConfigSourceDpiScaleGet info{};
    return detail::query_dpi_scale(system_host_, info) &&
           dpi_percent_for_rel(info.minScaleRel, info.curScaleRel) == *applied_dpi_percent_;
  }

  ~SessionDisplay() {
    if (!applied_ && !applied_dpi_percent_ && !record_written_) return;
    if (!restore_verified(primary_.DeviceName, monitor_id_, original_, original_dpi_percent_.value_or(0),
                          system_host_, applied_.value_or(size(original_)), applied_dpi_percent_.value_or(0))) {
      std::cerr << "DISPLAY_RESTORE deferred=unverified\n";
      return;
    }
    if (record_written_) clear_restore_file(restore_file_);
    std::cout << "DISPLAY_RESTORE ok\n";
  }
};
}
