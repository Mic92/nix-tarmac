#!/usr/bin/env bash
# usage: after_reset.sh PLUGIN_DIR WORK_DIR
# A nix has a cache open while another process resets it. If its tarmac://
# store handed out a path of that cache, it says at exit, once, that the
# cache was reset, and exits 1; if not, it exits 0. A write that ends in the
# removed cache, and a lookup that finds its path there, fail with the error
# that the cache was reset.
# Each row is one nix on a cache of its own: it evaluates `taken`, runs
# through builtins.exec a second nix that resets the cache, and evaluates
# the rest.
set -euo pipefail

export plugin=$1
work=$2
mkdir -p "$work/src"
nixargs=(--extra-experimental-features 'nix-command flakes' --plugin-files "$plugin")
unsafe=(--option allow-unsafe-native-code-during-evaluation true)
for name in a b; do
  mkdir "$work/src/$name"
  echo "$name" >"$work/src/$name/f"
  tar -C "$work/src" -cf "$work/$name.tar" "$name"
done

# the plugin resets a cache that holds a poison file when it next opens it
cat >"$work/reset.sh" <<'EOF'
echo corrupt >"$cache/poison"
exec nix eval --extra-experimental-features nix-command \
  --plugin-files "$plugin" --store "tarmac://$cache" --expr '"reset"'
EOF
cat >"$work/lib.nix" <<EOF
rec {
  drv = name: (derivation { inherit name; system = "x"; builder = "x"; }).drvPath;
  file = name: builtins.toFile name "contents";
  tree = name: builtins.fetchTree { type = "tarball"; url = "file://$work/\${name}.tar"; };
  read = name: builtins.readFile "\${tree name}/f";
  after = taken: rest:
    builtins.seq taken (builtins.seq (builtins.exec [ "bash" "$work/reset.sh" ]) rest);
}
EOF

failed=0
# judge NAME STATUS PRINTS SAID COMMAND...: the command must exit with STATUS,
# print what matches PRINTS and say SAID times that its cache was reset
judge() {
  local name=$1 wanted=$2 prints=$3 said=$4 status=0 out count
  shift 4
  out=$("$@" 2>"$work/$name.err") || status=$?
  count=$(grep -c "was reset after this process opened it" "$work/$name.err") || true
  if [[ $status == "$wanted" && $out == $prints && $count == "$said" ]]; then
    echo "OK $name"
    return
  fi
  echo "FAIL $name: exit status $status, printed '$out', said it $count times" >&2
  cat "$work/$name.err" >&2
  failed=1
}

# apply STORE EXPR [FLAG]: one nix evaluates EXPR over lib.nix
apply() {
  nix eval "${@:3}" --impure "${nixargs[@]}" "${unsafe[@]}" --store "$1" \
    --file "$work/lib.nix" --apply "lib: with lib; $2"
}

# row NAME WRITTEN EXPR SAID [STATUS PRINTS]: another process evaluates
# WRITTEN first; STATUS is 1 if the nix says so and 0 if it does not
row() {
  export cache=$work/$1
  apply "tarmac://$cache" "$2" >/dev/null
  judge "$1" "${5:-$4}" "${6-/nix/store/*}" "$4" apply "tarmac://$cache" "$3" --raw
}

# a path taken before the reset, at each place the store hands one out
row wrote null 'let path = drv "wrote"; in after path path' 1
row wrote-file null 'let path = file "wrote-file"; in after path path' 1
row found 'drv "found"' 'let path = drv "found"; in after path path' 1
row found-file 'file "found-file"' 'let path = file "found-file"; in after path path' 1
# two paths of one store are said once; without a reset nothing is said
row twice null 'let path = drv "twice"; in after (builtins.seq (file "twice") path) path' 1
row none null 'drv "none"' 0
# a path looked up only after the reset is found in the removed cache: the
# lookup fails
row looked 'drv "looked"' 'after null (drv "looked")' 1 1 ''
row looked-file 'file "looked-file"' 'after null (file "looked-file")' 1 1 ''
# three stores in one nix, each hands out a path; the cache that is reset is
# the one the nix evaluates in and does not use again
export cache=$work/two-stores
apply "tarmac://$work/two-stores-from" 'file "two"' >/dev/null
judge two-stores 1 '' 1 nix copy "${nixargs[@]}" "${unsafe[@]}" --impure \
  --eval-store "tarmac://$cache" \
  --from "tarmac://$work/two-stores-from" --to "tarmac://$work/two-stores-to" \
  --expr "with import $work/lib.nix; let path = file \"two\"; in after path path"

# nix-instantiate, which buffers what it prints
export cache=$work/instantiate
judge instantiate 1 '/nix/store/*' 1 nix-instantiate --eval --read-write-mode --raw \
  --plugin-files "$plugin" "${unsafe[@]}" --store "tarmac://$cache" \
  -E "with import $work/lib.nix; let path = drv \"instantiate\"; in after path path"

# the tarball fetcher, whose cache is reset between two fetches, fails to
# store the second tarball: its write ends in the removed cache
fetch() {
  export XDG_CACHE_HOME=$work/$1/xdg
  export cache=$XDG_CACHE_HOME/nix/tarmac
  judge "$1" 1 '' 1 apply "$2" 'after (read "a") (read "b")' --raw
}
fetch fetch "tarmac://$work/fetch/store"
fetch fetch-local "$work/fetch-local/store"
[[ $failed == 0 ]]
