#include "NtpClock.h"

#include <Arduino.h>
#include <string.h>
#include <sys/time.h>

#include <lwip/dns.h>
#include <lwip/pbuf.h>
#include <lwip/udp.h>

#include "NtpCalc.h"
#include "TimeDiscipline.h"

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
constexpr uint32_t BOOT_RETRY_MS = 10000;         // 時刻がまだ無い間、使える応答が無かったらやり直すまで
constexpr int64_t  MAX_DELAY_US = 250000;         // これより往復が長い測定は使わない
constexpr int64_t  SET_CLOCK_ABOVE_US = 2000;     // 当てはめとシステムの時計がこれ以上ずれたら合わせ直す
constexpr int64_t  SANITY_US = 1000000;           // 当てはめと測った時刻がこれ以上違えば、測った時刻を使う

TimeDiscipline s_disc;

udp_pcb  *s_pcb = nullptr;
ip_addr_t s_addr;
bool      s_haveAddr = false;
size_t    s_server = 0;

// 受けた応答(受信のコールバックで書き、loop()で読む。どちらもSDKのタスクの上で順に動くので取り合わない)
uint8_t s_rxBuf[NTP_PACKET_SIZE];
size_t  s_rxLen = 0;
int64_t s_rxMono = 0;
bool    s_rxReady = false;

// 問い合わせの状態
bool     s_haveTime = false;  // 一度でも合わせたか
bool     s_immediate = false; // CH32V003の再起動後
int64_t  s_lastSlot = -1;
int64_t  s_lastFastSlot = -1;
time_t   s_fastUntil = 0;     // この時刻までは FAST_SLOT_SEC ごと
uint32_t s_nextBootMs = 0;    // 時刻がまだ無い間、次の組を始めてよいmillis()
bool     s_inBurst = false;
uint32_t s_burstStartMs = 0;
uint32_t s_gapMs = REQ_GAP_MS;
size_t   s_sent = 0;
uint64_t s_cookie = 0;
int64_t  s_t1 = 0;
bool     s_haveBest = false;
int64_t  s_bestDelay = 0;
int64_t  s_bestTheta = 0;
int64_t  s_bestMono = 0;
time_t   s_lastSecChecked = 0;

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

void onDns(const char *, const ip_addr_t *addr, void *) {
  if (addr != nullptr) {
    s_addr = *addr;
    s_haveAddr = true;
  }
}

void resolve() {
  s_haveAddr = false;
  ip_addr_t a;
  err_t     e = dns_gethostbyname(NTP_SERVERS[s_server], &a, onDns, nullptr);
  if (e == ERR_OK) {
    s_addr = a;
    s_haveAddr = true;
  }
  // ERR_INPROGRESSならonDnsが後で入れる(その間の回は送らない)。失敗ならこの組は送らない
}

void sendRequest() {
  if (s_pcb == nullptr || !s_haveAddr) {
    return;
  }
  pbuf *p = pbuf_alloc(PBUF_TRANSPORT, NTP_PACKET_SIZE, PBUF_RAM);
  if (p == nullptr) {
    return;
  }
  s_t1 = (int64_t)micros64();
  s_cookie = ((uint64_t)(uint32_t)s_t1 << 32) | (uint32_t)(s_t1 >> 32) | 1; // 送るたびに変わる値
  ntpBuildRequest((uint8_t *)p->payload, s_cookie);
  s_rxReady = false;
  udp_sendto(s_pcb, p, &s_addr, 123);
  pbuf_free(p);
}

void takeResponse() {
  if (!s_rxReady) {
    return;
  }
  s_rxReady = false;
  int64_t t2, t3;
  if (!ntpParseResponse(s_rxBuf, s_rxLen, s_cookie, &t2, &t3)) {
    return;
  }
  int64_t theta, delay;
  ntpOffsetDelay(s_t1, t2, t3, s_rxMono, &theta, &delay);
  if (delay < 0 || delay > MAX_DELAY_US) {
    return;
  }
  if (!s_haveBest || delay < s_bestDelay) {
    s_haveBest = true;
    s_bestDelay = delay;
    s_bestTheta = theta;
    s_bestMono = s_t1 + (s_rxMono - s_t1) / 2;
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

void startBurst(uint32_t gapMs) {
  s_inBurst = true;
  s_burstStartMs = millis();
  s_gapMs = gapMs;
  s_sent = 0;
  s_haveBest = false;
  s_stats.bursts++;
  resolve();
}

void finishBurst() {
  s_inBurst = false;
  if (!s_haveBest) {
    s_stats.failed++;
    s_server = (s_server + 1) % NTP_SERVER_COUNT; // 次は別のサーバーへ
    s_nextBootMs = millis() + BOOT_RETRY_MS;
    Serial.println(F("ntp: no usable reply"));
    return;
  }
  int64_t mono;
  const int64_t sysTheta = sysThetaNow(&mono);
  s_stats.lastSysErrUs = (int32_t)(sysTheta - s_bestTheta);
  s_stats.lastDelayUs = (int32_t)s_bestDelay;
  const bool used = s_disc.addSample(s_bestMono, s_bestTheta, s_bestDelay);
  if (used) {
    s_stats.lastResidUs = s_disc.lastResidualUs();
  }
  // システムの時計を合わせる。当てはめが測った時刻と1秒以上違えば(当てはめが壊れている)測った時刻で
  int64_t theta = s_bestTheta;
  int64_t fit;
  if (s_disc.monoToReal(mono, &fit) && fit - s_bestTheta < SANITY_US && s_bestTheta - fit < SANITY_US) {
    theta = fit;
  }
  setSystemClock(mono, theta);
  if (!s_haveTime) {
    s_haveTime = true;
    const time_t now = time(nullptr);
    s_lastSlot = ((int64_t)now - SLOT_PHASE_SEC) / SLOT_SEC; // 次の15分の枠から
    s_lastFastSlot = (int64_t)now / FAST_SLOT_SEC;
    s_fastUntil = now + FAST_PERIOD_SEC;
  }
  Serial.printf("ntp: server=%u delay=%ldus sysErr=%ldus used=%d resid=%ldus\n", (unsigned)s_server, (long)s_bestDelay,
                (long)s_stats.lastSysErrUs, used ? 1 : 0, (long)(used ? s_disc.lastResidualUs() : 0));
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
    return; // 次の組で測った時刻を使って決める
  }
  if (diff >= SET_CLOCK_ABOVE_US || diff <= -SET_CLOCK_ABOVE_US) {
    setSystemClock(mono, theta);
  }
}

} // namespace

const char *const NTP_SERVERS[NTP_SERVER_COUNT] = {"ntp.nict.jp", "ntp.jst.mfeed.ad.jp"};

void ntpClockBegin() {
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

  if (!s_inBurst) {
    if (!s_haveTime) {
      // 時刻がまだ無い: WiFiがつながったらすぐ(失敗したら10秒ごとに)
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
  if (!s_inBurst) {
    return;
  }
  const uint32_t elapsed = millis() - s_burstStartMs;
  if (s_sent < NUM_REQS && elapsed >= s_sent * s_gapMs) {
    sendRequest(); // loop()が止まって遅れても、その回はそのまま送る(往復は送った時刻から測る)
    s_sent++;
  }
  if (s_sent >= NUM_REQS && elapsed >= (NUM_REQS - 1) * s_gapMs + REPLY_WAIT_MS) {
    takeResponse();
    finishBurst();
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
  return st;
}
