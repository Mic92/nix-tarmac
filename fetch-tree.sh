#!/usr/bin/env bash
# fetch-tree.sh PLUGIN_DIR WORK ARCHIVE: its tree read through the plugin's
# SourceAccessor is the tree the builtin fetcher reads: the same narHash,
# the same store path once the tree is copied into a store, and the same
# listing, every directory read with builtins.readDir. Copying the tree and
# reading its directories go through the accessor's readDirectory; the
# narHash alone does not (the plugin computes it from its own tree). Read
# cold (just fetched) and warm (from the plugin's cache, with the archive
# gone). ARCHIVE is src.tar.gz or src.zip: a zip's modes and symlinks are
# in its central directory, which libarchive reads only from a file it can
# seek. Offline: the archive is a file:// URL.
set -euo pipefail
plugin=$1
work=$2
archive=$3
mkdir -p "$work/src/sub/deeper" "$work/src/.hidden"
echo hello >"$work/src/file.txt"
echo world >"$work/src/sub/nested.txt"
echo deep >"$work/src/sub/deeper/leaf"
echo dots >"$work/src/sub/..."
echo space >"$work/src/sub/a b"
echo hidden >"$work/src/.hidden/x"
printf '#!/bin/sh\n' >"$work/src/run.sh"
chmod +x "$work/src/run.sh"
ln -s file.txt "$work/src/link"
mkdir "$work/src/empty"
tar -C "$work" -czf "$work/src.tar.gz" src
python3 - "$work" <<'EOF'
import os, stat, sys, zipfile

os.chdir(sys.argv[1])
with zipfile.ZipFile("src.zip", "w") as z:
    for top, dirs, files in os.walk("src"):
        dirs.sort()
        for name in [top] + sorted(os.path.join(top, f) for f in files):
            st = os.lstat(name)
            info = zipfile.ZipInfo(name + "/" if name == top else name)
            info.create_system = 3
            info.external_attr = st.st_mode << 16
            data = os.readlink(name) if stat.S_ISLNK(st.st_mode) else ""
            if stat.S_ISREG(st.st_mode):
                data = open(name, "rb").read()
            z.writestr(info, data)
EOF

expr="let
  t = builtins.fetchTree { type = \"tarball\"; url = \"file://$work/$archive\"; };
  walk = p: builtins.mapAttrs
    (n: type: if type == \"directory\" then walk \"\${p}/\${n}\" else type)
    (builtins.readDir p);
in builtins.toJSON { inherit (t) narHash; path = t.outPath; tree = walk t.outPath; }"

# a fresh store and cache each: a store path already valid would not be
# copied again, and so not read through the accessor
read_tree() {
  local name=$1
  shift
  XDG_CACHE_HOME=$work/cache-$name nix eval --impure --raw \
    --extra-experimental-features 'nix-command flakes' \
    --store "local?root=$work/root-$name" "$@" --expr "$expr"
}

builtin=$(read_tree builtin)
# what is compared is the whole listing, not the store path alone (toJSON
# would make a set with an outPath attribute that path alone)
for want in '"narHash":"sha256-' '"run.sh":"regular"' '"link":"symlink"' '"empty":{}' '"leaf":"regular"'; do
  [[ $builtin == *"$want"* ]] || {
    echo "FAIL $archive: the builtin fetcher's result lacks $want: $builtin" >&2
    exit 1
  }
done
plugin_cold=$(read_tree plugin --plugin-files "$plugin")
[[ -e $work/cache-plugin/nix/tarmac/pack.0 ]] || {
  echo "FAIL $archive: the plugin did not fetch it" >&2
  exit 1
}
mv "$work/$archive" "$work/$archive.hidden"
cp -r "$work/cache-plugin" "$work/cache-plugin-warm"
plugin_warm=$(read_tree plugin-warm --plugin-files "$plugin")

same() {
  [[ $2 == "$builtin" ]] || {
    echo "FAIL $archive $1: the plugin's tree differs from the builtin fetcher's" >&2
    echo "builtin: $builtin" >&2
    echo "plugin:  $2" >&2
    exit 1
  }
}
same cold "$plugin_cold"
same warm "$plugin_warm"
echo "OK $archive: $builtin"
