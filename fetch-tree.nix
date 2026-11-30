# fetch-tree.sh in the build sandbox, against a plugin and the Nix it
# is built for
{
  runCommand,
  python3,
  nix,
  plugin,
}:
runCommand "nix-tarmac-fetch-tree"
  {
    nativeBuildInputs = [
      nix
      python3
    ];
  }
  ''
    export HOME=$TMPDIR
    bash ${./fetch-tree.sh} ${plugin}/lib/nix/plugins "$TMPDIR/tar" src.tar.gz
    bash ${./fetch-tree.sh} ${plugin}/lib/nix/plugins "$TMPDIR/zip" src.zip
    touch $out
  ''
