#include "FreqLinkFrame.h"

#include <stdbool.h>

static bool writeUDec(uint32_t v, char *buf, size_t bufLen, size_t *pos)
{
    char    digits[10]; // uint32_tの最大は10桁
    uint8_t n = 0;

    do
    {
        digits[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0);

    if (*pos + n > bufLen)
    {
        return false;
    }

    while (n > 0)
    {
        buf[(*pos)++] = digits[--n];
    }
    return true;
}

size_t freqLinkBuildFrame(uint32_t freqX10000, uint16_t sampleCount, uint16_t rejectedCount, char *buf, size_t bufLen)
{
    size_t pos = 0;

    if (!writeUDec(freqX10000, buf, bufLen, &pos))
    {
        return 0;
    }
    if (pos >= bufLen)
    {
        return 0;
    }
    buf[pos++] = ' ';

    if (!writeUDec(sampleCount, buf, bufLen, &pos))
    {
        return 0;
    }
    if (pos >= bufLen)
    {
        return 0;
    }
    buf[pos++] = ' ';

    if (!writeUDec(rejectedCount, buf, bufLen, &pos))
    {
        return 0;
    }
    if (pos >= bufLen)
    {
        return 0;
    }
    buf[pos++] = ' ';

    // チェックサムはfreq_x10000の文字列+' '+sample_countの文字列+' '+rejected_countの文字列+' '
    // (=ここまでのbuf[0..pos))のXOR
    uint8_t chk = 0;
    for (size_t i = 0; i < pos; i++)
    {
        chk ^= (uint8_t)buf[i];
    }

    if (bufLen - pos < 4) // 2桁16進 + "\r\n"
    {
        return 0;
    }

    static const char hex[] = "0123456789ABCDEF";
    buf[pos++] = hex[(chk >> 4) & 0xF];
    buf[pos++] = hex[chk & 0xF];
    buf[pos++] = '\r';
    buf[pos++] = '\n';

    return pos;
}
