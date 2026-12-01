#!/usr/bin/env bash
# eval-store.sh PLUGIN_DIR WORK: a derivation or a path stored through the
# plugin's eval store costs one synchronous flush of the index (none where
# the kernel names its boot), and is there for a second process. The
# flushes are counted by a preloaded msync that passes every call on.
# Two evaluations, each into a fresh store, differ in
# how many objects they store: what a process flushes however much it
# stores (opening the index, for one) is in both and drops out of the
# difference. Offline, no nixpkgs. Linux only: LD_PRELOAD.
set -euo pipefail
shopt -s inherit_errexit
plugin=$1
work=$2
few=(1 1 0) # derivations, builtins.toFile files, path literals
many=(3 3 1)

mkdir -p "$work/conf"
printf 'plugin-files = %s\nextra-experimental-features = nix-command\n' \
  "$plugin" >"$work/conf/nix.conf"
export NIX_CONF_DIR=$work/conf
echo literal >"$work/literal0"
cat >"$work/count.c" <<'EOF'
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

int msync(void *addr, size_t len, int flags) {
  if (flags & MS_SYNC) {
    int fd = open(getenv("FLUSH_LOG"), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
      ssize_t written = write(fd, "\n", 1);
      (void)written;
      close(fd);
    }
  }
  return syscall(SYS_msync, addr, len, flags);
}
EOF
cc -shared -fPIC -o "$work/count.so" "$work/count.c"

# flushes NAME DERIVATIONS FILES LITERALS: stores that many objects into a
# fresh eval store and prints the synchronous index flushes it took. The
# first derivation refers to every file and path literal.
flushes() {
  local name=$1 drvs=$2 files=$3 literals=$4
  local store=tarmac://$work/store-$name printed stored valid
  local expr="with builtins; genList (i: derivation ({
    name = \"d\${toString i}\"; system = \"none\"; builder = \"none\";
  } // (if i != 0 then { } else {
    files = genList (j: toFile \"file\" (toString j)) $files;
    literals = genList (j: $work/literal + toString j) $literals;
  }))) $drvs"
  : >"$work/$name.flushes"
  printed=$(LD_PRELOAD=$work/count.so FLUSH_LOG=$work/$name.flushes \
    XDG_CACHE_HOME=$work/cache-$name \
    nix-instantiate --store dummy:// --eval-store "$store" --expr "$expr")
  # a second process: the derivations and what they refer to are valid
  mapfile -t stored <<<"$printed"
  valid=$(nix path-info --store "$store" -r "${stored[@]}" | sort -u | wc -l)
  [[ $valid -eq $((drvs + files + literals)) ]] || {
    echo "FAIL $name: $((drvs + files + literals)) objects were stored," \
      "a second process finds $valid" >&2
    exit 1
  }
  wc -l <"$work/$name.flushes"
}

n_few=$(flushes few "${few[@]}")
n_many=$(flushes many "${many[@]}")
more=$((many[0] + many[1] + many[2] - few[0] - few[1] - few[2]))
want=$more
# where the kernel names its boot, the fresh store commits behind the boot
# marker without a sync: no flush per object
[[ ! -r /proc/sys/kernel/random/boot_id ]] || want=0
got=$((n_many - n_few))
[[ $got -eq $want ]] || {
  echo "FAIL: $more objects more should take $want synchronous index" \
    "flushes more, took $got ($n_few and $n_many)" >&2
  exit 1
}
echo "OK: $more objects more took $got synchronous index flushes more" \
  "($n_few and $n_many)"
