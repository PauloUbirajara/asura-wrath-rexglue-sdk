/**
 * @file        core/fiber_web.cpp
 * @brief       rex::thread::Fiber for the browser (WebAssembly)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform.h>
#if REX_PLATFORM_WEB

#include <rex/logging.h>
#include <rex/thread/fiber.h>

#include <cassert>
#include <cstdlib>

// WebAssembly has no stack switching short of Asyncify, which would grow and
// slow the whole recompiled module. Every guest thread still converts itself
// into a fiber (XThread::Execute), so that works; creating extra fibers
// (guest CreateFiber) fails, and switching to one is fatal. Titles that use
// guest fibers need a different backend (JSPI or Asyncify).

namespace rex::thread {

thread_local Fiber* Fiber::tls_current_ = nullptr;

Fiber* Fiber::ConvertCurrentThread() {
  auto* f = new Fiber();
  f->is_thread_fiber_ = true;
  tls_current_ = f;
  return f;
}

Fiber* Fiber::Create(size_t /*stack_size*/, void (*/*entry*/)(void*), void* /*arg*/) {
  REXSYS_ERROR("Fiber::Create: guest fibers aren't supported in the browser build");
  return nullptr;
}

void Fiber::SwitchTo(Fiber* target) {
  if (target == tls_current_) {
    return;
  }
  REXSYS_ERROR("Fiber::SwitchTo: guest fibers aren't supported in the browser build");
  std::abort();
}

void Fiber::Destroy() {
  if (is_thread_fiber_) {
    tls_current_ = nullptr;
  } else {
    assert(this != tls_current_ && "Destroy called on the currently running fiber");
  }
  delete this;
}

}  // namespace rex::thread

#endif  // REX_PLATFORM_WEB
