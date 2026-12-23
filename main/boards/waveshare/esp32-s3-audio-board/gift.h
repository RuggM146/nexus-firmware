#ifndef GIFT_H
#define GIFT_H

#include "board_doc.h"

// The board as a present. The panel asks for it: everything about the owner is erased and the board
// sleeps until it is switched on again; then it welcomes who has received it.
//
// NVS nexus/gift: 0 = nothing to do; 1 = the first starts of a present; 2, 3 = to be erased at the next
// boot, 3 with the Wi-Fi networks. Erased at boot, when nothing else runs yet and could write something
// again; if the power goes meanwhile, it starts again from the beginning.

// The command of the panel. It is carried out only once the server has the answer, see GiftConfirmed
Result PrepareGift(bool wifi);
// The answers to the commands have reached the server. Restarts the board if one was PrepareGift
void GiftConfirmed();
// At boot, with the document loaded and before anything reads the settings. True = erased just now, for
// the box: the board must go to sleep and stay so
bool EraseForGift();
// At boot, last: the welcome, if this is one of the first starts
void StartGift();
// Something has been remembered: Nexus knows who it belongs to
void EndGift();

#endif  // GIFT_H
