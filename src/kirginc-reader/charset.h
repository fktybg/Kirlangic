#ifndef KR_CHARSET_H
#define KR_CHARSET_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    KR_CS_AUTO      = 0,
    KR_CS_UTF8      = 1,
    KR_CS_WIN1254   = 2,
    KR_CS_ISO8859_9 = 3
} kr_charset;

/* Windows-1254 (0x80..0x9F) — 64 bayt .rodata */
static const uint16_t kr_win1254_80_9f[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x008E, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x009E, 0x0178
};

static inline uint32_t kr_tr_byte_to_cp(uint8_t b, int strict_iso8859_9) {
    if (b < 0x80u) {
        return (uint32_t)b;
    }
    if (b < 0xA0u) {
        return strict_iso8859_9 ? (uint32_t)b : (uint32_t)kr_win1254_80_9f[b - 0x80u];
    }
    switch (b) {
        case 0xD0u: return 0x011Eu; /* Ğ */
        case 0xDDu: return 0x0130u; /* İ */
        case 0xDEu: return 0x015Eu; /* Ş */
        case 0xF0u: return 0x011Fu; /* ğ */
        case 0xFDu: return 0x0131u; /* ı */
        case 0xFEu: return 0x015Fu; /* ş */
        default:    return (uint32_t)b;
    }
}

static inline int kr_utf8_encode(uint32_t cp, uint8_t out[4]) {
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        cp = 0xFFFDu;
    }
    if (cp < 0x80u) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (uint8_t)(0xF0u | (cp >> 18));
    out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 4;
}

static inline size_t kr_utf8_next(const uint8_t *s, size_t len, size_t pos, uint32_t *out_cp) {
    if (pos >= len) {
        *out_cp = 0;
        return 0;
    }
    uint8_t c = s[pos];
    if (c < 0x80u) {
        *out_cp = c;
        return 1;
    }
    if ((c & 0xE0u) == 0xC0u && pos + 1 < len && (s[pos + 1] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(s[pos + 1] & 0x3Fu);
        if (cp >= 0x80u) {
            *out_cp = cp;
            return 2;
        }
    } else if ((c & 0xF0u) == 0xE0u && pos + 2 < len &&
        (s[pos + 1] & 0xC0u) == 0x80u && (s[pos + 2] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(c & 0x0Fu) << 12) |
        ((uint32_t)(s[pos + 1] & 0x3Fu) << 6) |
        (uint32_t)(s[pos + 2] & 0x3Fu);
    if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
        *out_cp = cp;
        return 3;
    }
        } else if ((c & 0xF8u) == 0xF0u && pos + 3 < len &&
            (s[pos + 1] & 0xC0u) == 0x80u && (s[pos + 2] & 0xC0u) == 0x80u &&
            (s[pos + 3] & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(c & 0x07u) << 18) |
            ((uint32_t)(s[pos + 1] & 0x3Fu) << 12) |
            ((uint32_t)(s[pos + 2] & 0x3Fu) << 6) |
            (uint32_t)(s[pos + 3] & 0x3Fu);
        if (cp >= 0x10000u && cp <= 0x10FFFFu) {
            *out_cp = cp;
            return 4;
        }
            }
            *out_cp = 0xFFFDu;
            return 1;
}

static inline int kr_cp_width(uint32_t cp) {
    if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u)) {
        return 0;
    }
    /* Birleştirici aksanlar ve sıfır genişlikli imler */
    if ((cp >= 0x0300u && cp <= 0x036Fu) ||
        (cp >= 0x200Bu && cp <= 0x200Fu) ||
        cp == 0x00ADu || cp == 0xFEFFu) {
        return 0;
        }
        /* Geniş CJK / tam genişlikli bloklar */
        if ((cp >= 0x1100u && cp <= 0x115Fu) ||
            (cp >= 0x2E80u && cp <= 0xA4CFu) ||
            (cp >= 0xAC00u && cp <= 0xD7A3u) ||
            (cp >= 0xF900u && cp <= 0xFAFFu) ||
            (cp >= 0xFE10u && cp <= 0xFE6Fu) ||
            (cp >= 0xFF00u && cp <= 0xFF60u) ||
            (cp >= 0x1F300u && cp <= 0x1F9FFu)) {
            return 2;
            }
            return 1;
}

static inline int kr_ascii_tolower(int c) {
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static inline int kr_ascii_ieq(const char *a, size_t alen, const char *b) {
    size_t i = 0;
    while (i < alen && b[i] != '\0') {
        if (kr_ascii_tolower((unsigned char)a[i]) != kr_ascii_tolower((unsigned char)b[i])) {
            return 0;
        }
        i++;
    }
    return (i == alen && b[i] == '\0');
}

static inline kr_charset kr_parse_charset_name(const char *name, size_t len) {
    while (len > 0 && (name[0] == ' ' || name[0] == '\t' || name[0] == '"' || name[0] == '\'')) {
        name++;
        len--;
    }
    while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '\t' ||
        name[len - 1] == '"' || name[len - 1] == '\'' || name[len - 1] == ';')) {
        len--;
        }
        if (kr_ascii_ieq(name, len, "utf-8") || kr_ascii_ieq(name, len, "utf8")) {
            return KR_CS_UTF8;
        }
        if (kr_ascii_ieq(name, len, "windows-1254") || kr_ascii_ieq(name, len, "cp1254") ||
            kr_ascii_ieq(name, len, "win1254") || kr_ascii_ieq(name, len, "turkish")) {
            return KR_CS_WIN1254;
            }
            if (kr_ascii_ieq(name, len, "iso-8859-9") || kr_ascii_ieq(name, len, "iso8859-9") ||
                kr_ascii_ieq(name, len, "latin5") || kr_ascii_ieq(name, len, "latin-5")) {
                return KR_CS_ISO8859_9;
                }
                return KR_CS_AUTO;
}

static inline const char *kr_charset_label(kr_charset cs) {
    switch (cs) {
        case KR_CS_WIN1254:   return "Win-1254";
        case KR_CS_ISO8859_9: return "ISO-8859-9";
        default:              return "UTF-8";
    }
}


/* Latin/Turkce minimal NFC birlestirme tablosu (63 giris x 4 bayt = 252 bayt) */
typedef struct {
    uint8_t  base;
    uint8_t  comb_off; /* comb - 0x0300 */
    uint16_t composed;
} kr_nfc_pair;

static const kr_nfc_pair kr_tr_nfc_table[63] = {
    /* U+0300 grave */
    {'A',0x00,0x00C0},{'a',0x00,0x00E0},{'E',0x00,0x00C8},{'e',0x00,0x00E8},
    {'I',0x00,0x00CC},{'i',0x00,0x00EC},{'O',0x00,0x00D2},{'o',0x00,0x00F2},
    {'U',0x00,0x00D9},{'u',0x00,0x00F9},
    /* U+0301 acute */
    {'A',0x01,0x00C1},{'a',0x01,0x00E1},{'E',0x01,0x00C9},{'e',0x01,0x00E9},
    {'I',0x01,0x00CD},{'i',0x01,0x00ED},{'O',0x01,0x00D3},{'o',0x01,0x00F3},
    {'U',0x01,0x00DA},{'u',0x01,0x00FA},{'Y',0x01,0x00DD},{'y',0x01,0x00FD},
    /* U+0302 circumflex */
    {'A',0x02,0x00C2},{'a',0x02,0x00E2},{'E',0x02,0x00CA},{'e',0x02,0x00EA},
    {'I',0x02,0x00CE},{'i',0x02,0x00EE},{'O',0x02,0x00D4},{'o',0x02,0x00F4},
    {'U',0x02,0x00DB},{'u',0x02,0x00FB},
    /* U+0303 tilde */
    {'A',0x03,0x00C3},{'a',0x03,0x00E3},{'N',0x03,0x00D1},{'n',0x03,0x00F1},
    {'O',0x03,0x00D5},{'o',0x03,0x00F5},
    /* U+0306 breve (Turkce G/g) */
    {'G',0x06,0x011E},{'g',0x06,0x011F},
    /* U+0307 dot above (Turkce I -> İ) */
    {'I',0x07,0x0130},
    /* U+0308 diaeresis (Turkce O/o/U/u + Latin-1) */
    {'A',0x08,0x00C4},{'a',0x08,0x00E4},{'E',0x08,0x00CB},{'e',0x08,0x00EB},
    {'I',0x08,0x00CF},{'i',0x08,0x00EF},{'O',0x08,0x00D6},{'o',0x08,0x00F6},
    {'U',0x08,0x00DC},{'u',0x08,0x00FC},{'Y',0x08,0x0178},{'y',0x08,0x00FF},
    /* U+030A ring above */
    {'A',0x0A,0x00C5},{'a',0x0A,0x00E5},
    /* U+030C caron */
    {'S',0x0C,0x0160},{'s',0x0C,0x0161},{'Z',0x0C,0x017D},{'z',0x0C,0x017E},
    /* U+0327 cedilla (Turkce C/c/S/s) */
    {'C',0x27,0x00C7},{'c',0x27,0x00E7},{'S',0x27,0x015E},{'s',0x27,0x015F}
};

static inline uint32_t kr_nfc_compose_latin_tr(uint32_t base, uint32_t comb) {
    if (base >= 0x80u || comb < 0x0300u || comb > 0x0327u) {
        return 0u;
    }
    uint8_t b = (uint8_t)base;
    uint8_t off = (uint8_t)(comb - 0x0300u);
    for (size_t i = 0; i < sizeof(kr_tr_nfc_table) / sizeof(kr_tr_nfc_table[0]); i++) {
        if (kr_tr_nfc_table[i].base == b && kr_tr_nfc_table[i].comb_off == off) {
            return (uint32_t)kr_tr_nfc_table[i].composed;
        }
    }
    return 0u;
}

static inline int kr_nfc_normalize_utf8(
    const uint8_t *in, size_t in_len,
    uint8_t *out, size_t out_cap,
    size_t *out_len, size_t *out_unresolved
) {
    size_t ip = 0, op = 0, prev_op = 0, unres = 0;
    uint32_t prev_cp = 0u;
    uint8_t tmp[4];

    while (ip < in_len) {
        uint32_t cp = 0u;
        size_t adv = kr_utf8_next(in, in_len, ip, &cp);
        if (adv == 0u) break;
        ip += adv;

        if (prev_cp != 0u && cp >= 0x0300u && cp <= 0x036Fu) {
            uint32_t comp = kr_nfc_compose_latin_tr(prev_cp, cp);
            if (comp != 0u) {
                int el = kr_utf8_encode(comp, tmp);
                if (prev_op + (size_t)el > out_cap) return -1;
                memcpy(out + prev_op, tmp, (size_t)el);
                op = prev_op + (size_t)el;
                prev_cp = 0u;
                continue;
            }
            unres++;
            prev_cp = 0u;
        } else if (cp >= 0x0300u && cp <= 0x036Fu) {
            unres++;
            prev_cp = 0u;
        } else {
            prev_cp = (cp < 0x80u) ? cp : 0u;
        }

        int el = kr_utf8_encode(cp, tmp);
        if (op + (size_t)el > out_cap) return -1;
        prev_op = op;
        memcpy(out + op, tmp, (size_t)el);
        op += (size_t)el;
    }

    if (op < out_cap) out[op] = '\0';
    if (out_len) *out_len = op;
    if (out_unresolved) *out_unresolved = unres;
    return 0;
}

#endif /* KR_CHARSET_H */
