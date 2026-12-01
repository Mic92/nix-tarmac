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

    # a cache reached through a symlink and reset at open (its poison
    # file): the reset replaces the directory the symlink names, not the
    # symlink
    args=(--extra-experimental-features 'nix-command flakes' --impure --raw
      --store "local?root=$TMPDIR/root" --plugin-files ${plugin}/lib/nix/plugins
      --expr "(builtins.fetchTree { type = \"tarball\"; url = \"file://$PWD/src.tar.gz\"; }).narHash")
    mkdir -p linked/nix linked/real
    ln -s $PWD/linked/real linked/nix/tarmac
    XDG_CACHE_HOME=$PWD/linked nix eval "''${args[@]}" >/dev/null
    echo test >linked/real/poison
    XDG_CACHE_HOME=$PWD/linked nix eval "''${args[@]}" >/dev/null
    if [[ ! -L linked/nix/tarmac || -e linked/real/poison ]]; then
      echo "FAIL: a symlinked cache reset at open: symlink $(test -L linked/nix/tarmac && echo kept || echo gone), poison $(test -e linked/real/poison && echo left || echo removed)" >&2
      exit 1
    fi
    touch $out
  ''
