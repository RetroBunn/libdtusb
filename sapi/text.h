/* Text for the DECtalk USB: what a SAPI application asks to have spoken,
 * as the unit's serial protocol takes it. */
#pragma once
#include <string>
#include <vector>

namespace dtusb_sapi {
/* An inline command (e.g. "[:index mark 5]") placed before the character
 * at `pos` of the text. */
struct Insert {
    size_t pos;
    std::string command;
};

/* text[from, to) as the unit reads it, with `inserts` (in order of pos;
 * one at `to` goes with the piece after, unless `to` is the end)
 * placed among it. The unit reads Latin-1: other characters become their
 * nearest Latin-1 form, or a space. Control characters would be commands
 * (Ctrl-C stops speech, Ctrl-A starts an extended command), so they become
 * spaces; "[" starts a [:command] or phonemes, so "[" and "]" become spaces
 * too, unless `commands` (the AcceptCommands setting) lets them through. */
std::string dectalk_text(const std::wstring &text, size_t from, size_t to, bool commands,
                         const std::vector<Insert> &inserts);

/* A word of the text: where it starts and how long it is, without the
 * punctuation around it, and where its token (the word with that
 * punctuation) starts, which is where a mark for it goes, so that a command
 * never splits a token. Tokens with no letter or digit are not words. */
struct Span {
    size_t pos, len, token;
};
std::vector<Span> word_spans(const std::wstring &text, size_t from, size_t to);
}
