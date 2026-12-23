// HAL clock stub for the simulator. The real HalClock drives an RTC over I2C on
// X3/OnePage or the SNTP-backed system clock on C61. The host has no RTC and no
// SNTP path here, so this reports no time source — like firmware on boards
// where the clock UI is hidden.

#include <HalClock.h>

HalClock halClock;

void HalClock::begin() {
  // No RTC/time source on the host; leave _available false so clock UI is suppressed.
  _available = false;
}

HalClock::DateTime HalClock::getDateTime() const { return DateTime{}; }

bool HalClock::getDate(uint16_t& /*year*/, uint8_t& /*month*/, uint8_t& /*day*/, uint8_t& /*weekday*/) const {
  return false;
}

bool HalClock::needsSync() const { return false; }

bool HalClock::getTime(uint8_t& /*hour*/, uint8_t& /*minute*/) const { return false; }

bool HalClock::formatTime(char* /*buf*/, size_t /*bufSize*/, uint8_t /*utcOffsetQuarterHoursBiased*/,
                          bool /*use12Hour*/) const {
  return false;
}

bool HalClock::syncFromNTP() { return false; }

bool HalClock::setDateTime(uint16_t /*year*/, uint8_t /*month*/, uint8_t /*day*/, uint8_t /*hour*/, uint8_t /*minute*/,
                           uint8_t /*second*/) {
  return false;
}

bool HalClock::seedSystemTimeFromRTC() { return false; }

bool HalClock::writeDateTimeToRTC(uint16_t /*year*/, uint8_t /*month*/, uint8_t /*day*/, uint8_t /*hour*/,
                                  uint8_t /*minute*/, uint8_t /*second*/) {
  return false;
}
