#ifndef EXT3_REC_TELETEXT_H
#define EXT3_REC_TELETEXT_H

#include <stdint.h>
#include <string.h>

/* Text as an EBU teletext subtitle page of magazine 8 (888, 889, ...: one for
 * each subtitle track), the form of text subtitles
 * that MPEG-TS has and the DVB player of the box shows. One PES payload
 * (ETSI EN 300 472) per change of the screen: the page header, up to four
 * rows and the header of a filler page, which tells the decoder that the
 * page is complete. No text: the page erased, nothing on screen. */

#define REC_TT_UNIT  46
#define REC_TT_UNITS 7                                /* with the PES header: whole TS payloads */
#define REC_TT_SIZE  (1 + REC_TT_UNITS * REC_TT_UNIT)
#define REC_TT_ROWS  4
#define REC_TT_COLS  35                               /* 40 less the box and size codes */

/* bytes of teletext are sent with the lowest bit first */
static inline uint8_t rec_tt_reverse(uint8_t b)
{
    b = (uint8_t)((b >> 4) | (b << 4));
    b = (uint8_t)(((b & 0xCC) >> 2) | ((b & 0x33) << 2));
    return (uint8_t)(((b & 0xAA) >> 1) | ((b & 0x55) << 1));
}

static inline uint8_t rec_tt_parity(uint8_t c)
{
    int i, ones = 0;
    for (i = 0; i < 7; i++)
        ones += (c >> i) & 1;
    return rec_tt_reverse((uint8_t)(c | ((ones & 1) ? 0 : 0x80)));
}

static inline uint8_t rec_tt_ham(int v)
{
    static const uint8_t ham[16] = {0x15, 0x02, 0x49, 0x5E, 0x64, 0x73, 0x38, 0x2F,
                                    0xD0, 0xC7, 0x8C, 0x9B, 0xA1, 0xB6, 0xFD, 0xEA};
    return rec_tt_reverse(ham[v & 15]);
}

/* the start of a data unit of magazine 8, row y */
static inline uint8_t *rec_tt_unit(uint8_t *p, int line, int y)
{
    p[0] = 0x03; /* EBU teletext subtitle data */
    p[1] = 0x2C;
    p[2] = (uint8_t)(0xE0 | line);
    p[3] = 0xE4; /* framing code */
    p[4] = rec_tt_ham((y << 3) & 15); /* magazine 8 is sent as 0 */
    p[5] = rec_tt_ham(y >> 1);
    return p + 6;
}

static inline void rec_tt_header(uint8_t *unit, int line, int page, int erase_subtitle)
{
    uint8_t *d = rec_tt_unit(unit, line, 0);
    int i;
    d[0] = rec_tt_ham(page & 15);
    d[1] = rec_tt_ham(page >> 4);
    d[2] = rec_tt_ham(0);
    d[3] = rec_tt_ham(erase_subtitle ? 8 : 0); /* C4: erase the page */
    d[4] = rec_tt_ham(0);
    d[5] = rec_tt_ham(erase_subtitle ? 8 : 0); /* C6: subtitle */
    d[6] = rec_tt_ham(0);
    d[7] = rec_tt_ham(0);                      /* English national set */
    for (i = 8; i < 40; i++)
        d[i] = rec_tt_parity(' ');
}

/* one character of UTF-8 text as one of the English G0 set, 0: none */
static inline char rec_tt_char(const unsigned char **s)
{
    static const char latin[] = /* U+00C0..U+00FF */
        "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    const unsigned char *p = *s;
    uint32_t c = *p++;
    int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;

    if (more)
        c &= 0x3F >> more;
    for (; more && (*p & 0xC0) == 0x80; more--)
        c = (c << 6) | (*p++ & 0x3F);
    *s = p;
    if (c < 0x80)
    {
        switch (c)
        {
        case '#':  return '_'; /* where this set has the number sign */
        case '[':  case '{': return '(';
        case ']':  case '}': return ')';
        case '\\': case '|': return '/';
        case '_':  case '`': case '~': case '^': return '-';
        case '\t': return ' ';
        default:   return c >= 0x20 && c < 0x7F ? (char)c : 0;
        }
    }
    if (c >= 0xC0 && c <= 0xFF)
        return latin[c - 0xC0];
    if (c == 0x2018 || c == 0x2019)
        return '\'';
    if (c == 0x201C || c == 0x201D)
        return '"';
    if (c == 0x2013 || c == 0x2014)
        return '-';
    if (c == 0x266A || c == 0x266B)
        return '_'; /* a note: shown as the number sign */
    if (c == 0x2026)
        return '.';
    return c == 0xA0 ? ' ' : 0;
}

/* text to rows: tags left out, long lines broken between words; returns the rows */
static inline int rec_tt_rows(const char *text, size_t size, char rows[REC_TT_ROWS][REC_TT_COLS + 1])
{
    const unsigned char *s = (const unsigned char *)text, *end = s + size;
    int n = 0, len = 0, tag = 0;

    while (s < end && *s && n < REC_TT_ROWS)
    {
        char c;
        if (*s == '<')
            tag = 1;
        if (tag)
        {
            tag = *s++ != '>';
            continue;
        }
        if (*s == '\n')
        {
            s++;
            if (len)
                rows[n++][len] = 0;
            len = 0;
            continue;
        }
        c = rec_tt_char(&s);
        if (!c || (c == ' ' && !len))
            continue;
        if (len == REC_TT_COLS)
        {
            int cut = len, rest;
            while (cut > 0 && rows[n][cut - 1] != ' ' && c != ' ')
                cut--;
            if (!cut)
                cut = len; /* one long word */
            rest = len - cut;
            if (n + 1 < REC_TT_ROWS)
                memcpy(rows[n + 1], rows[n] + cut, (size_t)rest);
            rows[n++][cut] = 0;
            len = rest;
            if (c == ' ' || n == REC_TT_ROWS)
                continue;
        }
        rows[n][len++] = c;
    }
    if (len && n < REC_TT_ROWS)
        rows[n++][len] = 0;
    return n;
}

/* page: the two digits after the 8, as in 0x88. out: REC_TT_SIZE bytes. Returns the rows of text in it, 0: a page that clears the screen. */
static inline int rec_tt_page(uint8_t *out, int page, const char *text, size_t size)
{
    char rows[REC_TT_ROWS][REC_TT_COLS + 1];
    int n = rec_tt_rows(text, size, rows);
    int unit = 0, r, i;

    memset(out, 0xFF, REC_TT_SIZE); /* what is left are stuffing units */
    out[0] = 0x1F; /* data_identifier: EBU data (0x10..0x1F). Not the 0x10 of broadcasts: tells the DVB player
                    * of the box that the time of this page is exact (eDVBTeletextParser) */
    rec_tt_header(out + 1, 7, page, 1);
    for (unit = 1, r = 0; r < n; r++, unit++)
    {
        uint8_t *d = rec_tt_unit(out + 1 + unit * REC_TT_UNIT, 7 + unit, 24 - 2 * (n - r)); /* rows 16..22 */
        int len = (int)strlen(rows[r]), col = 0;
        d[col++] = rec_tt_parity(0x0D); /* double height */
        d[col++] = rec_tt_parity(0x0B); /* start box, twice */
        d[col++] = rec_tt_parity(0x0B);
        for (i = 0; i < len; i++)
            d[col++] = rec_tt_parity((uint8_t)rows[r][i]);
        d[col++] = rec_tt_parity(0x0A);
        d[col++] = rec_tt_parity(0x0A);
        while (col < 40)
            d[col++] = rec_tt_parity(' ');
    }
    rec_tt_header(out + 1 + unit * REC_TT_UNIT, 7 + unit, 0xFF, 0);
    for (unit++; unit < REC_TT_UNITS; unit++)
        out[1 + unit * REC_TT_UNIT + 1] = 0x2C;
    return n;
}

#endif
