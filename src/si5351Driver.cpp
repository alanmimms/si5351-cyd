#include "si5351Driver.hpp"

#include <zephyr/kernel.h>

#include <cerrno>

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
constexpr uint8_t kRegInterruptStatus = 0x01U;
constexpr uint8_t kRegOutputEnable = 0x03U;
constexpr uint8_t kRegClk0Ctrl = 0x10U;
constexpr uint8_t kRegClk1Ctrl = 0x11U;
constexpr uint8_t kRegPllReset = 0xB1U;
constexpr uint8_t kRegXtalLoad = 0xB7U;
constexpr uint8_t kRegMaxDump = 0xBFU;
constexpr uint8_t kRegMsnaBase = 0x1AU;
constexpr uint8_t kRegMsnbBase = 0x22U;
constexpr uint8_t kRegMs0Base = 0x2AU;
constexpr uint8_t kRegMs1Base = 0x32U;

constexpr uint8_t kRegClk0SrcPllB = 0x20U;
constexpr uint8_t kRegClk0MsInt = 0x40U;
constexpr uint8_t kClkPowerDownMask = 0x80U;
constexpr uint8_t kClkSrcMultiSynth = 0x0Cu;
constexpr uint8_t kClkDriveShift = 0u;
constexpr uint8_t kClkDriveMask = 0x03u;
constexpr uint8_t kClk1OeBit = 0x02U;
constexpr uint8_t kPllResetMask = 0xA0U;

constexpr uint8_t kStatusSysInitMask = 0x80U;
constexpr uint8_t kStatusLolBMask = 0x40U;
constexpr uint8_t kStatusLolAMask = 0x20U;
constexpr uint8_t kStatusLosXtalMask = 0x10U;
constexpr uint8_t kStatusRevMask = 0x03U;

constexpr uint32_t kMsStrideBytes = 8U;
constexpr uint32_t kP3FieldShift = 16U;
constexpr uint32_t kP3LowMask = 0x000FFFFFU;
constexpr uint32_t kP3HighMask = 0x000F0000U;
constexpr uint32_t kP2LowMask = 0x000FFFFFU;
constexpr uint32_t kDivBy4MagicP1 = 0U;
constexpr uint32_t kDivBy4MagicP2 = 0U;
constexpr uint32_t kDivBy4MagicP3 = 1U;
constexpr uint32_t kMsDiv4Bits = 0x0CU;
constexpr uint32_t kMsRDivShift = 4U;
constexpr uint32_t kMsRDivMask = 0x07U;

constexpr uint32_t kPllMinMult = 15U;
constexpr uint32_t kPllMaxMult = 90U;
constexpr uint32_t kMsMinMult = 8U;
constexpr uint32_t kMsMaxMult = 2048U;
constexpr uint8_t kMaxRDivExponent = 7U;
constexpr uint32_t kMinOutputHz = kMsMinHz >> kMaxRDivExponent;

constexpr uint8_t kNibbleMask = 0x0FU;
constexpr uint8_t kNibbleShift = 4U;

constexpr uint32_t kMsNum128Factor = 128U;
constexpr uint32_t kMsP1Offset = 512U;
constexpr uint32_t kMsFracDenom = 128U;
constexpr uint8_t kByteMask = 0xFFU;
constexpr uint8_t kP1HighMask = 0x03U;
constexpr uint8_t kRegShift8 = 8U;
constexpr uint8_t kRegShift16 = 16U;
constexpr uint8_t kAllClocksDisabledMask = 0xFFU;
constexpr size_t kSingleByte = 1U;

struct DecodedDivider {
  bool valid;
  bool divBy4;
  long double ratio;
  uint8_t rDivExp;
};

constexpr uint64_t computeRatio(uint64_t numerator, uint64_t denominator) {
  return numerator / denominator;
}

constexpr DividerParams computeDivider(uint64_t sourceHz, uint32_t targetHz, bool isMultiSynth) {
  DividerParams params{};
  uint32_t rDiv = 1U;
  uint8_t rCode = 0U;

  if (isMultiSynth) {
    while ((static_cast<uint64_t>(targetHz) * rDiv) < kMsMinHz && rCode < kMaxRDivExponent) {
      rDiv <<= 1U;
      ++rCode;
    }
    params.divBy4 = (targetHz >= kMsDivBy4ThresholdHz);
  }

  const uint64_t effectiveTarget = static_cast<uint64_t>(targetHz) * rDiv;
  uint32_t mult = static_cast<uint32_t>(computeRatio(sourceHz, effectiveTarget));

  const uint32_t minMult = isMultiSynth ? kMsMinMult : kPllMinMult;
  const uint32_t maxMult = isMultiSynth ? kMsMaxMult : kPllMaxMult;
  if (mult < minMult) {
    mult = minMult;
  }
  if (mult > maxMult) {
    mult = maxMult;
  }

  const uint64_t remainder = sourceHz - (static_cast<uint64_t>(mult) * effectiveTarget);
  uint64_t num = ((remainder * kPllFracDenom) + (effectiveTarget / 2U)) / effectiveTarget;
  if (num >= kPllFracDenom) {
    num = 0U;
    ++mult;
  }

  params.multInt = mult;
  params.num = static_cast<uint32_t>(num);
  params.denom = kPllFracDenom;
  params.rDivCode = rCode;
  params.integerMode = (params.num == 0U);
  return params;
}

uint8_t encodeDriveBits(DriveStrength drive) {
  const uint8_t code = static_cast<uint8_t>(static_cast<uint8_t>(drive) & kClkDriveMask);
  return static_cast<uint8_t>(code << kClkDriveShift);
}

DriveStrength decodeDrive(uint8_t clkCtrl) {
  const uint8_t code = static_cast<uint8_t>((clkCtrl >> kClkDriveShift) & kClkDriveMask);
  switch (code) {
    case 0U:
      return DriveStrength::ma2;
    case 1U:
      return DriveStrength::ma4;
    case 2U:
      return DriveStrength::ma6;
    case 3U:
      return DriveStrength::ma8;
    default:
      return DriveStrength::ma2;
  }
}

DecodedDivider decodeDividerRegs(const uint8_t regs[kMsParamBytes], bool isPll) {
  DecodedDivider out{};
  const uint32_t p3 = (static_cast<uint32_t>((regs[5] >> kNibbleShift) & kNibbleMask) << kRegShift16) |
                      (static_cast<uint32_t>(regs[0]) << kRegShift8) |
                      static_cast<uint32_t>(regs[1]);
  const uint32_t p1 = (static_cast<uint32_t>(regs[2] & kP1HighMask) << kRegShift16) |
                      (static_cast<uint32_t>(regs[3]) << kRegShift8) |
                      static_cast<uint32_t>(regs[4]);
  const uint32_t p2 = (static_cast<uint32_t>(regs[5] & kNibbleMask) << kRegShift16) |
                      (static_cast<uint32_t>(regs[6]) << kRegShift8) |
                      static_cast<uint32_t>(regs[7]);

  out.rDivExp = isPll ? 0U : static_cast<uint8_t>((regs[2] >> kMsRDivShift) & kMsRDivMask);
  out.divBy4 = (!isPll) && ((regs[2] & kMsDiv4Bits) == kMsDiv4Bits);

  if (out.divBy4) {
    out.valid = true;
    out.ratio = 4.0L;
    return out;
  }

  if (p3 == 0U) {
    return out;
  }

  const long double numerator = static_cast<long double>(p1) +
                                static_cast<long double>(kMsP1Offset) +
                                (static_cast<long double>(p2) / static_cast<long double>(p3));
  out.ratio = numerator / static_cast<long double>(kMsNum128Factor);
  out.valid = (out.ratio > 0.0L);
  return out;
}

uint64_t decodeClockHz(uint32_t xtalHz, const uint8_t msna[kMsParamBytes],
                       const uint8_t msnb[kMsParamBytes], const uint8_t ms1[kMsParamBytes],
                       uint8_t clk1Ctrl) {
  const bool usesPllB = (clk1Ctrl & kRegClk0SrcPllB) != 0U;
  const DecodedDivider pll = decodeDividerRegs(usesPllB ? msnb : msna, true);
  const DecodedDivider ms = decodeDividerRegs(ms1, false);
  if (!pll.valid || !ms.valid) {
    return 0ULL;
  }

  const long double vcoHz = static_cast<long double>(xtalHz) * pll.ratio;
  const long double outHz = ms.divBy4
      ? (vcoHz / 4.0L)
      : ((vcoHz / ms.ratio) / static_cast<long double>(1ULL << ms.rDivExp));
  return static_cast<uint64_t>(outHz + 0.5L);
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

int Si5351Driver::readBurst(uint8_t startReg, uint8_t *data, size_t len) const {
  return i2c_write_read_dt(&busSpec, &startReg, kSingleByte, data, len);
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
    const uint64_t rem128 = (static_cast<uint64_t>(params.num) * kMsNum128Factor) % params.denom;
    p1 = (kMsNum128Factor * params.multInt) + static_cast<uint32_t>(num128) - kMsP1Offset;
    p2 = static_cast<uint32_t>(rem128);
  }

  const uint8_t rDivBits = static_cast<uint8_t>((params.rDivCode & kMsRDivMask) << kMsRDivShift);
  const uint8_t div4Bits = params.divBy4 ? static_cast<uint8_t>(kMsDiv4Bits) : 0U;

  uint8_t regs[kMsParamBytes] = {0};
  regs[0] = static_cast<uint8_t>((p3 >> kRegShift8) & kByteMask);
  regs[1] = static_cast<uint8_t>(p3 & kByteMask);
  regs[2] = static_cast<uint8_t>(rDivBits | div4Bits | ((p1 >> kRegShift16) & kP1HighMask));
  regs[3] = static_cast<uint8_t>((p1 >> kRegShift8) & kByteMask);
  regs[4] = static_cast<uint8_t>(p1 & kByteMask);
  regs[5] = static_cast<uint8_t>((((p3 >> kRegShift16) & kNibbleMask) << kNibbleShift) |
                                 ((p2 >> kRegShift16) & kNibbleMask));
  regs[6] = static_cast<uint8_t>((p2 >> kRegShift8) & kByteMask);
  regs[7] = static_cast<uint8_t>(p2 & kByteMask);

  return writeBurst(baseReg, regs, sizeof(regs));
}

int Si5351Driver::init() {
  if (!i2c_is_ready_dt(&busSpec)) {
    return -ENODEV;
  }

  uint8_t status = 0U;
  int err = readRegister(kRegDeviceStatus, status);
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
  if (freqHz < kMinOutputHz || freqHz > kMsMaxHz) {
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

  uint8_t ctrl = static_cast<uint8_t>(kClkSrcMultiSynth | encodeDriveBits(drive));
  if (pll == PllId::pllB) {
    ctrl = static_cast<uint8_t>(ctrl | kRegClk0SrcPllB);
  }
  if (params.integerMode) {
    ctrl = static_cast<uint8_t>(ctrl | kRegClk0MsInt);
  }

  return writeRegister(static_cast<uint8_t>(kRegClk0Ctrl + clkIdx), ctrl);
}

int Si5351Driver::setClockEnabled(ClockId clk, bool enabled) {
  const uint8_t clkIdx = static_cast<uint8_t>(clk);
  const uint8_t bit = static_cast<uint8_t>(1U << clkIdx);
  if (enabled) {
    outputEnableMask = static_cast<uint8_t>(outputEnableMask & ~bit);
  } else {
    outputEnableMask = static_cast<uint8_t>(outputEnableMask | bit);
  }

  int err = writeRegister(kRegOutputEnable, outputEnableMask);
  if (err < 0) {
    return err;
  }

  const uint8_t ctrlReg = static_cast<uint8_t>(kRegClk0Ctrl + clkIdx);
  uint8_t ctrl = 0U;
  err = readRegister(ctrlReg, ctrl);
  if (err < 0) {
    return err;
  }
  ctrl = enabled ? static_cast<uint8_t>(ctrl & ~kClkPowerDownMask)
                 : static_cast<uint8_t>(ctrl | kClkPowerDownMask);
  return writeRegister(ctrlReg, ctrl);
}

int Si5351Driver::setClockDrive(ClockId clk, DriveStrength drive) {
  const uint8_t clkIdx = static_cast<uint8_t>(clk);
  const uint8_t ctrlReg = static_cast<uint8_t>(kRegClk0Ctrl + clkIdx);
  uint8_t ctrl = 0U;
  const int err = readRegister(ctrlReg, ctrl);
  if (err < 0) {
    return err;
  }

  ctrl = static_cast<uint8_t>(
      (ctrl & ~(kClkDriveMask << kClkDriveShift)) | encodeDriveBits(drive));
  return writeRegister(ctrlReg, ctrl);
}

int Si5351Driver::setXtalFrequency(uint32_t xtalHz) {
  config.xtalHz = xtalHz;
  return softResetPlls();
}

uint32_t Si5351Driver::getXtalFrequency() const {
  return config.xtalHz;
}

int Si5351Driver::softResetPlls() {
  return writeRegister(kRegPllReset, kPllResetMask);
}

int Si5351Driver::readRegister(uint8_t reg, uint8_t &value) const {
  return readBurst(reg, &value, kSingleByte);
}

int Si5351Driver::writeRegisterDirect(uint8_t reg, uint8_t value) {
  return writeRegister(reg, value);
}

int Si5351Driver::dumpRegisters(RegisterEntry *entries, size_t capacity, size_t &count) const {
  if (entries == nullptr) {
    return -EINVAL;
  }

  const size_t totalRegs = static_cast<size_t>(kRegMaxDump) + 1U;
  const size_t toRead = (capacity < totalRegs) ? capacity : totalRegs;
  uint8_t raw[kRegMaxDump + 1U] = {0};
  const int err = readBurst(kRegDeviceStatus, raw, toRead);
  if (err < 0) {
    return err;
  }

  for (size_t i = 0; i < toRead; ++i) {
    entries[i].address = static_cast<uint8_t>(i);
    entries[i].value = raw[i];
  }
  count = toRead;
  return 0;
}

int Si5351Driver::queryStatus(ChipStatus &statusOut) const {
  uint8_t devStatus = 0U;
  uint8_t oe = 0U;
  uint8_t clk1Ctrl = 0U;
  uint8_t xtalLoad = 0U;
  uint8_t msna[kMsParamBytes] = {0};
  uint8_t msnb[kMsParamBytes] = {0};
  uint8_t ms1[kMsParamBytes] = {0};

  int err = readRegister(kRegDeviceStatus, devStatus);
  if (err == 0) {
    err = readRegister(kRegOutputEnable, oe);
  }
  if (err == 0) {
    err = readRegister(kRegClk1Ctrl, clk1Ctrl);
  }
  if (err == 0) {
    err = readRegister(kRegXtalLoad, xtalLoad);
  }
  if (err == 0) {
    err = readBurst(kRegMsnaBase, msna, sizeof(msna));
  }
  if (err == 0) {
    err = readBurst(kRegMsnbBase, msnb, sizeof(msnb));
  }
  if (err == 0) {
    err = readBurst(kRegMs1Base, ms1, sizeof(ms1));
  }
  if (err < 0) {
    return err;
  }

  (void)kRegInterruptStatus;
  statusOut.revisionCode = static_cast<uint8_t>(devStatus & kStatusRevMask);
  statusOut.statusRaw = devStatus;
  statusOut.outputEnableRaw = oe;
  statusOut.xtalLoadRaw = xtalLoad;
  statusOut.xtalHz = calibratedXtalHz();
  statusOut.sysInitBusy = (devStatus & kStatusSysInitMask) != 0U;
  statusOut.xtalLoss = (devStatus & kStatusLosXtalMask) != 0U;
  statusOut.pllALocked = (devStatus & kStatusLolAMask) == 0U;
  statusOut.pllBLocked = (devStatus & kStatusLolBMask) == 0U;

  statusOut.clk1.controlRaw = clk1Ctrl;
  statusOut.clk1.usesPllB = (clk1Ctrl & kRegClk0SrcPllB) != 0U;
  statusOut.clk1.drive = decodeDrive(clk1Ctrl);
  statusOut.clk1.enabled = ((oe & kClk1OeBit) == 0U) && ((clk1Ctrl & kClkPowerDownMask) == 0U);
  statusOut.clk1.frequencyHz = decodeClockHz(config.xtalHz, msna, msnb, ms1, clk1Ctrl);
  return 0;
}

}  // namespace si5351
