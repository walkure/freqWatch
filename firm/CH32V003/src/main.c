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

// 【2026-11 廃止→1秒ゲート化】以下はTARGET_SAMPLES方式(有効パルスN個ごとに1フレーム)時代の説明。
// この方式だとフレーム周期がN/グリッド周波数秒になり、ESP8266の1秒刻みと同期しないため、
// 系統周波数が60Hzを下回る時間帯は「フレームの来ない秒」が十数分に1回出た(2026-11-16 run20で実測、
// 16:14〜18:28に7回、いずれも59.93〜59.98Hzの時間帯)。下記の1秒ゲート方式に置き換えた。
// (旧説明) TARGET_SAMPLESサンプルごとに直前TARGET_SAMPLES分と合算した移動平均を取る
// (firm/AVRと同じ考え方)。送信間隔は概ねTARGET_SAMPLES/グリッド周波数秒になる
// (firm/AVRも同じ理屈で、本来は設置先が50Hzの東京を想定してTARGET_SAMPLES=50と
// しているため、京都(60Hz)で動かす開発中は50/60≈0.83秒間隔になっている)。
// TCXO_HZ/HSE_VALUEと同じ理由で、設置先のグリッド周波数に合わせてビルド時に
// 上書きする想定にしてある(例: 50Hz設置先は50、60Hz設置先は60を指定すると、
// どちらも概ね1秒間隔になる)。PROTOCOL.mdの通り元々厳密な1秒周期ではないので、
// 上書きしなければ下記の既定値のまま動く。
//
// 【1秒ゲート方式】TCXO基準の1秒ごと(TIM2ティックでs_tim2TickHz間隔の固定グリッド)に1フレーム送る。
// 各フレームは「前フレームの終端エッジ」から「ゲート境界以降の最初の有効エッジ」までの区間で、
// 区間内の有効周期数k(60Hzで59〜61)と区間長[ティック]から周波数=k/区間長を求める(レシプロカル計測)。
// 境界のエッジを前後のフレームで共有するので、全ての周期がちょうど1つのフレームに入り、
// 端数の波を捨てることはない。グリッドはTCXOで刻むので、ESP8266(NTP)の秒とのずれは
// TCXOの偏差(ppmオーダー、数日で1秒程度)だけになり、ESP8266側の保留キューで吸収できる。
// freq_x10000は従来と同じく今回+前回フレーム(連続した約2秒の区間)を合わせて算出する。

// ソフトウェアUART時代に9600bpsで踏んだ「送信時間(約14.6ms)が60Hzパルス周期(約16.7ms)と
// ほぼ同じ長さになり、送信中にTIM2キャプチャ割り込みとほぼ毎回衝突してビットが化ける」問題を
// 受けて57600bpsまで上げた経緯がある(詳細はSETUP.md 12.2節)。ハードウェアUSART1へ切り替えた
// 今は、シフトレジスタが専用のボーレートジェネレータで自走するためTIM2割り込みと衝突しても
// ビットが化けることは原理的に起こらず、この問題自体が構造的に無くなっている。
// 【2026-10再変更】SendDiag()に`clk=`/`icf=`を足して1行が長くなり、9600bpsだと
// 1フレームあたりのブロッキング送信時間(DIAG込みで約50〜70ms)が無視できなくなってきたため、
// 57600bpsへ再度戻した。ハードウェアUSART1である限り、ボーレートを上げてもソフトウェアUART
// 時代のような衝突リスクは構造的に発生しない(以前57600↔9600のA/Bテストでもクラッシュ頻度への
// 影響は「ほぼ変化なし」という結果だった、BRINGUP_LOG.md参照)。
//
// 【2026-11再変更: 57600→9600】上記の過去2回の変更は、いずれもCH32V003側(送信側)の事情
// (TIM2割り込みとの衝突、ブロッキング送信時間)を理由にしたものだった。しかし今回問題になったのは
// 受信側、ESP8266のSoftwareSerial(ビットバンギング受信、GPIO4)の信頼性で、これはCH32V003側の
// ボーレート都合とは別の制約。ESP8266側はWiFi/lwIP/WireGuardスタックの割り込みがSoftwareSerialの
// 受信ISRより優先され得るため、57600bpsのような高レートではビット遷移のタイミングを取りこぼす
// リスクが構造的にある(実機のCOM5生ログ直接観測で、57600bps運用中に数十分に数回程度の実バイト
// 化け・改行欠落を確認済み。ESP8266/ESP8266-Arduino周辺のコミュニティ実測でも、WiFi動作下では
// 9600bps程度までが実用的な信頼性の目安とされている)。送信は約1秒に1回・最大でも数十バイト
// 程度なので、9600bpsに下げても送信時間は高々数十ms(1秒間隔に対して無視できる水準)。
// ESP8266側([FreqLink.cpp](../ESP8266/src/FreqLink.cpp))・[PROTOCOL.md](../CH32V003/PROTOCOL.md)も
// 合わせて9600bpsに更新すること。
//
// 【2026-11再変更: 9600→74880】9600bpsにしてもESP8266のSoftwareSerial受信の化けは残ったため、
// ESP8266側の受信をハードウェアUART0(RX=GPIO3)に移した。UART0は送受信で同じボーレートしか
// 使えず、TX(GPIO1)はESP8266の診断出力と兼用になるので、ESP8266のROMブートローダと同じ74880bpsに
// 揃えた(1本のシリアルモニタでブートログから診断出力まで読める)。HSE=12MHzではUSART1のBRR=160で
// 実ボーレート75000bps(+0.16%)。
#define UART_BAUD          74880

// フォトカプラ故障・配線断・AC側停電等でゼロクロスパルス自体が来なくなった場合に検知するまでの
// 時間(ms)と、検知後にERR行を再送する間隔(ms)。50/60Hzどちらでも1周期(最大20ms)より
// 十分長く、ESP8266側(FreqLink.cppのFREQLINK_STALE_MS=3000ms)がNaN判定した後も
// 原因を区別できるように、それより少し長い値にしてある。
#define NO_SIGNAL_TIMEOUT_MS       5000
#define NO_SIGNAL_REPORT_INTERVAL_MS 1000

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
// 【2026-11 無信号誤検知バグの根本原因・修正】以前は、短時間差分用の`timestamp`
// (32bit、上位16bit=s_overflowCountの下位16bitのみ・下位16bit=cap)に詰め込んだ値から、
// メインループ側が`s_prevTimestamp >> 16`で「直近有効キャプチャ時点のオーバーフロー回数」を
// 逆算していた。この逆算は上位16bit分の情報しか保持しておらず、実機でs_overflowCountが
// 65536(2^16)を超えた時点(TCXO 12MHz/PSC=7構成で起動後約47.7分)から、既に失われた上位
// ビット分(=65536の倍数)がまるごと「直近キャプチャからの経過」であるかのように誤計算され、
// 無信号タイムアウトが恒久的に誤発火し続ける実バグを引いた(COM5生ログで実測・確認済み、
// ERR行とフレームが同時に出続ける症状と一致)。
//
// 【対策で踏んだ誤り】当初「s_overflowCountを64bit化すれば2^64回=宇宙の年齢を超える桁数まで
// ラップしないので十分安全」という修正にしかけたが、これは「桁数を大きくすれば実質ラップしない」
// という、今回のバグと同じ構造の甘い前提に過ぎない(ユーザー指摘により訂正)。正しい設計は、
// 有限のどんな桁数のカウンタでも「ラップしても壊れない」ことを論理自体で保証すること。
// 符号なし整数の減算(a - b、aもbも同じ型)は、2の補数と同じビット幅でのモジュラー演算になるため、
// 「aがbより後に1回だけラップを跨いで進んだ」場合でも差分は常に数学的に正しい値になる
// (ISR内の`diff = timestamp - s_prevTimestamp`のコメントが既にこの性質に依拠している)。
// この性質はs_overflowCountが32bitのままでも成立する。元のバグは「ラップへの対策が足りない」
// のではなく、「本来32bit精度で持つべき値を、詰め込みの都合で16bitに切り捨ててから使っていた」
// という、ラップ以前の情報破壊が原因だった。したがってs_overflowCountはuint32_tのまま据え置き、
// 短時間差分用の`timestamp`(下位16bit切り捨ては診断用の値として意図的かつ正当)とは別に、
// 「直近有効キャプチャ時点のs_overflowCount」を切り捨てずそのまま(32bitフル精度で)保持する
// 専用変数s_lastCaptureOverflowCountを持つ。これにより、s_overflowCountが2^32回
// (約5.95年相当)でラップしても、符号なし減算の性質だけで`sinceCapture`は常に正しく計算される
// (「5.95年なら滅多に起きない」という確率任せではなく、「何回ラップしても壊れない」という
// 減算の数学的性質そのものに依拠している点が要)。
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

// SendNoSignalError()の最終送信時点のs_overflowCount(送信間隔のレート制限用)。
// s_overflowCountと同じuint32_tのまま、切り捨てずフル精度で代入する(符号なし減算の
// ラップ安全性に依拠する設計はs_lastCaptureOverflowCountと同じ)。
static uint32_t s_lastNoSignalReportOverflow = 0;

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
static uint8_t ClockInit_TCXO(void)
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

        // Delay_Init()が計算するp_us/p_ms較正値は「呼び出し時点のSystemCoreClock」を基準にしており、
        // 上のDelay_Ms(10)は切替前(既定48MHz)の較正のままで正しい(切替前の実クロックが48MHzだから)。
        // しかしSysTickの物理カウント自体は現在の実クロックにそのまま追従するため、切替後に
        // Delay_Us()/Delay_Ms()を呼ぶ側は切替後のSystemCoreClockで再較正しないと較正がズレたままに
        // なる(例: 48MHz較正のままTCXO 12MHzで動くと、実際の待ち時間が4倍に伸びる)。
        // ここでSystemCoreClockが最終確定した後にDelay_Init()を呼び直して較正をやり直す。
        Delay_Init();
        return 1;
    }

    // READYにならなかった場合(TCXO未実装/未起動)は内蔵クロック(HSI+PLL 48MHz)のまま継続する。
    // この場合、呼び出し元(main())が周波数観測自体を止める(TCXOが無ければ本来の精度が出ず、
    // そのまま測定を続けると精度不明の値をESP8266/MQTT側に黙って流してしまうため)。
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
    // 【2026-11 本番PCB実機確認】2026-10のAVR比較実験では一時的にIC2F[3:0]=0010
    // (fck_int・N=4サンプル、firm/AVRのICNC1相当)にしていたが、本番PCB実機での
    // ゼロクロス検出棄却率が約18%まで悪化したため、元の0xF(Fdts/32・N=8サンプル、
    // 約25.6us、このICで選べる最長の窓)に戻した。こちらが実機検証済みの本来の
    // 本番値(SETUP.md参照、VDD=3.3V・外付けバッファ無しで棄却率0.53〜1.58%)。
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
                // 正当なデータだった場合のみ基準点を更新する(firm/AVR/src/main.cppのpreCapと
                // 同じ考え方)。棄却したイベントでも基準点を進めてしまうと、直後に来る本物の
                // エッジまでの距離が本来の周期より短く見えてしまい、正しい周期のサンプルまで
                // 連鎖的に棄却される(あるいは逆に、疑似エッジ基準の短いdiffがしきい値を超えて
                // 誤って受理される)おそれがある。
                // 【2026-10再発】main.c整理の過程で一度この修正が失われ、棄却時にも
                // s_prevTimestampを更新する旧挙動に戻っていた。AVRとのフィルタ条件を揃えた
                // 比較を厳密にするため再修正。
                s_prevTimestamp = timestamp;
                s_lastCaptureOverflowCount = oc; // 切り捨てないフル精度の値を保持

                if (!s_gateRunning || (oc - s_gateStartOverflow) > s_gateResyncOverflows)
                {
                    // 初回、または信号断で区間が長引いた: この区間は捨て、このエッジからゲートを張り直す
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
// あえてTIM2割り込みは止めない。もし止めると、送信中(1フレーム分)にゼロクロスエッジが
// 来てもISRが処理されるまでキャプチャレジスタが次のエッジで上書きされてしまい、その回の
// diffが本来の2周期分の長さになって周波数計算に紛れ込む(移動平均で薄まるとはいえ実害はゼロ
// ではない)。ソフトウェアUART時代はこれとのトレードオフで「送信を犠牲にしてでも測定を守る」
// 設計にしていたが(ビットバンギング中にISRが割り込むとビット幅が数us伸び得た)、ハードウェア
// USART1のシフトレジスタは専用のボーレートジェネレータで自走するため、TIM2割り込みが
// `HwUartSendByte()`のTXEポーリング待ちに割り込んでも次バイトの投入が遅れるだけで、送出中の
// ビット自体が化けることは無い(UARTはバイトごとに独立してフレーミングされるため、バイト間の
// 遅延はプロトコル上無害)。つまり今はトレードオフ自体が消えており、両方とも守られている。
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
// なのかを見分けるため(2026-11の誤発火バグもこの値で原因を特定した)。ESP8266がMQTTへ転送する。
// oc/lco/hpは呼び出し元が1回のNVIC_DisableIRQ窓内でスナップショットした値をそのまま渡すこと
// (ここでs_overflowCount等のグローバルを直接再読みすると、下記呼び出し元コメントの
// ねじれ読み出し問題がSendNoSignalError()内部の読み出しでも再発するため)。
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

// 起動直後(TCXOロック成功・計測開始直前)に1回だけ送る。clk=/icf=/target=は実行中一切
// 変化しないビルド時固定値なので毎フレーム送る意味は無いが、SWD無しでも「このデバイスは
// 今どのビルドで動いているか」を確認できるようにする。加えて、この行がUART上に現れること
// 自体が「CH32V003が(再)起動した」というイベント通知にもなる(通常運用中に想定外に
// この行が増えたら電源の瞬断等による意図しない再起動を疑う)。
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

static void SendBootAnnounce(void)
{
    HwUartSendStr("BOOT clk=");
    HwUartSendUint32(SystemCoreClock);
    HwUartSendStr(" icf=");
    HwUartSendUint32((TIM2->CHCTLR1 >> 12) & 0xF);
    // target=は旧TARGET_SAMPLES方式の値で、1秒ゲート方式では0を送る(ESP8266側はtarget=を必須として
    // 解析するので欄自体は残す)。gate=はゲート長[ms](ESP8266側は未知のキーとして読み飛ばす)
    HwUartSendStr(" target=0 gate=1000");
    // 【2026-11追加】実機同等の回路で、ESP8266のWiFi接続と同時にCH32V003が再起動する現象が出たため、
    // 何によるリセットか(電源投入/低電圧・リセットピン・ウォッチドッグ等)をSWD無しで分かるようにする
    HwUartSendStr(" rst=");
    SendResetCause();
    HwUartSendByte('\r');
    HwUartSendByte('\n');
}

// 【2026-11追加】電源電圧低下の監視(PVD)。実機同等回路でrst=porの再起動が約1時間に1回起きたが、
// POR/PDRの閾値は下降時2.3〜2.66V(データシートTable 3-4)と深く、「3.3Vレール全体が浅く頻繁に
// 揺れている」のか「給電経路が一瞬切れて深く落ちている(接触不良)」のかを再起動だけでは区別できない。
// PVDを下降2.9V(PLS=001、上昇3.05V)に設定し、VDDがこれを下回った回数を数えてUARTで送る。
// 頻繁に数が増えるならレール全体の揺れ、増えずにBOOT rst=porだけ出るなら瞬断と判断できる。
// PVD割り込みは計測用TIM2より低い優先度にして、キャプチャのタイミングに影響しないようにする。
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
    HwUartInit(UART_BAUD); // PD5(=Pin8、SWIOとbonding)をUSART1 TXとして初期化。以降SWDは使えなくなる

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
                // 張り直し直後(前フレームと区間がつながっていない)は今回分だけで算出する
                s_lastSpan   = 0;
                s_lastCycles = 0;
            }

            // 今回+前回フレーム(連続した約2秒の区間)の周期数/区間長で算出(レシプロカル計測)
            uint32_t totalSpan   = s_lastSpan + currentSpan;
            uint32_t totalCycles = (uint32_t)s_lastCycles + currentCycles;

            if (totalSpan != 0 && currentCycles != 0)
            {
                uint32_t freqX10000 = (uint32_t)(((uint64_t)s_tim2TickHz * 10000ULL * totalCycles) / totalSpan);
                SendFrame(freqX10000, currentCycles, currentRejected);
            }

            // PVDの回数が増えていればフレームの直後に1行だけ送る(1秒に最大1行)
            uint32_t pvdCount = s_pvdLowCount; // 32bitアライン済みの読み出しは1命令なので割り込み禁止は不要
            if (pvdCount != s_pvdReportedCount)
            {
                SendPvdReport(pvdCount);
                s_pvdReportedCount = pvdCount;
            }

            s_lastSpan   = currentSpan;
            s_lastCycles = currentCycles;
        }
        else
        {
            // 【2026-11 70分ソークで発見した別のバグ】s_overflowCountとs_lastCaptureOverflowCountを
            // NVIC_DisableIRQ無しで別々に読むと、2回の読み出しの間にTIM2 ISRが有効キャプチャを
            // 処理してしまい、「新しいs_lastCaptureOverflowCount(更新後)」と「古いs_overflowCount
            // (まだ更新前に読んだ値)」というねじれた組み合わせになることがある。この場合
            // sinceCapture=s_overflowCount-s_lastCaptureOverflowCountは実質的に負の値になり、
            // 符号なし減算のラップでほぼUINT32_MAXという巨大値として計算されてしまい、
            // 信号が正常に来ているにも関わらず1回だけ誤ってSendNoSignalError()が発火する実バグを
            // 実機で確認した(70分ソーク中に11回発生、いずれも正常なフレーム送信と同じ秒に
            // 1行だけ混入していた)。原因は「符号なし減算のラップ安全性」自体ではなく、
            // 2つの関連変数を1つの整合したスナップショットとして読んでいなかったこと
            // (if (s_dataReady)分岐がNVIC_DisableIRQ/EnableIRQでスナップショットを取っているのと
            // 同じ対策がこちらに無かった)。よって同じパターンでs_overflowCount・
            // s_lastCaptureOverflowCount・s_havePrevを1回の割り込み禁止窓で一括スナップショットし、
            // 以降の判定・送信は全てこのスナップショット値だけを使う。
            NVIC_DisableIRQ(TIM2_IRQn);
            uint32_t overflowSnapshot    = s_overflowCount;
            uint32_t lastCaptureSnapshot = s_lastCaptureOverflowCount;
            uint32_t havePrevSnapshot    = s_havePrev;
            NVIC_EnableIRQ(TIM2_IRQn);

            // どちらもuint32_tの符号なし減算なので、overflowSnapshotが2^32回(約5.95年相当)
            // ラップしても結果は変わらず正しい(「滅多にラップしないから大丈夫」ではなく、
            // 符号なし減算がラップを跨いだ場合でも常に数学的に正しい差分を返すという性質に
            // 依拠している)。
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
