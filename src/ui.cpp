#include "ui.hpp"

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

extern "C" {
#include <lvgl.h>
#include <stdlib.h>
}

#include <cstdint>

#include "shellcmds.hpp"
#include "si5351Driver.hpp"
#include "utilities.hpp"

LOG_MODULE_REGISTER(si5351ui, LOG_LEVEL_INF);

namespace {

constexpr int kDigitColumns = 8;
constexpr uint32_t kMinFreqHz = 500000u;
constexpr uint32_t kMaxFreqHz = 200000000u;
constexpr uint32_t kStepWeightsHz[kDigitColumns] = {
  10000000u, 1000000u, 100000u, 10000u, 1000u, 100u, 10u, 1u
};
constexpr int kColWidthPx = 40;
constexpr int kTopBarHeightPx = 36;
constexpr int kStatusBarHeightPx = 24;
constexpr uint32_t kKeyDebounceMs = 80u;

constexpr int32_t kScreenWidthPx = 320;
constexpr int32_t kScreenHeightPx = 240;
constexpr bool kSwapTouchAxes = true;
constexpr bool kInvertTouchX = false;
constexpr bool kInvertTouchY = false;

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

UiContext gUiCtx{};
ColAction gColActions[kDigitColumns] = {};
atomic_t gSyncPending = ATOMIC_INIT(0);

volatile int32_t gLastTouchX = 0;
volatile int32_t gLastTouchY = 0;
volatile bool gLastTouchPressed = false;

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

void updateFreqWidgets(UiContext *ctx, uint32_t freqHz) {
  uint32_t rem = freqHz;
  for (int i = 0; i < kDigitColumns; ++i) {
    const uint32_t digit = rem / kStepWeightsHz[i];
    rem %= kStepWeightsHz[i];
    if (ctx->digitLabels[i] != nullptr) {
      lv_label_set_text_fmt(ctx->digitLabels[i], "%u", digit);
    }
  }

  if (ctx->freqTa != nullptr) {
    char textBuf[16] = {0};
    snprintk(textBuf, sizeof(textBuf), "%u", freqHz);
    lv_textarea_set_text(ctx->freqTa, textBuf);
  }
}

void updateStatusWidget(UiContext *ctx, uint32_t freqHz, bool enabled, int err) {
  if (ctx->statusLabel == nullptr) {
    return;
  }
  if (err != 0) {
    lv_label_set_text_fmt(ctx->statusLabel, "CLK1 ERR %d", err);
    return;
  }
  char buf[100] = {0};
  utilities::formatPrettyHz(freqHz, buf, sizeof(buf));
  if (enabled) {
    lv_label_set_text(ctx->statusLabel, buf);
  } else {
    lv_label_set_text_fmt(ctx->statusLabel, "%s OFF", buf);
  }
}

void applyFreqToHardwareAndUi(UiContext *ctx, uint64_t candidateHz) {
  ctx->freqHz = clampFreqHz(candidateHz);
  updateFreqWidgets(ctx, ctx->freqHz);

  if (ctx->synth != nullptr && ctx->i2cOk) {
    int err = 0;
    {
      const shellcmds::Si5351LockGuard lock;
      err = ctx->synth->setClockFrequency(
          si5351::ClockId::clk1, si5351::PllId::pllB, ctx->freqHz,
          si5351::DriveStrength::ma8);
      if (err == 0) {
        err = ctx->synth->setClockEnabled(si5351::ClockId::clk1, true);
      }
    }

    char buf[100] = {0};
    (void) utilities::formatPrettyHz(ctx->freqHz, buf, sizeof(buf));
    LOG_INF("UI changed freq to %s Hz", buf);

    updateStatusWidget(ctx, ctx->freqHz, true, err);
  } else if (ctx->statusLabel != nullptr) {
    lv_label_set_text(ctx->statusLabel, "CLK1 ERR unk");
  }
}

void syncUiFromHardware(UiContext *ctx) {
  if (ctx->synth == nullptr || !ctx->i2cOk) {
    return;
  }

  si5351::ChipStatus status{};
  int err = 0;
  {
    const shellcmds::Si5351LockGuard lock;
    err = ctx->synth->queryStatus(status);
  }

  if (err != 0) {
    updateStatusWidget(ctx, ctx->freqHz, false, err);
    return;
  }

  ctx->freqHz = clampFreqHz(status.clk1.frequencyHz);
  updateFreqWidgets(ctx, ctx->freqHz);
  updateStatusWidget(ctx, ctx->freqHz, status.clk1.enabled, 0);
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
    const uint32_t nowMs = lv_tick_get();

    static uint32_t lastBtnId = UINT32_MAX;
    static uint32_t lastHandledMs = 0u;
    if (btnId == lastBtnId && (nowMs - lastHandledMs) < kKeyDebounceMs) {
      return;
    }
    lastBtnId = btnId;
    lastHandledMs = nowMs;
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
    gColActions[i] = ColAction{ctx, i};
    const int xPos = i * kColWidthPx;

    lv_obj_t *zeroBtn = lv_button_create(ctx->gridPanel);
    lv_obj_set_size(zeroBtn, kColWidthPx - 2, 26);
    lv_obj_set_pos(zeroBtn, xPos + 1, 4);
    lv_obj_add_event_cb(zeroBtn, onZeroLowerEvent, LV_EVENT_CLICKED, &gColActions[i]);
    lv_obj_t *zeroLbl = lv_label_create(zeroBtn);
    lv_label_set_text(zeroLbl, "=0");
    lv_obj_center(zeroLbl);

    lv_obj_t *upBtn = lv_button_create(ctx->gridPanel);
    lv_obj_set_size(upBtn, kColWidthPx - 2, 32);
    lv_obj_set_pos(upBtn, xPos + 1, 34);
    lv_obj_add_event_cb(upBtn, onStepUpEvent, LV_EVENT_CLICKED, &gColActions[i]);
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
    lv_obj_add_event_cb(dnBtn, onStepDownEvent, LV_EVENT_CLICKED, &gColActions[i]);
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
      } else {
        lv_indev_set_read_cb(indev, readIgnoredTouch);
        lv_indev_enable(indev, false);
      }
    }
  }

  if (pointerCount == 0) {
    lv_indev_t *customIndev = lv_indev_create();
    lv_indev_set_type(customIndev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(customIndev, remappedReadCb);
  }
}

void onTouchInputEvent(struct input_event *evt, void *userData) {
  (void)userData;
  if (evt == nullptr) {
    return;
  }

  switch (evt->type) {
    case INPUT_EV_ABS:
      if (evt->code == INPUT_ABS_X) {
        gLastTouchX = evt->value;
      } else if (evt->code == INPUT_ABS_Y) {
        gLastTouchY = evt->value;
      }
      break;

    case INPUT_EV_KEY:
      if (evt->code == INPUT_BTN_TOUCH) {
        gLastTouchPressed = (evt->value != 0);
      }
      break;

    default:
      break;
  }

  if (evt->sync != 0) {
    LOG_DBG("Touch sync at (%d, %d)", gLastTouchX, gLastTouchY);
  }
}

void remapTouchPoint(int32_t &xPx, int32_t &yPx) {
  if (kSwapTouchAxes) {
    const int32_t rawAsScreenX = yPx;
    const int32_t rawAsScreenY = xPx;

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

  int32_t xPx = gLastTouchX;
  int32_t yPx = gLastTouchY;
  remapTouchPoint(xPx, yPx);

  data->point.x = xPx;
  data->point.y = yPx;
  data->state = gLastTouchPressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

}  // namespace

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_CHOSEN(zephyr_touch)),
                      onTouchInputEvent, nullptr);

namespace ui {

void init(si5351::Si5351Driver &synth, uint32_t initialFreqHz, bool i2cOk) {
  gUiCtx = UiContext{};
  gUiCtx.synth = &synth;
  gUiCtx.freqHz = initialFreqHz;
  gUiCtx.i2cOk = i2cOk;
  atomic_set(&gSyncPending, 0);

  buildClk1EditorUi(&gUiCtx);
  takeOverLvglPointerIndev(readRemappedTouch);
}

void tick() {
  if (atomic_cas(&gSyncPending, 1, 0)) {
    syncUiFromHardware(&gUiCtx);
  }
  lv_timer_handler();
}

void notifyHardwareChanged() {
  atomic_set(&gSyncPending, 1);
}

}  // namespace ui
