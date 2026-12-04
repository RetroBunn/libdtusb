/* Text for the DECtalk USB, as the NVDA add-on prepares it
 * (nvda/addon/synthDrivers/dtusbemu.py, _encodeText). */
#include "text.h"
#include <windows.h>
#include <cwctype>

namespace dtusb_sapi {

static const struct {
    wchar_t from;
    const char *to;
} SUBSTITUTES[] = {
    {0x2018, "'"}, {0x2019, "'"}, {0x201A, "'"}, {0x201B, "'"}, {0x2032, "'"},
    {0x201C, "\""}, {0x201D, "\""}, {0x201E, "\""}, {0x2033, "\""},
    {0x2010, "-"}, {0x2011, "-"}, {0x2012, "-"}, {0x2013, "-"}, {0x2014, "-"}, {0x2015, "-"}, {0x2212, "-"},
    {0x2026, "..."},
};

/* One Latin-1 character, or none, for a character below 0x100. */
static void put_latin1(std::string &out, unsigned c, bool commands) {
    if (c < 0x20 || c == 0xA0) out += ' ';
    else if (c >= 0x7F && c < 0xA0) return;
    else if ((c == '[' || c == ']') && !commands) out += ' ';
    else out += (char)(unsigned char)c;
}

static void put(std::string &out, const wchar_t *p, size_t n, bool commands) {
    unsigned c = p[0];
    if (n == 1 && c < 0x100) { put_latin1(out, c, commands); return; }
    if (n == 1) {
        for (const auto &s : SUBSTITUTES)
            if (s.from == c) { out += s.to; return; }
    }
    /* Decomposed, an accented letter outside Latin-1 is often a Latin-1
     * letter and its accents: keep the letter. */
    wchar_t buf[32];
    int m = NormalizeString(NormalizationKD, p, (int)n, buf, 32);
    size_t before = out.size();
    for (int i = 0; i < m; i++)
        if (buf[i] < 0x100) put_latin1(out, buf[i], commands);
    if (out.size() == before) out += ' ';
}

std::string dectalk_text(const std::wstring &text, size_t from, size_t to, bool commands,
                         const std::vector<Insert> &inserts) {
    std::string out;
    if (to > text.size()) to = text.size();
    size_t k = 0;
    while (k < inserts.size() && inserts[k].pos < from) k++;
    for (size_t i = from; i < to;) {
        for (; k < inserts.size() && inserts[k].pos <= i; k++) out += inserts[k].command;
        size_t n = (IS_HIGH_SURROGATE(text[i]) && i + 1 < to && IS_LOW_SURROGATE(text[i + 1])) ? 2 : 1;
        put(out, text.c_str() + i, n, commands);
        i += n;
    }
    /* one at `to` belongs to the piece after, unless this is the end */
    for (; k < inserts.size() && (inserts[k].pos < to || to == text.size()); k++) out += inserts[k].command;
    return out;
}

static bool wordy(wchar_t c) { return iswalnum(c) != 0; }

std::vector<Span> word_spans(const std::wstring &text, size_t from, size_t to) {
    std::vector<Span> words;
    if (to > text.size()) to = text.size();
    for (size_t i = from; i < to;) {
        while (i < to && iswspace(text[i])) i++;
        size_t start = i;
        while (i < to && !iswspace(text[i])) i++;
        size_t a = start, b = i;
        while (a < b && !wordy(text[a])) a++;
        while (b > a && !wordy(text[b - 1])) b--;
        if (a < b) words.push_back({a, b - a, start});
    }
    return words;
}
}
