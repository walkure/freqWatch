#include "EdgeJudge.h"

// 小さい配列の挿入ソート(7個・32個にしか使わない)
static void sortU32(uint32_t *a, uint8_t n)
{
    for (uint8_t i = 1; i < n; i++)
    {
        uint32_t v = a[i];
        uint8_t  j = i;
        while (j > 0 && a[j - 1] > v)
        {
            a[j] = a[j - 1];
            j--;
        }
        a[j] = v;
    }
}

static void sortU16(uint16_t *a, uint8_t n)
{
    for (uint8_t i = 1; i < n; i++)
    {
        uint16_t v = a[i];
        uint8_t  j = i;
        while (j > 0 && a[j - 1] > v)
        {
            a[j] = a[j - 1];
            j--;
        }
        a[j] = v;
    }
}

static void ringPush(EdgeJudge *ej, uint32_t period)
{
    ej->ring[ej->ringPos] = period;
    ej->ringPos = (uint8_t)((ej->ringPos + 1) % EJ_RING_SIZE);
    if (ej->ringN < EJ_RING_SIZE)
    {
        ej->ringN++;
    }
}

static uint32_t ringMedian(const EdgeJudge *ej)
{
    uint32_t tmp[EJ_RING_SIZE];
    for (uint8_t i = 0; i < EJ_RING_SIZE; i++)
    {
        tmp[i] = ej->ring[i];
    }
    sortU32(tmp, EJ_RING_SIZE);
    return tmp[EJ_RING_SIZE / 2];
}

static void startLearning(EdgeJudge *ej)
{
    ej->warmN   = 0;
    ej->learned = 0;
    ej->jumpRun = 0;
    ej->scaleQ16 = 0;
}

void edgeJudgeInit(EdgeJudge *ej)
{
    ej->ringN   = 0;
    ej->ringPos = 0;
    startLearning(ej);
}

void edgeJudgeRestart(EdgeJudge *ej)
{
    ej->ringN   = 0;
    ej->ringPos = 0;
    ej->jumpRun = 0;
}

uint32_t edgeJudgeThreshold(const EdgeJudge *ej)
{
    if (!ej->learned)
    {
        return 0;
    }
    uint32_t th = ((ej->scaleQ16 >> 8) * EJ_K) >> 8;
    return th < EJ_FLOOR_TICKS ? EJ_FLOOR_TICKS : th;
}

EdgeJudgeResult edgeJudgePeriod(EdgeJudge *ej, uint32_t period, uint32_t *devOut)
{
    *devOut = 0;
    if (ej->ringN < EJ_RING_SIZE)
    {
        ringPush(ej, period);
        return EJ_NOT_READY;
    }

    uint32_t med = ringMedian(ej);
    uint32_t dev = period >= med ? period - med : med - period;
    *devOut = dev;

    if (!ej->learned)
    {
        ej->warm[ej->warmN++] = dev > 0xFFFFu ? 0xFFFFu : (uint16_t)dev;
        ringPush(ej, period);
        if (ej->warmN >= EJ_WARMUP)
        {
            sortU16(ej->warm, EJ_WARMUP);
            // 偶数個なので真ん中2つの平均。1/65536ティック単位で (a+b)/2 * 65536。
            // 0x7FFFを超えるdevは丸める(ふだんのばらつきがそこまで大きいことは無い。2^31を超えないように)
            uint32_t a = ej->warm[EJ_WARMUP / 2 - 1], b = ej->warm[EJ_WARMUP / 2];
            uint32_t m2 = a + b; // = 中央値の2倍
            if (m2 > 0xFFFEu)
            {
                m2 = 0xFFFEu;
            }
            ej->scaleQ16 = m2 << 15;
            ej->learned = 1;
        }
        return EJ_NOT_READY;
    }

    if (dev > edgeJudgeThreshold(ej))
    {
        if (++ej->jumpRun >= EJ_RELEARN_AFTER)
        {
            // ずれがずっと続く = ばらつき自体が変わった。基準も学習もやり直す
            edgeJudgeInit(ej);
        }
        return EJ_JUMP;
    }

    ej->jumpRun = 0;
    ringPush(ej, period);
    // scaleQ16 += (dev*65536 - scaleQ16) / 2^EJ_SCALE_SHIFT(符号付きで計算する)。
    // 1/65536ティック単位で持つのは、devが数ティックしかない基板で、増分が切り捨てで0になって
    // ばらつきが下へ偏らないようにするため。ここに来るdevはしきい値以下なので0x7FFFで十分足りる
    uint32_t d = dev > 0x7FFFu ? 0x7FFFu : dev;
    int32_t  delta = (int32_t)(d << 16) - (int32_t)ej->scaleQ16;
    ej->scaleQ16 = (uint32_t)((int32_t)ej->scaleQ16 + (delta >> EJ_SCALE_SHIFT));
    return EJ_NORMAL;
}
