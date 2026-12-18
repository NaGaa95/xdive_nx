#!/usr/bin/env bash
# Build helper for xdive_nx. devkitPro installed under the msys2 prefix.
export DEVKITPRO=/c/msys64/opt/devkitpro
export DEVKITA64=$DEVKITPRO/devkitA64
export PORTLIBS=$DEVKITPRO/portlibs/switch
export LIBNX=$DEVKITPRO/libnx
export PATH="/c/msys64/usr/bin:$DEVKITA64/bin:$DEVKITPRO/tools/bin:$PATH"
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec make -C "$DIR" \
  DEVKITPRO=$DEVKITPRO DEVKITA64=$DEVKITA64 PORTLIBS=$PORTLIBS LIBNX=$LIBNX "$@"
