#!/usr/bin/env bash
#
# mayhem/build.sh — build Marlin's HAL/LINUX (host) firmware as a library and link the fuzz harnesses.
#
# Upstream builds the host firmware with PlatformIO (env linux_native), which needs the network to fetch
# its platform. We compile the same sources directly instead: everything under Marlin/src except the
# other HALs and the LCD/display trees that ini/native.ini filters out (feature files are #if-guarded).
#
# Configuration: Marlin reads its options from Marlin/Configuration.h / Configuration_adv.h, included by
# a relative path ("../../Configuration.h") from Marlin/src/inc. To change options WITHOUT editing those
# upstream files, we build through a shadow tree: mayhem/build/shadow/Marlin/src is a tree of real directories whose files are
# symlinks to Marlin/src (directories must be real: '..' in a relative include is resolved physically), and next to it sit patched COPIES of the two config headers. Sources are compiled via the
# shadow path, so the copies are what gets included, while every source edit in Marlin/src is picked up.
# -fdebug-prefix-map maps the shadow path back to /mayhem in debug info.
set -euo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
: "${COVERAGE_FLAGS=}"
: "${SRC:=$(cd "$(dirname "$0")/.." && pwd)}"
export SANITIZER_FLAGS DEBUG_FLAGS CC CXX LIB_FUZZING_ENGINE MAYHEM_JOBS COVERAGE_FLAGS SRC

cd "$SRC"
B="$SRC/mayhem/build"
SH="$B/shadow"

# --- 1) shadow trees with the fuzz configurations ------------------------------------------------------
opt_enable()  { local f=$1; shift; for o; do sed -i -E "s@^([[:space:]]*)//[[:space:]]*(#define[[:space:]]+$o)\b@\1\2@" "$f"; grep -qE "^[[:space:]]*#define[[:space:]]+$o\b" "$f" || { echo "opt_enable: $o not found in $f" >&2; exit 1; }; done; }
opt_disable() { local f=$1; shift; for o; do sed -i -E "s@^([[:space:]]*)(#define[[:space:]]+$o)\b@\1//\2@" "$f"; done; }
# make_shadow <dir>: the base fuzz configuration (gcode, eeprom)
make_shadow() {
  local sh=$1
  rm -rf "$sh"; mkdir -p "$sh/Marlin"
  cp -rs "$SRC/Marlin/src" "$sh/Marlin/src"
  cp -f Marlin/Configuration.h Marlin/Configuration_adv.h "$sh/Marlin/"
  local cfg="$sh/Marlin/Configuration.h" adv="$sh/Marlin/Configuration_adv.h"
  sed -i -E 's@^([[:space:]]*#define MOTHERBOARD) BOARD_RAMPS_14_EFB@\1 BOARD_SIMULATED@' "$cfg"
  grep -q 'define MOTHERBOARD BOARD_SIMULATED' "$cfg"
  opt_enable  "$cfg" EEPROM_SETTINGS MPCTEMP
  opt_disable "$cfg" PIDTEMP
  opt_enable  "$adv" GCODE_MACROS CANCEL_OBJECTS M114_DETAIL REPORT_FAN_CHANGE
  opt_disable "$adv" EVENT_GCODE_SD_ABORT AUTOTEMP   # AUTOTEMP: a static local in an anonymous struct is a hard error in clang
}
make_shadow "$SH"
# The media configuration (sdcard, meatpack): the same plus SD support (FAT volume, directory listing with
# long names, file reads) and MeatPack on the host serial port.
SH2="$B/shadow_media"
make_shadow "$SH2"
opt_enable "$SH2/Marlin/Configuration.h" SDSUPPORT
opt_enable "$SH2/Marlin/Configuration_adv.h" LONG_FILENAME_HOST_SUPPORT MEATPACK_ON_SERIAL_PORT_1

# --- 2) source list (ini/native.ini linux_native src filter, minus PlatformIO's per-feature filtering) ---
list_sources() {
  ( cd "$1/Marlin" && find src \( -name '*.cpp' \) \
      -not -path 'src/config/*' -not -path 'src/tests/*' \
      -not -path 'src/lcd/HD44780/*' -not -path 'src/lcd/dogm/*' -not -path 'src/lcd/TFTGLCD/*' \
      -not -path 'src/lcd/tft/*' -not -path 'src/lcd/tft_io/*' -not -path 'src/lcd/dwin/*' \
      -not -path 'src/lcd/menu/*' -not -path 'src/lcd/extui/*' -not -path 'src/lcd/touch/*' \
      -not -path 'src/lcd/rts/*' -not -path 'src/lcd/sovol_rts/*' -not -path 'src/lcd/lcdprint.cpp' \
      -not -path 'src/HAL/shared/backtrace/*' -not -path 'src/HAL/shared/cpu_exception/*' \
      -not -path 'src/HAL/shared/eeprom_if_i2c.cpp' -not -path 'src/HAL/shared/eeprom_if_spi.cpp' \
      -not -path 'src/HAL/LINUX/main.cpp' \
      \( -path 'src/HAL/LINUX/*' -o -path 'src/HAL/shared/*' -o -not -path 'src/HAL/*' \) | LC_ALL=C sort )
}

# host_fixups.h: pgm_read_dword is an 8-byte read on x86_64 (see the header).
COMMON_DEFS="-include $SRC/mayhem/host_fixups.h -D__PLAT_LINUX__ -D__MARLIN_FIRMWARE__ -DUNIT_TEST -std=gnu++17 -Wno-expansion-to-defined -w"

# compile_tree <shadow> <objdir> <flags...>: compile every source via the shadow path into <objdir>/marlin.a
compile_tree() {
  local sh=$1 od=$2; shift 2
  rm -rf "$od"; mkdir -p "$od"
  list_sources "$sh" > "$od/sources.txt"
  export CXXFLAGS_TREE="$* -fdebug-prefix-map=$sh=$SRC" OD="$od"
  # shellcheck disable=SC2016
  xargs -a "$od/sources.txt" -P "$MAYHEM_JOBS" -I{} sh -c \
    'o="$OD/$(echo "{}" | tr / _).o"; cd "'"$sh"'/Marlin" && $CXX $CXXFLAGS_TREE -c "{}" -o "$o"'
  ar rcs "$od/marlin.a" "$od"/*.o
}

# --- 3) fuzz build: project + harness with sanitizers, DWARF 3 ----------------------------------------
FUZZ_FLAGS="$COMMON_DEFS $SANITIZER_FLAGS $DEBUG_FLAGS -O1 -fsanitize=fuzzer-no-link"
compile_tree "$SH" "$B/fuzz" -I"$SH/Marlin/src/HAL/LINUX/include" -I"$SH/Marlin" $FUZZ_FLAGS
compile_tree "$SH2" "$B/fuzz_media" -I"$SH2/Marlin/src/HAL/LINUX/include" -I"$SH2/Marlin" $FUZZ_FLAGS
$CXX $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.cc" -o "$B/fuzz/lsan_off.o"
$CC $SANITIZER_FLAGS $DEBUG_FLAGS -c "$STANDALONE_FUZZ_MAIN" -o "$B/fuzz/standalone_main.o"
# link_harness <name> <shadow> <objdir>
link_harness() {
  local h=$1 sh=$2 od=$3
  ( cd "$sh/Marlin" && $CXX -I"$sh/Marlin/src/HAL/LINUX/include" -I"$sh/Marlin" $FUZZ_FLAGS -fdebug-prefix-map="$sh=$SRC" \
      -I"$SRC/mayhem/harnesses" -I"$sh/Marlin/src" -c "$SRC/mayhem/harnesses/fuzz_$h.cpp" -o "$od/fuzz_$h.o" )
  $CXX $SANITIZER_FLAGS $DEBUG_FLAGS $LIB_FUZZING_ENGINE "$od/fuzz_$h.o" "$B/fuzz/lsan_off.o" \
      "$od/marlin.a" -lpthread -lrt -lm -o "$SRC/mayhem/fuzz_$h"
  $CXX $SANITIZER_FLAGS $DEBUG_FLAGS "$B/fuzz/standalone_main.o" "$od/fuzz_$h.o" "$B/fuzz/lsan_off.o" \
      "$od/marlin.a" -lpthread -lrt -lm -o "$SRC/mayhem/fuzz_$h-standalone"
}
link_harness gcode "$SH" "$B/fuzz"
link_harness eeprom "$SH" "$B/fuzz"
link_harness meatpack "$SH2" "$B/fuzz_media"
link_harness sdcard "$SH2" "$B/fuzz_media"

# --- 4) oracle build: same firmware, normal flags, no sanitizers; runs G-code from a file -------------
TEST_FLAGS="-I$SH/Marlin/src/HAL/LINUX/include -I$SH/Marlin $COMMON_DEFS -O1 $COVERAGE_FLAGS"
compile_tree "$SH" "$B/test" $TEST_FLAGS
( cd "$SH/Marlin" && $CXX $TEST_FLAGS -I"$SRC/mayhem/harnesses" -DMARLIN_GCODE_RUNNER -I"$SH/Marlin/src" -c "$SRC/mayhem/harnesses/fuzz_gcode.cpp" -o "$B/test/runner.o" )
$CXX $COVERAGE_FLAGS "$B/test/runner.o" "$B/test/marlin.a" -lpthread -lrt -lm -o "$B/gcode_runner"
echo "build.sh: OK"
