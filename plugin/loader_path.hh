#pragma once

#include <filesystem>
#include <string>
#include <string_view>

inline auto darwin_nix_store_matches(const std::filesystem::path &image,
                                     const std::string &soversion) -> bool {
  const auto name = image.filename();
  if (name != "libnixstore.dylib") {
    return name == "libnixstore." + soversion + ".dylib";
  }

  const auto output = image.parent_path().parent_path().filename().string();
  constexpr std::string_view marker = "-nix-store-";
  const auto pos = output.rfind(marker);
  if (pos == std::string::npos) {
    return false;
  }
  std::string_view version = output;
  version.remove_prefix(pos + marker.size());
  if (!version.starts_with(soversion)) {
    return false;
  }
  const auto suffix = version.substr(soversion.size());
  return suffix.empty() || suffix.starts_with('+') || suffix.starts_with("pre");
}
