#!/usr/bin/env bash

# exit on any error, on use of unset variables, and on failures inside pipelines
set -euo pipefail

global_usage() {
  cat <<EOF
Usage:
bash build_ota.sh <command> [target...] [-D NAME[=VALUE]]... [-U NAME]...

Options (build commands only, may be placed anywhere and repeated):
  -D NAME[=VALUE], -DNAME[=VALUE]: Add a preprocessor define to the build.
  -U NAME, -UNAME: Undefine a preprocessor macro.
  Options are applied last, so they override DISABLE_DEBUG and platformio.ini.
  String values need inner quotes: -D 'ADVERT_NAME="\"My Node\""'

Commands:
  help|usage|-h|--help: Shows this message.
  list|-l: List firmwares available to build.
  build-firmware <target...>: Build the firmware for the given build target(s).
  build-firmwares: Build all companion, repeater and room server firmwares.
  build-matching-firmwares <build-match-spec>: Build all firmwares for build targets containing the string given for <build-match-spec>.
  build-companion-firmwares: Build all companion firmwares for all build targets.
  build-repeater-firmwares: Build all repeater firmwares for all build targets.
  build-room-server-firmwares: Build all chat room server firmwares for all build targets.
  build-kiss-radio-firmwares: Build all KISS modem firmwares for all build targets.
  get-companion-firmwares-to-build: Print companion targets without building.
  get-repeater-firmwares-to-build: Print repeater targets without building.
  get-room-server-firmwares-to-build: Print room server targets without building.

Examples:
Build firmware for the "RAK_4631_repeater" device target
$ bash build_ota.sh build-firmware RAK_4631_repeater

Build all firmwares for device targets containing the string "RAK_4631"
$ bash build_ota.sh build-matching-firmwares RAK_4631

Build a repeater with debug logging turned back on via -D
$ DISABLE_DEBUG=1 bash build_ota.sh build-firmware RAK_4631_repeater -D MESH_PACKET_LOGGING=1 -DMESH_DEBUG=1

Build all companion firmwares
$ bash build_ota.sh build-companion-firmwares

Build all repeater firmwares
$ bash build_ota.sh build-repeater-firmwares

Build all chat room server firmwares
$ bash build_ota.sh build-room-server-firmwares

Build all kiss radio firmwares
$ bash build_ota.sh build-kiss-radio-firmwares

Environment Variables:
  FIRMWARE_VERSION: Required for all build commands, e.g. v1.0.0
  DISABLE_DEBUG=1: Disables all debug logging flags (MESH_DEBUG, MESH_PACKET_LOGGING, etc.)
                   If not set, debug flags from variant platformio.ini files are used.

Examples:
Build without debug logging:
$ export FIRMWARE_VERSION=v1.0.0
$ export DISABLE_DEBUG=1
$ bash build_ota.sh build-firmware RAK_4631_repeater

Build with debug logging (default, uses flags from variant files):
$ export FIRMWARE_VERSION=v1.0.0
$ bash build_ota.sh build-firmware RAK_4631_repeater
EOF
}

# flags used to undefine all debug logging when DISABLE_DEBUG=1
DEBUG_UNDEF_FLAGS="-UMESH_DEBUG -UBLE_DEBUG_LOGGING -UWIFI_DEBUG_LOGGING -UBRIDGE_DEBUG -UGPS_NMEA_DEBUG -UCORE_DEBUG_LEVEL -UESPNOW_DEBUG_LOGGING -UDEBUG_RP2040_WIRE -UDEBUG_RP2040_SPI -UDEBUG_RP2040_CORE -UDEBUG_RP2040_PORT -URADIOLIB_DEBUG_SPI -UCFG_DEBUG -URADIOLIB_DEBUG_BASIC -URADIOLIB_DEBUG_PROTOCOL"

# remember the caller's build flags, so each build starts from the same base
# instead of accumulating flags from previous builds in the same run
BASE_BUILD_FLAGS="${PLATFORMIO_BUILD_FLAGS:-}"

# print pio env names (without "env:" prefix), filtered case insensitively
# $1: "all", "contains" or "suffix"
# $2: string to match (ignored for "all")
filter_pio_envs() {
  printf '%s' "$PIO_CONFIG_JSON" | python3 -c '
import sys, json
mode, needle = sys.argv[1], sys.argv[2].lower()
for section, _ in json.load(sys.stdin):
    if not section.startswith("env:"):
        continue
    env = section[4:]
    name = env.lower()
    if mode == "all" \
            or (mode == "contains" and needle in name) \
            or (mode == "suffix" and name.endswith(needle)):
        print(env)
' "$1" "${2:-}"
}

# print platform flag (e.g. ESP32_PLATFORM) for a given environment
# $1: environment name
get_platform_for_env() {
  printf '%s' "$PIO_CONFIG_JSON" | python3 -c '
import sys, json, re
target = "env:" + sys.argv[1]
for section, options in json.load(sys.stdin):
    if section != target:
        continue
    for key, value in options:
        if key == "build_flags":
            for flag in value:
                match = re.search(r"(ESP32|NRF52|STM32|RP2040)_PLATFORM", flag)
                if match:
                    print(match.group(0))
                    sys.exit(0)
' "$1"
}

# copy a build artifact to the out folder, warn if it is missing
# $1: source file, $2: destination file
copy_artifact() {
  if [ -f "$1" ]; then
    cp "$1" "$2"
  else
    echo "warning: $1 not found, skipping" >&2
  fi
}

# common setup for all build commands, done once per invocation
start_build() {
  if [ -z "${FIRMWARE_VERSION:-}" ]; then
    echo "FIRMWARE_VERSION must be set in environment" >&2
    exit 1
  fi

  # fixed C locale, so month names are not localized (e.g. "nov." in Danish)
  FIRMWARE_BUILD_DATE=$(LC_ALL=C date '+%d-%b-%Y')

  # clean build dir
  rm -rf out
  mkdir -p out
}

# build firmware for the provided pio env
# $1: environment name
build_firmware() {
  local env=$1
  local platform
  platform=$(get_platform_for_env "$env")

  # e.g: RAK_4631_Repeater-v1.0.0
  local filename="${env}-${FIRMWARE_VERSION}"
  local build_dir=".pio/build/${env}"

  # build flags for this env only; exported so the mergebin step sees the same flags
  local flags="${BASE_BUILD_FLAGS} -DFIRMWARE_BUILD_DATE='\"${FIRMWARE_BUILD_DATE}\"' -DFIRMWARE_VERSION='\"${FIRMWARE_VERSION}\"'"
  if [ "${DISABLE_DEBUG:-}" = "1" ]; then
    flags="${flags} ${DEBUG_UNDEF_FLAGS}"
  fi
  # command line -D/-U flags go last, so they win over everything above
  if [ ${#EXTRA_FLAGS[@]} -gt 0 ]; then
    flags="${flags} ${EXTRA_FLAGS[*]}"
  fi
  export PLATFORMIO_BUILD_FLAGS="$flags"

  pio run -e "$env"

  case "$platform" in
    ESP32_PLATFORM)
      # build merge-bin for esp32 fresh install
      pio run -t mergebin -e "$env"
      copy_artifact "${build_dir}/firmware.bin" "out/${filename}-upgrade.bin"
      copy_artifact "${build_dir}/firmware-merged.bin" "out/${filename}-freshInstall-merged.bin"
      ;;
    NRF52_PLATFORM)
      # build .uf2 for nrf52 boards
      python3 bin/uf2conv/uf2conv.py "${build_dir}/firmware.hex" -c -o "${build_dir}/firmware.uf2" -f 0xADA52840
      copy_artifact "${build_dir}/firmware.uf2" "out/${filename}.uf2"
      copy_artifact "${build_dir}/firmware.zip" "out/${filename}.zip"
      ;;
    STM32_PLATFORM)
      copy_artifact "${build_dir}/firmware.bin" "out/${filename}.bin"
      copy_artifact "${build_dir}/firmware.hex" "out/${filename}.hex"
      ;;
    RP2040_PLATFORM)
      copy_artifact "${build_dir}/firmware.bin" "out/${filename}.bin"
      copy_artifact "${build_dir}/firmware.uf2" "out/${filename}.uf2"
      ;;
    *)
      echo "warning: no platform flag found for ${env}, no artifacts copied to out/" >&2
      ;;
  esac
}

# build all envs matching a pattern
# $1: "contains" or "suffix", $2: string to match (case insensitive)
build_envs() {
  local envs env
  envs=$(filter_pio_envs "$1" "$2")
  if [ -z "$envs" ]; then
    echo "warning: no build targets match '$2'" >&2
    return 0
  fi
  for env in $envs; do
    build_firmware "$env"
  done
}

build_companion_firmwares() {
  build_envs suffix "_companion_radio_usb"
  build_envs suffix "_companion_radio_ble"
}

build_repeater_firmwares() {
  build_envs suffix "_repeater"
}

build_room_server_firmwares() {
  build_envs suffix "_room_server"
}

build_kiss_modem_firmwares() {
  build_envs suffix "_kiss_modem"
}

# pull -D/-U flags out of the arguments, they may appear anywhere
# accepted forms: -DNAME, -DNAME=VALUE, -D NAME, -D NAME=VALUE (same for -U)
EXTRA_FLAGS=()
ARGS=()
while [ $# -gt 0 ]; do
  case "$1" in
    -D|-U)
      if [ -z "${2:-}" ]; then
        echo "error: $1 needs a macro name, e.g. $1 MESH_DEBUG" >&2
        exit 1
      fi
      EXTRA_FLAGS+=("$1$2")
      shift 2
      ;;
    -D?*|-U?*)
      EXTRA_FLAGS+=("$1")
      shift
      ;;
    *)
      ARGS+=("$1")
      shift
      ;;
  esac
done
set -- "${ARGS[@]+"${ARGS[@]}"}"

# catch cries for help before doing anything else
case "${1:-}" in
  help|usage|-h|--help)
    global_usage
    exit 0
    ;;
  "")
    global_usage >&2
    exit 1
    ;;
esac

# cache project config json, used for listing envs and looking up platforms
PIO_CONFIG_JSON=$(pio project config --json-output)

# handle script args
case "$1" in
  list|-l)
    filter_pio_envs all
    ;;
  get-companion-firmwares-to-build)
    filter_pio_envs suffix "_companion_radio_usb"
    filter_pio_envs suffix "_companion_radio_ble"
    ;;
  get-repeater-firmwares-to-build)
    filter_pio_envs suffix "_repeater"
    ;;
  get-room-server-firmwares-to-build)
    filter_pio_envs suffix "_room_server"
    ;;
  build-firmware)
    shift
    if [ $# -eq 0 ]; then
      echo "usage: $0 build-firmware <target...>" >&2
      exit 1
    fi
    start_build
    for env in "$@"; do
      build_firmware "$env"
    done
    ;;
  build-matching-firmwares)
    if [ -z "${2:-}" ]; then
      echo "usage: $0 build-matching-firmwares <build-match-spec>" >&2
      exit 1
    fi
    start_build
    build_envs contains "$2"
    ;;
  build-firmwares)
    start_build
    build_companion_firmwares
    build_repeater_firmwares
    build_room_server_firmwares
    ;;
  build-companion-firmwares)
    start_build
    build_companion_firmwares
    ;;
  build-repeater-firmwares)
    start_build
    build_repeater_firmwares
    ;;
  build-room-server-firmwares)
    start_build
    build_room_server_firmwares
    ;;
  build-kiss-radio-firmwares)
    start_build
    build_kiss_modem_firmwares
    ;;
  *)
    echo "Unknown command: $1" >&2
    echo >&2
    global_usage >&2
    exit 1
    ;;
esac
