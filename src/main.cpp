extern "C" {
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <lvgl.h>
}

#include <cstdint>
#include <zephyr/logging/log.h>

#include "si5351Driver.hpp"

LOG_MODULE_REGISTER(si5351cyd, LOG_LEVEL_INF);


namespace {
constexpr si5351::DriverConfig kDefaultSi5351Config{
  .xtalHz = 25000000U,
  .ppmCorrection = 0,
  .defaultDrive = si5351::DriveStrength::ma8,
};
}  // namespace


namespace {

template <typename T>
constexpr T kHzPerMegaHz = static_cast<T>(1000000);

template <typename T>
constexpr T kHzPerKiloHz = static_cast<T>(1000);

constexpr uint8_t si5351RegDeviceStatus = 0x00;
constexpr uint32_t uiRefreshPeriodMs = 50;
constexpr uint32_t defaultDisplayFreqHz = 7074000;
constexpr size_t nInitBytes = 1;
constexpr size_t i2cProbeCount = 1;

static const gpio_dt_spec backlightSpec =
  GPIO_DT_SPEC_GET(DT_PATH(leds, backlight), gpios);
const i2c_dt_spec si5351Spec =
  I2C_DT_SPEC_GET(DT_NODELABEL(si5351));
const device *const displayDev =
  DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

struct FrequencyParts {
  uint32_t mhz;
  uint32_t khz;
  uint32_t hz;
};

constexpr FrequencyParts splitFrequency(uint32_t freqHz) {
  const uint32_t mhz = freqHz / kHzPerMegaHz<uint32_t>;
  const uint32_t remMhz = freqHz % kHzPerMegaHz<uint32_t>;
  const uint32_t khz = remMhz / kHzPerKiloHz<uint32_t>;
  const uint32_t hz = remMhz % kHzPerKiloHz<uint32_t>;
  return FrequencyParts{mhz, khz, hz};
}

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
  return i2c_write_read_dt(&spec, &statusReg, nInitBytes, &statusOut, i2cProbeCount);
}

void buildInitialUi(uint32_t freqHz, int i2cStatus) {
  const FrequencyParts parts = splitFrequency(freqHz);
  char freqBuf[32] = {0};
  char statusBuf[32] = {0};

  snprintk(freqBuf, sizeof(freqBuf), "%u.%03u.%03u MHz",
           parts.mhz, parts.khz, parts.hz);

  if (i2cStatus == 0) {
    snprintk(statusBuf, sizeof(statusBuf), "Si5351: OK");
  } else {
    snprintk(statusBuf, sizeof(statusBuf), "Si5351: ERR (%d)", i2cStatus);
  }

  lv_obj_t *screen = lv_screen_active();
  lv_obj_t *freqLabel = lv_label_create(screen);
  lv_obj_t *statusLabel = lv_label_create(screen);

  lv_label_set_text(freqLabel, freqBuf);
  lv_obj_set_style_text_font(freqLabel, &lv_font_montserrat_14, 0);
  lv_obj_align(freqLabel, LV_ALIGN_CENTER, 0, -16);

  lv_label_set_text(statusLabel, statusBuf);
  lv_obj_set_style_text_font(statusLabel, &lv_font_montserrat_14, 0);
  lv_obj_align(statusLabel, LV_ALIGN_CENTER, 0, 24);
}

}  // namespace


namespace {

constexpr uint8_t kI2cSdaPin = 27U;
constexpr uint8_t kI2cSclPin = 22U;
constexpr uint8_t kI2cScanMinAddr = 0x08U;
constexpr uint8_t kI2cScanMaxAddr = 0x77U;
constexpr int kBusRecoveryPulses = 9;
constexpr uint32_t kBusRecoveryHalfPeriodUs = 5U;

const device *const gpio0Dev = DEVICE_DT_GET(DT_NODELABEL(gpio0));
const device *const i2c0Dev = DEVICE_DT_GET(DT_NODELABEL(i2c0));

int recoverI2cBus() {
  if (!device_is_ready(gpio0Dev)) {
    return -ENODEV;
  }

  // Release SDA and SCL as open-drain outputs high, then clock out any stuck slave frame.
  int err = gpio_pin_configure(gpio0Dev, kI2cSclPin,
                               GPIO_OUTPUT_HIGH | GPIO_OPEN_DRAIN);
  if (err < 0) {
    return err;
  }
  err = gpio_pin_configure(gpio0Dev, kI2cSdaPin,
                           GPIO_OUTPUT_HIGH | GPIO_OPEN_DRAIN);
  if (err < 0) {
    return err;
  }
  k_busy_wait(kBusRecoveryHalfPeriodUs);

  for (int pulse = 0; pulse < kBusRecoveryPulses; ++pulse) {
    if (gpio_pin_get(gpio0Dev, kI2cSdaPin) == 1) {
      break;
    }
    gpio_pin_set(gpio0Dev, kI2cSclPin, 0);
    k_busy_wait(kBusRecoveryHalfPeriodUs);
    gpio_pin_set(gpio0Dev, kI2cSclPin, 1);
    k_busy_wait(kBusRecoveryHalfPeriodUs);
  }

  // Synthesize a manual STOP condition: SDA low while SCL high, then release SCL then SDA.
  gpio_pin_set(gpio0Dev, kI2cSdaPin, 0);
  k_busy_wait(kBusRecoveryHalfPeriodUs);
  gpio_pin_set(gpio0Dev, kI2cSclPin, 1);
  k_busy_wait(kBusRecoveryHalfPeriodUs);
  gpio_pin_set(gpio0Dev, kI2cSdaPin, 1);
  k_busy_wait(kBusRecoveryHalfPeriodUs);

  // Return both lines to input/open-drain idle before re-applying i2c0 pinctrl.
  gpio_pin_configure(gpio0Dev, kI2cSclPin, GPIO_INPUT | GPIO_PULL_UP);
  gpio_pin_configure(gpio0Dev, kI2cSdaPin, GPIO_INPUT | GPIO_PULL_UP);

  if (device_is_ready(i2c0Dev)) {
    err = i2c_recover_bus(i2c0Dev);
    if (err < 0 && err != -ENOSYS && err != -ENOTSUP) {
      return err;
    }
  }

  return 0;
}

void scanI2cBus() {
  if (!device_is_ready(i2c0Dev)) {
    LOG_WRN("i2c0 not ready for scan");
    return;
  }

  int foundCount = 0;
  for (uint8_t addr = kI2cScanMinAddr; addr <= kI2cScanMaxAddr; ++addr) {
    uint8_t dummy = 0U;
    if (i2c_read(i2c0Dev, &dummy, 0U, addr) == 0) {
      LOG_INF("I2C ACK at 0x%02x", addr);
      ++foundCount;
    }
  }
  LOG_INF("I2C scan complete: %d device(s)", foundCount);
}

}  // namespace


extern "C" int main(void) {
  uint8_t devStatus = 0;

  LOG_INF("Starting CYD Si5351 DDS");
  const int blErr = initBacklight(backlightSpec);
  LOG_INF("Backlight init: %d", blErr);

  if (!device_is_ready(displayDev)) {
    LOG_ERR("Display device not ready");
    return -ENODEV;
  }

  LOG_INF("Display ready");

  const int recErr = recoverI2cBus();
  LOG_INF("I2C bus recovery: %d", recErr);
  scanI2cBus();

  const int i2cStatus = probeI2cDevice(si5351Spec, si5351RegDeviceStatus, devStatus);
  LOG_INF("Si5351 probe: %d (status=0x%02x)", i2cStatus, devStatus);

  si5351::Si5351Driver synth(si5351Spec, kDefaultSi5351Config);
  const int synthInitErr = synth.init();
  if (synthInitErr == 0) {
      synth.setClockFrequency(si5351::ClockId::clk0, si5351::PllId::pllA,
                              defaultDisplayFreqHz, si5351::DriveStrength::ma8);
      synth.setClockEnabled(si5351::ClockId::clk0, true);
  }

  buildInitialUi(defaultDisplayFreqHz, i2cStatus);
  display_blanking_off(displayDev);

  LOG_INF("Entering LVGL loop");

  while (1) {
    lv_timer_handler();
    k_msleep(uiRefreshPeriodMs);
  }

  return 0;
}
