# NixOS: `nix-shell --run "cargo run --release"`. Elsewhere on Linux: cargo, pkg-config and ALSA's headers (libasound2-dev).
{ pkgs ? import <nixpkgs> { } }:
let libraries = with pkgs; [ alsa-lib libxkbcommon vulkan-loader wayland libx11 libxcursor libxi libxrandr libxcb ];
in pkgs.mkShell {
  nativeBuildInputs = with pkgs; [ pkg-config gcc ffmpeg ];
  buildInputs = libraries;
  LD_LIBRARY_PATH = pkgs.lib.makeLibraryPath libraries;
}
