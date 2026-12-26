# tests/fetch_tree.sh under each released Nix and under nixpkgs' Nix master:
# nixpkgs' packaging need not fit the whole Nix of nix-git.json.
{
  lib,
  runCommand,
  python3,
  callPackage,
  nixVersions,
  mkDispatcher,
  versionPlugins,
}:
let
  master = nixVersions.git;
  released = map (plugin: plugin.nix) (
    lib.attrValues (removeAttrs versionPlugins [ "plugin-git" ])
  );
  dispatcher = mkDispatcher [
    (callPackage ./package.nix { inherit (master.libs) nix-fetchers nix-store nix-util; })
  ];
in
runCommand "nix-tarmac-fetch-tree"
  {
    nativeBuildInputs = [ python3 ];
    # the command alone, without Nix's own tests
    nixes = map (nix: nix.nix-cli) (released ++ [ master ]);
  }
  ''
    export HOME=$TMPDIR
    work=$PWD
    source ${./tests/fetch_tree.sh}
    for nix in $nixes; do
      compare_trees "''${nix#*-}" "$nix/bin/nix" ${dispatcher}/lib/nix/plugins
    done
    touch $out
  ''
