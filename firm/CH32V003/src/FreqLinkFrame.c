#include "FreqLinkFrame.h"

#include <stdbool.h>

typedef struct
{
    char  *buf;
    size_t len;
    size_t pos;
    bool   ok;
} Writer;

static void putChar(Writer *w, char c)
{
    if (!w->ok || w->pos >= w->len)
    {
        w->ok = false;
        return;
    }
    w->buf[w->pos++] = c;
}

static void putStr(Writer *w, const char *s)
{
    while (*s != '\0')
    {
        putChar(w, *s++);
    }
}

static void putUDec(Writer *w, uint32_t v)
{
    char    digits[10]; // uint32_tの最大は10桁
    uint8_t n = 0;

    do
    {
        digits[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0);

    while (n > 0)
    {
        putChar(w, digits[--n]);
    }
}

static void putKey(Writer *w, const char *key, uint32_t v)
{
    putStr(w, key);
    putChar(w, '=');
    putUDec(w, v);
    putChar(w, ' ');
}

// ここまでに書いた全バイト(末尾の空白込み)のXORを大文字2桁の16進で付け、行を閉じる
static size_t finish(Writer *w)
{
    uint8_t chk = 0;
    if (w->ok)
    {
        for (size_t i = 0; i < w->pos; i++)
        {
            chk ^= (uint8_t)w->buf[i];
        }
    }
    static const char hex[] = "0123456789ABCDEF";
    putChar(w, hex[(chk >> 4) & 0xF]);
    putChar(w, hex[chk & 0xF]);
    putChar(w, '\r');
    putChar(w, '\n');
    return w->ok ? w->pos : 0;
}

size_t freqLinkBuildReport(uint32_t seg, uint32_t n, uint32_t ts, char *buf, size_t bufLen)
{
    Writer w = {buf, bufLen, 0, true};
    putStr(&w, "R ");
    putUDec(&w, seg);
    putChar(&w, ' ');
    putUDec(&w, n);
    putChar(&w, ' ');
    putUDec(&w, ts);
    putChar(&w, ' ');
    return finish(&w);
}

size_t freqLinkBuildStatus(const FreqLinkStatus *st, char *buf, size_t bufLen)
{
    Writer w = {buf, bufLen, 0, true};
    putStr(&w, "S ");
    putKey(&w, "rej", st->rej);
    putKey(&w, "pvd", st->pvd);
    putKey(&w, "rovr", st->rovr);
    putKey(&w, "nosig", st->nosig ? 1u : 0u);
    if (st->lwn > 0)
    {
        putKey(&w, "lwn", st->lwn);
        putKey(&w, "lws", st->lws);
        putKey(&w, "lwmin", st->lwmin);
        putKey(&w, "lwmax", st->lwmax);
    }
    if (st->lwx > 0)
    {
        putKey(&w, "lwx", st->lwx);
    }
    if (st->eth > 0)
    {
        putKey(&w, "ej", st->ej);
        putKey(&w, "emax", st->emax);
        putKey(&w, "eth", st->eth);
        putKey(&w, "ejl", st->ejl);
        putKey(&w, "elw", st->elw);
    }
    if (st->nosig)
    {
        putKey(&w, "sc", st->sc);
        putKey(&w, "th", st->th);
        putKey(&w, "oc", st->oc);
        putKey(&w, "lco", st->lco);
        putKey(&w, "hp", st->hp);
    }
    return finish(&w);
}
