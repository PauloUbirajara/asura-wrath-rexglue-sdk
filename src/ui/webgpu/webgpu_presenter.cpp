/**
 * @file        ui/webgpu/webgpu_presenter.cpp
 * @brief       Presenter for WebGPU (browser canvas; native Dawn for development)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/webgpu/webgpu_presenter.h>

#include <algorithm>

#include <rex/logging.h>
#include <rex/platform.h>

#if REX_PLATFORM_WEB
#include <pthread.h>
#include <rex/ui/surface_web.h>
extern "C" {
// webgpu_canvas.js
void rex_webgpu_canvas_listen(void);
int rex_webgpu_canvas_send(void* thread, const char* sdl_canvas_selector);
int rex_webgpu_canvas_ready(void);
}
#else
#include <rex/ui/surface_gnulinux.h>
// Last: Xlib's macros (None, Bool, Status) clash with other headers.
#include <X11/Xlib.h>
#endif

namespace rex::ui::webgpu {

namespace {

// Bilinear stretch of the guest output into the viewport (the letterboxed
// output rectangle).
constexpr char kPaintShader[] = R"(
struct VsOut {
  @builtin(position) position : vec4f,
  @location(0) uv : vec2f,
};
@group(0) @binding(0) var tex : texture_2d<f32>;
@group(0) @binding(1) var samp : sampler;

@vertex fn vs(@builtin(vertex_index) i : u32) -> VsOut {
  var o : VsOut;
  let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  o.position = vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
  o.uv = uv;
  return o;
}

@fragment fn fs(i : VsOut) -> @location(0) vec4f {
  return vec4f(textureSample(tex, samp, i.uv).rgb, 1.0);
}
)";

#if REX_PLATFORM_WEB
constexpr char kCanvasTarget[] = "#rex-webgpu-canvas";  // webgpu_canvas.js
#endif

}  // namespace

std::unique_ptr<WebGpuPresenter> WebGpuPresenter::Create(
    HostGpuLossCallback host_gpu_loss_callback, std::shared_ptr<WebGpuContext> context) {
  auto presenter = std::unique_ptr<WebGpuPresenter>(
      new WebGpuPresenter(host_gpu_loss_callback, std::move(context)));
  if (!presenter->InitializeCommonSurfaceIndependent()) {
    return nullptr;
  }
  return presenter;
}

WebGpuPresenter::WebGpuPresenter(HostGpuLossCallback host_gpu_loss_callback,
                                 std::shared_ptr<WebGpuContext> context)
    : Presenter(host_gpu_loss_callback), context_(std::move(context)) {}

WebGpuPresenter::~WebGpuPresenter() {
  // Device-thread objects: released through the context (the device thread
  // may be gone already, then they go with the device).
  for (GuestOutputImage& image : guest_output_images_) {
    context_->Release(image.view, wgpuTextureViewRelease);
    context_->Release(image.texture, wgpuTextureRelease);
  }
  for (WGPUBindGroup group : paint_groups_) {
    context_->Release(group, wgpuBindGroupRelease);
  }
  context_->Release(paint_pipeline_, wgpuRenderPipelineRelease);
  context_->Release(paint_layout_, wgpuBindGroupLayoutRelease);
  context_->Release(paint_sampler_, wgpuSamplerRelease);
  context_->Release(surface_, wgpuSurfaceRelease);
  if (ui_renderer_) {
    WebGpuUIRenderer* renderer = ui_renderer_.release();
    context_->Post([renderer]() { delete renderer; });
  }
}

Surface::TypeFlags WebGpuPresenter::GetSurfaceTypesSupportedByPlatform() {
#if REX_PLATFORM_WEB
  return Surface::kTypeFlag_HtmlCanvas;
#else
  return Surface::kTypeFlag_XcbWindow;
#endif
}

bool WebGpuPresenter::CaptureGuestOutput(RawImage& image_out) {
  // Readback is asynchronous in WebGPU; not supported.
  return false;
}

// --- UI thread ----------------------------------------------------------------

Presenter::SurfacePaintConnectResult WebGpuPresenter::ConnectOrReconnectPaintingToSurfaceFromUIThread(
    Surface& new_surface, uint32_t new_surface_width, uint32_t new_surface_height,
    bool was_paintable, bool& is_vsync_implicit_out) {
  SurfaceTarget target;
  target.type = new_surface.GetType();
  target.width = new_surface_width;
  target.height = new_surface_height;
#if REX_PLATFORM_WEB
  if (target.type != Surface::kTypeIndex_HtmlCanvas) {
    return SurfacePaintConnectResult::kFailureSurfaceUnusable;
  }
  target.canvas_selector = static_cast<HtmlCanvasSurface&>(new_surface).selector();
#else
  if (target.type != Surface::kTypeIndex_XcbWindow) {
    return SurfacePaintConnectResult::kFailureSurfaceUnusable;
  }
  auto& xcb = static_cast<XcbWindowSurface&>(new_surface);
  target.native_connection = xcb.connection();
  target.native_window = xcb.window();
#endif
  {
    std::lock_guard<std::mutex> lock(target_mutex_);
    const bool same = target_.generation && target_.type == target.type &&
                      target_.canvas_selector == target.canvas_selector &&
                      target_.native_connection == target.native_connection &&
                      target_.native_window == target.native_window;
    target.generation = same ? target_.generation : next_generation_++;
    const bool unchanged =
        same && was_paintable && target_.width == target.width && target_.height == target.height;
    target_ = std::move(target);
    if (unchanged) {
      is_vsync_implicit_out = false;
      return SurfacePaintConnectResult::kSuccessUnchanged;
    }
  }
  // Presenting happens on the device thread, which never blocks the guest
  // output thread's caller on vsync.
  is_vsync_implicit_out = false;
  present_requested_.store(true, std::memory_order_release);
  return SurfacePaintConnectResult::kSuccess;
}

void WebGpuPresenter::DisconnectPaintingFromSurfaceFromUIThreadImpl() {
  std::lock_guard<std::mutex> lock(target_mutex_);
  target_ = SurfaceTarget();
}

Presenter::PaintResult WebGpuPresenter::PaintAndPresentImpl(bool execute_ui_drawers) {
  if (context_->device_lost()) {
    return PaintResult::kGpuLostExternally;
  }
  std::unique_ptr<UIDrawList> list;
  {
    std::lock_guard<std::mutex> lock(ui_mutex_);
    list = std::move(ui_recording_);
  }
  if (!list) list = std::make_unique<UIDrawList>();
  list->Clear();
  if (execute_ui_drawers) {
    uint32_t width, height;
    {
      std::lock_guard<std::mutex> lock(target_mutex_);
      width = target_.width;
      height = target_.height;
    }
    if (width && height) {
      WebGpuUIDrawContext ui_draw_context(*this, width, height, *list);
      ExecuteUIDrawersFromUIThread(ui_draw_context);
    }
  }
  {
    std::lock_guard<std::mutex> lock(ui_mutex_);
    ui_recording_ = std::move(ui_pending_);  // an unpresented older list: reuse it
    ui_pending_ = std::move(list);
  }
  present_requested_.store(true, std::memory_order_release);
  if (context_->state() == WebGpuContext::State::kReady && context_->IsDeviceThread()) {
    ServiceFromDeviceThread();
  }
  return PaintResult::kPresented;
}

// --- Device thread ------------------------------------------------------------

bool WebGpuPresenter::RefreshGuestOutputImpl(
    uint32_t mailbox_index, uint32_t frontbuffer_width, uint32_t frontbuffer_height,
    std::function<bool(GuestOutputRefreshContext& context)> refresher, bool& is_8bpc_out_ref) {
  if (context_->state() != WebGpuContext::State::kReady || !context_->IsDeviceThread()) {
    return false;
  }
  GuestOutputImage& image = guest_output_images_[mailbox_index];
  if (!image.texture || image.width != frontbuffer_width || image.height != frontbuffer_height) {
    if (paint_groups_[mailbox_index]) {
      wgpuBindGroupRelease(paint_groups_[mailbox_index]);
      paint_groups_[mailbox_index] = nullptr;
    }
    if (image.view) wgpuTextureViewRelease(image.view);
    if (image.texture) wgpuTextureRelease(image.texture);
    image = GuestOutputImage();
    WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    desc.label = Str("rex guest output");
    desc.usage = kGuestOutputUsage;
    desc.dimension = WGPUTextureDimension_2D;
    desc.size = {frontbuffer_width, frontbuffer_height, 1};
    desc.format = kGuestOutputFormat;
    image.texture = wgpuDeviceCreateTexture(context_->device(), &desc);
    if (!image.texture) return false;
    image.view = wgpuTextureCreateView(image.texture, nullptr);
    image.width = frontbuffer_width;
    image.height = frontbuffer_height;
  }
  WebGpuGuestOutputRefreshContext refresh_context(is_8bpc_out_ref, image.texture, image.view,
                                                  image.width, image.height);
  return refresher(refresh_context);
}

void WebGpuPresenter::ReleaseSurface() {
  if (surface_) {
    wgpuSurfaceRelease(surface_);
    surface_ = nullptr;
  }
  surface_width_ = surface_height_ = 0;
  surface_generation_ = 0;
}

bool WebGpuPresenter::EnsureSurface(const SurfaceTarget& target) {
  if (surface_ && surface_generation_ == target.generation && surface_width_ == target.width &&
      surface_height_ == target.height) {
    return true;
  }
  if (!surface_ || surface_generation_ != target.generation) {
#if REX_PLATFORM_WEB
    // One canvas for the page's lifetime: it can be moved to a worker once.
    if (!surface_) {
      if (!canvas_requested_) {
        rex_webgpu_canvas_listen();
        if (!rex_webgpu_canvas_send(reinterpret_cast<void*>(pthread_self()),
                                    target.canvas_selector.c_str())) {
          REXLOG_ERROR("WebGPU presenter: no canvas to draw into");
          return false;
        }
        canvas_requested_ = true;
      }
      if (!rex_webgpu_canvas_ready()) {
        return false;  // arrives with the worker's next event loop turn
      }
      WGPUEmscriptenSurfaceSourceCanvasHTMLSelector source =
          WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
      source.selector = Str(kCanvasTarget);
      WGPUSurfaceDescriptor desc = WGPU_SURFACE_DESCRIPTOR_INIT;
      desc.nextInChain = &source.chain;
      surface_ = wgpuInstanceCreateSurface(context_->instance(), &desc);
    }
#else
    ReleaseSurface();
    // Dawn takes Xlib windows (not XCB): same X11 window, own display
    // connection.
    static Display* const display = XOpenDisplay(nullptr);
    if (!display) {
      REXLOG_ERROR("WebGPU presenter: XOpenDisplay failed");
      return false;
    }
    WGPUSurfaceSourceXlibWindow source = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    source.display = display;
    source.window = target.native_window;
    WGPUSurfaceDescriptor desc = WGPU_SURFACE_DESCRIPTOR_INIT;
    desc.nextInChain = &source.chain;
    surface_ = wgpuInstanceCreateSurface(context_->instance(), &desc);
#endif
    if (!surface_) {
      REXLOG_ERROR("WebGPU presenter: couldn't create the surface");
      return false;
    }
    surface_generation_ = target.generation;
  }

  WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
  wgpuSurfaceGetCapabilities(surface_, context_->adapter(), &caps);
  WGPUTextureFormat format = caps.formatCount ? caps.formats[0] : WGPUTextureFormat_BGRA8Unorm;
  for (size_t i = 0; i < caps.formatCount; ++i) {
    if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm ||
        caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
      format = caps.formats[i];
      break;
    }
  }
  WGPUCompositeAlphaMode alpha = WGPUCompositeAlphaMode_Auto;
  for (size_t i = 0; i < caps.alphaModeCount; ++i) {
    if (caps.alphaModes[i] == WGPUCompositeAlphaMode_Opaque) alpha = WGPUCompositeAlphaMode_Opaque;
  }
  WGPUPresentMode present_mode = WGPUPresentMode_Fifo;
  for (size_t i = 0; i < caps.presentModeCount; ++i) {
    if (caps.presentModes[i] == WGPUPresentMode_Mailbox) present_mode = WGPUPresentMode_Mailbox;
  }
  wgpuSurfaceCapabilitiesFreeMembers(caps);

  WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
  config.device = context_->device();
  config.format = format;
  config.usage = WGPUTextureUsage_RenderAttachment;
  config.width = target.width;
  config.height = target.height;
  config.alphaMode = alpha;
  config.presentMode = present_mode;
  wgpuSurfaceConfigure(surface_, &config);
  surface_width_ = target.width;
  surface_height_ = target.height;
  if (format != surface_format_ || !ui_renderer_) {
    surface_format_ = format;
    if (paint_pipeline_) {
      wgpuRenderPipelineRelease(paint_pipeline_);
      paint_pipeline_ = nullptr;
    }
    ui_renderer_ = std::make_unique<WebGpuUIRenderer>();
    if (!ui_renderer_->Initialize(context_, format)) {
      REXLOG_ERROR("WebGPU presenter: couldn't create the UI pipelines");
    }
  }
  REXLOG_INFO("WebGPU presenter: surface {}x{}, format {}", surface_width_, surface_height_,
              uint32_t(format));
  return EnsurePaintPipeline();
}

bool WebGpuPresenter::EnsurePaintPipeline() {
  if (paint_pipeline_) return true;
  WGPUDevice device = context_->device();
  if (!paint_layout_) {
    WGPUBindGroupLayoutEntry entries[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
                                           WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    entries[0].binding = 0;
    entries[0].visibility = WGPUShaderStage_Fragment;
    entries[0].texture.sampleType = WGPUTextureSampleType_Float;
    entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    entries[1].binding = 1;
    entries[1].visibility = WGPUShaderStage_Fragment;
    entries[1].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    desc.entryCount = 2;
    desc.entries = entries;
    paint_layout_ = wgpuDeviceCreateBindGroupLayout(device, &desc);
    WGPUSamplerDescriptor sampler_desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
    sampler_desc.minFilter = sampler_desc.magFilter = WGPUFilterMode_Linear;
    paint_sampler_ = wgpuDeviceCreateSampler(device, &sampler_desc);
  }
  WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
  wgsl.code = Str(kPaintShader);
  WGPUShaderModuleDescriptor module_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  module_desc.nextInChain = &wgsl.chain;
  WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &module_desc);
  WGPUPipelineLayoutDescriptor layout_desc = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  layout_desc.bindGroupLayoutCount = 1;
  layout_desc.bindGroupLayouts = &paint_layout_;
  WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(device, &layout_desc);
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = surface_format_;
  target.writeMask = WGPUColorWriteMask_All;
  WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
  fragment.module = module;
  fragment.entryPoint = Str("fs");
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  desc.label = Str("rex guest output paint");
  desc.layout = layout;
  desc.vertex.module = module;
  desc.vertex.entryPoint = Str("vs");
  desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  desc.fragment = &fragment;
  paint_pipeline_ = wgpuDeviceCreateRenderPipeline(device, &desc);
  wgpuPipelineLayoutRelease(layout);
  wgpuShaderModuleRelease(module);
  return paint_pipeline_ != nullptr;
}

void WebGpuPresenter::ServiceFromDeviceThread(bool force) {
  if (context_->state() != WebGpuContext::State::kReady) {
    return;
  }
  context_->Service();
  if (!present_requested_.exchange(false, std::memory_order_acq_rel) && !force) {
    return;
  }
  SurfaceTarget target;
  {
    std::lock_guard<std::mutex> lock(target_mutex_);
    target = target_;
  }
  if (!target.generation || !target.width || !target.height) {
    return;
  }
  if (!EnsureSurface(target)) {
    present_requested_.store(true, std::memory_order_release);  // try again later
    return;
  }
  {
    std::lock_guard<std::mutex> lock(ui_mutex_);
    if (ui_pending_) {
      std::swap(ui_last_, ui_pending_);
      if (!ui_recording_) ui_recording_ = std::move(ui_pending_);
      ui_pending_.reset();
    }
  }
  Present(ui_last_.get());
}

void WebGpuPresenter::Present(UIDrawList* ui) {
  WGPUSurfaceTexture surface_texture = WGPU_SURFACE_TEXTURE_INIT;
  wgpuSurfaceGetCurrentTexture(surface_, &surface_texture);
  if (surface_texture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
      surface_texture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
    if (surface_texture.texture) wgpuTextureRelease(surface_texture.texture);
    surface_width_ = 0;  // reconfigure at the next present
    present_requested_.store(true, std::memory_order_release);
    return;
  }
  WGPUTextureView target_view = wgpuTextureCreateView(surface_texture.texture, nullptr);

  uint32_t mailbox_index;
  GuestOutputProperties properties;
  GuestOutputPaintConfig paint_config;
  {
    auto lock = ConsumeGuestOutput(mailbox_index, &properties, &paint_config);
  }
  GuestOutputPaintFlow flow = {};
  const GuestOutputImage* image = nullptr;
  if (mailbox_index != UINT32_MAX && guest_output_images_[mailbox_index].texture) {
    image = &guest_output_images_[mailbox_index];
    const uint32_t max_size = context_->limits().maxTextureDimension2D;
    flow = GetGuestOutputPaintFlow(properties, surface_width_, surface_height_, max_size, max_size,
                                   paint_config);
    if (flow.effect_count && !paint_groups_[mailbox_index]) {
      WGPUBindGroupEntry entries[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
      entries[0].binding = 0;
      entries[0].textureView = image->view;
      entries[1].binding = 1;
      entries[1].sampler = paint_sampler_;
      WGPUBindGroupDescriptor desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
      desc.layout = paint_layout_;
      desc.entryCount = 2;
      desc.entries = entries;
      paint_groups_[mailbox_index] = wgpuDeviceCreateBindGroup(context_->device(), &desc);
    }
  }

  if (ui && ui_renderer_) ui_renderer_->Prepare(*ui);

  WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(context_->device(), nullptr);
  WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  color.view = target_view;
  color.loadOp = WGPULoadOp_Clear;
  color.storeOp = WGPUStoreOp_Store;
  color.clearValue = {0.0, 0.0, 0.0, 1.0};
  WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  pass_desc.colorAttachmentCount = 1;
  pass_desc.colorAttachments = &color;
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc);
  if (image && flow.effect_count && paint_groups_[mailbox_index]) {
    const auto& size = flow.effect_output_sizes[flow.effect_count - 1];
    const float x = float(flow.output_x), y = float(flow.output_y);
    const float w = float(size.first), h = float(size.second);
    // The viewport must lie within the target.
    const float x0 = std::max(x, 0.0f), y0 = std::max(y, 0.0f);
    const float x1 = std::min(x + w, float(surface_width_));
    const float y1 = std::min(y + h, float(surface_height_));
    if (x1 > x0 && y1 > y0) {
      wgpuRenderPassEncoderSetViewport(pass, x, y, w, h, 0.0f, 1.0f);
      wgpuRenderPassEncoderSetScissorRect(pass, uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0),
                                          uint32_t(y1 - y0));
      wgpuRenderPassEncoderSetPipeline(pass, paint_pipeline_);
      wgpuRenderPassEncoderSetBindGroup(pass, 0, paint_groups_[mailbox_index], 0, nullptr);
      wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
      wgpuRenderPassEncoderSetViewport(pass, 0.0f, 0.0f, float(surface_width_),
                                       float(surface_height_), 0.0f, 1.0f);
    }
  }
  if (ui && ui_renderer_) ui_renderer_->Draw(pass, *ui, surface_width_, surface_height_);
  wgpuRenderPassEncoderEnd(pass);
  wgpuRenderPassEncoderRelease(pass);
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, nullptr);
  wgpuQueueSubmit(context_->queue(), 1, &commands);
  wgpuCommandBufferRelease(commands);
  wgpuCommandEncoderRelease(encoder);
#if !REX_PLATFORM_WEB
  wgpuSurfacePresent(surface_);  // the browser presents when the worker yields
#endif
  wgpuTextureViewRelease(target_view);
  wgpuTextureRelease(surface_texture.texture);
  presented_count_.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace rex::ui::webgpu
