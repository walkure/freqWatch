# CH32V003 周波数計測センサー: 調査・設計まとめ

電源周波数計測をESP8266から外出しするCH32V003ボード([firm/ESP8266](../ESP8266)のCLAUDE.mdに背景あり)の設計の参照資料。チップとピンの選定、クロック、SWD、入力キャプチャ、開発環境を扱う。実機での試行錯誤と途中経過は[BRINGUP_LOG.md](BRINGUP_LOG.md)、概要とビルド・書き込みの手順は[README.md](README.md)にある。

送信フレームの契約(ESP8266側が実装済みのパーサと合わせる部分)は[PROTOCOL.md](PROTOCOL.md)を参照。こちらは実装・ハードウェアの背景と経緯のまとめ。

## 1. チップ・パッケージ

- チップ: **CH32V003**(RISC-V、48MHz、16KB Flash、2KB SRAM)
- **本番: CH32V003J4M6(SOP-8)** — 3.9×5.0mm、約19.5mm²、ピンピッチ1.27mm。PCBA実装前提なので手はんだの制約は無い
- **開発・デバッグ: CH32V003F4P6(TSSOP-20)** — 4.4×6.5mm、約28.6mm²(J4M6比+約47%)、ピンピッチ0.65mm
- 両方ともJLCPCBの部品ライブラリで**Extended Parts**扱い(Basic Partsではないが、実在庫は複数パッケージ・テーピング違いのSKUで確認済み)
- J4M6とF4P6は**ソースコードを完全に共有**できる([platformio.ini](platformio.ini)で2環境、後述)。理由は5節を参照

選定の経緯: 「TCXO駆動できる外部発振器入力」と「ハードウェア入力キャプチャ」を両方持つチップの中で最小パッケージを探し、STM32(パッケージ最小でもJ4M6より大きい)やPIC10F系(SOT23-6まで小型化できるが入力キャプチャが無い)と比較してCH32V003 J4M6に決めた。

## 2. ピン配置(最終版)

UARTの出力はハードウェアUSART1(PD5、J4M6ではPin8)。当初はSWIOとの衝突を避けてPC1のソフトウェアUARTにしていたが、SWIOを潰しても復旧できることを確かめて切り替えた(5節、[BRINGUP_LOG.md](BRINGUP_LOG.md) 1.8〜1.9節)。PC1は未使用。

**J4M6(SOP8)の場合**(公式データシートTable 2-1のSOP8列で確定。当初pin7/pin8の対応を誤読していた経緯は5節):

| Pin | 信号 | 用途 |
|---|---|---|
| 1 | PD6 / **PA1(OSCI)** | TCXO 12MHz直結。PD6側は不使用 |
| 2 | VSS | GND |
| 3 | PA2(OSCO) | 未接続(HSEバイパスモードなのでOSC_OUTは不要) |
| 4 | VDD | 3.3V |
| 5 | PC1 | 未使用(以前はソフトウェアUART TX) |
| 6 | **PC2** | ゼロクロスパルス入力 → TIM2 CH2(要リマップ) |
| 7 | PC4 | 未使用(予備) |
| 8 | **PD1(SWIO)** / PD4 / **PD5(USART1 TX)** | 3方向bonding。ハードウェアUSART1のTXとして使う([BRINGUP_LOG.md](BRINGUP_LOG.md) 1.9節)。実行中はSWD経由の通常アクセスができなくなるが、`wlink erase --method power-off`で復旧可能([BRINGUP_LOG.md](BRINGUP_LOG.md) 1.8節) |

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

## 5. Pin8のPD1/PD4/PD5 bondingとUART出力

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

### UART出力: ハードウェアUSART1(PD5)を使う

- J4M6ではUSART1のTX(PD5)がSWIOと同じPin8なので、ファームがUSART1を有効にするとSWDでつながらなくなる。
- それでもハードウェアUSART1を使っている。`wlink erase --method power-off`(WCH-LinkEが電源を入れ直し、ファームが動き出す前に消去する)で再書き込みできることを実機で確かめたため([BRINGUP_LOG.md](BRINGUP_LOG.md) 1.8節)。手順は[README.md](README.md)の「書き込み」。
- ハードウェアUSART1はシフトレジスタが専用のボーレートジェネレータで自走するので、送信中にTIM2の割り込みが入ってもビットが化けない。ソフトウェアUART(ビットバンギング)では、割り込みでビット幅が伸びる・オーバーヘッドが積み上がる、といった問題を実機で何度も踏んだ([BRINGUP_LOG.md](BRINGUP_LOG.md) 1.2節)。
- 送信中もTIM2の割り込みは止めない。止めると送信中に来たエッジのキャプチャが上書きされ、2周期分の間隔が計算に紛れ込むため。
- 本番基板に載せたまま(3.3VをESP8266と共有した状態で)power-off消去ができるかは、まだ確かめていない。

## 6. TIM2入力キャプチャとクロック源非依存の周波数計算

- `Tim2CaptureInit()`: `TIM_Prescaler=7`(TCXO 12MHz時は1.5MHz、HSIフォールバック48MHz時は6MHz)、`TIM_Period=0xFFFF`のフリーラン、CH2を`TIM_ICPolarity_Rising`(RISINGエッジ、[firm/AVR/src/main.cpp](../AVR/src/main.cpp)の`ICES1=1`に合わせた)・`TIM_ICFilter=0xF`(Fsampling=Fdts/32、N=8サンプル、このICで選べる最長の窓。10MHzクロック時で約25.6us)で入力キャプチャ。Update割り込みとCC2割り込みの両方を有効化
- `TIM2_IRQHandler()`(`__attribute__((interrupt("WCH-Interrupt-fast")))` — この属性文字列はCH32V003以外の実例([ch32v/examples](https://github.com/Community-PIO-CH32V/ch32-pio-projects)の`usb-pd-none-os`の`TIM1_UP_IRQHandler`)から確認したもので、汎用の`interrupt`属性ではなくWCH固有のこの文字列が必要): Update割り込みでオーバーフロー回数をカウントし、CC2割り込みで16bit CCRとオーバーフロー回数を合成した32bit相当のタイムスタンプの差分を取る。AVR版で必要だった「プリスケーラを1周期に1回しかラップしないよう選ぶ」制約が不要
- 直前の有効なエッジから10ms未満(100Hz超相当)のパルスはノイズとして棄却し、基準点は進めない([firm/AVR/src/main.cpp](../AVR/src/main.cpp)と同じ考え方)
- TCXOで刻んだ1秒ごとに区切り、区間内の有効周期数と区間長から周波数を求める(1秒ゲート方式、[PROTOCOL.md](PROTOCOL.md)「物理層」)。送る値は今回+前回フレームの約2秒ぶん
- **CH32V003のGPIO入力(PC2含む)にはシュミットトリガが標準搭載**(データシート電気的特性で`Vhys=150mV`(標準I/O)、`90mV`(FT/5V耐性)を確認済み)。これが防ぐのは閾値付近でのチャタリング(多重トリガ)であり、信号が閾値を跨ぐまでの遷移速度そのものを改善するものではない
  - 当初は外付けシュミットトリガバッファ(TC7S14F)による波形整形が必須と考えていたが、[firm/AVR/src/main.cpp](../AVR/src/main.cpp)が同じ構成のセンサー(オープンコレクタのフォトトランジスタ+外付けプルアップ抵抗)をTC7S14F等の外付けバッファ無しで実機動作させていることが分かった(AVRは`TCCR1B = (1 << ICNC1) | (1 << ICES1) | (1 << CS11)`で立ち上がりエッジ+ノイズキャンセラの組み合わせ)。これに合わせてCH32V003もRISINGエッジ+デジタルフィルタ(`TIM_ICFilter`)、PC2のGPIOも内部プルアップ(`GPIO_Mode_IPU`)をやめてフローティング入力(`GPIO_Mode_IN_FLOATING`、外付けプルアップだけに頼る、AVR側もDDR/PORT設定無しでこれと同じ)に変更した
  - エッジは立ち上がり(RISING)を使う。立ち下がりの方がオシロでは速く見えるが、遷移直後のリンギングで棄却率が約2倍(RISING約4.8%、FALLING約9.2%、60秒ずつの実測)になった。調査中にGDBのhalt/resumeでポーリングして測定を歪め、遠回りした経緯は[BRINGUP_LOG.md](BRINGUP_LOG.md) 1.4節・4.7節
  - **外付けシュミットトリガ(TC7S14F等)を回路に追加すべきか検討した結果、不要と結論した**。CH32V003内蔵の`Vhys=150mV`(VDD非依存)に対し、外付け候補(74LVC1G14系で約320〜500mV、TC7S14Fで公称VCCの25%)は理論上のヒステリシス幅が2〜7倍広いが、実際のセンサー信号(オープンコレクタのフォトトランジスタ+外付けプルアップ)に対しては内蔵ヒステリシス+最長デジタルフィルタの組み合わせで60秒間の実測により十分動作することを確認した([BRINGUP_LOG.md](BRINGUP_LOG.md) 1.5節)。基板のリードタイム(部品を後から追加すると2週間かかる)を考慮し、外付けシュミットトリガ用のフットプリントの扱いは[BRINGUP_LOG.md](BRINGUP_LOG.md) 2.2〜2.3節
- **TCXO未実装でも動く設計**: `main()`は`ClockInit_TCXO()`の直後に`ComputeTimingConstants()`を呼び、`SystemCoreClock`(TCXO成功時12MHz、失敗時は既定のHSI+PLL 48MHzのまま)から実効ティック周波数`s_tim2TickHz`とノイズ閾値`s_noiseMinTicks`を実行時に算出する。以前は`TCXO_HZ`決め打ちの`#define`だったため、TCXO無しで動かすと計算が4倍ズレる不具合があったが解消した。HSIの絶対精度はTCXOよりずっと悪い(データシート上は数%オーダー)ので、TCXO無しの状態はキャプチャ〜UART送信のパイプラインが機能するかの確認用と割り切ること

## 7. 送信フォーマット

[PROTOCOL.md](PROTOCOL.md)を参照。フレームの組み立ては[FreqLinkFrame.c](src/FreqLinkFrame.c)(ハードウェア非依存、11節のテスト対象)、送信は`main.c`の`SendFrame()`(ハードウェアUSART1)。ESP8266側の受信は[FreqLinkParser.h](../ESP8266/src/FreqLinkParser.h)/[FreqLink.h](../ESP8266/src/FreqLink.h)。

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

## 9. `platformio.ini`

環境は`genericCH32V003J4M6`(本番、既定)、`genericCH32V003F4P6`(開発ボード)、`native`(FreqLinkFrameのテスト)の3つ。`HSE_VALUE`がクロック周波数の唯一の指定箇所(3節)。中身は[platformio.ini](platformio.ini)を参照。

CH32V003は本platform内では**`framework = noneos-sdk`のみサポート**(Flash/RAMが小さいため他フレームワーク非対応、と公式ドキュメントに明記あり)。WCHの標準ペリフェラルライブラリ(SPL)スタイルの関数(`GPIO_PinRemapConfig()`、`TIM_ICInit()`等)がこれで使える。

`board_build.clock_source`/`board_build.f_cpu`は**使っていない**。framework(`framework-wch-noneos-sdk`)の`system_ch32v00x.c`を実際に読んだところ、これらのオプションが生成する`SYSCLK_FREQ_xxx_HSE`マクロは8/24/48MHzの3種類しかプリセットが無く、しかも中身は`RCC_HSEON`(水晶振動子モード)決め打ちだった。TCXOのような外部発振器を**バイパスモード**で使うには`RCC_HSE_Bypass`が必要かつ12MHzはプリセット外なので、[src/main.c](src/main.c)の`ClockInit_TCXO()`で直接SPL関数を呼んで手組みしている(3節参照)。

**J4M6を本番、F4P6を開発・デバッグ用として併用する**。ソースコードは共通で、両方のビルド結果のバイナリは一致する。F4P6ではPD1(SWIO)がPD4/PD5とbondingされていないので、開発中はSWIOを気にせず実行中のファームにライブアタッチできる。

## 10. ファームウェアの構成([src/main.c](src/main.c))

起動時の処理の順に:

- `CaptureResetCause()` — リセット原因フラグを読んでクリアする(BOOT行の`rst=`)
- `ClockInit_TCXO()` — 3節のTCXO/HSEバイパス初期化。失敗したら周波数は測らず`ERR tcxo_lock_failed`を送り続ける
- `HwUartInit()` — USART1(PD5)の初期化(5節)
- `ComputeTimingConstants()` — クロック源から実効ティック周波数・ノイズ閾値・タイムアウトを算出する(6節)
- `GpioAfioInit()` — PC2(TIM2 CH2入力)の設定。`GPIO_PinRemapConfig()`の後に`RestoreSwdConfig()`(4節)
- `Tim2CaptureInit()` — TIM2のタイムベース・入力キャプチャ・割り込み
- `SendBootAnnounce()` — BOOT行
- `PvdInit()` — 電源電圧監視(PVD、下降2.9V)

計測は`TIM2_IRQHandler()`(キャプチャと1秒ゲート)が行い、メインループがフレームの送信(`SendFrame()`)、PVD行、無信号のERR行を送る。

## 11. テスト

- `test/test_freqlinkframe/`: [FreqLinkFrame.c](src/FreqLinkFrame.c)(送信フレーム構築)のユニットテスト。`pio test -e native`で実行、9ケース全PASS。正常系・バッファ不足時の安全なフォールバックを検証。ESP8266側の[test_freqlink_parser](../ESP8266/test/test_freqlink_parser)と同じ検証済みチェックサム値を使って両側の整合性も裏取り済み

## 12. 未確認の事項

- 本番基板に載せたまま(3.3VをESP8266と共有し、大きなコンデンサが付いた状態で)`wlink erase --method power-off`で再書き込みできるか(5節)
- 過去の「未着手・要検討の項目」の一覧とその後の状況は[BRINGUP_LOG.md](BRINGUP_LOG.md) 4.7節
