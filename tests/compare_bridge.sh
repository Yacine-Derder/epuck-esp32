#!/bin/sh
# Compile the same socketpair probe against the field-era and local sources.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$here/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
mkdir "$work/before"
git -C "$repo" archive 8bb167d main tests ThirdParty/mul_core | tar -x -C "$work/before"
for implementation in before after; do
  if [ "$implementation" = before ]; then src="$work/before"; expected=1
  else src="$repo"; expected=0
  fi
  cd "$src"
  cp "$here/compare_bridge.c" "$work/compare_bridge.c"
  cc -std=c11 -Wall -Wextra -Werror -Wno-misleading-indentation \
    -fsanitize=address,undefined -fno-pie -no-pie \
    -DBRIDGE_HOST_TEST -Itests -Imain -IThirdParty/mul_core \
    main/bridge_protocol.c ThirdParty/mul_core/mul_telemetry.c main/app_ekf.c main/ekf_service.c \
    ThirdParty/mul_core/mul_ekf.c ThirdParty/mul_core/mul_ekf_stream.c ThirdParty/mul_core/mul_pose.c \
    ThirdParty/mul_core/mul_schedule.c ThirdParty/mul_core/mul_common.c "$work/compare_bridge.c" \
    -lm -o "$work/probe"
  printf '%s\n' "$implementation"
  "$work/probe" "$expected"
done
