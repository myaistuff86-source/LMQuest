// LMQuest: the game's messages name the GameCube controller's buttons; here they name the Quest controllers'.
#pragma once
#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>

namespace recomp::questtext {

// The words in place of the GameCube's names, as LMQuest's controls have them (quest_xr.cpp). A, B, X and Y are
// the same letters on both. A name may be broken over two lines ("R\nButton"); the break is kept.
inline std::atomic<bool> gLefty{false};  // the vacuum is in the left hand: its trigger too
inline std::string forQuest(const std::string& in) {
    const bool lefty = gLefty;
    const char* const vac = lefty ? "Left" : "Right";
    const char* const blow = lefty ? "Right" : "Left";
    struct Name { const char *one, *two; const char *a, *b; };  // "one two" -> "a b"
    const Name kNames[] = {
        {"R", "Button", vac, "Trigger"},   {"L", "Button", blow, "Trigger"},
        {"R", "Trigger", vac, "Trigger"},  {"L", "Trigger", blow, "Trigger"},
        {"Z", "Button", "Right Stick", "Click"}, {"Control", "Stick", "Left", "Stick"},
        {"C", "Stick", "Right", "Stick"},      {"START/PAUSE", "", "Left Menu Button", ""},
    };
    const auto isLetter = [](unsigned char c) { return std::isalnum(c) != 0 || c >= 0x80; };
    const auto same = [](const std::string& s, size_t at, const char* w) {
        size_t n = 0;
        for (; w[n]; n++)
            if (at + n >= s.size() || std::tolower((unsigned char)s[at + n]) != std::tolower((unsigned char)w[n])) return size_t(0);
        return n;
    };
    std::string out;
    size_t i = 0;
    bool afterCode = false;  // straight after a colour code
    while (i < in.size()) {
        if (in[i] == 0x1B) {  // ESC + two letters [+ "[...]"]
            size_t n = std::min<size_t>(3, in.size() - i);
            if (i + 3 < in.size() && in[i + 3] == '[') {
                const size_t close = in.find(']', i + 3);
                n = (close == in.npos ? in.size() : close + 1) - i;
            }
            out.append(in, i, n);
            i += n;
            afterCode = true;
            continue;
        }
        const bool start = i == 0 || afterCode || !isLetter((unsigned char)in[i - 1]);
        bool done = false;
        for (const Name& k : kNames) {
            if (!start) break;
            const size_t n = same(in, i, k.one);
            if (!n) continue;
            if (!k.two[0]) {
                out += k.a;
                i += n;
                done = true;
                break;
            }
            // one white-space character (a space, a line break) between the two words
            const size_t gap = i + n;
            if (gap >= in.size() || (in[gap] != ' ' && in[gap] != '\n')) continue;
            const size_t m = same(in, gap + 1, k.two);
            if (!m) continue;
            const bool caps = std::isupper((unsigned char)in[gap + 2]) != 0;  // "BUTTON"
            const auto put = [&](const char* w) {
                for (; *w; w++) out += caps ? char(std::toupper((unsigned char)*w)) : *w;
            };
            put(k.a);
            out += in[gap];
            put(k.b);
            i = gap + 1 + m;
            done = true;
            break;
        }
        if (!done && afterCode && (in[i] == 'R' || in[i] == 'L' || in[i] == 'Z') && i + 1 < in.size() && in[i + 1] == 0x1B) {
            out += in[i] == 'Z' ? std::string("Right Stick Click") : std::string(in[i] == 'R' ? vac : blow) + " Trigger";  // a coloured letter alone
            i++;
            done = true;
        }
        afterCode = false;
        if (!done) out += in[i++];
    }
    return out;
}

}  // namespace recomp::questtext
