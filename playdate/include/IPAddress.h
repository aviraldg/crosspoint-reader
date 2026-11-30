#pragma once

#include <cstdint>
#include <cstdio>

#include "WString.h"

class IPAddress {
 public:
  constexpr IPAddress() : octets_{127, 0, 0, 1} {}
  constexpr IPAddress(uint8_t a, uint8_t b, uint8_t c, uint8_t d) : octets_{a, b, c, d} {}
  explicit constexpr IPAddress(uint32_t addr)
      : octets_{static_cast<uint8_t>(addr & 0xFF), static_cast<uint8_t>((addr >> 8) & 0xFF),
                static_cast<uint8_t>((addr >> 16) & 0xFF), static_cast<uint8_t>((addr >> 24) & 0xFF)} {}

  uint8_t operator[](int index) const { return (index >= 0 && index < 4) ? octets_[index] : 0; }
  uint8_t& operator[](int index) { return octets_[index]; }

  constexpr bool operator==(const IPAddress& other) const {
    return octets_[0] == other.octets_[0] && octets_[1] == other.octets_[1] && octets_[2] == other.octets_[2] &&
           octets_[3] == other.octets_[3];
  }
  constexpr bool operator!=(const IPAddress& other) const { return !(*this == other); }

  String toString() const {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", octets_[0], octets_[1], octets_[2], octets_[3]);
    return String(buf);
  }

 private:
  uint8_t octets_[4];
};
