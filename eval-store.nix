# eval-store.sh in the build sandbox, against a plugin and the Nix it is
# built for
{
  runCommandCC,
  nix,
  plugin,
}:
runCommandCC "nix-tarmac-eval-store"
  {
    nativeBuildInputs = [ nix ];
  }
  ''
    export HOME=$TMPDIR
    bash ${./eval-store.sh} ${plugin}/lib/nix/plugins "$TMPDIR/work"
    touch $out
  ''
