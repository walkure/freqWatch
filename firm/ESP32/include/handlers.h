#pragma once

void handlerSetup(void);
void handleClient();

// /metricsで返す周波数(main.cppが毎秒更新する)
extern volatile float metricFreq;
