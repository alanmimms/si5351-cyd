#pragma once

#include <zephyr/drivers/i2c.h>

#include <cstddef>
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

struct RegisterEntry {
  uint8_t address;
  uint8_t value;
};

struct ClockStatus {
  bool enabled;
  bool usesPllB;
  DriveStrength drive;
  uint64_t frequencyHz;
  uint8_t controlRaw;
};

struct ChipStatus {
  uint8_t revisionCode;
  uint8_t statusRaw;
  uint8_t outputEnableRaw;
  uint8_t xtalLoadRaw;
  uint32_t xtalHz;
  bool sysInitBusy;
  bool xtalLoss;
  bool pllALocked;
  bool pllBLocked;
  ClockStatus clk1;
};

class Si5351Driver {
 public:
  static constexpr size_t kMaxRegisterDump = 192U;

  explicit Si5351Driver(const i2c_dt_spec &busSpec, const DriverConfig &config);

  int init();
  int setPllFrequency(PllId pll, uint32_t vcoHz);
  int setClockFrequency(ClockId clk, PllId pll, uint32_t freqHz, DriveStrength drive);
  int setClockEnabled(ClockId clk, bool enabled);
  int setClockDrive(ClockId clk, DriveStrength drive);
  int setXtalFrequency(uint32_t xtalHz);
  uint32_t getXtalFrequency() const;
  int softResetPlls();

  int readRegister(uint8_t reg, uint8_t &value) const;
  int writeRegisterDirect(uint8_t reg, uint8_t value);
  int dumpRegisters(RegisterEntry *entries, size_t capacity, size_t &count) const;
  int queryStatus(ChipStatus &status) const;

 private:
  const i2c_dt_spec &busSpec;
  DriverConfig config;
  uint8_t outputEnableMask;

  uint32_t calibratedXtalHz() const;
  int writeRegister(uint8_t reg, uint8_t value);
  int writeBurst(uint8_t startReg, const uint8_t *data, size_t len);
  int readBurst(uint8_t startReg, uint8_t *data, size_t len) const;
  int writeMultiSynthRegisters(uint8_t baseReg, const DividerParams &params);
};

}  // namespace si5351
