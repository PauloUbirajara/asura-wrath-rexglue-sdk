#pragma once
/**
 * @file        rex/ui/webgpu/webgpu_presenter.h
 * @brief       Presenter for WebGPU (browser canvas; native Dawn for development)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Every WebGPU call happens on the device thread (webgpu_context.h). The UI
 * thread's part of painting only records the UI (WebGpuUIDrawContext) and
 * asks for a present; the device thread presents in ServiceFromDeviceThread,
 * which the GPU plugin calls between packets and after each swap. The guest
 * output is refreshed on the device thread already (RefreshGuestOutput from
 * the GPU command thread).
 *
 * In the browser the presenter draws into its own canvas, an OffscreenCanvas
 * moved to the device thread's worker: the page's <canvas> belongs to SDL
 * (input, size), and only the worker that owns the device can draw. The page
 * may provide it as Module.rexGpuCanvas; otherwise a canvas is placed over
 * SDL's (webgpu_canvas.js).
 */

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include <rex/ui/presenter.h>
#include <rex/ui/webgpu/webgpu_context.h>
#include <rex/ui/webgpu/webgpu_immediate_drawer.h>

namespace rex::ui::webgpu {

class WebGpuPresenter final : public Presenter {
 public:
  // The guest output the GPU plugin renders into (sampled for painting).
  static constexpr WGPUTextureFormat kGuestOutputFormat = WGPUTextureFormat_RGB10A2Unorm;
  static constexpr WGPUTextureUsage kGuestOutputUsage =
      WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding |
      WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;

  class WebGpuGuestOutputRefreshContext final : public GuestOutputRefreshContext {
   public:
    WebGpuGuestOutputRefreshContext(bool& is_8bpc_out_ref, WGPUTexture texture,
                                    WGPUTextureView view, uint32_t width, uint32_t height)
        : GuestOutputRefreshContext(is_8bpc_out_ref),
          texture_(texture),
          view_(view),
          width_(width),
          height_(height) {}
    WGPUTexture texture() const { return texture_; }
    WGPUTextureView view() const { return view_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

   private:
    WGPUTexture texture_;
    WGPUTextureView view_;
    uint32_t width_;
    uint32_t height_;
  };

  static std::unique_ptr<WebGpuPresenter> Create(HostGpuLossCallback host_gpu_loss_callback,
                                                 std::shared_ptr<WebGpuContext> context);
  ~WebGpuPresenter() override;

  static Surface::TypeFlags GetSurfaceTypesSupportedByPlatform();
  Surface::TypeFlags GetSupportedSurfaceTypes() const override {
    return GetSurfaceTypesSupportedByPlatform();
  }
  bool CaptureGuestOutput(RawImage& image_out) override;

  // Device thread: presents if a paint was requested (or `force`). Cheap when
  // there is nothing to do.
  void ServiceFromDeviceThread(bool force = false);
  // Frames actually presented (device thread).
  uint64_t presented_count() const { return presented_count_.load(std::memory_order_relaxed); }

 protected:
  SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(
      Surface& new_surface, uint32_t new_surface_width, uint32_t new_surface_height,
      bool was_paintable, bool& is_vsync_implicit_out) override;
  void DisconnectPaintingFromSurfaceFromUIThreadImpl() override;
  bool RefreshGuestOutputImpl(uint32_t mailbox_index, uint32_t frontbuffer_width,
                              uint32_t frontbuffer_height,
                              std::function<bool(GuestOutputRefreshContext& context)> refresher,
                              bool& is_8bpc_out_ref) override;
  PaintResult PaintAndPresentImpl(bool execute_ui_drawers) override;

 private:
  explicit WebGpuPresenter(HostGpuLossCallback host_gpu_loss_callback,
                           std::shared_ptr<WebGpuContext> context);

  // What the UI thread knows about the surface; the device thread follows it.
  struct SurfaceTarget {
    uint64_t generation = 0;  // 0: no surface
    Surface::TypeIndex type = Surface::TypeIndex(0);
    uint32_t width = 0;
    uint32_t height = 0;
    std::string canvas_selector;  // browser: SDL's canvas
    void* native_connection = nullptr;  // native: xcb_connection_t*
    uint32_t native_window = 0;         // native: xcb_window_t
  };

  // Device thread.
  bool EnsureSurface(const SurfaceTarget& target);
  void ReleaseSurface();
  bool EnsurePaintPipeline();
  void Present(UIDrawList* ui);

  std::shared_ptr<WebGpuContext> context_;

  std::mutex target_mutex_;
  SurfaceTarget target_;
  uint64_t next_generation_ = 1;

  std::mutex ui_mutex_;
  std::unique_ptr<UIDrawList> ui_pending_;   // recorded by the UI thread, not yet presented
  std::unique_ptr<UIDrawList> ui_recording_; // reused allocation for the UI thread
  std::atomic<bool> present_requested_{false};

  // Device thread state.
  struct GuestOutputImage {
    WGPUTexture texture = nullptr;
    WGPUTextureView view = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
  };
  std::array<GuestOutputImage, kGuestOutputMailboxSize> guest_output_images_;
  uint64_t surface_generation_ = 0;
  WGPUSurface surface_ = nullptr;
  WGPUTextureFormat surface_format_ = WGPUTextureFormat_Undefined;
  uint32_t surface_width_ = 0;
  uint32_t surface_height_ = 0;
  bool canvas_requested_ = false;
  WGPURenderPipeline paint_pipeline_ = nullptr;
  WGPUBindGroupLayout paint_layout_ = nullptr;
  WGPUSampler paint_sampler_ = nullptr;
  WGPUBindGroup paint_groups_[kGuestOutputMailboxSize] = {};
  std::unique_ptr<WebGpuUIRenderer> ui_renderer_;
  std::unique_ptr<UIDrawList> ui_last_;  // drawn again over new guest frames
  std::atomic<uint64_t> presented_count_{0};
};

}  // namespace rex::ui::webgpu
