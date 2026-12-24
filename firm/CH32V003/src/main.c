// CH32V003J4M6 電源周波数センサー
//
// ゼロクロスパルスの立ち上がりをTCXO基準のTIM2入力キャプチャで捉え、有効な周期の累計と
// そのエッジのタイムスタンプを、REPORT_EVERY周期(約100ms)ごとにR行としてハードウェアUSART1で
// ホスト(ESP8266・Python送信)へ送る。周波数の計算と1秒の区切りはホストが自分の時計で行う。
// 棄却数・電圧低下・無信号などの状態は約1秒ごとにS行で送る。形式は ../PROTOCOL.md「累計報告行」参照。
// 設計の背景は SETUP.md、試行錯誤の経緯は BRINGUP_LOG.md(特に4〜5節)にある。
//
// ピン(J4M6、SOP8):
//   Pin1 PA1(OSCI) : TCXO 12MHz(HCMOS方形波)を直結。HSEバイパス・PLL不使用でSYSCLK=12MHz
//   Pin5 PC1       : 未使用
//   Pin6 PC2       : ゼロクロスパルス入力。AFIO_PCFR1.TIM2RM=01(部分リマップ1)でTIM2 CH2
//   Pin7 PC4       : 未使用
//   Pin8 PD1(SWIO)/PD4/PD5 : USART1 TX(74880bps)。ESP8266のRXへ。
//                     J4M6ではこの3つが同じ物理ピンなので、USART1を有効化した時点から
//                     SWD経由の通常アクセスはできない。そこで起動後SWIO_WINDOW_MSの間はUSART1を
//                     有効にせず、その間に電源を入れ直せば普通に書き込めるようにしている。手順は../README.md「書き込み」。
//                     `recover_swio`(電源を入れ直して消去)は、基板に載せたままだとコンデンサが3.3Vを保って
//                     効かないことがある(「成功」と出ても消えていない。BRINGUP_LOG.md 5.3節)。
//
// TCXOがロックできなければ周波数は測らず、ERR tcxo_lock_failed行だけを送り続ける
// (HSIフォールバックの精度不明な値をESP8266/MQTTへ流さないため)。

#include "ch32v00x.h"

#include "debug.h" // Delay_Init()/Delay_Ms(): TCXOの起動時間を実時間で待つために使う
#include "EdgeJudge.h"
#include "FreqLinkFrame.h"

// TCXO_HZはPA1に実際に入ってくるクロックの周波数。指定箇所はplatformio.iniのHSE_VALUEだけにしてある
// (SPLのUSART_Init()もHSE_VALUEでボーレートを計算するので、別々に持つと片方だけ更新し忘れて
// ボーレートや周波数がずれる。BRINGUP_LOG.md 1.2節(2))。
// 別の発振器を繋ぐ場合は`PLATFORMIO_BUILD_FLAGS="-DHSE_VALUE=10000000UL"`のように上書きする。
// 実クロックと合わないと、周波数の計算結果全体が(実クロック/指定値)倍ずれる。
#ifndef TCXO_HZ
#define TCXO_HZ            HSE_VALUE
#endif
// TCXO 12MHzを1/8分周して1.5MHzでカウントする。60Hzの1周期は約25000カウント
#define TIM2_PSC           7

// 【累計報告方式】(2026-11-25〜。以前のTCXO 1秒ゲート方式はBRINGUP_LOG.md 4.2節・5.4節とgitの履歴)
// 有効なエッジが続いている間を1つの区間(seg)とし、区間の開始エッジからの有効周期数nを数える。
// nがREPORT_EVERYの倍数になったエッジで (seg, n, そのエッジのタイムスタンプ) を送る。
// ホストは同じsegの2つの報告から 周波数 = Δn / Δts を整数で計算する(レシプロカル計測)。
// CH32V003では割り算をしない。1秒の区切りはホストの時計で決めるので、ホストの秒と位相がずれない。
// 起動直後・信号断・パルスの欠け(PULSE_GAP_MAX_MS超)のときは区間を張り直してsegを1増やす。
// ホストはsegをまたいで計算しない。
#define REPORT_EVERY       6

// S行(状態)を送る間隔(ms)。TIM2のオーバーフロー回数で数えるので、ちょうど1秒にはならない
// (1.5MHzでは22回=約0.96秒)。
#define STATUS_INTERVAL_MS 1000

// ESP8266はハードウェアUART0で受信する。UART0は送受信で同じボーレートしか使えず、TXはESP8266の
// 診断出力と兼用なので、ESP8266のROMブートローダと同じ74880bpsにしてある。
// HSE=12MHzではUSART1のBRR=160で、実ボーレートは75000bps(+0.16%)。
#define UART_BAUD          74880

// ゼロクロスパルスが来なくなった(フォトカプラ故障・配線断・AC側停電等)と判定するまでの時間(ms)。
// 判定中はS行にnosig=1と判定値を付ける。ESP8266側がNaN判定する時間(FreqLink.cppのFREQLINK_STALE_MS=3000ms)
// より少し長くして、NaNになった後も原因を区別できるようにしている。
#define NO_SIGNAL_TIMEOUT_MS       5000

// 有効なエッジの間隔がこれを超えたら、パルスが欠けた(短い信号断・ACをつないだ瞬間など)とみなし、
// 区間を張り直す(segを1増やす)。欠けたまま数え続けると、周期数だけ少なく時間はそのままになり、
// 周波数が低く出る(1秒ゲート方式のとき、パルス2つ欠けで60Hz→57.97Hzを実測)。
// 60Hzで1つ欠けると33.3ms、50Hzで1つ欠けると40msになる。一方、ノイズを有効エッジとして受理すると
// 直後の本物のエッジは棄却され、その次の本物までの間隔は 2周期−NOISE_MIN_MS 以下になる
// (棄却幅13msで50Hz:27ms、60Hz:20.3ms)。30msはその両方の間にある(超えるのは欠けたときだけ)。
// 棄却幅が10msだったときは50Hzで30ms弱になり、50Hz地域で一度これを超えて区間が切れた(PROTOCOL.md)。
// 広げると50Hzの1パルス欠け(40ms)に近づくので、30msのままにする。
#define PULSE_GAP_MAX_MS           30

// 前の有効エッジからこれ未満(ms)で来たエッジはノイズとして棄却する。60Hzの周期16.7msより短く、
// 50Hzの半周期(10ms)より十分長くする。50Hz地域では本物のエッジの10.1〜11.3ms後に余計なパルスが出て、
// 10msでは通ってしまい、1Hz近く外れた値や区間切れの原因になった(2026-11〜12、PROTOCOL.md)。
// 60Hzでも、余計なパルスを捨てる範囲が広がるだけで本物は捨てない(本物を捨てるのは76.9Hz超)。
#define NOISE_MIN_MS               13

// 起動してからUSART1(=Pin8をSWIOからTXに切り替える)を有効にするまでの待ち時間(ms)。
// 本番に近い基板では3.3VをESP8266と共有していて大きなコンデンサもあり、WCH-LinkEが電源を切って
// 入れ直す消去(recover_swio)が効かなかった(2026-11-25)。この時間内なら起動直後でもSWIOが
// 生きているので、基板の電源を入れ直してすぐ書き込めばよい。その分、CH32V003が再起動したときの
// フレームの欠けが延びる。
#define SWIO_WINDOW_MS             2000

// ウォッチドッグ(IWDG)の時間(ms、LSI 128kHzを1/128分周した約1kHzで数える)。S行を送るたびにリロードする。
// S行が出なくなれば(メインループでも割り込みでも、どこで止まっても)この時間で再起動し、BOOT行のrst=iwdgで分かる。
// S行の間隔(約0.96秒)に対して約4倍。LSIは個体・温度で数十%ずれるので、それでもS行の間隔を下回らない幅にしてある。
// 入れた経緯はBRINGUP_LOG.md 7.18節。
#define WATCHDOG_MS                4000

// TIM2の実効ティック周波数と、NOISE_MIN_MS未満のパルスをノイズとして棄却する閾値(ティック)。
// クロック源(TCXO or HSIフォールバック)が確定した後、main()冒頭で設定される。
static uint32_t s_tim2TickHz    = 0;
static uint32_t s_noiseMinTicks = 0;

// NO_SIGNAL_TIMEOUT_MS/STATUS_INTERVAL_MSを、TIM2のUpdate割り込み(オーバーフロー、
// ゼロクロス信号の有無に関わらず一定周期で発生する)の回数に換算した値。ComputeTimingConstants()で設定。
static uint32_t s_noSignalTimeoutOverflows = 0;
static uint32_t s_statusIntervalOverflows  = 0;

// --- TIM2キャプチャ: 16bit CCRをオーバーフロー回数で拡張する ---
//
// s_overflowCountと「直近有効キャプチャ時点のオーバーフロー回数」(s_lastCaptureOverflowCount)は、
// どちらもuint32_tのフル精度で持つ。経過時間はこの2つの符号なし減算で求めるので、
// s_overflowCountが何回ラップしても(約5.95年で1回)正しい。短時間差分用のtimestampは
// 上位16bitしか持たないので、長時間の経過判定には使わないこと(以前これで無信号を誤検知した。
// BRINGUP_LOG.md 4.3節)。
static volatile uint32_t s_overflowCount             = 0;
static volatile uint32_t s_lastCaptureOverflowCount  = 0;
static volatile uint32_t s_prevTimestamp = 0;
static volatile uint8_t  s_havePrev = 0;

// --- 区間の状態(ISRだけが更新する) ---
// タイムスタンプは(オーバーフロー回数<<16)|capの32bit値で、2^32ティック(1.5MHzで約47.7分)で
// ラップする。ホストは差を符号なし32bitの減算で求める。
static volatile uint8_t  s_segRunning   = 0;
static volatile uint32_t s_seg          = 0; // 区間の番号(起動後の最初の区間が1)
static volatile uint32_t s_segN         = 0; // 区間の開始エッジからの有効周期数
static volatile uint8_t  s_repCountdown = 0; // 次の報告まであと何周期か(割り算を避けるためのカウントダウン)
static uint32_t          s_resyncOverflows  = 0; // エッジの間隔がこれ以上(オーバーフロー回数)なら信号断とみなして張り直す
static uint32_t          s_pulseGapMaxTicks = 0; // 有効エッジの間隔がこれを超えたらパルス欠けとみなして張り直す

// --- main側へ渡す報告(REPORT_EVERY周期ごとに更新。main側はTIM2割り込みを止めて一括で読む) ---
static volatile uint32_t s_repSeg     = 0;
static volatile uint32_t s_repN       = 0;
static volatile uint32_t s_repTs      = 0;
static volatile uint8_t  s_repReady   = 0;
static volatile uint32_t s_repOverrun = 0; // mainが送る前に次の報告で上書きした回数(S行のrovr)

// 起動後にノイズとして棄却したパルスの累計(S行のrej)。
static volatile uint32_t s_rejected = 0;

// --- 入力がLowだった幅(S行のlwn/lws/lwmin/lwmax/lwx) ---
// PC817のLEDが点いている間、出力(PC2)はLowになる。その幅は、出力が切り替わるLED電流
// (= CTR とプルアップで決まる)で決まるので、CTRが年月で下がると縮む。基板を外さずにフォトカプラの
// 劣化を見るために送る(BRINGUP_LOG.md 6.7節)。周波数の計算には使わない。
// 同じ入力(TI2)をCH1でも立ち下がりで捕捉し、有効な立ち上がりのときに「直前の立ち下がり」からの幅を測る。
// 直前の立ち下がりが無い・区間の張り直し・幅が周期の1/4〜3/4の外なら測らずにs_lwBadを数える。
static volatile uint32_t s_lastFallTs = 0;
static volatile uint8_t  s_haveFall   = 0;
static volatile uint32_t s_lwN   = 0; // 以下4つは前回のS行から。mainがS行を送るたびに0に戻す
static volatile uint32_t s_lwSum = 0;
static volatile uint32_t s_lwMin = 0;
static volatile uint32_t s_lwMax = 0;
static volatile uint32_t s_lwBad = 0; // 起動後の累計

// --- エッジのずれの判定(S行のej/emax/eth、EdgeJudge.h) ---
// ISRだけが更新する。s_ejMaxはmainがS行を送るたびに0に戻す
static EdgeJudge         s_edgeJudge;
static volatile uint32_t s_ejCount = 0; // 起動後にずれと判定した周期の累計
static volatile uint32_t s_ejMax   = 0; // 前回のS行から、基準の中央値との差の最大(ティック)
static volatile uint32_t s_ejTh    = 0; // 今のしきい値(ティック、0=学習中)

// ISRから呼ぶ: 1周期を判定し、S行用の集計も更新する
static EdgeJudgeResult EdgeJudgePeriodCounted(uint32_t period, uint32_t *dev)
{
    EdgeJudgeResult r = edgeJudgePeriod(&s_edgeJudge, period, dev);
    if (*dev > s_ejMax)
    {
        s_ejMax = *dev;
    }
    if (r == EJ_JUMP)
    {
        s_ejCount++;
    }
    s_ejTh = edgeJudgeThreshold(&s_edgeJudge);
    return r;
}

// ずれと判定した周期で、Lowの幅も縮んでいたか(S行のejl/elw)。原因の切り分けのための記録で、判定には使わない。
// 家電の起動などで振幅が下がると、LEDが点くのは遅く消えるのは早くなるので、Lowの幅は必ず縮む。
// 系統の位相が本当に動いたときは両方のエッジが一緒に動くので、幅は変わらない(BRINGUP_LOG.md 7.7節)。
// 幅の基準は、ずれでない周期の幅の移動平均(1/64、60Hzで約1秒)。
#define LW_DIP_PER_MILLE 20 // 平均よりこれ(‰)以上縮んでいたら「振幅が落ちた」と数える
static uint32_t          s_lwAvgQ6   = 0; // Lowの幅の移動平均(1/64ティック単位、0=まだ無い)
static volatile uint32_t s_ejlCount  = 0; // 起動後に、ずれと判定し、幅も縮んでいた周期の累計
static volatile uint32_t s_elwMax    = 0; // 前回のS行から、ずれと判定した周期の |幅-平均| の最大(ティック)

static void EdgeJudgeLowWidth(EdgeJudgeResult r, uint32_t timestamp, uint32_t period)
{
    uint32_t lw = timestamp - s_lastFallTs;
    if (!s_haveFall || lw * 4u < period || lw * 4u > period * 3u)
    {
        return; // 幅を測れない周期(lwxと同じ条件)
    }
    if (r != EJ_JUMP)
    {
        // ずれでない周期(学習中も含む)で平均を追う
        s_lwAvgQ6 = (s_lwAvgQ6 == 0) ? (lw << 6) : (s_lwAvgQ6 + lw - (s_lwAvgQ6 >> 6));
        return;
    }
    if (s_lwAvgQ6 == 0)
    {
        return;
    }
    uint32_t avg = s_lwAvgQ6 >> 6;
    uint32_t d   = lw >= avg ? lw - avg : avg - lw;
    if (d > s_elwMax)
    {
        s_elwMax = d;
    }
    if (lw * 1000u < avg * (1000u - LW_DIP_PER_MILLE))
    {
        s_ejlCount++;
    }
}

// 最後にS行を送った時点のs_overflowCount(送信間隔の判定用、フル精度)。
static uint32_t s_lastStatusOverflow = 0;

// SDKのGPIO_PinRemapConfig()は無条件に"tmpreg |= ~DBGAFR_SDI_MASK"を実行し、AFIO_PCFR1の
// SWCFG[2:0](bit26:24)に未定義パターンの"111"を書き込む副作用がある。同じCH32V003J4M6で
// デバッグピン絡みの書き込みが原因でWCH-LinkEから書けなくなった実例(cnlohr/ch32fun issue #484)が
// あるため、GPIO_PinRemapConfig()の直後は必ずSWCFGを既知の安全な値(000=SWD有効)に書き戻す。
static void RestoreSwdConfig(void)
{
    AFIO->PCFR1 &= ~((uint32_t)0x7 << 24); // SWCFG[2:0] = 000
}

// TCXOをOSC_IN(PA1)に直結してHSEバイパスモードでSYSCLKに使う。
// PLLは使わない(TCXOのppm精度をそのままタイマークロックに反映するため)。
static uint8_t ClockInit_TCXO(void)
{
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_AFIO, ENABLE);
    GPIO_PinRemapConfig(GPIO_Remap_PA1PA2, ENABLE); // PA1/PA2をGPIOから発振器用途に切り替える
    RestoreSwdConfig();

    RCC_HSEConfig(RCC_HSE_Bypass);

    // RCC_WaitForHSEStartUp()の既定タイムアウトは起動直後のHSI 48MHz基準で2〜3ms程度しかなく、
    // TCXO(ECS-TXO-3225-120-TR)の起動時間max 2.0msに対してぎりぎりなので、実時間で待ってから確認する。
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

        // Delay_Init()の較正値は呼び出し時点のSystemCoreClock基準なので、クロック切替後に較正し直す
        // (48MHz較正のままTCXO 12MHzで動くと、Delay_Ms()の待ち時間が4倍に伸びる)。
        Delay_Init();
        return 1;
    }

    // READYにならなかった(TCXO未実装/未起動)。内蔵クロック(HSI+PLL 48MHz)のまま戻り、
    // 呼び出し元(main())が周波数観測自体を止める。
    return 0;
}

// ClockInit_TCXO()の後(SystemCoreClockが確定した後)に呼ぶこと。
static void ComputeTimingConstants(void)
{
    s_tim2TickHz    = SystemCoreClock / (TIM2_PSC + 1);
    s_noiseMinTicks = (uint32_t)(((uint64_t)s_tim2TickHz * NOISE_MIN_MS) / 1000ULL);

    // 1回のTIM2オーバーフロー(Update割り込み)が示す時間は65536/s_tim2TickHz秒。
    // ms単位のタイムアウト/報告間隔をオーバーフロー回数に変換する。
    s_noSignalTimeoutOverflows =
        (uint32_t)(((uint64_t)s_tim2TickHz * NO_SIGNAL_TIMEOUT_MS) / 65536ULL / 1000ULL);
    s_statusIntervalOverflows =
        (uint32_t)(((uint64_t)s_tim2TickHz * STATUS_INTERVAL_MS) / 65536ULL / 1000ULL);

    // 32bitタイムスタンプの差(diff)は約47.7分の信号断で一周し、PULSE_GAP_MAX_MSの判定をすり抜けうる。
    // そこで、フル精度のオーバーフロー回数でも見て、エッジの間隔が2秒を超えたら必ず張り直す。
    s_resyncOverflows  = (uint32_t)(((uint64_t)s_tim2TickHz * 2ULL) / 65536ULL);
    s_pulseGapMaxTicks = (uint32_t)(((uint64_t)s_tim2TickHz * PULSE_GAP_MAX_MS) / 1000ULL);
}

static void GpioAfioInit(void)
{
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOC, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM2, ENABLE);

    // PC2: ゼロクロスパルス入力(TIM2 CH2, 部分リマップ1でPC2に来る)。
    // 信号源はオープンコレクタのフォトトランジスタ+外付けプルアップ抵抗なので、内部プルアップは
    // 使わない(二重にプルアップするとRC時定数が変わる。旧firm/AVRも同じ)。
    GPIO_InitTypeDef gpioInit = {0};
    gpioInit.GPIO_Pin  = GPIO_Pin_2;
    gpioInit.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOC, &gpioInit);
    GPIO_PinRemapConfig(GPIO_PartialRemap1_TIM2, ENABLE); // TIM2 CH2 -> PC2
    RestoreSwdConfig();

#ifdef REJECT_TRIG
    // デバッグ用(env:rejtrig だけ): 棄却したエッジでPC4(J4M6のPin7)をHighにし、次に受理したエッジでLowに戻す。
    // オシロの単発トリガにして、棄却されたパルスの波形をPC2側で見るためのもの。本番ビルドには入らない。
    gpioInit.GPIO_Pin   = GPIO_Pin_4;
    gpioInit.GPIO_Mode  = GPIO_Mode_Out_PP;
    gpioInit.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOC, &gpioInit);
    GPIOC->BCR = GPIO_Pin_4;
#endif
}

// USART1(TX=PD5、デフォルト位置なのでAFIOリマップ不要)を初期化する。J4M6ではPD5がSWIOと
// 同じPin8なので、これを呼んだ時点でSWD経由の通常アクセスはできなくなる(冒頭のピン説明参照)。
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

    // 立ち上がりエッジでキャプチャする(旧firm/AVRのICES1=1と同じ)。立ち下がりの方がオシロでは速く見えるが、
    // 遷移直後のリンギングで棄却率が約2倍(RISING 4.8%/FALLING 9.2%)になった(SETUP.md 6節)。
    TIM_ICInitTypeDef icInit = {0};
    icInit.TIM_Channel     = TIM_Channel_2;
    icInit.TIM_ICPolarity  = TIM_ICPolarity_Rising;
    icInit.TIM_ICSelection = TIM_ICSelection_DirectTI;
    icInit.TIM_ICPrescaler = TIM_ICPSC_DIV1;
    // IC2F=0xF(Fdts/32・N=8サンプル、約25.6us、このICで選べる最長の窓)。本番PCBで検証済みの値
    // (棄却率0.53〜1.58%)。AVRのICNC1相当の0x2にすると本番PCBで棄却率が約18%に悪化した(BRINGUP_LOG.md 4.4節)。
    icInit.TIM_ICFilter    = 0xF;
    TIM_ICInit(TIM2, &icInit);

    // 同じ入力(TI2)をCH1でも立ち下がりで捕捉する(Lowの幅を測るため、s_lwNの説明参照)。
    // IndirectTI = CC1S=10(IC1をTI2に割り当てる)。デジタルフィルタはTI2側(IC2F)で、CH2と同じ信号を見る。
    // IC1Fはこの割り当てでは使われないはずだが、念のため同じ0xFにしておく。
    icInit.TIM_Channel     = TIM_Channel_1;
    icInit.TIM_ICPolarity  = TIM_ICPolarity_Falling;
    icInit.TIM_ICSelection = TIM_ICSelection_IndirectTI;
    TIM_ICInit(TIM2, &icInit);

    TIM_ITConfig(TIM2, TIM_IT_Update | TIM_IT_CC1 | TIM_IT_CC2, ENABLE);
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
    // 計測の割り込みなので、SPL関数(TIM_GetITStatus()等)を使わずレジスタに直接アクセスして最短にする。
    // 意味はSPL関数版と同じ(DMAINTENR側の有効チェックは、この割り込みが呼ばれた時点で自明なので省く)。
    uint16_t intfr = TIM2->INTFR;

    if (intfr & TIM_FLAG_Update)
    {
        TIM2->INTFR = (uint16_t)~TIM_FLAG_Update; // 該当ビットのみ書き込みクリア
        s_overflowCount++;
    }

    if (intfr & TIM_FLAG_CC1)
    {
        // 立ち下がり: 時刻を覚えるだけ。オーバーフローの補正はCC2と同じ(下のコメント参照)
        TIM2->INTFR = (uint16_t)~TIM_FLAG_CC1;
        uint16_t cap = (uint16_t)TIM2->CH1CVR;
        uint32_t oc  = s_overflowCount;
        if ((intfr & TIM_FLAG_Update) && cap >= 0x8000)
        {
            oc--;
        }
        s_lastFallTs = (oc << 16) | cap;
        s_haveFall   = 1;
    }

    if (intfr & TIM_FLAG_CC2)
    {
        TIM2->INTFR = (uint16_t)~TIM_FLAG_CC2;

        uint16_t cap = (uint16_t)TIM2->CH2CVR;
        // 同じ割り込みでUpdateも処理した(=s_overflowCountを今増やした)場合、capが大きい値なら
        // キャプチャはオーバーフローの直前に起きている。そのままだとタイムスタンプが65536ティック
        // (約43.7ms)未来にずれるので1回分戻す(capが小さければオーバーフロー後のキャプチャ)。
        // INTFRを読んだ時点でCC2が立っている=キャプチャはそれより前なので、この判定だけで足りる。
        uint32_t oc = s_overflowCount;
        if ((intfr & TIM_FLAG_Update) && cap >= 0x8000)
        {
            oc--;
        }
        // ここでocの下位16bitだけを使うのは意図的。このtimestampはエッジ間の差分と、ホストが計算する
        // 報告間の差分(どちらも2^32ティックより十分短い)にしか使わないので、相対差分が合っていれば十分であり、
        // 長時間の経過判定(無信号検知・区間の張り直し)には使わない。長時間側はフル精度のocを保持する。
        uint32_t timestamp = (oc << 16) | cap;

        if (s_havePrev)
        {
            uint32_t diff = timestamp - s_prevTimestamp; // 符号なし減算なので1回のラップは正しく処理される

            if (diff >= s_noiseMinTicks)
            {
                // 正当なデータだった場合のみ基準点を更新する(旧firm/AVRのpreCapと同じ)。
                // 棄却したイベントで基準点を進めると、直後の本物のエッジまでの距離が本来の周期より
                // 短く見え、正しい周期まで連鎖的に棄却される(または疑似エッジ基準で誤って受理される)。
#ifdef REJECT_TRIG
                GPIOC->BCR = GPIO_Pin_4;
#endif
                uint32_t prevOc = s_lastCaptureOverflowCount;
                s_prevTimestamp = timestamp;
                s_lastCaptureOverflowCount = oc; // 切り捨てないフル精度の値を保持

                // diffは下位32bitの差なので長い断では折り返すが、その場合はフル精度の判定で張り直される
                uint8_t gap = (oc - prevOc) > s_resyncOverflows || diff > s_pulseGapMaxTicks;

                // エッジのずれの判定(EdgeJudge.h)。diffが1周期として正しいとき(断・欠けでない)だけ判定する
                EdgeJudgeResult ejr = EJ_NOT_READY;
                if (gap)
                {
                    edgeJudgeRestart(&s_edgeJudge);
                }
                else
                {
                    uint32_t dev;
                    ejr = EdgeJudgePeriodCounted(diff, &dev);
                    EdgeJudgeLowWidth(ejr, timestamp, diff);
                }

#ifdef EDGE_CUT
                // ずれた(またはまだ判定できない)エッジは使わず、区間を止める。次に判定を通ったエッジから
                // 新しい区間を始める。ずれたエッジを区切りにした秒も、またいだ秒も、ホストは区間の切れ目として出さない
                uint8_t useEdge = (ejr == EJ_NORMAL);
#else
                // 観測だけ(既定): 判定結果は数えるだけで、区間・報告の扱いは判定を入れる前と同じ
                uint8_t useEdge = 1;
                (void)ejr;
#endif
                if (!useEdge)
                {
                    s_segRunning = 0;
                }
                else if (!s_segRunning || gap)
                {
                    // 初回、信号断、またはパルスが欠けた(EDGE_CUTなら、ずれの後も): このエッジから新しい区間を始める
                    s_seg++;
                    s_segN         = 0;
                    s_repCountdown = 0;
                    s_segRunning   = 1;
                }
                else
                {
                    s_segN++;

                    // Lowの幅 = このエッジ - 直前の立ち下がり。diff(1周期)の1/4〜3/4に入るものだけ数える
                    // (60Hzでふだん約44%)。掛け算だけで判定し、割り算はしない
                    uint32_t lw = timestamp - s_lastFallTs;
                    if (s_haveFall && lw * 4u >= diff && lw * 4u <= diff * 3u)
                    {
                        if (s_lwN == 0 || lw < s_lwMin)
                        {
                            s_lwMin = lw;
                        }
                        if (lw > s_lwMax)
                        {
                            s_lwMax = lw;
                        }
                        s_lwSum += lw;
                        s_lwN++;
                    }
                    else
                    {
                        s_lwBad++;
                    }
                }
                s_haveFall = 0; // 同じ立ち下がりを次の周期で使い回さない

                if (useEdge)
                {
                    if (s_repCountdown == 0)
                    {
                        // 区間の開始エッジと、そこからREPORT_EVERY周期ごとのエッジで報告する
                        if (s_repReady)
                        {
                            s_repOverrun++; // mainがまだ送っていない(通常は起きない。値は累計なのでホストは困らない)
                        }
                        s_repSeg       = s_seg;
                        s_repN         = s_segN;
                        s_repTs        = timestamp;
                        s_repReady     = 1;
                        s_repCountdown = REPORT_EVERY;
                    }
                    s_repCountdown--;
                }
            }
            else
            {
                // prevTimestampは更新しない(上のコメント参照)。
                s_rejected++;
#ifdef REJECT_TRIG
                GPIOC->BSHR = GPIO_Pin_4;
#endif
            }
        }
        else
        {
            s_prevTimestamp = timestamp;
            s_lastCaptureOverflowCount = oc; // 初回キャプチャも同様にフル精度で記録
            s_havePrev      = 1;
            // ゲートの開始は次の有効エッジ(上のif側)で行う
        }
    }
}

// R行・S行の組み立て自体はFreqLinkFrame.c(ハードウェア非依存、ネイティブユニットテスト済み)が行う。
// ここではできあがったバイト列をPD5からハードウェアUSART1で流すだけ。
// 形式・チェックサムの仕様は ../PROTOCOL.md「累計報告行」を参照。
//
// 送信中もTIM2割り込みは止めない。止めると送信中に来たエッジのキャプチャが次のエッジで上書きされ、
// 2周期分のdiffが計算に紛れ込む。USART1のシフトレジスタは専用のボーレートジェネレータで自走するので、
// 割り込みでTXE待ちが遅れても次バイトの投入が遅れるだけで、送出中のビットは化けない。
static void HwUartSendBuf(const char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        HwUartSendByte((uint8_t)buf[i]);
    }
}

static void SendReport(uint32_t seg, uint32_t n, uint32_t ts)
{
    char buf[48];
    HwUartSendBuf(buf, freqLinkBuildReport(seg, n, ts, buf, sizeof(buf)));
}

static void SendStatus(const FreqLinkStatus *st)
{
    // 全キーが最大値(10桁)でも収まる大きさ(285バイト)。リンカのスタック確保が256バイトしかないのでstaticに置く
    static char buf[288];
    HwUartSendBuf(buf, freqLinkBuildStatus(st, buf, sizeof(buf)));
}

static void HwUartSendStr(const char *s)
{
    for (size_t i = 0; s[i] != '\0'; i++)
    {
        HwUartSendByte((uint8_t)s[i]);
    }
}

// TCXOがロックできなかった場合に呼ぶ。ClockInit_TCXO()が0を返した状態で呼ばれる想定で、
// SystemCoreClockはHSIフォールバック値(48000000)のまま。"ERR "で始まる行はFreqLinkParserの
// フレーム形式に一致しないので、ESP8266側では単なる破棄対象になるだけで実害はない。
static void SendTcxoError(void)
{
    HwUartSendStr("ERR tcxo_lock_failed clk=");
    HwUartSendUint32(SystemCoreClock);
    HwUartSendByte('\r');
    HwUartSendByte('\n');
}

// 起動時に読み取ったリセット原因(RCC_RSTSCKRのフラグ)。main()の最初で読み、フラグはクリアする
// (クリアしないと次のリセットでも前回の原因が残って重なって見えるため)。
static uint8_t s_rstPin, s_rstPor, s_rstSft, s_rstIwdg, s_rstWwdg, s_rstLpwr;

static void CaptureResetCause(void)
{
    s_rstPin  = RCC_GetFlagStatus(RCC_FLAG_PINRST)  != RESET;
    s_rstPor  = RCC_GetFlagStatus(RCC_FLAG_PORRST)  != RESET;
    s_rstSft  = RCC_GetFlagStatus(RCC_FLAG_SFTRST)  != RESET;
    s_rstIwdg = RCC_GetFlagStatus(RCC_FLAG_IWDGRST) != RESET;
    s_rstWwdg = RCC_GetFlagStatus(RCC_FLAG_WWDGRST) != RESET;
    s_rstLpwr = RCC_GetFlagStatus(RCC_FLAG_LPWRRST) != RESET;
    RCC_ClearFlag();
}

// rst=の値: 立っていたフラグ名を'+'でつなぐ(例: "por+pin")。1つも無ければ"none"
static void SendResetCause(void)
{
    uint8_t any = 0;
    struct { uint8_t on; const char *name; } flags[] = {
        {s_rstPor, "por"}, {s_rstPin, "pin"}, {s_rstSft, "sft"},
        {s_rstIwdg, "iwdg"}, {s_rstWwdg, "wwdg"}, {s_rstLpwr, "lpwr"},
    };
    for (unsigned i = 0; i < sizeof(flags) / sizeof(flags[0]); i++)
    {
        if (!flags[i].on)
        {
            continue;
        }
        if (any)
        {
            HwUartSendByte('+');
        }
        HwUartSendStr(flags[i].name);
        any = 1;
    }
    if (!any)
    {
        HwUartSendStr("none");
    }
}

// 起動直後(TCXOロック成功・計測開始直前)に1回だけ送る。clk=/icf=はビルド時固定値だが、SWD無しでも
// 「このデバイスは今どの設定で動いているか」を確認できるようにする。この行が出ること自体が
// 「CH32V003が(再)起動した」という通知にもなり、rst=で何によるリセットかが分かる
// (電源の瞬断・電圧低下による再起動を、SWD無しで見分けるため)。
static void SendBootAnnounce(void)
{
    HwUartSendStr("BOOT clk=");
    HwUartSendUint32(SystemCoreClock);
    HwUartSendStr(" icf=");
    HwUartSendUint32((TIM2->CHCTLR1 >> 12) & 0xF);
    // target=は旧TARGET_SAMPLES方式の値で、今は0を送る(ESP8266側はtarget=を必須として解析するので欄自体は残す)
    HwUartSendStr(" target=0");
    HwUartSendStr(" rst=");
    SendResetCause();
    // R行のtsの単位(TIM2のティック周波数)と、何周期ごとに報告するか。ホストは周波数の計算に使う
    HwUartSendStr(" tick=");
    HwUartSendUint32(s_tim2TickHz);
    HwUartSendStr(" rep=");
    HwUartSendUint32(REPORT_EVERY);
    HwUartSendByte('\r');
    HwUartSendByte('\n');
}

// 電源電圧低下の監視(PVD)。POR/PDRの閾値(下降2.3〜2.66V)まで落ちない浅い電圧低下を数える。
// 下降2.9V(PLS=001、上昇3.05V)を下回った回数をS行のpvdで送り、rst=porの再起動が「3.3Vレール全体の揺れ」か
// 「給電経路の瞬断」かを切り分けられるようにする。PVD割り込みはTIM2より低い優先度にして計測に影響させない。
static volatile uint32_t s_pvdLowCount;

void PVD_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));
void PVD_IRQHandler(void)
{
    if (EXTI_GetITStatus(EXTI_Line8) != RESET)
    {
        s_pvdLowCount++;
        EXTI_ClearITPendingBit(EXTI_Line8);
    }
}

static void PvdInit(void)
{
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_PWR, ENABLE);
    PWR_PVDLevelConfig(PWR_PVDLevel_MODE1); // 下降2.9V/上昇3.05V(SDKのマクロ名PWR_PVDLevel_3V1は上昇側の目安)
    PWR_PVDCmd(ENABLE);

    // PVDO(VDD<閾値で1)の立ち上がり=VDDが閾値を下回った瞬間で割り込む
    EXTI_InitTypeDef extiInit = {0};
    extiInit.EXTI_Line    = EXTI_Line8;
    extiInit.EXTI_Mode    = EXTI_Mode_Interrupt;
    extiInit.EXTI_Trigger = EXTI_Trigger_Rising;
    extiInit.EXTI_LineCmd = ENABLE;
    EXTI_Init(&extiInit);
    EXTI_ClearITPendingBit(EXTI_Line8);

    NVIC_InitTypeDef nvicInit = {0};
    nvicInit.NVIC_IRQChannel                   = PVD_IRQn;
    nvicInit.NVIC_IRQChannelPreemptionPriority = 1; // TIM2(0)より低い
    nvicInit.NVIC_IRQChannelSubPriority        = 1;
    nvicInit.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&nvicInit);
}

// 計測を始めた後で動かす。SWIO_WINDOW_MSの書き込み窓やTCXOエラーのループでは動かさない
// (IWDGはリセットでしか止まらないので、エラーのループで動かすと再起動を繰り返すだけになる)。
static void WatchdogInit(void)
{
    RCC_LSICmd(ENABLE);
    while (RCC_GetFlagStatus(RCC_FLAG_LSIRDY) == RESET)
    {
    }
    IWDG_WriteAccessCmd(IWDG_WriteAccess_Enable);
    IWDG_SetPrescaler(IWDG_Prescaler_128);
    IWDG_SetReload(WATCHDOG_MS); // 1カウント≒1ms。上限4095
    IWDG_ReloadCounter();
    IWDG_Enable();
}

int main(void)
{
    CaptureResetCause(); // 他の初期化より前に読む
    uint8_t tcxoLocked = ClockInit_TCXO();
    Delay_Ms(SWIO_WINDOW_MS); // この間はPin8がSWIOのままなので書き込める(SWIO_WINDOW_MSの説明参照)

#ifdef INPUT_MIRROR
    // デバッグ用(env:inmirror だけ): PC2(Pin6)の入力値をPC4(Pin7)にひたすら写す。計測・UARTは動かさない。
    // オシロでPC2の電圧とPC4を同時に見て、PC4が切り替わった瞬間のPC2の電圧から入力のしきい値と
    // ヒステリシスを測るためのもの(TIM2のデジタルフィルタより前、ピンの入力回路そのものの判定が見える)。
    // UARTを初期化しないのでPin8はSWIOのまま残り、recover_swio無しで書き戻せる。
    // Pin6とPin7は隣り合っているので、PC4は一番遅い出力速度にして飛び込みを減らす。
    GpioAfioInit();
    {
        GPIO_InitTypeDef gpioInit = {0};
        gpioInit.GPIO_Pin   = GPIO_Pin_4;
        gpioInit.GPIO_Mode  = GPIO_Mode_Out_PP;
        gpioInit.GPIO_Speed = GPIO_Speed_2MHz;
        GPIO_Init(GPIOC, &gpioInit);
    }
    __disable_irq();
    while (1)
    {
        GPIOC->BSHR = (GPIOC->INDR & GPIO_Pin_2) ? GPIO_Pin_4 : ((uint32_t)GPIO_Pin_4 << 16);
    }
#endif

    HwUartInit(UART_BAUD); // PD5(=Pin8、SWIOと同じピン)をUSART1 TXとして初期化。以降SWDは使えなくなる

    if (!tcxoLocked)
    {
        // TCXOがロックできないまま計測を続けると、HSIフォールバック(RC発振、精度未保証)基準の
        // 精度不明な値をそのままESP8266/MQTT側へ送ってしまう。周波数観測自体を行わず、
        // 一定間隔でエラーを送り続けるだけのループに入る(本来の運用ではここに到達しない想定)。
        while (1)
        {
            SendTcxoError();
            Delay_Ms(1000);
        }
    }

    ComputeTimingConstants(); // SystemCoreClockが確定した直後に呼ぶ
    edgeJudgeInit(&s_edgeJudge);
    GpioAfioInit();           // GPIOCのクロック有効化・PC2(TIM2 CH2入力)設定はここで完了
    Tim2CaptureInit();
    SendBootAnnounce();
    PvdInit();
    WatchdogInit();

    while (1)
    {
        if (s_repReady)
        {
            NVIC_DisableIRQ(TIM2_IRQn);
            uint32_t seg = s_repSeg;
            uint32_t n   = s_repN;
            uint32_t ts  = s_repTs;
            s_repReady   = 0;
            NVIC_EnableIRQ(TIM2_IRQn);

            SendReport(seg, n, ts);
        }

        // s_overflowCount・s_lastCaptureOverflowCount・s_havePrevは1回の割り込み禁止窓でまとめて読む。
        // 別々に読むと、間にISRが有効キャプチャを処理して「新しいlastCapture」と「古いoverflow」の
        // 組み合わせになり、差がほぼUINT32_MAXになって無信号を誤検知する(BRINGUP_LOG.md 4.3節)。
        NVIC_DisableIRQ(TIM2_IRQn);
        uint32_t overflowSnapshot    = s_overflowCount;
        uint32_t lastCaptureSnapshot = s_lastCaptureOverflowCount;
        uint32_t havePrevSnapshot    = s_havePrev;
        uint32_t rejected            = s_rejected;
        uint32_t overrun             = s_repOverrun;
        NVIC_EnableIRQ(TIM2_IRQn);

        if (overflowSnapshot - s_lastStatusOverflow >= s_statusIntervalOverflows)
        {
            // Lowの幅の集計は、読んだら0に戻す(次のS行までの分を新しく数える)
            NVIC_DisableIRQ(TIM2_IRQn);
            uint32_t lwN = s_lwN, lwSum = s_lwSum, lwMin = s_lwMin, lwMax = s_lwMax, lwBad = s_lwBad;
            uint32_t ejCount = s_ejCount, ejMax = s_ejMax, ejTh = s_ejTh;
            uint32_t ejlCount = s_ejlCount, elwMax = s_elwMax;
            s_ejMax = 0;
            s_elwMax = 0;
            s_lwN = 0;
            s_lwSum = 0;
            s_lwMin = 0;
            s_lwMax = 0;
            NVIC_EnableIRQ(TIM2_IRQn);

            // uint32_tの符号なし減算なので、overflowSnapshotがラップしても差は正しい
            uint32_t sinceCapture = overflowSnapshot - lastCaptureSnapshot;

            FreqLinkStatus st = {0};
            st.rej   = rejected;
            st.pvd   = s_pvdLowCount; // 32bitアライン済みの読み出しは1命令なので割り込み禁止は不要
            st.rovr  = overrun;
            st.nosig = sinceCapture >= s_noSignalTimeoutOverflows;
            st.lwn   = lwN;
            st.lws   = lwSum;
            st.lwmin = lwMin;
            st.lwmax = lwMax;
            st.lwx   = lwBad;
            st.ej    = ejCount;
            st.emax  = ejMax;
            st.eth   = ejTh;
            st.ejl   = ejlCount;
            st.elw   = elwMax;
            // 判定に使った実測値(意味はPROTOCOL.mdのERR no_zerocross_signal)。CH32V003の内部状態は
            // UART以外に知る手段が無く、本番で無信号になったときに「本当に信号が来ていない」のか
            // 「判定側の不具合」なのかを見分けるために付ける。nosig=1のときだけ送られる
            st.sc  = sinceCapture;
            st.th  = s_noSignalTimeoutOverflows;
            st.oc  = overflowSnapshot;
            st.lco = lastCaptureSnapshot;
            st.hp  = havePrevSnapshot;
            SendStatus(&st);
            IWDG_ReloadCounter();
            s_lastStatusOverflow = overflowSnapshot;
        }
    }
}
