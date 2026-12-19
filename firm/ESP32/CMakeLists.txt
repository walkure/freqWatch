cmake_minimum_required(VERSION 3.16.0)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# SNTPで往復の遅れを補正する(lwIPの既定は0で、サーバの送信時刻をそのまま時計に入れる)。
# CHECK_RESPONSE=2で、応答が自分の要求に対するものかを時刻で確かめる。ESP-IDFのKconfigに項目が無いので、ここで全部品に渡す
idf_build_set_property(COMPILE_DEFINITIONS "SNTP_COMP_ROUNDTRIP=1" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "SNTP_CHECK_RESPONSE=2" APPEND)
# esp-mqttは積まれた送信を、受信待ち(既定で最大1秒)が明けたところで送る。1秒のままだと送る時刻が秒の中で
# ばらばらになるので、20msにして積んだ直後に送らせる(送信を秒の+0.25〜0.7秒に寄せるため)。Kconfigに項目が無い
idf_build_set_property(COMPILE_DEFINITIONS "CONFIG_MQTT_POLL_READ_TIMEOUT_MS=20" APPEND)
project(ESP32)
