#ifndef BOARD_SYNC_H
#define BOARD_SYNC_H

#include <cstdint>

// The link with the web console: one request to the server, always waiting for a command. It
// brings the state of the board and the user's data there, and the commands of the panel here.
void StartBoardSync();
// How many times the server has answered since the start: if it grows, the server is there
uint32_t SyncAnswers();

#endif  // BOARD_SYNC_H
