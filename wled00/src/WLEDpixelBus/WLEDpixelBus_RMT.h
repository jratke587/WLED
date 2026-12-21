/*-------------------------------------------------------------------------

WLEDpixelBus - RMT output driver implementation

written by Damian Schneider @dedehai 2026

-------------------------------------------------------------------------*/

#pragma once

#include "WLEDpixelBus.h"
#include "RmtHIDriver.h"  // high interrupt priority driver (defines WLEDPB_USE_RMTHI on supported targets)

namespace WLEDpixelBus {

// RMT Bus: uses ESP32 RMT peripheral for LED timing

class RmtBus : public PixelBus {
public:
  RmtBus(int8_t pin, const LedTiming& timing, uint8_t ledType = 0);
  ~RmtBus() override;

  bool begin() override;
  void end() override;

  bool show() override;
  bool canShow() const override;
#ifdef WLED_DEBUG_BUS
  const char* getTypeStr() const override { return "RMT"; }
#endif

  static void setExpectedChannelCount(uint8_t expected) { _expectedChannels = (expected > 0) ? expected : 1; }
  static void resetChannelTracking() {
    _allocatedCount = 0;
    _currentChannelIndex = 0;
    _usedBlocks = 0;
  }

  // Allocate an RMT channel from the shared pool and install the driver for an output that is not a pixel bus (used by the DOPLED bus).
  // rmtBit0/rmtBit1: RMT symbols sent for 0/1 bits, preambleTicks: length of the preamble sent at the start of every write (25 ns ticks),
  // invert: route the output inverted through the GPIO matrix. Returns the channel or -1 if none is available.
  static int8_t installRawChannel(int8_t pin, uint32_t rmtBit0, uint32_t rmtBit1, uint32_t preambleTicks, bool invert);
  static void uninstallRawChannel(int8_t channel, int8_t pin); // release a channel from installRawChannel()

private:
  int8_t _pin;
  int8_t _channel;
  bool _initialized;
  bool _driverInstalled;
  LedTiming _timing;

  // _encodeBuffer and _encodeBufferSize are in PixelBus base
  static uint8_t _expectedChannels; // TODO: make none static? would save a few bytes of ram but use more heap
  static uint8_t _allocatedCount;
  static uint8_t _currentChannelIndex;
  static uint8_t _usedBlocks;

  static int8_t allocateChannel(uint8_t& blocksToUse);
};

} // namespace WLEDpixelBus
