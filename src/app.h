// Names, folders and the log. Everything that says what this program is called lives here.
#pragma once
#include <cstdarg>
#include <string>

namespace app {

constexpr const char* kName = "FrameGrab";
constexpr const char* kKey = "framegrab";  // overlay keys, file names, the data folder
constexpr const char* kVersion = FRAMEGRAB_VERSION;
// The separator in status lines, a middle dot with spaces. Kept here so other files needn't spell the character.
constexpr const char* kDot = "  \u00b7  ";

// The folder the program is in (fonts and the action manifest are next to it).
std::string exeDir();
// ~/.local/share/FrameGrab, created on first use. Goes by $HOME, not XDG_DATA_HOME, so every way of starting the
// program finds the same settings.
std::string dataDir();

// One line to the log file and stderr, with the time.
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void setLogFile(const std::string& path);

double nowSeconds();  // steady clock, for timing

}  // namespace app
