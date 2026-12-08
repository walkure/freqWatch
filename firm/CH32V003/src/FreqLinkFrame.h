#pragma once

#include <stddef.h>
#include <stdint.h>

// CH32V003 -> ホスト(ESP8266・Python送信)へ送る行の組み立て(ハードウェア非依存の純粋ロジック)。
// 形式は ../PROTOCOL.md の「累計報告行」を参照:
//   "R <seg> <n> <ts> <checksum>\r\n"
//   "S rej=<n> pvd=<n> rovr=<n> nosig=<0|1>[ lwn=<n> lws=<n> lwmin=<n> lwmax=<n>][ lwx=<n>]
//      [ ej=<n> emax=<n> eth=<n> ejl=<n> elw=<n>][ sc=<n> th=<n> oc=<n> lco=<n> hp=<n>] <checksum>\r\n"
// checksumは、先頭からchecksum直前の空白までの全バイトのXORを大文字2桁の16進にしたもの。
//
// どちらも buf に書き込んだバイト数を返す('\0'終端は付けない、UARTでそのまま送るため)。
// buf/bufLenが小さすぎて書ききれない場合は0を返す(bufの中身は不定)。

#ifdef __cplusplus
extern "C" {
#endif

size_t freqLinkBuildReport(uint32_t seg, uint32_t n, uint32_t ts, char *buf, size_t bufLen);

typedef struct
{
    uint32_t rej;   // 起動後にノイズとして棄却したパルスの累計
    uint32_t pvd;   // 起動後にVDDがPVD閾値を下回った回数の累計
    uint32_t rovr;  // 送る前に次の報告で上書きされた(送れなかった)R行の累計
    uint8_t  nosig; // ゼロクロスパルスが一定時間来ていなければ1
    // 前回のS行からの、入力がLowだった幅(立ち下がり→次の有効な立ち上がり、TIM2ティック)。
    // lwn>0のときだけlwn/lws/lwmin/lwmaxを送る。lwxは起動後に幅を測れなかった回数の累計で、>0のときだけ送る
    uint32_t lwn, lws, lwmin, lwmax, lwx;
    // エッジのずれの判定(EdgeJudge.h)。eth>0(ばらつきを学習済み)のときだけ送る。
    // ej=起動後にずれと判定した周期の累計、emax=前回のS行から、基準の中央値との差の最大(ティック)、
    // eth=今のしきい値(ティック)
    uint32_t ej, emax, eth;
    // ejl=起動後に、ずれと判定した周期のうちLowの幅も平均より2%以上縮んでいた数の累計、
    // elw=前回のS行から、ずれと判定した周期のLowの幅と平均の差の最大(ティック)。ej/emax/ethと一緒に送る
    uint32_t ejl, elw;
    // nosig=1のときだけ送る判定値(意味はPROTOCOL.mdのERR no_zerocross_signal)
    uint32_t sc, th, oc, lco, hp;
} FreqLinkStatus;

size_t freqLinkBuildStatus(const FreqLinkStatus *st, char *buf, size_t bufLen);

#ifdef __cplusplus
}
#endif
