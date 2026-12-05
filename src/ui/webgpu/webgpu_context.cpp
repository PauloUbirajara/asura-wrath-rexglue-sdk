/**
 * @file        ui/webgpu/webgpu_context.cpp
 * @brief       WebGPU device shared by a WebGPU GPU plugin and its presenter
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/webgpu/webgpu_context.h>

#include <algorithm>

#include <rex/logging.h>

namespace rex::ui::webgpu {

namespace {
// Used when the adapter has them; the renderer checks HasFeature for each.
constexpr WGPUFeatureName kWantedFeatures[] = {
    WGPUFeatureName_TextureCompressionBC,  WGPUFeatureName_Float32Filterable,
    WGPUFeatureName_Depth32FloatStencil8,  WGPUFeatureName_DepthClipControl,
    WGPUFeatureName_RG11B10UfloatRenderable,
};
}  // namespace

WebGpuContext::WebGpuContext() = default;

WebGpuContext::~WebGpuContext() {
  // Destroyed with the provider, after the device thread has ended (or on it).
  if (queue_) wgpuQueueRelease(queue_);
  if (device_) wgpuDeviceRelease(device_);
  if (adapter_) wgpuAdapterRelease(adapter_);
  if (instance_) wgpuInstanceRelease(instance_);
}

bool WebGpuContext::HasFeature(WGPUFeatureName feature) const {
  return std::find(features_.begin(), features_.end(), feature) != features_.end();
}

WebGpuContext::State WebGpuContext::PollSetup() {
  State state = state_.load(std::memory_order_acquire);
  if (state == State::kReady || state == State::kFailed) {
    return state;
  }
  if (state == State::kNotStarted) {
    device_thread_ = std::this_thread::get_id();
    instance_ = wgpuCreateInstance(nullptr);
    if (!instance_) {
      REXLOG_ERROR("WebGPU: no instance (the browser has no WebGPU)");
      state_.store(State::kFailed, std::memory_order_release);
      return State::kFailed;
    }
    state_.store(State::kPending, std::memory_order_release);
  }
  if (!adapter_requested_) {
    adapter_requested_ = true;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.powerPreference = WGPUPowerPreference_HighPerformance;
    WGPURequestAdapterCallbackInfo callback = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    callback.mode = WGPUCallbackMode_AllowProcessEvents;
    callback.callback = &WebGpuContext::OnAdapter;
    callback.userdata1 = this;
    wgpuInstanceRequestAdapter(instance_, &options, callback);
  }
  wgpuInstanceProcessEvents(instance_);
  return state_.load(std::memory_order_acquire);
}

void WebGpuContext::OnAdapter(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                              WGPUStringView message, void* userdata1, void*) {
  auto* self = static_cast<WebGpuContext*>(userdata1);
  if (status != WGPURequestAdapterStatus_Success || !adapter) {
    REXLOG_ERROR("WebGPU: no adapter: {}", ToString(message));
    self->state_.store(State::kFailed, std::memory_order_release);
    return;
  }
  self->adapter_ = adapter;
  WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
  if (wgpuAdapterGetInfo(adapter, &info) == WGPUStatus_Success) {
    self->adapter_description_ = ToString(info.vendor) + " " + ToString(info.architecture) + " " +
                                 ToString(info.device) + " " + ToString(info.description);
    REXLOG_INFO("WebGPU adapter: {} (vendor {:04X}, device {:04X}, backend {})",
                self->adapter_description_, info.vendorID, info.deviceID,
                uint32_t(info.backendType));
    wgpuAdapterInfoFreeMembers(info);
  }
  self->RequestDevice();
}

void WebGpuContext::RequestDevice() {
  if (device_requested_) return;
  device_requested_ = true;

  WGPUSupportedFeatures supported = {};
  wgpuAdapterGetFeatures(adapter_, &supported);
  std::vector<WGPUFeatureName> wanted;
  for (WGPUFeatureName feature : kWantedFeatures) {
    if (std::find(supported.features, supported.features + supported.featureCount, feature) !=
        supported.features + supported.featureCount) {
      wanted.push_back(feature);
    }
  }
  wgpuSupportedFeaturesFreeMembers(supported);

  // Everything the adapter allows: Xenos shaders use many bindings and
  // interpolators.
  WGPULimits limits = WGPU_LIMITS_INIT;
  wgpuAdapterGetLimits(adapter_, &limits);

  WGPUDeviceDescriptor descriptor = WGPU_DEVICE_DESCRIPTOR_INIT;
  descriptor.label = Str("rex");
  descriptor.requiredFeatureCount = wanted.size();
  descriptor.requiredFeatures = wanted.data();
  descriptor.requiredLimits = &limits;
  descriptor.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowProcessEvents;
  descriptor.deviceLostCallbackInfo.callback = &WebGpuContext::OnLost;
  descriptor.deviceLostCallbackInfo.userdata1 = this;
  descriptor.uncapturedErrorCallbackInfo.callback = &WebGpuContext::OnError;
  descriptor.uncapturedErrorCallbackInfo.userdata1 = this;
  features_ = wanted;

  WGPURequestDeviceCallbackInfo callback = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
  callback.mode = WGPUCallbackMode_AllowProcessEvents;
  callback.callback = &WebGpuContext::OnDevice;
  callback.userdata1 = this;
  wgpuAdapterRequestDevice(adapter_, &descriptor, callback);
}

void WebGpuContext::OnDevice(WGPURequestDeviceStatus status, WGPUDevice device,
                             WGPUStringView message, void* userdata1, void*) {
  auto* self = static_cast<WebGpuContext*>(userdata1);
  if (status != WGPURequestDeviceStatus_Success || !device) {
    REXLOG_ERROR("WebGPU: no device: {}", ToString(message));
    self->state_.store(State::kFailed, std::memory_order_release);
    return;
  }
  self->device_ = device;
  self->queue_ = wgpuDeviceGetQueue(device);
  wgpuDeviceGetLimits(device, &self->limits_);
  std::string features;
  for (WGPUFeatureName feature : self->features_) {
    features += " " + std::to_string(uint32_t(feature));
  }
  REXLOG_INFO("WebGPU device ready (features:{}; max bind groups {}, sampled textures/stage {}, "
              "inter-stage variables {}, 2D size {})",
              features, self->limits_.maxBindGroups, self->limits_.maxSampledTexturesPerShaderStage,
              self->limits_.maxInterStageShaderVariables, self->limits_.maxTextureDimension2D);
  self->state_.store(State::kReady, std::memory_order_release);
}

void WebGpuContext::OnError(WGPUDevice const*, WGPUErrorType type, WGPUStringView message,
                            void* userdata1, void*) {
  auto* self = static_cast<WebGpuContext*>(userdata1);
  // Validation errors repeat per draw: log the first ones only.
  if (self->error_count_.fetch_add(1, std::memory_order_relaxed) < 50) {
    REXLOG_ERROR("WebGPU error ({}): {}", uint32_t(type), ToString(message));
  }
}

void WebGpuContext::OnLost(WGPUDevice const*, WGPUDeviceLostReason reason, WGPUStringView message,
                           void* userdata1, void*) {
  auto* self = static_cast<WebGpuContext*>(userdata1);
  if (reason == WGPUDeviceLostReason_Destroyed || reason == WGPUDeviceLostReason_CallbackCancelled) {
    return;
  }
  REXLOG_ERROR("WebGPU device lost ({}): {}", uint32_t(reason), ToString(message));
  self->device_lost_.store(true, std::memory_order_relaxed);
}

void WebGpuContext::Service() {
  if (instance_) {
    wgpuInstanceProcessEvents(instance_);
  }
  if (!has_posted_.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<std::function<void()>> posted;
  {
    std::lock_guard<std::mutex> lock(posted_mutex_);
    posted.swap(posted_);
    has_posted_.store(false, std::memory_order_release);
  }
  for (auto& fn : posted) {
    fn();
  }
}

void WebGpuContext::Post(std::function<void()> fn) {
  if (state_.load(std::memory_order_acquire) != State::kNotStarted && IsDeviceThread()) {
    fn();
    return;
  }
  std::lock_guard<std::mutex> lock(posted_mutex_);
  posted_.push_back(std::move(fn));
  has_posted_.store(true, std::memory_order_release);
}

}  // namespace rex::ui::webgpu
