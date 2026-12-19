#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "si5351Driver.hpp"
#include "shellcmds.hpp"
#include "utilities.hpp"

namespace shellcmds {

UiChangeCallback gUiChangeCb = nullptr;

void notifyUiChanged() {
  if (gUiChangeCb != nullptr) {
    gUiChangeCb();
  }
}

void registerUiChangeCallback(UiChangeCallback cb) {
  const Si5351LockGuard lock;
  gUiChangeCb = cb;
}
}


namespace {

constexpr uint32_t kDefaultXtalHz = 25000000U;
constexpr size_t kDumpCols = 16U;
constexpr size_t kDumpLineLen = 96U;

si5351::Si5351Driver *gDriver = nullptr;
K_MUTEX_DEFINE(gSi5351Lock);

int parseU32(const char *text, uint32_t &outValue) {
  if (text == nullptr || text[0] == '\0') {
    return -EINVAL;
  }
  char *endPtr = nullptr;
  errno = 0;
  const unsigned long long parsed = std::strtoull(text, &endPtr, 0);
  if (errno != 0 || endPtr == text || *endPtr != '\0' || parsed > UINT32_MAX) {
    return -EINVAL;
  }
  outValue = static_cast<uint32_t>(parsed);
  return 0;
}

int parseU8(const char *text, uint8_t &outValue) {
  uint32_t tmp = 0U;
  const int err = parseU32(text, tmp);
  if (err < 0 || tmp > UINT8_MAX) {
    return -EINVAL;
  }
  outValue = static_cast<uint8_t>(tmp);
  return 0;
}

const char *driveLabel(si5351::DriveStrength drive) {
  switch (drive) {
    case si5351::DriveStrength::ma2: return "2 mA";
    case si5351::DriveStrength::ma4: return "4 mA";
    case si5351::DriveStrength::ma6: return "6 mA";
    case si5351::DriveStrength::ma8: return "8 mA";
    default: return "unknown";
  }
}

int cmdDrive(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  uint32_t ma = 0U;
  si5351::DriveStrength drive = si5351::DriveStrength::ma2;
  if (parseU32(argv[1], ma) < 0) {
    shell_error(sh, "Invalid drive strength");
    return -EINVAL;
  }
  switch (ma) {
    case 2U: drive = si5351::DriveStrength::ma2; break;
    case 4U: drive = si5351::DriveStrength::ma4; break;
    case 6U: drive = si5351::DriveStrength::ma6; break;
    case 8U: drive = si5351::DriveStrength::ma8; break;
    default:
      shell_error(sh, "Drive strength must be 2, 4, 6, or 8 (mA)");
      return -EINVAL;
  }

  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->setClockDrive(si5351::ClockId::clk1, drive);
  if (err < 0) {
    shell_error(sh, "CLK1 drive update failed (%d)", err);
    return err;
  }
  shell_print(sh, "CLK1 drive set to %s", driveLabel(drive));
  return 0;
}

int cmdClk1Enable(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  bool enable = false;
  if (std::strcmp(argv[1], "on") == 0 || std::strcmp(argv[1], "1") == 0) {
    enable = true;
  } else if (std::strcmp(argv[1], "off") == 0 || std::strcmp(argv[1], "0") == 0) {
    enable = false;
  } else {
    shell_error(sh, "Use: on|off|1|0");
    return -EINVAL;
  }

  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->setClockEnabled(si5351::ClockId::clk1, enable);
  if (err < 0) {
    shell_error(sh, "CLK1 enable failed (%d)", err);
    return err;
  }
  shellcmds::notifyUiChanged();
  shell_print(sh, "CLK1 %s", enable ? "enabled" : "disabled");
  return 0;
}

int cmdClk1Freq(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  uint32_t freqHz = 0U;
  if (parseU32(argv[1], freqHz) < 0) {
    shell_error(sh, "Invalid frequency in Hz");
    return -EINVAL;
  }

  si5351::ChipStatus status{};
  const shellcmds::Si5351LockGuard lock;
  int err = gDriver->queryStatus(status);
  if (err == 0) {
    const si5351::PllId pll = status.clk1.usesPllB ? si5351::PllId::pllB : si5351::PllId::pllA;
    err = gDriver->setClockFrequency(si5351::ClockId::clk1, pll, freqHz, status.clk1.drive);
  }
  if (err == 0) {
    err = gDriver->softResetPlls();
  }
  if (err < 0) {
    shell_error(sh, "CLK1 frequency set failed (%d)", err);
    return err;
  }
  shellcmds::notifyUiChanged();
  shell_print(sh, "CLK1 set to %u Hz", freqHz);
  return 0;
}

int cmdXtal(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  uint32_t xtalHz = 0U;
  if (parseU32(argv[1], xtalHz) < 0 || xtalHz == 0U) {
    shell_error(sh, "Invalid XTAL/DDS reference frequency in Hz");
    return -EINVAL;
  }

  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->setXtalFrequency(xtalHz);
  if (err < 0) {
    shell_error(sh, "XTAL update failed (%d)", err);
    return err;
  }
  shellcmds::notifyUiChanged();
  shell_print(sh, "Reference clock set to %u Hz", xtalHz);
  return 0;
}

int cmdRegSet(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  uint8_t reg = 0U;
  uint8_t value = 0U;
  if (parseU8(argv[1], reg) < 0 || parseU8(argv[2], value) < 0) {
    shell_error(sh, "Usage: si5351 reg set <reg> <val>");
    return -EINVAL;
  }

  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->writeRegisterDirect(reg, value);
  if (err < 0) {
    shell_error(sh, "Reg write 0x%02x failed (%d)", reg, err);
    return err;
  }
  shell_print(sh, "0x%02x <= 0x%02x", reg, value);
  shellcmds::notifyUiChanged();
  return 0;
}

int cmdRegGet(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  uint8_t reg = 0U;
  if (parseU8(argv[1], reg) < 0) {
    shell_error(sh, "Usage: si5351 reg get <reg>");
    return -EINVAL;
  }

  uint8_t value = 0U;
  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->readRegister(reg, value);
  if (err < 0) {
    shell_error(sh, "Reg read 0x%02x failed (%d)", reg, err);
    return err;
  }
  shell_print(sh, "0x%02x == 0x%02x (%u)", reg, value, value);
  return 0;
}

int cmdRegDump(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  si5351::RegisterEntry entries[si5351::Si5351Driver::kMaxRegisterDump]{};
  size_t count = 0U;
  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->dumpRegisters(entries, si5351::Si5351Driver::kMaxRegisterDump, count);
  if (err < 0) {
    shell_error(sh, "Register dump failed (%d)", err);
    return err;
  }

  for (size_t base = 0U; base < count; base += kDumpCols) {
    char line[kDumpLineLen] = {0};
    int pos = std::snprintf(line, sizeof(line), "%02x:", entries[base].address);
    for (size_t col = 0U; col < kDumpCols && (base + col) < count; ++col) {
      pos += std::snprintf(line + pos, sizeof(line) - static_cast<size_t>(pos),
                           " %02x", entries[base + col].value);
    }
    shell_print(sh, "%s", line);
  }
  return 0;
}

int cmdStatus(const shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  ARG_UNUSED(argv);
  if (gDriver == nullptr) {
    shell_error(sh, "Si5351 driver not registered");
    return -ENODEV;
  }

  si5351::ChipStatus status{};
  const shellcmds::Si5351LockGuard lock;
  const int err = gDriver->queryStatus(status);
  if (err < 0) {
    shell_error(sh, "Status query failed (%d)", err);
    return err;
  }

  shell_print(sh, "Chip rev code : 0x%02x (status=0x%02x)", status.revisionCode, status.statusRaw);
  shell_print(sh, "SYS_INIT      : %s", status.sysInitBusy ? "BUSY" : "READY");
  shell_print(sh, "LOS_XTAL      : %s", status.xtalLoss ? "LOSS" : "OK");
  shell_print(sh, "PLLA lock     : %s", status.pllALocked ? "LOCKED" : "UNLOCKED");
  shell_print(sh, "PLLB lock     : %s", status.pllBLocked ? "LOCKED" : "UNLOCKED");
  shell_print(sh, "Ref/DDS XTAL  : %u Hz (load=0x%02x)", status.xtalHz, status.xtalLoadRaw);
  shell_print(sh, "CLK1 state    : %s (OE=0x%02x, CTRL=0x%02x)",
              status.clk1.enabled ? "ON" : "OFF", status.outputEnableRaw, status.clk1.controlRaw);
  shell_print(sh, "CLK1 drive    : %s", driveLabel(status.clk1.drive));
  shell_print(sh, "CLK1 src PLL  : %s", status.clk1.usesPllB ? "PLLB" : "PLLA");
  char buf[100] = {0};
  utilities::formatPrettyHz(status.clk1.frequencyHz, buf, sizeof(buf));
  shell_print(sh, "CLK1 freq     : %s Hz", buf);
  return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
    subRegCmds,
    SHELL_CMD_ARG(set, NULL, "Set register: <reg> <val>", cmdRegSet, 3, 0),
    SHELL_CMD_ARG(get, NULL, "Get register: <reg>", cmdRegGet, 2, 0),
    SHELL_CMD_ARG(dump, NULL, "Dump chip registers", cmdRegDump, 1, 0),
    SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
    subSi5351Cmds,
    SHELL_CMD_ARG(drive, NULL, "Set CLK1 drive mA (2|4|6|8)", cmdDrive, 2, 0),
    SHELL_CMD_ARG(enable, NULL, "Set CLK1 on|off", cmdClk1Enable, 2, 0),
    SHELL_CMD_ARG(freq, NULL, "Set CLK1 frequency in Hz", cmdClk1Freq, 2, 0),
    SHELL_CMD_ARG(xtal, NULL, "Set DDS/XTAL clock Hz (default 25000000)", cmdXtal, 2, 0),
    SHELL_CMD_ARG(status, NULL, "Query live Si5351 status & CLK1 config", cmdStatus, 1, 0),
    SHELL_CMD(reg, &subRegCmds, "Register read/write/dump commands", NULL),
    SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(dds, &subSi5351Cmds, "Si5351 control commands", NULL);

}  // namespace

namespace shellcmds {

k_mutex *getSi5351Mutex() { return &gSi5351Lock; }

Si5351LockGuard::Si5351LockGuard() : mutexPtr(&gSi5351Lock) {
  k_mutex_lock(mutexPtr, K_FOREVER);
}

Si5351LockGuard::~Si5351LockGuard() {
  k_mutex_unlock(mutexPtr);
}

void registerSi5351ShellDriver(si5351::Si5351Driver &driver) {
  const Si5351LockGuard lock;
  gDriver = &driver;
  if (gDriver->getXtalFrequency() == 0U) {
    gDriver->setXtalFrequency(kDefaultXtalHz);
  }
}

}  // namespace shellcmds
