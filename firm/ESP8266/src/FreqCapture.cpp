#include "FreqCapture.h"

#include <Arduino.h>

namespace {

//volatile uint32_t _cap_value = 0;
volatile uint32_t _cap_sum_value = 0;
volatile uint16_t _cap_sum_count = 0;
volatile uint32_t _old_cap_value = 0;
volatile uint32_t _cap_noise_count = 0;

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
}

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
  _loading = false;
//  interrupts();

  //auto freq  = 80*1000*1000. / cap_value;
  return 80*1000*1000. / ((float)cap_sum_value / cap_sum_count);
}
