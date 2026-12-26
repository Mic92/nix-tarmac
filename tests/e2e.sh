#!/usr/bin/env bash
# fetch a tarball flake input with the builtin fetcher and with the plugin;
# the tree attributes must match and the plugin must actually populate its
# store
set -euo pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
system=$(nix eval --raw --impure --expr builtins.currentSystem)
if [[ $# -gt 0 ]]; then
  versions=$*
else
  versions=$(nix eval --json "$repo#packages.$system" --apply builtins.attrNames |
    jq -r '.[] | select(startswith("plugin-")) | ltrimstr("plugin-") | select(. != "dispatcher")')
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

mkdir -p "$work/src/sub"
echo hello >"$work/src/file.txt"
echo world >"$work/src/sub/nested.txt"
ln -s file.txt "$work/src/link"
ln "$work/src/file.txt" "$work/src/hardlink"
tar -C "$work" -cf "$work/src.tar" src/file.txt src
echo replaced >"$work/src/sub/nested.txt"
tar -C "$work" -rf "$work/src.tar" src/sub/nested.txt
gzip "$work/src.tar"
url="file://$work/src.tar.gz"
# narHash and lastModified
attrs_of() {
  echo "builtins.toJSON (removeAttrs (builtins.fetchTree { type = \"tarball\"; url = \"$1\"; }) [ \"outPath\" ])"
}
expr=$(attrs_of "$url")

# a zip keeps its executable bit and symlink only when libarchive reads the
# central directory, which it cannot do on a stream
python3 - "$work/src.zip" <<'EOF'
import sys, zipfile

with zipfile.ZipFile(sys.argv[1], "w") as z:
    for name, mode, data in [
        ("src/run", 0o100755, "#!/bin/sh\n"),
        ("src/link", 0o120777, "run"),
        ("src/sub/plain", 0o100644, "plain\n"),
    ]:
        info = zipfile.ZipInfo(name, (2020, 1, 2, 3, 4, 6))
        info.create_system = 3
        info.external_attr = mode << 16
        z.writestr(info, data)
EOF
zip_expr=$(attrs_of "file://$work/src.zip")

for v in $versions; do
  nixbin=$(nix build --no-link --print-out-paths "$repo#plugin-$v.nix.out")/bin/nix
  plugin=$(nix build --no-link --print-out-paths "$repo#plugin-$v")/lib/nix/plugins
  common=(--extra-experimental-features 'nix-command flakes' --impure --raw)

  export XDG_CACHE_HOME="$work/cache-builtin-$v"
  builtin_hash=$("$nixbin" eval "${common[@]}" --expr "$expr")

  export XDG_CACHE_HOME="$work/cache-plugin-$v"
  plugin_hash=$("$nixbin" eval "${common[@]}" --plugin-files "$plugin" --expr "$expr")

  [[ -e "$XDG_CACHE_HOME/nix/tarmac-cache/v3/pack.0" ]] || {
    echo "FAIL $v: plugin store not populated" >&2
    exit 1
  }
  [[ $builtin_hash == "$plugin_hash" ]] || {
    echo "FAIL $v: tree mismatch: builtin=$builtin_hash plugin=$plugin_hash" >&2
    exit 1
  }

  export XDG_CACHE_HOME="$work/cache-builtin-$v"
  builtin_zip=$("$nixbin" eval "${common[@]}" --expr "$zip_expr")
  export XDG_CACHE_HOME="$work/cache-plugin-$v"
  plugin_zip=$("$nixbin" eval "${common[@]}" --plugin-files "$plugin" --expr "$zip_expr")
  [[ $builtin_zip == "$plugin_zip" ]] || {
    echo "FAIL $v: zip mismatch: builtin=$builtin_zip plugin=$plugin_zip" >&2
    exit 1
  }

  # warm hit: served from the tarmac store without touching the tarball
  mv "$work/src.tar.gz" "$work/src.tar.gz.hidden"
  hit_hash=$("$nixbin" eval "${common[@]}" --plugin-files "$plugin" --expr "$expr")
  mv "$work/src.tar.gz.hidden" "$work/src.tar.gz"
  [[ $hit_hash == "$builtin_hash" ]] || {
    echo "FAIL $v: cache hit mismatch" >&2
    exit 1
  }

  echo "OK $v: $builtin_hash"
done

# lockable tarball protocol (#19): a `Link: <...>; rel="immutable"` header
# on the redirect must end up in the lock instead of the moving URL
immut_dir=$work/immutable
mkdir -p "$immut_dir/releases/1234"
cp "$work/src.tar.gz" "$immut_dir/releases/1234/src.tar.gz"
cat >"$immut_dir/server.py" <<'EOF'
import http.server, sys

class H(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/channel/src.tar.gz":
            port = self.server.server_address[1]
            target = f"http://127.0.0.1:{port}/releases/1234/src.tar.gz"
            self.send_response(302)
            self.send_header("Location", target)
            self.send_header(
                "Link", f'<{target}?rev=0123456789abcdef0123456789abcdef01234567&lastModified=1700000000>; rel="immutable"'
            )
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        super().do_GET()

    def log_message(self, *args):
        pass

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
print(srv.server_address[1], flush=True)
srv.serve_forever()
EOF
coproc SERVER { cd "$immut_dir" && exec python3 server.py; }
read -r port <&"${SERVER[0]}"
trap 'kill $SERVER_PID 2>/dev/null; rm -rf "$work"' EXIT
channel_url="http://127.0.0.1:$port/channel/src.tar.gz"

for v in $versions; do
  nixbin=$(nix build --no-link --print-out-paths "$repo#plugin-$v.nix.out")/bin/nix
  plugin=$(nix build --no-link --print-out-paths "$repo#plugin-$v")/lib/nix/plugins
  common=(--extra-experimental-features 'nix-command flakes' --json)

  export XDG_CACHE_HOME="$work/cache-immut-builtin-$v"
  builtin_lock=$("$nixbin" flake prefetch "${common[@]}" "$channel_url" | jq -cS .locked)
  for run in cold warm; do
    export XDG_CACHE_HOME="$work/cache-immut-plugin-$v"
    plugin_lock=$("$nixbin" flake prefetch "${common[@]}" --plugin-files "$plugin" "$channel_url" | jq -cS .locked)
    [[ $builtin_lock == "$plugin_lock" ]] || {
      echo "FAIL immutable $v ($run): builtin=$builtin_lock plugin=$plugin_lock" >&2
      exit 1
    }
  done
  echo "OK immutable $v: $plugin_lock"
done

# unsupported Nix (< 2.34): the dispatcher must fall back to the builtin
# fetcher. Pinned, because nixpkgs has since dropped nix_2_31
old_nixpkgs=github:NixOS/nixpkgs/f4b6996c4e8b9ee06ce147ec344c885f51071b14
nixbin=$(nix build --no-link --print-out-paths "$old_nixpkgs#nixVersions.nix_2_31.out")/bin/nix
plugin=$(nix build --no-link --print-out-paths "$repo#plugin-dispatcher")/lib/nix/plugins
export XDG_CACHE_HOME="$work/cache-degrade"
ref_hash=$("$nixbin" eval --extra-experimental-features 'nix-command flakes' \
  --impure --raw --expr "$expr")
out=$("$nixbin" eval --extra-experimental-features 'nix-command flakes' \
  --impure --raw --plugin-files "$plugin" --expr "$expr" 2>"$work/degrade.log")
grep -q 'falling back to the builtin fetcher' "$work/degrade.log" || {
  echo "FAIL degrade: expected fallback warning" >&2
  exit 1
}
[[ $out == "$ref_hash" ]] || {
  echo "FAIL degrade: narHash mismatch" >&2
  exit 1
}
echo "OK degrade: builtin fallback on nix_2_31"

# eval store: drvs land in the pack CAS, building copies them out to
# the real store on demand
for v in $versions; do
  # TarmacStore needs the >= 2.35 Store API
  case $v in nix_2_3[0-4]) continue ;; esac
  nixbin=$(nix build --no-link --print-out-paths "$repo#plugin-$v.nix.out")/bin/nix
  plugin=$(nix build --no-link --print-out-paths "$repo#plugin-$v")/lib/nix/plugins
  export XDG_CACHE_HOME="$work/cache-evalstore-$v"
  evalstore="tarmac://$work/evalstore-$v"
  # a fresh salt keeps the drv out of /nix/store from earlier runs
  buildexpr="derivation {
    name = \"tarmac-e2e-$RANDOM$RANDOM\";
    system = builtins.currentSystem;
    builder = \"/bin/sh\";
    args = [ \"-c\" \"echo ok > \$out\" ];
    note = builtins.toFile \"note.txt\" \"hello\";
  }"
  common=(--extra-experimental-features 'nix-command flakes' --impure
    --plugin-files "$plugin" --eval-store "$evalstore")

  drv=$("$nixbin" eval "${common[@]}" --raw --expr "($buildexpr).drvPath")
  [[ -e $work/evalstore-$v/v3/pack.0 ]] || {
    echo "FAIL evalstore $v: store not populated" >&2
    exit 1
  }
  [[ -e $drv ]] && {
    echo "FAIL evalstore $v: drv leaked into /nix/store" >&2
    exit 1
  }
  # hash-part lookup must find the drv in the meta table
  found=$("$nixbin" store path-from-hash-part \
    --extra-experimental-features 'nix-command flakes' \
    --plugin-files "$plugin" --store "$evalstore" "${drv:11:32}")
  [[ $found == "$drv" ]] || {
    echo "FAIL evalstore $v: queryPathFromHashPart" >&2
    exit 1
  }
  out=$("$nixbin" build "${common[@]}" --no-link --print-out-paths --expr "$buildexpr")
  [[ $(cat "$out") == ok ]] || {
    echo "FAIL evalstore $v: build output mismatch" >&2
    exit 1
  }
  # queryValidPaths: a copy brings in only what the eval store lacks
  copy=$("$nixbin" copy "${common[@]}" --to "$evalstore" "$drv" "$out" 2>&1) &&
    [[ $copy == *"copying 1 paths"* ]] || {
    echo "FAIL evalstore $v: queryValidPaths: $copy" >&2
    exit 1
  }
  # records copied without their blobs, as after a GC: the .drv is invalid
  # and its record dropped
  mdb=$(nix build --no-link --print-out-paths nixpkgs#lmdb.bin)/bin
  mkdir -p "$work/collected-$v/v3/index"
  touch "$work/collected-$v/v3/pack.0"
  "$mdb/mdb_dump" -s meta "$work/evalstore-$v/v3/index" | "$mdb/mdb_load" -s meta "$work/collected-$v/v3/index"
  collected=(--plugin-files "$plugin" --store "tarmac://$work/collected-$v")
  invalid=$("$nixbin-store" "${collected[@]}" --check-validity --print-invalid "$drv" "${drv%.drv}-x.drv")
  [[ $invalid == "$drv"$'\n'"${drv%.drv}-x.drv" &&
    $("$nixbin" store path-from-hash-part --extra-experimental-features nix-command \
      "${collected[@]}" "${drv:11:32}" 2>&1) == *"no store path"* ]] || {
    echo "FAIL evalstore $v: collected: $invalid" >&2
    exit 1
  }
  "$repo/tests/store_add.sh" "$nixbin" "$plugin" "$work/storeadd-$v"
  echo "OK evalstore $v: eval + build via $evalstore"
done
