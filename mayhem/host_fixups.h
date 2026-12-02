// Force-included (-include) into every Marlin translation unit of the host fuzz/oracle builds.
// HAL/shared/progmem.h defines pgm_read_dword(addr) as a read of `unsigned long`, which is 4 bytes on the
// MCUs Marlin targets but 8 bytes on x86_64; on the host every read of a uint32_t PROGMEM table (e.g.
// settings.cpp _DMA[]) then overruns it, and setup() aborts in MarlinSettings::reset(). progmem.h guards
// the macro with #ifndef, so define it here with its 32-bit meaning.
#pragma once
#include <stdint.h>
#define pgm_read_dword(addr) (*(const uint32_t *)(addr))
