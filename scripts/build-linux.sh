#!/usr/bin/env bash
# Builds rc-agent, rc-mcp and rc-relay for Linux x64 (fully static) into bin/linux-x64/.
# Needs: g++ (C++20), cmake + ninja (vcpkg's own copies are used if missing), autoconf autoconf-archive automake libtool
#   (for vcpkg's libsodium port), vcpkg in classic mode with
#   vcpkg install libsodium nlohmann-json pcre2 cpp-httplib openssl --triplet x64-linux
# Set VCPKG_ROOT if vcpkg is not in /opt/vcpkg or ~/vcpkg.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
vcpkg="${VCPKG_ROOT:-}"
[ -z "$vcpkg" ] && for d in /opt/vcpkg "$HOME/vcpkg"; do [ -x "$d/vcpkg" ] && vcpkg="$d" && break; done
[ -z "$vcpkg" ] && { echo "vcpkg not found; set VCPKG_ROOT" >&2; exit 1; }

# prefer system cmake/ninja, fall back to the ones vcpkg downloaded
cmake_bin="$(command -v cmake || ls -d "$vcpkg"/downloads/tools/cmake-*/*/bin/cmake 2>/dev/null | tail -1)"
ninja_bin="$(command -v ninja || ls -d "$vcpkg"/downloads/tools/ninja-*/*/ninja "$vcpkg"/downloads/tools/ninja*/ninja 2>/dev/null | tail -1)"
[ -z "$cmake_bin" ] && { echo "cmake not found (apt install cmake, or run a vcpkg install once)" >&2; exit 1; }
gen=(); [ -n "$ninja_bin" ] && gen=(-G Ninja -DCMAKE_MAKE_PROGRAM="$ninja_bin")

build="${BUILD_DIR:-$HOME/.cache/telehands-build}"   # outside the source tree (fast even on /mnt/c)
"$cmake_bin" -S "$root" -B "$build" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$vcpkg/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-linux -DVCPKG_MANIFEST_MODE=OFF
"$cmake_bin" --build "$build" -j"$(nproc)"

echo "Built: $(ls "$root/bin/linux-x64" | tr '\n' ' ')"
