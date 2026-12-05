#pragma once
/**
 * @file        rex/ui/webgpu/webgpu_context.h
 * @brief       WebGPU device shared by a WebGPU GPU plugin and its presenter
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Built for the browser (Emscripten, emdawnwebgpu) and, for development, for
 * native Linux against Dawn. Same webgpu.h API in both.
 *
 * A WebGPU device belongs to one thread: in the browser its objects live in
 * one worker's JavaScript, and other workers can't touch them. Here that is
 * the device thread, the GPU plugin's command thread. Every WebGPU call goes
 * through it; other threads hand it work with Post(). The device thread runs
 * that work in Service(), which it calls whenever it is between packets
 * (idle, swaps) and, in the browser, before returning to the worker's event
 * loop (where WebGPU flushes, presents and resolves its callbacks).
 */

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <webgpu/webgpu.h>

namespace rex::ui::webgpu {

inline WGPUStringView Str(const char* s) { return WGPUStringView{s, WGPU_STRLEN}; }
inline std::string ToString(WGPUStringView s) {
  if (!s.data) return {};
  return s.length == WGPU_STRLEN ? std::string(s.data) : std::string(s.data, s.length);
}

class WebGpuContext {
 public:
  enum class State { kNotStarted, kPending, kReady, kFailed };

  WebGpuContext();
  ~WebGpuContext();
  WebGpuContext(const WebGpuContext&) = delete;
  WebGpuContext& operator=(const WebGpuContext&) = delete;

  // --- Device thread -------------------------------------------------------

  // The first call makes the calling thread the device thread and starts the
  // adapter and device requests; later calls advance them. kReady once the
  // device exists (the browser resolves the requests only while the worker
  // is in its event loop, so call it again from there).
  State PollSetup();
  State state() const { return state_.load(std::memory_order_acquire); }
  bool IsDeviceThread() const { return std::this_thread::get_id() == device_thread_; }

  // Delivers WebGPU callbacks and runs posted work. Device thread only.
  void Service();

  WGPUInstance instance() const { return instance_; }
  WGPUAdapter adapter() const { return adapter_; }
  WGPUDevice device() const { return device_; }
  WGPUQueue queue() const { return queue_; }
  const WGPULimits& limits() const { return limits_; }
  bool HasFeature(WGPUFeatureName feature) const;
  const std::string& adapter_description() const { return adapter_description_; }

  // A WebGPU error was reported (uncaptured) or the device was lost.
  bool device_lost() const { return device_lost_.load(std::memory_order_relaxed); }
  uint64_t error_count() const { return error_count_.load(std::memory_order_relaxed); }

  // --- Any thread ----------------------------------------------------------

  // Runs `fn` on the device thread at its next Service() (right away when
  // called on the device thread itself).
  void Post(std::function<void()> fn);
  // Releases a WebGPU object on the device thread.
  template <typename T>
  void Release(T object, void (*release)(T)) {
    if (!object) return;
    Post([object, release]() { release(object); });
  }

 private:
  static void OnAdapter(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                        WGPUStringView message, void* userdata1, void* userdata2);
  static void OnDevice(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message,
                       void* userdata1, void* userdata2);
  static void OnError(WGPUDevice const* device, WGPUErrorType type, WGPUStringView message,
                      void* userdata1, void* userdata2);
  static void OnLost(WGPUDevice const* device, WGPUDeviceLostReason reason,
                     WGPUStringView message, void* userdata1, void* userdata2);
  void RequestDevice();

  std::atomic<State> state_{State::kNotStarted};
  std::thread::id device_thread_;
  WGPUInstance instance_ = nullptr;
  WGPUAdapter adapter_ = nullptr;
  WGPUDevice device_ = nullptr;
  WGPUQueue queue_ = nullptr;
  WGPULimits limits_ = WGPU_LIMITS_INIT;
  std::vector<WGPUFeatureName> features_;
  std::string adapter_description_;
  bool adapter_requested_ = false;
  bool device_requested_ = false;

  std::atomic<bool> device_lost_{false};
  std::atomic<uint64_t> error_count_{0};

  std::mutex posted_mutex_;
  std::vector<std::function<void()>> posted_;
  std::atomic<bool> has_posted_{false};
};

}  // namespace rex::ui::webgpu
