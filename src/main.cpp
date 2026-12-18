extern "C" {
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <lvgl.h>
}

#include <cstdint>

#include "si5351Driver.hpp"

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

extern "C" int main(void) {
  uint8_t devStatus = 0;

  initBacklight(backlightSpec);

  if (!device_is_ready(displayDev)) {
    return -ENODEV;
  }

  const int i2cStatus = probeI2cDevice(si5351Spec, si5351RegDeviceStatus, devStatus);

  si5351::Si5351Driver synth(si5351Spec, kDefaultSi5351Config);
  const int synthInitErr = synth.init();
  if (synthInitErr == 0) {
      synth.setClockFrequency(si5351::ClockId::clk0, si5351::PllId::pllA,
                              defaultDisplayFreqHz, si5351::DriveStrength::ma8);
      synth.setClockEnabled(si5351::ClockId::clk0, true);
  }

  buildInitialUi(defaultDisplayFreqHz, i2cStatus);
  display_blanking_off(displayDev);

  while (1) {
    lv_timer_handler();
    k_msleep(uiRefreshPeriodMs);
  }

  return 0;
}
