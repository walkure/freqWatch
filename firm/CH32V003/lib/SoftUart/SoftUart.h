// CH32V00x向けソフトウェアUART(ビットバンギング送信専用、8N1)。
//
// TIM2入力キャプチャ(main.cのTIM2_IRQHandler())と1本のPCピンでUSART1ペリフェラルを
// 使わずに送信したい場合に使う。CH32V003J4M6(SOP8)のようにUSART1のTX候補ピンがSWIOや
// OSC入力とbondingされていてハードウェアUSART1が使えないケースが典型的な用途(詳細は
// ../../SETUP.md 5節)。
//
// 前提: SysTickをこのライブラリが占有する(SoftUartInit()内でフリーラン開始する)ので、
// 他の用途(Delay_Us()等)でSysTickを同時に使わないこと。また、対象GPIOポートの
// ペリフェラルクロック(RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOx, ENABLE))は
// 呼び出し側がSoftUartInit()より前に有効化しておくこと(このライブラリはポートを
// 特定しないため、クロック有効化までは面倒を見ない)。
#ifndef SOFT_UART_H
#define SOFT_UART_H

#include "ch32v00x.h"

// portは呼び出し側でRCCクロックを有効化済みであること。1回呼ぶと以後SoftUartSendByte()等は
// このポート/ピン/ボーレートに固定される(複数本の同時送信には非対応、単純さ優先)。
void SoftUartInit(GPIO_TypeDef *port, uint16_t pin, uint32_t baud);

// 1バイトを8N1で送信する(スタートビット→LSBファースト8bit→ストップビット)。
void SoftUartSendByte(uint8_t b);

// 符号なし整数を10進ASCIIでそのまま送信する(診断ログ用途、チェックサム等の契約は無い)。
void SoftUartSendUint32(uint32_t n);

#endif
