// Settings as plain "key = value" lines, so a person can read and fix the file by hand.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "screen.h"

namespace screen {

void Settings::clamp() {
  auto lim = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
  distance = lim(distance, 0.6f, 8.0f);
  width = lim(width, 0.4f, 12.0f);
  height = lim(height, -2.0f, 2.0f);
  if (lights < 0 || lights > 2) lights = 0;
  if (smooth < 0 || smooth > 2) smooth = 0;
}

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
    if (k == "distance") distance = strtof(v.c_str(), nullptr);
    else if (k == "width") width = strtof(v.c_str(), nullptr);
    else if (k == "height") height = strtof(v.c_str(), nullptr);
    else if (k == "curved") curved = v == "1" || v == "yes" || v == "true";
    else if (k == "lights") lights = atoi(v.c_str());
    else if (k == "device") device = v;
    else if (k == "mode") mode = v;
    else if (k == "smooth") smooth = v == "on" ? 1 : (v == "low delay" || v == "quick" ? 2 : 0);
    else if (k == "test_picture") testPicture = v == "1" || v == "yes" || v == "true";
  }
  clamp();
  return true;
}

bool Settings::save(const std::string& path) const {
  std::string tmp = path + ".new";
  {
    std::ofstream f(tmp);
    if (!f) return false;
    f << "# FrameGrab settings. Sizes are in metres.\n";
    f << "distance = " << distance << "\n";
    f << "width = " << width << "\n";
    f << "height = " << height << "\n";
    f << "curved = " << (curved ? "yes" : "no") << "\n";
    f << "lights = " << lights << "\n";
    f << "device = " << device << "\n";
    f << "mode = " << mode << "\n";
    f << "smooth = " << (smooth == 1 ? "on" : (smooth == 2 ? "low delay" : "off")) << "\n";
    f << "test_picture = " << (testPicture ? "yes" : "no") << "\n";
    if (!f) return false;
  }
  return std::rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace screen
