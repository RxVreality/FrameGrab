#include "font.h"

#include <cairo-ft.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <string>

#include "app.h"

namespace ui {

cairo_font_face_t* font(bool bold) {
  static FT_Library lib = nullptr;
  static cairo_font_face_t* faces[2] = {nullptr, nullptr};
  cairo_font_face_t*& f = faces[bold ? 1 : 0];
  if (f) return f;
  if (!lib && FT_Init_FreeType(&lib) != 0) lib = nullptr;
  std::string path = app::exeDir() + "/fonts/" + (bold ? "Barlow-SemiBold.ttf" : "Barlow-Regular.ttf");
  FT_Face face = nullptr;
  if (lib && FT_New_Face(lib, path.c_str(), 0, &face) == 0) {
    f = cairo_ft_font_face_create_for_ft_face(face, 0);
  } else {
    app::logf("font: %s not found, using cairo's own", path.c_str());
    f = cairo_toy_font_face_create("sans", CAIRO_FONT_SLANT_NORMAL,
                                   bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
  }
  return f;
}

}  // namespace ui
