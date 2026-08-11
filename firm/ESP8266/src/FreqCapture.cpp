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

// 直前1回分の集計。freqCaptureRead()からのみ触るのでvolatile不要
uint32_t _last_sum = 0;
uint16_t _last_count = 0;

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

  if (cap_sum_count == 0) {
    // 信号断は直前の窓を持ち越さず即座にNaNとして検知する
    _last_sum = 0;
    _last_count = 0;
    return NAN;
  }

  // 直前1回分と合算した移動窓平均にすることで、個々のパルス測定に乗る
  // 独立なジッタ(回路ノイズ・ISR遅延など)を薄める。母数が倍になる分、
  // 標準偏差はおよそ1/sqrt(2)になる(AVR版ファーム(../AVR)と同じ考え方)
  auto total_sum = _last_sum + cap_sum_value;
  auto total_count = _last_count + cap_sum_count;
  auto afreq = 80*1000*1000. / ((float)total_sum / total_count);

  _last_sum = cap_sum_value;
  _last_count = cap_sum_count;

  return afreq;
}
