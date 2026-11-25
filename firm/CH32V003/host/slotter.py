"""届いたフレームに観測時刻t(実時刻の秒)を1件につき1つ割り当てる。

ESP8266の pushNewFrames()(../../ESP8266/src/main.cpp)と同じ規則にしてある。送信元がESP8266でも
このスクリプトでも、同じ条件なら同じtが付くようにするため。

- (N-1, N] の間に届いたフレームは t=N(実時刻の秒が N に変わった時点で、その間に届いた分を処理する)
- CH32V003のフレームはTCXOで刻んだ1秒ごとに来るが、ホストの秒とは位相が合っていないので、
  到着が秒の変わり目付近にあると「0件の秒」と「2件の秒」が出る。
  - 前の秒が空いていれば、古いフレームから空いている秒へ埋め戻す
  - 入りきらない分は最大 PENDING_MAX 件まで保留し、後の0件の秒で使う(tが最大その秒数だけ遅れうる)
  - 保留は0件の秒でしか減らないので、到着の位相が安定していると保留が残り続けてtが遅れたまま固定される。
    保留が PENDING_STUCK_SEC 秒続けて減らなければ、最も古い1件を捨ててtを実時刻に戻す
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Generic, List, Tuple, TypeVar

T = TypeVar("T")

PENDING_MAX = 3
PENDING_STUCK_SEC = 60
_CAND_EXTRA = 8  # 1秒に処理する新着の上限(ESP8266は履歴8件。超えた分は捨てて数える)


@dataclass
class SlotStats:
    empty_sec: int = 0      # 新着も保留も無かった秒(fEmpty)
    backfilled: int = 0     # 前の空いた秒へ埋め戻した件数(fBack)
    pending_used: int = 0   # 保留から使った件数(fPend)
    dropped: int = 0        # 保留の上限超えなどで捨てた件数(fDrop)
    stuck_dropped: int = 0  # 遅れが固定されたとみなして捨てた件数(fStuck)


class FrameSlotter(Generic[T]):
    def __init__(self) -> None:
        self.last_pushed_sec = 0
        self._pending: List[T] = []
        self._stuck_sec = 0
        self.stats = SlotStats()

    @property
    def pending_count(self) -> int:
        return len(self._pending)

    def push(self, now: int, new_frames: List[T]) -> List[Tuple[int, T]]:
        """実時刻の秒が now になった時点で、前回以降に届いたフレームを渡す。(t, frame)のリストを返す"""
        st = self.stats
        out: List[Tuple[int, T]] = []
        if len(new_frames) > _CAND_EXTRA:
            st.dropped += len(new_frames) - _CAND_EXTRA
            new_frames = new_frames[len(new_frames) - _CAND_EXTRA:]
        cand = self._pending + list(new_frames)
        from_pending = len(self._pending)
        self._pending = []

        if not cand:
            st.empty_sec += 1
            return out

        use = 0
        if self.last_pushed_sec < now:
            # 空いている秒(最大 now-1-last_pushed_sec 個)へ古い順に埋め戻し、最後の1件を now にする
            free_before = now - 1 - self.last_pushed_sec
            free_before = min(free_before, len(cand) - 1)
            use = free_before + 1
            for i in range(use):
                out.append((now - (use - 1 - i), cand[i]))
            st.backfilled += use - 1
            st.pending_used += min(use, from_pending)
            self.last_pushed_sec = now
        # else: この秒は既に使用済み(時刻が戻った等)。全部保留して次の秒以降に回す

        rest = cand[use:]
        skip = max(0, len(rest) - PENDING_MAX)
        st.dropped += skip
        self._pending = rest[skip:]

        if not self._pending or len(self._pending) < from_pending:
            self._stuck_sec = 0
        else:
            self._stuck_sec += 1
            if self._stuck_sec >= PENDING_STUCK_SEC:
                self._pending.pop(0)
                st.stuck_dropped += 1
                self._stuck_sec = 0
        return out
