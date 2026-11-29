# One nix process opens a cache's LMDB environment once (plugin/ctx.hh):
# the fetcher uses its default directory, the eval store names the same
# directory with a trailing slash, and strace counts the index's opens.
{
  runCommand,
  strace,
  nix,
  plugin,
}:
runCommand "nix-tarmac-one-cache"
  {
    nativeBuildInputs = [
      nix
      strace
    ];
  }
  ''
    export HOME=$TMPDIR XDG_CACHE_HOME=$TMPDIR
    mkdir src
    echo hello >src/file.txt
    tar -czf src.tar.gz src
    strace -f -e trace=openat -o trace \
      nix eval --extra-experimental-features 'nix-command flakes' --impure --raw \
      --store "local?root=$TMPDIR/root" --plugin-files ${plugin}/lib/nix/plugins \
      --eval-store "tarmac://$TMPDIR/nix/tarmac/" \
      --expr "(builtins.fetchTree { type = \"tarball\"; url = \"file://$PWD/src.tar.gz\"; }).narHash" \
      >/dev/null
    opens=$(grep -c 'index/data\.mdb", O_RDWR' trace || true)
    if [[ $opens != 1 ]]; then
      echo "FAIL: tarmac://<dir>/ and <dir>: $opens read-write opens of the index in the traced run, not 1" >&2
      exit 1
    fi
    touch $out
  ''
