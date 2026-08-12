#include "FreqCapture.h"

#include <Arduino.h>

namespace {

//volatile uint32_t _cap_value = 0;
volatile uint32_t _cap_sum_value = 0;
volatile uint16_t _cap_sum_count = 0;
volatile uint32_t _old_cap_value = 0;
volatile uint32_t _cap_noise_count = 0;
// TEMP: 診断用。区間内の有効パルスのccount差分の最小・最大
volatile uint32_t _cap_min_delta = UINT32_MAX;
volatile uint32_t _cap_max_delta = 0;

volatile bool _loading = false;

constexpr uint32_t cap_max = CPU_CLK_FREQ / (50-10);
constexpr uint32_t cap_min = CPU_CLK_FREQ / (60+10);
constexpr uint8_t FREQ_INPUT_PIN = 12;

IRAM_ATTR void captureIntrHandler(){
  uint32_t ccount;
  asm volatile("rsr %0,ccount":"=a"(ccount));
  auto new_cap_value = ccount - _old_cap_value;
  _old_cap_value = ccount;

 if(_loading)
   return;

 if(new_cap_value > cap_max || new_cap_value < cap_min){
   _cap_noise_count++;
    return;
 }

  //_cap_value = new_cap_value;
  _cap_sum_value += new_cap_value;
  _cap_sum_count ++;
  if(new_cap_value < _cap_min_delta) _cap_min_delta = new_cap_value;
  if(new_cap_value > _cap_max_delta) _cap_max_delta = new_cap_value;
}

// TEMP: 診断用。freqCaptureRead()と同じ排他区間でドレインする
uint16_t _last_sample_count = 0;
uint32_t _last_noise_count = 0;
uint32_t _last_min_delta = UINT32_MAX;
uint32_t _last_max_delta = 0;

} // namespace

void freqCaptureBegin() {
  pinMode(FREQ_INPUT_PIN, INPUT_PULLUP);
  attachInterrupt(FREQ_INPUT_PIN, captureIntrHandler, FALLING);
}

void freqCaptureEnd() {
  detachInterrupt(FREQ_INPUT_PIN);
}

float freqCaptureRead() {
//  noInterrupts();
  _loading = true;
  //auto cap_value = _cap_value; _cap_value = 0;
  auto cap_sum_value = _cap_sum_value ; _cap_sum_value = 0;
  auto cap_sum_count = _cap_sum_count ; _cap_sum_count = 0;
  auto cap_noise_count = _cap_noise_count ; _cap_noise_count = 0;
  auto cap_min_delta = _cap_min_delta ; _cap_min_delta = UINT32_MAX;
  auto cap_max_delta = _cap_max_delta ; _cap_max_delta = 0;
  _loading = false;
//  interrupts();

  _last_sample_count = cap_sum_count;
  _last_noise_count = cap_noise_count;
  _last_min_delta = cap_min_delta;
  _last_max_delta = cap_max_delta;

  //auto freq  = 80*1000*1000. / cap_value;
  return 80*1000*1000. / ((float)cap_sum_value / cap_sum_count);
}

uint16_t freqCaptureLastSampleCount() {
  return _last_sample_count;
}

uint32_t freqCaptureLastNoiseCount() {
  return _last_noise_count;
}

float freqCaptureLastMinInstFreq() {
  // 周期最大(delta最大) = 瞬時周波数最小
  if (_last_max_delta == 0) return NAN;
  return 80*1000*1000.f / _last_max_delta;
}

float freqCaptureLastMaxInstFreq() {
  // 周期最小(delta最小) = 瞬時周波数最大
  if (_last_min_delta == 0 || _last_min_delta == UINT32_MAX) return NAN;
  return 80*1000*1000.f / _last_min_delta;
}
