# Fetches a tarball and a zip with the builtin fetcher and with the plugin, and
# compares the trees. Runs under each released Nix and under nixpkgs' Nix
# master: nixpkgs' packaging need not fit the whole Nix of nix-git.json.
{
  lib,
  runCommand,
  zip,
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
    nativeBuildInputs = [ zip ];
    # the command alone, without Nix's own tests
    nixes = map (nix: nix.nix-cli) (released ++ [ master ]);
  }
  ''
    export HOME=$TMPDIR
    mkdir -p src/sub src/empty
    echo hello >src/sub/file
    echo '#!/bin/sh' >src/run
    chmod +x src/run
    ln -s sub/file src/link
    tar -czf src.tar.gz src
    zip -qry src.zip src

    # the store is new each time, so the tree is copied and thus read in full
    fetch() {
      local work=$1 archive=$2
      shift 2
      XDG_CACHE_HOME=$work/cache "$nix/bin/nix" eval --impure --raw \
        --extra-experimental-features 'nix-command flakes' --store "$work/store" "$@" \
        --expr "let t = builtins.fetchTree { type = \"tarball\"; url = \"file://$PWD/$archive\"; };
          in builtins.toJSON (removeAttrs t [ \"outPath\" ] // { path = \"\''${t}\"; })"
    }

    for nix in $nixes; do
      for archive in src.tar.gz src.zip; do
        work=$(mktemp -d)
        builtin=$(fetch "$work/builtin" "$archive")
        plugin=$(fetch "$work/plugin" "$archive" --plugin-files ${dispatcher}/lib/nix/plugins)
        echo "$nix $archive: $plugin"
        [[ -e $work/plugin/cache/nix/tarmac/pack.0 ]] || {
          echo "FAIL: the plugin did not fetch it"
          exit 1
        }
        [[ $plugin == "$builtin" ]] || {
          echo "FAIL: the builtin fetcher gives $builtin"
          exit 1
        }
      done
    done
    touch $out
  ''
