#include "loader_path.hh"

#include <cassert>

int main() {
  assert(darwin_nix_store_matches("/lib/libnixstore.2.31.5.dylib", "2.31.5"));
  assert(!darwin_nix_store_matches("/lib/libnixstore.2.31.50.dylib", "2.31.5"));

  assert(darwin_nix_store_matches(
      "/nix/store/hash-nix-store-2.31.5/lib/libnixstore.dylib", "2.31.5"));
  assert(darwin_nix_store_matches(
      "/nix/store/hash-nix-store-2.31.5+1/lib/libnixstore.dylib", "2.31.5"));
  assert(darwin_nix_store_matches(
      "/nix/store/hash-nix-store-2.35pre123/lib/libnixstore.dylib", "2.35"));

  assert(!darwin_nix_store_matches(
      "/nix/store/hash-nix-store-2.31.50/lib/libnixstore.dylib", "2.31.5"));
  assert(!darwin_nix_store_matches(
      "/nix/store/hash-nix-store-2.31.5-debug/lib/libnixstore.dylib",
      "2.31.5"));
  assert(!darwin_nix_store_matches(
      "/nix/store/hash-nix-2.31.5/lib/libnixstore.dylib", "2.31.5"));
  assert(!darwin_nix_store_matches(
      "/nix/store/hash-nix-store-2.31.5/lib/libnixutil.dylib", "2.31.5"));
}
