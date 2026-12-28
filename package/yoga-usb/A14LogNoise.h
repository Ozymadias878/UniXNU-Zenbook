// Lines that say nothing about a fault and came hundreds of times in every log of the laptop. The saved log holds 2 MB, the first and
// the last megabyte of a start: in a14-usb-54 that was full after 15 minutes, and 20 seconds in the middle were lost, a test's result
// with them. YogaBootLog.cpp leaves these lines out of the saved log. The kernel's own message buffer keeps them.
#pragma once

namespace a14 {

inline bool logNoise(const char *text, int size)
{
    if (!text || size < 8 || text[size - 1] != '\n') return false;      // whole lines only
    auto starts = [&](const char *word) {
        int i = 0;
        for (; word[i]; ++i) if (i >= size || text[i] != word[i]) return false;
        return true;
    };
    auto has = [&](const char *word) {
        for (int at = 0; at < size; ++at) {
            int i = 0;
            while (word[i] && at + i < size && text[at + i] == word[i]) ++i;
            if (!word[i]) return true;
        }
        return false;
    };
    for (int i = 0; i + 1 < size; ++i) if (text[i] == '\n') return false;      // more than one line: keep all of it
    if (starts("exit: pid ")) return has(" status 0\n");                        // a program that ended as it should
    if (starts("NMV2ERR ")) return has(": target ") || has(": iosurface_xr10_compat ");
    if (starts("_process_matches_constraint: error: Requirement not satisfied")) return true;
    if (starts("apfs_is_valid_class:")) return has("not content protected");
    return has(" triggered unnest of range 0x");
}

}  // namespace a14
