#pragma once
/**
 * @file        rex/ui/webgpu/webgpu_provider.h
 * @brief       Graphics provider for WebGPU (browser; native Dawn for development)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Creating the provider touches no WebGPU: the device is created later by
 * the device thread (WebGpuContext::PollSetup), since in the browser only
 * that thread's worker can use it.
 */

#include <memory>

#include <rex/ui/graphics_provider.h>
#include <rex/ui/webgpu/webgpu_context.h>

namespace rex::ui::webgpu {

class WebGpuProvider final : public GraphicsProvider {
 public:
  static std::unique_ptr<WebGpuProvider> Create();

  std::unique_ptr<Presenter> CreatePresenter(
      Presenter::HostGpuLossCallback host_gpu_loss_callback =
          Presenter::FatalErrorHostGpuLossCallback) override;
  std::unique_ptr<ImmediateDrawer> CreateImmediateDrawer() override;

  const std::shared_ptr<WebGpuContext>& context() const { return context_; }

 private:
  WebGpuProvider() : context_(std::make_shared<WebGpuContext>()) {}
  std::shared_ptr<WebGpuContext> context_;
};

}  // namespace rex::ui::webgpu
