# esp_wireguardフォークへのパッチ提案: TX/RXのWiFiドライバ接触部分をloop()側へ遅延させる

**ステータス: 提案段階(未実装)。この文書はパッチの設計メモであり、実際のコード変更はまだ`esp_wireguard`フォーク側に加えていない。**

背景・調査の全過程は[JITTER_INVESTIGATION.md](JITTER_INVESTIGATION.md)を参照。本文書はそこから「実際に効果が確認できた対策」だけを抜き出し、正式なパッチとして`esp_wireguard`フォークに反映する場合の設計をまとめたもの。

## 問題

ESP8266上でWireGuard(`walkure/esp_wireguard`)+MQTT(`walkure/async-mqtt-client`)を使って1Hzでデータをpublishすると、GPIO割り込みベースのレシプロカル計測(電源周波数測定)の精度が、WireGuardを使わない場合と比べて明確に悪化する。

調査の結果、原因は概ね次の連鎖と考えられる:

1. `wireguardif_output_to_peer()`(TX、送信)は暗号化(`wireguard_encrypt_packet`、約500〜600us)の**直後に間を置かず**`wireguardif_peer_output()`→`udp_sendto_if()`を呼び、WiFiドライバの送信経路(`ppTxPkt`/`ppGetTxQFirstAvail_Locked`等、`ets_intr_lock`/`ets_intr_unlock`による本物の割り込み禁止区間を含む)に入る
2. `wireguardif_network_rx()`(RX、受信)は、復号(`wireguardif_process_data_message()`、約300〜500us)の延長で`pbuf_free()`を呼ぶが、この`pbuf_free()`本体には`SYS_ARCH_PROTECT`(参照カウント`--p->ref`のデクリメントを保護する区間で、**失敗時限定ではなく毎回無条件に実行される**)という、TXの`ets_intr_lock`と同種の、短いが本物の割り込み禁止区間が存在する([JITTER_INVESTIGATION.md](JITTER_INVESTIGATION.md)112節)
3. つまりTX・RXいずれも、**「呼び出し元がどのSDKタスク/コンテキストで動いているか」とは別軸の話として、処理の延長線上に短い本物の割り込み禁止区間(`ets_intr_lock`または`SYS_ARCH_PROTECT`)を含んでいる**という、同種の機序でジッタの一因になっていたと考えられる

   - 検証の過程で、`wireguardif_network_rx()`が`loop()`とは別の"SYS"タスクという実行コンテキストで呼ばれることも確認した(下記「検討したが不採用の代替案」参照)。ただしこれはあくまで「なぜ`yield()`を挟むとパニックするか」を説明する話であり、`wireguardif_network_rx()`の入口でXtensaの`PS`レジスタ(INTLEVEL)を直接読むと**割り込みは禁止されていなかった**(常にINTLEVEL=0)。つまり「別タスクで動いている」ことと「割り込みを禁止する処理を含むかどうか」は独立で、ジッタの原因としては後者(処理の中身に本物のロックが含まれるかどうか)の方が本質的。旧版のこの節では両者を混同し、RXの問題を「別コンテキストで重い処理をしていたこと」自体に帰していたが、それは正確ではなかった
   - TX側(`wireguardif_output_to_peer()`)も`loop()`コンテキスト以外から呼ばれるケースがあることが、後述の`yield()`代替案の検証で判明した(起動後約8秒でクラッシュ)。TXの主要な呼び出し元はこのプロジェクトの`mqttUplinkLoop()`(=`loop()`コンテキスト)だが、WireGuard自身の内部タイマ(`wireguardif_tmr()`、400ms周期、keepalive/rekey用)やlwIPのTCP再送タイマ経由でも`wireguardif_output_to_peer()`が呼ばれうる。ただし上記の整理に従えば、どのタスクから呼ばれるにせよ`ets_intr_lock`を含む同じコードを通る以上、影響は変わらないはずで、この点はコンテキストの違いというより「いつ(どのタイミングで)そのロック区間を通るか」の問題として捉える方が妥当

## 根拠(A/B検証)

`firm/ESP8266`側でtick境界の別問題(後述)を先に対策した状態を基準に、TX/RXの遅延処理の有無で比較した(tick間の周波数値の変動幅、約100秒間・約100tickのサンプル):

| 状態 | 平均delta | 最大delta |
|---|---|---|
| 無対策(WireGuard有効、遅延処理なし) | 約0.01Hz | 約0.022Hz |
| tick境界の対策のみ、TX/RXとも遅延なし | 0.0052Hz | 0.0210Hz |
| tick境界の対策 + **RXのみ**遅延 | ほぼ変化なし(無対策相当) | ほぼ変化なし(無対策相当) |
| tick境界の対策 + **TXのみ**遅延 | 0.0075Hz | 0.0206Hz |
| tick境界の対策 + **TX/RX両方**遅延(本パッチ) | **0.002〜0.003Hz** | **0.0115Hz** |
| (参考)WireGuardを完全にバイパス | 約0.004Hz | 約0.0125Hz |

重要なのは、**RXだけ・TXだけの片方では、どちらも単体ではほぼ効果が無い**(無対策とほぼ同水準)という点。TX/RXを両方組み合わせて初めて、最大値(単発の大きなジャンプ)が明確に半減し、WireGuardバイパス時と同等かそれ以上の水準まで改善する。「TXだけで十分では」という仮説も実測で否定されており、**RX・TXを組み合わせたパッチとして提案する根拠がある**。

## 提案するパッチ

`wireguardif_output_to_peer()`(TX)・`wireguardif_network_rx()`のデータメッセージ処理(RX)それぞれについて、**WiFiドライバのロック付き経路に触れる部分だけ**を、呼び出し元が明示的にポーリングするまで遅延させる。暗号化/復号そのものは今まで通りその場で行う(RXは復号自体もWiFi受信コールバックの中から追い出すため遅延、TXは暗号化はその場・送信のみ遅延、という非対称な設計になっている点に注意。これは実測でTXの遅延化の方が効果があったことに基づく。RX側の復号遅延だけでは改善しなかったが、実装済みかつ無害なので残す)。

### 公開API(追加)

```c
// wireguardif.h に追加

// wireguardif_output_to_peer()が積んだ送信待ちパケットを実際にWiFiドライバへ渡す。
// esp_wireguardを使うアプリケーションのメインループから、定期的に(毎ループ等)呼ぶこと
void wireguardif_poll_tx(void);

// wireguardif_network_rx()が積んだ復号待ちデータメッセージを実際に復号する。
// 同じくメインループから定期的に呼ぶこと
void wireguardif_poll_rx(void);
```

呼び出し側(このプロジェクトでは`MqttUplink.cpp`の`mqttUplinkLoop()`)は、既存の`esp_wireguard_connect()`等と並べて、`loop()`が回るたびにこの2つを呼ぶだけでよい。

### ビルドスイッチ

```c
// wireguardif.c 冒頭付近
#ifndef WIREGUARDIF_DEFER_IO
#define WIREGUARDIF_DEFER_IO 1
#endif
```

`-D WIREGUARDIF_DEFER_IO=0`でビルドすれば、従来通りの同期的な送受信に戻せる(`WIREGUARDIF_MTU`と同じ流儀)。今回の実験で使った`WG_DEFER_RX_DECRYPT`/`WG_DEFER_TX_SEND`という2つの独立したマクロは、A/B検証のためだけの分割だったので、正式には1つの`WIREGUARDIF_DEFER_IO`にまとめる。

### 実装方針(擬似コード、TEMP計測コード除去済み)

```c
#if WIREGUARDIF_DEFER_IO
// MTU相当。CONFIG_WIREGUARDIF_MTU等と合わせてサイズを検討すること
#define WIREGUARDIF_DEFERRED_RX_BUF_SIZE 256

// 1件分のバッファのみ(後述の制限事項を参照)
static volatile bool deferred_rx_pending = false;
static uint8_t deferred_rx_buf[WIREGUARDIF_DEFERRED_RX_BUF_SIZE];
static uint16_t deferred_rx_len;
static struct wireguard_device *deferred_rx_device;
static struct wireguard_peer *deferred_rx_peer;
static ip_addr_t deferred_rx_addr;
static u16_t deferred_rx_port;
uint32_t wireguardif_deferred_rx_drop_count = 0; // バッファ埋まっていて捨てた回数(監視用)

static volatile bool deferred_tx_pending = false;
static struct netif *deferred_tx_netif;
static struct pbuf *deferred_tx_pbuf;
static struct wireguard_peer *deferred_tx_peer;
static struct wireguard_keypair *deferred_tx_keypair;
uint32_t wireguardif_deferred_tx_drop_count = 0;
#endif
```

`wireguardif_output_to_peer()`内、暗号化直後:

```c
	wireguard_encrypt_packet(dst, dst, padded_len, keypair);

#if WIREGUARDIF_DEFER_IO
	if (!deferred_tx_pending) {
		deferred_tx_netif = netif;
		deferred_tx_pbuf = pbuf;
		deferred_tx_peer = peer;
		deferred_tx_keypair = keypair;
		deferred_tx_pending = true;
		result = ERR_OK; // 実際の送信結果はwireguardif_poll_tx()側になるため楽観視する
	} else {
		wireguardif_deferred_tx_drop_count++;
		pbuf_free(pbuf);
		result = ERR_MEM;
	}
#else
	result = wireguardif_peer_output(netif, pbuf, peer);
	if (result == ERR_OK) {
		uint32_t now = wireguard_sys_now();
		peer->last_tx = now;
		keypair->last_tx = now;
	}
	pbuf_free(pbuf);
	if (keypair->sending_counter >= REKEY_AFTER_MESSAGES) {
		peer->send_handshake = true;
	} else if (keypair->initiator && wireguard_expired(keypair->keypair_millis, REKEY_AFTER_TIME)) {
		peer->send_handshake = true;
	}
#endif
```

```c
#if WIREGUARDIF_DEFER_IO
void wireguardif_poll_tx(void) {
	if (!deferred_tx_pending) return;
	deferred_tx_pending = false;

	err_t result = wireguardif_peer_output(deferred_tx_netif, deferred_tx_pbuf, deferred_tx_peer);
	if (result == ERR_OK) {
		uint32_t now = wireguard_sys_now();
		deferred_tx_peer->last_tx = now;
		deferred_tx_keypair->last_tx = now;
	}
	pbuf_free(deferred_tx_pbuf);

	if (deferred_tx_keypair->sending_counter >= REKEY_AFTER_MESSAGES) {
		deferred_tx_peer->send_handshake = true;
	} else if (deferred_tx_keypair->initiator && wireguard_expired(deferred_tx_keypair->keypair_millis, REKEY_AFTER_TIME)) {
		deferred_tx_peer->send_handshake = true;
	}
}
#endif
```

`wireguardif_network_rx()`の`MESSAGE_TRANSPORT_DATA`ケース:

```c
		case MESSAGE_TRANSPORT_DATA:
			msg_data = (struct message_transport_data *)data;
			peer = peer_lookup_by_receiver(device, msg_data->receiver);
			if (peer) {
#if WIREGUARDIF_DEFER_IO
				if (!deferred_rx_pending && len <= WIREGUARDIF_DEFERRED_RX_BUF_SIZE) {
					memcpy(deferred_rx_buf, data, len);
					deferred_rx_len = (uint16_t)len;
					deferred_rx_device = device;
					deferred_rx_peer = peer;
					deferred_rx_addr = *addr;
					deferred_rx_port = port;
					deferred_rx_pending = true;
				} else {
					wireguardif_deferred_rx_drop_count++;
				}
#else
				wireguardif_process_data_message(device, peer, msg_data, len - 16, addr, port);
#endif
			}
			break;
```

```c
#if WIREGUARDIF_DEFER_IO
void wireguardif_poll_rx(void) {
	if (!deferred_rx_pending) return;
	deferred_rx_pending = false;
	struct message_transport_data *msg_data = (struct message_transport_data *)deferred_rx_buf;
	wireguardif_process_data_message(deferred_rx_device, deferred_rx_peer, msg_data,
		deferred_rx_len - 16, &deferred_rx_addr, deferred_rx_port);
}
#endif
```

## 呼び出し側(アプリケーション)の変更

`mqttUplinkLoop()`(または相当するメインループ)に、既存の呼び出しと並べて追加するだけ:

```c
void mqttUplinkLoop() {
    ...
    wireguardif_poll_rx();
    ...
    wireguardif_poll_tx();
    ...
}
```

## 検討したが不採用の代替案: yield()

「バッファに積んでポーリングする」という今の実装はアドホックに見えるため、もっとシンプルに「暗号化直後・復号呼び出し直前に`yield()`を1行挟むだけ」で同等の効果が出ないか試した。

結果は **クラッシュ**:

```text
Panic core_esp8266_main.cpp:137 __yield
```

RX側(`wireguardif_network_rx()`のデータメッセージ処理直前)に`yield()`を挟んだ状態で起動直後にパニックした。

原因は`cores/esp8266/core_esp8266_main.cpp`を読むと確定できる。`yield()`(実体は`__yield()`)は次の実装になっている:

```c
extern "C" void __yield() {
    if (can_yield()) {
        esp_schedule();
        esp_yield_within_cont();
    }
    else {
        panic();
    }
}
```

`can_yield()`は`cont_can_yield(g_pcont)`、つまり「今`loop()`が使っている継続(continuation)コンテキストの中で呼ばれているか」を判定している。そして同ファイルの`app_entry_redefinable()`直前のコメントに、決定的な記述がある:

> SYS is the SDK task/context used by the upperlying system to run its administrative tasks (**at least WLAN and lwip's receive callbacks and Ticker**). NONOS-SDK is designed to run user's non-threaded code in another specific task/context with its own stack in BSS.

**lwIPの受信コールバック(`udp_recv()`に登録した`wireguardif_network_rx()`もこれに該当)は、明示的に"SYS"という、`loop()`が動く"user"タスクとは別のSDKコンテキストで実行される。** だから`can_yield()`が`false`を返し、`panic()`に落ちる。

これで推測ではなく**確定**した。RX側は「たまたまタイミングが悪い」のではなく、**そもそも`loop()`とは異なる実行コンテキストで動いている**。「バッファに積んで実際の`loop()`(=userタスクのコンテキスト)まで遅延させる」という今の実装は、この構造的な制約に対する唯一の正しい対処であり、アドホックではなく必然的な設計だったと言える。

一方、TX側(`wireguardif_output_to_peer()`)は元々`mqttUplinkLoop()`(`loop()`から呼ばれる)経由で実行されており、**そのパス単体では**"user"タスクのコンテキスト内にいるはずだった。この仮説に基づき、RXの`yield()`をクラッシュ確認後にrevertした上で、TX側単体で(RXは安全な遅延実装のまま)`yield()`を挿入して改めて検証した。

結果は予想に反してクラッシュした。ただしRXが**起動直後の最初のtickで即座に**クラッシュしたのに対し、TXは**起動後約8秒経ってから**、同じ`Panic core_esp8266_main.cpp:137 __yield`で落ちた。この「即座ではなく遅れて発生する」という違いは、TXの呼び出し経路の一部だけが問題を起こしていることを示唆する。最も疑わしいのは、WireGuard自身が持つ`wireguardif_tmr()`(400ms周期、keepaliveやrekeyのトリガー用)、またはlwIPのTCP再送タイマ経由での間接的な`wireguardif_output_to_peer()`呼び出しで、これらはSDKのタイマコールバック機構を経由するため`loop()`の"user"タスクコンテキストにいるとは限らない。

ただし、この「TXタイマ経路もSYSタスク相当のコンテキストで動いている」という説明は、RXのPS.INTLEVEL確認のように**レジスタ読み取りや呼び出し元の直接特定によって確定させたものではなく**、あくまで「クラッシュまでの遅延時間(即時 vs 約8秒)」という間接的な状況証拠からの推測に留まる。追加で検証するなら、`wireguardif_tmr()`自体がどのタスクコンテキストから呼ばれているか(Tickerなのか、lwIPの`sys_timeout`経由か)をソースで確認し、その呼び出し経路上でも同様のPS.INTLEVEL診断を仕込む必要がある。

いずれにせよ、この結果は元の結論を覆すものではなく、むしろ補強する。**RX・TXいずれについても、`yield()`という「その場で待つだけ」の単純な対策では、少なくとも一部の呼び出し経路でクラッシュを避けられない。** バッファに積んで`loop()`から確実にポーリングする今の実装(バッファ+ポーリング方式)は、両者に共通して安全に効く唯一の方法であり、アドホックな回避策ではなく必然的な設計と言える。

### 補足: SYSタスクは「割り込み禁止」ではない

「SYSタスクは実質的に割り込み禁止のコンテキストなのでは」という疑問について、`wireguardif_network_rx()`の入口でXtensaの`PS`レジスタ(下位4bitがINTLEVEL)を直接読んで確認した。結果、**観測した全tickでINTLEVEL=0**(割り込みは一切禁止されていない)だった。

つまりSYSタスクは、生のハードウェア割り込みハンドラではなく、`loop()`用の"user"タスクと同様に**通常通り割り込みが有効な、ただし別スタック・別スケジューリング単位で動くSDKタスク**である。`yield()`のパニックは割り込み禁止とは無関係で、純粋に`cont_yield`(継続コンテキストの切り替え)が`loop()`のスタック以外では意味をなさない、という実行コンテキスト/スタック管理上の制約によるもの。

### 検討したが不採用の代替案その2: 送信直前直後だけ周波数測定ISRを止める

`yield()`とは別に、もう一つの簡略化案を検討・実装して実機A/B検証した。バッファ+ポーリングで処理そのものを`loop()`側へ動かすのではなく、**処理は元の同期呼び出しのまま**、`wireguardif_peer_output()`(実送信)の直前直後だけ電源周波数測定用のGPIO ISR(`firm/ESP8266/src/FreqCapture.cpp`)を`detachInterrupt()`/`attachInterrupt()`で止める/再開する、という案。

根拠として、`FreqCapture.cpp`の`captureIntrHandler()`は前回エッジからの経過時間が`cap_min`〜`cap_max`(40〜70Hz相当)の範囲外ならノイズとして棄却する設計になっており、`_old_cap_value`(前回エッジの時刻)は棄却時も正しく更新される。つまり**ISRを止めている間に来たエッジを丸ごと消しても、次の本物のエッジとの差分が単に「周期の整数倍」になってノイズ棄却されるだけで、以降の計測は自動的に正しく復帰する**。この性質と、`detachInterrupt`/`attachInterrupt`が`cont`コンテキストに依存しない(=`yield()`と違いどこからでも安全に呼べる)`IRAM_ATTR`関数であることを確認した上で、実装して検証した。

#### 実測結果

`WG_DEFER_RX_DECRYPT`は常に有効のまま、`WG_DEFER_TX_SEND`を無効化し、代わりに`wireguardif_peer_output()`の前後を`freqCapturePause()`/`freqCaptureResume()`で挟んだ。送信呼び出しから復帰した後も追加でISRを止めておく「ホールドオフ時間」を0ms/2ms/5msで振って比較した。

| 構成 | 平均delta | 最大delta |
|---|---|---|
| ホールドオフ0ms(同期呼び出しの間だけ止める) | 0.0067〜0.0081Hz | 0.0236Hz |
| ホールドオフ2ms | **0.0076Hz** | **0.0204Hz** |
| ホールドオフ5ms | 0.00995Hz | 0.0270Hz |
| (参考)TXのみdefer | 0.0075Hz | 0.0206Hz |
| (参考)無対策 | 0.01Hz | 0.022Hz |
| (参考)TX/RX両方defer(本パッチ) | 0.002〜0.003Hz | 0.0115Hz |

結論として、この案は**不採用**とした。理由:

1. 最良の設定(ホールドオフ2ms)でも「TXのみdefer」と同水準にしかならず、「TX/RX両方defer」の水準には届かない。RX側の`WG_DEFER_RX_DECRYPT`は常に有効にしていたにもかかわらず、である。
2. ホールドオフを2ms→5msへ延ばすと、改善するどころか悪化した(無対策よりも最大deltaが大きくなった)。この間、有効サンプル数(`cap=`)はほとんど変わらなかった(平均59.5個→58.8個)ため、単純な「エッジの取りこぼしが増えた」では説明がつかない。

#### なぜこの案では「両方defer」の効果を再現できなかったのか(理論的考察・未確証)

以下は上記の実測結果と、これまでソースコードで確認した事実を組み合わせた**推測**であり、RX側のSYSタスクコンテキストの件のようにソースコードや直接計測で確定させたものではない点に注意。なお、当初はここで「TXとRXを別々の`loop()`イテレーションに分散させ、1イテレーションあたりのCPU占有時間を減らす」という説明を書いていたが、これは誤りだった。GPIO12は本物のハードウェア割り込みであり、`PS.INTLEVEL`で確認した通り**割り込みが有効な間はCPUが何をどれだけ忙しく処理していようと即座にプリエンプトされる**。つまり「CPUが忙しいから遅れる」という理屈自体が成立せず、遅延が起きるのは`ets_intr_lock`/`SYS_ARCH_PROTECT`のような**本物の割り込み禁止区間に、たまたま物理的なエッジが重なったとき**に限られる。以下はこの前提に立って書き直したもの。

- TX・RXいずれも、処理の延長線上に短いが本物の割り込み禁止区間(TXは`ets_intr_lock`、RXは`pbuf_free()`内の`SYS_ARCH_PROTECT`)を含む。deferであれpauseであれ、**このロック区間そのものを無くすわけではない**(呼び出しているコードは同じ)。変わるのは「いつ(絶対時刻上のどのタイミングで)そのロック区間が実行されるか」だけ。
- ホールドオフ2msで改善が見られたのは、`wireguardif_peer_output()`の同期呼び出しそのものだけでは`ets_intr_lock`区間をカバーしきれておらず、**その直後(今回最初はブラケットしていなかった`pbuf_free()`やrekeyチェック等)の、ごく近傍の短い範囲まで自分のISRを黙らせて初めて、その区間中に来たエッジを取りこぼし(ノイズ棄却)扱いにできた**、というだけの効果だと考えられる。「ロックを避けた」のではなく「ロックの間だけ自分の計測を止めた」に過ぎない。
- ホールドオフ5msで悪化したのは、2msの時点で黙らせるべき区間は概ねカバーし終えており、それ以上は新たに防げるものが無いまま、単に自分のISRを長時間黙らせる副作用(有効サンプル数の減少、あるいはbusy-wait自体が何らかの形で他の処理のタイミングを乱す)だけが積み上がった結果ではないかと考えている。
- 最大の謎である「TX/RX両方defer時のみ現れる相乗効果」(RXのみdeferは単体では無効なのに、TXのdeferと組み合わせると明確に良くなる)は、この実験(RX deferは常に有効のままTXだけpauseに置き換えた)でも再現できなかった。上記の前提(ロックの有無ではなくタイミングの問題)に立つと、これは「TXの`ets_intr_lock`区間と、RXの`SYS_ARCH_PROTECT`区間が、非defer時にはお互い近い/不規則なタイミングで発生し、defer時には`mqttUplinkLoop()`から毎ループ規則的にポーリングされることで、両者の発生タイミングが分離・整流される」という仮説が考えられるが、これも確たる根拠はない。pause実験ではTX呼び出し自体の**実行タイミングを一切動かしていない**ため、この「RXのロックとの時間的な分離」効果があったとしても再現しようがなかった、という点は消去法的に言える。
- 結論として、**「pauseは実行タイミングを変えずに自分の計測を黙らせるだけ、deferは実行タイミングそのものを`loop()`の規則的なポーリングへ移す」という2つのアプローチの違いこそが本質**であり、後者にしかない「タイミングを変える」効果がTX/RX間の相乗効果の鍵を握っていそうだ、というのが現時点での一番説得力のある仮説。ただし本当にそうかは、TXとRXそれぞれのロック区間が実際に発生する絶対時刻を(deferあり/なし双方で)直接計測して突き合わせない限り確定できない。今回はここまでとし、確証が必要になった時点で追加検証すること。

## 制限事項・今後の課題

- **1件分のバッファのみ**: TX/RXともキューは1件分しかない。次のパケットが来た時点でまだ前のポーリング待ちが残っていると、新しい方を破棄する(`wireguardif_deferred_*_drop_count`をインクリメント)。今回のような低頻度(1Hz程度)のトラフィックでは`mqttUplinkLoop()`が十分な頻度で呼ばれるため実害は出ていないが、より高頻度・バースト性のあるトラフィックで使う場合は小さなリングバッファへ拡張する必要がある
- **ハンドシェイク/rekeyメッセージは対象外**: `wireguard_start_handshake()`・`wireguardif_send_handshake_response()`等が使う`wireguardif_peer_output()`の直接呼び出しはこのパッチの対象にしていない(発生頻度が低く、今回の主要因ではなかったため)。将来的にハンドシェイク起因のジッタが問題になった場合は同様の遅延化を検討する
- **「別タスクで動いていること」と「ジッタの原因」は別軸**: `wireguardif_network_rx()`が`loop()`とは別の"SYS"タスクで動くこと自体はソースコードで確定しているが、これは`yield()`がなぜパニックするかの説明であって、ジッタの説明ではない。ジッタの原因としてTX・RXに共通して確認できているのは、処理の延長線上に短い本物の割り込み禁止区間(TXは`ets_intr_lock`、RXは`pbuf_free()`の`SYS_ARCH_PROTECT`)を含むことで、これがどのタスクから呼ばれるかとは独立の話(詳細は「問題」節参照)。ただし個々のロック区間の長さ・実際に発生する絶対タイミングまでは、静的な解析だけでは分からず、オシロスコープ等の実測でしか確定できていない
- **RX・TXのどちらか片方だけでは改善しない**: RXのみの遅延化(9節)、TXのみの遅延化(いずれも上表参照)は、単体では無対策とほぼ同水準で、明確な効果は両方を組み合わせて初めて出ることをA/Bで確認済み。TXのdeferをpauseに置き換えてRX deferと組み合わせる実験(前節)でも同じ天井にぶつかったことから、この相乗効果は「ロックを避けているかどうか」だけでは説明できず、「ロック区間が実行される絶対タイミング」に関わる何かだと考えられる(前節の考察参照)。パッチとしては両方セットで提案する根拠は実測で揃っているが、なぜ組み合わせで相乗的に効くのかというメカニズムの解明は今後の課題

## 参考: tick境界の対策(esp_wireguardとは別件)

本パッチとは独立に、`firm/ESP8266/src/main.cpp`側で「1Hzの`Ticker`が遅延した際、`time(NULL)`の秒解像度では同一epoch秒に2回publishしてしまう」問題を、実測経過時間を積算する仮想秒時計で対策済み(詳細は[JITTER_INVESTIGATION.md](JITTER_INVESTIGATION.md)の10節を参照)。こちらは`esp_wireguard`側の変更ではなく、アプリケーション(`firm/ESP8266`)側だけで完結する。
