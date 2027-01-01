// LogText.h
// Text from a request, made safe for a log that has one entry per line.
#pragma once

#include <algorithm>
#include <string>

namespace NMC::Server {

    // The text with a space in place of every control character, line breaks
    // included, so it stays on the line it is written to. A space and not an
    // escape such as \n: words stay apart, and a filter that looks for the
    // start of a word in the log still finds it.
    inline std::string onOneLine(std::string text) {
        std::replace_if(text.begin(), text.end(),
                        [](unsigned char c) { return c < 0x20 || c == 0x7f; }, ' ');
        return text;
    }

} // namespace NMC::Server
