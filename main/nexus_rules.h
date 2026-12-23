#ifndef NEXUS_RULES_H
#define NEXUS_RULES_H

#include <algorithm>
#include <string>

// No ESP-IDF in here: the tests of the board run it on a computer.

// The volume the user asks for: a level (-1 = not said) or a change (0 = not said). -1 = not clear,
// neither of them or both.
inline int WantedVolume(int now, int level, int change) {
    if ((level < 0) == (change == 0)) {
        return -1;
    }
    return std::clamp(change != 0 ? now + change : level, 0, 100);
}

// Whether the address that the server gives as its own is another one, to be tried. Only https: the
// board shows its key there
inline bool IsNewServer(const std::string& address, const std::string& in_use) {
    return address.starts_with("https://") && address != in_use;
}

#endif  // NEXUS_RULES_H
