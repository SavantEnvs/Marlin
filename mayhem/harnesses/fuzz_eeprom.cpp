/**
 * fuzz_eeprom — Marlin's settings deserializer (MarlinSettings::load, what M501 and boot run) over the
 * emulated EEPROM of HAL/LINUX.
 *
 * HAL/LINUX/eeprom.cpp keeps the EEPROM in the file ./eeprom.dat (relative to the working directory).
 * Each input is that file: the harness writes it, then calls settings.load(), which reads it through
 * PersistentStore (version string, every field, CRC), validates/post-processes the values (MPC model,
 * steps, feedrates, ...), and falls back to defaults on a mismatch; then settings.report() (M503) prints
 * the loaded values.
 *
 * The EEPROM is a fixed 4 KiB device, and access_start() ignores a file shorter than that (it treats the
 * device as erased), so an input shorter than MARLIN_EEPROM_SIZE is written followed by 0xFF, the erased
 * value, up to the device size: the input is the first bytes of the image. Longer inputs are rejected.
 *
 * State: settings.reset() runs before each load so no value carries over from the previous input.
 */
#include "inc/MarlinConfig.h"
#include "MarlinCore.h"
#include "module/settings.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <thread>
#include <vector>

extern void setup();

#ifndef MARLIN_EEPROM_SIZE
  #define MARLIN_EEPROM_SIZE 0x1000
#endif

static void drain_tx() {
  for (;;) {
    while (!usb_serial.transmit_buffer.empty()) (void)usb_serial.transmit_buffer.read();
    std::this_thread::yield();
  }
}

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  std::thread(drain_tx).detach();
  MYSERIAL1.begin(BAUDRATE);
  Clock::setFrequency(F_CPU);
  HAL_timer_init();          // setup() programs these timers; their ISRs must not run (no hardware)
  signal(SIGRTMIN, SIG_IGN);
  remove("eeprom.dat");      // boot from defaults
  setup();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > MARLIN_EEPROM_SIZE) return -1;
  std::vector<uint8_t> img(MARLIN_EEPROM_SIZE, 0xFF);
  memcpy(img.data(), data, size);
  FILE *f = fopen("eeprom.dat", "wb");
  if (!f) return 0;
  fwrite(img.data(), 1, img.size(), f);
  fclose(f);

  settings.reset();
  settings.load();
  settings.report();
  while (!usb_serial.transmit_buffer.empty()) std::this_thread::yield();
  return 0;
}
