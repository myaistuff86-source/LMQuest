#pragma once
#include "setup/disc.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>

// Makes the game code (module.so) on the headset from the player's own disc, as the PC does: main.dol -> C++ -> machine code.
bool questCanConvert();  // the compiler is in the app
std::string questConvertKey(const setup::Disc& disc);
// Works in `dir` (the app's private folder) and leaves dir/made.so and dir/made.key there. Broken off, it goes on where it was.
bool questConvert(const setup::Disc& disc, const std::filesystem::path& dir, const std::function<void(const std::string&, float)>& report, const std::atomic<bool>& stop,
                  std::string& error);
