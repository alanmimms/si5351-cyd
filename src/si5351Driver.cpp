#include "si5351Driver.hpp"

extern "C" {
#include <zephyr/kernel.h>
}

namespace si5351 {

namespace {

constexpr uint32_t kPllMinHz = 600000000U;
constexpr uint32_t kPllMaxHz = 900000000U;
constexpr uint32_t kMsMinHz = 500000U;
constexpr uint32_t kMsMaxHz = 200000000U;
constexpr uint32_t kMsDivBy4ThresholdHz = 150000000U;
constexpr uint32_t kPllFracDenom = 1048575U;
constexpr uint32_t kPpmDenominator = 1000000U;
constexpr uint8_t kMsParamBytes = 8U;

constexpr uint8_t kRegDeviceStatus = 0x00U;
constexpr uint8_t kRegOutputEnable = 0x03U;
constexpr uint8_t kRegClk0Ctrl = 0x10U;
constexpr uint8_t kRegPllReset = 0xB1U;
constexpr uint8_t kRegMsnaBase = 0x1AU;
constexpr uint8_t kRegMsnbBase = 0x22U;
constexpr uint8_t kRegMs0Base = 0x2AU;
constexpr uint8_t kRegClk0SrcPllB = 0x20U;
constexpr uint8_t kRegClk0MsInt = 0x40U;
constexpr uint8_t kPllResetMask = 0xA0U;

constexpr uint32_t kMsStrideBytes = 8U;
constexpr uint32_t kMsFieldShift = 3U;
constexpr uint32_t kP3FieldShift = 16U;
constexpr uint32_t kP3LowMask = 0x000FFFFFU;
constexpr uint32_t kP3HighMask = 0x000F0000U;
constexpr uint32_t kP2LowMask = 0x000FFFFFU;
constexpr uint32_t kDivBy4MagicP1 = 0U;
constexpr uint32_t kDivBy4MagicP2 = 0U;
constexpr uint32_t kDivBy4MagicP3 = 1U;
constexpr uint32_t kMsDiv4Bits = 0x0CU;
constexpr uint32_t kMsMinMult = 15U;
constexpr uint32_t kMsMaxMult = 90U;
constexpr uint8_t kMaxRDivExponent = 7U;
constexpr uint32_t kMsNum128Factor = 128U;
constexpr uint32_t kMsP1Offset = 512U;
constexpr uint32_t kMsFracDenom = 128U;
constexpr uint8_t kByteMask = 0xFFU;
constexpr uint8_t kP1HighMask = 0x03U;
constexpr uint8_t kRegShift8 = 8U;
constexpr uint8_t kRegShift16 = 16U;
constexpr uint8_t kAllClocksDisabledMask = 0xFFU;
constexpr size_t kSingleByte = 1U;

constexpr uint64_t computeRatio(uint64_t numerator, uint64_t denominator) {
  return numerator / denominator;
}

constexpr DividerParams computeDivider(uint64_t sourceHz, uint32_t targetHz, bool isMultiSynth) {
  DividerParams params{};
  uint32_t rDiv = 1U;
  uint8_t rCode = 0U;

  if (isMultiSynth) {
    while ((targetHz / rDiv) > kMsMaxHz && rCode < kMaxRDivExponent) {
      rDiv <<= 1U;
      ++rCode;
    }
    params.divBy4 = (targetHz >= kMsDivBy4ThresholdHz);
  }

  const uint64_t effectiveTarget = static_cast<uint64_t>(targetHz) * rDiv;
  uint32_t mult = static_cast<uint32_t>(computeRatio(sourceHz, effectiveTarget));

  if (isMultiSynth) {
    if (mult < kMsMinMult) {
      mult = kMsMinMult;
    }
    if (mult > kMsMaxMult) {
      mult = kMsMaxMult;
    }
  }

  const uint64_t remainder = sourceHz - (static_cast<uint64_t>(mult) * effectiveTarget);
  const uint64_t num = (remainder * kPllFracDenom) / effectiveTarget;

  params.multInt = mult;
  params.num = static_cast<uint32_t>(num);
  params.denom = kPllFracDenom;
  params.rDivCode = rCode;
  params.integerMode = (params.num == 0U);
  return params;
}

}  // namespace

Si5351Driver::Si5351Driver(const i2c_dt_spec &busSpecIn, const DriverConfig &configIn)
  : busSpec(busSpecIn), config(configIn), outputEnableMask(kAllClocksDisabledMask) {}

uint32_t Si5351Driver::calibratedXtalHz() const {
  const int64_t base = static_cast<int64_t>(config.xtalHz);
  const int64_t delta = (base * static_cast<int64_t>(config.ppmCorrection)) /
                        static_cast<int64_t>(kPpmDenominator);
  return static_cast<uint32_t>(base + delta);
}

int Si5351Driver::writeRegister(uint8_t reg, uint8_t value) {
  uint8_t buf[2] = {reg, value};
  return i2c_write_dt(&busSpec, buf, sizeof(buf));
}

int Si5351Driver::writeBurst(uint8_t startReg, const uint8_t *data, size_t len) {
  if (len > kMsParamBytes) {
    return -EINVAL;
  }
  uint8_t buf[1U + kMsParamBytes] = {0};
  buf[0] = startReg;
  for (size_t i = 0; i < len; ++i) {
    buf[1U + i] = data[i];
  }
  return i2c_write_dt(&busSpec, buf, 1U + len);
}

int Si5351Driver::writeMultiSynthRegisters(uint8_t baseReg, const DividerParams &params) {
  uint32_t p1 = 0U;
  uint32_t p2 = 0U;
  uint32_t p3 = params.denom;

  if (params.divBy4) {
    p1 = kDivBy4MagicP1;
    p2 = kDivBy4MagicP2;
    p3 = kDivBy4MagicP3;
  } else {
    const uint64_t num128 = (static_cast<uint64_t>(params.num) * kMsNum128Factor) / params.denom;
    p1 = (kMsNum128Factor * params.multInt) + static_cast<uint32_t>(num128) - kMsP1Offset;
    p2 = (kMsNum128Factor * params.num) - (static_cast<uint32_t>(num128) * params.denom);
  }

  uint8_t regs[kMsParamBytes] = {0};
  regs[0] = static_cast<uint8_t>((p3 & kP3HighMask) >> kP3FieldShift);
  regs[1] = static_cast<uint8_t>((p3 >> kRegShift8) & kByteMask);
  regs[2] = static_cast<uint8_t>((p1 >> kRegShift16) & kP1HighMask);
  regs[3] = static_cast<uint8_t>((p1 >> kRegShift8) & kByteMask);
  regs[4] = static_cast<uint8_t>(p1 & kByteMask);
  regs[5] = static_cast<uint8_t>(((p3 & kP3LowMask) >> kP3FieldShift) |
                                 ((p2 & kP2LowMask) >> kP3FieldShift));
  regs[6] = static_cast<uint8_t>((p2 >> kRegShift8) & kByteMask);
  regs[7] = static_cast<uint8_t>(p2 & kByteMask);

  if (params.divBy4) {
    regs[2] = static_cast<uint8_t>(regs[2] | kMsDiv4Bits);
  }

  (void)kMsFracDenom;
  return writeBurst(baseReg, regs, sizeof(regs));
}

int Si5351Driver::init() {
  if (!i2c_is_ready_dt(&busSpec)) {
    return -ENODEV;
  }

  uint8_t status = 0U;
  uint8_t regAddr = kRegDeviceStatus;
  int err = i2c_write_read_dt(&busSpec, &regAddr, kSingleByte, &status, kSingleByte);
  if (err < 0) {
    return err;
  }

  outputEnableMask = kAllClocksDisabledMask;
  err = writeRegister(kRegOutputEnable, outputEnableMask);
  if (err < 0) {
    return err;
  }

  return softResetPlls();
}

int Si5351Driver::setPllFrequency(PllId pll, uint32_t vcoHz) {
  if (vcoHz < kPllMinHz || vcoHz > kPllMaxHz) {
    return -ERANGE;
  }

  const uint32_t xtal = calibratedXtalHz();
  const DividerParams params = computeDivider(vcoHz, xtal, false);
  const uint8_t baseReg = (pll == PllId::pllA) ? kRegMsnaBase : kRegMsnbBase;
  return writeMultiSynthRegisters(baseReg, params);
}

int Si5351Driver::setClockFrequency(ClockId clk, PllId pll, uint32_t freqHz,
                                     DriveStrength drive) {
  if (freqHz < kMsMinHz || freqHz > kMsMaxHz) {
    return -ERANGE;
  }

  const uint32_t vcoHz = (pll == PllId::pllA)
    ? kPllMaxHz
    : (kPllMinHz + ((kPllMaxHz - kPllMinHz) / 3U));

  int err = setPllFrequency(pll, vcoHz);
  if (err < 0) {
    return err;
  }

  const uint8_t clkIdx = static_cast<uint8_t>(clk);
  const DividerParams params = computeDivider(vcoHz, freqHz, true);
  const uint8_t msReg = static_cast<uint8_t>(kRegMs0Base + (clkIdx * kMsStrideBytes));

  err = writeMultiSynthRegisters(msReg, params);
  if (err < 0) {
    return err;
  }

  uint8_t ctrl = static_cast<uint8_t>(drive);
  if (pll == PllId::pllB) {
    ctrl = static_cast<uint8_t>(ctrl | kRegClk0SrcPllB);
  }
  if (params.integerMode) {
    ctrl = static_cast<uint8_t>(ctrl | kRegClk0MsInt);
  }

  return writeRegister(static_cast<uint8_t>(kRegClk0Ctrl + clkIdx), ctrl);
}

int Si5351Driver::setClockEnabled(ClockId clk, bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1U << static_cast<uint8_t>(clk));
  if (enabled) {
    outputEnableMask = static_cast<uint8_t>(outputEnableMask & ~bit);
  } else {
    outputEnableMask = static_cast<uint8_t>(outputEnableMask | bit);
  }
  return writeRegister(kRegOutputEnable, outputEnableMask);
}

int Si5351Driver::softResetPlls() {
  return writeRegister(kRegPllReset, kPllResetMask);
}

}  // namespace si5351
