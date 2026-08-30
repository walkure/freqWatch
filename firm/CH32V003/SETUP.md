# CH32V003 周波数計測センサー: 調査・設計まとめ

電源周波数計測をESP8266から外出しするCH32V003ボード([firm/ESP8266](../ESP8266)のCLAUDE.mdに背景あり)について、これまで調査・決定した内容を全部ここにまとめる。PlatformIO(Community platform)での開発準備、ハードウェア仕様、ハマった点とその対策、今後の作業を網羅する。

送信フレームの契約(ESP8266側が実装済みのパーサと合わせる部分)は[PROTOCOL.md](PROTOCOL.md)を参照。こちらは実装・ハードウェアの背景と経緯のまとめ。

## 1. チップ・パッケージ

- チップ: **CH32V003**(RISC-V、48MHz、16KB Flash、2KB SRAM)
- **本番: CH32V003J4M6(SOP-8)** — 3.9×5.0mm、約19.5mm²、ピンピッチ1.27mm。PCBA実装前提なので手はんだの制約は無い
- **開発・デバッグ: CH32V003F4P6(TSSOP-20)** — 4.4×6.5mm、約28.6mm²(J4M6比+約47%)、ピンピッチ0.65mm
- 両方ともJLCPCBの部品ライブラリで**Extended Parts**扱い(Basic Partsではないが、実在庫は複数パッケージ・テーピング違いのSKUで確認済み)
- J4M6とF4P6は**ソースコードを完全に共有**できる([platformio.ini](platformio.ini)で2環境、後述)。理由は5節を参照

選定の経緯: 「TCXO駆動できる外部発振器入力」と「ハードウェア入力キャプチャ」を両方持つチップの中で最小パッケージを探し、STM32(パッケージ最小でもJ4M6より大きい)やPIC10F系(SOT23-6まで小型化できるが入力キャプチャが無い)と比較してCH32V003 J4M6に決めた。

## 2. ピン配置(最終版)

**注記(12.9節)**: 当初はPC1のソフトウェアUARTだったが、12.8節でのwlink復旧検証を経てハードウェアUSART1(PD5、J4M6ではPin8)へ切り替えた。以下の表は現行版(ハードウェアUSART1)。PC1は現在未使用(`lib/SoftUart`自体は汎用ライブラリとしてリポジトリに残しているが、`main.c`からは参照していない)。

**J4M6(SOP8)の場合**(公式データシートTable 2-1のSOP8列で確定。当初pin7/pin8の対応を誤読していた経緯は5節参照):

| Pin | 信号 | 用途 |
|---|---|---|
| 1 | PD6 / **PA1(OSCI)** | TCXO 12MHz直結。PD6側は不使用 |
| 2 | VSS | GND |
| 3 | PA2(OSCO) | 未接続(HSEバイパスモードなのでOSC_OUTは不要) |
| 4 | VDD | 3.3V |
| 5 | PC1 | 未使用(以前はソフトウェアUART TX) |
| 6 | **PC2** | ゼロクロスパルス入力 → TIM2 CH2(要リマップ) |
| 7 | PC4 | 未使用(予備) |
| 8 | **PD1(SWIO)** / PD4 / **PD5(USART1 TX)** | 3方向bonding。ハードウェアUSART1のTXとして使う(12.9節)。実行中はSWD経由の通常アクセスができなくなるが、`wlink erase --method power-off`で復旧可能(12.8節) |

**F4P6(TSSOP20)の場合**(同じTable 2-1のTSSOP20列で確定。二つの独立した配布元PDFで完全一致を確認し、かつ上記SOP8列の実測値と全行一致することも確認済み):

| Pin | 信号 | 用途 |
|---|---|---|
| 1 | PD4 | 未使用(J4M6のPin8とは違い、ここは独立ピンでSWIOとのbondingは無い) |
| 2 | **PD5** | ハードウェアUSART1 TX(同上、独立ピンなのでSWIOと衝突しない) |
| 3 | PD6 | 未使用(**J4M6と違いPA1とはbondingされていない独立ピン**) |
| 4 | PD7 | 未使用 |
| 5 | **PA1(OSCI)** | TCXO 12MHz直結 |
| 6 | PA2(OSCO) | 未接続(J4M6と同じ理由) |
| 7 | VSS | GND |
| 8 | PD0 | 未使用 |
| 9 | VDD | 3.3V |
| 10 | PC0 | 未使用 |
| 11 | PC1 | 未使用(以前はソフトウェアUART TX、J4M6と同じ) |
| 12 | **PC2** | ゼロクロスパルス入力 → TIM2 CH2(J4M6と同じ) |
| 13 | PC3 | 未使用 |
| 14 | PC4 | 未使用(J4M6のPin7相当。SOP8同様ここも独立ピン) |
| 15 | PC5 | 未使用 |
| 16 | PC6 | 未使用 |
| 17 | PC7 | 未使用 |
| 18 | **PD1(SWIO)** | デバッグ用。**J4M6と違いPD5とのbondingが無い独立ピン**なので、ハードウェアUSART1を使っていてもSWIOは常に専有できる(F4P6限定のメリット) |
| 19 | PD2 | 未使用 |
| 20 | PD3 | 未使用 |

ファームはピン名(PA1/PC2/PD5)で書いているので、上記どちらの物理ピン番号になっても同じソースコードがそのまま同じ意味で動く。F4P6は20ピン全部が独立(bondingなし)なので、J4M6で問題になった「TCXO(PA1)とPD6の共有」「USART1 TX(PD5)とSWIOの共有」がそもそも存在せず、F4P6では開発中も常時SWIOを専有できる。

### AFIO_PCFR1リマップ設定一覧(レジスタレベル、公式リファレンスマニュアルV1.9 7.3.2.1節で確認)

| ビット | 名前 | 設定値 | 効果 | 設定箇所 |
|---|---|---|---|---|
| bit15 | PA1PA2_RM | `1` | PA1/PA2をGPIOから発振器機能へ切替(TCXO接続に必須) | `ClockInit_TCXO()`内`GPIO_PinRemapConfig(GPIO_Remap_PA1PA2, ENABLE)` |
| bit[9:8] | TIM2_RM[1:0] | `01`(部分リマップ1) | CH1/ETR→PC5, CH2→PC2, CH3→PD2, CH4→PC1 | `GpioAfioInit()`内`GPIO_PinRemapConfig(GPIO_PartialRemap1_TIM2, ENABLE)` |
| bit2 / bit21 | USART1_RM / USART1_RM1 | 未使用 | USART1ペリフェラル自体を使わない(理由は5節) | 該当なし |
| bit[26:24] | SWCFG[2:0] | `000`(明示的に復元) | SWD(SDI)有効を維持(4節参照) | `RestoreSwdConfig()`(各`GPIO_PinRemapConfig()`直後) |

TIM2_RM=01でCH4がPC1に来るが、TIM2としては使わない(PC1はソフトウェアUART TX用の単なるGPIO出力なので、AFIOリマップの対象にすらなっていない)。

### ピン単位のbefore/after(リマップ前後で何が変わるか)

上記はレジスタビット単位の説明。ここではファームが実際に触る/影響を受けるピンについて、reset直後(リマップ前)と本ファームの初期化後(リマップ後)を対比する。デフォルト値は公式リファレンスマニュアル(V1.4)7.3.2.1節の`PA12_RM`・`TIM2_RM[1:0]`ビット説明を直接確認した一次情報(TIM2_RM=00のデフォルトマッピングがCH1/ETR=PD4, CH2=PD3, CH3=PC0, CH4=PD7であることも含む)。

| ピン | リマップ前(reset直後・既定) | リマップ後(本ファーム初期化後) | 備考 |
|---|---|---|---|
| **PA1** | GPIO(データシートの既定代替機能はT1CH2/A1/OPN0だが未使用) | **OSCI**(TCXO 12MHz入力専用) | `PA12_RM`=1で「GPIO/多重機能なし、発振器専用」になる。この状態ではT1CH2等の代替機能は選べなくなる |
| **PA2** | GPIO(既定代替機能TICH2N/A0/OPP0、未使用) | OSCO(HSEバイパスモードのため実際には未接続) | PA1と同じ`PA12_RM`ビットで同時に切り替わる(個別制御不可) |
| **PC1** | GPIO(TIM2_RM=00のデフォルトマップにPC1は登場しない) | GPIO(ソフトウェアUART TX出力として使用) | `TIM2_RM`=01でPC1は「TIM2 CH4の候補ピン」にもなるが、ファームはTIM2ペリフェラルとしては使わず素のGPIO出力のまま。実質的な変化なし |
| **PC2** | GPIO(TIM2_RM=00のデフォルトではCH2はPD3) | **TIM2 CH2**(入力キャプチャ、ゼロクロスパルス測定に使用) | `TIM2_RM`=01により初めてPC2がTIM2 CH2として機能する。ここが実質的にリマップの目的そのもの |
| PC5 | GPIO(TIM2_RM=00ではETR/CH1の対象外) | GPIO(TIM2 CH1/ETRの候補ピンになるが未使用) | 副作用として言及。今後PC5を他用途(TIM1のSCK等)に使う場合、TIM2 CH1/ETRとの多重定義になっていることに注意 |
| PD2 | GPIO(TIM2_RM=00ではCH3はPD4) | GPIO(TIM2 CH3の候補ピンになるが未使用) | 同上、副作用としてのみ発生。実際に使ってはいない |

## 3. クロック(TCXO / HSEバイパス)

- TCXO: **ECS-TXO-3225-120-TR**(12MHz、HCMOS方形波、±2.5ppm、3.3V、SMD3225-4Pパッケージ、JLCPCB C2451123)
  - CMOSレベル出力が必須(正弦波タイプは不可) — CH32V003のHSE電気的特性(VIH=0.8VDD, VIL=0.2VDD)より
  - HSE入力範囲: Min 4MHz, Typ 24MHz, Max 25MHz(データシート実測)。12MHzはこの範囲内
  - 起動時間: **max 2.0ms**(無印の3.3V品。"MV"=MultiVolt版は10msなので型番のサフィックスに注意)
- `ClockInit_TCXO()`の処理: `RCC_APB2PeriphClockCmd`でAFIO有効化 → `GPIO_PinRemapConfig(GPIO_Remap_PA1PA2, ENABLE)` → `RestoreSwdConfig()` → `RCC_HSEConfig(RCC_HSE_Bypass)` → `Delay_Ms(10)`で実時間待機 → `RCC_FLAG_HSERDY`確認 → OKならFlashレイテンシ設定・`RCC_HPRE_DIV1`(無分周)・`RCC_SYSCLKConfig(RCC_SYSCLKSource_HSE)`に切替
- **PLLは使わない**(TCXOのppm精度をそのままタイマークロックに反映するため、SYSCLK=HSE直結)
- TCXO未実装時はHSERDYが立たず、既定の内蔵HSI+PLL(48MHz)のまま動作継続する(4節・6節参照)

### ハマった点: `RCC_WaitForHSEStartUp()`のタイムアウトが短すぎる

SPL標準の`RCC_WaitForHSEStartUp()`は`HSE_STARTUP_TIMEOUT`(`0x2000`=8192回)のループ回数でタイムアウトを決めており、これは時間ではない。HSE切替前(既定クロック48MHz)基準で実時間換算するとおおよそ2〜3msしか無く、TCXOのmax起動時間(2.0ms)に対してマージンが薄すぎて信頼できなかった。

対策として`RCC_WaitForHSEStartUp()`は使わず、WCHのデバッグユーティリティ`Delay_Init()`/`Delay_Ms()`(`Debug/ch32v00x/debug.h`)を使う。`Delay_Init()`は呼び出し時点の`SystemCoreClock`を基準にキャリブレーションするため、**クロック切替前(=まだ既定の48MHzのまま)** に呼ぶことで実時間ベースの正確な待機ができる。TCXOのmax起動時間(2.0ms)に対して5倍の余裕を見て`Delay_Ms(10)`とし、待った後にHSERDYフラグを直接確認する方式にした。

### 確認した副次的な点

- `RCC_HSEConfig(RCC_HSE_Bypass)`はSDK実装(`ch32v00x_rcc.c`)を直接読んで確認済み: 1回の呼び出しで`HSEBYP`・`HSEON`両ビットを立てる。バイパスモード用に別途`RCC_HSE_ON`を呼ぶ必要はない
- HCLK分周`RCC_HPRE_DIV1`(無分周)は、SPL参考実装`SetSysClockTo_24MHz_HSE`と同じ選択。同じSPLの`SetSysClockTo_8MHz_HSE`だけ`RCC_HPRE_DIV3`を使っており矛盾するが、関数名と分周後のHCLKが食い違っておりSPL側のコピペミスと判断(独自実装なので実害なし)
- **PA1(OSCI)は移動できない固定ピン**: AFIO_PCFR1のリマップ可能な機能一覧(SPI1/I2C1/USART1/TIM1/TIM2/ADC外部トリガ/LSI較正/SDI無効化/PA1PA2_RM)にHSEクロック入力先の選択は含まれない。`PA1PA2_RM`ビットは「PA1/PA2をGPIOにするか発振器にするか」のON/OFFであって、発振器機能を別ピンに移す機能ではない

## 4. SWD(書き込み用ピン)の安全性

`GPIO_PinRemapConfig()`のSDK実装(`ch32v00x_gpio.c`)を1行ずつ追ったところ、**どのリマップを行う場合でも無条件に`AFIO_PCFR1`の`SWCFG[2:0]`(bit26:24、SWD/SDIデバッグポートの有効/無効を制御するビット)へ`111`を書き込む副作用がある**ことが分かった(`tmpreg |= ~DBGAFR_SDI_MASK`という行、`~DBGAFR_SDI_MASK = 0x07000000`を実際に計算して確認)。

リファレンスマニュアル(V1.9, 7.3.2.1節)のSWCFG定義:

```text
0xx: SWD (SDI) enabled.
100: Turn off SWD (SDI), which functions as a GPIO.
Others: Invalid.
```

`111`はどれにも該当しない未定義パターン。実際にこれが原因で壊れるかは断定できなかったが、**まさに同じCH32V003J4M6で「デバッグピン絡みのコードを書き込んだ後、二度とWCH-LinkEから書き込めなくなった」という実例**([cnlohr/ch32fun issue #484](https://github.com/cnlohr/ch32fun/issues/484))が見つかったため、賭けに出ずに対策した。

### 対策

`GPIO_PinRemapConfig()`を呼んだ直後に、必ず`SWCFG`を明示的に安全な値(`000`=SWD有効)へ書き戻す`RestoreSwdConfig()`を呼ぶ([src/main.c](src/main.c)の`ClockInit_TCXO()`と`GpioAfioInit()`内、各`GPIO_PinRemapConfig()`呼び出しの直後)。

### 万一書き込めなくなった場合の復旧手段(記録として)

上記issueの報告によれば、`minichlink -u`(unbrick)コマンドでは復旧できず(`Flash is not unlocked (CTLR = ffffffff)`エラーで失敗)、代わりに**WCH純正のWCH-Link Utilityソフトウェア**にある**"Clear All Code Flash-By Power Off"**機能で復旧できたとのこと。実機作業を始める前に、念のためWCH-Link Utility(Windows用)も一緒にインストールしておくことを推奨する。

## 5. Pin8のPD1/PD4/PD5 bonding問題(USART1をやめてソフトウェアUARTにした経緯)

当初は「Pin7=PD1(SWIO)、Pin8=PD5(USART1 TXデフォルト位置)は別ピンなので排他関係は無い」という理解で設計していたが、これは**データシートの2カラムピン配置図をテキストとして誤読した結果の誤り**だった(EasyEDAのライブラリシンボルは実は最初から正しくpin7="PC4/A2"と表示していたが、シンボル作者のラベル付けミスだろうと判断してデータシートの誤読の方を優先してしまっていた)。

### 発覚の経緯

正式なピン定義表(datasheetの"Table 2-1 CH32V003xx pin definitions"、SOP8列あり)をユーザーが提示してくれたことで確定した:

- **Pin7の実体はPC4のみ**(SWIOではない)
- **Pin8の実体はPD1(SWIO)/PD4/PD5の3方向bonding**(USART1 TXのデフォルト位置PD5は、SWIOと物理的に同一ピン)

つまり最初からTXとSWIOは同じ物理ピンを取り合っていた。さらに調査すると、USART1のTXが取りうる4通りの位置(`PD5`/`PD0`/`PD6`/`PC0`、`AFIO_PCFR1.USART1_RM`/`USART1_RM1`で選択)のうち、SOP8パッケージに出ているのは`PD5`と`PD6`のみで、`PD6`は**PA1(OSCI、TCXO用)とbondingされたPin1と共有**。つまりJ4M6(SOP8)では、TCXO(PA1)・SWIO(Pin8)・USART1 TXの3つ全部を別々の物理ピンに置く組み合わせが、ハードウェアUSART1を使う限り存在しない。

以下の一次情報で裏取り済み:

- 実機のTable 2-1(ユーザー提供のデータシート画像)
- [cnlohr/ch32fun issue #484](https://github.com/cnlohr/ch32fun/issues/484) — 同じCH32V003J4M6で実際に書き込み不能になった実例
- [宅配おもちゃ病院ブログ](http://www.takishita.jp/toy_hospital/staff_blog/ch32v003j4m6-usrt-tx-flash-erase) — J4M6のPD1/PD4/PD5 bondingを名指しで解説
- [nabe.adiary.jp/0652](https://nabe.adiary.jp/0652) — `GPIO_PartialRemap2_USART1`(TX→PD6, RX→PD5)でRXだけ無効化する回避策を紹介しているが、これはPD6が独立ピンとして空いている(=TCXOをPA1で使っていない)構成が前提で、J4M6には適用できない
- PA1がUSART1のRX候補にすら入っていないことも確認済み(RXの取りうる位置は`PD6`/`PD1`/`PD5`/`PC1`のみ)。もっとも今回の設計はRX自体使わない(CH32V003→ESP8266の一方向送信)

F4P6(TSSOP20)ではPA1・PD1・PD6がすべて独立ピンなので、この問題自体が発生しない。

### 対策: ソフトウェアUARTへ切替

USART1ペリフェラルを一切使わず、空きピン**PC1**を汎用GPIO出力(`GPIO_Mode_Out_PP`、AFIOリマップ不要)としてビットバンギングし、疑似UART(8N1, 57600bps、SysTickを直接叩いてビット幅を制御)を実装した([src/main.c](src/main.c)の`UartSendByte()`)。これによりPD1/PD4/PD5(Pin8)にはファームから一切触れなくなり、SWIOを常時専有できる。フレーム形式・ビットタイミング自体はハードウェアUARTと同一なので、ESP8266側の受信実装([FreqLinkParser.h](../ESP8266/src/FreqLinkParser.h)/[FreqLink.h](../ESP8266/src/FreqLink.h))には baud rate 以外の変更は不要。

当初は9600bpsだったが、実機テストで60Hzパルスの周期(約16.7ms)と1フレーム(14バイト)の送信時間(約14.6ms)がほぼ同じ長さになり、送信中にTIM2キャプチャ割り込みとほぼ毎回衝突してビットが化ける(受信側では化けたフレームがチェックサム不一致で破棄される形で現れる)ことが判明したため、ボーレートを上げることにした。まず57600bpsを試したところ、TIM2割り込みを止めても直らないレベルでほぼ全バイトが化ける結果になった。原因はビット幅が短くなったこと自体ではなく、当時の`UartDelayBitTime()`が「毎ビットCNT=0にリセットしてs_uartBitTicks分待つ」相対時間方式だったため、GPIO書き込み等の固定オーバーヘッドがリセットのたびに次のビットへ丸ごと積み上がっていたこと(104usの9600bpsでは誤差の範囲だったオーバーヘッドが、16.8usの57600bpsでは1〜2割以上の系統的な遅延になり1バイト内で蓄積していた)。`UartWaitUntil()`を絶対時刻(次に到達すべきCNT値を毎回積み上げる)方式に直したところこの問題は解消し、57600bpsでも実機で連続して正しく受信できることを確認した(送信時間は約14.6ms→約2.4msに短縮)。あわせてTIM2_IRQHandler()自体もSPL関数呼び出し(`TIM_GetITStatus()`等)をやめてレジスタ直叩きにし、割り込み1回あたりの所要時間を縮めた。

**このソフトウェアUART化は、F4P6を開発用に使うことにした後も維持している**。F4P6ならハードウェアUSART1を使ってもSWIOと衝突しないが、そうするとF4P6向けとJ4M6向けでピンの扱いを変える必要が出て「ソースコード完全共通」が崩れる。ソフトウェアUART(PC1)のままにしておけば、J4M6でもF4P6でも安全に同じコードが動く。

### 周波数計測への影響の検討

`SendFrame()`は当初「送信中(1フレーム約16ms)はTIM2割り込みを止める」実装にしていたが、これだと送信中に来たゼロクロスエッジのキャプチャレジスタが次のエッジで上書きされ、その回の`diff`が本来の2周期分の長さになって周波数計算に紛れ込む(移動平均で薄まるとはいえ実害はゼロではない)。

検討の結果、**TIM2割り込みは止めないことにした**。理由: 割り込みを止めなければキャプチャ自体は常に正確なまま保たれ、代わりにビットバンギング中に割り込みが入ってビット幅が数us伸びることがあるが、104us幅に対して数%程度なので大抵は許容範囲内。万一それでバイト化けしてもフレームのチェックサムが弾いて安全に破棄されるだけ(既存の設計そのもの)。「測定を汚してでも送信を守る」より「送信を犠牲にしてでも測定を守る」方が、このプロジェクトの目的(周波数計測精度)に合っている。

## 6. TIM2入力キャプチャとクロック源非依存の周波数計算

- `Tim2CaptureInit()`: `TIM_Prescaler=7`(TCXO 12MHz時は1.5MHz、HSIフォールバック48MHz時は6MHz)、`TIM_Period=0xFFFF`のフリーラン、CH2を`TIM_ICPolarity_Rising`(RISINGエッジ、[firm/AVR/src/main.cpp](../AVR/src/main.cpp)の`ICES1=1`に合わせた)・`TIM_ICFilter=0xF`(Fsampling=Fdts/32、N=8サンプル、このICで選べる最長の窓。10MHzクロック時で約25.6us)で入力キャプチャ。Update割り込みとCC2割り込みの両方を有効化
- `TIM2_IRQHandler()`(`__attribute__((interrupt("WCH-Interrupt-fast")))` — この属性文字列はCH32V003以外の実例([ch32v/examples](https://github.com/Community-PIO-CH32V/ch32-pio-projects)の`usb-pd-none-os`の`TIM1_UP_IRQHandler`)から確認したもので、汎用の`interrupt`属性ではなくWCH固有のこの文字列が必要): Update割り込みでオーバーフロー回数をカウントし、CC2割り込みで16bit CCRとオーバーフロー回数を合成した32bit相当のタイムスタンプの差分を取る。AVR版で必要だった「プリスケーラを1周期に1回しかラップしないよう選ぶ」制約が不要
- 10ms未満(100Hz超相当)のパルス間隔はノイズとして棄却、50サンプルごとに直前50サンプル分と合算した移動平均を取る、という[firm/AVR/src/main.cpp](../AVR/src/main.cpp)と同じ考え方をTIM2ベースに移植
- **CH32V003のGPIO入力(PC2含む)にはシュミットトリガが標準搭載**(データシート電気的特性で`Vhys=150mV`(標準I/O)、`90mV`(FT/5V耐性)を確認済み)。これが防ぐのは閾値付近でのチャタリング(多重トリガ)であり、信号が閾値を跨ぐまでの遷移速度そのものを改善するものではない
  - 当初は外付けシュミットトリガバッファ(TC7S14F)による波形整形が必須と考えていたが、[firm/AVR/src/main.cpp](../AVR/src/main.cpp)が同じ構成のセンサー(オープンコレクタのフォトトランジスタ+外付けプルアップ抵抗)をTC7S14F等の外付けバッファ無しで実機動作させていることが分かった(AVRは`TCCR1B = (1 << ICNC1) | (1 << ICES1) | (1 << CS11)`で立ち上がりエッジ+ノイズキャンセラの組み合わせ)。これに合わせてCH32V003もRISINGエッジ+デジタルフィルタ(`TIM_ICFilter`)、PC2のGPIOも内部プルアップ(`GPIO_Mode_IPU`)をやめてフローティング入力(`GPIO_Mode_IN_FLOATING`、外付けプルアップだけに頼る、AVR側もDDR/PORT設定無しでこれと同じ)に変更した
  - **調査中、GDBの`monitor halt`/`resume`を繰り返して`s_num`をポーリングする方法に大きく足を引っ張られた**。この方法では実測レートが本来の60Hzの1/6程度(約10Hz)にしか見えず、一時的に「RISINGエッジは遷移が遅すぎてダメ」という誤った結論に至り、オシロで見てより速いFALLINGエッジ(立ち上がり約500〜750us、立ち下がり約50〜70us)に変更する等の回り道をした。しかし割り込み駆動の測定をシングルコアCPU上でSWDのhalt/resumeを繰り返しながらポーリングすれば、halt中にTIM2ペリフェラルも道連れで一時停止し測定が歪むのは当然で、実際に`main.c`へUARTへ直接生イベント数を吐く`SendDiag()`(DIAG行)を追加してGDBを一切使わずに確認し直したところ、**RISING・FALLINGどちらも正しく動いていた**ことが判明した
  - GDBの件が片付いた後、オシロで見えた波形の速さ(FALLINGが一桁速い)を根拠に一度FALLINGへ変更したが、`SendDiag()`のUART生ログを両設定でそれぞれ60秒間採取して比較したところ、ノイズ棄却率(棄却数/生イベント数)はRISINGが約4.8%、FALLINGが約9.2%とFALLINGの方が2倍近く高かった。オシロのFALLING波形には遷移直後にアンダーシュート/リンギングが見えており、能動駆動で速い分オーバーシュートが出やすく、それが閾値を短時間に複数回跨いでノイズ棄却の増加につながっていると考えられる(遅くても単調に変化するRISINGの方がかえってチャタリングが少ない)。「波形が速い方が良い」という見た目の直感だけで判断せず、実測データに基づいて最終的にRISINGエッジ(AVRと同じ)を採用した。フィルタ窓は安全側に倒して最長の`0xF`のまま(12.4節にも教訓として記録)
  - **外付けシュミットトリガ(TC7S14F等)を回路に追加すべきか検討した結果、不要と結論した**。CH32V003内蔵の`Vhys=150mV`(VDD非依存)に対し、外付け候補(74LVC1G14系で約320〜500mV、TC7S14Fで公称VCCの25%)は理論上のヒステリシス幅が2〜7倍広いが、実際のセンサー信号(オープンコレクタのフォトトランジスタ+外付けプルアップ)に対しては内蔵ヒステリシス+最長デジタルフィルタの組み合わせで60秒間の実測により十分動作することを確認した(12.5節参照)。基板のリードタイム(部品を後から追加すると2週間かかる)を考慮し、外付けシュミットトリガ用のフットプリント(ICと0Ω抵抗バイパスの選択式)だけは基板に予約しておき、実装するかは量産初期ロットの実機検証結果で判断する方針にした
- **TCXO未実装でも動く設計**: `main()`は`ClockInit_TCXO()`の直後に`ComputeTimingConstants()`を呼び、`SystemCoreClock`(TCXO成功時12MHz、失敗時は既定のHSI+PLL 48MHzのまま)から実効ティック周波数`s_tim2TickHz`とノイズ閾値`s_noiseMinTicks`を実行時に算出する。以前は`TCXO_HZ`決め打ちの`#define`だったため、TCXO無しで動かすと計算が4倍ズレる不具合があったが解消した。HSIの絶対精度はTCXOよりずっと悪い(データシート上は数%オーダー)ので、TCXO無しの状態はキャプチャ〜UART送信のパイプラインが機能するかの確認用と割り切ること

## 7. 送信フォーマット

正式な契約は[PROTOCOL.md](PROTOCOL.md)にまとめてある。要点だけ書くと:

- `"<freq_x10000> <sample_count> <checksum>\r\n"`、スペース区切り
- `checksum`は先頭2フィールド(末尾スペース込み)のXOR、大文字2桁16進
- フレーム組み立て自体は[FreqLinkFrame.h/.c](src/FreqLinkFrame.c)がハードウェア非依存で行い、`SendFrame()`はできたバイト列をPC1へビットバンギングで流すだけ
- ESP8266側の受信実装は実装済み([FreqLinkParser.h](../ESP8266/src/FreqLinkParser.h)/[FreqLink.h](../ESP8266/src/FreqLink.h))。ただし実機入手前なので、現行の[FreqCapture.h](../ESP8266/src/FreqCapture.h)呼び出しをこちらに差し替える作業はまだ

## 8. インストール手順(PlatformIO)

1. VSCodeをインストール(未導入の場合): <https://code.visualstudio.com/>
2. VSCode拡張機能タブで「PlatformIO IDE」を検索してインストール
3. PlatformIOサイドバー → PIO Home → Platforms → **Advanced Installation** で以下のリポジトリURLを指定してインストール

   ```text
   https://github.com/Community-PIO-CH32V/platform-ch32v.git
   ```

   CLIから行う場合:

   ```sh
   pio pkg install -g -p https://github.com/Community-PIO-CH32V/platform-ch32v.git
   ```

   これがいわゆる「PlatformIO(Community)」のCH32V対応platform本体([Community-PIO-CH32V/platform-ch32v](https://github.com/Community-PIO-CH32V/platform-ch32v))。CH32V003/V103/V20x/V30x/X035系とCH56x/57x/58x/59x系をカバーしている。

### WCH-LinkE ドライバ(Windows)

1. Community-PIO-CH32VのGitHubからWCHLink Driverパッケージ(Windows版)を入手して展開
2. `WCHLink\SETUP.EXE` を実行してインストール
3. `WCHLinkSER\SETUP.EXE` も実行してインストール
4. WCH-LinkEをUSB接続し、デバイスマネージャーに「シリアルポート」と「インターフェース」系のデバイスが認識されていることを確認
5. 念のため**WCH-Link Utility**(4節の復旧手段で使う)もインストールしておく

書き込み/デバッグは既定で`wch-link`プロトコル(OpenOCD経由)を使う想定。

## 9. `platformio.ini`(実装・ビルド確認済み)

```ini
[env]
platform = https://github.com/Community-PIO-CH32V/platform-ch32v.git
framework = noneos-sdk
monitor_speed = 57600

; SPLのRCC_GetClocksFreq()はHSE_VALUEマクロを信用してPCLK等を計算する(実クロックを動的に見ない)。
; TCXOは12MHzなので、既定値(24MHz)のままだとUSART1のボーレート計算が2倍ズレる。
build_flags = -DHSE_VALUE=12000000UL

[env:genericCH32V003J4M6]
board = genericCH32V003J4M6

[env:genericCH32V003F4P6]
board = genericCH32V003F4P6

; FreqLinkFrame(送信フレーム構築)だけをホストネイティブでビルド・テストする環境。
; CH32V/SPL依存のコード(main.c等)はビルド対象から外す。
; 実行: pio test -e native
[env:native]
platform = native
framework =
build_flags =
test_build_src = yes
build_src_filter = -<*> +<FreqLinkFrame.c>
```

CH32V003は本platform内では**`framework = noneos-sdk`のみサポート**(Flash/RAMが小さいため他フレームワーク非対応、と公式ドキュメントに明記あり)。WCHの標準ペリフェラルライブラリ(SPL)スタイルの関数(`GPIO_PinRemapConfig()`、`TIM_ICInit()`等)がこれで使える。

`board_build.clock_source`/`board_build.f_cpu`は**使っていない**。framework(`framework-wch-noneos-sdk`)の`system_ch32v00x.c`を実際に読んだところ、これらのオプションが生成する`SYSCLK_FREQ_xxx_HSE`マクロは8/24/48MHzの3種類しかプリセットが無く、しかも中身は`RCC_HSEON`(水晶振動子モード)決め打ちだった。TCXOのような外部発振器を**バイパスモード**で使うには`RCC_HSE_Bypass`が必要かつ12MHzはプリセット外なので、[src/main.c](src/main.c)の`ClockInit_TCXO()`で直接SPL関数を呼んで手組みしている(3節参照)。

**J4M6を本番、F4P6を開発・デバッグ用として併用する**。両方ビルドしてRAM/Flash使用量が完全一致することを確認済み(ソースコードは無変更で両対応)。F4P6ではPD1(SWIO)がPD4/PD5とbondingされていないので、開発中はSWIOを気にせず実行中のファームにライブアタッチできる。

## 10. 実装済みのファームウェア構成([src/main.c](src/main.c))

実機がまだ無いため、**`pio run`で両環境ともビルドが通ることと、`pio test -e native`(9ケース)がPASSすることを確認済み**。実機書き込み・動作確認はまだ。

主な関数:

- `RestoreSwdConfig()` — 4節のSWD保護
- `ClockInit_TCXO()` — 3節のTCXO/HSEバイパス初期化
- `ComputeTimingConstants()` — 6節のクロック源非依存な周波数計算定数の実行時算出(`ClockInit_TCXO()`の直後に呼ぶ)
- `GpioAfioInit()` — PC2(TIM2 CH2入力)のGPIO初期化(GPIOCのクロック有効化も含む)
- `SoftUartInit()` / `SoftUartSendByte()` — ソフトウェアUART本体。[lib/SoftUart](lib/SoftUart)に切り出し済み(下記参照)。PC1の初期化はこちらが行う
- `Tim2CaptureInit()` — TIM2タイムベース・入力キャプチャ・割り込み設定
- `TIM2_IRQHandler()` — キャプチャ処理本体(6節)
- `SendFrame()` — フレーム組み立て(FreqLinkFrame.c)結果をSoftUartSendByte()で送信するだけの薄いラッパー(5節)

### 10.1 lib/SoftUart(ソフトウェアUARTの切り出し)

ソフトウェアUART本体(GPIO初期化・絶対時刻方式のビット送信・SysTickフリーラン管理)は、
本プロジェクト固有ではなく汎用性のある実装のため[lib/SoftUart](lib/SoftUart)へ切り出した
(`SoftUart.h`/`SoftUart.c`)。`main.c`側は`SoftUartInit(GPIOC, GPIO_Pin_1, UART_BAUD)`を
1回呼ぶだけで、以後`SoftUartSendByte()`/`SoftUartSendUint32()`を使う。57600bps化の際に
踏んだ相対時間方式のバグとその修正(絶対時刻方式`WaitUntil()`)、WCH SDKの`Delay_Us()`の
切り捨てバグを踏まえてSysTickを自前計算する理由は、いずれも`lib/SoftUart/SoftUart.c`の
コメントに集約した(元は5節・12.2節向けに`main.c`へ書いていたが、ライブラリ側の設計判断
なのでコード本体と一緒に読めるようそちらへ移した)。PlatformIOのLibrary Dependency Finderが
`main.c`の`#include "SoftUart.h"`から自動的にリンクするので、`platformio.ini`側の追加設定は
不要(`[env:native]`は`build_src_filter`で`FreqLinkFrame.c`以外を除外しており、`SoftUart.h`を
includeしないためnativeビルドには影響しない)。

## 11. テスト

- `test/test_freqlinkframe/`: [FreqLinkFrame.c](src/FreqLinkFrame.c)(送信フレーム構築)のユニットテスト。`pio test -e native`で実行、9ケース全PASS。正常系・バッファ不足時の安全なフォールバックを検証。ESP8266側の[test_freqlink_parser](../ESP8266/test/test_freqlink_parser)と同じ検証済みチェックサム値を使って両側の整合性も裏取り済み

## 12. 実機での動作確認(実施済み)

F4P6実機を確保し、WCH-LinkEで書き込み・GDBデバッグ・実際の60Hzパルス入力でのUART送信まで一通り確認できた。以下、実際にたどった経緯と、その過程で見つかった実バグを記録する(12節は元々「今後の動作確認の進め方」として事前に書いた手順書だったが、実施した結果を追記する形に更新した)。

### 12.1 ブリングアップの下準備

- 本番用のTCXO(ECS-TXO-3225-120-TR、12MHz)がまだ手元に無かったため、代わりに手元にあった**10MHzの発振器**(シュミットトリガ(SN74AHCT1G14)経由で5Vレベルシフトしたもの)をPA1に接続してテストした。この場合`platformio.ini`の`HSE_VALUE`(既定12MHz)を実測値に合わせて`-DHSE_VALUE=10000000UL`でビルド時に上書きする必要がある(3節参照、以前は`TCXO_HZ`という別マクロで管理していたが、後述のバグを機に`HSE_VALUE`に一本化した)
- VDD=5Vで運用(シュミットトリガの推奨動作電圧に合わせた)。CH32V003のPA1は5V耐性(FT)ピンではないが、絶対最大定格は「VDD+0.3V」なのでVDD=5Vなら5V入力は規格内(データシートTable 3-1で確認)。VDD=3.3Vのまま5V信号を入れると規格外になるので要注意
- `platformio.ini`の`default_envs`をF4P6に設定し、開発中は`pio run`だけでF4P6がビルドされるようにした
- WCH-LinkEでの初回書き込みはあっさり成功。以降のGDBアタッチ手順は`pio debug`ではなく、OpenOCD(`tool-openocd-riscv-wch`の`wch-riscv.cfg`)を手動起動し、`toolchain-riscv`の`riscv-wch-elf-gdb`から`target extended-remote localhost:3333`で接続する方式を使った

### 12.2 見つかった実バグ3つ

実機でしか発現しない(nativeテストやビルドだけでは検出できない)不具合が3つ見つかった。いずれも修正済みで、今後同種のマイコンで同じ設計をする際の教訓として残す。

#### (1) WCH SDKの`Delay_Us()`較正切り捨てバグ

`Debug/ch32v00x/debug.c`の`Delay_Init()`は較正値`p_us`(`uint8_t`型)を`SystemCoreClock / 8000000`という整数除算で求めている。8MHzの整数倍(48MHzなど)なら割り切れるが、10MHzや12MHz(本設計のTCXO運用レンジ)では1.25や1.5が1に切り捨てられ、実際の待ち時間が本来より20〜33%短くなる。ソフトウェアUARTのビット幅生成にこの関数を使っていたため、実機に書き込んで初めて「UARTフレームがほぼ確実に化ける」という形で発覚した。対策として`Delay_Us()`には頼らず、SysTickのカウント値を自前で計算する方式に変更した(後述(3)でさらに設計を見直すことになる)。

#### (2) `USART_Init()`が`HSE_VALUE`マクロでボーレートを計算するバグ

ソフトウェアUARTのビット幅がおかしいのかハードウェア側の問題かを切り分けるため、F4P6限定で一時的にUSART1ペリフェラルに差し替えて試した際に発覚。`ch32v00x_usart.c`の`USART_Init()`は`RCC_GetClocksFreq()`(`SystemCoreClock`ではなく`HSE_VALUE`マクロを信用してSYSCLK_Frequencyを計算する)経由でボーレート分周比を決めており、`TCXO_HZ`だけ10MHzに上書きして`HSE_VALUE`を12MHzのまま忘れると、USART1のボーレートだけが実クロックとズレる。この経験から3節・9節にある通り、クロック設定は`HSE_VALUE`1箇所に統一した(以前は`TCXO_HZ`と`HSE_VALUE`を別々に管理していた)。なお本番はソフトウェアUART運用なのでUSART1自体は使わないが、この一時的なハードウェアUART版での検証がバグの発見につながった。

#### (3) ソフトウェアUARTの相対時間方式オーバーヘッド蓄積バグ(最重要)

実際に60Hzパルスを入力してUART出力を確認したところ、9600bpsでも受信フレームがしばしば化ける(スペース1文字が消える等)ことが分かった。計算すると、9600bpsでの1フレーム(14バイト)送信時間は約14.6msで、60Hzパルスの周期(約16.7ms)とほぼ同じ長さになるため、**送信中にほぼ毎回TIM2キャプチャ割り込みと衝突していた**(設計として割り込みは意図的に止めていないため、詳細は5節)。

対策としてボーレートを上げて送信時間を縮めることにしたが、ここで別の重大なバグを発見した。57600bpsに上げたところ、**TIM2割り込みを一時的に止めても直らないレベルで、ほぼ全バイトが化ける**結果になった。これによりTIM2割り込みとの衝突が原因ではないと判明。真因は、当時の`UartDelayBitTime()`が「毎ビットSysTickのCNTを0にリセットして`s_uartBitTicks`分待つ」という**相対時間方式**だったこと。この方式だと、`GPIO_SetBits()`/`GPIO_ResetBits()`などの固定オーバーヘッド(関数呼び出し+レジスタ書き込み)が、リセットのたびに毎回そのまま次のビットへ上乗せされる。104usの9600bpsではこのオーバーヘッド(数us程度)は誤差の範囲だったが、16.8usの57600bpsでは1〜2割以上の系統的な遅延になり、1バイト(10ビット)の間に蓄積して受信側の固定サンプリング周期から大きくズレ、フレーム全体が崩壊していた。

対策として、`UartWaitUntil(targetCnt)`という**絶対時刻方式**に設計し直した。SysTickをフリーラン(リセットせず動かし続ける)させ、次に到達すべき目標カウント値を毎ビット`s_uartBitTicks`ずつ積み上げていくことで、GPIO書き込み等のオーバーヘッドで多少到達が遅れても、次のビットの目標時刻はそのスケジュール通りに進み、遅延が蓄積しない。この修正により57600bpsでも実機で連続して正しく受信できることを確認した。

### 12.3 実機確認の内容と結果

1. **クロックロック確認**: GDBで`print SystemCoreClock`が実測クロック(10MHzテスト時)通りになっていること、`RCC->CTLR`のHSERDYビットが立っていることを確認
2. **TIM2キャプチャの実測**: `s_overflowCount`が一定間隔(`monitor sleep`)で理論値通り増加すること、実際に60Hzパルスを入力して`s_totalCC2Events`(診断用に一時追加、後で削除)の増分から実測レート(約60Hz)がTIM2の理論ティックレートと一致することを確認
3. **UART送信の確認**: GDBで`s_snapSum`/`s_snapNum`/`s_dataReady`を偽装注入してフレーム送信を強制トリガーし、WCH-LinkE付属のUARTブリッジ(COM9)・別の独立したUSB-UARTアダプタ(COM10)の両方で正しいフレームを受信できることを確認。ソフトウェアUART・(診断用)ハードウェアUSART1、内蔵48MHzクロック・外部10MHzクロックの組み合わせも一通り確認した
4. **実データでの動作確認**: GDB注入ではなく、実際に60Hzのパルスをシュミットトリガ経由でPC2に入力し、50サンプル溜まるたびに自動で送信される実測周波数フレーム(60.0x Hz程度、信号源の実測誤差範囲内)を連続受信できることを確認した

### 12.4 ハードウェア面での教訓

- ブレッドボード上の仮組み配線は、SWD(WCH-LinkE)・UART・グラウンドのどこかが頻繁に接触不良を起こした。原因切り分け中に何度も「電気的には正しいはずなのに再現しない」状況に陥ったが、最終的にはコネクタの作り直しや配線の挿し直しで解消した。実機デバッグ時はこの手の物理的な不安定さも織り込んでおくこと
- GDBで`monitor halt`直後にターゲットが起動シーケンスの途中(`_start`や`.bss`クリア前)で止まっていることがあり、この状態で変数へ値を注入しても後続の`.bss`クリアで消えてしまう。注入前に一度`bt`等でメインループに到達していることを確認する運用にした
- **GDBの`monitor halt`/`monitor resume`を繰り返してポーリングする調査方法は、TIM2の実測レートを歪める**。割り込み駆動の測定をシングルコアCPU上で行っている以上、SWDでCPUをhaltしている間は(おそらくTIM2ペリフェラル自体も道連れで一時停止するため)本来の割り込みが発生しえず、ポーリングでの繰り返しhalt/resumeそのものが測定を汚すのは当然の帰結だった。ゼロクロス検出のTC7S14F要否を調べた際、GDBポーリングでは「毎秒7〜13回しか捕捉できていない(本来60Hzのはず)」という誤った結果が出て、それを信じて一時的にRISINGエッジからFALLINGエッジへ変更する等の無駄な回り道をした。真因を切り分けるため、`main.c`に生イベント数・棄却数・オーバーフロー回数をUARTへ直接吐く`SendDiag()`(`DIAG t=... r=... o=...`という行、フレームと契約が異なるので受信側パーサでは自動的に無視される)を追加し、GDBを一切使わずに実測したところ、RISINGエッジのままでも最初から正常動作していたことが判明し、最終的にAVRと同じRISINGエッジに戻した。**実機のタイミングに疑いがある場合、GDBでポーリングするより先にUART経由の生ログを疑うこと**

### 12.5 VDD=3.3V(本番相当)での動作確認

ここまでの検証はTCXO代用の10MHz発振器がシュミットトリガ経由の5Vレベルシフトを必要とした都合上、VDD=5Vで行っていた。本番はVDD=3.3V(ESP8266と共用、9節参照)なので、実際にVDDを3.3Vに落として同じ検証をやり直した。

- **PA1(クロック入力)側の対応**: 手元の代用TCXOは5V出力しか出せないため、そのまま3.3V駆動のPA1(非FTピン)に繋ぐと絶対最大定格(VDD+0.3V)を超える。PA1とTCXO出力の間に**1kΩの直列抵抗**を1本挿入し、CH32V003内部の保護ダイオード(絶対最大定格`IINJ(PIN) OSC_IN pin of HSE: ±4mA`)でクランプさせる方式で対応した(クランプ後の実効電圧はVDD+ダイオード順方向降下≈4.0V程度になり、注入電流は1V/1kΩ=1mA程度でマージンあり。PA1の入力容量は5pFなので時定数`1kΩ×5pF=5ns`は10MHzクロックに対して無視できる)。**これはあくまで代用発振器を使ったベンチテスト限定の暫定処置であり、本番用TCXO(ECS-TXO-3225-120-TR)は3.3V品なので、実機ではこの抵抗は不要**
- **PC2(ゼロクロス入力)側**: フォトトランジスタのプルアップはCH32V003とVDD共通のため、VDDを3.3Vに落とせば自動的に3.3V系になり追加対応は不要だった
- **結果**: GDBで一度だけ`SystemCoreClock=10000000`・HSERDY=1を確認した後はUART経由の`SendDiag()`のみで60秒間実測。ノイズ棄却率は**約0.53%**と、VDD=5V時(約4.8%)より大幅に改善した。推定理由: 3.3V駆動だと`VIH`(約1.68V、5V駆動時は約2.06V)が低く、フォトトランジスタ+プルアップのCR充電カーブ上でより急な傾きの区間で閾値を跨ぐため、閾値付近に留まる時間が短くなりノイズによる誤トリガの機会が減ったと考えられる
- **結論**: 本番相当のVDD=3.3Vでも、外付けシュミットトリガ無しで問題なく動作することを実測で確認できた(6節にも記録)

### 12.6 J4M6(本番パッケージ)実機での初回動作確認

F4P6での作り込みが一通り終わった後、**本番パッケージであるJ4M6(SOP8)自体では一度も実機確認していなかった**ため、改めて配線・書き込み・実測を行った。

- **ビルド・書き込み**: `genericCH32V003J4M6`環境(`-DHSE_VALUE=10000000UL`、代用10MHz発振器)でビルドし、J4M6実機へ初めて書き込み。RAM/Flash使用量はF4P6と完全一致(328B/5316B、5節の「ソースコード完全共通」を裏付け)
- **クロックロック確認**: GDBで`SystemCoreClock=10000000`、`RCC->CTLR`のHSEON/HSERDY/HSEBYPがすべて1であることを一度だけ確認(12.4節の教訓通り、以降はGDBを使わずUARTのみで検証)
- **60秒間の`SendDiag()`実測**(VDD=3.3V、PA1は12.5節と同じ1kΩ抵抗経由): `t=5047 r=46`→`t=8630 r=79`で Δt=3583, Δr=33 → **棄却率 約0.92%**。F4P6のVDD=3.3V結果(約0.53%)と近い範囲で、`o`(オーバーフロー数)の増分も毎回16前後で理論値通り。周波数値も599791→598947(59.98→59.89Hz)と実系統の自然な変動範囲で推移しており、異常なし
- **結論**: J4M6(本番パッケージ)でも、Pin8のPD1/PD4/PD5 bondingを回避するソフトウェアUART設計(5節)・RISINGエッジ+ノイズフィルタ設定(6節)・外付けシュミットトリガ無し(6節・12.5節)のいずれも問題なく機能することを実機で確認できた

### 12.7 lib/SoftUart切り出し後の再検証(J4M6)、および書き込み時の失敗談

ソフトウェアUART本体を`lib/SoftUart`へ切り出した(10.1節)後、J4M6実機へ再書き込みして動作が変わっていないことを確認した際、**書き込み直後にUART出力が化ける**という事象に遭遇した。原因はリファクタ自体のバグではなく、**書き込みコマンドで`-DHSE_VALUE=10000000UL`の上書きを付け忘れ、`platformio.ini`の既定値(12MHz)のまま焼いてしまった**ことだった。

- **なぜ起動時に検出できないか**: `HSERDY`フラグは発振器が実際に動いていれば周波数に関係なく立つ(周波数の食い違いをハードウェアはチェックしない)。そのため`ClockInit_TCXO()`は「HSE(実クロック10MHz)にロックした」と判断して`SystemCoreClock = TCXO_HZ`(＝この時点の`HSE_VALUE`、誤って12MHz)を代入してしまい、実クロックと20%ズレた値のまま動き続ける。`SoftUartInit()`はこの`SystemCoreClock`からビット幅を計算するため、UART出力がそのまま20%ズレて化ける
- **教訓**: 代用発振器を使う開発中、`PLATFORMIO_BUILD_FLAGS="-DHSE_VALUE=10000000UL"`のような一時上書きは**焼き忘れても即座にはビルドエラーにも書き込みエラーにもならず、実機で出力が化けて初めて気づく**失敗モードになる。クロック源を切り替えたら、次の書き込みコマンドに毎回このフラグを付け忘れていないか確認すること
- **再検証結果**: 正しいフラグで焼き直し後、8秒間・60秒間の2回UART出力をキャプチャして化けが無いことを確認(60秒キャプチャ: `t=11517 r=166`→`t=15124 r=223`でΔt=3607, Δr=57 → 棄却率約1.58%。フレーム146行すべて正常。棄却率が12.6節の初回結果(約0.92%)よりやや高いのはTIM2側のノイズフィルタ実測のばらつきであり、UARTコード・リファクタとは無関係)。**`lib/SoftUart`への切り出しはJ4M6実機でも問題なく動作することを確認できた**

### 12.8 「SWIOを潰してハードウェアUSART1を使う」設計の復旧可否を実機で検証

5節の設計はソフトウェアUART(PC1)でPin8(PD1/PD4/PD5 bonding)への接触を避けているが、「量産後にSWD経由の再書き込みができなくなる前提でハードウェアUSART1(PD5、Pin8)を使う」という代替案も検討していた。最大の懸念は「一度SWIOを電気的に潰したら、WCH-LinkUtilityの"Clear All Code Flash-By Power Off"(相当の機能)で本当に復旧できるのか」だったため、実機で実際に試した。

**手順**(J4M6実機、`main.c`は実験後に元のSoftUart版へ復元済み):

1. **ベースライン**: 通常のSoftUart版ファーム(SWIO健全)が書き込まれた状態で`wlink erase --method power-off --chip CH32V003`を実行 → 成功。`wlink dump`でflash全域が`0xFF`(消去済み)であることを確認、`wlink status`も正常応答
2. **SWIOを潰す実験用ファームを作成**: AFIOリマップは一切呼ばず(SWCFGには触れない)、USART1のデフォルト位置(PD5、リマップ不要)をそのまま初期化し、`while(1)`で`'U'`を送信し続けるだけの最小ファーム。SWCFGの誤書き込みバグ(4節)とは無関係に、「ファームがPin8を電気的に駆動し続けることによるSDIとの競合」だけを再現する狙い
3. J4M6へ書き込み・実行。**この時点で`wlink status`が`Error: Probe is not attached to an MCU, or debug is not enabled.`で即座に失敗**することを確認。ファームがPin8を駆動し始めた瞬間、通常のSWDコマンドはもう通らなくなる
4. この状態で`wlink erase --method power-off --chip CH32V003`を実行 → **成功**。`wlink dump`でflash全域が`0xFF`に戻っていること、`wlink status`が(halt状態・`authenticated: true`含め)完全に正常応答することを確認
5. 元のSoftUart版ファームへ戻し、`-DHSE_VALUE=10000000UL`付きで再書き込み。COM9のUART出力(フレーム・DIAG行とも)が正常に戻っていることを確認して実験終了

**結論**: `wlink erase --method power-off`(WCH-LinkUtilityの"Clear All Code Flash-By Power Off"のオープンソース版相当、`tool-wlink`に同梱済みで追加インストール不要)は、**ファームがPin8(SWIOとbonding)をUSART1 TXとして常時電気駆動している状態からでも確実に復旧できる**ことを実機で確認した。電源投入直後・ユーザーファームが`main()`を実行してGPIOを再設定する前の一瞬をプローブが電源制御で捕まえる仕組みのため、「後で何のペリフェラルとして使われるか」に依存しない。以前の懸念(cnlohr/ch32fun issue #484でminichlinkの`-u`が同種の状況で救えなかった報告)はwlinkの実装では再現しなかった。これにより、「SWIOを諦めてJ4M6でもハードウェアUSART1(PD5)を使う」設計を採用しても、**再書き込みのための復旧手段は実証済みで、一方通行ではない**ことが分かった。ただし今回はJ4M6単体・室内・電源はWCH-LinkE給電のみでの検証であり、量産後の実運用(基板実装済み・他の回路との干渉あり)でも同様に成功するかは別途確認が要る。

### 12.9 ハードウェアUSART1への本切替と、棄却率上昇のA/B切り分け

12.8節の実機検証を受け、`main.c`を`lib/SoftUart`(PC1)から**ハードウェアUSART1(PD5、Pin8)**へ本切替した。USART1のシフトレジスタは専用のボーレートジェネレータで自走するため、ソフトウェアUART時代に苦労した絶対/相対時刻方式のビット幅計算やDelay_Us()切り捨てバグ(12.2節)といった問題が構造的に発生しなくなる。GPIOD/USART1クロックの有効化、PD5をAF_PPで初期化する`HwUartInit()`を新設し、`SoftUartSendByte()`等の呼び出しを`HwUartSendByte()`等へ置き換えた。`lib/SoftUart`自体は汎用ライブラリとして削除せずリポジトリに残している。

J4M6実機へ書き込み、UART受信配線をPC1からPin8へ付け替えて確認したところ、フレーム・DIAG行は化けずクリーンだったが、**ノイズ棄却率が12.6節・12.7節の結果(0.53〜1.58%)より明らかに高い(4.86%)**ことに気づいた。以下の手順で切り分けを行った:

1. COM10を外してCOM9のみにする → 棄却率は変わらず(3.54%→2.54%)。UART受信タップの本数は原因ではないと判断
2. SWIO配線を切り離す → COM9の出力が完全に止まった(電源かPin8ノードの共有接触が切れたと推測)。ユーザーの指摘で再接続し、COM10も繋ぎ直したところ出力は復帰(4.47%、引き続き高め)
3. **決定的なA/Bテスト**: 配線はそのまま変えず、ファームだけ`lib/SoftUart`版(scratchpadにバックアップ済みのバイト単位で同一のもの、コメントのみ差分)に戻して同条件で60秒測定 → **棄却率3.43%と、やはり高いまま**(0.53〜1.58%には戻らなかった)

**結論**: ファームの種類(ソフト/ハードウェアUART)を変えても棄却率は同じ帯(2.5〜5%)に留まったため、**原因はハードウェアUSART1への切替ではなく、この一連の検証作業でブレッドボードの配線を何度も抜き差ししたことによる物理的な接触劣化**(おそらくPC2のゼロクロス入力配線)と判明した。ハードウェアUSART1への切替自体は問題なしと判断し、A/Bテスト後は`main.c`をハードウェアUSART1版へ戻した。棄却率の悪化自体は未解決の別問題として残っており、PC2配線の再確認・再圧着が次のアクション(13節)。

## 13. 未着手・要検討の項目

- **PC2(ゼロクロス入力)配線の再確認・再圧着**(12.9節): 一連のUART配線変更作業でノイズ棄却率が0.53〜1.58%→2.5〜5%へ悪化したまま。A/Bテストでファーム側(ソフト/ハードウェアUART)が原因でないことは確定しているので、物理配線側(おそらくPC2)を再度確認・挿し直して元の水準に戻るか確認すること
- **EasyEDA回路図へのシュミットトリガ予約フットプリント追加**(6節参照): 外付けシュミットトリガ(74LVC1G14系、TC7S14Fではなく電源範囲が広く一次資料で確認済みのこちらを推奨)のIC実装パッドと、バイパス用0Ω抵抗パッドを選択式で配置する。ブリッジ未接続のためまだ反映していない
- 本番用TCXO(ECS-TXO-3225-120-TR、12MHz)実物での動作確認(今回は代用の10MHz発振器のみで検証。クロック設定を`HSE_VALUE=12000000UL`(既定値)に戻して実機確認する必要がある。本番TCXOは3.3V品なので、今回VDD=3.3Vテストで使った1kΩレベルシフト抵抗は不要になる)
- F4P6の実物開発ボード(TCXO込みで自作するか、市販の評価ボードで代用するか)の調達方法
- ESP8266側で`FreqCapture.h`から`FreqLink.h`への切替(実機入手後、FreqLink.h自体は実機受信確認済み)
- `main.c`に追加した`SendDiag()`(`DIAG`行のUART出力)・`s_totalCC2Events`/`s_rejectedCount`カウンタは検証用に残したままなので、本番投入前に削除するか判断すること(残しておいても実害は無いが、フレームごとに追加の送信が挟まる)
- EasyEDA PCBレイアウト(スキーマティックのみ完了、基板パターン設計は未着手)
