#pragma once

extern "C" {
#include <zephyr/drivers/i2c.h>
}

#include <cstdint>

namespace si5351 {

enum class PllId : uint8_t {
  pllA = 0,
  pllB = 1,
};

enum class ClockId : uint8_t {
  clk0 = 0,
  clk1 = 1,
  clk2 = 2,
};

enum class DriveStrength : uint8_t {
  ma2 = 0x00,
  ma4 = 0x01,
  ma6 = 0x02,
  ma8 = 0x03,
};

struct DriverConfig {
  uint32_t xtalHz;
  int32_t ppmCorrection;
  DriveStrength defaultDrive;
};

struct DividerParams {
  uint32_t multInt;
  uint32_t num;
  uint32_t denom;
  uint8_t rDivCode;
  bool divBy4;
  bool integerMode;
};

class Si5351Driver {
 public:
  explicit Si5351Driver(const i2c_dt_spec &busSpec, const DriverConfig &config);

  int init();
  int setPllFrequency(PllId pll, uint32_t vcoHz);
  int setClockFrequency(ClockId clk, PllId pll, uint32_t freqHz, DriveStrength drive);
  int setClockEnabled(ClockId clk, bool enabled);
  int softResetPlls();

 private:
  const i2c_dt_spec &busSpec;
  DriverConfig config;
  uint8_t outputEnableMask;

  uint32_t calibratedXtalHz() const;
  int writeRegister(uint8_t reg, uint8_t value);
  int writeBurst(uint8_t startReg, const uint8_t *data, size_t len);
  int writeMultiSynthRegisters(uint8_t baseReg, const DividerParams &params);
};

}  // namespace si5351
