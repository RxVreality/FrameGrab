// The font for everything drawn here. SteamOS on the Frame has almost no fonts, so Barlow ships next to the program.
#pragma once
#include <cairo.h>

namespace ui {

// Barlow SemiBold (bold) or Regular from <program folder>/fonts; cairo's own "sans" if those can't be read.
cairo_font_face_t* font(bool bold);

}  // namespace ui
