#ifndef BOARD_SYNC_H
#define BOARD_SYNC_H

// The link with the web console: one request to the server, always waiting for a command. It
// brings the state of the board and the user's data there, and the commands of the panel here.
void StartBoardSync();

#endif  // BOARD_SYNC_H
