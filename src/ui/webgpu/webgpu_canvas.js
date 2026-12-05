/**
 * @file        ui/webgpu/webgpu_canvas.js
 * @brief       Moves a canvas to the WebGPU device thread's worker (--js-library)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Only the worker that owns the WebGPU device can draw, so the presenter gets
 * its own canvas: Module.rexGpuCanvas if the page has one (it should sit over
 * SDL's canvas, with pointer-events: none so input still reaches SDL), else a
 * copy of SDL's canvas placed right after it. The main thread moves it to the
 * worker as an OffscreenCanvas; the worker finds it as '#rex-webgpu-canvas'
 * (specialHTMLTargets, as emdawnwebgpu looks surfaces up there).
 */
addToLibrary({
  $rexWebGpuCanvas: {listening: false, ready: false},

  // Device thread, before rex_webgpu_canvas_send.
  rex_webgpu_canvas_listen__deps: ['$rexWebGpuCanvas', '$specialHTMLTargets'],
  // emdawnwebgpu passes dynamic offsets as (HEAPU32, start, count): a view
  // of the whole heap, which Firefox refuses once the heap is over 2 GB
  // ("can't be an ArrayBuffer or an ArrayBufferView larger than 2 GB"). The
  // port's library is linked after this one, so its functions can't be
  // replaced here; instead setBindGroup itself copies the few offsets out.
  // Runs where this file loads (main thread and every worker).
  rex_webgpu_canvas_listen__postset: `
    if (typeof GPURenderPassEncoder != 'undefined') {
      [GPURenderPassEncoder, GPUComputePassEncoder, GPURenderBundleEncoder].forEach((C) => {
        var setBindGroup = C.prototype.setBindGroup;
        if (setBindGroup.rexCopiesOffsets) return;
        C.prototype.setBindGroup = function(index, group, data, start, count) {
          if (ArrayBuffer.isView(data) && start !== undefined) {
            return setBindGroup.call(this, index, group, data.slice(start, start + count));
          }
          return setBindGroup.apply(this, arguments);
        };
        C.prototype.setBindGroup.rexCopiesOffsets = true;
      });
    }`,
  rex_webgpu_canvas_listen: () => {
    if (rexWebGpuCanvas.listening) return;
    rexWebGpuCanvas.listening = true;
    // Messages without a `cmd` are ignored by Emscripten's own handler.
    self.addEventListener('message', (e) => {
      var canvas = e.data && e.data['rexWebGpuCanvas'];
      if (!canvas) return;
      specialHTMLTargets['#rex-webgpu-canvas'] = canvas;
      rexWebGpuCanvas.ready = true;
    });
  },

  // Main thread (proxied): moves the canvas to the worker of `thread`.
  rex_webgpu_canvas_send__proxy: 'sync',
  rex_webgpu_canvas_send__sig: 'ipp',
  rex_webgpu_canvas_send__deps: ['$PThread'],
  rex_webgpu_canvas_send: (thread, sdlSelector) => {
    var canvas = Module['rexGpuCanvas'];
    if (!canvas) {
      var sdl = document.querySelector(UTF8ToString(sdlSelector));
      if (!sdl) return 0;
      canvas = document.createElement('canvas');
      canvas.className = sdl.className;
      canvas.style.cssText = sdl.style.cssText;
      sdl.after(canvas);
    }
    canvas.style.pointerEvents = 'none';
    var worker = PThread.pthreads[thread];
    if (!worker || !canvas.transferControlToOffscreen) return 0;
    var offscreen = canvas.transferControlToOffscreen();
    worker.postMessage({'rexWebGpuCanvas': offscreen}, [offscreen]);
    return 1;
  },

  rex_webgpu_canvas_ready__deps: ['$rexWebGpuCanvas'],
  rex_webgpu_canvas_ready: () => rexWebGpuCanvas.ready ? 1 : 0,
});
