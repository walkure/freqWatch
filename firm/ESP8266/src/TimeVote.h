#pragma once

#include <stddef.h>
#include <stdint.h>

// NICT(当てはめに使う源)を基準にし、ほかの源でNICTが狂っていないかを確かめる判断と、
// システムの時計を大きく動かしてよいかの判断。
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
// - judge(): 当てはめに使う源の測定と、ほかの源の測定を比べる。
//   - 支持: ほかの源のうち、当てはめに使う源と一致する数。
//   - 反対: 当てはめに使う源と一致しない源どうしで、互いに一致する一番大きい組の数。
//   - 狂っている(contradicted): 反対が2以上で、支持より多い。
//   - 裏付けあり(corroborated): 支持が1以上。
// - 時計を動かしてよいか(judgeStep):
//   - ビルドした日より前の時刻には合わせない(RFC 8633 5.2節)。
//   - まだ一度も合わせていなければ、裏付けがあって狂っていないときだけ合わせる。
//   - 今の時計との差が STEP_US 未満なら合わせる(ふだんの合わせ直し。狂っているときは呼ぶ側が使わない)。
//   - 未来へ PANIC_US を超えて進めるのは、裏付けがあってもしない(RFC 5905 の panic threshold。
//     通り道で全部の応答が偽られた場合でもWireGuardを止めない)。直すには再起動する。
//   - それ以外(1秒以上)は、裏付けがあって狂っていないときだけ。
class TimeVote {
public:
  static constexpr int64_t AGREE_US = 100000;          // 一致とみなす差(往復の分を足す前)
  static constexpr size_t  MIN_OPPOSE = 2;             // 狂っているとみなすのに要る反対の数
  static constexpr size_t  MIN_NET_OK = 2;             // 回線が生きているとみなすのに要る、互いに一致する応答の数
  static constexpr int64_t STEP_US = 1000000;          // これ以上動かすのは裏付けが要る
  static constexpr int64_t PANIC_US = 1000LL * 1000000; // これを超えて未来へは自動で動かさない

  struct Sample {
    uint8_t source;
    int64_t theta;  // 実時刻 − 単調な時計[µs]
    int64_t delay;  // 往復[µs]
  };

  static bool agrees(int64_t a, int64_t b, int64_t delaySum = 0) {
    return (a > b ? a - b : b - a) < AGREE_US + delaySum / 2;
  }
  static bool agrees(const Sample &a, const Sample &b) { return agrees(a.theta, b.theta, a.delay + b.delay); }

  // 互いに一致する一番大きい組(いずれかの測定を中心に、一致する測定を数える。同数なら往復の短い中心)
  struct Cluster {
    size_t  count;  // 0なら測定が無い
    int64_t theta;  // 組の中央値
    uint8_t best;   // 組で往復が一番短い源
  };
  static Cluster largestCluster(const Sample *s, size_t n);

  struct Judgement {
    size_t  othersReplied;
    size_t  supporters;
    Cluster opposers;
    bool    contradicted() const { return opposers.count >= MIN_OPPOSE && opposers.count > supporters; }
    bool    corroborated() const { return supporters >= 1; }
  };
  static Judgement judge(const Sample &primary, const Sample *others, size_t n);

  enum class Step { Set, HoldUnconfirmed, HoldPanic, HoldFloor };

  // haveTime: 一度でも合わせたか、sysRealUs/targetRealUs: 今のシステムの時計/合わせたい時刻(Unix µs)、
  // confirmed: 合わせたい時刻に裏付けがあり狂っていないか、floorRealUs: これより前には合わせない
  static Step judgeStep(bool haveTime, int64_t sysRealUs, int64_t targetRealUs, bool confirmed, int64_t floorRealUs);

  // __DATE__("Dec 20 2026")の前日0時(UTC)のUnix秒。読めなければ0
  static int64_t buildDateFloorSec(const char *date);
};
