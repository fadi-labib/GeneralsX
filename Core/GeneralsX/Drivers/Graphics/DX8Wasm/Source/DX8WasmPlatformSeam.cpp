// GeneralsX @build dx8wasm - dx8wasm's platform seam. dx8wasm's device.cpp calls
// platform::{create,present,destroy,alive}_gl_context; here the engine owns the SDL window and the GL
// context (DX8WasmGraphicsDriver.cpp) and dx8wasm adopts the current one.
#include <SDL3/SDL.h>
#include <emscripten.h>
#include <emscripten/html5_webgl.h>
#include <dx8wasm/telemetry.h>
namespace platform {
bool create_gl_context(int, int) { return SDL_GL_GetCurrentContext() != nullptr; }
// A browser can revoke the WebGL context at any time, and mobile browsers routinely do it
// once a tab has been backgrounded - the same hazard the iOS/Android ports handle by pausing
// around DID_ENTER_BACKGROUND (there, the drawable is gone). Afterwards every GL call is a
// silent no-op that just sets an error, so the game keeps running and keeps 'rendering' into
// nothing: a black canvas with no diagnostic, which a player reads as a crash.
// We cannot recover transparently - that would mean re-uploading every texture, buffer and
// shader, and the engine has no device-reset path here. So detect it, stop touching the GPU,
// and tell the page once so it can say something actionable. present() is the natural place:
// every frame passes through it, on the thread that owns the context.
void present() {
  static bool s_lost = false;
  if (!s_lost) {
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE c = emscripten_webgl_get_current_context();
    if (c && emscripten_is_webgl_context_lost(c)) {
      s_lost = true;
      MAIN_THREAD_EM_ASM({
        console.error('[gl] WebGL context lost - rendering stopped');
        if (typeof gxContextLost === 'function') gxContextLost();
      });
    }
  }
  // Telemetry rides the frame boundary: present() is the one function that runs every
  // frame on the thread owning the GL context. The pump self-rate-limits to 1 Hz.
  // It must drain BEFORE the context-loss bail-out below: it touches no GPU state, and
  // leaving it after the return kills telemetry at exactly the incident whose records matter
  // most (gxContextLost), losing whatever is still queued in the ring at the moment of loss.
  dx8wasm_tel_pump();
  if (s_lost) return;
  SDL_Window* w = SDL_GL_GetCurrentWindow(); if (w) SDL_GL_SwapWindow(w);
}
void destroy_gl_context() {}
bool gl_context_alive() { return SDL_GL_GetCurrentContext() != nullptr; }
}
