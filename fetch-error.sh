#!/usr/bin/env bash
# fetch-error.sh PLUGIN_DIR WORK: a tarball download that fails reports
# the download's error through the plugin, not the archive error
# libarchive makes of the failed read ("Truncated tar archive detected
# while reading data", or none: "unknown archive error"). Offline: a
# local server sends half of the body it announced and closes the
# connection, without Accept-Ranges, so Nix cannot resume the transfer;
# for one path it answers 404, so the download fails before the archive
# opens. Then the plugin's own two errors, which must name the tarball,
# and a download that stalls, which must not hold the pack writer.
set -euo pipefail
plugin=$1
work=$2
mkdir -p "$work/src"
# incompressible, so the half that arrives ends inside a file's data,
# after a first file that has arrived whole
head -c 4096 /dev/urandom >"$work/src/a"
head -c 1048576 /dev/urandom >"$work/src/blob"
tar -C "$work" -czf "$work/src.tar.gz" src/a src/blob

cat >"$work/server.py" <<'EOF'
import http.server, sys

body = open(sys.argv[1], "rb").read()

class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/missing.tar.gz":
            self.send_error(404)
            return
        data = b"not an archive\n" * 4096 if self.path == "/garbage.tar.gz" else body
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.path.startswith(("/whole.tar.gz", "/garbage.tar.gz")):
            self.wfile.write(data)
        else:
            self.wfile.write(body[: len(body) // 2])
            self.wfile.flush()
            if self.path == "/stall.tar.gz":
                self.rfile.read(1)  # until the client has gone
            self.close_connection = True

    def log_message(self, *args):
        pass

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
print(srv.server_address[1], flush=True)
srv.serve_forever()
EOF
coproc SERVER { exec python3 "$work/server.py" "$work/src.tar.gz"; }
read -r port <&"${SERVER[0]}"
fetch_pid=
trap 'kill $SERVER_PID $fetch_pid 2>/dev/null' EXIT

fetch() { echo "(builtins.fetchTree { type = \"tarball\"; url = \"http://127.0.0.1:$port/$1\"; }).narHash"; }
common=(--extra-experimental-features 'nix-command flakes' --impure --raw
  --store "local?root=$work/root")

# the plugin's fetcher is the one fetching: the whole tarball lands in its store
XDG_CACHE_HOME=$work/cache-whole nix eval "${common[@]}" --plugin-files "$plugin" \
  --expr "$(fetch whole.tar.gz)" >/dev/null
[[ -e $work/cache-whole/nix/tarmac/pack.0 ]] || {
  echo "FAIL: the plugin did not fetch the tarball" >&2
  exit 1
}

# half: the read fails inside the archive. missing: before it opens,
# which leaves the plugin by another place; asked of the plugin alone.
for case in builtin:half plugin:half plugin:missing; do
  fetcher=${case%:*}
  name=${case#*:}.tar.gz
  plugins=()
  [[ $fetcher == plugin ]] && plugins=(--plugin-files "$plugin")
  if XDG_CACHE_HOME=$work/cache-$case nix eval "${common[@]}" "${plugins[@]}" \
    --expr "$(fetch "$name")" >/dev/null 2>"$work/$case.log"; then
    echo "FAIL $case: the fetch succeeded" >&2
    exit 1
  fi
  # the builtin fetcher's text is Nix's own: before 2.36 it is libarchive's
  [[ $fetcher == builtin ]] && continue
  grep -q "unable to download 'http://127.0.0.1:$port/$name'" "$work/$case.log" || {
    echo "FAIL $case: the download's error is not reported:" >&2
    cat "$work/$case.log" >&2
    exit 1
  }
done
echo "OK: a failed download reports the download's error"

# A download that stalls after half of its body, the first file whole,
# does not hold the pack writer. Once the first file's bytes are in the
# file the fetch writes the download to (or, for a fetch that ingests
# while it downloads, the pack has grown), another open file description
# must get the writer lock at once, and the cache directory must hold no
# name but the cache's own, then and after the fetch has been ended.
dir=$work/cache-stall/nix/tarmac
only_cache_names() {
  local path
  for path in "$dir"/*; do
    case ${path##*/} in
    index | lock | pack.* | '*') ;;
    *)
      echo "FAIL stall: $1: ${path##*/}" >&2
      exit 1
      ;;
    esac
  done
}
# bytes in the files without a name that the fetch holds open there
in_file() {
  local fd size total=0
  for fd in /proc/"$fetch_pid"/fd/*; do
    [[ $(readlink "$fd" 2>/dev/null) == "$dir/"*" (deleted)" ]] || continue
    size=$(stat -Lc %s "$fd" 2>/dev/null) || continue
    total=$((total + size))
  done
  echo "$total"
}
XDG_CACHE_HOME=$work/cache-stall nix eval "${common[@]}" --plugin-files "$plugin" \
  --expr "$(fetch stall.tar.gz)" >/dev/null 2>"$work/stall.log" &
fetch_pid=$!
until [[ -s $dir/pack.0 || $(in_file) -gt 8192 ]]; do
  kill -0 "$fetch_pid" 2>/dev/null || {
    echo "FAIL stall: the fetch ended with neither:" >&2
    cat "$work/stall.log" >&2
    exit 1
  }
  only_cache_names "the download's file has a name"
  sleep 0.1
done
python3 -c 'import fcntl, sys; fcntl.flock(open(sys.argv[1]), fcntl.LOCK_EX | fcntl.LOCK_NB)' \
  "$dir/lock" || {
  echo "FAIL stall: the writer lock is held while the download is stalled" >&2
  exit 1
}
only_cache_names "the download's file has a name"
kill "$fetch_pid"
wait "$fetch_pid" || true
fetch_pid=
only_cache_names "the ended fetch left a name"
echo "OK: a stalled download does not hold the pack writer"

# the plugin's own errors name the tarball: a body that is no archive,
# and a write of the download to its file that fails (EFBIG: the file
# outgrows RLIMIT_FSIZE, with SIGXFSZ ignored; the index and the pack of
# cache-whole exist already)
plugin_fails() {
  if XDG_CACHE_HOME=$work/cache-whole nix eval "${common[@]}" --plugin-files "$plugin" \
    --expr "$(fetch "$1")" >/dev/null 2>"$work/$2.log"; then
    echo "FAIL $2: the fetch succeeded" >&2
    exit 1
  fi
  grep -qF "$3" "$work/$2.log" || {
    echo "FAIL $2: the error does not say \"$3\":" >&2
    cat "$work/$2.log" >&2
    exit 1
  }
}
plugin_fails garbage.tar.gz garbage \
  "failed to read tarball 'http://127.0.0.1:$port/garbage.tar.gz'"
(
  trap '' XFSZ
  ulimit -f 512
  plugin_fails 'whole.tar.gz?big' big \
    "writing tarball 'http://127.0.0.1:$port/whole.tar.gz?big' to a file in $work/cache-whole/nix/tarmac: File too large"
)
echo "OK: the plugin's errors name the tarball"
