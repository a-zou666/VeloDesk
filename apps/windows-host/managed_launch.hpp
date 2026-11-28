#pragma once
#include <filesystem>
#include <optional>
#include <string>

struct ManagedLaunch {
  std::filesystem::path directory;
  unsigned long parent;
};
inline std::optional<ManagedLaunch> managed_launch(const std::filesystem::path& config, const std::string& parent) {
  if(config.filename()!=L"host.conf" || !config.is_absolute() || parent.empty() || parent.size()>10 || parent.find_first_not_of("0123456789")!=std::string::npos)return {};
  try {
    auto pid=std::stoull(parent);if(pid==0 || pid>0xffffffffULL)return {};
    return ManagedLaunch{config.parent_path(),static_cast<unsigned long>(pid)};
  } catch(...) {return {};}
}
