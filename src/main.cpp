extern "C" {
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <stdlib.h>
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

    constexpr uint8_t si5351RegDeviceStatus = 0x00U;
    constexpr uint32_t uiRefreshPeriodMs = 50U;
    constexpr uint32_t defaultDisplayFreqHz = 7074000U;
    constexpr size_t nInitBytes = 1U;
    constexpr size_t i2cProbeCount = 1U;

    constexpr int kDigitColumns = 8;
    constexpr uint32_t kMinFreqHz = 500000U;
    constexpr uint32_t kMaxFreqHz = 200000000U;
    constexpr uint32_t kStepWeightsHz[kDigitColumns] = {
        10000000U, 1000000U, 100000U, 10000U, 1000U, 100U, 10U, 1U
    };
    constexpr int kColWidthPx = 40;
    constexpr int kTopBarHeightPx = 36;
    constexpr int kStatusBarHeightPx = 24;

    constexpr uint8_t kI2cSdaPin = 27U;
    constexpr uint8_t kI2cSclPin = 22U;
    constexpr uint8_t kI2cScanMinAddr = 0x08U;
    constexpr uint8_t kI2cScanMaxAddr = 0x77U;
    constexpr int kBusRecoveryPulses = 9;
    constexpr uint32_t kBusRecoveryHalfPeriodUs = 5U;

    const gpio_dt_spec backlightSpec =
        GPIO_DT_SPEC_GET(DT_PATH(leds, backlight), gpios);
    const i2c_dt_spec si5351Spec =
        I2C_DT_SPEC_GET(DT_NODELABEL(si5351));
    const device *const displayDev =
        DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
    const device *const gpio0Dev =
        DEVICE_DT_GET(DT_NODELABEL(gpio0));
    const device *const i2c0Dev =
        DEVICE_DT_GET(DT_NODELABEL(i2c0));

    struct UiContext {
        si5351::Si5351Driver *synth;
        uint32_t freqHz;
        bool i2cOk;
        lv_obj_t *freqTa;
        lv_obj_t *keyboard;
        lv_obj_t *gridPanel;
        lv_obj_t *digitLabels[kDigitColumns];
        lv_obj_t *statusLabel;
    };

    struct ColAction {
        UiContext *ctx;
        int col;
    };

    ColAction colActions[kDigitColumns] = {};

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

    int recoverI2cBus() {
        if (!device_is_ready(gpio0Dev)) {
            return -ENODEV;
        }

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

        gpio_pin_set(gpio0Dev, kI2cSdaPin, 0);
        k_busy_wait(kBusRecoveryHalfPeriodUs);
        gpio_pin_set(gpio0Dev, kI2cSclPin, 1);
        k_busy_wait(kBusRecoveryHalfPeriodUs);
        gpio_pin_set(gpio0Dev, kI2cSdaPin, 1);
        k_busy_wait(kBusRecoveryHalfPeriodUs);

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

    uint32_t clampFreqHz(uint64_t candidate) {
        if (candidate < kMinFreqHz) {
            return kMinFreqHz;
        }
        if (candidate > kMaxFreqHz) {
            return kMaxFreqHz;
        }
        return static_cast<uint32_t>(candidate);
    }

    uint32_t zeroLowerDigitsFrom(uint32_t freqHz, int colIndex) {
        if (colIndex < 0 || colIndex >= kDigitColumns) {
            return freqHz;
        }
        const uint32_t step = kStepWeightsHz[colIndex];
        return (freqHz / step) * step;
    }

    void applyFreqToHardwareAndUi(UiContext *ctx, uint64_t candidateHz) {
        ctx->freqHz = clampFreqHz(candidateHz);

        uint32_t rem = ctx->freqHz;
        for (int i = 0; i < kDigitColumns; ++i) {
            const uint32_t d = rem / kStepWeightsHz[i];
            rem %= kStepWeightsHz[i];
            if (ctx->digitLabels[i] != nullptr) {
                lv_label_set_text_fmt(ctx->digitLabels[i], "%u", d);
            }
        }

        if (ctx->freqTa != nullptr) {
            char textBuf[16] = {0};
            snprintk(textBuf, sizeof(textBuf), "%u", ctx->freqHz);
            lv_textarea_set_text(ctx->freqTa, textBuf);
        }

        if (ctx->synth != nullptr && ctx->i2cOk) {
            const int err = ctx->synth->setClockFrequency(
                                                          si5351::ClockId::clk1, si5351::PllId::pllB, ctx->freqHz,
                                                          si5351::DriveStrength::ma8);
            ctx->synth->setClockEnabled(si5351::ClockId::clk1, true);

            if (ctx->statusLabel != nullptr) {

                if (err == 0) {
                    char buf[100] = {0};
                    bool haveDigits = false;
                    // 0123456789a
                    // 100,000,000
                    uint32_t divisor = 100*1000*1000;

                    for (int k=0; divisor;) {
                        unsigned digit = ctx->freqHz / divisor % 10;


                        if (digit || k == 10) {
                            haveDigits = true;
                            buf[k++] = '0' + digit;
                        } else {
                            buf[k++] = haveDigits ? '0' : ' ';
                        }

                        if (k % 4 == 3 && k < 11) buf[k++] = haveDigits ? ',' : ' ';

                        divisor /= 10;
                        buf[k] = 0;
                    }

                    lv_label_set_text(ctx->statusLabel, buf);
                } else {
                    lv_label_set_text_fmt(ctx->statusLabel, "CLK1 ERR %d", err);
                }
            }
        } else if (ctx->statusLabel != nullptr) {
            lv_label_set_text(ctx->statusLabel, "CLK1 ERR unk");
        }
    }

    void onStepUpEvent(lv_event_t *e) {
        ColAction *action = static_cast<ColAction *>(lv_event_get_user_data(e));
        if (action == nullptr || action->ctx == nullptr) {
            return;
        }
        applyFreqToHardwareAndUi(
                                 action->ctx,
                                 static_cast<uint64_t>(action->ctx->freqHz) + kStepWeightsHz[action->col]);
    }

    void onStepDownEvent(lv_event_t *e) {
        ColAction *action = static_cast<ColAction *>(lv_event_get_user_data(e));
        if (action == nullptr || action->ctx == nullptr) {
            return;
        }
        const uint32_t step = kStepWeightsHz[action->col];
        const uint64_t next = (action->ctx->freqHz > step)
            ? static_cast<uint64_t>(action->ctx->freqHz - step)
            : kMinFreqHz;
        applyFreqToHardwareAndUi(action->ctx, next);
    }

    void onZeroLowerEvent(lv_event_t *e) {
        ColAction *action = static_cast<ColAction *>(lv_event_get_user_data(e));
        if (action == nullptr || action->ctx == nullptr) {
            return;
        }
        applyFreqToHardwareAndUi(
                                 action->ctx,
                                 zeroLowerDigitsFrom(action->ctx->freqHz, action->col));
    }

    void onFreqTaEvent(lv_event_t *e) {
        UiContext *ctx = static_cast<UiContext *>(lv_event_get_user_data(e));
        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_FOCUSED) {
            lv_obj_set_hidden(ctx->keyboard, false);
            lv_obj_set_hidden(ctx->gridPanel, true);
        } else if (code == LV_EVENT_READY || code == LV_EVENT_DEFOCUSED) {
            lv_obj_set_hidden(ctx->keyboard, true);
            lv_obj_set_hidden(ctx->gridPanel, false);
            const char *txt = lv_textarea_get_text(ctx->freqTa);
            if (txt != nullptr && txt[0] != '\0') {
                applyFreqToHardwareAndUi(ctx, static_cast<uint64_t>(strtoul(txt, nullptr, 10)));
            }
        }
    }

    void onKeyboardEvent(lv_event_t *e) {
        UiContext *ctx = static_cast<UiContext *>(lv_event_get_user_data(e));
        if (ctx == nullptr || ctx->keyboard == nullptr || ctx->freqTa == nullptr) {
            return;
        }

        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_VALUE_CHANGED) {
            const uint32_t btnId = lv_keyboard_get_selected_button(ctx->keyboard);
            const char *btnTxt = lv_keyboard_get_button_text(ctx->keyboard, btnId);
            const uint32_t nowMs = lv_tick_get();

            static uint32_t lastBtnId = UINT32_MAX;
            static uint32_t lastHandledMs = 0U;
            if (btnId == lastBtnId && (nowMs - lastHandledMs) < 80U) {
                return;
            }
            lastBtnId = btnId;
            lastHandledMs = nowMs;

            LOG_INF("onKeyboardEvent code=%d btn=%u '%s'",
                    static_cast<int>(code), btnId,
                    (btnTxt != nullptr) ? btnTxt : "");
            return;
        }

        if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
            lv_obj_set_hidden(ctx->keyboard, true);
            lv_obj_set_hidden(ctx->gridPanel, false);
            if (code == LV_EVENT_READY) {
                const char *txt = lv_textarea_get_text(ctx->freqTa);
                if (txt != nullptr && txt[0] != '\0') {
                    applyFreqToHardwareAndUi(
                                             ctx, static_cast<uint64_t>(strtoul(txt, nullptr, 10)));
                }
            }
        }
    }

    void buildClk1EditorUi(UiContext *ctx) {
        lv_obj_t *screen = lv_screen_active();
        lv_obj_set_style_pad_all(screen, 0, 0);

        ctx->freqTa = lv_textarea_create(screen);
        lv_textarea_set_one_line(ctx->freqTa, true);
        lv_textarea_set_accepted_chars(ctx->freqTa, "0123456789");
        lv_obj_set_size(ctx->freqTa, 312, kTopBarHeightPx);
        lv_obj_align(ctx->freqTa, LV_ALIGN_TOP_MID, 0, 4);
        lv_obj_add_event_cb(ctx->freqTa, onFreqTaEvent, LV_EVENT_ALL, ctx);

        ctx->gridPanel = lv_obj_create(screen);
        lv_obj_set_size(ctx->gridPanel, 320, 172);
        lv_obj_align(ctx->gridPanel, LV_ALIGN_TOP_MID, 0, 42);
        lv_obj_set_style_pad_all(ctx->gridPanel, 0, 0);
        lv_obj_set_style_border_width(ctx->gridPanel, 0, 0);
        lv_obj_set_scrollable(ctx->gridPanel, false);

        for (int i = 0; i < kDigitColumns; ++i) {
            colActions[i] = ColAction{ctx, i};
            const int xPos = i * kColWidthPx;

            lv_obj_t *zeroBtn = lv_button_create(ctx->gridPanel);
            lv_obj_set_size(zeroBtn, kColWidthPx - 2, 26);
            lv_obj_set_pos(zeroBtn, xPos + 1, 4);
            lv_obj_add_event_cb(zeroBtn, onZeroLowerEvent, LV_EVENT_CLICKED, &colActions[i]);
            lv_obj_t *zeroLbl = lv_label_create(zeroBtn);
            lv_label_set_text(zeroLbl, "=0");
            lv_obj_center(zeroLbl);

            lv_obj_t *upBtn = lv_button_create(ctx->gridPanel);
            lv_obj_set_size(upBtn, kColWidthPx - 2, 32);
            lv_obj_set_pos(upBtn, xPos + 1, 34);
            lv_obj_add_event_cb(upBtn, onStepUpEvent, LV_EVENT_CLICKED, &colActions[i]);
            lv_obj_t *upLbl = lv_label_create(upBtn);
            lv_label_set_text(upLbl, LV_SYMBOL_UP);
            lv_obj_center(upLbl);

            ctx->digitLabels[i] = lv_label_create(ctx->gridPanel);
            lv_obj_set_width(ctx->digitLabels[i], kColWidthPx);
            lv_obj_set_style_text_align(ctx->digitLabels[i], LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(ctx->digitLabels[i], xPos, 78);

            lv_obj_t *dnBtn = lv_button_create(ctx->gridPanel);
            lv_obj_set_size(dnBtn, kColWidthPx - 2, 32);
            lv_obj_set_pos(dnBtn, xPos + 1, 108);
            lv_obj_add_event_cb(dnBtn, onStepDownEvent, LV_EVENT_CLICKED, &colActions[i]);
            lv_obj_t *dnLbl = lv_label_create(dnBtn);
            lv_label_set_text(dnLbl, LV_SYMBOL_DOWN);
            lv_obj_center(dnLbl);
        }

        ctx->keyboard = lv_keyboard_create(screen);
        lv_keyboard_set_mode(ctx->keyboard, LV_KEYBOARD_MODE_NUMBER);
        lv_keyboard_set_textarea(ctx->keyboard, ctx->freqTa);
        lv_obj_set_size(ctx->keyboard, 320, 172);
        lv_obj_align(ctx->keyboard, LV_ALIGN_TOP_MID, 0, 42);
        lv_obj_set_hidden(ctx->keyboard, true);
        lv_obj_add_event_cb(ctx->keyboard, onKeyboardEvent, LV_EVENT_ALL, ctx);

        ctx->statusLabel = lv_label_create(screen);
        lv_obj_set_size(ctx->statusLabel, 312, kStatusBarHeightPx);
        lv_obj_align(ctx->statusLabel, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_text_font(ctx->statusLabel, &lv_font_unscii_16, LV_PART_MAIN);
        lv_obj_set_style_text_letter_space(ctx->statusLabel, 0, LV_PART_MAIN);

        applyFreqToHardwareAndUi(ctx, ctx->freqHz);
    }


    void readIgnoredTouch(lv_indev_t *indev, lv_indev_data_t *data) {
        (void)indev;
        data->point.x = 0;
        data->point.y = 0;
        data->state = LV_INDEV_STATE_RELEASED;
    }

    void takeOverLvglPointerIndev(lv_indev_read_cb_t remappedReadCb) {
        lv_indev_t *indev = nullptr;
        int pointerCount = 0;

        while ((indev = lv_indev_get_next(indev)) != nullptr) {
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
                ++pointerCount;
                if (pointerCount == 1) {
                    lv_indev_set_read_cb(indev, remappedReadCb);
                    LOG_INF("Bound pointer indev #%d (%p) to remappedReadCb",
                            pointerCount, static_cast<void *>(indev));
                } else {
                    lv_indev_set_read_cb(indev, readIgnoredTouch);
                    lv_indev_enable(indev, false);
                    LOG_WRN("Disabled extra pointer indev #%d (%p)",
                            pointerCount, static_cast<void *>(indev));
                }
            }
        }

        if (pointerCount == 0) {
            lv_indev_t *customIndev = lv_indev_create();
            lv_indev_set_type(customIndev, LV_INDEV_TYPE_POINTER);
            lv_indev_set_read_cb(customIndev, remappedReadCb);
            LOG_INF("Created fallback pointer indev (%p)",
                    static_cast<void *>(customIndev));
        }
    }



}  // namespace


namespace {

constexpr int32_t kScreenWidthPx = 320;
constexpr int32_t kScreenHeightPx = 240;
constexpr bool kSwapTouchAxes = true;
constexpr bool kInvertTouchX = false;
constexpr bool kInvertTouchY = false;

volatile int32_t lastTouchX = 0;
volatile int32_t lastTouchY = 0;
volatile bool lastTouchPressed = false;

void onTouchInputEvent(struct input_event *evt, void *userData) {
  (void)userData;
  if (evt == nullptr) {
    return;
  }

  switch (evt->type) {
    case INPUT_EV_ABS:
      if (evt->code == INPUT_ABS_X) {
        lastTouchX = evt->value;
      } else if (evt->code == INPUT_ABS_Y) {
        lastTouchY = evt->value;
      }
      break;

    case INPUT_EV_KEY:
      if (evt->code == INPUT_BTN_TOUCH) {
        lastTouchPressed = (evt->value != 0);
        LOG_INF("Touch btn=%d at (%d, %d)", evt->value, lastTouchX, lastTouchY);
      }
      break;

    default:
      break;
  }

  if (evt->sync != 0) {
    LOG_DBG("Touch sync at (%d, %d)", lastTouchX, lastTouchY);
  }
}


void remapTouchPoint(int32_t &xPx, int32_t &yPx) {
  if (kSwapTouchAxes) {
    // input_xpt2046 scaled raw X to [0..319] (actually vertical)
    // and raw Y to [0..239] (actually horizontal).
    const int32_t rawAsScreenX = yPx;  // 0..239 -> scale to 0..319
    const int32_t rawAsScreenY = xPx;  // 0..319 -> scale to 0..239

    xPx = (rawAsScreenX * (kScreenWidthPx - 1)) / (kScreenHeightPx - 1);
    yPx = (rawAsScreenY * (kScreenHeightPx - 1)) / (kScreenWidthPx - 1);
  }

  if (kInvertTouchX) {
    xPx = (kScreenWidthPx - 1) - xPx;
  }
  if (kInvertTouchY) {
    yPx = (kScreenHeightPx - 1) - yPx;
  }

  if (xPx < 0) {
    xPx = 0;
  } else if (xPx >= kScreenWidthPx) {
    xPx = kScreenWidthPx - 1;
  }
  if (yPx < 0) {
    yPx = 0;
  } else if (yPx >= kScreenHeightPx) {
    yPx = kScreenHeightPx - 1;
  }
}

void readRemappedTouch(lv_indev_t *indev, lv_indev_data_t *data) {
  (void)indev;

  int32_t xPx = lastTouchX;
  int32_t yPx = lastTouchY;
  remapTouchPoint(xPx, yPx);

  data->point.x = xPx;
  data->point.y = yPx;
  data->state = lastTouchPressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
}  // namespace

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_CHOSEN(zephyr_touch)),
                      onTouchInputEvent, nullptr);


extern "C" int main(void) {
    uint8_t devStatus = 0U;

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

    static si5351::Si5351Driver synth(si5351Spec, kDefaultSi5351Config);
    const int synthInitErr = synth.init();
    LOG_INF("Si5351 init: %d", synthInitErr);

    static UiContext uiCtx{};
    uiCtx.synth = &synth;
    uiCtx.freqHz = defaultDisplayFreqHz;
    uiCtx.i2cOk = (synthInitErr == 0);
    buildClk1EditorUi(&uiCtx);
    takeOverLvglPointerIndev(readRemappedTouch);
    //    registerTouchIndev();

    display_blanking_off(displayDev);
    LOG_INF("Entering LVGL loop");

    while (1) {
        lv_timer_handler();
        k_msleep(uiRefreshPeriodMs);
    }

    return 0;
}
