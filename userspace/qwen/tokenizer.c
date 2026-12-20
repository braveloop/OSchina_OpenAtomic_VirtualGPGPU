// SPDX-License-Identifier: GPL-2.0
/* Qwen2 NFC, regex pre-splitting and byte-pair encoding. Special role IDs
 * are inserted by chat.c only, never recognized in a user's message. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "tokenizer.h"
#include "qwen_vocab.inc"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
enum { LETTER = 1, NUMBER, SPACE, MAX_CHARS = 4 * QWEN_INPUT_BYTES };
_Static_assert(COUNT(pairs) / 2 + 256 == QWEN_EOT, "Qwen2 vocabulary mismatch");

/* Return bytes consumed, zero for a split character, or a negative errno. */
static int utf8(const unsigned char *s, size_t n, uint32_t *out)
{
    unsigned b = s[0];
    if (b < 128) {
        *out = b;
        return 1;
    }
    if (b < 0xc2 || b > 0xf4)
        return -EILSEQ;
    unsigned len = b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
    uint32_t c = b & (0x7f >> len);
    for (unsigned i = 1; i < len; ++i) {
        if (i >= n)
            return 0;
        if ((s[i] & 0xc0) != 0x80)
            return -EILSEQ;
        c = (c << 6) | (s[i] & 63);
    }
    if ((len == 3 && c < 0x800) || (len == 4 && c < 0x10000) ||
        (c >= 0xd800 && c < 0xe000) || c > 0x10ffff)
        return -EILSEQ;
    *out = c;
    return len;
}

static unsigned props(uint32_t c)
{
    unsigned lo = 0, hi = COUNT(properties) / 2;
    while (hi - lo > 1) {
        unsigned mid = (hi + lo) / 2;
        if (properties[mid * 2] <= c)
            lo = mid;
        else
            hi = mid;
    }
    return properties[lo * 2 + 1];
}

static const uint32_t *lookup(const uint32_t *tab, unsigned n, uint32_t a, uint32_t b)
{
    unsigned lo = 0;
    while (lo < n) {
        unsigned m = (lo + n) / 2;
        const uint32_t *p = tab + m * 3;
        if (a == p[0] && (!b || b == p[1]))
            return p;
        if (a > p[0] || (a == p[0] && b > p[1]))
            lo = m + 1;
        else
            n = m;
    }
    return NULL;
}

static void decompose(uint32_t *buf, unsigned *n, uint32_t c)
{
    if (c >= 0xac00 && c <= 0xd7a3) {
        unsigned s = c - 0xac00;
        buf[(*n)++] = 0x1100 + s / 588;
        buf[(*n)++] = 0x1161 + s / 28 % 21;
        if (s % 28)
            buf[(*n)++] = 0x11a7 + s % 28;
        return;
    }
    const uint32_t *p = lookup(decomp, COUNT(decomp) / 3, c, 0);
    if (p) {
        decompose(buf, n, p[1]);
        if (p[2])
            decompose(buf, n, p[2]);
        return;
    }
    unsigned k = (*n)++, cc = props(c) >> 8;
    while (cc && k && (props(buf[k - 1]) >> 8) > cc) {
        buf[k] = buf[k - 1];
        --k;
    }
    buf[k] = c;
}

static uint32_t compose(uint32_t a, uint32_t b)
{
    if (a >= 0x1100 && a < 0x1113 && b >= 0x1161 && b < 0x1176)
        return 0xac00 + (a - 0x1100) * 588 + (b - 0x1161) * 28;
    if (a >= 0xac00 && a <= 0xd7a3 && (a - 0xac00) % 28 == 0 &&
        b > 0x11a7 && b < 0x11c3)
        return a + b - 0x11a7;
    const uint32_t *p = lookup(comp, COUNT(comp) / 3, a, b);
    return p ? p[2] : 0;
}

static int normalize(const unsigned char *s, uint32_t *buf)
{
    size_t len = strlen((const char *)s);
    unsigned n = 0, used = 0, starter = 0, prev = 0;
    if (len > QWEN_INPUT_BYTES)
        return -E2BIG;
    while (len) {
        uint32_t c;
        int bytes = utf8(s, len, &c);
        if (bytes <= 0)
            return -EILSEQ;
        decompose(buf, &n, c);
        s += bytes;
        len -= bytes;
    }
    for (unsigned i = 0; i < n; i++) {
        uint32_t c = buf[i], cc = props(c) >> 8;
        if (used && (!prev || prev < cc)) {
            uint32_t joined = compose(buf[starter], c);
            if (joined) {
                buf[starter] = joined;
                continue;
            }
        }
        if (!cc)
            starter = used;
        prev = cc;
        buf[used++] = c;
    }
    return used;
}

static unsigned kind(uint32_t c)
{
    return props(c) & 255;
}

/* Match the alternatives in tokenizer.json in order. Keep the final space
 * before a word available for its leading-space token. */
static unsigned piece(const uint32_t *s, unsigned n)
{
    unsigned i = 0;
    if (s[0] == '\'' && n > 1) {
        uint32_t c = s[1] | 32;
        if (c < 128 && strchr("stdm", c))
            return 2;
        if (n > 2 && (((c == 'r' || c == 'v') && (s[2] | 32) == 'e') ||
                      (c == 'l' && (s[2] | 32) == 'l')))
            return 3;
    }
    if (kind(s[0]) == NUMBER)
        return 1;
    if (kind(s[0]) != LETTER && s[0] != '\r' && s[0] != '\n' &&
        n > 1 && kind(s[1]) == LETTER)
        i++;
    while (i < n && kind(s[i]) == LETTER)
        i++;
    if (i)
        return i;
    if (s[0] == ' ' && n > 1 && !kind(s[1]))
        i++;
    while (i < n && !kind(s[i]))
        i++;
    if (i) {
        while (i < n && (s[i] == '\r' || s[i] == '\n'))
            i++;
        return i;
    }
    unsigned nl = 0;
    while (i < n && kind(s[i]) == SPACE) {
        if (s[i] == '\r' || s[i] == '\n')
            nl = i + 1;
        i++;
    }
    return nl ? nl : i < n && i > 1 ? i - 1 : i;
}

static uint32_t ranks[1 << 19];

static uint32_t *pair_slot(uint32_t a, uint32_t b)
{
    unsigned h = (a * 2654435761u + b * 2246822519u) >> 13;
    while (ranks[h]) {
        unsigned i = (ranks[h] - 256) * 2;
        if (pairs[i] == a && pairs[i + 1] == b)
            break;
        h = (h + 1) % COUNT(ranks);
    }
    return ranks + h;
}

static unsigned bpe(const uint32_t *s, unsigned len, uint32_t *ids)
{
    unsigned n = 0;
    for (unsigned i = 0; i < len; ++i) {
        uint32_t c = s[i];
        if (c < 128) {
            ids[n++] = byte_id[c];
            continue;
        }
        unsigned extra = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
        unsigned lead = extra == 1 ? 0xc0 : extra == 2 ? 0xe0 : 0xf0;
        ids[n++] = byte_id[lead | (c >> (6 * extra))];
        while (extra)
            ids[n++] = byte_id[128 | ((c >> (6 * --extra)) & 63)];
    }
    for (;;) {
        uint32_t best = UINT32_MAX;
        unsigned at = 0;
        for (unsigned i = 1; i < n; ++i) {
            uint32_t rank = *pair_slot(ids[i - 1], ids[i]);
            if (rank && rank < best) {
                best = rank;
                at = i;
            }
        }
        if (!at)
            return n;
        ids[at - 1] = best;
        memmove(ids + at, ids + at + 1, (n - at - 1) * sizeof(*ids));
        n--;
    }
}

int qwen_encode(const char *line, uint32_t *tokens, size_t capacity)
{
    static int initialized;
    uint32_t chars[MAX_CHARS], ids[MAX_CHARS * 4];
    int count = normalize((const unsigned char *)line, chars);
    if (count < 0)
        return count;
    if (!initialized) {
        for (unsigned i = 0; i < COUNT(pairs); i += 2)
            *pair_slot(pairs[i], pairs[i + 1]) = 256 + i / 2;
        initialized = 1;
    }
    unsigned used = 0;
    for (int start = 0; start < count;) {
        unsigned len = piece(chars + start, count - start);
        unsigned n = bpe(chars + start, len, ids);
        if (used + n > capacity)
            return -E2BIG;
        memcpy(tokens + used, ids, n * sizeof(*ids));
        used += n;
        start += len;
    }
    return used;
}

int qwen_print_token(struct qwen_output *out, uint32_t id)
{
    if (id >= QWEN_EOT)
        return -ERANGE;
    if (id >= 256) {
        unsigned i = (id - 256) * 2;
        int rc = qwen_print_token(out, pairs[i]);
        return rc ? rc : qwen_print_token(out, pairs[i + 1]);
    }
    out->bytes[out->len++] = id_byte[id];
    while (out->len) {
        uint32_t c;
        int bytes = utf8(out->bytes, out->len, &c);
        if (!bytes)
            break;
        if (bytes < 0) {
            fputs("\xef\xbf\xbd", stdout);
            bytes = 1;
        } else if (c == '\n' || c == '\t' || (c >= 32 && (c < 127 || c > 159))) {
            fwrite(out->bytes, 1, bytes, stdout);
        }
        out->len -= bytes;
        memmove(out->bytes, out->bytes + bytes, out->len);
    }
    return 0;
}
