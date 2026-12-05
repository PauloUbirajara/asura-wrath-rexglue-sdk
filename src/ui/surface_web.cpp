/**
 * @file        rex/ui/surface_web.cpp
 * @brief       Browser <canvas> surface
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <emscripten/html5.h>

#include <rex/ui/surface_web.h>

namespace rex {
namespace ui {

bool HtmlCanvasSurface::GetSizeImpl(uint32_t& width_out, uint32_t& height_out) const {
  // The drawing-buffer size (canvas.width/height), in physical pixels.
  int width = 0, height = 0;
  if (emscripten_get_canvas_element_size(selector_.c_str(), &width, &height) != EMSCRIPTEN_RESULT_SUCCESS ||
      width <= 0 || height <= 0) {
    return false;
  }
  width_out = uint32_t(width);
  height_out = uint32_t(height);
  return true;
}

}  // namespace ui
}  // namespace rex
