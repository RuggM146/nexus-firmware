#ifndef BOARD_KEY_H
#define BOARD_KEY_H

#include <string>

// Nexus: the secret that tells the server that this is the user's board, sent as X-Nexus-Key.
// Made at the first use, kept in NVS, never logged. Empty for an address that would carry it in
// clear over the Internet.
std::string BoardKeyFor(const std::string& url);

#endif  // BOARD_KEY_H
