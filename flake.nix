{
  description = "C++23 development environment for a contiguous disk-space allocator";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs =
    { nixpkgs, ... }:
    let
      systems = [
        "aarch64-darwin"
        "x86_64-darwin"
        "aarch64-linux"
        "x86_64-linux"
      ];
      forEachSystem = nixpkgs.lib.genAttrs systems;
    in
    {
      devShells = forEachSystem (
        system:
        let
          pkgs = import nixpkgs { inherit system; };
          stdenv = if pkgs.stdenv.isDarwin then pkgs.stdenv else pkgs.llvmPackages.libcxxStdenv;
        in
        {
          default = (pkgs.mkShell.override { inherit stdenv; }) {
            packages = [
              pkgs.cmake
              pkgs.ninja
              pkgs.llvmPackages.clang-tools
              pkgs.nixfmt
            ];
          };
        }
      );

      formatter = forEachSystem (system: nixpkgs.legacyPackages.${system}.nixfmt);
    };
}
