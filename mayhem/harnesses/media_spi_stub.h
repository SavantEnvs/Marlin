/**
 * HAL/LINUX has no SPI bus (it implements none of HAL/shared/HAL_SPI.h), but an SDSUPPORT build links
 * the SPI SD-card driver (sd/Sd2Card.cpp) as CardReader's default media. These stand for an SPI bus
 * with nothing attached (MISO idles high, reads 0xFF). The harnesses never use that driver: fuzz_sdcard
 * swaps in its own DiskIODriver over the input, and fuzz_meatpack never mounts a card.
 */
#pragma once
#include "HAL/shared/HAL_SPI.h"
void spiBegin() {}
void spiInit(uint8_t) {}
void spiSend(uint8_t) {}
uint8_t spiRec() { return 0xFF; }
void spiRead(uint8_t *buf, uint16_t n) { memset(buf, 0xFF, n); }
void spiSendBlock(uint8_t, const uint8_t *) {}
