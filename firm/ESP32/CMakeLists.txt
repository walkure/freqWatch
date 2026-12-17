cmake_minimum_required(VERSION 3.16.0)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# SNTPで往復の遅れを補正する(lwIPの既定は0で、サーバの送信時刻をそのまま時計に入れる)。
# CHECK_RESPONSE=2で、応答が自分の要求に対するものかを時刻で確かめる。ESP-IDFのKconfigに項目が無いので、ここで全部品に渡す
idf_build_set_property(COMPILE_DEFINITIONS "SNTP_COMP_ROUNDTRIP=1" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "SNTP_CHECK_RESPONSE=2" APPEND)
project(ESP32)
