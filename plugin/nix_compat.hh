// Shims over Nix C++ API churn so the rest of the plugin has no version
// conditionals. NIX_COMPAT_VERSION_* come from meson.
#pragma once

#include <nix/store/derivations.hh>
#include <nix/store/path.hh>
#include <nix/store/store-dir-config.hh>

#include <string>
#include <string_view>
#include <utility>

#define TARMAC_NIX_AT_LEAST(major, minor)                                      \
  (NIX_COMPAT_VERSION_MAJOR > (major) ||                                       \
   (NIX_COMPAT_VERSION_MAJOR == (major) &&                                     \
    NIX_COMPAT_VERSION_MINOR >= (minor)))

// Store / SourceAccessor grew an anchor() key function and the Store API
// settled enough for TarmacStore.
#define TARMAC_HAVE_STORE TARMAC_NIX_AT_LEAST(2, 35)

#if TARMAC_NIX_AT_LEAST(2, 35)
#define TARMAC_ANCHOR_OVERRIDE                                                 \
  void anchor() override {}
#else
#define TARMAC_ANCHOR_OVERRIDE
#endif

// 2.36 split Derivation into a template over its inputs, moved the ATerm
// (de)serialiser into nix::derivation and renamed the registerDrvOutput
// hook to registerDrvOutputUnchecked.
#if TARMAC_NIX_AT_LEAST(2, 36)
#include <nix/store/derivation/aterm.hh>
#define TARMAC_REGISTER_DRV_OUTPUT registerDrvOutputUnchecked
#else
#define TARMAC_REGISTER_DRV_OUTPUT registerDrvOutput
#endif

// Both new in 2.37, but a month apart.
#if __has_include(<nix/store/named-key.hh>)
#include <nix/store/named-key.hh>
#else
#include <nix/store/keys.hh>
#endif
#if __has_include(<nix/util/filename.hh>)
#define TARMAC_HAVE_FILENAME
#include <nix/util/filename.hh>
#endif

namespace nix_compat {

#if TARMAC_HAVE_STORE
using PublicKeys = decltype(nix::getDefaultPublicKeys());

inline auto parseDrv(const nix::StoreDirConfig &store, std::string &&text,
                     std::string_view name) -> nix::Derivation {
#if TARMAC_NIX_AT_LEAST(2, 36)
  return nix::derivation::parse(store, std::move(text), name);
#else
  return nix::parseDerivation(store, std::move(text), name);
#endif
}

inline auto unparseDrv(const nix::StoreDirConfig &store,
                       const nix::Derivation &drv) -> std::string {
#if TARMAC_NIX_AT_LEAST(2, 36)
  return nix::derivation::unparse(drv, store, false);
#else
  return drv.unparse(store, false);
#endif
}

// store paths a .drv refers to (input sources and input derivations)
inline auto drvReferences(const nix::Derivation &drv) -> nix::StorePathSet {
#if TARMAC_NIX_AT_LEAST(2, 36)
  nix::StorePathSet refs;
  for (const auto &input : drv.inputs) {
    refs.insert(input.getBaseStorePath());
  }
  return refs;
#else
  auto refs = drv.inputSrcs;
  for (const auto &[inputDrv, node] : drv.inputDrvs.map) {
    refs.insert(inputDrv);
  }
  return refs;
#endif
}
#endif

// Directory entries are nix::Filename since 2.37, std::string before.
#ifdef TARMAC_HAVE_FILENAME
inline auto toFilename(const std::string &name) -> nix::Filename {
  return nix::Filename::fromStringThrowing(name);
}
inline auto fromFilename(const nix::Filename &name) -> const std::string & {
  return name.str();
}
#else
inline auto toFilename(const std::string &name) -> const std::string & {
  return name;
}
inline auto fromFilename(const std::string &name) -> const std::string & {
  return name;
}
#endif

} // namespace nix_compat
