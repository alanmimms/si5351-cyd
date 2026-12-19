#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <cstdint>

#include "shellcmds.hpp"
#include "si5351Driver.hpp"
#include "ui.hpp"

LOG_MODULE_REGISTER(si5351cyd, LOG_LEVEL_INF);

namespace {

constexpr si5351::DriverConfig kDefaultSi5351Config{
  .xtalHz = 25000000u,
  .ppmCorrection = 0,
  .defaultDrive = si5351::DriveStrength::ma8,
};

constexpr uint8_t kSi5351RegDeviceStatus = 0x00u;
constexpr uint32_t kUiRefreshPeriodMs = 50u;
constexpr uint32_t kDefaultDisplayFreqHz = 7074000u;
constexpr size_t kInitBytes = 1u;
constexpr size_t kI2cProbeCount = 1u;

constexpr uint8_t kI2cSdaPin = 27u;
constexpr uint8_t kI2cSclPin = 22u;
constexpr uint8_t kI2cScanMinAddr = 0x08u;
constexpr uint8_t kI2cScanMaxAddr = 0x77u;
constexpr int kBusRecoveryPulses = 9;
constexpr uint32_t kBusRecoveryHalfPeriodUs = 5u;

const gpio_dt_spec kBacklightSpec =
    GPIO_DT_SPEC_GET(DT_PATH(leds, backlight), gpios);
const i2c_dt_spec kSi5351Spec =
    I2C_DT_SPEC_GET(DT_NODELABEL(si5351));
const device *const kDisplayDev =
    DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
const device *const kGpio0Dev =
    DEVICE_DT_GET(DT_NODELABEL(gpio0));
const device *const kI2c0Dev =
    DEVICE_DT_GET(DT_NODELABEL(i2c0));

int initBacklight(const gpio_dt_spec &spec) {
  if (!gpio_is_ready_dt(&spec)) {
    return -ENODEV;
  }
  return gpio_pin_configure_dt(&spec, GPIO_OUTPUT_ACTIVE);
}

int probeI2cDevice(const i2c_dt_spec &spec, uint8_t statusReg, uint8_t &statusOut) {
  if (!i2c_is_ready_dt(&spec)) {
    return -ENODEV;
  }
  return i2c_write_read_dt(&spec, &statusReg, kInitBytes, &statusOut, kI2cProbeCount);
}

int recoverI2cBus() {
  if (!device_is_ready(kGpio0Dev)) {
    return -ENODEV;
  }

  int err = gpio_pin_configure(kGpio0Dev, kI2cSclPin,
                               GPIO_OUTPUT_HIGH | GPIO_OPEN_DRAIN);
  if (err < 0) {
    return err;
  }
  err = gpio_pin_configure(kGpio0Dev, kI2cSdaPin,
                           GPIO_OUTPUT_HIGH | GPIO_OPEN_DRAIN);
  if (err < 0) {
    return err;
  }
  k_busy_wait(kBusRecoveryHalfPeriodUs);

  for (int pulse = 0; pulse < kBusRecoveryPulses; ++pulse) {
    if (gpio_pin_get(kGpio0Dev, kI2cSdaPin) == 1) {
      break;
    }
    gpio_pin_set(kGpio0Dev, kI2cSclPin, 0);
    k_busy_wait(kBusRecoveryHalfPeriodUs);
    gpio_pin_set(kGpio0Dev, kI2cSclPin, 1);
    k_busy_wait(kBusRecoveryHalfPeriodUs);
  }

  gpio_pin_set(kGpio0Dev, kI2cSdaPin, 0);
  k_busy_wait(kBusRecoveryHalfPeriodUs);
  gpio_pin_set(kGpio0Dev, kI2cSclPin, 1);
  k_busy_wait(kBusRecoveryHalfPeriodUs);
  gpio_pin_set(kGpio0Dev, kI2cSdaPin, 1);
  k_busy_wait(kBusRecoveryHalfPeriodUs);

  gpio_pin_configure(kGpio0Dev, kI2cSclPin, GPIO_INPUT | GPIO_PULL_UP);
  gpio_pin_configure(kGpio0Dev, kI2cSdaPin, GPIO_INPUT | GPIO_PULL_UP);

  if (device_is_ready(kI2c0Dev)) {
    err = i2c_recover_bus(kI2c0Dev);
    if (err < 0 && err != -ENOSYS && err != -ENOTSUP) {
      return err;
    }
  }

  return 0;
}

void scanI2cBus() {
  if (!device_is_ready(kI2c0Dev)) {
    LOG_WRN("i2c0 not ready for scan");
    return;
  }

  int foundCount = 0;
  for (uint8_t addr = kI2cScanMinAddr; addr <= kI2cScanMaxAddr; ++addr) {
    uint8_t dummy = 0u;
    if (i2c_read(kI2c0Dev, &dummy, 0u, addr) == 0) {
      LOG_INF("I2C ACK at 0x%02x", addr);
      ++foundCount;
    }
  }
  LOG_INF("I2C scan complete: %d device(s)", foundCount);
}

}  // namespace

extern "C" int main(void) {
  uint8_t devStatus = 0u;

  LOG_INF("Starting CYD Si5351 DDS");
  const int blErr = initBacklight(kBacklightSpec);
  LOG_INF("Backlight init: %d", blErr);

  if (!device_is_ready(kDisplayDev)) {
    LOG_ERR("Display device not ready");
    return -ENODEV;
  }
  LOG_INF("Display ready");

  const int recErr = recoverI2cBus();
  LOG_INF("I2C bus recovery: %d", recErr);
  scanI2cBus();

  const int i2cStatus = probeI2cDevice(kSi5351Spec, kSi5351RegDeviceStatus, devStatus);
  LOG_INF("Si5351 probe: %d (status=0x%02x)", i2cStatus, devStatus);

  static si5351::Si5351Driver synth(kSi5351Spec, kDefaultSi5351Config);
  const int synthInitErr = synth.init();
  LOG_INF("Si5351 init: %d", synthInitErr);

  shellcmds::registerSi5351ShellDriver(synth);
  shellcmds::registerUiChangeCallback(ui::notifyHardwareChanged);

  ui::init(synth, kDefaultDisplayFreqHz, synthInitErr == 0);

  display_blanking_off(kDisplayDev);
  LOG_INF("Entering LVGL loop");

  while (true) {
    ui::tick();
    k_msleep(kUiRefreshPeriodMs);
  }

  return 0;
}
