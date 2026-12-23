// Loads the plugin build for the running Nix from
// nix-tarmac-versions/<version>/. The Nix ABI changes with every version, so
// this file must not use any Nix API.
#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

// Mangled name of the std::string nix::nixVersion. It is exported by
// libnixstore, or by the program itself since Nix 2.37.
#ifdef __APPLE__
constexpr const char *kNixVersionSymbol = "_ZN3nix10nixVersionE";
#else
constexpr const char *kNixVersionSymbol = "_ZN3nix10nixVersionB5cxx11E";
#endif

// "2.37.0pre2026_abc" and "2.37.0+1" both give "2.37.0", like nix_soversion in
// meson.build
auto running_nix_version() -> std::string {
  const auto *version =
      static_cast<const std::string *>(dlsym(RTLD_DEFAULT, kNixVersionSymbol));
  if (version == nullptr) {
    return {};
  }
  return version->substr(0, version->find_first_of("+p"));
}

void warn(const std::string &message) {
  const std::string line =
      "nix-tarmac: " + message + ". falling back to the builtin fetcher\n";
  std::fputs(line.c_str(), stderr);
}

auto versions_dir() -> std::filesystem::path {
  // any object inside this shared object locates the file it was loaded from
  static const int kAnchor = 0;
  Dl_info info{};
  if (dladdr(&kAnchor, &info) == 0 || info.dli_fname == nullptr) {
    return {};
  }
  return std::filesystem::path(info.dli_fname).parent_path().parent_path() /
         "nix-tarmac-versions";
}

auto plugin_for_running_nix() -> std::filesystem::path {
  const auto version = running_nix_version();
  if (version.empty()) {
    return {};
  }
  return versions_dir() / version / ("nix-tarmac." TARMAC_MODULE_SUFFIX);
}

} // namespace

// runs once while Nix loads plugins, before it starts any threads
extern "C" [[gnu::visibility("default")]] void nix_plugin_entry() {
  std::filesystem::path plugin;
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  if (const char *override = std::getenv("NIX_TARMAC_PLUGIN_OVERRIDE")) {
    plugin = override;
  } else {
    plugin = plugin_for_running_nix();
  }
  if (plugin.empty() || !std::filesystem::exists(plugin)) {
    warn("no plugin build matching the running Nix in '" +
         versions_dir().string() + "'");
    return;
  }
  if (dlopen(plugin.c_str(), RTLD_NOW | RTLD_GLOBAL) == nullptr) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    warn("failed to load '" + plugin.string() + "': " + dlerror());
  }
}
