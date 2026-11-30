# fetch-tree.sh in the build sandbox, against a plugin and the Nix it
# is built for
{
  runCommand,
  nix,
  plugin,
}:
runCommand "nix-tarmac-fetch-tree"
  {
    nativeBuildInputs = [
      nix
    ];
  }
  ''
    export HOME=$TMPDIR
    bash ${./fetch-tree.sh} ${plugin}/lib/nix/plugins "$TMPDIR/work"
    touch $out
  ''
