#pragma once

#include <cstdint>

namespace si5351 {
class Si5351Driver;
}  // namespace si5351

namespace ui {

void init(si5351::Si5351Driver &synth, uint32_t initialFreqHz, bool i2cOk);
void tick();
void notifyHardwareChanged();

}  // namespace ui
