#!/bin/sh
set -eu
repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo_dir"
cc -std=c11 -Wall -Wextra -Werror -Wno-misleading-indentation -fsanitize=address,undefined \
 -DBRIDGE_HOST_TEST -DBRIDGE_EPUCK_V3=1 -Itests -Imain -IThirdParty/mul_core main/bridge_protocol.c ThirdParty/mul_core/mul_telemetry.c main/app_ekf.c main/ekf_service.c ThirdParty/mul_core/mul_ekf.c ThirdParty/mul_core/mul_ekf_stream.c ThirdParty/mul_core/mul_pose.c ThirdParty/mul_core/mul_schedule.c ThirdParty/mul_core/mul_common.c main/v3_motor.c tests/test_v3_transport.c -lm -o "$1"
