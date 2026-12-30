/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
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

/*
** SDL3Mouse.cpp
**
** SDL3-based mouse implementation for Linux builds.
**
** TheSuperHackers @feature CnC_Generals_Linux 10/02/2026 Bender
** Replaces Win32Mouse/Win32DIMouse with SDL3 mouse APIs for Linux.
*/

// GeneralsX @feature fbraz 26/11/2026 Enable SDL3 windowing and input on Windows builds
#if defined(SAGE_USE_SDL3) || !defined(_WIN32)

// GeneralsX @bugfix BenderAI 13/02/2026 Fix include path (fighter19 pattern)
#include "SDL3Platform/SDL3Mouse.h"
#include <cstdio>
#include <cstring>
#include <cmath>

// GeneralsX @bugfix felipebraz 18/02/2026 Include GameLogic for frame tracking
#include "GameLogic/GameLogic.h"
// GeneralsX @bugfix felipebraz 20/02/2026 Include Display to get internal resolution for coordinate scaling
#include "GameClient/Display.h"
#include "GameClient/InGameUI.h"
// GeneralsX @bugfix BenderAI 22/02/2026 Add SDL3_image for cursor loading
// SDL3_image now finds system libpng via pkg-config (CMAKE_PREFIX_PATH reordered in cmake/sdl3.cmake)
#ifndef __EMSCRIPTEN__
#include <SDL3_image/SDL_image.h>
#else
// GeneralsX @build dx8wasm - cursor.hotspot_* boot counters (see initCursorResources)
#include <dx8wasm/telemetry.h>
#endif
// GeneralsX @bugfix BenderAI 22/02/2026 Add array header for AnimatedCursor
#include <array>
// GeneralsX @bugfix BenderAI 22/02/2026 Add file system includes for cursor loading
#include "Common/Debug.h"
#include "Common/file.h"
#include "Common/FileSystem.h"

/**
 * AnimatedCursor - Helper struct for cursor animation (fighter19 pattern)
 * Holds the frames of an animated cursor with frame timing info
 */
struct AnimatedCursor {
	SDL_Cursor* m_cursor = nullptr;
	std::array<SDL_Surface*, MAX_2D_CURSOR_ANIM_FRAMES> m_frameSurfaces;
	int m_frameCount = 0;
	int m_frameRate = 0; // the time a frame is displayed in 1/60th of a second

	~AnimatedCursor()
	{
		if (m_cursor)
		{
			SDL_DestroyCursor(m_cursor);
			m_cursor = nullptr;
		}

		for (int i = 0; i < MAX_2D_CURSOR_ANIM_FRAMES; i++)
		{
			if (m_frameSurfaces[i])
			{
				SDL_DestroySurface(m_frameSurfaces[i]);
				m_frameSurfaces[i] = nullptr;
			}
		}
	}
};

// Global cursor resources array - fighter19 pattern
// GeneralsX @bugfix BenderAI 22/02/2026 Global cursor resource cache
AnimatedCursor* cursorResources[Mouse::NUM_MOUSE_CURSORS][MAX_2D_CURSOR_DIRECTIONS];

// RIFF/ANI parsing helpers (fighter19 pattern)
// GeneralsX @bugfix BenderAI 22/02/2026 RIFF format parsing for cursor loading
typedef std::array<char, 4> FourCC;
constexpr FourCC riff_id = {'R', 'I', 'F', 'F'};
constexpr FourCC acon_id = {'A', 'C', 'O', 'N'};
constexpr FourCC anih_id = {'a', 'n', 'i', 'h'};
constexpr FourCC fram_id = {'f', 'r', 'a', 'm'};
constexpr FourCC icon_id = {'i', 'c', 'o', 'n'};
constexpr FourCC seq_id = {'s', 'e', 'q', ' '};
constexpr FourCC rate_id = {'r', 'a', 't', 'e'};
constexpr FourCC list_id = {'L', 'I', 'S', 'T'};

// GeneralsX @bugfix dx8wasm - RIFF chunks sit at any (even) offset in the file buffer, so these structs are
// read at addresses that do not meet uint32_t's 4-byte alignment (UBSan: misaligned member access).
// Packing them to 1 makes those accesses well-defined unaligned reads; the layouts are unchanged
// (the static_asserts below hold).
#pragma pack(push, 1)
struct ANIHeader
{
	uint32_t size; // Should be 32 bytes (all fields below)
	uint32_t frames;
	uint32_t steps;
	uint32_t width;
	uint32_t height;
	uint32_t bitsPerPixel;
	uint32_t planes;
	uint32_t displayRate;
	uint32_t flags;
};

struct RIFFChunk
{
	FourCC id; // Should be 'RIFF' for the first 4 bytes
	uint32_t size; // Size of the file minus 8 bytes
	FourCC type; // Should be 'ACON' in the first chunk
};
#pragma pack(pop)

static_assert(sizeof(RIFFChunk) == 12, "RIFFChunk size is not 12 bytes");

static_assert(sizeof(ANIHeader) == 36, "ANIHeader size is not 36 bytes");

// GeneralsX @bugfix dx8wasm - true when the chunk's 8-byte header and its data both lie inside [begin, end).
static bool chunkFits(const RIFFChunk* chunk, const char* end)
{
	const char* p = (const char*)chunk;
	if (end - p < 8)
		return false;
	return (size_t)(end - p - 8) >= (size_t)chunk->size;
}

static RIFFChunk* getNextChunk(RIFFChunk* chunk)
{
	return (RIFFChunk*)((char*)chunk + sizeof(RIFFChunk) + chunk->size - 4);
}

static void* getChunkData(RIFFChunk* chunk)
{
	// Type is also part of the chunk, but also data, remove it from the size
	return (char*)chunk + sizeof(RIFFChunk) - 4;
}

/**
 * Constructor - Initialize SDL3Mouse with window handle
 * @param window SDL3 window handle (required for mouse capture)
 */
SDL3Mouse::SDL3Mouse(SDL_Window* window)
	: Mouse(),
	  m_Window(window),
	  m_IsCaptured(false),
	  m_IsVisible(true),
	  m_LostFocus(false),           // GeneralsX @bugfix felipebraz 18/02/2026 Initialize focus state
	  m_nextFreeIndex(0),   // Fighter19 pattern: write position for new events
	  m_nextGetIndex(0),    // Fighter19 pattern: read position for events
	  m_LeftButtonDownTime(0),
	  m_RightButtonDownTime(0),
	  m_MiddleButtonDownTime(0),
	  m_LastFrameNumber(0),  // GeneralsX @bugfix felipebraz 18/02/2026 Initialize frame tracking
	  m_directionFrame(0),    // GeneralsX @bugfix BenderAI 22/02/2026 Initialize cursor direction frame
	  m_lastSetCursor(INVALID_MOUSE_CURSOR),
	  m_lastSetDirectionFrame(-1)
{
	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "DEBUG: SDL3Mouse::SDL3Mouse() created\n");

	// Initialize event buffer with SDL_EVENT_FIRST sentinel (means "empty" slot)
	// GeneralsX @refactor felipebraz 16/02/2026 Fighter19 pattern
	memset(m_eventBuffer, 0, sizeof(m_eventBuffer));

	m_LeftButtonDownPos.x = 0;
	m_LeftButtonDownPos.y = 0;
	m_RightButtonDownPos.x = 0;
	m_RightButtonDownPos.y = 0;
	m_MiddleButtonDownPos.x = 0;
	m_MiddleButtonDownPos.y = 0;
}

/**
 * Destructor
 */
SDL3Mouse::~SDL3Mouse(void)
{
	releaseCapture();
	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "DEBUG: SDL3Mouse::~SDL3Mouse() destroyed\n");
}

/**
 * Load cursor from ANI file (fighter19 pattern with RIFF parsing)
 * GeneralsX @bugfix BenderAI 22/02/2026 Port fighter19 cursor loading
 */
#ifdef __EMSCRIPTEN__
// GeneralsX @build dx8wasm - minimal .ico/.cur frame decoder for wasm (replaces the
// SDL3_image dependency, which isn't in the Emscripten build). The Generals cursors are
// classic Windows cursors: a BITMAPINFOHEADER DIB (typically 4-bit palettized, 32x32) whose
// height is 2x the real height (the top half is the XOR colour bitmap, the bottom half a
// 1-bit AND transparency mask), both stored bottom-up. Handles 1/4/8-bit palettized and
// 24/32-bit direct; returns an RGBA32 SDL_Surface, or NULL if the frame isn't a plain DIB.
// Boot-time hotspot accounting, emitted as two batched telemetry counters after
// initCursorResources (never per-cursor: 50+ records in one boot burst could flood the
// 1024-slot ring and invalidate every counter in its window). A regressed decoder that
// drops hotspots moves every cursor into hotspot_zero, which is what the gate
// (web-runtime/cursor-hotspot-test.mjs) asserts against.
static int g_gxCursorHotspotNonzero = 0;
static int g_gxCursorHotspotZero = 0;

static SDL_Surface* gx_decode_cur_frame(const void* data, int size)
{
	const Uint8* p = (const Uint8*)data;
	if (!p || size < 6 + 16 + 40) return NULL;
	const Uint16 type  = (Uint16)(p[2] | (p[3] << 8));         // 1 = .ico, 2 = .cur
	const Uint16 count = (Uint16)(p[4] | (p[5] << 8));
	if (count < 1) return NULL;
	const Uint8* e = p + 6;                                    // first ICONDIRENTRY
	// In a .cur entry these two WORDs are the HOTSPOT (which image pixel sits on the pointer);
	// in a .ico they are planes/bitcount and must be ignored. Dropping them anchored every
	// cursor at its top-left pixel -- the art sat ~15px off the true click point, since 50 of
	// the 52 shipped .ani frames declare a non-zero hotspot (most (15,15), the art's center).
	const Uint16 hotX = (Uint16)(e[4] | (e[5] << 8));
	const Uint16 hotY = (Uint16)(e[6] | (e[7] << 8));
	const Uint32 imgOff = (Uint32)(e[12] | (e[13] << 8) | (e[14] << 16) | (e[15] << 24));
	if ((int)imgOff + 40 > size) return NULL;
	const Uint8* dib = p + imgOff;
	if (dib[0] == 0x89 && dib[1] == 'P') return NULL;          // PNG frame — unsupported here
	const int   W    = (int)(dib[4] | (dib[5] << 8) | (dib[6] << 16) | (dib[7] << 24));
	const int   H2   = (int)(dib[8] | (dib[9] << 8) | (dib[10] << 16) | (dib[11] << 24));
	const int   bpp  = (int)(dib[14] | (dib[15] << 8));
	const Uint32 comp = (Uint32)(dib[16] | (dib[17] << 8) | (dib[18] << 16) | (dib[19] << 24));
	const int   H    = H2 / 2;
	if (W <= 0 || H <= 0 || W > 256 || H > 256 || comp != 0) return NULL;
	const int   nColors = (bpp <= 8) ? (1 << bpp) : 0;
	const Uint8* pal   = dib + 40;
	const Uint8* xorB  = pal + nColors * 4;
	const int   xorRow = ((W * bpp + 31) / 32) * 4;            // rows padded to 4 bytes
	const int   andRow = ((W + 31) / 32) * 4;
	const Uint8* andB  = xorB + (size_t)xorRow * H;
	if (andB + (size_t)andRow * H > p + size) return NULL;     // bounds
	SDL_Surface* surf = SDL_CreateSurface(W, H, SDL_PIXELFORMAT_RGBA32);
	if (!surf) return NULL;
	if (type == 2)
	{
		// Same contract SDL3_image fulfils on desktop: loadCursorFromFile reads these
		// properties (defaulting to 0) into SDL_CreateAnimatedCursor.
		SDL_PropertiesID props = SDL_GetSurfaceProperties(surf);
		SDL_SetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_X_NUMBER, hotX);
		SDL_SetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_Y_NUMBER, hotY);
	}
	Uint8* out = (Uint8*)surf->pixels;
	for (int y = 0; y < H; ++y)
	{
		const int srcY = H - 1 - y;                             // DIB is bottom-up
		const Uint8* xr = xorB + (size_t)srcY * xorRow;
		const Uint8* ar = andB + (size_t)srcY * andRow;
		Uint8* o = out + (size_t)y * surf->pitch;
		for (int x = 0; x < W; ++x)
		{
			const int andBit = (ar[x >> 3] >> (7 - (x & 7))) & 1;   // 1 => transparent
			Uint8 r = 0, g = 0, b = 0, a = 255;
			if (bpp == 32) { const Uint8* px = xr + x * 4; b = px[0]; g = px[1]; r = px[2]; a = px[3];
			                 if (a == 0 && !andBit) a = 255; }
			else if (bpp == 24) { const Uint8* px = xr + x * 3; b = px[0]; g = px[1]; r = px[2]; }
			else { int idx = (bpp == 8) ? xr[x]
			              : (bpp == 4) ? ((x & 1) ? (xr[x >> 1] & 0xF) : (xr[x >> 1] >> 4))
			              : ((xr[x >> 3] >> (7 - (x & 7))) & 1);
			       const Uint8* c = pal + idx * 4; b = c[0]; g = c[1]; r = c[2]; }
			if (andBit && bpp != 32) a = 0;
			o[x * 4 + 0] = r; o[x * 4 + 1] = g; o[x * 4 + 2] = b; o[x * 4 + 3] = a;
		}
	}
	return surf;
}
#endif

AnimatedCursor* SDL3Mouse::loadCursorFromFile(const char* filepath)
{
	File* file = TheFileSystem->openFile(filepath, File::READ | File::BINARY);
	if (!file)
	{
		DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Failed to open ANI cursor [%s]", filepath));
		return NULL;
	}

	// Read entire file and close it
	Int size  = file->size();
	char* file_buffer = file->readEntireAndClose();

	if (!file_buffer)
	{
		DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Failed to read ANI cursor [%s]", filepath));
		file->close();
		return NULL;
	}

	RIFFChunk *riff_header = (RIFFChunk*)file_buffer;
	if (riff_header->id != riff_id)
	{
		DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Not a RIFF file"));
		delete[] file_buffer;
		return NULL;
	}

	if(riff_header->type != acon_id) {
		DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Not an animated cursor file"));
		delete[] file_buffer;
		return NULL;
	}

	DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: loading %s", filepath));
	AnimatedCursor* cursor = new AnimatedCursor();

	RIFFChunk* chunk = (RIFFChunk*)((char*)file_buffer + sizeof(RIFFChunk));

	while (chunk != NULL && (char *)chunk < file_buffer + size && chunkFits(chunk, file_buffer + size))
	{
		if (chunk->id == anih_id)
		{
			if (chunk->size != sizeof(ANIHeader))
			{
				DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Invalid ANI header size"));
				delete cursor;
				delete[] file_buffer;
				return NULL;
			}

			ANIHeader *ani_header = (ANIHeader*)getChunkData(chunk);

			cursor->m_frameCount = ani_header->frames;
			cursor->m_frameRate = ani_header->displayRate;
		}
		else if (chunk->id == list_id && chunk->type == fram_id)
		{
			int frame_index = 0;
			int hot_spot_x = 0;
			int hot_spot_y = 0;
			bool has_hotspot = false;

			RIFFChunk *frame = (RIFFChunk*)((char *)chunk + sizeof(RIFFChunk));
			while (frame != NULL && (char *)frame < file_buffer + size && chunkFits(frame, file_buffer + size))
			{
				if (frame->id == icon_id)
				{
					const void *frame_buffer = getChunkData(frame);
					SDL_IOStream *io_stream = SDL_IOFromConstMem(frame_buffer, frame->size);
#ifdef __EMSCRIPTEN__
					// GeneralsX @build dx8wasm - decode the .ico/.cur frame ourselves; there's
					// no SDL3_image on wasm. The frame data begins at the embedded .ico ICONDIR.
					(void)io_stream;
					SDL_Surface *surface = cursor->m_frameSurfaces[frame_index] = gx_decode_cur_frame(frame_buffer, frame->size);
#else
					SDL_Surface *surface = cursor->m_frameSurfaces[frame_index] = IMG_LoadTyped_IO(io_stream, true, "ico");
#endif

					if (!surface)
					{
						DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Failed to load frame"));
						delete cursor;
						delete[] file_buffer;
						return NULL;
					}

					// Allow specifying the hot spot via properties on the surface
					SDL_PropertiesID props = SDL_GetSurfaceProperties(surface);
					if (!has_hotspot)
					{
						hot_spot_x = (int)SDL_GetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_X_NUMBER, 0);
						hot_spot_y = (int)SDL_GetNumberProperty(props, SDL_PROP_SURFACE_HOTSPOT_Y_NUMBER, 0);
						has_hotspot = true;
					}

					frame_index++;
				}

				if (frame_index >= MAX_2D_CURSOR_ANIM_FRAMES)
				{
					DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Too many frames"));
					break;
				}

				frame = getNextChunk(frame);
			}

			if (frame_index > 0)
			{
				cursor->m_frameCount = frame_index;
				const int clamped_rate = (cursor->m_frameRate > 0) ? cursor->m_frameRate : 4;
				const Uint32 frame_duration_ms = (Uint32)((clamped_rate * 1000) / 60);
				SDL_CursorFrameInfo frame_infos[MAX_2D_CURSOR_ANIM_FRAMES];
				SDL_Surface *first_surface = cursor->m_frameSurfaces[0];

				for (int i = 0; i < frame_index; ++i)
				{
					frame_infos[i].surface = cursor->m_frameSurfaces[i];
					frame_infos[i].duration = frame_duration_ms;
				}

				if (first_surface)
				{
					if (hot_spot_x < 0) hot_spot_x = 0;
					if (hot_spot_y < 0) hot_spot_y = 0;
					if (hot_spot_x >= first_surface->w) hot_spot_x = first_surface->w - 1;
					if (hot_spot_y >= first_surface->h) hot_spot_y = first_surface->h - 1;
				}

				// GeneralsX @bugfix felipebraz 28/04/2026 Use SDL native animated cursor to ensure frame playback.
// GeneralsX @build dx8wasm - upstream's WebGPU port skips animated cursors in the browser; the
// dx8wasm build decodes .ani frames itself (gx_decode_cur_frame) and keeps them animated.
#if !(defined(__EMSCRIPTEN__) && !defined(SAGE_GFX_DX8WASM))
				cursor->m_cursor = SDL_CreateAnimatedCursor(frame_infos, frame_index, hot_spot_x, hot_spot_y);
#endif
				if (!cursor->m_cursor)
				{
					DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: SDL_CreateAnimatedCursor failed [%s]", SDL_GetError()));
					// GeneralsX @bugfix BenderAI 11/05/2026 Fallback to static cursor when ANI animation fails.
					if (first_surface)
					{
						cursor->m_cursor = SDL_CreateColorCursor(first_surface, hot_spot_x, hot_spot_y);
					}
					if (!cursor->m_cursor)
					{
						DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: SDL_CreateColorCursor fallback failed [%s]", SDL_GetError()));
						delete cursor;
						delete[] file_buffer;
						return NULL;
					}
				}

				#ifdef __EMSCRIPTEN__
				// The cursor exists past every failure path; classify its hotspot.
				if (hot_spot_x || hot_spot_y) ++g_gxCursorHotspotNonzero;
				else                          ++g_gxCursorHotspotZero;
				#endif
			}

			break;
		}
		else
		{
			DEBUG_LOG(("SDL3Mouse::loadCursorFromFile: Unhandled chunk"));
		}
		chunk = getNextChunk(chunk);
	}

#ifdef _DEBUG
	size_t loaded_frames = 0;
	for (int i = 0; i < MAX_2D_CURSOR_ANIM_FRAMES; i++)
	{
		if (cursor->m_frameSurfaces[i])
			loaded_frames++;
	}

	// DEBUG_ASSERTCRASH(loaded_frames == cursor->m_frameCount, ("Loaded frames do not match header"));
#endif

	delete[] file_buffer;
	return cursor;
}

/**
 * Initialize mouse subsystem
 */
void SDL3Mouse::init(void)
{
	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "INFO: SDL3Mouse::init()\n");

	// Call parent init (loads cursor info from INI, etc.)
	Mouse::init();

	// SDL3 always reports absolute window pixel coordinates (not deltas).
	// Without this flag, Mouse::processMouseEvent() uses MOUSE_MOVE_RELATIVE mode
	// and ADDS the incoming coordinate to the current tracked position, causing the
	// internal cursor to drift infinitely away from the visible cursor.
	// fighter19 / Win32Mouse both set this; we MUST too.
	// GeneralsX @bugfix felipebraz 21/02/2026 Fix mouse click never registering on UI
	m_inputMovesAbsolute = TRUE;

	// Show cursor by default
	SDL_ShowCursor();
	m_IsVisible = true;

	// Clear event buffer - Fighter19 pattern
	// GeneralsX @refactor felipebraz 16/02/2026
	memset(m_eventBuffer, 0, sizeof(m_eventBuffer));
	m_nextFreeIndex = 0;
	m_nextGetIndex = 0;

	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "INFO: SDL3Mouse::init() complete\n");
}

/**
 * Reset mouse to default state
 */
void SDL3Mouse::reset(void)
{
	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "DEBUG: SDL3Mouse::reset()\n");

	Mouse::reset();

	releaseCapture();
	SDL_ShowCursor();
	m_IsVisible = true;

	m_lastSetCursor = INVALID_MOUSE_CURSOR;
	m_lastSetDirectionFrame = -1;

	// Clear event buffer - Fighter19 pattern
	// GeneralsX @refactor felipebraz 16/02/2026
	memset(m_eventBuffer, 0, sizeof(m_eventBuffer));
	m_nextFreeIndex = 0;
	m_nextGetIndex = 0;
}

/**
 * Update mouse state (called per-frame)
 */
void SDL3Mouse::update(void)
{
	// Call parent update (processes events, updates m_currMouse)
	Mouse::update();
}

/**
 * Initialize cursor resources (load cursor images from ANI files)
 * GeneralsX @bugfix BenderAI 22/02/2026 Port fighter19 cursor loading
 */
#ifdef __EMSCRIPTEN__
// GeneralsX @build dx8wasm - this install ships no Data/Cursors/*.ani art (none in the .big
// archives, none loose), and there's no SDL3_image on wasm to decode .ico frames anyway — so
// the game's cursors never loaded and the pointer was stuck on the browser default arrow,
// unchanging in every context. Map each game cursor TYPE to the closest built-in SDL/browser
// system cursor (rendered as a CSS cursor) so the pointer at least switches contextually:
// crosshair over targets, move over terrain, hand to select/enter, no-entry when invalid.
static SDL_Cursor* gx_system_cursor_for(Int cursor)
{
	SDL_SystemCursor id;
	switch (cursor)
	{
		// targeting / attack / fire / place-explosive / superweapon -> crosshair
		case Mouse::CROSS:
		case Mouse::ATTACK_OBJECT:
		case Mouse::FORCE_ATTACK_OBJECT:
		case Mouse::FORCE_ATTACK_GROUND:
		case Mouse::ATTACKMOVETO:
		case Mouse::SNIPE_VEHICLE:
		case Mouse::LASER_GUIDED_MISSILES:
		case Mouse::TANKHUNTER_TNT_ATTACK:
		case Mouse::STAB_ATTACK:
		case Mouse::BUILD_PLACEMENT:
		case Mouse::PLACE_REMOTE_CHARGE:
		case Mouse::PLACE_TIMED_CHARGE:
		case Mouse::FIRE_FLAME:
		case Mouse::FIRE_BOMB:
		case Mouse::PARTICLE_UPLINK_CANNON:
#ifdef ALLOW_SURRENDER
		case Mouse::FIRE_TRANQ_DARTS:
		case Mouse::FIRE_STUN_BULLETS:
#endif
			id = SDL_SYSTEM_CURSOR_CROSSHAIR; break;

		// move / rally / dock / waypoint / edge-scroll -> move
		case Mouse::MOVETO:
		case Mouse::SET_RALLY_POINT:
		case Mouse::SCROLL:
		case Mouse::DOCK:
		case Mouse::WAYPOINT:
			id = SDL_SYSTEM_CURSOR_MOVE; break;

		// select / enter / repair / capture / hack / beacon / special action -> hand
		case Mouse::SELECTING:
		case Mouse::ENTER_FRIENDLY:
		case Mouse::ENTER_AGGRESSIVELY:
		case Mouse::GET_REPAIRED:
		case Mouse::GET_HEALED:
		case Mouse::DO_REPAIR:
		case Mouse::RESUME_CONSTRUCTION:
		case Mouse::CAPTUREBUILDING:
		case Mouse::DEFECTOR:
		case Mouse::HACK:
		case Mouse::DISGUISE_AS_VEHICLE:
		case Mouse::PLACE_BEACON:
#ifdef ALLOW_DEMORALIZE
		case Mouse::DEMORALIZE:
#endif
#ifdef ALLOW_SURRENDER
		case Mouse::PICK_UP_PRISONER:
		case Mouse::RETURN_TO_PRISON:
#endif
			id = SDL_SYSTEM_CURSOR_POINTER; break;

		// invalid / out-of-range -> no-entry
		case Mouse::INVALID_BUILD_PLACEMENT:
		case Mouse::GENERIC_INVALID:
		case Mouse::STAB_ATTACK_INVALID:
		case Mouse::PLACE_CHARGE_INVALID:
		case Mouse::OUTRANGE:
			id = SDL_SYSTEM_CURSOR_NOT_ALLOWED; break;

		// NORMAL, ARROW, and anything unlisted -> default arrow
		default:
			id = SDL_SYSTEM_CURSOR_DEFAULT; break;
	}
	return SDL_CreateSystemCursor(id);
}
#endif

void SDL3Mouse::initCursorResources(void)
{
	for (Int cursor=FIRST_CURSOR; cursor<NUM_MOUSE_CURSORS; cursor++)
	{
		for (Int direction=0; direction<m_cursorInfo[cursor].numDirections; direction++)
		{	if (!cursorResources[cursor][direction] && !m_cursorInfo[cursor].textureName.isEmpty())
			{	//this cursor has never been loaded before.
				char resourcePath[256];
				//Check if this is a directional cursor
				if (m_cursorInfo[cursor].numDirections > 1)
					sprintf(resourcePath,"Data/Cursors/%s%d.ani",m_cursorInfo[cursor].textureName.str(),direction);
				else
					sprintf(resourcePath,"Data/Cursors/%s.ani",m_cursorInfo[cursor].textureName.str());

				cursorResources[cursor][direction]=loadCursorFromFile(resourcePath);
#ifdef __EMSCRIPTEN__
				// Real .ani art decoded? else fall back to a built-in system cursor for this
				// type so the pointer still switches contextually.
				if (!cursorResources[cursor][direction])
				{
					AnimatedCursor* ac = new AnimatedCursor();
					ac->m_cursor = gx_system_cursor_for(cursor);
					cursorResources[cursor][direction] = ac;
				}
#else
				DEBUG_ASSERTCRASH(cursorResources[cursor][direction], ("MissingCursor %s\n",resourcePath));
#endif
			}
		}
	}
#ifdef __EMSCRIPTEN__
	// Deltas since the last emit (counters are deltas, and this function can run again for
	// late-loaded cursors); suppressed when zero so the records only exist when they say something.
	if (g_gxCursorHotspotNonzero) { dx8wasm_tel_counter("cursor.hotspot_nonzero", g_gxCursorHotspotNonzero); g_gxCursorHotspotNonzero = 0; }
	if (g_gxCursorHotspotZero)    { dx8wasm_tel_counter("cursor.hotspot_zero",    g_gxCursorHotspotZero);    g_gxCursorHotspotZero = 0; }
#endif

	// GeneralsX @bugfix felipebraz 16/10/2026 Log cursor initialization status to console
	if (cursorResources[NORMAL][0] && cursorResources[NORMAL][0]->m_cursor)
	{
		fprintf(stderr, "[CURSOR] Default normal cursor loaded successfully\n");
		fflush(stderr);
	}
	else
	{
		fprintf(stderr, "[CURSOR] WARNING: Default normal cursor failed to load!\n");
		fflush(stderr);
	}
}

/**
 * Set mouse cursor type
 * GeneralsX @bugfix BenderAI 22/02/2026 Implement cursor animation and selection
 */
void SDL3Mouse::setCursor(MouseCursor cursor)
{
	// extend
	Mouse::setCursor( cursor );

	if (m_LostFocus)  // GeneralsX @bugfix BenderAI 22/02/2026 Fix case: m_LostFocus not m_lostFocus
		return;	//stop messing with mouse cursor if we don't have focus.

	setCursorDirection(cursor);

// GeneralsX @build dx8wasm - WebGPU port only: the dx8wasm build (OffscreenCanvas on a pthread)
// never relied on SDL mouse focus to set cursors, and gating on it could freeze the cursor.
#if defined(__EMSCRIPTEN__) && !defined(SAGE_GFX_DX8WASM)
	// Emscripten's SDL_SetCursor is a no-op until the canvas has mouse focus; do not cache m_lastSetCursor before then.
	if (SDL_GetMouseFocus() == nullptr)
	{
		return;
	}
#endif

	if (cursor == m_lastSetCursor && m_directionFrame == m_lastSetDirectionFrame)
	{
		return; // Avoid redundant OS cursor sets
	}

	m_lastSetCursor = cursor;
	m_lastSetDirectionFrame = m_directionFrame;

	bool bUseDefaultCursor = false;
	if (cursor == NONE || !m_visible)
	{
		bUseDefaultCursor = true;
	}
	else
	{
		AnimatedCursor* currentCursor = cursorResources[cursor][m_directionFrame];
		if (currentCursor && currentCursor->m_cursor)
		{
			SDL_SetCursor(currentCursor->m_cursor);
		}
		else
		{
			bUseDefaultCursor = true;
		}
	}

	if (bUseDefaultCursor)
	{
		if (cursorResources[NORMAL][0] && cursorResources[NORMAL][0]->m_cursor)
		{
			SDL_SetCursor(cursorResources[NORMAL][0]->m_cursor);
		}
		else
		{
			// Fallback to SDL's default cursor in case of failure
			// This is to avoid crashing in case of case sensitivity issues
			SDL_SetCursor(SDL_GetDefaultCursor());
		}
	}

	// save current cursor
	m_currentCursor = cursor;
}

void SDL3Mouse::draw(void)
{
	setCursor(m_currentCursor);

	// GeneralsX @bugfix fullhead 27/12/2026 Draw cursor text and hover tooltips like W3DMouse, SDL only draws the cursor image.
	drawCursorText();
	if (m_IsVisible && isCursorInside())
		drawTooltip();
}

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

void SDL3Mouse::setCursorDirection(MouseCursor cursor)
{
	Coord2D offset = {0, 0};
	//Check if we have a directional cursor that needs different images for each direction
	if (m_cursorInfo[cursor].numDirections > 1 && TheInGameUI && TheInGameUI->isScrolling())
	{
		offset = TheInGameUI->getScrollAmount();
		if (offset.x || offset.y)
		{
			offset.normalize();
			Real theta = atan2(offset.y, offset.x);
			theta = fmod(theta+M_PI*2,M_PI*2);
			Int numDirections=m_cursorInfo[m_currentCursor].numDirections;
			//Figure out which of our predrawn cursor orientations best matches the
			//actual cursor direction.  Frame 0 is assumed to point right and continue
			//clockwise.
			m_directionFrame=(Int)(theta/(2.0f*M_PI/(Real)numDirections)+0.5f);
			if (m_directionFrame >= numDirections)
				m_directionFrame = 0;
		}
		else
		{
			m_directionFrame=0;
		}
	}
	else
		m_directionFrame = 0;
}

/**
 * Set cursor visibility
 * GeneralsX @bugfix BenderAI 07/03/2026 - On SDL3, the cursor IS the SDL system cursor
 * (no W3D rendering). We must always tell the parent that cursor is visible, otherwise
 * setCursor() checks !m_visible and falls back to NORMAL cursor for all types (attack,
 * move, etc. all show the same default cursor).
 */
void SDL3Mouse::setVisibility(Bool visible)
{
	// Always tell parent cursor is visible so setCursor() selects the correct cursor type.
	// On Windows, setVisibility(FALSE) hides OS cursor so W3D draws its own. On SDL3
	// there is no W3D cursor rendering, so m_visible must stay TRUE.
	Mouse::setVisibility(TRUE);
	m_IsVisible = visible;

	// Always keep SDL cursor visible since it's the only cursor renderer.
	SDL_ShowCursor();
}

/**
 * Handle window losing focus
 */
void SDL3Mouse::loseFocus()
{
	// GeneralsX @bugfix khiziresmars 20/12/2026 Block cursor capture while unfocused, as Win32Mouse does; without this a pointer
	// entering the background window re-captured the cursor and edge-scrolled the camera.
	Mouse::loseFocus();
	m_LostFocus = true;           // GeneralsX @bugfix felipebraz 18/02/2026 Set focus flag
	releaseCapture();
}

/**
 * Handle window regaining focus
 */
void SDL3Mouse::regainFocus()
{
	// GeneralsX @bugfix khiziresmars 20/12/2026 Lift the focus block set in loseFocus().
	Mouse::regainFocus();
	m_LostFocus = false;          // GeneralsX @bugfix felipebraz 18/02/2026 Clear focus flag
	// Capture may be re-enabled by game logic
}

/**
 * Capture mouse (confine to window)
 */
void SDL3Mouse::capture(void)
{
	if (!m_Window || m_IsCaptured) {
		return;
	}

	// SDL3: Capture mouse to window
	SDL_CaptureMouse(true);

	// SDL3: Grab mouse (confine to window)
	SDL_SetWindowMouseGrab(m_Window, true);

	m_IsCaptured = true;

	// @fix Notify base class so isCursorCaptured() returns true.
	// This is required for edge scrolling (canScrollAtScreenEdge checks isCursorCaptured).
	onCursorCaptured(true);
}

/**
 * Release mouse capture
 */
void SDL3Mouse::releaseCapture(void)
{
	if (!m_IsCaptured) {
		return;
	}

	SDL_CaptureMouse(false);
	if (m_Window) {
		// GeneralsX @bugfix fbraz3 27/12/2026 Preserve mouse grab when SagePatch Scroll Lock is active.
		const bool keepGrab = SDL_GetBooleanProperty(
			SDL_GetWindowProperties(m_Window),
			"generalsx.sagepatch.cursor_locked",
			false);
		if (!keepGrab) {
			SDL_SetWindowMouseGrab(m_Window, false);
		}
	}

	m_IsCaptured = false;

	// @fix Notify base class so isCursorCaptured() returns false.
	onCursorCaptured(false);
}

/**
 * Get next mouse event from buffer
 * Called by Mouse::update() in parent class
 * Fighter19 pattern: check for SDL_EVENT_FIRST sentinel (value 0 = empty)
 *
 * @param result Output MouseIO structure
 * @param flush If true, flush all events
 * @return MOUSE_OK if event retrieved, MOUSE_NONE if buffer empty
 */
UnsignedByte SDL3Mouse::getMouseEvent(MouseIO *result, Bool flush)
{
	// Check if buffer is empty: if event type is SDL_EVENT_FIRST (0), slot is empty
	// GeneralsX @refactor felipebraz 16/02/2026 Fighter19 pattern: raw SDL_Event with sentinel
	if (m_eventBuffer[m_nextGetIndex].type == SDL_EVENT_FIRST) {
		return MOUSE_NONE;
	}

	// Translate SDL_Event to MouseIO
	// GeneralsX @refactor felipebraz 16/02/2026 Use unified translateEvent()
	translateEvent(m_nextGetIndex, result);

	// Mark this slot as empty (sentinel)
	m_eventBuffer[m_nextGetIndex].type = SDL_EVENT_FIRST;

	// Advance read position (circular buffer)
	m_nextGetIndex = (m_nextGetIndex + 1) % MAX_SDL3_MOUSE_EVENTS;

	return MOUSE_OK;
}

/**
 * Add SDL3 mouse motion event to buffer (LEGACY - being phased out)
 * Refactored to use unified addSDLEvent() internally
 * GeneralsX @refactor felipebraz 16/02/2026 Transitioning to Fighter19 model
 */
void SDL3Mouse::addSDL3MouseMotionEvent(const SDL_MouseMotionEvent& event)
{
	// Wrap in SDL_Event and call unified handler
	SDL_Event sdlEvent;
	memset(&sdlEvent, 0, sizeof(sdlEvent));
	sdlEvent.type = SDL_EVENT_MOUSE_MOTION;
	sdlEvent.motion = event;
	addSDLEvent(&sdlEvent);
}

/**
 * Add SDL3 mouse button event to buffer (LEGACY - being phased out)
 * Refactored to use unified addSDLEvent() internally
 * GeneralsX @refactor felipebraz 16/02/2026 Transitioning to Fighter19 model
 */
void SDL3Mouse::addSDL3MouseButtonEvent(const SDL_MouseButtonEvent& event)
{
	// Wrap in SDL_Event and call unified handler
	SDL_Event sdlEvent;
	memset(&sdlEvent, 0, sizeof(sdlEvent));
	sdlEvent.type = event.down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
	sdlEvent.button = event;
	addSDLEvent(&sdlEvent);
}

/**
 * Add SDL3 mouse wheel event to buffer (LEGACY - being phased out)
 * Refactored to use unified addSDLEvent() internally
 * GeneralsX @refactor felipebraz 16/02/2026 Transitioning to Fighter19 model
 */
void SDL3Mouse::addSDL3MouseWheelEvent(const SDL_MouseWheelEvent& event)
{
	// Wrap in SDL_Event and call unified handler
	SDL_Event sdlEvent;
	memset(&sdlEvent, 0, sizeof(sdlEvent));
	sdlEvent.type = SDL_EVENT_MOUSE_WHEEL;
	sdlEvent.wheel = event;
	addSDLEvent(&sdlEvent);
}

/**
 * Translate SDL3 motion event to MouseIO
 */
void SDL3Mouse::translateMotionEvent(const SDL_MouseMotionEvent& event, MouseIO *result)
{
	result->pos.x = (Int)event.x;
	result->pos.y = (Int)event.y;
	result->deltaPos.x = (Int)event.xrel;
	result->deltaPos.y = (Int)event.yrel;
	// GeneralsX @bugfix felipebraz 18/02/2026 Normalize timestamp to milliseconds (SDL3 uses nanoseconds)
	result->time = (Uint32)(event.timestamp / 1000000);

	// No button state change on motion
	result->leftState = MBS_None;
	result->rightState = MBS_None;
	result->middleState = MBS_None;
	result->wheelPos = 0;
}

/**
 * Translate SDL3 button event to MouseIO
 */
void SDL3Mouse::translateButtonEvent(const SDL_MouseButtonEvent& event, MouseIO *result)
{
	result->pos.x = (Int)event.x;
	result->pos.y = (Int)event.y;
	result->deltaPos.x = 0;
	result->deltaPos.y = 0;
	// GeneralsX @bugfix felipebraz 18/02/2026 Normalize timestamp to milliseconds (SDL3 uses nanoseconds)
	result->time = (Uint32)(event.timestamp / 1000000);
	result->wheelPos = 0;

	// Initialize all button states to None
	result->leftState = MBS_None;
	result->rightState = MBS_None;
	result->middleState = MBS_None;

	// GeneralsX @bugfix felipebraz 18/02/2026 Initialize frame tracking for replay determinism
	result->leftFrame = 0;
	result->rightFrame = 0;
	result->middleFrame = 0;

	MouseButtonState state = event.down ? MBS_Down : MBS_Up;

	// GeneralsX @bugfix BenderAI 17/02/2026 Debug mouse button events
	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "[MOUSE] Button event: button=%d state=%s pos=(%d,%d)\n",
	//	event.button, event.down ? "DOWN" : "UP", (Int)event.x, (Int)event.y);

	// Get current frame for replay determinism
	// GeneralsX @bugfix felipebraz 18/02/2026 Use game frame instead of timestamp
	UnsignedInt currentFrame = (TheGameLogic) ? TheGameLogic->getFrame() : 1;

	// Map SDL3 button to MouseIO button
	switch (event.button) {
		case SDL_BUTTON_LEFT:
			// GeneralsX @bugfix BenderAI 07/03/2026 Only detect double-click on DOWN events
			// (matching right/middle button logic). Without this check, rapid clicks cause
			// UP events with clicks>=2 to become MBS_DoubleClick, which GadgetPushButton
			// doesn't handle, leaving buttons stuck in WIN_STATE_SELECTED (white overlay).
			if (event.down && event.clicks >= 2) {
				result->leftState = MBS_DoubleClick;
			} else {
				result->leftState = state;
			}
			result->leftFrame = currentFrame;  // GeneralsX @bugfix felipebraz 18/02/2026 Track frame for replay
			break;

		case SDL_BUTTON_RIGHT:
			// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
			// fprintf(stderr, "[MOUSE] Right button: %s\n", event.down ? "DOWN" : "UP");
			// GeneralsX @bugfix felipebraz 18/02/2026 Use native SDL3 clicks for right button too
			if (event.down && event.clicks >= 2) {
				result->rightState = MBS_DoubleClick;
				// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
				// fprintf(stderr, "[MOUSE] Right double-click detected (clicks=%d)\n", event.clicks);
			} else {
				result->rightState = state;
			}
			result->rightFrame = currentFrame;  // GeneralsX @bugfix felipebraz 18/02/2026 Track frame for replay
			break;

		case SDL_BUTTON_MIDDLE:
			// GeneralsX @bugfix felipebraz 18/02/2026 Support double-click for middle button
			if (event.down && event.clicks >= 2) {
				result->middleState = MBS_DoubleClick;
			} else {
				result->middleState = state;
			}
			result->middleFrame = currentFrame;  // GeneralsX @bugfix felipebraz 18/02/2026 Track frame for replay
			break;
	}
}

/**
 * Translate SDL3 wheel event to MouseIO
 */
void SDL3Mouse::translateWheelEvent(const SDL_MouseWheelEvent& event, MouseIO *result)
{
	// SDL3 mouse position not provided in wheel event, get current position
	float mouseX, mouseY;
	SDL_GetMouseState(&mouseX, &mouseY);

	result->pos.x = (Int)mouseX;
	result->pos.y = (Int)mouseY;
	result->deltaPos.x = 0;
	result->deltaPos.y = 0;
	// GeneralsX @bugfix felipebraz 18/02/2026 Normalize timestamp to milliseconds (SDL3 uses nanoseconds)
	result->time = (Uint32)(event.timestamp / 1000000);

	// SDL3 wheel: positive = up/away, negative = down/toward user
	// Multiply by MOUSE_WHEEL_DELTA (120) to match Windows behavior
	// GeneralsX @bugfix msmesoft 17/06/2026 macOS "natural scrolling" makes SDL
	// flag the wheel values as SDL_MOUSEWHEEL_FLIPPED; invert them so the in-game
	// scroll direction matches the Windows convention regardless of the OS setting.
	float wheelY = event.y;
	if (event.direction == SDL_MOUSEWHEEL_FLIPPED)
		wheelY = -wheelY;
	result->wheelPos = (Int)(wheelY * MOUSE_WHEEL_DELTA);

	result->leftState = MBS_None;
	result->rightState = MBS_None;
	result->middleState = MBS_None;
}

/**
 * Scale raw SDL3 window coordinates to game internal resolution.
 * This is CRITICAL for correct hit-testing: the game's UI layout is based on
 * its internal resolution (e.g. 800x600), but SDL reports window coordinates
 * relative to the actual window size (e.g. 1920x1080). Without scaling, clicks
 * land at the wrong position and the game ignores them.
 *
 * Port of fighter19's scaleMouseCoordinates() - direct adaptation.
 *
 * GeneralsX @bugfix felipebraz 20/02/2026 Fix mouse click coordinates not matching UI layout
 */
void SDL3Mouse::scaleMouseCoordinates(float rawX, float rawY, Uint32 windowID, int& scaledX, int& scaledY)
{
	SDL_Window* window = SDL_GetWindowFromID(windowID);
	if (!window || !TheDisplay) {
		scaledX = static_cast<int>(rawX);
		scaledY = static_cast<int>(rawY);
		return;
	}

	int windowWidth = 0, windowHeight = 0;
	SDL_GetWindowSize(window, &windowWidth, &windowHeight);

	if (windowWidth <= 0 || windowHeight <= 0) {
		scaledX = static_cast<int>(rawX);
		scaledY = static_cast<int>(rawY);
		return;
	}

	int internalWidth  = TheDisplay->getWidth();
	int internalHeight = TheDisplay->getHeight();
	if (internalWidth <= 0 || internalHeight <= 0) {
		scaledX = static_cast<int>(rawX);
		scaledY = static_cast<int>(rawY);
		return;
	}

	float viewportX = 0.0f;
	float viewportY = 0.0f;
	float viewportWidth = static_cast<float>(windowWidth);
	float viewportHeight = static_cast<float>(windowHeight);
	int pbX, pbY, pbW, pbH;
	if (TheDisplay->getViewportRect(pbX, pbY, pbW, pbH)) {
		// GeneralsX @bugfix Copilot 06/09/2026 Recreate the renderer's aspect-fit rectangle directly
		// in SDL logical window coordinates. The cached viewport is derived from physical pixels and
		// rounded to integers; converting it back before mapping Retina input can shift edge hit tests.
		const float gameAspect = static_cast<float>(internalWidth) / static_cast<float>(internalHeight);
		const float windowAspect = viewportWidth / viewportHeight;
		if (windowAspect > gameAspect) {
			viewportWidth = viewportHeight * gameAspect;
			viewportX = (static_cast<float>(windowWidth) - viewportWidth) * 0.5f;
		} else if (windowAspect < gameAspect) {
			viewportHeight = viewportWidth / gameAspect;
			viewportY = (static_cast<float>(windowHeight) - viewportHeight) * 0.5f;
		}
	}

	float localX = rawX - viewportX;
	float localY = rawY - viewportY;
	if (localX < 0.0f) localX = 0.0f;
	if (localX > viewportWidth) localX = viewportWidth;
	if (localY < 0.0f) localY = 0.0f;
	if (localY > viewportHeight) localY = viewportHeight;

	scaledX = static_cast<int>(localX * static_cast<float>(internalWidth) / viewportWidth);
	scaledY = static_cast<int>(localY * static_cast<float>(internalHeight) / viewportHeight);
}

/**
 * Add raw SDL_Event to mouse event buffer
 * Fighter19 pattern: unified method that accepts any SDL_Event
 * Called by SDL3GameEngine::serviceWindowsOS() directly from event loop
 *
 * @param event Raw SDL_Event from SDL_PollEvent()
 *
 * GeneralsX @refactor felipebraz 16/02/2026 Fighter19 event model
 */
void SDL3Mouse::addSDLEvent(SDL_Event *event)
{
	if (!event) {
		return;
	}

	// Filter only mouse-related events
	if (event->type != SDL_EVENT_MOUSE_MOTION &&
	    event->type != SDL_EVENT_MOUSE_BUTTON_DOWN &&
	    event->type != SDL_EVENT_MOUSE_BUTTON_UP &&
	    event->type != SDL_EVENT_MOUSE_WHEEL) {
		return;  // Not a mouse event, ignore
	}

	// Check if buffer is full
	UnsignedInt nextFreeIndex = (m_nextFreeIndex + 1) % MAX_SDL3_MOUSE_EVENTS;
	if (nextFreeIndex == m_nextGetIndex) {
		// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
		// fprintf(stderr, "WARNING: SDL3Mouse::addSDLEvent() buffer full (dropped event)\n");
#ifdef __EMSCRIPTEN__
		// GeneralsX @build dx8wasm - OPEN-ITEMS §0p: a press dropped here never reaches
		// input.sdl_left_down below, so without this it looks like SDL never saw it.
		dx8wasm_tel_counter("input.sdl_ring_full_dropped", 1);
		if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN && event->button.button == SDL_BUTTON_LEFT)
			dx8wasm_tel_counter("input.sdl_left_down_dropped", 1);
#endif
		return;
	}

#ifdef __EMSCRIPTEN__
	// GeneralsX @build dx8wasm - input-loss diagnosis (OPEN-ITEMS §0o): the first hop a click takes.
	// Paired with input.wm_left_down / input.wm_left_down_used (GameWindowManager) and the
	// per-second gui.* gauges (GameClient) so a "mouse does nothing" report says WHICH hop dropped it.
	if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN && event->button.button == SDL_BUTTON_LEFT)
		dx8wasm_tel_counter("input.sdl_left_down", 1);
#endif
	// Copy entire event to buffer
	m_eventBuffer[m_nextFreeIndex] = *event;

	// GeneralsX @bugfix BenderAI 18/02/2026 Temporarily disable debug logging (Phase 1.8)
	// fprintf(stderr, "DEBUG: SDL3Mouse::addSDLEvent() type=%u index=%u\n", event->type, m_nextFreeIndex);

	// Advance write position (circular buffer)
	m_nextFreeIndex = nextFreeIndex;
}

/**
 * Translate SDL_Event at given buffer index to MouseIO
 * Unified translation method that handles all mouse event types
 *
 * @param eventIndex Index in m_eventBuffer to translate
 * @param result Output MouseIO structure
 *
 * GeneralsX @refactor felipebraz 16/02/2026 Unified translation
 */
void SDL3Mouse::translateEvent(UnsignedInt eventIndex, MouseIO *result)
{
	if (eventIndex >= MAX_SDL3_MOUSE_EVENTS || !result) {
		return;
	}

	const SDL_Event& event = m_eventBuffer[eventIndex];

	// Raw SDL logical window coordinates and window ID, extracted per event type.
	float rawX = 0.0f, rawY = 0.0f;
	Uint32 windowID = 0;

	// Switch on event type and delegate to appropriate translation method
	switch (event.type) {
		case SDL_EVENT_MOUSE_MOTION:
			translateMotionEvent(event.motion, result);
			rawX     = event.motion.x;
			rawY     = event.motion.y;
			windowID = event.motion.windowID;
			break;
		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP:
			translateButtonEvent(event.button, result);
			rawX     = event.button.x;
			rawY     = event.button.y;
			windowID = event.button.windowID;
			break;
		case SDL_EVENT_MOUSE_WHEEL:
			translateWheelEvent(event.wheel, result);
			rawX     = event.wheel.mouse_x;
			rawY     = event.wheel.mouse_y;
			windowID = event.wheel.windowID;
			break;
		default:
			// Should not happen (sentinel value)
			memset(result, 0, sizeof(*result));
			return;
	}

	// Scale from SDL logical window space to game internal resolution.
	// GeneralsX @bugfix felipebraz 20/02/2026 Without this, UI hit-testing fails because
	// the game checks clicks against its internal resolution (e.g. 800x600) but SDL
	// reports coordinates in the current window coordinate space.
	int scaledX = 0, scaledY = 0;
	scaleMouseCoordinates(rawX, rawY, windowID, scaledX, scaledY);
	result->pos.x = scaledX;
	result->pos.y = scaledY;
}

#endif // !_WIN32
