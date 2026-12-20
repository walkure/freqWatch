#pragma once

#include <stddef.h>
#include <stdint.h>

// 複数のNTPサーバーの多数決と、システムの時計を大きく動かしてよいかの判断。
// Arduino/ESP8266 APIに依存しない(test/test_time_disciplineでネイティブにテストする)。
//
// なぜ(DEVLOG.md 14節): WireGuardのハンドシェイクには今の時刻が入り、相手はそのピアから前回受け付けた時刻より
// 新しくなければ捨てる(相手のインターフェイスを再起動するまで覚えている)。NTPの応答1つで時計が未来へ飛ぶと
// トンネルが戻らない。RFC 8633 3.2節は、互いに独立した4つ以上の源を使い、過半数が正直であることを前提に
// 食い違いを見分けるよう勧めている。以前の2台(NICTとmfeed)は、mfeedがNICTを参照しているので実質1つだった。
//
// 決まり:
// - 一致: 2つの測定の θ(実時刻 − 単調な時計)の差が AGREE_US + 2つの往復の平均 未満。1つの測定は
//   経路の行き帰りの差で最大で往復の半分片寄りうる(ESP8266から台湾へ往復198ms・差-71msの回があった)。
//   それでも1秒より十分小さい。
// - 多数決(vote): いずれかの測定を中心に、一致する測定(中心を含む)が MIN_AGREE 以上あれば「合意あり」。
//   一番多く集めた中心を使い(同数なら往復の短いほう)、合意の値はその仲間の中央値。
// - 時計を動かしてよいか(judgeStep):
//   - ビルドした日より前の時刻には合わせない(RFC 8633 5.2節)。
//   - まだ一度も合わせていなければ、合意と一致するときだけ合わせる。
//   - 今の時計との差が STEP_US 未満なら合わせる(ふだんの合わせ直し)。
//   - 未来へ PANIC_US を超えて進めるのは、合意があってもしない(RFC 5905 の panic threshold。
//     通り道で全部の応答が偽られた場合でもWireGuardを止めない)。直すには再起動する(起動時は合意で合わせる)。
//   - それ以外(1秒以上)は、合意と一致するときだけ合わせる。
class TimeVote {
public:
  static constexpr int64_t AGREE_US = 100000;          // 一致とみなす差
  static constexpr size_t  MIN_AGREE = 3;              // 合意に要る数(5つの源のうち)
  static constexpr int64_t STEP_US = 1000000;          // これ以上動かすのは合意が要る
  static constexpr int64_t PANIC_US = 1000LL * 1000000; // これを超えて未来へは自動で動かさない

  struct Sample {
    uint8_t source;
    int64_t theta;  // 実時刻 − 単調な時計[µs]
    int64_t delay;  // 往復[µs]
  };

  struct Result {
    bool    consensus;  // MIN_AGREE 以上が一致した
    size_t  agreeCount; // 一番大きい一致の数
    int64_t theta;      // 合意の値(consensus のときだけ意味がある)
    uint8_t bestSource; // 合意の仲間で往復が一番短い源
  };

  static bool agrees(int64_t a, int64_t b, int64_t delaySum = 0) {
    return (a > b ? a - b : b - a) < AGREE_US + delaySum / 2;
  }
  static bool agrees(const Sample &a, const Sample &b) { return agrees(a.theta, b.theta, a.delay + b.delay); }

  static Result vote(const Sample *s, size_t n);

  enum class Step { Set, HoldNoConsensus, HoldPanic, HoldFloor };

  // haveTime: 一度でも合わせたか、sysRealUs/targetRealUs: 今のシステムの時計/合わせたい時刻(Unix µs)、
  // targetAgrees: 合わせたい時刻が合意と一致するか(合意が無ければfalse)、floorRealUs: これより前には合わせない
  static Step judgeStep(bool haveTime, int64_t sysRealUs, int64_t targetRealUs, bool targetAgrees, int64_t floorRealUs);

  // __DATE__("Dec 20 2026")の前日0時(UTC)のUnix秒。読めなければ0
  static int64_t buildDateFloorSec(const char *date);
};
