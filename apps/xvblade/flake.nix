{
  description = "xvblade: read-only AoE target exporting a directory of ISOs";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAll = f: nixpkgs.lib.genAttrs systems (s: f nixpkgs.legacyPackages.${s});
    in {
      packages = forAll (pkgs: rec {
        xvblade = pkgs.callPackage ./nix/package.nix { };
        default = xvblade;
      });
      nixosModules.default = { pkgs, ... }: {
        imports = [ ./nix/module.nix ];
        services.xvblade.package = nixpkgs.lib.mkDefault self.packages.${pkgs.system}.xvblade;
      };
    };
}
