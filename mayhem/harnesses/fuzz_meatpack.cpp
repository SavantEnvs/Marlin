/**
 * fuzz_meatpack — Marlin's MeatPack serial decoder (feature/meatpack.cpp) in front of the G-code path.
 *
 * Built with MEATPACK_ON_SERIAL_PORT_1, so the firmware reads the host port through
 * MeatpackSerial<HalSerial> (mpSerial1): the input is the byte stream a host plugin sends, with
 * 0xFF 0xFF <cmd> control sequences (enable/disable packing, no-spaces mode, reset) and 4-bit packed
 * character pairs. It goes into usb_serial.receive_buffer and the firmware's own queue reads it through
 * the decoder, exactly as in fuzz_gcode.
 *
 * Allow-list. The same rule as fuzz_gcode (see there: no ISRs run, so commands that move/heat/wait/kill
 * are dropped), but the text the queue sees only exists after decoding. So the harness decodes ahead with
 * a copy of the firmware's decoder (a MeatPack object, the same code): it buffers the raw bytes of one
 * decoded line, and at the line's end either forwards those raw bytes (the firmware's decoder, starting
 * from the same state, then decodes them to the same line) or drops them and rolls its copy back. A line
 * whose end-of-line is not the last character a raw byte decodes to is dropped (the rest would belong to
 * the next line). meatPackLookupTable is a global both decoders share (no-spaces mode rewrites it), so it
 * is rolled back too. A trailing partial line is dropped: the firmware would not run it.
 *
 * State: everything fuzz_gcode resets, plus the firmware's decoder state and the lookup table.
 */
#define GCODE_COMMON_ONLY
#include "fuzz_gcode.cpp"
#include "media_spi_stub.h"

#if !HAS_MEATPACK
  #error "fuzz_meatpack needs MEATPACK_ON_SERIAL_PORT_1"
#endif

extern uint8_t meatPackLookupTable[16];
static uint8_t boot_table[16];

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > 4096) return -1;
  static bool first = true;
  LLVMFuzzerInitialize(nullptr, nullptr);
  if (first) { first = false; memcpy(boot_table, meatPackLookupTable, sizeof boot_table); }
  memcpy(meatPackLookupTable, boot_table, sizeof boot_table);
  mpSerial1.meatpack.reset_state();
  mpSerial1.charCount = 0;
  reset_state();
  while (!tx_idle()) std::this_thread::yield();

  MeatPack shadow = mpSerial1.meatpack, line_start = shadow;
  uint8_t table_start[16];
  memcpy(table_start, meatPackLookupTable, sizeof table_start);
  std::string raw, text;
  bool bad = false;
  for (size_t i = 0; i < size; ++i) {
    raw.push_back((char)data[i]);
    shadow.handle_rx_char(data[i], 0);
    char out[2];
    const uint8_t n = shadow.get_result_char(out);
    bool eol = false;
    for (uint8_t k = 0; k < n; ++k) {
      if (out[k] == '\n' || out[k] == '\r') { eol = true; if (k != n - 1) bad = true; break; }
      text.push_back(out[k]);
    }
    if (!eol) continue;
    const bool ok = !bad && command_allowed(frame_line(text), 0);
    memcpy(meatPackLookupTable, table_start, sizeof table_start);   // let the firmware decode from the same state
    if (ok) {
      feed_bytes(raw);
      shadow = mpSerial1.meatpack;
    }
    else
      shadow = line_start;
    line_start = shadow;
    memcpy(table_start, meatPackLookupTable, sizeof table_start);
    raw.clear(); text.clear(); bad = false;
  }
  memcpy(meatPackLookupTable, table_start, sizeof table_start);
  pump();
  while (!tx_idle()) std::this_thread::yield();
  return 0;
}
