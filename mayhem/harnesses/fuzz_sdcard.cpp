/**
 * fuzz_sdcard — Marlin's SD card stack (sd/SdVolume.cpp, SdBaseFile.cpp, SdFile.cpp, cardreader.cpp)
 * reading a card image (SDSUPPORT + LONG_FILENAME_HOST_SUPPORT, HAL/LINUX, BOARD_SIMULATED).
 *
 * The input is the card: a DiskIODriver whose blocks are the input's 512-byte blocks (a block past
 * the end reads as unavailable, like a card that is too small). The harness does what M21/M20/M23/M24
 * do with an inserted card: CardReader::mount() (MBR/partition table, FAT16/FAT32 boot sector, root
 * directory), CardReader::ls() with long names (directory entries, LFN chains, recursion into
 * subdirectories), then for the first entries of the root directory selectFileByIndex() +
 * openFileRead() and read the file through its cluster chain. The driver is read-only (writeBlock
 * fails), so nothing changes the input.
 *
 * State: the card is released (unmounted, file closed) after each input; setup() runs once.
 */
#include "inc/MarlinConfig.h"
#include "MarlinCore.h"
#include "sd/cardreader.h"
#include "sd/disk_io_driver.h"

#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <atomic>
#include <thread>
#include "media_spi_stub.h"

#if !HAS_MEDIA
  #error "fuzz_sdcard needs SDSUPPORT"
#endif

extern void setup();

class ImageDisk : public DiskIODriver {
public:
  const uint8_t *data = nullptr;
  size_t size = 0;
  uint32_t next = 0;

  bool init(const uint8_t, const pin_t) override { return true; }
  bool readCSD(csd_t * const) override { return false; }
  bool readBlock(const uint32_t block, uint8_t * const dst) override {
    const uint64_t off = uint64_t(block) * 512;
    if (off >= size) return false;
    const size_t n = size - off < 512 ? size_t(size - off) : 512;
    memcpy(dst, data + off, n);
    memset(dst + n, 0, 512 - n);
    return true;
  }
  bool readStart(const uint32_t block) override { next = block; return true; }
  bool readData(uint8_t * const dst) override { return readBlock(next++, dst); }
  bool readStop() override { return true; }
  bool writeStart(const uint32_t, const uint32_t) override { return false; }
  bool writeData(const uint8_t *) override { return false; }
  bool writeStop() override { return false; }
  bool writeBlock(const uint32_t, const uint8_t * const) override { return false; }
  uint32_t cardSize() override { return uint32_t((size + 511) / 512); }
  bool isReady() override { return true; }
  void idle() override {}
};

static ImageDisk disk;

// HalSerial::write spins while its 128-byte TX ring is full: drain it (as main.cpp's write thread does).
static void drain_tx() {
  for (;;) {
    while (!usb_serial.transmit_buffer.empty()) (void)usb_serial.transmit_buffer.read();
    std::this_thread::yield();
  }
}

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  static bool done = false;
  if (done) return 0;
  done = true;
  std::thread(drain_tx).detach();
  MYSERIAL1.begin(BAUDRATE);
  Clock::setFrequency(F_CPU);
  HAL_timer_init();          // as main.cpp; the ISRs never run (see fuzz_gcode.cpp)
  signal(SIGRTMIN, SIG_IGN);
  setup();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > (1u << 20)) return -1;
  LLVMFuzzerInitialize(nullptr, nullptr);
  disk.data = data; disk.size = size; disk.next = 0;
  card.changeMedia(&disk);
  card.mount(false);
  if (card.isMounted()) {
    card.ls(_BV(LS_LONG_FILENAME));
    const int16_t items = card.get_num_items();
    for (int16_t i = 0; i < items && i < 8; ++i) {
      card.cdroot();
      card.selectFileByIndex(i);
      if (card.flag.filenameIsDir) continue;
      card.openFileRead(card.filename);
      if (card.isFileOpen()) {
        uint8_t buf[512];
        for (int k = 0; k < 16 && card.read(buf, sizeof buf) > 0; ++k) {}
        card.closefile();
      }
    }
    card.release();
  }
  return 0;
}
