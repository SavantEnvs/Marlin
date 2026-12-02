#!/usr/bin/env bash
#
# mayhem/test.sh — known-answer tests of Marlin's G-code handling on the host build.
#
# Upstream's own unit tests (Marlin/tests, `make unit-test-all-local`) need PlatformIO + Unity and the
# network, so the oracle is a set of known-answer G-code sessions instead: mayhem/build.sh builds
# mayhem/build/gcode_runner (the same firmware sources, normal flags, no sanitizers), which feeds a
# G-code file through the firmware's serial queue/parser/handlers and prints what the firmware answers
# on the serial port. Each case asserts an exact reply line.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${SRC:=$(cd "$(dirname "$0")/.." && pwd)}"
cd "$SRC"

emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

RUNNER="$SRC/mayhem/build/gcode_runner"
[ -x "$RUNNER" ] || { echo "test.sh: $RUNNER missing — run mayhem/build.sh" >&2; emit_ctrf marlin-gcode-kat 0 1; exit 1; }

work="$(mktemp -d "${TMPDIR:-/tmp}/marlin-test.XXXXXX")"
trap 'rm -rf "$work"' EXIT
passed=0 failed=0

# kat <name> <gcode> <expected exact output line>
kat() {
  local name="$1" gcode="$2" want="$3"
  printf '%b' "$gcode" > "$work/in.gcode"
  ( cd "$work" && timeout 60 "$RUNNER" "$work/in.gcode" ) 2>&1 | tr -d '\r' > "$work/out.txt"
  if grep -qxF -- "$want" "$work/out.txt"; then
    passed=$((passed + 1)); echo "PASS $name"
  else
    failed=$((failed + 1)); echo "FAIL $name: expected line: $want"; sed 's/^/  | /' "$work/out.txt" | head -20
  fi
}

kat steps_per_unit   'M92 X123.5\nM503\n'                  'echo:  M92 X123.50 Y80.00 Z400.00 E500.00'
kat max_feedrate     'M203 X100 Z7.5\nM503\n'              'echo:  M203 X100.00 Y300.00 Z7.50 E25.00'
kat factory_reset    'M92 X1 E2\nM502\nM503\n'             'echo:  M92 X80.00 Y80.00 Z400.00 E500.00'
kat set_position     'G92 X10 Y20\nM114\n'                 'X:10.00 Y:20.00 Z:0.00 E:0.00 Count X:0 Y:0 Z:0'
kat relative_g92     'G91\nG92 X5\nM114\n'                 'X:5.00 Y:0.00 Z:0.00 E:0.00 Count X:0 Y:0 Z:0'
kat macro_runs       'M810 M118 E1 macro ran\nM810\n'      'echo:macro ran'
kat macro_chain      'M810 M118 E1 inner\nM811 M810\nM811\n' 'echo:inner'
kat mpc_model        'M306 A0.5 C10 R0.2\nM306\n'          '  M306 E0 P40.00 C10.00 R0.2000 A0.5000 F0.5290 H0.0056'
kat line_checksum    'N1 M115*0\n'                         'Error:checksum mismatch, Last Line: 0'
kat line_number      'N5 M114*35\n'                        'Error:Line Number is not Last Line Number+1, Last Line: 0'
kat host_echo        'M118 E1 hello world\n'               'echo:hello world'

emit_ctrf marlin-gcode-kat "$passed" "$failed"
