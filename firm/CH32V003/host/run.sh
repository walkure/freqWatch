#!/bin/bash
# 試験用: systemdを使わずに常駐させる。落ちたら3秒後に起動し直す。
# sender.log に送信ソフトのログ、run.log に起動・終了、raw.log にCH32V003の生の行(実時刻つき)を残す。
# venv の Python に tomllib が無い(3.11未満)ときは run39.py を通して tomli を使う。
cd "$(dirname "$0")"
PY=./venv/bin/python
if "$PY" -c 'import tomllib' 2>/dev/null; then WRAP=(); else WRAP=(run39.py); fi
while true; do
  echo "$(date '+%F %T') start" >> run.log
  PYTHONIOENCODING=utf-8 "$PY" -u "${WRAP[@]}" freq_mqtt_sender.py -c config.toml --raw-log raw.log --raw-log-clock real >> sender.log 2>&1
  echo "$(date '+%F %T') exit rc=$?" >> run.log
  sleep 3
done
