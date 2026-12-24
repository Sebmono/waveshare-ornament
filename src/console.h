#pragma once
#include <Arduino.h>

// A small command line on the USB serial port, for setting the ornament up without removing
// the SD card. Type `help` for the commands.
namespace console {

// Reads pending serial input and runs any completed command. Call from loop().
void poll();

// Implemented by the application.
void onConfigChanged(); // config.json was rewritten; reload it
void printAppStatus();  // clip count and what is playing
void remountCard();     // unmount the card and mount it again

} // namespace console
