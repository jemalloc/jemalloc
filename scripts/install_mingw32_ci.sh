#!/usr/bin/env bash
set -euo pipefail

archive=https://repo.msys2.org/mingw/mingw32
mapfile -t packages < "$(dirname "$0")/mingw32-packages.txt"
urls=()
for package in "${packages[@]}"; do
  urls+=("$archive/${package%=*}-${package#*=}-any.pkg.tar.zst")
done

# Require signed packages and resolve dependencies without any live repository.
config=$(mktemp)
trap 'rm -f "$config"' EXIT
printf '[options]\nRemoteFileSigLevel = Required\n' > "$config"
pacman --config "$config" --noconfirm -U "${urls[@]}"

# A noninteractive pacman transaction can succeed after skipping a package.
diff -u <(printf '%s\n' "${packages[@]/=/ }" | sort) \
  <(pacman --config "$config" -Q "${packages[@]%=*}" | sort)
