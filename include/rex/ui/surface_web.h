#pragma once
/**
 * @file        rex/ui/surface_web.h
 * @brief       Browser <canvas> surface (WebGPU presents to it)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <string>

#include <rex/ui/surface.h>

namespace rex {
namespace ui {

// The canvas SDL's Emscripten video driver draws into, named by its CSS
// selector (SDL_PROP_WINDOW_EMSCRIPTEN_CANVAS_ID_STRING, "#canvas" by default).
class HtmlCanvasSurface final : public Surface {
 public:
  explicit HtmlCanvasSurface(std::string selector) : selector_(std::move(selector)) {}

  TypeIndex GetType() const override { return kTypeIndex_HtmlCanvas; }
  const std::string& selector() const { return selector_; }

 protected:
  bool GetSizeImpl(uint32_t& width_out, uint32_t& height_out) const override;

 private:
  std::string selector_;
};

}  // namespace ui
}  // namespace rex
