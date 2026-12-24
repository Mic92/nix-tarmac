{
  description = "Fast tarball fetcher cache plugin for Nix";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
    # Plugins for the Nix releases in here also have to load into that Nix,
    # whose libstdc++ is older than the one in nixpkgs-unstable.
    nixpkgs-stable.url = "github:NixOS/nixpkgs/nixos-26.05";
  };

  outputs =
    {
      self,
      nixpkgs,
      nixpkgs-stable,
    }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
        "aarch64-darwin"
      ];
      inherit (nixpkgs) lib;
      forAllSystems = lib.genAttrs systems;
      scopeForPkgs =
        pkgs:
        pkgs.callPackage ./packages.nix {
          stablePlugins = lib.attrValues (stableScopeFor pkgs.stdenv.hostPlatform.system).releasePlugins;
        };
      stableScopeFor = system: nixpkgs-stable.legacyPackages.${system}.callPackage ./packages.nix { };
      scopeFor = system: scopeForPkgs nixpkgs.legacyPackages.${system};
      tarmacModule =
        {
          pkgs,
          lib,
          config,
          ...
        }:
        {
          options.nix-tarmac.package = lib.mkOption {
            type = lib.types.package;
            default =
              let
                scope = scopeForPkgs pkgs;
              in
              scope.mkDispatcher (
                lib.optional (config.nix.package ? libs.nix-fetchers) (
                  pkgs.callPackage ./package.nix {
                    inherit (config.nix.package.libs) nix-fetchers nix-store nix-util;
                  }
                )
              );
            defaultText = "plugin built against config.nix.package";
          };
          config.nix.settings.plugin-files = [
            "${config.nix-tarmac.package}/lib/nix/plugins/nix-tarmac-loader${pkgs.stdenv.hostPlatform.extensions.sharedLibrary}"
          ];
        };
    in
    {
      packages = forAllSystems (
        system:
        let
          scope = scopeFor system;
        in
        {
          inherit (scope) default plugin-dispatcher;
        }
        // scope.versionPlugins
      );

      herculesCI = import ./effects.nix { inherit nixpkgs; };

      nixosModules.default = tarmacModule;
      darwinModules.default = tarmacModule;

      checks = forAllSystems (
        system:
        let
          scope = scopeFor system;
        in
        {
          inherit (scope) tests;
          inherit (scope) plugin-dispatcher;
          # The loader only warns when a plugin does not load.
          stable-nix = nixpkgs.legacyPackages.${system}.runCommand "nix-tarmac-stable-nix" { } ''
            export HOME=$TMPDIR
            ${nixpkgs-stable.legacyPackages.${system}.nix}/bin/nix \
              --option plugin-files "$(echo ${scope.plugin-dispatcher}/lib/nix/plugins/*)" \
              --extra-experimental-features nix-command \
              eval --store dummy:// --expr 1 2>&1 | tee log
            if grep nix-tarmac: log; then exit 1; fi
            touch $out
          '';
        }
      );

      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
        in
        {
          default = pkgs.mkShell {
            inputsFrom = [ (scopeFor system).default ];
            packages =
              with pkgs;
              [
                clang-tools
                llvmPackages_latest.clang
              ]
              ++ lib.optionals stdenv.hostPlatform.isLinux [ perf ];
          };
        }
      );
    };
}
