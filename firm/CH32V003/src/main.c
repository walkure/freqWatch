// CH32V003J4M6 電源周波数センサー
//
// ハードウェア構成(EasyEDA回路図で確定済み):
//   Pin1 PA1(OSCI) : TCXO 12MHz(HCMOS方形波)を直結。HSEバイパスモード、PLL不使用でSYSCLK=12MHzに直結し、
//                     TCXOのppm精度をそのまま計測クロックに使う
//   Pin5 PC1       : 未使用(以前はソフトウェアUART TXに使っていたが、ハードウェアUSART1へ
//                     切替後は空きピン。lib/SoftUartは汎用ライブラリとしてリポジトリには残す)
//   Pin6 PC2       : ゼロクロスパルス入力。AFIO_PCFR1.TIM2RM=01(部分リマップ1)でTIM2 CH2として使う
//   Pin7 PC4       : 未使用(予備)
//   Pin8 PD1(SWIO)/PD4/PD5(USART1 TX) : ハードウェアUSART1(57600bps)のTXとして使う。ESP8266のRXへ。
//                     J4M6(SOP8)ではこの物理ピンがSWIOとbondingされているため、USART1を有効化した
//                     瞬間からSWD経由の再書き込みはできなくなる(下記「経緯」参照)
//
// 【経緯】当初はJ4M6(SOP8)で「PD1(SWIO)・PD4・PD5」が同一物理ピン(Pin8)にbondingされている
// ことが判明し(USART1のTXが取りうる4通りの位置PD5/PD0/PD6/PC0のうちSOP8に出ているのはPD5と
// PD6のみ、PD6もPA1(OSCI)とbondingされたPin1と共有——実例: cnlohr/ch32fun issue #484、
// takishita.jpブログ、nabe.adiary.jp/0652 等で裏取り済み)、USART1を使う限りSWIOかOSCIのどちらかと
// 必ず衝突するという理由で、空きピンPC1でのソフトウェアUART(ビットバンギング)に切り替えていた
// (詳細な経緯・当時踏んだ実バグはSETUP.md 5節・12.2節、実装はlib/SoftUartに現存)。
//
// その後、「SWIOを潰してもwlink(WCH-LinkE用オープンソースCLI)の`erase --method power-off`で
// 確実に復旧できるか」を実機で検証したところ(SETUP.md 12.8節)、ファームがPin8を電気的に
// 駆動し続けている状態からでも問題なく復旧できることを確認できた。この結果を受けて、
// ソフトウェアUART特有の設計リスク(絶対/相対時刻方式のビット幅計算、Delay_Us()の切り捨てバグ等、
// いずれも実機で踏んだ実バグ)を完全に構造的に無くせるハードウェアUSART1へ切り替えた。
// USART1のシフトレジスタは専用のボーレートジェネレータで自走するため、TIM2キャプチャ割り込みが
// 送信中に割り込んでもビット幅が伸びる・化けるということが原理的に起こらない。
// 切替直後にTIM2/PC2側のノイズ棄却率が一時的に上昇して見えたが、A/Bテストでファーム側が
// 原因ではなくブレッドボード配線の物理劣化と判明している(SETUP.md 12.9節)。
// 実機での書き込み・TIM2キャプチャ・UART送信(60Hzパルス入力)は確認済み(SETUP.md 12章参照)。
//
// 納期の都合でTCXO未実装のまま先行実験することを想定し、TCXO無しでも内蔵HSI(既定48MHz)で
// そのまま動作するようにしてある(ClockInit_TCXO()がHSERDYを確認できなければHSIのまま継続、
// 周波数計算の実効ティック周波数はSystemCoreClockから実行時に算出するのでどちらでも正しい
// 計算式になる)。ただしHSIの精度はTCXOよりずっと悪い(データシート上は数%オーダー)ので、
// この状態はあくまで「キャプチャ〜UART送信のパイプラインが機能するか」の確認用。
// 後日TCXOを実装すればHSERDYが立つようになり、自動的にTCXO駆動(ppmオーダーの精度)へ切り替わる。
// ソフト側の変更は不要 — TCXOを載せた基板に載せ替えるだけでよい設計にしてある。

#include "ch32v00x.h"

#include "debug.h" // Delay_Init()/Delay_Ms(): TCXOの起動時間を実時間で待つために使う
#include "FreqLinkFrame.h"

// TCXO 12MHzをPSC=7(1/8分周)で1.5MHzカウントに落とす想定。
// 50/60Hzパルス1周期(16.7〜20ms)で25000〜30000カウント程度となり、
// 16bit ARR(0xFFFF=65535)に対して十分な余裕がある。
//
// 納期の都合でTCXO未実装のまま先行実験する場合、ClockInit_TCXO()はHSERDYが立たず
// 既定の内蔵クロック(HSI+PLL 48MHz)のまま継続する。この場合TIM2の実クロックは48MHzになり
// PSC=7でも1周期あたり最大10万カウント程度とオーバーフローを複数回跨ぐが、s_overflowCountに
// よる32bit拡張はAVR版と違い「1周期に1回しかラップしない」制約が無いのでそのまま正しく動く。
// ただし周波数計算に使う実効ティック周波数(TIM2_TICK_HZ相当)はクロック源によって変わるため、
// SystemCoreClockから実行時に算出する(s_tim2TickHz、main()内のComputeTimingConstants()で設定)。
// TCXO未実装時はHSI由来の精度(データシート上は数%オーダー、TCXOのppmオーダーとは桁違いに
// 悪い)になるので、キャプチャ・送信のパイプラインが動くかの機能確認用と割り切ること。
// 絶対精度が必要な計測にはTCXOが必須。
//
// TCXO_HZは「HSEバイパスモードで実際にPA1に入ってくるクロックの実測周波数」を表す。
// クロックの実測値を指定する場所は`platformio.ini`の`HSE_VALUE`ビルドフラグ1箇所だけにして
// あり、TCXO_HZは既定でそれをそのまま使う(実体は同じ値)。理由: 以前はTCXO_HZと
// HSE_VALUEを別々に管理していたところ、開発中に10MHzの代替発振器へ切り替えた際に
// HSE_VALUEだけ12MHzのまま更新し忘れ、USART_Init()(HSE_VALUE経由でボーレートを計算する)
// だけがズレて実機でフレームが化ける、という実バグを引いた。片方だけ書き換えて残り半分を
// 忘れる、という事態自体を構造的に無くすため1箇所に統一した。
// 本番はECS-TXO-3225-120-TR(12MHz)想定。開発中に手元にある別の発振器(例: 10MHz品)を
// 繋ぐ場合は`platformio.ini`のビルドフラグを書き換える(例: `-DHSE_VALUE=10000000UL`)か、
// CLIから`PLATFORMIO_BUILD_FLAGS="-DHSE_VALUE=10000000UL"`で一時的に上書きする。
// ここを実際に繋いだ周波数と合わせないと、ComputeTimingConstants()が算出するs_tim2TickHzが
// ずれて、周波数計算結果全体が(本物の周波数 / ここで指定した値)倍だけ間違った値になる。
#ifndef TCXO_HZ
#define TCXO_HZ            HSE_VALUE
#endif
#define TIM2_PSC           7

// 50サンプルごとに直前50サンプル分と合算した移動平均を取る(firm/AVRと同じ考え方)
#define TARGET_SAMPLES     50

// ソフトウェアUART時代に9600bpsで踏んだ「送信時間(約14.6ms)が60Hzパルス周期(約16.7ms)と
// ほぼ同じ長さになり、送信中にTIM2キャプチャ割り込みとほぼ毎回衝突してビットが化ける」問題を
// 受けて57600bpsまで上げた経緯がある(詳細はSETUP.md 12.2節)。ハードウェアUSART1へ切り替えた
// 今は、シフトレジスタが専用のボーレートジェネレータで自走するためTIM2割り込みと衝突しても
// ビットが化けることは原理的に起こらず、この問題自体が構造的に無くなっている。57600bpsのままに
// しているのはESP8266側([FreqLink.cpp](../ESP8266/src/FreqLink.cpp))・[PROTOCOL.md](../CH32V003/PROTOCOL.md)
// との整合を保つためで、変更する積極的な理由は無いのでそのまま維持している。
#define UART_BAUD          57600

// TIM2の実効ティック周波数と、10ms未満(100Hz超相当)のパルスをノイズとして棄却する閾値。
// クロック源(TCXO or HSIフォールバック)が確定した後、main()冒頭で設定される。
static uint32_t s_tim2TickHz    = 0;
static uint32_t s_noiseMinTicks = 0;

// --- TIM2キャプチャ: 16bit CCRをオーバーフロー回数で32bit相当に拡張する ---
static volatile uint32_t s_overflowCount = 0;
static volatile uint32_t s_prevTimestamp = 0;
static volatile uint8_t  s_havePrev = 0;

// 診断用(一時的): GDBでのhalt/resumeがTIM2の挙動に影響していないか疑わしいため、
// GDBを一切使わずUART経由で直接確認できるように、ノイズ棄却前の生イベント数と
// 棄却された数を分けて数える。DIAG行として毎フレーム一緒に送信する(main()参照)。
static volatile uint32_t s_totalCC2Events = 0;
static volatile uint32_t s_rejectedCount  = 0;

// --- 割り込み側で更新する集計値(main側はcli相当の一時停止をせずスナップショットのみ読む) ---
static volatile uint32_t s_sum = 0;
static volatile uint16_t s_num = 0;
static volatile uint32_t s_snapSum = 0;
static volatile uint16_t s_snapNum = 0;
static volatile uint8_t  s_dataReady = 0;

static uint32_t s_lastSum = 0;
static uint16_t s_lastNum = 0;

// SDKのGPIO_PinRemapConfig()は([15:0] 2bit /  [31:0] 1bitの各分岐で共通して)
// 無条件に"tmpreg |= ~DBGAFR_SDI_MASK"を実行しており、これはAFIO_PCFR1のSWCFG[2:0](bit26:24、
// SWD/SDIデバッグポートの有効/無効を制御するビット)に"111"を書き込む副作用を持つ。
// リファレンスマニュアルはSWCFGについて"0xx=SWD有効","100=SWD無効(GPIO化)","それ以外=Invalid"
// としか定義しておらず、"111"は未定義パターン。実際に同じCH32V003J4M6でデバッグピン絡みの
// 書き込みが原因でWCH-LinkEから二度と書けなくなった実例(cnlohr/ch32fun issue #484)があるため、
// GPIO_PinRemapConfig()を呼んだ直後は必ずSWCFGを既知の安全な値(000=SWD有効)へ明示的に
// 書き戻す。
//
// なお本ファームは今やUSART1(下記HwUartInit())でPin8(SWIOとbonding)を常時電気駆動するため、
// 実行中は上記バグの有無に関わらずSWD経由の通常アクセスができない状態になる。この状態からの
// 復旧は`wlink erase --method power-off --chip CH32V003`(WCH-LinkUtilityの
// "Clear All Code Flash-By Power Off"のオープンソース版相当、`tool-wlink`に同梱済み)で
// 実機検証済み(SETUP.md 12.8節。cnlohr/ch32fun issue #484にあるminichlinkの`-u`が
// 同種状況で救えなかったという報告は、wlinkの実装では再現しなかった)。
static void RestoreSwdConfig(void)
{
    AFIO->PCFR1 &= ~((uint32_t)0x7 << 24); // SWCFG[2:0] = 000
}

// TCXOをOSC_IN(PA1)に直結してHSEバイパスモードでSYSCLKに使う。
// PLLは使わない(TCXOのppm精度をそのままタイマークロックに反映するため)。
static void ClockInit_TCXO(void)
{
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_AFIO, ENABLE);
    GPIO_PinRemapConfig(GPIO_Remap_PA1PA2, ENABLE); // PA1/PA2をGPIOから発振器用途に切り替える
    RestoreSwdConfig();

    RCC_HSEConfig(RCC_HSE_Bypass);

    // RCC_WaitForHSEStartUp()の既定タイムアウト(HSE_STARTUP_TIMEOUT=0x2000ループ)は、
    // 起動直後のデフォルトクロック(HSI+PLL 48MHz)基準で見積もっても2〜3ms程度しかない。
    // 採用したTCXO(ECS-TXO-3225-120-TR、MultiVolt品ではない標準3.3V品)の起動時間は
    // データシート上max 2.0msなので理屈上は間に合うはずだが、コンパイラ最適化やマージンを
    // 考えるとぎりぎりで信頼しにくい。SystemInit()直後でSystemCoreClockがまだ既定値(48MHz)の
    // うちにDelay_Init()で較正し、実時間で明示的に待ってからHSERDYを確認する方が確実。
    Delay_Init();
    Delay_Ms(10); // TCXOのmax起動時間(2.0ms)に対して5倍の余裕を見た

    if (RCC_GetFlagStatus(RCC_FLAG_HSERDY) != RESET)
    {
        FLASH->ACTLR = (FLASH->ACTLR & (uint32_t)~FLASH_ACTLR_LATENCY) | FLASH_ACTLR_LATENCY_0;
        RCC->CFGR0 |= RCC_HPRE_DIV1; // HCLK = SYSCLK(無分周)

        RCC_SYSCLKConfig(RCC_SYSCLKSource_HSE);
        while (RCC_GetSYSCLKSource() != 0x04)
        {
            // HSEがSYSCLKソースとして選択されるまで待つ
        }

        SystemCoreClock = TCXO_HZ;
    }
    // READYにならなかった場合(TCXO未実装/未起動)は内蔵クロック(HSI+PLL 48MHz)のまま継続する。

    // Delay_Init()が計算するp_us/p_ms較正値は「呼び出し時点のSystemCoreClock」を基準にしており、
    // 上のDelay_Ms(10)は切替前(既定48MHz)の較正のままで正しい(切替前の実クロックが48MHzだから)。
    // しかしSysTickの物理カウント自体は現在の実クロックにそのまま追従するため、切替後に
    // Delay_Us()/Delay_Ms()を呼ぶ側は切替後のSystemCoreClockで再較正しないと較正がズレたままに
    // なる(例: 48MHz較正のままTCXO 12MHzで動くと、実際の待ち時間が4倍に伸びる)。
    // ここでSystemCoreClockが最終確定した後にDelay_Init()を呼び直して較正をやり直す。
    Delay_Init();
}

// ClockInit_TCXO()の後(SystemCoreClockが確定した後)に呼ぶこと。
static void ComputeTimingConstants(void)
{
    s_tim2TickHz    = SystemCoreClock / (TIM2_PSC + 1);
    s_noiseMinTicks = s_tim2TickHz / 100;
}

static void GpioAfioInit(void)
{
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOC, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM2, ENABLE);

    // PC2: ゼロクロスパルス入力(TIM2 CH2, 部分リマップ1でPC2に来る)。
    // 信号源はオープンコレクタのフォトトランジスタ+外付けプルアップ抵抗で、Highレベルは
    // 外付けプルアップだけで作られる設計(firm/AVR/src/main.cppもDDR/PORTを一切設定せず
    // 内部プルアップ無しのフローティング入力のまま使っている)。CH32V003側もそれに合わせて
    // 内部プルアップは使わない(二重にプルアップするとRC時定数が変わってしまうため)。
    GPIO_InitTypeDef gpioInit = {0};
    gpioInit.GPIO_Pin  = GPIO_Pin_2;
    gpioInit.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOC, &gpioInit);
    GPIO_PinRemapConfig(GPIO_PartialRemap1_TIM2, ENABLE); // TIM2 CH2 -> PC2
    RestoreSwdConfig();
}

// USART1(TX=PD5、デフォルト位置なのでAFIOリマップ不要)を初期化する。J4M6ではPD5がSWIOと
// bondingされたPin8そのものなので、これを呼んだ時点でSWD経由の通常アクセスはできなくなる
// (RestoreSwdConfig()のコメント、SETUP.md 5節・12.8節参照)。
static void HwUartInit(uint32_t baud)
{
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOD | RCC_APB2Periph_USART1, ENABLE);

    GPIO_InitTypeDef gpioInit = {0};
    gpioInit.GPIO_Pin   = GPIO_Pin_5;
    gpioInit.GPIO_Mode  = GPIO_Mode_AF_PP;
    gpioInit.GPIO_Speed = GPIO_Speed_10MHz;
    GPIO_Init(GPIOD, &gpioInit);

    USART_InitTypeDef usartInit = {0};
    usartInit.USART_BaudRate            = baud;
    usartInit.USART_WordLength          = USART_WordLength_8b;
    usartInit.USART_StopBits            = USART_StopBits_1;
    usartInit.USART_Parity              = USART_Parity_No;
    usartInit.USART_Mode                = USART_Mode_Tx; // 一方向送信のみ(RXは使わない)
    usartInit.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    USART_Init(USART1, &usartInit);
    USART_Cmd(USART1, ENABLE);
}

static void HwUartSendByte(uint8_t b)
{
    while (USART_GetFlagStatus(USART1, USART_FLAG_TXE) == RESET)
    {
    }
    USART_SendData(USART1, b);
}

// 符号なし整数を10進ASCIIでそのまま送信する(診断ログ用途、チェックサム等の契約は無い)。
static void HwUartSendUint32(uint32_t n)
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
        HwUartSendByte((uint8_t)buf[--i]);
    }
}

static void Tim2CaptureInit(void)
{
    TIM_TimeBaseInitTypeDef timeBaseInit = {0};
    timeBaseInit.TIM_Prescaler     = TIM2_PSC;
    timeBaseInit.TIM_CounterMode   = TIM_CounterMode_Up;
    timeBaseInit.TIM_Period        = 0xFFFF; // フリーラン、自動リスタートはしない(プレーンキャプチャモード)
    timeBaseInit.TIM_ClockDivision = TIM_CKD_DIV1;
    TIM_TimeBaseInit(TIM2, &timeBaseInit);

    // firm/AVR/src/main.cppの`TCCR1B`はICES1=1(立ち上がり)+ICNC1(ノイズキャンセラ)で
    // RISINGエッジを使っている。CH32V003もこれに合わせてRISINGエッジを最終採用した。
    //
    // 【調査中の紆余曲折】GDBの`monitor halt`/`resume`を繰り返して`s_num`をポーリングする
    // 方法で実測したところ、本来60Hzのはずが約10Hzしか拾えていないように見え、一時的に
    // FALLINGエッジへ変更する等の対応をしたが、これはGDBでのポーリング自体が測定を歪めた
    // 誤りだった(割り込み駆動の測定をシングルコアCPU上でSWD halt/resumeを繰り返しながら
    // 見れば、halt中は本来の割り込みが発生しえないので当然の帰結)。`main.c`にUARTへ直接
    // 生イベント数を吐く`SendDiag()`(DIAG行)を追加し、GDBを一切使わず確認し直したところ、
    // RISING・FALLINGどちらも正しくキャプチャできていることが分かった。**実機のタイミングを
    // 疑うときはGDBでポーリングするより先にUART経由の生ログを使うこと**(12.4節にも記録)。
    //
    // その上で、オシロでは立ち下がり(フォトトランジスタが能動的に引き下げる、約50〜70us)の
    // 方が立ち上がり(プルアップ抵抗だけで持ち上げる受動的なCR時定数遷移、約500〜750us)より
    // 一桁速く見えたため、一度はFALLINGエッジを選び直した。しかし`SendDiag()`のUART生ログを
    // 60秒間ずつ両方の設定で採取して比較したところ、ノイズ棄却率(棄却数/生イベント数)は
    // RISINGが約4.8%、FALLINGが約9.2%とFALLINGの方が2倍近く高いという結果になった
    // (オシロで見えたFALLING波形には遷移直後にアンダーシュート/リンギングがあり、
    // 能動駆動で速い分オーバーシュートが出やすく、それが閾値を短時間に複数回跨いで
    // ノイズ棄却の増加につながっていると考えられる。遅くても単調に変化するRISINGの方が
    // かえってチャタリングが少ない)。「波形が速い方が良い」という見た目の直感だけで
    // 判断せず、実測データに基づいてRISINGエッジを最終採用した。
    TIM_ICInitTypeDef icInit = {0};
    icInit.TIM_Channel     = TIM_Channel_2;
    icInit.TIM_ICPolarity  = TIM_ICPolarity_Rising; // AVRのICES1=1(立ち上がり)に合わせる。実測でも優位
    icInit.TIM_ICSelection = TIM_ICSelection_DirectTI;
    icInit.TIM_ICPrescaler = TIM_ICPSC_DIV1;
    // IC2F[3:0]=1111: Fsampling=Fdts/32、N=8サンプル(このICで選べる最長の窓)。
    // 窓の長さは32/SystemCoreClock×8(10MHzクロック時で約25.6us)。RISING・FALLINGどちらも
    // UART経由の実測でこの設定で問題なく動くことを確認済み。より短い窓で十分かは未検証。
    icInit.TIM_ICFilter    = 0xF;
    TIM_ICInit(TIM2, &icInit);

    TIM_ITConfig(TIM2, TIM_IT_Update | TIM_IT_CC2, ENABLE);
    TIM_Cmd(TIM2, ENABLE);

    NVIC_InitTypeDef nvicInit = {0};
    nvicInit.NVIC_IRQChannel                   = TIM2_IRQn;
    nvicInit.NVIC_IRQChannelPreemptionPriority = 0;
    nvicInit.NVIC_IRQChannelSubPriority        = 0;
    nvicInit.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&nvicInit);
}

void TIM2_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));
void TIM2_IRQHandler(void)
{
    // ソフトウェアUART送信中もこの割り込みを止めない設計なので(SendFrame()のコメント参照)、
    // ISR自体の所要時間がそのまま送信中のビット幅の伸びに直結する。TIM_GetITStatus()/
    // TIM_ClearITPendingBit()等のSPL関数呼び出し(関数呼び出しオーバーヘッドがある)を避け、
    // レジスタに直接アクセスして最短経路にする。意味はSPL関数版と同一
    // (TIM_GetITStatus()はDMAINTENR側の有効チェックも行うが、この割り込みが呼ばれている
    // 時点で有効なのは自明なので省略できる)。
    uint16_t intfr = TIM2->INTFR;

    if (intfr & TIM_FLAG_Update)
    {
        TIM2->INTFR = (uint16_t)~TIM_FLAG_Update; // 該当ビットのみ書き込みクリア
        s_overflowCount++;
    }

    if (intfr & TIM_FLAG_CC2)
    {
        TIM2->INTFR = (uint16_t)~TIM_FLAG_CC2;
        s_totalCC2Events++;

        uint16_t cap       = (uint16_t)TIM2->CH2CVR;
        uint32_t timestamp = (s_overflowCount << 16) | cap;

        if (s_havePrev)
        {
            uint32_t diff = timestamp - s_prevTimestamp; // 符号なし減算なので1回のラップは正しく処理される

            if (diff >= s_noiseMinTicks)
            {
                s_sum += diff;
                s_num++;

                if (s_num >= TARGET_SAMPLES)
                {
                    s_snapSum   = s_sum;
                    s_snapNum   = s_num;
                    s_sum       = 0;
                    s_num       = 0;
                    s_dataReady = 1;
                }
            }
            else
            {
                s_rejectedCount++;
            }
            // diffがNOISE_MIN_TICKS未満のパルスは棄却するが、prevTimestampは更新して継続する
        }

        s_prevTimestamp = timestamp;
        s_havePrev      = 1;
    }
}

// フレームの組み立て自体はFreqLinkFrame.c(ハードウェア非依存、ネイティブユニットテスト済み)が行う。
// ここではできあがったバイト列をPD5からハードウェアUSART1で流すだけ。
// フレーム形式・チェックサムの仕様は ../PROTOCOL.md を参照。
//
// あえてTIM2割り込みは止めない。もし止めると、送信中(1フレーム分)にゼロクロスエッジが
// 来てもISRが処理されるまでキャプチャレジスタが次のエッジで上書きされてしまい、その回の
// diffが本来の2周期分の長さになって周波数計算に紛れ込む(移動平均で薄まるとはいえ実害はゼロ
// ではない)。ソフトウェアUART時代はこれとのトレードオフで「送信を犠牲にしてでも測定を守る」
// 設計にしていたが(ビットバンギング中にISRが割り込むとビット幅が数us伸び得た)、ハードウェア
// USART1のシフトレジスタは専用のボーレートジェネレータで自走するため、TIM2割り込みが
// `HwUartSendByte()`のTXEポーリング待ちに割り込んでも次バイトの投入が遅れるだけで、送出中の
// ビット自体が化けることは無い(UARTはバイトごとに独立してフレーミングされるため、バイト間の
// 遅延はプロトコル上無害)。つまり今はトレードオフ自体が消えており、両方とも守られている。
static void SendFrame(uint32_t freqX10000, uint16_t sampleCount)
{
    char   buf[32];
    size_t len = freqLinkBuildFrame(freqX10000, sampleCount, buf, sizeof(buf));

    for (size_t i = 0; i < len; i++)
    {
        HwUartSendByte((uint8_t)buf[i]);
    }
}

// 診断用(一時的): GDBでのhalt/resumeがTIM2の挙動に影響していないか疑わしいため、GDBを
// 一切使わずUART経由で直接、生イベント数・棄却数・オーバーフロー回数を確認できるようにする。
// "DIAG "で始まる行はFreqLinkParserのフレーム形式に一致しないので、ESP8266側では単なる
// 破棄対象になるだけで実害はない(チェックサムも付いていない完全な生ログ)。
static void SendDiag(void)
{
    const char prefix[] = "DIAG t=";
    for (size_t i = 0; prefix[i] != '\0'; i++)
    {
        HwUartSendByte((uint8_t)prefix[i]);
    }
    HwUartSendUint32(s_totalCC2Events);

    const char rPrefix[] = " r=";
    for (size_t i = 0; rPrefix[i] != '\0'; i++)
    {
        HwUartSendByte((uint8_t)rPrefix[i]);
    }
    HwUartSendUint32(s_rejectedCount);

    const char oPrefix[] = " o=";
    for (size_t i = 0; oPrefix[i] != '\0'; i++)
    {
        HwUartSendByte((uint8_t)oPrefix[i]);
    }
    HwUartSendUint32(s_overflowCount);

    HwUartSendByte('\r');
    HwUartSendByte('\n');
}

int main(void)
{
    ClockInit_TCXO();
    ComputeTimingConstants(); // SystemCoreClockが確定した直後に呼ぶ(TCXO/HSIどちらでも正しく動くように)
    GpioAfioInit();           // GPIOCのクロック有効化・PC2(TIM2 CH2入力)設定はここで完了
    HwUartInit(UART_BAUD);    // PD5(=Pin8、SWIOとbonding)をUSART1 TXとして初期化。以降SWDは使えなくなる
    Tim2CaptureInit();

    while (1)
    {
        if (s_dataReady)
        {
            uint32_t currentSum;
            uint16_t currentNum;

            NVIC_DisableIRQ(TIM2_IRQn);
            currentSum  = s_snapSum;
            currentNum  = s_snapNum;
            s_dataReady = 0;
            NVIC_EnableIRQ(TIM2_IRQn);

            if (s_lastNum == 0)
            {
                s_lastSum = currentSum;
                s_lastNum = currentNum;
            }

            // 今回50個+前回50個=計100個分で周波数を算出(firm/AVRと同じ移動平均の考え方)
            uint32_t totalSum = s_lastSum + currentSum;
            uint16_t totalNum = s_lastNum + currentNum;

            uint32_t freqX10000 = (uint32_t)(((uint64_t)s_tim2TickHz * 10000ULL * totalNum) / totalSum);

            SendFrame(freqX10000, currentNum);
            SendDiag(); // 診断用(一時的)。GDBを使わずUARTだけで生イベント数を確認する

            s_lastSum = currentSum;
            s_lastNum = currentNum;
        }
    }
}
