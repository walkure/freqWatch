#include "SoftUart.h"

static GPIO_TypeDef *s_port;
static uint16_t      s_pin;
static uint32_t      s_bitTicks;

// SysTickをフリーラン(STE=1のまま常時カウントアップ)させておき、WaitUntil()は
// 「あと何ティック待つか」ではなく「絶対的に何ティックに達したら戻るか」で判定する。
//
// 【38400/57600bpsで実機を壊しかけて気付いた設計ミスの記録】当初は「CNT=0にリセットして
// 1ビット分のティック数だけ待つ」を毎ビット繰り返す相対時間方式だった。9600bps(1ビット
// 104us相当)では問題なく動いたが、38400bps(25.6us)・57600bps(16.8us)にすると、TIM2割り込みを
// 止めても直らないレベルで全滅した。原因はビット幅が短くなったこと自体ではなく、
// GPIO_SetBits()/GPIO_ResetBits()等の固定オーバーヘッド(関数呼び出し+レジスタ書き込み、
// 実測はしていないが数us相当)が「リセットして満額待つ」方式だと**そのまま次のビットの
// 遅延に上乗せされ続ける**こと。104usに対して数usなら誤差(数%)で済むが、25.6usや16.8usに
// 対しては1〜2割以上の系統的な遅延になり、1バイト(10ビット)の間に積み重なって受信側の
// サンプリングタイミングが崩壊していた。
//
// 対策として、絶対時刻(次に到達すべきCNT値)を毎ビット加算していく方式に変更した。
// GPIO書き込み等のオーバーヘッドで多少到達が遅れても、次のビットの目標時刻はその遅れを
// 引きずらず元のスケジュール通りに進むため、オーバーヘッドが誤差として蓄積しない。
static void WaitUntil(uint32_t targetCnt)
{
    while ((int32_t)(SysTick->CNT - targetCnt) < 0)
    {
    }
}

void SoftUartInit(GPIO_TypeDef *port, uint16_t pin, uint32_t baud)
{
    s_port = port;
    s_pin  = pin;

    GPIO_InitTypeDef gpioInit = {0};
    gpioInit.GPIO_Pin   = pin;
    gpioInit.GPIO_Mode  = GPIO_Mode_Out_PP;
    gpioInit.GPIO_Speed = GPIO_Speed_10MHz;
    GPIO_Init(port, &gpioInit);
    GPIO_SetBits(port, pin); // アイドル時はHigh(UART仕様)

    // WCH SDKのDelay_Init()/Delay_Us()は較正値p_usがuint8_tで、"SystemCoreClock / 8000000"を
    // 整数除算で求めている。8MHzの整数倍(48MHzなど)なら割り切れるが、10MHzや12MHzのような
    // クロックでは1.25や1.5が1に切り捨てられ、実際の待ち時間が本来より20〜33%短くなる
    // (実機でフレームがほぼ化けて届く症状として確認済み)。UARTのビット幅はこの誤差を
    // 許容できないため、Delay_Us()には頼らずSysTickのカウント値を自前で計算する
    // (切り捨てが最終段の1回だけになり誤差は1%未満に収まる)。
    // SysTickはSystemCoreClock/8で駆動される(WCH SDKのDelay_Init()と同じ前提)。
    // 呼び出し時点のSystemCoreClockが最終確定値であること(クロック切替の後に呼ぶこと)。
    s_bitTicks = (uint32_t)(((uint64_t)SystemCoreClock) / (8ULL * baud));

    SysTick->CTLR |= (1 << 0); // フリーラン開始(以後止めない)
}

void SoftUartSendByte(uint8_t b)
{
    uint32_t target = SysTick->CNT;

    // スタートビット(Low)
    GPIO_ResetBits(s_port, s_pin);
    target += s_bitTicks;
    WaitUntil(target);

    // データビット(LSBファースト)
    for (uint8_t i = 0; i < 8; i++)
    {
        if (b & (1U << i))
        {
            GPIO_SetBits(s_port, s_pin);
        }
        else
        {
            GPIO_ResetBits(s_port, s_pin);
        }
        target += s_bitTicks;
        WaitUntil(target);
    }

    // ストップビット(High)
    GPIO_SetBits(s_port, s_pin);
    target += s_bitTicks;
    WaitUntil(target);
}

void SoftUartSendUint32(uint32_t n)
{
    char    buf[10];
    uint8_t i = 0;
    do
    {
        buf[i++] = (char)((n % 10) + '0');
        n /= 10;
    } while (n > 0);
    while (i > 0)
    {
        SoftUartSendByte((uint8_t)buf[--i]);
    }
}
