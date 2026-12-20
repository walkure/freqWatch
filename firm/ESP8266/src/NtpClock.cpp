#include "NtpClock.h"

#include <Arduino.h>
#include <string.h>
#include <sys/time.h>

#include <lwip/dns.h>
#include <lwip/pbuf.h>
#include <lwip/udp.h>

#include "NtpCalc.h"
#include "TimeDiscipline.h"
#include "TimeVote.h"

namespace {

constexpr time_t   EPOCH_VALID = 1700000000;     // これより前ならまだ時刻が無い(MqttUplink.hのepochValid()と同じ)
constexpr int      SLOT_SEC = 900;                // 時刻が合った後は15分ごと
constexpr int      SLOT_PHASE_SEC = 11 * 60 + 47; // 15分の中の11分47秒から
// 起動して最初に合わせてから FAST_PERIOD_SEC の間(当てはめに使った測定が MAX_SAMPLES に届くまで)は
// FAST_SLOT_SEC ごと(偶数分の47秒から)に問い合わせ、当てはめを早く落ち着かせる。15分ごとだと
// 16点たまるまで4時間かかり、その間は1組で窓が数ms動く(DEVLOG.md 12節)
constexpr int      FAST_SLOT_SEC = 120;
constexpr time_t   FAST_PERIOD_SEC = 3600;
constexpr int      START_SEC = 47;                // 組を始める秒
constexpr size_t   NUM_REQS = 4;
constexpr uint32_t REQ_GAP_MS = 2000;             // 組の中の間隔(47・49・51・53秒)
constexpr uint32_t BOOT_REQ_GAP_MS = 1000;        // 時刻がまだ無い間の組の中の間隔
constexpr uint32_t REPLY_WAIT_MS = 2000;          // 最後に送ってから締めるまで
constexpr uint32_t CHECK_GAP_MS = 1000;           // 確かめの問い合わせの間隔(55〜58秒)。最後の後も同じだけ待つ
constexpr time_t   CHECK_EVERY_SEC = 3600;        // ふだんの確かめの間隔
constexpr uint32_t BOOT_RETRY_MS = 10000;         // 時刻がまだ無い間、合わせられなかったらやり直すまで
constexpr int64_t  MAX_DELAY_US = 250000;         // これより往復が長い測定は使わない
constexpr int64_t  SET_CLOCK_ABOVE_US = 2000;     // 当てはめとシステムの時計がこれ以上ずれたら合わせ直す
constexpr int64_t  SANITY_US = 1000000;           // 当てはめと測った時刻がこれ以上違えば、測った時刻を使う
constexpr size_t   N = NTP_SERVER_COUNT;
constexpr size_t   PREFERRED = 0;                 // 当てはめに使いたい源(往復が一番短いNICT)
constexpr uint32_t FAIL_SWITCH = 3;              // 時刻が合った後、これだけ続けて応答が無ければ源を替える

TimeDiscipline s_disc;
int64_t        s_floorUs = 0; // ビルドした日の前日。これより前には合わせない(RFC 8633 5.2節)

udp_pcb  *s_pcb = nullptr;
// 源ごとのアドレス。lwIPのDNSの表は3件しかなくWireGuardとも共有するので、自分で覚えておき、
// 1件ずつ引き直す(引けなければ前のアドレスのまま)
ip_addr_t s_addr[N];
bool      s_addrOk[N] = {};
size_t    s_primary = PREFERRED; // 当てはめに使う源

// 受けた応答(受信のコールバックで書き、loop()で読む。どちらもSDKのタスクの上で順に動くので取り合わない)
uint8_t s_rxBuf[NTP_PACKET_SIZE];
size_t  s_rxLen = 0;
int64_t s_rxMono = 0;
bool    s_rxReady = false;

// 問い合わせの状態
enum class Phase { Idle, Primary, Check };
Phase    s_phase = Phase::Idle;
bool     s_haveTime = false;  // 一度でも合わせたか
bool     s_immediate = false; // CH32V003の再起動後・保留の後
int64_t  s_lastSlot = -1;
int64_t  s_lastFastSlot = -1;
time_t   s_fastUntil = 0;     // この時刻までは FAST_SLOT_SEC ごと
time_t   s_lastCheck = 0;     // 最後に確かめた時刻
uint32_t s_consecFail = 0;   // 続けて応答が無かった組の数
uint32_t s_nextBootMs = 0;    // 時刻がまだ無い間、次の組を始めてよいmillis()
uint32_t s_phaseStartMs = 0;
uint32_t s_gapMs = REQ_GAP_MS;
size_t   s_sent = 0;
uint64_t s_cookie = 0;
int64_t  s_t1 = 0;
uint8_t  s_curSrc = 0; // 最後に問い合わせた源
// 当てはめに使う源の組(4回のうち往復の一番短い1回)
bool     s_haveBest = false;
int64_t  s_bestDelay = 0;
int64_t  s_bestTheta = 0;
int64_t  s_bestMono = 0;
// 確かめ: 当てはめに使う源以外に1回ずつ
uint8_t          s_checkSrc[N];
size_t           s_checkCount = 0;
TimeVote::Sample s_votes[N];
size_t           s_voteCount = 0;
time_t           s_lastSecChecked = 0;

bool     s_haveEpoch = false;
uint32_t s_epoch = 0;

NtpClockStats s_stats = {};

void onRecv(void *, udp_pcb *, pbuf *p, const ip_addr_t *, u16_t) {
  const int64_t t4 = (int64_t)micros64(); // 受けた時刻はここで付ける(loop()が忙しくても遅れない)
  if (p == nullptr) {
    return;
  }
  if (!s_rxReady) {
    s_rxLen = pbuf_copy_partial(p, s_rxBuf, sizeof(s_rxBuf), 0);
    s_rxMono = t4;
    s_rxReady = true;
  }
  pbuf_free(p);
}

void onDns(const char *, const ip_addr_t *addr, void *arg) {
  const size_t i = (size_t)(uintptr_t)arg;
  if (addr != nullptr && i < N) {
    s_addr[i] = *addr;
    s_addrOk[i] = true;
  }
}

void resolve(size_t i) {
  ip_addr_t a;
  if (dns_gethostbyname(NTP_SERVERS[i], &a, onDns, (void *)(uintptr_t)i) == ERR_OK) {
    s_addr[i] = a;
    s_addrOk[i] = true;
  }
  // ERR_INPROGRESSならonDnsが後で入れる。失敗なら前のアドレスのまま(無ければその源へは送らない)
}

void sendRequest(size_t src) {
  s_rxReady = false;
  s_cookie = 0; // 送れなかったら、前の要求への遅れた応答も受けない
  if (s_pcb == nullptr || !s_addrOk[src]) {
    return;
  }
  pbuf *p = pbuf_alloc(PBUF_TRANSPORT, NTP_PACKET_SIZE, PBUF_RAM);
  if (p == nullptr) {
    return;
  }
  s_curSrc = (uint8_t)src;
  s_t1 = (int64_t)micros64();
  s_cookie = ((uint64_t)(uint32_t)s_t1 << 32) | (uint32_t)(s_t1 >> 32) | 1; // 送るたびに変わる値
  ntpBuildRequest((uint8_t *)p->payload, s_cookie);
  udp_sendto(s_pcb, p, &s_addr[src], 123);
  pbuf_free(p);
}

void takeResponse() {
  if (!s_rxReady) {
    return;
  }
  s_rxReady = false;
  int64_t t2, t3;
  if (s_cookie == 0 || !ntpParseResponse(s_rxBuf, s_rxLen, s_cookie, &t2, &t3)) {
    return;
  }
  int64_t theta, delay;
  ntpOffsetDelay(s_t1, t2, t3, s_rxMono, &theta, &delay);
  s_cookie = 0; // 同じ要求への2つ目の応答は受けない
  if (delay < 0 || delay > MAX_DELAY_US) {
    return;
  }
  if (s_phase == Phase::Primary) {
    if (!s_haveBest || delay < s_bestDelay) {
      s_haveBest = true;
      s_bestDelay = delay;
      s_bestTheta = theta;
      s_bestMono = s_t1 + (s_rxMono - s_t1) / 2;
    }
  } else if (s_phase == Phase::Check && s_voteCount < N) {
    s_votes[s_voteCount++] = {s_curSrc, theta, delay};
  }
}

int64_t sysThetaNow(int64_t *monoOut) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const int64_t mono = (int64_t)micros64();
  if (monoOut) *monoOut = mono;
  return (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec - mono;
}

void setSystemClock(int64_t mono, int64_t theta) {
  const int64_t real = mono + theta;
  struct timeval tv;
  tv.tv_sec = (time_t)(real / 1000000LL);
  tv.tv_usec = (suseconds_t)(real % 1000000LL);
  settimeofday(&tv, nullptr);
  s_stats.clockSets++;
}

void switchPrimary(size_t to, const __FlashStringHelper *why) {
  if (to == s_primary) {
    return;
  }
  Serial.printf_P(PSTR("ntp: primary %u -> %u ("), (unsigned)s_primary, (unsigned)to);
  Serial.print(why);
  Serial.println(')');
  s_primary = to;
  s_disc.restart(); // 経路の片寄りと往復が違うので混ぜない
  s_stats.primarySwitches++;
}

void startBurst(uint32_t gapMs) {
  s_phase = Phase::Primary;
  s_phaseStartMs = millis();
  s_gapMs = gapMs;
  s_sent = 0;
  s_haveBest = false;
  s_stats.bursts++;
  resolve(s_primary);
  // 確かめに使う源の順番。DNSは組の4回の送信に合わせて1件ずつ引く
  s_checkCount = 0;
  for (size_t i = 0; i < N; i++) {
    if (i != s_primary) s_checkSrc[s_checkCount++] = (uint8_t)i;
  }
}

// 初めて合わせたとき: 次の問い合わせの枠を決める
void markHaveTime() {
  if (s_haveTime) {
    return;
  }
  s_haveTime = true;
  const time_t now = time(nullptr);
  s_lastSlot = ((int64_t)now - SLOT_PHASE_SEC) / SLOT_SEC; // 次の15分の枠から
  s_lastFastSlot = (int64_t)now / FAST_SLOT_SEC;
  s_fastUntil = now + FAST_PERIOD_SEC;
}

void bootRetryLater() {
  s_nextBootMs = millis() + BOOT_RETRY_MS;
}

// 当てはめに使う源の測定で時計を合わせる。confirmed: ほかの源の裏付けがあり、狂っていない
// (確かめなかった・回線が怪しいならfalse。そのときは1秒未満の合わせ直しだけ)
void applyPrimary(bool confirmed) {
  int64_t mono;
  const int64_t sysTheta = sysThetaNow(&mono);
  s_stats.lastSysErrUs = (int32_t)(sysTheta - s_bestTheta);
  s_stats.lastDelayUs = (int32_t)s_bestDelay;
  const bool far = s_bestTheta - sysTheta >= TimeVote::STEP_US || sysTheta - s_bestTheta >= TimeVote::STEP_US;
  if ((far || !s_haveTime) && !confirmed) {
    // 1秒以上違う(または初めて)のに裏付けが無い: 当てはめにも入れない
    s_stats.stepsHeld++;
    s_immediate = true;
    if (!s_haveTime) bootRetryLater();
    Serial.printf_P(PSTR("ntp: step held (unconfirmed) server=%u step=%lldus\n"), (unsigned)s_primary,
                    (long long)(s_bestTheta - sysTheta));
    return;
  }
  const bool used = s_disc.addSample(s_bestMono, s_bestTheta, s_bestDelay);
  if (used) {
    s_stats.lastResidUs = s_disc.lastResidualUs();
  }
  // 当てはめが測った時刻と1秒以上違えば(当てはめが壊れている)測った時刻で
  int64_t theta = s_bestTheta;
  int64_t fit;
  if (s_disc.monoToReal(mono, &fit) && fit - s_bestTheta < SANITY_US && s_bestTheta - fit < SANITY_US) {
    theta = fit;
  }
  const TimeVote::Step v = TimeVote::judgeStep(s_haveTime, mono + sysTheta, mono + theta, confirmed, s_floorUs);
  if (v != TimeVote::Step::Set) {
    s_stats.stepsHeld++;
    if (!s_haveTime) bootRetryLater();
    Serial.print(v == TimeVote::Step::HoldPanic   ? F("ntp: step held (panic)")
                 : v == TimeVote::Step::HoldFloor ? F("ntp: step held (floor)")
                                                  : F("ntp: step held (unconfirmed)"));
    Serial.printf_P(PSTR(" server=%u step=%lldus\n"), (unsigned)s_primary, (long long)(theta - sysTheta));
    return;
  }
  setSystemClock(mono, theta);
  markHaveTime();
  Serial.printf_P(PSTR("ntp: server=%u delay=%ldus sysErr=%ldus used=%d resid=%ldus\n"), (unsigned)s_primary,
                  (long)s_bestDelay, (long)s_stats.lastSysErrUs, used ? 1 : 0,
                  (long)(used ? s_disc.lastResidualUs() : 0));
}

void startCheck() {
  s_phase = Phase::Check;
  s_phaseStartMs = millis();
  s_sent = 0;
  s_voteCount = 0;
}

void finishPrimary() {
  if (!s_haveBest) {
    s_stats.failed++;
    Serial.println(F("ntp: no usable reply"));
    if (!s_haveTime) {
      // 起動直後: 捨てる当てはめが無いので、すぐ次の源で
      s_phase = Phase::Idle;
      switchPrimary((s_primary + 1) % N, F("no reply"));
      bootRetryLater();
      return;
    }
    // 時刻が合った後: 当てはめに使う源だけが落ちているのか、回線が怪しいのかを、ほかの源で確かめる
    startCheck();
    return;
  }
  s_consecFail = 0;
  // 確かめるか: 初めて・1時間ごと・今の時計から1秒以上・当てはめから外れる(当てはめを始め直させる前に)・
  // NICT以外を使っている(戻せるか)
  int64_t       mono;
  const int64_t sysTheta = sysThetaNow(&mono);
  const time_t  now = time(nullptr);
  int64_t       fit;
  const bool    far = s_bestTheta - sysTheta >= TimeVote::STEP_US || sysTheta - s_bestTheta >= TimeVote::STEP_US;
  const bool    offFit = s_disc.monoToReal(s_bestMono, &fit) &&
                      (s_bestTheta - fit > TimeDiscipline::REJECT_US || fit - s_bestTheta > TimeDiscipline::REJECT_US);
  if (!s_haveTime || far || offFit || now - s_lastCheck >= CHECK_EVERY_SEC || s_primary != PREFERRED) {
    startCheck();
    return;
  }
  s_phase = Phase::Idle;
  applyPrimary(false);
}

void printCheck(const TimeVote::Judgement *j) {
  Serial.printf_P(PSTR("ntp: check server=%u replies=%u"), (unsigned)s_primary, (unsigned)s_voteCount);
  if (j != nullptr) {
    Serial.printf_P(PSTR(" support=%u oppose=%u"), (unsigned)j->supporters, (unsigned)j->opposers.count);
  }
  for (size_t i = 0; i < s_voteCount; i++) {
    Serial.printf_P(PSTR(" %u:%+lldus/%ldus"), (unsigned)s_votes[i].source,
                    (long long)(s_votes[i].theta - (s_haveBest ? s_bestTheta : s_votes[0].theta)),
                    (long)s_votes[i].delay);
  }
  Serial.println();
}

void finishCheck() {
  s_phase = Phase::Idle;
  s_stats.checks++;
  s_lastCheck = time(nullptr);
  if (!s_haveBest) {
    // 当てはめに使う源が答えなかった。ほかの源が互いに一致して答えていれば、その源だけが落ちている
    // (FAIL_SWITCH 組続けば替える)。ほかもほとんど答えなければ、WiFi・回線が怪しいとみて何も変えない
    // (源を替えると当てはめを捨てる。DEVLOG.md 14節)
    printCheck(nullptr);
    const TimeVote::Cluster c = TimeVote::largestCluster(s_votes, s_voteCount);
    s_immediate = true;
    if (c.count >= TimeVote::MIN_NET_OK) {
      if (++s_consecFail >= FAIL_SWITCH) {
        s_consecFail = 0;
        switchPrimary(c.best, F("no reply, others ok"));
      }
    } else {
      s_stats.netSuspect++;
      Serial.println(F("ntp: network suspect, keeping primary"));
    }
    return;
  }
  const TimeVote::Sample    primary = {(uint8_t)s_primary, s_bestTheta, s_bestDelay};
  const TimeVote::Judgement j = TimeVote::judge(primary, s_votes, s_voteCount);
  printCheck(&j);
  if (j.contradicted()) {
    // 当てはめに使う源が狂っている: その測定は使わず、反対の組で往復の一番短い源に替え、時計はその組の値に
    // (反対の組は2つ以上が互いに一致しているので裏付けあり。panic・ビルド日の決まりは守る)
    switchPrimary(j.opposers.best, F("contradicted"));
    int64_t       mono;
    const int64_t sysTheta = sysThetaNow(&mono);
    const TimeVote::Step v = TimeVote::judgeStep(s_haveTime, mono + sysTheta, mono + j.opposers.theta, true, s_floorUs);
    if (v == TimeVote::Step::Set) {
      setSystemClock(mono, j.opposers.theta);
      markHaveTime();
    } else {
      s_stats.stepsHeld++;
      Serial.println(F("ntp: step held (panic/floor)"));
    }
    s_immediate = true; // 新しい源で測り直す
    if (!s_haveTime) bootRetryLater();
    s_lastCheck = time(nullptr); // 時計を合わせた後の時刻で
    return;
  }
  const bool confirmed = j.corroborated();
  applyPrimary(confirmed);
  // NICT以外を使っていて、NICTが今の源と一致していれば戻す
  if (s_primary != PREFERRED) {
    for (size_t i = 0; i < s_voteCount; i++) {
      if (s_votes[i].source == PREFERRED && TimeVote::agrees(primary, s_votes[i])) {
        switchPrimary(PREFERRED, F("preferred agrees"));
        s_immediate = true;
        break;
      }
    }
  }
  s_lastCheck = time(nullptr);
}

// 当てはめができている間、システムの時計が水晶で2ms以上ずれたら当てはめの時刻に合わせ直す
void steerSystemClock() {
  int64_t mono;
  const int64_t sysTheta = sysThetaNow(&mono);
  int64_t theta;
  if (!s_disc.monoToReal(mono, &theta)) {
    return;
  }
  const int64_t diff = theta - sysTheta;
  if (diff >= SANITY_US || diff <= -SANITY_US) {
    return; // 次の組で決める
  }
  if (diff >= SET_CLOCK_ABOVE_US || diff <= -SET_CLOCK_ABOVE_US) {
    setSystemClock(mono, theta);
  }
}

} // namespace

// 互いに独立した源(RFC 8633 3.2節: 4つ以上)。どれもリープスミアをしない(しない源と混ぜない)。
// 先頭(NICT)を当てはめに使い、残りはNICTが狂っていないかの確かめに使う。mfeedはNICTを参照しているので入れない。
// 選んだ理由・実測の往復は DEVLOG.md 14節
const char *const NTP_SERVERS[NTP_SERVER_COUNT] = {
    "ntp.nict.jp",           // 0: NICT(日本標準時)
    "s2csntp.miz.nao.ac.jp", // 1: 国立天文台 水沢(自前のセシウム原子時計)
    "time.stdtime.gov.tw",   // 2: 台湾 国家時間與頻率標準實驗室(セシウム・水素メーザー)
    "ntp.kriss.re.kr",       // 3: 韓国 KRISS(UTC(KRIS))
    "time.cloudflare.com",   // 4: Cloudflare(リープスミアしないと明記)
};

void ntpClockBegin() {
  s_floorUs = TimeVote::buildDateFloorSec(__DATE__) * 1000000LL;
  s_pcb = udp_new();
  if (s_pcb != nullptr) {
    udp_bind(s_pcb, IP_ADDR_ANY, 0);
    udp_recv(s_pcb, onRecv, nullptr);
  }
}

void ntpClockObserveMapping(uint32_t epoch, int64_t minOffUs, int64_t monoUs) {
  if (s_haveEpoch && epoch != s_epoch) {
    s_immediate = true; // CH32V003の再起動など: TCXOの時間軸をつないだので、早めに測り直す
  }
  s_haveEpoch = true;
  s_epoch = epoch;
  s_disc.observeMapping(epoch, minOffUs, monoUs);
}

void ntpClockLoop(bool wifiUp) {
  takeResponse();
  const time_t now = time(nullptr);
  if (s_haveTime && now != s_lastSecChecked) {
    s_lastSecChecked = now;
    steerSystemClock();
  }

  if (s_phase == Phase::Idle) {
    if (!s_haveTime) {
      // 時刻がまだ無い: WiFiがつながったらすぐ(合わせられなかったら10秒ごとに)
      if (wifiUp && (int32_t)(millis() - s_nextBootMs) >= 0) {
        startBurst(BOOT_REQ_GAP_MS);
      }
    } else if (now >= EPOCH_VALID && (int)(now % 60) == START_SEC && wifiUp) {
      const bool    fast = now < s_fastUntil && s_disc.accepted() < TimeDiscipline::MAX_SAMPLES;
      const int64_t slot = ((int64_t)now - SLOT_PHASE_SEC) / SLOT_SEC;
      const int64_t fastSlot = (int64_t)now / FAST_SLOT_SEC;
      if (slot != s_lastSlot || s_immediate || (fast && fastSlot != s_lastFastSlot)) {
        s_lastSlot = slot;
        s_lastFastSlot = fastSlot;
        s_immediate = false;
        startBurst(REQ_GAP_MS);
      }
    }
  }
  const uint32_t elapsed = millis() - s_phaseStartMs;
  if (s_phase == Phase::Primary) {
    if (s_sent < NUM_REQS && elapsed >= s_sent * s_gapMs) {
      sendRequest(s_primary); // loop()が止まって遅れても、その回はそのまま送る(往復は送った時刻から測る)
      if (s_sent < s_checkCount) resolve(s_checkSrc[s_sent]);
      s_sent++;
    }
    if (s_sent >= NUM_REQS && elapsed >= (NUM_REQS - 1) * s_gapMs + REPLY_WAIT_MS) {
      takeResponse();
      finishPrimary();
    }
  } else if (s_phase == Phase::Check) {
    if (s_sent < s_checkCount && elapsed >= s_sent * CHECK_GAP_MS) {
      takeResponse(); // 前の源への応答を先に取る
      sendRequest(s_checkSrc[s_sent]);
      s_sent++;
    }
    if (s_sent >= s_checkCount && elapsed >= s_checkCount * CHECK_GAP_MS) {
      takeResponse();
      finishCheck();
    }
  }
}

bool ntpClockMonoToReal(int64_t monoUs, int64_t *thetaUs) {
  return s_disc.monoToReal(monoUs, thetaUs);
}

NtpClockStats ntpClockStats() {
  NtpClockStats st = s_stats;
  st.accepted = s_disc.accepted();
  st.rejected = s_disc.rejected();
  st.slow = s_disc.slow();
  st.restarts = s_disc.restarts();
  st.rateppb = s_disc.rateppb();
  st.primary = (uint32_t)s_primary;
  return st;
}
