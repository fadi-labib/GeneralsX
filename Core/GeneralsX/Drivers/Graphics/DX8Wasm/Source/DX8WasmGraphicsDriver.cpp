/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2026 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

////////////////////////////////////////////////////////////////////////////////
//
//  DX8WasmGraphicsDriver.cpp
//  Browser graphics driver: Direct3D 8 on WebGL2 through the dx8wasm renderer (threaded build)
//
////////////////////////////////////////////////////////////////////////////////

#include "DX8WasmGraphicsDriver.h"

#include <d3d8.h>
#include <SDL3/SDL.h>

#include <string>

// Exported by dx8wasm, which implements the whole D3D8 COM ABI of the headers the engine builds with.
extern "C" IDirect3D8 *Direct3DCreate8(UINT sdkVersion);

namespace GeneralsX
{
namespace Graphics
{
namespace DX8Wasm
{
namespace
{

std::string s_lastError;
SDL_GLContext s_glContext = nullptr;

const char *getLastErrorImpl()
{
	return s_lastError.c_str();
}

uint32_t getWindowFlags()
{
	// SDL reads these when it creates the window, so they are set here rather than with the context.
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
	SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
	SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8); // stencil-shadow volumes need it
	// Opaque canvas: terrain's base pass writes vertex alpha=0. With an alpha-enabled (default) WebGL
	// canvas those fragments composite transparent and the page shows through, so terrain looks black.
	SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);

	// NOT SDL_WINDOW_RESIZABLE. On Emscripten that flag means "the canvas follows the page": SDL's
	// resize handler rewrites canvas.width/height to the CSS size on every browser resize without the
	// engine's internal resolution being told, so the frame draws into a canvas of another size and the
	// pointer scale collapses. The resolution does follow the viewport, but through the engine:
	// SDL3DX8WasmResolution.cpp. Gate: generals-dx8wasm/web-runtime/resize-resolution-test.mjs.
	return static_cast<uint32_t>(SDL_WINDOW_OPENGL);
}

::IDirect3D8 *createDirect3D8Impl(uint32_t sdkVersion)
{
	s_lastError.clear();
	// dx8wasm adopts the current GL context; it never creates a window or context of its own.
	if (!s_glContext)
	{
		SDL_Window *window = static_cast<SDL_Window *>(getSDLWindow());
		s_glContext = window ? SDL_GL_CreateContext(window) : nullptr;
		if (!s_glContext || !SDL_GL_MakeCurrent(window, s_glContext))
		{
			s_lastError = std::string("Failed to create the WebGL2 context: ") + SDL_GetError();
			return nullptr;
		}
	}
	::IDirect3D8 *iface = ::Direct3DCreate8(sdkVersion);
	if (!iface)
	{
		s_lastError = "Direct3DCreate8 failed in the dx8wasm renderer";
	}
	return iface;
}

} // namespace

const GraphicsDriverDescriptor &getDriverDescriptor()
{
	static const GraphicsDriverDescriptor kDescriptor = {
		"dx8wasm",
		"webgl2",
		"WebGL2 (dx8wasm)",
		"WebGL2 with OffscreenCanvas",
		GraphicsPlatform::Emscripten,
		70,
		true,
		{
			false, // supportsNativeMSAA
			false, // preferImmediatePresent
			false, // needsHighPixelDensity
			false, // allowsWindowResize
			false, // supportsWindowPositioning
			false, // supportsSplashScreen: a second SDL window would claim the canvas
			false  // needsVulkanLoader
		},
		&getWindowFlags,
		nullptr,
		nullptr,
		&createDirect3D8Impl,
		nullptr,
		nullptr,
		&getLastErrorImpl
	};
	return kDescriptor;
}

} // namespace DX8Wasm
} // namespace Graphics
} // namespace GeneralsX
