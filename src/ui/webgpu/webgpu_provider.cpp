/**
 * @file        ui/webgpu/webgpu_provider.cpp
 * @brief       Graphics provider for WebGPU (browser; native Dawn for development)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/webgpu/webgpu_provider.h>

#include <rex/ui/webgpu/webgpu_immediate_drawer.h>
#include <rex/ui/webgpu/webgpu_presenter.h>

namespace rex::ui::webgpu {

std::unique_ptr<WebGpuProvider> WebGpuProvider::Create() {
  return std::unique_ptr<WebGpuProvider>(new WebGpuProvider());
}

std::unique_ptr<Presenter> WebGpuProvider::CreatePresenter(
    Presenter::HostGpuLossCallback host_gpu_loss_callback) {
  return WebGpuPresenter::Create(host_gpu_loss_callback, context_);
}

std::unique_ptr<ImmediateDrawer> WebGpuProvider::CreateImmediateDrawer() {
  return std::make_unique<WebGpuImmediateDrawer>(context_);
}

}  // namespace rex::ui::webgpu
