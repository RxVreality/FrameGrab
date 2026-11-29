// Settings as plain "key = value" lines, so a person can read and fix the file by hand. Keys from older versions
// (distance, width, curved, lights...) are ignored.
#include <cstdio>
#include <cstdlib>
#include <fstream>

#include "screen.h"
#include "sharpen.h"

namespace screen {

namespace {
bool yes(const std::string& v) { return v == "1" || v == "yes" || v == "true" || v == "on"; }
// Dropped rather than kept: the overlay version's screen keys (the Frame places the window now), and test_picture,
// which once kept FrameGrab on its test picture with a card plugged in (the test picture isn't offered any more).
bool retired(const std::string& k) {
  return k == "distance" || k == "width" || k == "height" || k == "curved" || k == "lights" || k == "test_picture";
}
}  // namespace

bool Settings::load(const std::string& path) {
  std::ifstream f(path);
  if (!f) return false;
  std::string line;
  while (std::getline(f, line)) {
    size_t eq = line.find('=');
    if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
    auto trim = [](std::string s) {
      size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
      return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
    if (k == "device") device = v;
    else if (k == "mode") mode = v;
    else if (k == "sound") sound = yes(v);
    else if (k == "sharpen") sharpen = fx::sharpenFromKey(v.c_str());
    else if (k == "smooth") smooth = v == "on" ? 1 : (v == "low delay" ? 2 : 0);
    else if (!retired(k) && !k.empty()) {
      bool seen = false;
      for (auto& o : others)
        if (o.first == k) o.second = v, seen = true;
      if (!seen) others.emplace_back(k, v);
    }
  }
  if (sharpen < 0 || sharpen >= fx::kSharpenLevels) sharpen = fx::kSharpenDefault;
  return true;
}

bool Settings::save(const std::string& path) const {
  std::string tmp = path + ".new";
  {
    std::ofstream f(tmp);
    if (!f) return false;
    f << "# FrameGrab settings.\n";
    f << "device = " << device << "\n";
    f << "mode = " << mode << "\n";
    f << "sound = " << (sound ? "on" : "off") << "\n";
    f << "sharpen = " << fx::sharpenKey(sharpen) << "\n";
    f << "smooth = " << (smooth == 1 ? "on" : (smooth == 2 ? "low delay" : "off")) << "\n";
    for (const auto& o : others) f << o.first << " = " << o.second << "\n";
    if (!f) return false;
  }
  return std::rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace screen
