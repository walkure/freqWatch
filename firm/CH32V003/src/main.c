// CH32V003J4M6 電源周波数センサー
//
// ゼロクロスパルスの周期をTCXO基準のTIM2入力キャプチャで測り、TCXOで刻んだ1秒ごとに
// 1フレームをハードウェアUSART1でESP8266へ送る。フレーム形式・診断行は ../PROTOCOL.md 参照。
// 設計の背景は SETUP.md、試行錯誤の経緯は BRINGUP_LOG.md(特に4節)にある。
//
// ピン(J4M6、SOP8):
//   Pin1 PA1(OSCI) : TCXO 12MHz(HCMOS方形波)を直結。HSEバイパス・PLL不使用でSYSCLK=12MHz
//   Pin5 PC1       : 未使用
//   Pin6 PC2       : ゼロクロスパルス入力。AFIO_PCFR1.TIM2RM=01(部分リマップ1)でTIM2 CH2
//   Pin7 PC4       : 未使用
//   Pin8 PD1(SWIO)/PD4/PD5 : USART1 TX(74880bps)。ESP8266のRXへ。
//                     J4M6ではこの3つが同じ物理ピンなので、USART1を有効化した時点から
//                     SWD経由の通常アクセスはできない。そこで起動後SWIO_WINDOW_MSの間はUSART1を
//                     有効にせず、その間に電源を入れ直せば普通に書き込めるようにしている。
//                     WCH-LinkEだけから給電しているなら`wlink erase --method power-off`
//                     (`pio run -e genericCH32V003J4M6 -t recover_swio`)で消去してからでも書ける(BRINGUP_LOG.md 1.8節)。
//
// TCXOがロックできなければ周波数は測らず、ERR tcxo_lock_failed行だけを送り続ける
// (HSIフォールバックの精度不明な値をESP8266/MQTTへ流さないため)。

#include "ch32v00x.h"

#include "debug.h" // Delay_Init()/Delay_Ms(): TCXOの起動時間を実時間で待つために使う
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

// 【1秒ゲート方式】TCXO基準の1秒ごと(TIM2ティックでs_tim2TickHz間隔の固定グリッド)に1フレーム送る。
// 各フレームは「前フレームの終端エッジ」から「ゲート境界以降の最初の有効エッジ」までの区間で、
// 区間内の有効周期数k(60Hzで59〜61)と区間長[ティック]から周波数=k/区間長を求める(レシプロカル計測)。
// 境界のエッジを前後のフレームで共有するので、全ての周期がちょうど1つのフレームに入り、
// 端数の波を捨てることはない。グリッドはTCXOで刻むので、ESP8266(NTP)の秒とのずれは
// TCXOの偏差(ppmオーダー、数日で1秒程度)だけになり、ESP8266側の保留キューで吸収できる。
// freq_x10000は今回+前回フレーム(連続した約2秒の区間)を合わせて算出する。
// ゲートを張り直した直後(起動直後・信号が戻った直後)の1区間はフレームを送らない。

// ESP8266はハードウェアUART0で受信する。UART0は送受信で同じボーレートしか使えず、TXはESP8266の
// 診断出力と兼用なので、ESP8266のROMブートローダと同じ74880bpsにしてある。
// HSE=12MHzではUSART1のBRR=160で、実ボーレートは75000bps(+0.16%)。
#define UART_BAUD          74880

// ゼロクロスパルスが来なくなった(フォトカプラ故障・配線断・AC側停電等)と判定するまでの時間(ms)と、
// 判定後にERR行を再送する間隔(ms)。ESP8266側がNaN判定する時間(FreqLink.cppのFREQLINK_STALE_MS=3000ms)
// より少し長くして、NaNになった後も原因を区別できるようにしている。
#define NO_SIGNAL_TIMEOUT_MS       5000
#define NO_SIGNAL_REPORT_INTERVAL_MS 1000

// 有効なエッジの間隔がこれを超えたら、パルスが欠けた(短い信号断・ACをつないだ瞬間など)とみなし、
// ゲートを張り直す(張り直し直後の区間は送らない)。欠けたまま区間を確定すると、周期数だけ少なく
// 区間長はそのままのフレームになり、周波数が低く出る(パルス2つ欠けで60Hz→57.97Hzを実測)。
// 60Hzで1つ欠けると33.3ms、50Hzで1つ欠けると40msになる。一方、ノイズを有効エッジとして受理した
// 直後の本物のエッジは10ms棄却で落ちるので、50Hzでは間隔が最大で20+10=30ms弱まで延びうる。
// 30msはその両方の間にある(超えるのは欠けたときだけ)。
#define PULSE_GAP_MAX_MS           30

// 起動してからUSART1(=Pin8をSWIOからTXに切り替える)を有効にするまでの待ち時間(ms)。
// 本番に近い基板では3.3VをESP8266と共有していて大きなコンデンサもあり、WCH-LinkEが電源を切って
// 入れ直す消去(recover_swio)が効かなかった(2026-11-25)。この時間内なら起動直後でもSWIOが
// 生きているので、基板の電源を入れ直してすぐ書き込めばよい。その分、CH32V003が再起動したときの
// フレームの欠けが延びる。
#define SWIO_WINDOW_MS             2000

// TIM2の実効ティック周波数と、10ms未満(100Hz超相当)のパルスをノイズとして棄却する閾値。
// クロック源(TCXO or HSIフォールバック)が確定した後、main()冒頭で設定される。
static uint32_t s_tim2TickHz    = 0;
static uint32_t s_noiseMinTicks = 0;

// NO_SIGNAL_TIMEOUT_MS/NO_SIGNAL_REPORT_INTERVAL_MSを、TIM2のUpdate割り込み(オーバーフロー、
// ゼロクロス信号の有無に関わらず一定周期で発生する)の回数に換算した値。ComputeTimingConstants()で設定。
static uint32_t s_noSignalTimeoutOverflows      = 0;
static uint32_t s_noSignalReportIntervalOverflows = 0;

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

// --- 1秒ゲートの状態(ISRだけが更新する) ---
// タイムスタンプは(オーバーフロー回数<<16)|capの32bit値で、2^32ティック(1.5MHzで約47.7分)で
// ラップするが、差分は符号なし減算/符号付き比較で扱うのでラップを跨いでも正しい。
static volatile uint8_t  s_gateRunning       = 0;
static volatile uint8_t  s_gateContiguous    = 0; // 今回区間が前フレームの終端エッジから始まっているか
static volatile uint32_t s_gateStartTs       = 0; // 今回区間の開始エッジ
static volatile uint32_t s_gateDeadline      = 0; // 次のゲート境界(TCXO 1秒グリッド)
static volatile uint32_t s_gateStartOverflow = 0; // 開始エッジ時点のオーバーフロー回数(フル精度、再同期判定用)
static volatile uint16_t s_gateCycles        = 0; // 開始エッジ以降の有効周期数
static uint32_t          s_gateResyncOverflows = 0; // 区間がこれ以上長引いたら信号断とみなして張り直す
static uint32_t          s_pulseGapMaxTicks    = 0; // 有効エッジの間隔がこれを超えたらパルス欠けとみなして張り直す

// --- main側へ渡すスナップショット(1秒に1回更新。main側はTIM2割り込みを止めて一括で読む) ---
static volatile uint32_t s_snapSpan       = 0; // 区間長[ティック]
static volatile uint16_t s_snapCycles     = 0; // 区間内の有効周期数
static volatile uint8_t  s_snapContiguous = 0; // 前フレームと区間がつながっているか(張り直し直後は0)
static volatile uint8_t  s_dataReady      = 0;

// 今回フレーム(ゲート区間)でノイズ棄却された数。
// sample_countと同じ「今回バッチ分のみ」のスコープでフレームに含めて送る(PROTOCOL.md参照)。
static volatile uint16_t s_rejected     = 0;
static volatile uint16_t s_snapRejected = 0;

static uint32_t s_lastSpan   = 0;
static uint16_t s_lastCycles = 0;

// SendNoSignalError()の最終送信時点のs_overflowCount(送信間隔のレート制限用、フル精度)。
static uint32_t s_lastNoSignalReportOverflow = 0;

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
    s_noiseMinTicks = s_tim2TickHz / 100;

    // 1回のTIM2オーバーフロー(Update割り込み)が示す時間は65536/s_tim2TickHz秒。
    // ms単位のタイムアウト/報告間隔をオーバーフロー回数に変換する。
    s_noSignalTimeoutOverflows =
        (uint32_t)(((uint64_t)s_tim2TickHz * NO_SIGNAL_TIMEOUT_MS) / 65536ULL / 1000ULL);
    s_noSignalReportIntervalOverflows =
        (uint32_t)(((uint64_t)s_tim2TickHz * NO_SIGNAL_REPORT_INTERVAL_MS) / 65536ULL / 1000ULL);

    // 正常な区間は1秒+最大1周期。2秒分のオーバーフロー回数を超えたら(=途中で信号が途切れた)、
    // その区間は捨ててゲートを張り直す。32bitタイムスタンプの符号付き比較が破綻する(約24分超の
    // 信号断)より前に必ずここで張り直されるので、長時間の断の後でも誤ったフレームは出ない。
    s_gateResyncOverflows = (uint32_t)(((uint64_t)s_tim2TickHz * 2ULL) / 65536ULL);
    s_pulseGapMaxTicks    = (uint32_t)(((uint64_t)s_tim2TickHz * PULSE_GAP_MAX_MS) / 1000ULL);
}

static void GpioAfioInit(void)
{
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOC, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM2, ENABLE);

    // PC2: ゼロクロスパルス入力(TIM2 CH2, 部分リマップ1でPC2に来る)。
    // 信号源はオープンコレクタのフォトトランジスタ+外付けプルアップ抵抗なので、内部プルアップは
    // 使わない(二重にプルアップするとRC時定数が変わる。firm/AVRも同じ)。
    GPIO_InitTypeDef gpioInit = {0};
    gpioInit.GPIO_Pin  = GPIO_Pin_2;
    gpioInit.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOC, &gpioInit);
    GPIO_PinRemapConfig(GPIO_PartialRemap1_TIM2, ENABLE); // TIM2 CH2 -> PC2
    RestoreSwdConfig();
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

    // 立ち上がりエッジでキャプチャする(firm/AVRのICES1=1と同じ)。立ち下がりの方がオシロでは速く見えるが、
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
    // 計測の割り込みなので、SPL関数(TIM_GetITStatus()等)を使わずレジスタに直接アクセスして最短にする。
    // 意味はSPL関数版と同じ(DMAINTENR側の有効チェックは、この割り込みが呼ばれた時点で自明なので省く)。
    uint16_t intfr = TIM2->INTFR;

    if (intfr & TIM_FLAG_Update)
    {
        TIM2->INTFR = (uint16_t)~TIM_FLAG_Update; // 該当ビットのみ書き込みクリア
        s_overflowCount++;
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
        // ここでocの下位16bitだけを使うのは意図的。このtimestampはエッジ間・ゲート区間の差分
        // (どちらも2^32ティックより十分短い)にしか使わないので、相対差分が合っていれば十分であり、
        // 長時間の経過判定(無信号検知・ゲート張り直し)には使わない。長時間側はフル精度のocを保持する。
        uint32_t timestamp = (oc << 16) | cap;

        if (s_havePrev)
        {
            uint32_t diff = timestamp - s_prevTimestamp; // 符号なし減算なので1回のラップは正しく処理される

            if (diff >= s_noiseMinTicks)
            {
                // 正当なデータだった場合のみ基準点を更新する(firm/AVRのpreCapと同じ)。
                // 棄却したイベントで基準点を進めると、直後の本物のエッジまでの距離が本来の周期より
                // 短く見え、正しい周期まで連鎖的に棄却される(または疑似エッジ基準で誤って受理される)。
                s_prevTimestamp = timestamp;
                s_lastCaptureOverflowCount = oc; // 切り捨てないフル精度の値を保持

                // diffは下位32bitの差なので長い断では折り返すが、その場合は前半の判定(フル精度)で張り直される
                if (!s_gateRunning || (oc - s_gateStartOverflow) > s_gateResyncOverflows ||
                    diff > s_pulseGapMaxTicks)
                {
                    // 初回、信号断で区間が長引いた、またはパルスが欠けた: この区間は捨て、このエッジからゲートを張り直す
                    s_gateStartTs       = timestamp;
                    s_gateStartOverflow = oc;
                    s_gateDeadline      = timestamp + s_tim2TickHz;
                    s_gateCycles        = 0;
                    s_rejected          = 0;
                    s_gateContiguous    = 0;
                    s_gateRunning       = 1;
                }
                else
                {
                    if (s_gateCycles < 0xFFFF)
                    {
                        s_gateCycles++;
                    }
                    if ((int32_t)(timestamp - s_gateDeadline) >= 0)
                    {
                        // ゲート境界以降の最初の有効エッジ: ここまでを1フレームとして確定し、
                        // このエッジを次フレームの開始エッジとして共有する(波を捨てない)
                        s_snapSpan       = timestamp - s_gateStartTs;
                        s_snapCycles     = s_gateCycles;
                        s_snapRejected   = s_rejected;
                        s_snapContiguous = s_gateContiguous;
                        s_dataReady      = 1;

                        s_gateStartTs       = timestamp;
                        s_gateStartOverflow = oc;
                        s_gateCycles        = 0;
                        s_rejected          = 0;
                        s_gateContiguous    = 1;
                        // グリッドはTCXOの1秒刻みのまま進める(エッジ位置に引きずられて累積ずれしない)
                        s_gateDeadline += s_tim2TickHz;
                        if ((int32_t)(timestamp - s_gateDeadline) >= 0)
                        {
                            // 通常は起きない(1周期は1秒より遥かに短い)が、念のためグリッドを張り直す
                            s_gateDeadline = timestamp + s_tim2TickHz;
                        }
                    }
                }
            }
            else
            {
                // prevTimestampは更新しない(上のコメント参照)。
                if (s_rejected < 0xFFFF)
                {
                    s_rejected++;
                }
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

// フレームの組み立て自体はFreqLinkFrame.c(ハードウェア非依存、ネイティブユニットテスト済み)が行う。
// ここではできあがったバイト列をPD5からハードウェアUSART1で流すだけ。
// フレーム形式・チェックサムの仕様は ../PROTOCOL.md を参照。
//
// 送信中もTIM2割り込みは止めない。止めると送信中に来たエッジのキャプチャが次のエッジで上書きされ、
// 2周期分のdiffが計算に紛れ込む。USART1のシフトレジスタは専用のボーレートジェネレータで自走するので、
// 割り込みでTXE待ちが遅れても次バイトの投入が遅れるだけで、送出中のビットは化けない。
static void SendFrame(uint32_t freqX10000, uint16_t sampleCount, uint16_t rejectedCount)
{
    char   buf[32];
    size_t len = freqLinkBuildFrame(freqX10000, sampleCount, rejectedCount, buf, sizeof(buf));

    for (size_t i = 0; i < len; i++)
    {
        HwUartSendByte((uint8_t)buf[i]);
    }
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

// ゼロクロスパルス自体が一定時間(NO_SIGNAL_TIMEOUT_MS)来ていない場合に呼ぶ。TCXOは正常に
// ロックしているがフォトカプラ故障・配線断・AC側停電等でパルスが来ない、というTCXOエラーとは
// 別の故障モードを区別して報告する。
// 判定に使った実測値(sc/th/oc/lco/hp、意味はPROTOCOL.md参照)を付けて送る。CH32V003の内部状態は
// UART以外に知る手段が無く、本番でこの行が出た時に「本当に信号が来ていない」のか「判定側の不具合」
// なのかを見分けるため。ESP8266がMQTTへ転送する。
// oc/lco/hpは呼び出し元が1回のNVIC_DisableIRQ窓内でスナップショットした値をそのまま渡すこと
// (ここでグローバルを読み直すと、main()のコメントにあるねじれ読み出しが起きる)。
static void SendNoSignalError(uint32_t sinceCapture, uint32_t threshold, uint32_t oc, uint32_t lco, uint32_t hp)
{
    HwUartSendStr("ERR no_zerocross_signal sc=");
    HwUartSendUint32(sinceCapture);
    HwUartSendStr(" th=");
    HwUartSendUint32(threshold);
    HwUartSendStr(" oc=");
    HwUartSendUint32(oc);
    HwUartSendStr(" lco=");
    HwUartSendUint32(lco);
    HwUartSendStr(" hp=");
    HwUartSendUint32(hp);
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
    // target=は旧TARGET_SAMPLES方式の値で、1秒ゲート方式では0を送る(ESP8266側はtarget=を必須として
    // 解析するので欄自体は残す)。gate=はゲート長[ms](ESP8266側は未知のキーとして読み飛ばす)
    HwUartSendStr(" target=0 gate=1000");
    HwUartSendStr(" rst=");
    SendResetCause();
    HwUartSendByte('\r');
    HwUartSendByte('\n');
}

// 電源電圧低下の監視(PVD)。POR/PDRの閾値(下降2.3〜2.66V)まで落ちない浅い電圧低下を数える。
// 下降2.9V(PLS=001、上昇3.05V)を下回った回数をUARTで送り、rst=porの再起動が「3.3Vレール全体の揺れ」か
// 「給電経路の瞬断」かを切り分けられるようにする。PVD割り込みはTIM2より低い優先度にして計測に影響させない。
static volatile uint32_t s_pvdLowCount;
static uint32_t          s_pvdReportedCount;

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

// "PVD low cnt=<起動後の累計> now=<0|1>"。nowは送信時点でVDDが閾値未満か(PVDO)
static void SendPvdReport(uint32_t count)
{
    HwUartSendStr("PVD low cnt=");
    HwUartSendUint32(count);
    HwUartSendStr(" now=");
    HwUartSendUint32(PWR_GetFlagStatus(PWR_FLAG_PVDO) != RESET ? 1u : 0u);
    HwUartSendByte('\r');
    HwUartSendByte('\n');
}

int main(void)
{
    CaptureResetCause(); // 他の初期化より前に読む
    uint8_t tcxoLocked = ClockInit_TCXO();
    Delay_Ms(SWIO_WINDOW_MS); // この間はPin8がSWIOのままなので書き込める(SWIO_WINDOW_MSの説明参照)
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
    GpioAfioInit();           // GPIOCのクロック有効化・PC2(TIM2 CH2入力)設定はここで完了
    Tim2CaptureInit();
    SendBootAnnounce();
    PvdInit();

    while (1)
    {
        if (s_dataReady)
        {
            uint32_t currentSpan;
            uint16_t currentCycles;
            uint16_t currentRejected;
            uint8_t  contiguous;

            NVIC_DisableIRQ(TIM2_IRQn);
            currentSpan     = s_snapSpan;
            currentCycles   = s_snapCycles;
            currentRejected = s_snapRejected;
            contiguous      = s_snapContiguous;
            s_dataReady     = 0;
            NVIC_EnableIRQ(TIM2_IRQn);

            if (!contiguous)
            {
                // 張り直し直後(起動直後・信号が戻った直後)の区間は送らず、次フレームの2秒平均にも使わない。
                // 信号が戻った瞬間はパルスが欠けて周期数を少なく数えることがあり、実際に後からACを
                // つないだとき、57.97Hz(2周期欠け)と、それを平均に含んだ58.97Hzが送られた。
                // 次のフレームは今回分を含めず、その1秒だけで算出する。
                s_lastSpan   = 0;
                s_lastCycles = 0;
            }
            else
            {
                // 今回+前回フレーム(連続した約2秒の区間)の周期数/区間長で算出(レシプロカル計測)
                uint32_t totalSpan   = s_lastSpan + currentSpan;
                uint32_t totalCycles = (uint32_t)s_lastCycles + currentCycles;

                if (totalSpan != 0 && currentCycles != 0)
                {
                    uint32_t freqX10000 = (uint32_t)(((uint64_t)s_tim2TickHz * 10000ULL * totalCycles) / totalSpan);
                    SendFrame(freqX10000, currentCycles, currentRejected);
                }
                s_lastSpan   = currentSpan;
                s_lastCycles = currentCycles;
            }

            // PVDの回数が増えていればフレームの直後に1行だけ送る(1秒に最大1行)
            uint32_t pvdCount = s_pvdLowCount; // 32bitアライン済みの読み出しは1命令なので割り込み禁止は不要
            if (pvdCount != s_pvdReportedCount)
            {
                SendPvdReport(pvdCount);
                s_pvdReportedCount = pvdCount;
            }
        }
        else
        {
            // s_overflowCount・s_lastCaptureOverflowCount・s_havePrevは1回の割り込み禁止窓でまとめて読む。
            // 別々に読むと、間にISRが有効キャプチャを処理して「新しいlastCapture」と「古いoverflow」の
            // 組み合わせになり、差がほぼUINT32_MAXになって無信号を誤検知する(BRINGUP_LOG.md 4.3節)。
            NVIC_DisableIRQ(TIM2_IRQn);
            uint32_t overflowSnapshot    = s_overflowCount;
            uint32_t lastCaptureSnapshot = s_lastCaptureOverflowCount;
            uint32_t havePrevSnapshot    = s_havePrev;
            NVIC_EnableIRQ(TIM2_IRQn);

            // uint32_tの符号なし減算なので、overflowSnapshotがラップしても差は正しい
            uint32_t sinceCapture = overflowSnapshot - lastCaptureSnapshot;

            if (sinceCapture >= s_noSignalTimeoutOverflows &&
                overflowSnapshot - s_lastNoSignalReportOverflow >= s_noSignalReportIntervalOverflows)
            {
                SendNoSignalError(sinceCapture, s_noSignalTimeoutOverflows, overflowSnapshot, lastCaptureSnapshot, havePrevSnapshot);
                s_lastNoSignalReportOverflow = overflowSnapshot;
            }
        }
    }
}
