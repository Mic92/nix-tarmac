# Sourced with $work set by tests/e2e.sh and the fetch-tree check; the
# plugin's trees must match the builtin fetcher's

mkdir -p "$work/src/sub" "$work/src/empty"
echo hello >"$work/src/file.txt"
echo '#!/bin/sh' >"$work/src/run" && chmod +x "$work/src/run"
echo world >"$work/src/sub/nested.txt"
ln -s file.txt "$work/src/link"
ln "$work/src/file.txt" "$work/src/hardlink"
# members in a fixed order: file.txt comes again after its hard link
tar -C "$work" --no-recursion -cf "$work/src.tar" src/file.txt src src/empty src/sub src/sub/nested.txt \
  src/run src/link src/hardlink src/file.txt
echo replaced >"$work/src/sub/nested.txt"
tar -C "$work" -rf "$work/src.tar" src/sub/nested.txt
gzip "$work/src.tar"
url="file://$work/src.tar.gz"

# a zip keeps its executable bit and symlink only when libarchive reads the
# central directory, which it cannot do on a stream
python3 - "$work/src.zip" <<'EOF'
import sys, zipfile

with zipfile.ZipFile(sys.argv[1], "w") as z:
    for name, mode, data in [
        ("src/run", 0o100755, "#!/bin/sh\n"),
        ("src/link", 0o120777, "run"),
        ("src/sub/plain", 0o100644, "plain\n"),
        ("src/empty/", 0o040755, ""),
    ]:
        info = zipfile.ZipInfo(name, (2020, 1, 2, 3, 4, 6))
        info.create_system = 3
        info.external_attr = mode << 16
        z.writestr(info, data)
EOF
zip_url="file://$work/src.zip"

# fetch_tree NIX CACHE URL ARGS...: narHash, lastModified and the store path,
# copied into a new store and thus read in full
fetch_tree() {
  local nix=$1 cache=$2 src=$3
  shift 3
  XDG_CACHE_HOME=$cache "$nix" eval --extra-experimental-features 'nix-command flakes' --impure --raw \
    --store "$(mktemp -d -p "$work")" "$@" \
    --expr "let t = builtins.fetchTree { type = \"tarball\"; url = \"$src\"; };
      in builtins.toJSON (removeAttrs t [ \"outPath\" ] // { path = \"\${t}\"; })"
}

# compare_trees NAME NIX PLUGIN_FILES
compare_trees() {
  local v=$1 nix=$2 plugin=$3 builtin_hash plugin_hash builtin_zip plugin_zip hit_hash
  builtin_hash=$(fetch_tree "$nix" "$work/cache-builtin-$v" "$url")
  plugin_hash=$(fetch_tree "$nix" "$work/cache-plugin-$v" "$url" --plugin-files "$plugin")
  [[ -e "$work/cache-plugin-$v/nix/tarmac/pack.0" ]] || {
    echo "FAIL $v: plugin store not populated" >&2
    exit 1
  }
  [[ $builtin_hash == "$plugin_hash" ]] || {
    echo "FAIL $v: tree mismatch: builtin=$builtin_hash plugin=$plugin_hash" >&2
    exit 1
  }

  builtin_zip=$(fetch_tree "$nix" "$work/cache-builtin-$v" "$zip_url")
  plugin_zip=$(fetch_tree "$nix" "$work/cache-plugin-$v" "$zip_url" --plugin-files "$plugin")
  [[ $builtin_zip == "$plugin_zip" ]] || {
    echo "FAIL $v: zip mismatch: builtin=$builtin_zip plugin=$plugin_zip" >&2
    exit 1
  }

  # warm hit: served from the tarmac store without touching the tarball
  mv "$work/src.tar.gz" "$work/src.tar.gz.hidden"
  hit_hash=$(fetch_tree "$nix" "$work/cache-plugin-$v" "$url" --plugin-files "$plugin")
  mv "$work/src.tar.gz.hidden" "$work/src.tar.gz"
  [[ $hit_hash == "$builtin_hash" ]] || {
    echo "FAIL $v: cache hit mismatch: builtin=$builtin_hash plugin=$hit_hash" >&2
    exit 1
  }

  echo "OK $v: $builtin_hash"
}
