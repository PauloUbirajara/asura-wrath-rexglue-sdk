#pragma once
/**
 * @file        rex/ui/webgpu/webgpu_immediate_drawer.h
 * @brief       ImGui / immediate-mode drawing for the WebGPU presenter
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * The UI is drawn on the UI thread, but only the device thread may use the
 * WebGPU device (webgpu_context.h). So drawing records a UIDrawList (vertices,
 * indices, draws, textures by reference) that the presenter replays on the
 * device thread with WebGpuUIRenderer. Textures keep their pixels until the
 * device thread uploads them.
 */

#include <cstdint>
#include <memory>
#include <vector>

#include <rex/ui/immediate_drawer.h>
#include <rex/ui/webgpu/webgpu_context.h>

namespace rex::ui::webgpu {

// A texture's device-side state. Destroyed on any thread; its WebGPU objects
// are released on the device thread.
struct UITextureResource {
  std::shared_ptr<WebGpuContext> context;
  uint32_t width = 0;
  uint32_t height = 0;
  bool linear = true;
  bool repeat = false;
  std::vector<uint8_t> pixels;  // RGBA8, cleared once uploaded
  WGPUTexture texture = nullptr;
  WGPUTextureView view = nullptr;
  WGPUBindGroup bind_group = nullptr;

  ~UITextureResource();
};

class WebGpuImmediateTexture final : public ImmediateTexture {
 public:
  WebGpuImmediateTexture(uint32_t width, uint32_t height,
                         std::shared_ptr<UITextureResource> resource)
      : ImmediateTexture(width, height), resource(std::move(resource)) {}
  std::shared_ptr<UITextureResource> resource;
};

struct UIDrawList {
  struct Command {
    ImmediatePrimitiveType primitive_type;
    bool indexed;
    uint32_t count;
    uint32_t first;        // first index (indexed) or first vertex
    int32_t base_vertex;   // indexed only
    std::shared_ptr<UITextureResource> texture;  // null: white
    uint32_t scissor[4];   // x, y, width, height in render target pixels
  };
  uint32_t render_target_width = 0;
  uint32_t render_target_height = 0;
  float coordinate_space_width = 0.0f;
  float coordinate_space_height = 0.0f;
  std::vector<ImmediateVertex> vertices;
  std::vector<uint16_t> indices;
  std::vector<Command> commands;

  void Clear() {
    vertices.clear();
    indices.clear();
    commands.clear();
  }
};

class WebGpuUIDrawContext final : public UIDrawContext {
 public:
  WebGpuUIDrawContext(Presenter& presenter, uint32_t width, uint32_t height, UIDrawList& list)
      : UIDrawContext(presenter, width, height), list_(list) {}
  UIDrawList& list() const { return list_; }

 private:
  UIDrawList& list_;
};

class WebGpuImmediateDrawer final : public ImmediateDrawer {
 public:
  explicit WebGpuImmediateDrawer(std::shared_ptr<WebGpuContext> context)
      : context_(std::move(context)) {}

  std::unique_ptr<ImmediateTexture> CreateTexture(uint32_t width, uint32_t height,
                                                  ImmediateTextureFilter filter, bool is_repeated,
                                                  const uint8_t* data) override;
  void Begin(UIDrawContext& ui_draw_context, float coordinate_space_width,
             float coordinate_space_height) override;
  void BeginDrawBatch(const ImmediateDrawBatch& batch) override;
  void Draw(const ImmediateDraw& draw) override;
  void EndDrawBatch() override;
  void End() override;

 private:
  std::shared_ptr<WebGpuContext> context_;
  UIDrawList* list_ = nullptr;
  uint32_t batch_first_vertex_ = 0;
  uint32_t batch_first_index_ = 0;
  bool batch_indexed_ = false;
};

// Device thread: draws UIDrawLists into a render pass.
class WebGpuUIRenderer {
 public:
  ~WebGpuUIRenderer();
  bool Initialize(std::shared_ptr<WebGpuContext> context, WGPUTextureFormat format);
  // Uploads what `list` needs; call before beginning the pass.
  void Prepare(UIDrawList& list);
  void Draw(WGPURenderPassEncoder pass, const UIDrawList& list, uint32_t target_width,
            uint32_t target_height);

 private:
  bool EnsureTexture(UITextureResource& resource);
  WGPUBuffer EnsureBuffer(WGPUBuffer& buffer, uint64_t& capacity, uint64_t size,
                          WGPUBufferUsage usage);

  std::shared_ptr<WebGpuContext> context_;
  WGPURenderPipeline pipelines_[2] = {};  // lines, triangles
  WGPUBindGroupLayout texture_layout_ = nullptr;
  WGPUBindGroupLayout constants_layout_ = nullptr;
  WGPUBuffer constants_ = nullptr;
  WGPUBindGroup constants_group_ = nullptr;
  WGPUSampler samplers_[4] = {};  // [linear][repeat]
  WGPUBuffer vertex_buffer_ = nullptr;
  uint64_t vertex_capacity_ = 0;
  WGPUBuffer index_buffer_ = nullptr;
  uint64_t index_capacity_ = 0;
  std::shared_ptr<UITextureResource> white_;
};

}  // namespace rex::ui::webgpu
