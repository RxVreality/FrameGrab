// What FrameGrab remembers between runs. Where the screen is, how big and how curved, is the Frame's business now:
// FrameGrab is one ordinary window, and the Frame's own window controls (theater mode, distance, curvature) move it.
#pragma once
#include <string>
#include <utility>
#include <vector>

namespace screen {

struct Settings {
  std::string device;  // the card picked last time (its name), so it's picked again
  std::string mode;    // the Picture choice for it (Mode::key), empty for the best one
  bool testPicture = false;
  bool sound = true;
  int sharpen = 2;  // 0 Off .. 3 Strong (fx::sharpenFor); 2 = Medium, fx::kSharpenDefault
  int smooth = 0;  // smooth motion: 0 off, 1 on, 2 on with low delay (guesses ahead instead of waiting)
  // Lines this version doesn't know (another build's settings, a newer version's), written back as they were, so
  // trying one build never wipes another's choices.
  std::vector<std::pair<std::string, std::string>> others;

  bool load(const std::string& path);
  bool save(const std::string& path) const;
};

}  // namespace screen
