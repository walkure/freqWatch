#include "TimeVote.h"

#include <string.h>

TimeVote::Result TimeVote::vote(const Sample *s, size_t n) {
  Result r = {false, 0, 0, 0};
  size_t best = n;
  for (size_t i = 0; i < n; i++) {
    size_t cnt = 0;
    for (size_t j = 0; j < n; j++) {
      if (agrees(s[i], s[j])) cnt++;
    }
    if (best == n || cnt > r.agreeCount || (cnt == r.agreeCount && s[i].delay < s[best].delay)) {
      best = i;
      r.agreeCount = cnt;
    }
  }
  if (best == n || r.agreeCount < MIN_AGREE) {
    return r;
  }
  // 仲間の中央値と、往復の一番短い仲間
  int64_t members[16];
  size_t  m = 0;
  size_t  fastest = best;
  for (size_t j = 0; j < n && m < 16; j++) {
    if (!agrees(s[best], s[j])) continue;
    members[m++] = s[j].theta;
    if (s[j].delay < s[fastest].delay) fastest = j;
  }
  for (size_t a = 1; a < m; a++) { // 挿入ソート(数個)
    int64_t v = members[a];
    size_t  b = a;
    while (b > 0 && members[b - 1] > v) {
      members[b] = members[b - 1];
      b--;
    }
    members[b] = v;
  }
  r.consensus = true;
  r.theta = (m % 2) ? members[m / 2] : members[m / 2 - 1] / 2 + members[m / 2] / 2;
  r.bestSource = s[fastest].source;
  return r;
}

TimeVote::Step TimeVote::judgeStep(bool haveTime, int64_t sysRealUs, int64_t targetRealUs, bool targetAgrees,
                                   int64_t floorRealUs) {
  if (targetRealUs < floorRealUs) {
    return Step::HoldFloor;
  }
  if (!haveTime) {
    return targetAgrees ? Step::Set : Step::HoldNoConsensus;
  }
  const int64_t d = targetRealUs - sysRealUs;
  if (d < STEP_US && d > -STEP_US) {
    return Step::Set;
  }
  if (d > PANIC_US) {
    return Step::HoldPanic;
  }
  return targetAgrees ? Step::Set : Step::HoldNoConsensus;
}

int64_t TimeVote::buildDateFloorSec(const char *date) {
  // "Mmm dd yyyy"(日が1桁なら空白で埋まる)
  static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  if (date == nullptr || strlen(date) < 11) return 0;
  int mon = -1;
  for (int i = 0; i < 12; i++) {
    if (strncmp(date, months + i * 3, 3) == 0) mon = i + 1;
  }
  if (mon < 0) return 0;
  const int day = (date[4] == ' ' ? 0 : (date[4] - '0') * 10) + (date[5] - '0');
  int year = 0;
  for (int i = 7; i < 11; i++) {
    if (date[i] < '0' || date[i] > '9') return 0;
    year = year * 10 + (date[i] - '0');
  }
  if (day < 1 || day > 31 || year < 2000) return 0;
  // 1970-01-01からの日数(Howard Hinnantのdays_from_civil)
  const int     y = year - (mon <= 2);
  const int     era = y / 400;
  const int     yoe = y - era * 400;
  const int     doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int     doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = (int64_t)era * 146097 + doe - 719468;
  return (days - 1) * 86400;
}
