{
  description = "CWIST - C17 web framework and application server";

  # A flake fetched from GitHub has no submodules, so the vendored libraries
  # are inputs. Each rev must equal the submodule pin of this tree:
  # scripts/ci/check_nix_pins.py compares them. After a pin change, update the
  # rev here and run `nix flake lock`.
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
    boringssl = {
      url = "github:google/boringssl/594a44291086dcc7cef06cabec4c0b47afd674c0";
      flake = false;
    };
    cjson = {
      url = "github:DaveGamble/cJSON/fb16e5cf358798aabb049655975cde8427101056";
      flake = false;
    };
    cnats = {
      url = "github:nats-io/nats.c/5604332f03f8dc5650dd63de973ad8d17045cf33";
      flake = false;
    };
    libttak = {
      url = "github:c4punks/libttak/ad5f49ed05231e4ee0fbfd58986372dd9f3c4031";
      flake = false;
    };
    lsquic = {
      # Fetched with git for its own submodules (ls-qpack, ls-hpack).
      url = "git+https://github.com/litespeedtech/lsquic.git?rev=76b653025b6789f51cea724cd373480ecb5cea94&shallow=1&submodules=1";
      flake = false;
    };
    uriparser = {
      url = "github:uriparser/uriparser/a5763fa2d6d8e606e3ab5313871c2837fadad23f";
      flake = false;
    };
    usrsctp = {
      url = "github:sctplab/usrsctp/c625e21950600460cb5c6075616eb1622df2b06a";
      flake = false;
    };
  };

  outputs =
    { self, nixpkgs, ... }@inputs:
    let
      inherit (nixpkgs) lib;
      systems = [
        "x86_64-linux"
        "aarch64-linux"
        "x86_64-darwin"
        "aarch64-darwin"
      ];
      eachSystem = f: lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
      # The fallback in the Makefile is the version a tree without git tags has.
      version = lib.head (
        lib.concatMap (
          line:
          let
            m = builtins.match "VERSION = ([0-9.]+)" line;
          in
          if m == null then [ ] else m
        ) (lib.splitString "\n" (builtins.readFile ./Makefile))
      );
    in
    {
      packages = eachSystem (pkgs: rec {
        cwist = pkgs.callPackage ./packaging/nix/package.nix {
          inherit version;
          src = self;
          vendored = {
            inherit (inputs)
              boringssl
              cjson
              cnats
              libttak
              lsquic
              uriparser
              usrsctp
              ;
          };
        };
        default = cwist;
      });

      checks = eachSystem (
        pkgs:
        let
          cwist = self.packages.${pkgs.stdenv.hostPlatform.system}.default;
        in
        {
          inherit cwist;
          inherit (cwist.tests) smoke;
        }
      );

      devShells = eachSystem (pkgs: {
        default = pkgs.mkShell {
          inputsFrom = [ self.packages.${pkgs.stdenv.hostPlatform.system}.default ];
        };
      });
    };
}
