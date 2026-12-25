#!/usr/bin/env bash
# Install what the Xbox side builds with into ~/.local/share/rxdk (Linux x64):
# RXDK's clang, SDK and host tools, and xdvdfs (Rxdk.Cli wants it there even
# when no ISO is made). Upstream only has rolling "latest" builds, so nothing
# is pinned; the versions used go into rxdk/BUILD-INFO.txt.
# Needs curl, git, jq, unzip, and the .NET 8 runtime to run the tools.
# GITHUB_TOKEN, if set, avoids the API's rate limit.
set -euo pipefail
R=$HOME/.local/share/rxdk
[ ! -e "$R" ] || { echo "$R exists already, leaving it alone" >&2; exit 1; }
GH=https://github.com/Team-Resurgent
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
get() { curl -fsSL --retry 5 --retry-all-errors "$@"; }
auth=(); [ -z "${GITHUB_TOKEN:-}" ] || auth=(-H "Authorization: Bearer $GITHUB_TOKEN")

xdvdfs=$(get "${auth[@]}" https://api.github.com/repos/Team-Resurgent/XDVDFS-TR/releases/latest |
  jq -r '[.assets[] | select(.name | startswith("xdvdfs-linux-x64-"))][0].browser_download_url // empty')
[ -n "$xdvdfs" ] || { echo "no xdvdfs-linux-x64 asset in its latest release" >&2; exit 1; }

mkdir -p "$R/llvm" "$R/tools"
pids=()
get -o "$T/llvm.zip" $GH/llvm-project/releases/download/latest/xbox-linux-x64.zip & pids+=($!)
get -o "$T/llvm.txt" $GH/llvm-project/releases/download/latest/xbox_version & pids+=($!)
get -o "$T/tools.zip" $GH/RXDK-Tools/releases/download/latest/rxdk-managed-linux-x64.zip & pids+=($!)
get -o "$T/tools.txt" $GH/RXDK-Tools/releases/download/latest/VERSION & pids+=($!)
get -o "$T/xdvdfs.zip" "$xdvdfs" & pids+=($!)
git clone -q --depth 1 $GH/RXDK-SDK.git "$R/sdk" & pids+=($!)
for p in "${pids[@]}"; do wait "$p"; done

unzip -q "$T/llvm.zip" -d "$R/llvm"
unzip -q "$T/tools.zip" -d "$T/tools"
cp -r "$T"/tools/dist/rxdk-managed-linux-x64/tools/. "$R/tools/"
unzip -q "$T/xdvdfs.zip" xdvdfs -d "$R/tools"
chmod +x "$R"/llvm/xbox-linux-x64/bin/* "$R/tools/Rxdk.Cli" "$R/tools/imagebld" "$R/tools/xdvdfs"
{
  echo "RXDK LLVM:  $(tr -d '\r\n' < "$T/llvm.txt")"
  echo "RXDK SDK:   $(tr -d '\r\n' < "$R/sdk/VERSION") $(git -C "$R/sdk" rev-parse HEAD)"
  echo "RXDK Tools: $(tr -d '\r\n' < "$T/tools.txt")"
  echo "xdvdfs:     ${xdvdfs##*/}"
} | tee "$R/BUILD-INFO.txt"
