#pragma once

#include <stdint.h>

// 立ち上がりエッジの「ずれ」の判定(ハードウェア非依存の純粋ロジック。ネイティブユニットテスト済み)。
//
// 【なぜ要るか】ホストの1秒の値は、区切りに選んだ2つのエッジの時刻だけで決まる(途中のエッジは打ち消し合う)。
// 家電の起動などでトランスの出力が一瞬落ちると、その数周期だけエッジの位置がずれる。ずれたエッジが
// たまたま区切りに選ばれると、前後の秒が +x / -x の組になって出る(2026-12-06 10:26、ESP8266基板で
// ±0.007Hz。PC817基板は無傷)。ホスト側の判定(FreqWindowerのwEdge、667µs)は、1秒単位では本物の周波数変化と
// 区別しにくいので緩く、これを通した。1周期単位で見れば、本物の周波数変化による周期の変化は1周期あたり
// 0.1µsにも満たないので、ずれははっきり区別できる。
//
// 【判定】各周期を、直前のEJ_RING_SIZE周期(判定を通ったものだけ)の中央値と比べ、差(dev)が
// しきい値を超えたら「ずれ」とする。しきい値は基板ごとに自動で決める:
//   - 起動直後(と、ずれが続いて学習し直すとき)は、最初のEJ_WARMUP周期のdevの中央値を「ふだんのばらつき」にする。
//     中央値なので、その間に乱れが少し混ざっても引っ張られない。この間は判定しない。
//   - その後は、ずれと判定しなかった周期のdevの指数移動平均(約EJ_SCALE_SHIFTの2乗周期で追従)で追いかける。
//     ずれと判定した周期は、中央値の基準にも、ばらつきの学習にも使わない(乱れで基準が膨らまないように)。
//   - しきい値 = max(EJ_FLOOR_TICKS, ばらつき × EJ_K)。
//   - ずれがEJ_RELEARN_AFTER周期続いたら、ばらつきそのものが変わったとみなして学習し直す。
// 信号が途切れた(区間の張り直し)ときは、中央値の基準だけを捨てる(ばらつきは覚えたまま)。
// CH32V003が再起動すると全部忘れるが、学習は約1秒(EJ_RING_SIZE+EJ_WARMUP周期)で済む。

#ifdef __cplusplus
extern "C" {
#endif

#define EJ_RING_SIZE     7   // 基準にする直前の周期の数(奇数。中央値を取る)
#define EJ_WARMUP        32  // 起動直後にばらつきを決めるのに使う周期の数
#define EJ_K             8   // しきい値 = ばらつき × EJ_K
#define EJ_FLOOR_TICKS   8   // しきい値の下限(ティック。1.5MHzで約5.3µs)
#define EJ_SCALE_SHIFT   10  // ばらつきの移動平均の重み 1/2^10(60Hzで約17秒)
#define EJ_RELEARN_AFTER 32  // ずれがこの周期数続いたら学習し直す

typedef enum
{
    EJ_NOT_READY = 0, // まだ判定できない(基準の周期が揃っていない、またはばらつきを学習中)
    EJ_NORMAL    = 1,
    EJ_JUMP      = 2, // ずれ
} EdgeJudgeResult;

typedef struct
{
    uint32_t ring[EJ_RING_SIZE];
    uint8_t  ringN;
    uint8_t  ringPos;
    uint16_t warm[EJ_WARMUP];
    uint8_t  warmN;
    uint8_t  learned;   // ばらつきを学習済みか
    uint8_t  jumpRun;   // 連続したずれの数
    uint32_t scaleQ16;  // ふだんのばらつき(devの平均、1/65536ティック単位)
} EdgeJudge;

// 全部忘れる(起動時)
void edgeJudgeInit(EdgeJudge *ej);

// 信号が途切れた: 基準の周期だけ捨てる。ばらつきは覚えたまま
void edgeJudgeRestart(EdgeJudge *ej);

// 1周期(ティック)を判定する。*devOutには基準の中央値との差(ティック)を入れる(判定できなければ0)
EdgeJudgeResult edgeJudgePeriod(EdgeJudge *ej, uint32_t period, uint32_t *devOut);

// 今のしきい値(ティック)。ばらつきを学習していなければ0
uint32_t edgeJudgeThreshold(const EdgeJudge *ej);

#ifdef __cplusplus
}
#endif
