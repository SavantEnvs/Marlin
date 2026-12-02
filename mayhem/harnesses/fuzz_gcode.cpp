/**
 * fuzz_gcode — Marlin's host serial G-code path (HAL/LINUX, BOARD_SIMULATED).
 *
 * The input is a G-code stream as a host would send it over the serial port. Each line is written into
 * the fake USB serial RX buffer (usb_serial.receive_buffer, the same buffer HAL/LINUX/main.cpp fills
 * from stdin), and the firmware's own queue reads it: GCodeQueue::get_available_commands (line framing,
 * N line numbers, *checksums, comments) -> GCodeQueue::advance -> GcodeSuite::process_next_command ->
 * GCodeParser::parse -> the G/M handler.
 *
 * Allow-list. The firmware here runs without its stepper/temperature ISRs (HAL/LINUX emulates them with
 * real-time POSIX signal timers against simulated hardware threads; the harness creates the timers so
 * setup() can program them, and ignores their signal), so any command that moves, heats, dwells, waits
 * for the user, kills/resets the printer, or touches files would block forever or end the process. A line
 * is forwarded only if the command the queue will build from it (frame_line mirrors the queue's comment,
 * escape, backspace and length handling) is one of the commands in allowed() below, classified by the
 * harness's own lexer that follows GCodeParser::parse's rules (the check never calls Marlin code). Macro
 * bodies given to M810-M819 are checked segment by segment the same way, since the macro runs them
 * later. Everything else is dropped. This is the "allow-list commands" rule for command interpreters.
 *
 * State. setup() runs once. Before each input the harness restores the firmware's mutable state that the
 * allowed commands can change: settings.reset() (M502: steps, feedrates, MPC model, ...), the G-code
 * macros, the cancel-object table, the queue and its line number, the logical position/modes, and the
 * values M502 leaves alone (restore_boot_state: M111 debug flags, M220 feedrate, M85/M18 timeouts, M113,
 * M302, M211, M155, M149, fan speeds, M221 flow, the print job timer, stepper enables). M220 B/R are
 * dropped because their backup lives in a function-static the harness cannot reach.
 *
 * Serial TX: HalSerial::write spins while its 128-byte TX ring is full, so one thread drains it (as
 * main.cpp's write_serial_thread does). It discards the bytes in the fuzzer and prints them in the
 * oracle runner (MARLIN_GCODE_RUNNER), which mayhem/test.sh checks against expected output.
 */
#include "inc/MarlinConfig.h"
#include "MarlinCore.h"
#include "gcode/gcode.h"
#include "gcode/parser.h"
#include "gcode/queue.h"
#include "module/settings.h"
#include "module/motion.h"
#include "module/planner.h"
#include "module/temperature.h"
#include "module/stepper.h"
#include "module/printcounter.h"
#if ENABLED(CANCEL_OBJECTS)
  #include "feature/cancel_object.h"
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <ctype.h>
#include <atomic>
#include <thread>
#include <string>
#include <vector>

extern void setup();

static std::atomic<bool> g_echo{false};

static void drain_tx() {
  for (;;) {
    while (!usb_serial.transmit_buffer.empty()) {
      const int c = usb_serial.transmit_buffer.read();
      if (g_echo.load(std::memory_order_relaxed)) fputc(c, stdout);
    }
    std::this_thread::yield();
  }
}

static bool tx_idle() { return usb_serial.transmit_buffer.empty(); }

// G-codes and M-codes that neither move, heat, wait nor halt in this build.
static bool allowed(const char letter, const uint16_t n) {
  if (letter == 'G') {
    switch (n) { case 90: case 91: case 92: return true; default: return false; }
  }
  if (letter != 'M') return false;
  if (n >= 810 && n <= 819) return true;           // G-code macros
  switch (n) {
    case 17: case 18: case 84: case 31: case 73: case 75: case 76: case 77: case 82: case 83: case 85:
    case 92: case 105: case 106: case 107: case 110: case 111: case 113: case 114: case 115: case 117:
    case 118: case 119: case 149: case 154: case 155: case 200: case 201: case 203: case 204: case 205:
    case 206: case 211: case 220: case 221: case 302: case 306: case 400: case 486: case 502:
    case 503: case 504: case 851: case 900:
      return true;
    default:
      return false;
  }
}

// frame_line: the command text GCodeQueue::get_serial_commands hands to GCodeParser::parse for one serial
// line, as process_stream_char() builds it (this config: no PAREN_COMMENTS, no GCODE_QUOTED_STRINGS):
// '\' keeps the next char literally, ';' starts an end-of-line comment, 0x08 erases the previous char,
// and the line is cut at MAX_CMD_SIZE-1 chars. parse() then ends the command at the first '*'.
static std::string frame_line(const std::string &line) {
  std::string buf;
  bool esc = false;
  for (char c : line) {
    if (c == '\0') break;                          // parse() reads a C string (only MeatPack can send a NUL)
    if (esc) esc = false;
    else if (c == '\\') { esc = true; continue; }
    else if (c == ';') break;
    if (c == 0x08) { if (!buf.empty()) buf.pop_back(); continue; }
    buf.push_back(c);
    if (buf.size() >= MAX_CMD_SIZE - 1) break;
  }
  const size_t star = buf.find('*');
  if (star != std::string::npos) buf.resize(star);
  return buf;
}

static bool command_allowed(const std::string &text, int depth);

// segment_allowed: classify one command the way GCodeParser::parse does (case-sensitive, this config has
// no GCODE_CASE_INSENSITIVE / GCODE_MOTION_MODES / REALTIME_REPORTING_COMMANDS), with our own lexer, so
// the check never runs Marlin code. parse(): skip ' ', skip "N[-0-9][0-9]* *", take the letter; for G/M/T
// skip ' ', need a digit, read a uint16 code (overflow -> unknown), an optional ".sub", skip ' ', and
// the rest is the parameters (and the whole-line string argument of M117/M118/M810-M819).
static bool segment_allowed(const std::string &seg, int depth) {
  size_t i = 0, n_ = seg.size();
  auto dig = [&](size_t k) { return k < n_ && seg[k] >= '0' && seg[k] <= '9'; };
  while (i < n_ && seg[i] == ' ') ++i;
  if (i < n_ && seg[i] == 'N' && (dig(i + 1) || (i + 1 < n_ && seg[i + 1] == '-'))) {
    i += 2;
    while (dig(i)) ++i;
    while (i < n_ && seg[i] == ' ') ++i;
  }
  if (i >= n_) return true;                        // no command: the firmware reports or ignores it
  const char letter = seg[i++];
  if (letter == 'T') return false;                 // tool change (moves)
  if (letter != 'G' && letter != 'M') return true; // parse() -> '?' : "Unknown command", harmless
  while (i < n_ && seg[i] == ' ') ++i;
  if (!dig(i)) return true;                        // no code number: unknown command
  uint32_t n = 0;
  while (dig(i)) { n = n * 10 + uint32_t(seg[i++] - '0'); if (n > UINT16_MAX) return true; }
  if (i < n_ && seg[i] == '.') { ++i; while (dig(i)) ++i; }
  while (i < n_ && seg[i] == ' ') ++i;
  const std::string args = seg.substr(i);
  if (!allowed(letter, uint16_t(n))) return false;
  if (letter == 'M' && n == 306 && args.find('T') != std::string::npos) return false; // M306 T: MPC autotune (heats)
  // M220 B/R save/restore a function-static backup feedrate the harness cannot reset between inputs.
  if (letter == 'M' && n == 220 && args.find_first_of("BR") != std::string::npos) return false;
  if (letter == 'M' && n >= 810 && n <= 819 && !args.empty()) {
    if (depth > 4) return false;
    return command_allowed(args, depth + 1);       // the macro body runs later, '|'-separated
  }
  return true;
}

static bool command_allowed(const std::string &text, int depth) {
  size_t start = 0;
  for (;;) {
    const size_t bar = depth ? text.find('|', start) : std::string::npos;
    if (!segment_allowed(text.substr(start, bar == std::string::npos ? std::string::npos : bar - start), depth))
      return false;
    if (bar == std::string::npos) return true;
    start = bar + 1;
  }
}

static void pump() {
  for (int guard = 0; guard < 100000; ++guard) {
    queue.get_available_commands();
    if (!queue.has_commands_queued()) {
      if (usb_serial.receive_buffer.empty()) break;
      continue;
    }
    queue.advance();
  }
}

// feed_bytes: write raw bytes into the serial RX buffer and let the firmware consume them.
static void feed_bytes(const std::string &bytes) {
  for (char c : bytes) {
    while (usb_serial.receive_buffer.full()) pump();
    usb_serial.receive_buffer.write((uint8_t)c);
  }
  pump();
}

static void feed_line(const std::string &line) { feed_bytes(line + '\n'); }

// Process-wide state that allowed commands change and settings.reset() (M502) does not restore, saved
// once after setup() and put back before every input.
static struct Boot {
  uint8_t debug_flags;                 // M111 S (DRYRUN/ECHO change how later commands run)
  int16_t feedrate_percentage;         // M220 S
  millis_t max_inactive_time;          // M85 S
  millis_t stepper_inactive_time;      // M18/M84 S
  TERN_(HOST_KEEPALIVE_FEATURE, uint8_t keepalive;)     // M113 S
  TERN_(PREVENT_COLD_EXTRUSION, bool cold; celsius_t min_temp;)  // M302 S/P
  TERN_(HAS_SOFTWARE_ENDSTOPS, bool soft_endstops;)     // M211 S
  TERN_(AUTO_REPORT_TEMPERATURES, uint8_t temp_report;) // M155 S
} boot;

static void save_boot_state() {
  boot.debug_flags = marlin_debug_flags;
  boot.feedrate_percentage = motion.feedrate_percentage;
  boot.max_inactive_time = gcode.max_inactive_time;
  TERN_(HAS_DISABLE_IDLE_AXES, boot.stepper_inactive_time = gcode.stepper_inactive_time);
  TERN_(HOST_KEEPALIVE_FEATURE, boot.keepalive = gcode.host_keepalive_interval);
  TERN_(PREVENT_COLD_EXTRUSION, boot.cold = thermalManager.allow_cold_extrude);
  TERN_(PREVENT_COLD_EXTRUSION, boot.min_temp = thermalManager.extrude_min_temp);
  TERN_(HAS_SOFTWARE_ENDSTOPS, boot.soft_endstops = motion.soft_endstop._enabled);
  TERN_(AUTO_REPORT_TEMPERATURES, boot.temp_report = thermalManager.auto_reporter.report_interval);
}

static void restore_boot_state() {
  marlin_debug_flags = boot.debug_flags;
  motion.feedrate_percentage = boot.feedrate_percentage;
  gcode.max_inactive_time = boot.max_inactive_time;
  TERN_(HAS_DISABLE_IDLE_AXES, gcode.stepper_inactive_time = boot.stepper_inactive_time);
  TERN_(HOST_KEEPALIVE_FEATURE, gcode.host_keepalive_interval = boot.keepalive);
  TERN_(PREVENT_COLD_EXTRUSION, thermalManager.allow_cold_extrude = boot.cold);
  TERN_(PREVENT_COLD_EXTRUSION, thermalManager.extrude_min_temp = boot.min_temp);
  TERN_(HAS_SOFTWARE_ENDSTOPS, motion.soft_endstop._enabled = boot.soft_endstops);
  TERN_(AUTO_REPORT_TEMPERATURES, thermalManager.auto_reporter.set_interval(boot.temp_report));
  TERN_(TEMPERATURE_UNITS_SUPPORT, parser.set_input_temp_units(TEMPUNIT_C));   // M149
  #if HAS_FAN
    for (uint8_t f = 0; f < FAN_COUNT; ++f) thermalManager.set_fan_speed(f, 0);  // M106/M107
  #endif
  #if HAS_EXTRUDERS
    EXTRUDER_LOOP() planner.set_flow(e, 100);                                   // M221 S
  #endif
  print_job_timer.reset();                                                     // M75/M76/M77
  stepper.disable_all_steppers();                                              // M17
}

static void reset_state() {
  queue.clear();
  usb_serial.receive_buffer.clear();
  settings.reset();
  restore_boot_state();
  TERN_(GCODE_MACROS, gcode.reset_macros());
  TERN_(CANCEL_OBJECTS, cancelable.reset());
  feed_line("M110 N0");
  feed_line("G90");
  feed_line("M82");
  feed_line("G92 X0 Y0 Z0 E0");
}

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  static bool done = false;
  if (done) return 0;
  done = true;
  std::thread(drain_tx).detach();
  MYSERIAL1.begin(BAUDRATE);
  Clock::setFrequency(F_CPU);
  // As HAL/LINUX/main.cpp does: create the stepper/temperature timers (setup() programs them) ...
  HAL_timer_init();
  // ... but never let them fire: their SIGRTMIN handler would run the stepper and temperature ISRs
  // asynchronously in real time, against no simulated hardware (see the allow-list note above).
  signal(SIGRTMIN, SIG_IGN);
  setup();
  pump();
  save_boot_state();
  return 0;
}

#ifndef GCODE_COMMON_ONLY   // fuzz_meatpack.cpp reuses everything above
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > 4096) return -1;
  LLVMFuzzerInitialize(nullptr, nullptr);
  const bool echo = g_echo.load();
  g_echo = false;
  reset_state();
  while (!tx_idle()) std::this_thread::yield();
  g_echo = echo;

  std::string line;
  for (size_t i = 0; i <= size; ++i) {
    const char c = i < size ? (char)data[i] : '\n';
    if (c != '\n' && c != '\r') { if (c != '\0') line.push_back(c); continue; }
    if (!line.empty() && command_allowed(frame_line(line), 0)) feed_line(line);
    line.clear();
  }
  pump();
  while (!tx_idle()) std::this_thread::yield();
  return 0;
}

#ifdef MARLIN_GCODE_RUNNER
// Oracle runner: run the G-code file argv[1] through the same path and print the firmware's serial output.
int main(int argc, char **argv) {
  if (argc != 2) { fprintf(stderr, "usage: %s file.gcode\n", argv[0]); return 2; }
  FILE *f = fopen(argv[1], "rb");
  if (!f) { perror(argv[1]); return 2; }
  std::string in; char b[4096]; size_t n;
  while ((n = fread(b, 1, sizeof b, f)) > 0) in.append(b, n);
  fclose(f);
  LLVMFuzzerInitialize(&argc, &argv);
  while (!tx_idle()) std::this_thread::yield();
  g_echo = true;
  LLVMFuzzerTestOneInput((const uint8_t *)in.data(), in.size());
  fflush(stdout);
  _exit(0);
}
#endif
#endif // GCODE_COMMON_ONLY
