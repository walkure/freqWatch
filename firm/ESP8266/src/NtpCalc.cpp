#include "NtpCalc.h"

#include <string.h>

namespace {

constexpr int64_t NTP_TO_UNIX_SEC = 2208988800LL; // 1900-01-01から1970-01-01までの秒

uint32_t be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

uint64_t be64(const uint8_t *p) {
  return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

void putBe64(uint8_t *p, uint64_t v) {
  for (int i = 7; i >= 0; i--) {
    p[i] = (uint8_t)v;
    v >>= 8;
  }
}

// NTPの64ビット時刻(秒32ビット+小数32ビット)をUnix時刻のマイクロ秒に。
// 秒が2^31未満なら2036年の一周の後(era 1)とみなす
int64_t ntpToUnixUs(uint64_t ts) {
  int64_t sec = (int64_t)(ts >> 32);
  if (sec < 0x80000000LL) {
    sec += 0x100000000LL;
  }
  uint64_t frac = ts & 0xFFFFFFFFULL;
  return (sec - NTP_TO_UNIX_SEC) * 1000000LL + (int64_t)((frac * 1000000ULL) >> 32);
}

} // namespace

void ntpBuildRequest(uint8_t *buf, uint64_t cookie) {
  memset(buf, 0, NTP_PACKET_SIZE);
  buf[0] = (0 << 6) | (4 << 3) | 3; // LI=0、VN=4、mode=3(クライアント)
  putBe64(buf + 40, cookie);
}

bool ntpParseResponse(const uint8_t *buf, size_t len, uint64_t cookie, int64_t *t2Us, int64_t *t3Us) {
  if (len < NTP_PACKET_SIZE) {
    return false;
  }
  const uint8_t li = buf[0] >> 6;
  const uint8_t vn = (buf[0] >> 3) & 7;
  const uint8_t mode = buf[0] & 7;
  const uint8_t stratum = buf[1];
  if (mode != 4 || vn < 3 || vn > 4 || li == 3 || stratum == 0 || stratum > 15) {
    return false; // サーバーの応答でない、同期していない、KoD(stratum 0)
  }
  if (be64(buf + 24) != cookie) {
    return false; // 自分の(最後に送った)要求への応答でない
  }
  const uint64_t recv = be64(buf + 32);
  const uint64_t xmit = be64(buf + 40);
  if (recv == 0 || xmit == 0) {
    return false;
  }
  *t2Us = ntpToUnixUs(recv);
  *t3Us = ntpToUnixUs(xmit);
  return true;
}

void ntpOffsetDelay(int64_t t1, int64_t t2, int64_t t3, int64_t t4, int64_t *thetaUs, int64_t *delayUs) {
  // RFC 5905: θ = ((t2 − t1) + (t3 − t4)) / 2、δ = (t4 − t1) − (t3 − t2)
  const int64_t a = t2 - t1;
  const int64_t b = t3 - t4;
  *thetaUs = a / 2 + b / 2 + ((a % 2) + (b % 2)) / 2;
  *delayUs = (t4 - t1) - (t3 - t2);
}
