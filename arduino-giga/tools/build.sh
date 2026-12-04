#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
CLI=${ARDUINO_CLI:-arduino-cli}
CONFIG=${GIGA_CLI_CONFIG:?Set GIGA_CLI_CONFIG to an isolated arduino-cli.yaml}
# The isolated, patched ArduinoBLE from tools/setup_ble.py (never the
# sketchbook's copy): its HCI receive ring is set to 8192 bytes below.
BLE_LIB=${GIGA_BLE_LIBRARY:?Set GIGA_BLE_LIBRARY to the ArduinoBLE path printed by tools/setup_ble.py}
# Microphone: 0 (default) the GIGA Display Shield's PDM microphone through the
# isolated, patched PDM library from tools/setup_pdm.py; 1 the legacy external
# A7 jack through the isolated secure-stop AdvancedAnalog from tools/setup_adc.py.
MIC_JACK=${GIGA_MIC_JACK:-0}
case "$MIC_JACK" in
  0) MIC_LIB=${GIGA_PDM_LIBRARY:?Set GIGA_PDM_LIBRARY to the isolated PDM path printed by tools/setup_pdm.py}
     MIC_NAME=PDM
     grep -q "py_audio_wipe" "$MIC_LIB/src/STM32H747_dfsdm/PDM.cpp" && grep -q "g_pdm_diag" "$MIC_LIB/src/STM32H747_dfsdm/audio.c" \
       && grep -q "py_audio_start_diag" "$MIC_LIB/src/STM32H747_dfsdm/audio.c" \
       || { echo "GIGA_PDM_LIBRARY must include the lifecycle and start-diagnostic patches from tools/setup_pdm.py" >&2; exit 2; } ;;
  1) MIC_LIB=${GIGA_ADC_LIBRARY:?Set GIGA_ADC_LIBRARY to the AdvancedAnalog path printed by tools/setup_adc.py}
     MIC_NAME=Arduino_AdvancedAnalog
     grep -q "static void secure_wipe" "$MIC_LIB/src/AdvancedADC.cpp" \
       || { echo "GIGA_ADC_LIBRARY is not the isolated secure-stop copy" >&2; exit 2; } ;;
  *) echo "GIGA_MIC_JACK must be 0 (shield PDM) or 1 (external biased jack)" >&2; exit 2 ;;
esac
grep -q "RingBufferN<MG_GIGA_BLE_RX_RING> _rxBuf;" "$BLE_LIB/src/utility/HCICordioTransport.h" \
  && grep -q "lastDisconnectReason" "$BLE_LIB/src/utility/HCI.h" \
  || { echo "GIGA_BLE_LIBRARY is not the patched ArduinoBLE from tools/setup_ble.py" >&2; exit 2; }
SKETCH=${1:-RendererBringup}
# Release builds (the default) leave the development bench console out.
# GIGA_BENCH_CONSOLE=1 defines GIGA_ENABLE_BENCH_CONSOLE=1 for a bench build,
# written to a separate "<sketch>-bench" output so the two never mix.
BENCH=${GIGA_BENCH_CONSOLE:-0}
case "$BENCH" in
  0) BENCH_FLAG=""; VARIANT=release; OUT_NAME=$SKETCH ;;
  1) BENCH_FLAG="-DGIGA_ENABLE_BENCH_CONSOLE=1"; VARIANT=bench; OUT_NAME=$SKETCH-bench ;;
  *) echo "GIGA_BENCH_CONSOLE must be 0 or 1" >&2; exit 2 ;;
esac
OUT=${GIGA_BUILD_ROOT:-"$ROOT/../build"}/$OUT_NAME
mkdir -p "$OUT/firmware"
# The firmware's build identity: a hash of the source tree it is built from
# (tools/source_hash.py; tracked and untracked files, independent of commits),
# given to GigaVersion.h's MG_GIGA_BUILD_SHA through a generated header.
SHA_HEADER="$OUT/giga_build_sha.h"
SOURCE_JSON=$(PYTHONDONTWRITEBYTECODE=1 python3 "$ROOT/arduino-giga/tools/source_hash.py" \
  --manifest "$OUT/firmware/source-manifest.txt" --header "$SHA_HEADER")
BUILD_SHA=$(printf '%s' "$SOURCE_JSON" | python3 -c 'import json,sys;print(json.load(sys.stdin)["build_sha"])')
printf '%s\n' "$SOURCE_JSON" > "$OUT/firmware/source-hash.json"
echo "MuseGiga build: sketch=$SKETCH variant=$VARIANT output=$OUT/firmware" >&2
# Match GCC7's C++17 requirement without changing Arduino/core headers.
COMMON="-I$ROOT/arduino-giga/third_party/sdk_avatar -I$ROOT/esp32/components/muse -I$ROOT/esp32/main -I$ROOT/arduino-giga/third_party/giga_link_setup/include -I$ROOT/portable/mg_link_setup/include -I$ROOT/portable/mg_link_setup/src -I$ROOT/portable/mg_link_setup/src/crypto -I$ROOT/protocols -I$ROOT/arduino-giga/third_party/cjson -I$ROOT/arduino-giga/third_party/libwebp -I$ROOT/arduino-giga/third_party/libwebp/src -DMGLS_RELEASE=1 -DMGLS_ENABLE_LOG=0 -DMG_GIGA_BLE_RX_RING=8192 -DCONFIG_GIGA_MIC_JACK=$MIC_JACK${BENCH_FLAG:+ $BENCH_FLAG}"
CPP="-std=gnu++17 -DMG_GIGA_FIXED_480_800_FRAMEBUFFERS=1 -include $SHA_HEADER -include $ROOT/arduino-giga/src/GigaPrelude.h $COMMON -I$ROOT/esp32/components/noise_core/include"
C="$COMMON"
LOG=$(mktemp)
trap 'rm -f "$LOG"' EXIT
"$CLI" --config-file "$CONFIG" compile \
  --fqbn arduino:mbed_giga:giga:target_core=cm7,split=100_0,security=none \
  --library "$ROOT/arduino-giga" --library "$BLE_LIB" --library "$MIC_LIB" --jobs 4 --warnings all \
  --build-property "compiler.cpp.extra_flags=$CPP" \
  --build-property "compiler.c.extra_flags=$C" \
  --build-path "$OUT/work" --output-dir "$OUT/firmware" \
  "$ROOT/arduino-giga/examples/$SKETCH" 2>&1 | tee "$LOG"
[ "${PIPESTATUS[0]}" -eq 0 ] || exit 1
# The build must have used the isolated ArduinoBLE, nothing else: the
# compile's include paths (arduino-cli's includes.cache) name only it.
BLE_SRC="-I$(cd "$BLE_LIB" && pwd)/src"
INC_CACHE="$OUT/work/includes.cache"
BLE_INCLUDES=$(grep -o '"-I[^"]*ArduinoBLE[^"]*"' "$INC_CACHE" | tr -d '"' | sort -u)
[ "$BLE_INCLUDES" = "$BLE_SRC" ] \
  || { echo "The build did not use only the isolated ArduinoBLE ($BLE_SRC); it used: $BLE_INCLUDES" >&2; exit 3; }
echo "MuseGiga build: ArduinoBLE from $BLE_LIB (MG_GIGA_BLE_RX_RING=8192)" >&2
# The microphone library must be the isolated one only (never the core's own
# libraries/PDM or a sketchbook AdvancedAnalog).
MIC_SRC="-I$(cd "$MIC_LIB" && pwd)/src"
MIC_INCLUDES=$(grep -o "\"-I[^\"]*/$MIC_NAME/src[^\"]*\"" "$INC_CACHE" | tr -d '"' | sort -u)
[ "$MIC_INCLUDES" = "$MIC_SRC" ] \
  || { echo "The build did not use only the isolated $MIC_NAME ($MIC_SRC); it used: $MIC_INCLUDES" >&2; exit 3; }
echo "MuseGiga build: $MIC_NAME from $MIC_LIB (mic_jack=$MIC_JACK)" >&2
printf 'sketch=%s\nvariant=%s\nbench_console=%s\nmic_jack=%s\nbuild_sha=%s\n' "$SKETCH" "$VARIANT" "$BENCH" "$MIC_JACK" "$BUILD_SHA" > "$OUT/firmware/build-configuration.txt"
