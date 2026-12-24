#!/usr/bin/env python3
"""CH32V003の周波数データをUARTで受け取り、MQTTへpublishする(ESP8266の代わりにRaspberry Pi等で動かす)。

MQTTの取り決め(topic・payload・QoS・retain・status/errorトピック)はESP8266と同じ
(../../ESP8266/CLAUDE.md「MQTT contract」)。
CH32V003の送る形式は2種類あり、どちらも受け付ける(../PROTOCOL.md)。
- 累計報告(R行、新しいファーム): このホストの実時刻の1秒ごとに区切って値を作る(windower.py)
- 1秒フレーム(古いファーム): 届いたフレームにtを割り当てる(slotter.py、ESP8266と同じ規則)

    python3 freq_mqtt_sender.py -c config.toml

WireGuard等でブローカーへ届く経路は、このスクリプトの外で用意しておくこと。
"""

from __future__ import annotations

import argparse
import collections
import json
import logging
import math
import queue
import shutil
import signal
import subprocess
import sys
import threading
import time
import tomllib
from dataclasses import dataclass
from typing import Deque, Dict, List, Optional, Tuple

import paho.mqtt.client as mqtt
import serial

from freqlink import Boot, Frame, LinkStats, NoSignalError, Report, Status, TcxoError, decode_line
from slotter import FrameSlotter
from windower import SecondWindower

log = logging.getLogger("freq_mqtt_sender")

EPOCH_VALID_MIN = 1700000000  # これより前の時刻は「時計が合っていない」とみなす(ESP8266のepochValid()と同じ)
ERROR_ACTIVE_SEC = 3.0        # 最後のフレームからこれ以上空いたら周波数はNaN扱い(ESP8266のFREQLINK_STALE_MS)
INFLIGHT_MAX = 10             # PUBACK待ちにしておく最大件数
INFLIGHT_TIMEOUT_SEC = 15.0   # 先頭のPUBACKがこれ以上来なければ送り直す
PRESYNC_MAX_FRAMES = 3600     # NTP同期前に溜めておくフレームの上限
EHI_US = 13.3                 # statusのehi: S行のemaxがこれ以上だった秒を数える(BRINGUP_LOG.md 7.15節)


# ---------------------------------------------------------------- 設定

@dataclass
class Config:
    place: str
    device: str
    baud: int
    serial_retry_sec: float
    serial_idle_reopen_sec: float
    mqtt_host: str
    mqtt_port: int
    mqtt_username: Optional[str]
    mqtt_password: Optional[str]
    client_id: str
    topic_prefix: str
    queue_max: int
    status_interval: int
    require_ntp_sync: bool

    @property
    def topic(self) -> str:
        return self.topic_prefix + self.place


def load_config(path: str) -> Config:
    with open(path, "rb") as f:
        c = tomllib.load(f)
    place = c["place"]
    s, m = c.get("serial", {}), c.get("mqtt", {})
    return Config(
        place=place,
        device=s["device"],
        baud=int(s.get("baud", 74880)),
        serial_retry_sec=float(s.get("retry_sec", 1)),
        serial_idle_reopen_sec=float(s.get("idle_reopen_sec", 30)),
        mqtt_host=m["host"],
        mqtt_port=int(m.get("port", 1883)),
        mqtt_username=m.get("username") or None,
        mqtt_password=m.get("password") or None,
        client_id=m.get("client_id") or ("freq-rpi-" + place),
        topic_prefix=m.get("topic_prefix", "power/freq/"),
        queue_max=int(c.get("queue_max", 3600)),
        status_interval=int(c.get("status_interval", 60)),
        require_ntp_sync=bool(c.get("require_ntp_sync", True)),
    )


# ---------------------------------------------------------------- 時刻

def ntp_synchronized() -> bool:
    """systemd-timesyncd/chronyが時計を合わせ終えたか。timedatectlが無い環境では判断できないのでFalse"""
    exe = shutil.which("timedatectl")
    if not exe:
        return False
    try:
        r = subprocess.run([exe, "show", "-p", "NTPSynchronized", "--value"], capture_output=True, text=True, timeout=5)
        return r.stdout.strip() == "yes"
    except (OSError, subprocess.SubprocessError):
        return False


# 試験用: 時計の合っていないホスト(NTPと同期していないWindows等)で動かすときに、実時刻との差を補正する
CLOCK_OFFSET = 0.0


def now_real() -> float:
    return time.time() + CLOCK_OFFSET


def mono_to_real(mono: float) -> float:
    return mono + (now_real() - time.monotonic())


# ---------------------------------------------------------------- シリアル受信

class SerialReader(threading.Thread):
    """1行ずつ読んで解釈する。USBが抜けたら開き直す。

    フレームは(届いた時刻, Frame)として溜め、累計報告は届いた時刻と一緒に windower へ渡す。
    windower はこのスレッドと tick のスレッドの両方から触るので、self.lock の中だけで使う。
    """

    def __init__(self, cfg: Config, stats: LinkStats, stop: threading.Event):
        super().__init__(name="serial", daemon=True)
        self.cfg, self.stats, self.stop = cfg, stats, stop
        self.lock = threading.Lock()
        self.windower = SecondWindower()
        self.frames: Deque[Tuple[float, Frame]] = collections.deque()
        self.boots: Deque[Tuple[float, Boot]] = collections.deque()
        self.last_frame_mono = 0.0
        self.last_tcxo: Optional[Tuple[float, TcxoError]] = None
        self.last_nosig: Optional[Tuple[float, NoSignalError]] = None
        self._failing = False
        self._idle = False  # 無受信で開き直している最中(ログを最初の1回だけ出すため)
        self.idle_reopens = 0  # 無受信で開き直した回数(起動後の累計)
        self.raw_log = None  # 試験用: 受け取った行をそのまま書き出すファイル(--raw-log)
        self.raw_log_real = False  # Trueなら単調時計の代わりに実時刻(エポック秒)を書く(--raw-log-clock real)

    def run(self) -> None:
        while not self.stop.is_set():
            port = serial.Serial()
            try:
                port.port, port.baudrate, port.timeout = self.cfg.device, self.cfg.baud, 1
                port.dtr = port.rts = False  # CH32V003側は使っていないが、開いた瞬間に線を動かさない
                port.open()
                log.info("serial opened: %s @%d", self.cfg.device, self.cfg.baud)
                self._failing = False
                buf = b""
                last_rx = time.monotonic()
                while not self.stop.is_set():
                    # 届いている分だけ読む(無ければ1バイト目が来た時点で戻る)。read(256)のように多めに
                    # 指定すると1行(約15バイト)ではタイムアウトまで待ち、届いた時刻が最大1秒遅れて記録される
                    chunk = port.read(max(1, port.in_waiting))
                    if not chunk:
                        # CH32V003は信号が無くてもS行を約1秒ごとに送るので、長く何も来ないのは
                        # CH32V003かUSB UARTが止まったとき。ポートを開き直す(USB UARTが初期化し直される)
                        idle = time.monotonic() - last_rx
                        if self.cfg.serial_idle_reopen_sec > 0 and idle >= self.cfg.serial_idle_reopen_sec:
                            if not self._idle:
                                log.warning("serial: nothing received for %.0fs, reopening (every %gs while silent)",
                                            idle, self.cfg.serial_idle_reopen_sec)
                            self._idle = True
                            self.idle_reopens += 1
                            break
                        continue
                    last_rx = time.monotonic()
                    if self._idle:
                        log.info("serial: receiving again (idle reopens since start: %d)", self.idle_reopens)
                        self._idle = False
                    buf += chunk
                    while b"\n" in buf:
                        raw, buf = buf.split(b"\n", 1)
                        self._handle(raw, time.monotonic())
                    if len(buf) > 512:  # 改行が来ないゴミ
                        self._handle(buf, time.monotonic())
                        buf = b""
            except (serial.SerialException, OSError) as e:
                # 挿し直されたらすぐ開けるよう、短い間隔で試す(ログは同じ内容が続くので最初の1回だけ出す)
                if not self._failing:
                    log.warning("serial error: %r, retrying every %gs", e, self.cfg.serial_retry_sec)
                self._failing = True
                self.stop.wait(self.cfg.serial_retry_sec)
            finally:
                port.close()

    def _handle(self, raw: bytes, mono: float) -> None:
        if self.raw_log:
            stamp = time.time() if self.raw_log_real else mono
            self.raw_log.write("%.4f %s\n" % (stamp, raw.rstrip(b"\r").decode("ascii", "replace")))
            self.raw_log.flush()
        res = decode_line(raw)
        with self.lock:
            self.stats.account(res)
            p = res.parsed
            if isinstance(p, Report):
                self.windower.add(p, mono)
                self.last_frame_mono = mono
            elif isinstance(p, Status):
                if p.nosig:
                    self.last_nosig = (mono, NoSignalError(p.diag))
            elif isinstance(p, Frame):
                self.frames.append((mono, p))
                self.last_frame_mono = mono
            elif isinstance(p, Boot):
                self.boots.append((mono, p))
                self.windower.on_boot(p.tick)
            elif isinstance(p, TcxoError):
                self.last_tcxo = (mono, p)
            elif isinstance(p, NoSignalError):
                self.last_nosig = (mono, p)
        if res.rejected:
            log.info("line rejected%s: %r", " (resynced)" if res.parsed else "", raw[:120])
        if isinstance(res.parsed, Boot):
            log.info("CH32V003 boot: %s", res.parsed)

    def take_frames_until(self, real_sec: int) -> List[Frame]:
        """実時刻で (.., real_sec] に届いたフレームを取り出す"""
        offset = now_real() - time.monotonic()
        out = []
        with self.lock:
            while self.frames and math.ceil(self.frames[0][0] + offset) <= real_sec:
                out.append(self.frames.popleft()[1])
        return out

    def first_frame_mono(self) -> Optional[float]:
        with self.lock:
            return self.frames[0][0] if self.frames else None

    def trim_presync(self) -> int:
        with self.lock:
            n = 0
            while len(self.frames) > PRESYNC_MAX_FRAMES:
                self.frames.popleft()
                n += 1
            return n


# ---------------------------------------------------------------- MQTT送信

@dataclass
class Sample:
    t: int
    freq: str


class Uplink:
    """サンプルを上限付きのキューに溜め、PUBACKが返ってきたものだけを消す(ESP8266のdrainSampleQueue()と同じ)。

    pahoのコールバック(ネットワークスレッド)では通知をSimpleQueueに積むだけにし、状態は送信スレッドだけが触る。
    """

    def __init__(self, cfg: Config):
        self.cfg = cfg
        self.samples: Deque[Sample] = collections.deque()
        self.inflight: Dict[int, Tuple[Sample, float]] = {}  # mid -> (sample, 送った時刻)
        self.events: "queue.SimpleQueue[Tuple[str, int]]" = queue.SimpleQueue()
        self.connected = False
        self.queue_dropped = 0
        self.lock = threading.Lock()  # samplesへの追加(tickスレッド)と取り出し(送信スレッド)の間だけ

        c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=cfg.client_id, clean_session=False,
                        protocol=mqtt.MQTTv311)
        if cfg.mqtt_username:
            c.username_pw_set(cfg.mqtt_username, cfg.mqtt_password)
        c.reconnect_delay_set(1, 30)
        c.max_inflight_messages_set(INFLIGHT_MAX + 20)  # 状態・エラーの分も入るので、自前の上限より大きく
        c.on_connect = lambda cl, ud, flags, rc, props: self.events.put(("connect", 0 if not rc.is_failure else 1))
        c.on_disconnect = lambda cl, ud, flags, rc, props: self.events.put(("disconnect", 0))
        c.on_publish = lambda cl, ud, mid, rc, props: self.events.put(("puback", mid))
        self.client = c

    def start(self) -> None:
        log.info("MQTT: connecting to %s:%d as %s, topic %s", self.cfg.mqtt_host, self.cfg.mqtt_port,
                 self.cfg.client_id, self.cfg.topic)
        self.client.connect_async(self.cfg.mqtt_host, self.cfg.mqtt_port, keepalive=30)
        self.client.loop_start()

    def stop(self) -> None:
        self.client.disconnect()
        self.client.loop_stop()

    def push(self, t: int, freq: str) -> None:
        with self.lock:
            self.samples.append(Sample(t, freq))
            while len(self.samples) > self.cfg.queue_max:
                self.samples.popleft()
                self.queue_dropped += 1

    def queue_length(self) -> int:
        with self.lock:
            return len(self.samples) + len(self.inflight)

    def _requeue_inflight(self) -> None:
        if not self.inflight:
            return
        back = sorted((s for s, _ in self.inflight.values()), key=lambda s: s.t)
        self.inflight.clear()
        with self.lock:
            self.samples.extendleft(reversed(back))

    def pump(self) -> None:
        """通知を処理し、送れる分を送る。送信スレッドから繰り返し呼ぶ"""
        while True:
            try:
                kind, arg = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "connect":
                self.connected = arg == 0
                log.info("MQTT connected" if self.connected else "MQTT connect refused")
            elif kind == "disconnect":
                if self.connected:
                    log.warning("MQTT disconnected")
                self.connected = False
                self._requeue_inflight()  # 再接続後に送り直す(購読側に同じtが2回届くことはある)
            elif kind == "puback":
                self.inflight.pop(arg, None)

        if not self.connected:
            return
        if self.inflight and min(sent for _, sent in self.inflight.values()) < time.monotonic() - INFLIGHT_TIMEOUT_SEC:
            log.warning("PUBACK timeout, resending %d samples", len(self.inflight))
            self._requeue_inflight()
        while len(self.inflight) < INFLIGHT_MAX:
            with self.lock:
                if not self.samples:
                    break
                s = self.samples.popleft()
            info = self.client.publish(self.cfg.topic, '{"t":%d,"f":%s}' % (s.t, s.freq), qos=1, retain=True)
            if info.rc != mqtt.MQTT_ERR_SUCCESS:
                with self.lock:
                    self.samples.appendleft(s)
                break
            self.inflight[info.mid] = (s, time.monotonic())

    def publish_json(self, subtopic: str, obj: dict, retain: bool) -> bool:
        """status/errorトピック用。キューには積まない(ESP8266と同じく、送れなければ次の機会に送る)"""
        if not self.connected:
            return False
        payload = json.dumps(obj, separators=(",", ":"))
        return self.client.publish(self.cfg.topic + "/" + subtopic, payload, qos=1, retain=retain).rc == mqtt.MQTT_ERR_SUCCESS


# ---------------------------------------------------------------- 本体

class Sender:
    def __init__(self, cfg: Config, assume_synced: bool):
        self.cfg = cfg
        self.stop = threading.Event()
        self.stats = LinkStats()
        self.reader = SerialReader(cfg, self.stats, self.stop)
        self.uplink = Uplink(cfg)
        self.slotter: FrameSlotter[Frame] = FrameSlotter()
        self.synced = assume_synced or not cfg.require_ntp_sync
        self.started_mono = time.monotonic()
        self.last_tick = 0
        self.last_fx = 0  # 直近に出した1秒の値(freq_x10000)。0は未定
        self.pending_boot: Optional[Tuple[int, Boot]] = None  # 送れるまで毎秒再試行する(実時刻, BOOT行)
        self.next_status_mono = 0.0

    def run(self) -> None:
        self.reader.start()
        self.uplink.start()
        threading.Thread(target=self._uplink_loop, name="uplink", daemon=True).start()
        last_ntp_check = 0.0
        while not self.stop.is_set():
            # 実時刻の次の秒の変わり目の少し後まで待つ
            now = now_real()
            self.stop.wait(math.floor(now) + 1.02 - now)
            if self.stop.is_set():
                break
            if not self.synced:
                if time.monotonic() - last_ntp_check >= 5:
                    last_ntp_check = time.monotonic()
                    self.synced = ntp_synchronized() and now_real() >= EPOCH_VALID_MIN
                if not self.synced:
                    n = self.reader.trim_presync()
                    if n:
                        log.warning("NTP not synced yet, dropped %d oldest frames", n)
                    continue
                self._on_first_sync()
            self._tick(math.floor(now_real()))

    def _on_first_sync(self) -> None:
        # 同期前に届いていた分も、届いた時刻(単調増加の時計)を実時刻に直してから同じ規則でtを付ける
        first = self.reader.first_frame_mono()
        if first is not None:
            self.last_tick = math.ceil(mono_to_real(first)) - 1
            log.info("time synced: replaying frames since %d", self.last_tick + 1)
        else:
            log.info("time synced")

    def _tick(self, now: int) -> None:
        if self.last_tick == 0:
            self.last_tick = now - 1
        if now <= self.last_tick:
            return  # 時計が戻った。進むまで待つ(フレームは溜まったまま)
        start = self.last_tick + 1
        if now - start > 3600:
            start = now - 3600  # 大きく時計が進んだ場合に回し過ぎない
        for sec in range(start, now + 1):
            frames = self.reader.take_frames_until(sec)
            for t, frame in self.slotter.push(sec, frames):
                self.uplink.push(t, frame.freq_str())
        self.last_tick = now
        r = self.reader
        with r.lock:
            out = r.windower.emit(now_real() - time.monotonic(), now_real())
            ws = r.windower.stats
        for t, fx in out:
            self.uplink.push(t, "%d.%04d" % (fx // 10000, fx % 10000))
        if out:
            self.last_fx = out[-1][1]  # statusのlwd(Lowの幅÷周期)に使う直近の周波数
        self._aux(now)
        if log.isEnabledFor(logging.DEBUG) or now % 60 == 0:
            st, ss = self.stats, self.slotter.stats
            if st.reports:
                # 累計報告: wOut=出した秒、wNoB=区切りにできる報告が無かった秒、wSeg=区間が変わって出さなかった秒、
                # wTail=区切りの報告が信号断の直前だったので出さなかった秒、wOffR=時刻の対応づけをやり直した回数
                # wEdge=区切りから区切りまでの長さが周期数と合わなかった秒、wHead=区切りの報告が区間の最初で確かめられなかった秒
                # wBnd=前後の報告と比べてずれていた区切り、wBndS=端の区切りがずれていた秒(--drop-shifted-boundaryなら出さなかった秒)
                # wFitX=当てはめの残差が大きく、区切りの報告の時刻をそのまま使った区切り
                # wItpX=補間した窓の長さが1秒から外れ(時計の対応づけが飛んだ)、区切りの報告の位置で区切った秒
                detail = "reports=%d wOut=%d wNoB=%d wSeg=%d wTail=%d wEdge=%d wHead=%d wOffR=%d wBnd=%d wBndS=%d wFitX=%d wItpX=%d" % (
                    st.reports, ws.emitted, ws.no_boundary, ws.seg_break, ws.tail_drop, ws.bad_edge, ws.seg_head,
                    ws.offset_reset, ws.bound_shift, ws.bound_shift_sec, ws.fit_fallback, ws.interp_fallback)
            else:
                detail = "frames=%d fEmpty=%d fBack=%d fPend=%d fDrop=%d fStuck=%d" % (
                    st.frames, ss.empty_sec, ss.backfilled, ss.pending_used, ss.dropped, ss.stuck_dropped)
            log.log(logging.INFO if now % 60 == 0 else logging.DEBUG,
                    "t=%d %s lerr=%d rej=%d nosig=%d boot=%d pvd=%d q=%d qDrop=%d mqtt=%s", now, detail,
                    st.line_errors, st.rejected_total, st.no_signal_errors, st.boots, st.pvd_total,
                    self.uplink.queue_length(), self.uplink.queue_dropped, self.uplink.connected)

    def _aux(self, now: int) -> None:
        """BOOT・エラー・状態(ESP8266のload()と同じ内容)"""
        r = self.reader
        with r.lock:
            while r.boots:
                mono, b = r.boots.popleft()
                # フレームと同じく (N-1, N] に届いたら N(ESP8266は気づいたtickの秒を使うので、それと揃う)
                self.pending_boot = (math.ceil(mono_to_real(mono)), b)
            last_frame, tcxo, nosig = r.last_frame_mono, r.last_tcxo, r.last_nosig
            st = self.stats
            status = {"t": now, "up": int(time.monotonic() - self.started_mono), "frames": st.frames + st.reports,
                      "lerr": st.line_errors, "uovf": 0, "uerr": 0, "rej": st.rejected_total,
                      "tcxo": st.tcxo_errors, "nosig": st.no_signal_errors, "boot": st.boots, "clk": st.boot_clk,
                      "icf": st.boot_icf, "target": st.boot_target, "rst": st.boot_rst, "pvd": st.pvd_total}
            # ESP8266には無い項目: 何も届かずシリアルポートを開き直した回数(起動後の累計)
            status["sro"] = r.idle_reopens

        if self.pending_boot:
            seen, b = self.pending_boot
            obj = {"t": seen, "type": "ch32v_boot", "detail": b.clock_hz, "icf": b.icf, "target": b.target}
            if b.rst:
                obj["rst"] = b.rst
            if self.uplink.publish_json("error", obj, retain=False):
                self.pending_boot = None

        if time.monotonic() >= self.next_status_mono:
            # Lowの幅(ESP8266のstatusと同じ項目・単位)。送れなかった分は次のstatusへ持ち越す
            with r.lock:
                lw_n, lw_sum, lw_min, lw_max = st.take_low_width()
                tick_hz = r.windower.tick_hz
                status["lwx"] = st.lw_excluded_total
                ej_max, ej_th = st.take_edge_judge()
                ehi = st.take_edge_hi()
                if tick_hz > 0:
                    st.ehi_ticks = round(EHI_US * tick_hz / 1e6)
                ej_total = st.edge_jump_total
                ejl_total, elw_max = st.edge_jump_lw_total, st.take_edge_low_width()
            status["lwn"] = lw_n
            if lw_n > 0 and tick_hz > 0:
                status["lw"] = round(lw_sum / lw_n * 1e6 / tick_hz)
                status["lwmin"] = lw_min * 1000000 // tick_hz
                status["lwmax"] = lw_max * 1000000 // tick_hz
                status["lwd"] = round(lw_sum / lw_n / tick_hz * self.last_fx) if self.last_fx else 0
            # エッジのずれの判定(PROTOCOL.md): ej=起動後の累計、emax/eth=µs。しきい値が届いてからだけ
            if ej_th > 0 and tick_hz > 0:
                status["ej"] = ej_total
                status["emax"] = round(ej_max * 1e6 / tick_hz, 1)
                status["eth"] = round(ej_th * 1e6 / tick_hz, 1)
                status["ejl"] = ejl_total
                status["elw"] = round(elw_max * 1e6 / tick_hz, 1)
                status["ehi"] = ehi
            if self.uplink.publish_json("status", status, retain=True):
                self.next_status_mono = time.monotonic() + self.cfg.status_interval
            elif lw_n > 0:
                with r.lock:
                    st.put_back_low_width(lw_n, lw_sum, lw_min, lw_max)

        # 周波数が来ていない間だけ、CH32V003が知らせてきた原因を送る
        mono = time.monotonic()
        if mono - last_frame > ERROR_ACTIVE_SEC:
            if tcxo and mono - tcxo[0] <= ERROR_ACTIVE_SEC:
                self.uplink.publish_json("error", {"t": now, "type": "tcxo_lock_failed", "detail": tcxo[1].clock_hz},
                                         retain=False)
            elif nosig and mono - nosig[0] <= ERROR_ACTIVE_SEC:
                obj = {"t": now, "type": "no_zerocross_signal", "detail": 0}
                if nosig[1].diag:
                    obj.update(nosig[1].diag)
                self.uplink.publish_json("error", obj, retain=False)

    def _uplink_loop(self) -> None:
        while not self.stop.is_set():
            self.uplink.pump()
            self.stop.wait(0.05)

    def shutdown(self) -> None:
        self.stop.set()
        self.uplink.stop()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("-c", "--config", default="config.toml")
    ap.add_argument("--assume-synced", action="store_true",
                    help="NTPの同期を確かめない(timedatectlの無い環境での試験用)")
    ap.add_argument("--clock-offset", type=float, default=0.0,
                    help="試験用: このホストの時計に足す秒数(時計がずれているWindows等で、実時刻に合わせて比べるとき)")
    ap.add_argument("--raw-log", help="試験用: CH32V003から受け取った行を、届いた時刻(単調時計)と一緒にこのファイルへ書き出す")
    ap.add_argument("--raw-log-clock", choices=("mono", "real"), default="mono",
                    help="--raw-logに書く時刻: mono=単調時計(既定)、real=実時刻(エポック秒。ESP8266のUartTapの記録と突き合わせる用)")
    ap.add_argument("--drop-shifted-boundary", action="store_true",
                    help="区切りの報告が前後の報告と比べてずれていたら、その区切りを端に持つ秒を送らない(既定は数えるだけ。windower.py)")
    ap.add_argument("-v", "--verbose", action="store_true", help="毎秒の状態を出す")
    a = ap.parse_args()
    global CLOCK_OFFSET
    CLOCK_OFFSET = a.clock_offset
    logging.basicConfig(level=logging.DEBUG if a.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")
    logging.getLogger("paho").setLevel(logging.WARNING)

    sender = Sender(load_config(a.config), a.assume_synced)
    sender.reader.windower.drop_shifted_boundary = a.drop_shifted_boundary
    if a.raw_log:
        sender.reader.raw_log = open(a.raw_log, "a", encoding="ascii", errors="replace")
        sender.reader.raw_log_real = a.raw_log_clock == "real"
    signal.signal(signal.SIGTERM, lambda *_: sender.stop.set())
    try:
        sender.run()
    except KeyboardInterrupt:
        pass
    finally:
        sender.shutdown()


if __name__ == "__main__":
    main()
