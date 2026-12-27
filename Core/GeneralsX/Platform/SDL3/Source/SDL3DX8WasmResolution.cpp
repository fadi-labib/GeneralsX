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
//  SDL3DX8WasmResolution.cpp
//  Keeps the engine's resolution equal to the browser viewport, at boot and on every resize
//  (dx8wasm browser build; called from SDL3Main.cpp, GameEngine.cpp and the page's web/game-keys.js)
//
////////////////////////////////////////////////////////////////////////////////

#if defined(SAGE_GFX_DX8WASM) && defined(RTS_ZEROHOUR)

#include "Common/GameDefines.h"
#include "Common/GlobalData.h"
#include "Common/Money.h"
#include "Common/NameKeyGenerator.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "GameClient/ControlBar.h"
#include "GameClient/Display.h"
#include "GameClient/GadgetStaticText.h"
#include "GameClient/GameText.h"
#include "GameClient/GameWindowManager.h"
#include "GameClient/GameWindowTransitions.h"
#include "GameClient/GUICallbacks.h"
#include "GameClient/HeaderTemplate.h"
#include "GameClient/InGameUI.h"
#include "GameClient/Mouse.h"
#include "GameClient/Shell.h"
#include "GameClient/View.h"
#include "GameClient/WindowLayout.h"
#include "GameLogic/GameLogic.h"

#include <SDL3/SDL.h>
#include <emscripten.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern SDL_Window *TheSDL3Window;
extern int __argc;
extern char **__argv;

// Same rule as buildFilteredResolutions() in W3DDisplay.cpp.
static Int clampWidthToAspectBand(Int w, Int h)
{
	const Int minW = h * 4 / 3;
	const Int maxW = h * 16 / 9;
	return w < minW ? minW : (w > maxW ? maxW : w);
}

// web/game-keys.js queues gx_request_render_resolution(innerWidth, innerHeight) -- debounced,
// on every window resize AND every fullscreenchange -- so the engine's internal resolution
// follows the real viewport (windowed or fullscreen) instead of CSS-scaling a boot-time image.
//
// Two functions, not one, because of WHERE each is allowed to run. DOM events fire on the
// browser's main JS thread; -sPROXY_TO_PTHREAD=1 (emscripten.cmake) runs main() -- and the GL
// context setDisplayMode ultimately touches -- on a SEPARATE worker thread. Calling straight into
// setDisplayMode from the DOM handler crashes (`unreachable`, confirmed by direct repro).
// gx_request_render_resolution is trivial and thread-agnostic (stores two ints);
// gx_apply_pending_render_resolution does the real work and is only ever called from
// wasm_engine_frame (GameEngine.cpp), which IS the correct worker thread.
//
// Why the apply is NOT simply the Options menu's resolution sequence (the 2026-08-28 pass-3
// regression, docs/archive/RESULTS-2026-08-28-fullscreen-native-resolution-findings.md): OptionsMenu.cpp
// runs setDisplayMode + TheShell->recreateWindowLayouts() + TheInGameUI->recreateControlBar(),
// and that sequence is only ever reachable from the top-level main menu -- in a match the
// resolution combo is disabled (OptionsMenu.cpp, `comboBoxResolution->winEnable(FALSE)`), and
// the shell stack there is exactly [MainMenu]. Fired anywhere else it breaks things the menu path
// never exercises:
//   * recreateWindowLayouts() destroys every screen on the shell stack and re-pushes them by
//     filename, which re-runs each screen's init callback. The stack is deliberately KEPT during
//     a match (Shell::hideShell's own comment), so mid-match this re-runs MainMenuInit ->
//     TheShell->showShellMap(TRUE) -> "we're in some other kind of game, clear it out" ->
//     TheGameLogic->exitGame() + MSG_NEW_GAME(GAME_SHELL): the player's match is torn down and
//     the shell map loads. That is the "game resets like going from fullscreen to window".
//   * recreateControlBar() alone rebuilds ControlBar.wnd without the per-match setup
//     GameLogic::startNewGame does afterwards (setControlBarSchemeByPlayer +
//     initSpecialPowershortcutBar + ShowControlBar); the result, reproduced headlessly, is the HUD
//     frame gone and its gadgets scattered over the terrain.
// So the apply branches on context. In the shell (no game, or the shell-map game): the full
// Options-menu sequence, which is what repositions already-built menu screens. In a real match:
// only the HUD is rebuilt (with the match-start setup), and the shell rebuild is deferred until
// the shell game is back -- its screens are hidden meanwhile, so nothing stale is ever shown.
// The one rule for what a viewport becomes as a render resolution: the engine floor
// (DEFAULT_DISPLAY_WIDTH x DEFAULT_DISPLAY_HEIGHT -- isResolutionSupported), even dimensions, and the
// width inside the 4:3..16:9 band. Shared with the boot path below:
// the boot used to pass the raw viewport as -xres/-yres, so a 21:9 screen booted at 21:9 and
// snapped to 16:9 on the first resize (user report, 2026-08-28).
static void gx_clamp_render_resolution(int *width, int *height)
{
	if (*height < DEFAULT_DISPLAY_HEIGHT) *height = DEFAULT_DISPLAY_HEIGHT;
	*height &= ~1;
	*width = clampWidthToAspectBand(*width, *height) & ~1;
}

// One atomic word so a request cannot be read half-updated across the DOM-thread -> worker handoff:
// high 32 bits = width, low 32 = height, 0 = nothing pending. (A torn read was self-correcting next
// frame in practice, but the pair is free.)
static std::atomic<uint64_t> s_pendingRes{0};
static Bool s_shellLayoutsStale = FALSE;   // the shell screens were built at a resolution other than the current one
static Int  s_shellStaleShellFrames = 0;   // frames spent waiting for a menu animation to settle before rebuilding

extern "C" EMSCRIPTEN_KEEPALIVE
void gx_request_render_resolution(int width, int height)
{
	if (width <= 0 || height <= 0) return;
	s_pendingRes.store(((uint64_t)(uint32_t)width << 32) | (uint32_t)height, std::memory_order_relaxed);
}

// The options popup is cached on the shell (Shell::getOptionsLayout) and built at whatever
// resolution was current, so any rebuild must drop it -- and put it back if the player had it open
// (MainMenu.cpp / QuitMenu.cpp open it exactly like this).
static void gx_dropCachedOptionsLayout(Bool *wasShowing)
{
	*wasShowing = FALSE;
	if (!TheShell) return;
	WindowLayout *opt = TheShell->getOptionsLayout(FALSE);
	if (!opt) return;
	*wasShowing = !opt->isHidden();
	TheShell->destroyOptionsLayout();
}

static void gx_reopenOptionsLayout(Bool wasShowing)
{
	if (!wasShowing || !TheShell) return;
	WindowLayout *opt = TheShell->getOptionsLayout(TRUE);
	if (!opt) return;
	opt->runInit();
	opt->hide(FALSE);
	opt->bringForward();
}

// InGameUI::recreateControlBar() looks the old bar up under the id "ControlBar.wnd" -- a name no
// window in that layout carries (its one root is "ControlBar.wnd:ControlBarParent") -- so its
// deleteInstance() gets a null and the old bar LEAKS. The Options menu gets away with that because
// the bar is hidden in the shell; mid-match the old bar is showing, HideControlBar() then finds
// only the NEW root by name, and the player ends up with two HUDs, the stale one floating over the
// terrain (reproduced 2026-08-28). The generals-powers shortcut bar is a second layout the
// ControlBar owns and its destructor does not free either; initSpecialPowershortcutBar(nullptr)
// is the one call that destroys it and stops. winDestroy() unlinks now and frees on the next
// GameWindowManager::update(), so pointers the outgoing ControlBar still holds stay valid for the
// rest of this frame -- and recreateControlBar() deletes that object before anything runs again.
static void gx_destroyStaleControlBar()
{
	if (TheControlBar) TheControlBar->initSpecialPowershortcutBar(nullptr);
	if (!TheWindowManager) return;
	GameWindow *oldRoot = TheWindowManager->winGetWindowFromId(nullptr, TheNameKeyGenerator->nameToKey("ControlBar.wnd:ControlBarParent"));
	if (oldRoot) TheWindowManager->winDestroy(oldRoot);
}

// The replay controls (ReplayControl.wnd) are built once at InGameUI init and only ever hidden or
// shown afterwards -- GameLogic::startNewGame does not rebuild them -- so after a resolution change
// they would sit at the old positions for every later replay. InGameUI::recreateReplayControl()
// (added for this) destroys and rebuilds them; ShowControlBar() then shows the new window when a
// replay is running.
static void gx_recreateReplayControls()
{
	if (TheInGameUI) TheInGameUI->recreateReplayControl();
}

// The Options menu's own post-setDisplayMode sequence (OptionsMenu.cpp), minus the things that
// belong to a human confirming a dropdown choice. Shell context only -- see the header comment.
static void gx_rebuildShellForResolution()
{
	Bool optionsWasShowing = FALSE;
	gx_dropCachedOptionsLayout(&optionsWasShowing);   // recreateWindowLayouts destroys it anyway; this remembers whether to bring it back
	if (TheShell) TheShell->recreateWindowLayouts();
	gx_reopenOptionsLayout(optionsWasShowing);
	if (TheInGameUI) {
		gx_destroyStaleControlBar();
		TheInGameUI->recreateControlBar();
		gx_recreateReplayControls();
		TheInGameUI->refreshCustomUiResources();
	}
	if (TheTacticalView) {
		// Matches OptionsMenu.cpp: only the limits/zoom, not the camera position itself, so the
		// shellmap's scripted camera isn't fought with mid-shot.
		TheTacticalView->setCameraHeightAboveGroundLimitsToDefault();
		TheTacticalView->setZoomToMax();
	}
}

// QuitMenu.cpp builds the ESC menu (QuitMenu.wnd / QuitNoSave.wnd) on first use and caches it in
// file statics for the rest of the session, so after a mid-match resolution change it opens at the
// old geometry (user report: "the esc menu is misplaced"). destroyQuitMenu() drops the cache; the
// next ESC rebuilds it at the current resolution. Its open/close transition groups are removed
// first -- they bind window pointers (see gx_shellRebuildSafeNow) and the close animation may still
// be running if the player dismissed the menu moments before resizing. If the menu is showing, it
// is reopened so the player sees it move rather than vanish; ToggleQuitMenu() re-pauses the game.
//
// destroyQuitMenu() leaves the match PAUSED (ToggleQuitMenu's open path paused it; only its close
// path and HideQuitMenu unpause), so the reopen below is load-bearing -- and ToggleQuitMenu() has two
// early returns that skip it: an Options layout on screen (it closes that instead: "quit out of them
// rather than toggle") and canOpenQuitMenu() == FALSE, which is the case whenever the SDL window has
// lost focus (TheGameEngine->isActive(); DevTools docked next to the game does exactly that, and
// docking is itself the resize that brings us here). Either way the player was left with no menu, the
// game paused and input disabled -- every click dead, the hardware cursor still moving: OPEN-ITEMS
// Â§0o, reproduced 2026-09-03 by web-runtime/esc-options-input-test.mjs (scenario B). So: reopen with
// no Options layout present (gx_rebuildHudForResolution orders it so), and if the menu still did not
// come back, unpause -- a playable match with no menu beats a frozen one, and ESC reopens the menu.
static void gx_rebuildQuitMenu()
{
	if (!TheInGameUI) return;
	const Bool wasShowing = TheInGameUI->isQuitMenuVisible();
	if (TheTransitionHandler) {
		TheTransitionHandler->remove("QuitFull");
		TheTransitionHandler->remove("QuitFullBack");
		TheTransitionHandler->remove("QuitNoSave");
		TheTransitionHandler->remove("QuitNoSaveBack");
	}
	destroyQuitMenu();
	if (!wasShowing) return;
	ToggleQuitMenu();
	if (!TheInGameUI->isQuitMenuVisible()) {
		fprintf(stderr, "WARNING: gx_rebuildQuitMenu: the ESC menu could not be reopened after the resize (window inactive?); unpausing so the match stays playable\n");
		if (TheGameLogic && !TheGameLogic->isInMultiplayerGame()) TheGameLogic->setGamePaused(FALSE);
	}
}

// Mid-match: rebuild the HUD the way GameLogic::startNewGame sets it up, leave the shell alone.
static void gx_rebuildHudForResolution()
{
	if (TheInGameUI) {
		gx_destroyStaleControlBar();
		TheInGameUI->recreateControlBar();        // ends in HideControlBar() -- shown again below, as startNewGame does
		gx_recreateReplayControls();              // ShowControlBar() below shows them again if this is a replay
		TheInGameUI->refreshCustomUiResources();
	}
	Player *localPlayer = ThePlayerList ? ThePlayerList->getLocalPlayer() : nullptr;
	if (TheControlBar && localPlayer) {
		TheControlBar->setControlBarSchemeByPlayer(localPlayer);
		TheControlBar->initSpecialPowershortcutBar(localPlayer);
		TheControlBar->hideCommunicator(FALSE);
		TheControlBar->markUIDirty();
	}
	ShowControlBar(FALSE);
	// The money label is refreshed by InGameUI only when the amount CHANGES (a function-local
	// `static lastMoney`), so a freshly built bar would show the layout's "$$$" placeholder until
	// the next income tick. Seed it the way InGameUI formats it.
	if (TheWindowManager && TheGameText && TheControlBar) {
		GameWindow *moneyWin = TheWindowManager->winGetWindowFromId(nullptr, TheNameKeyGenerator->nameToKey("ControlBar.wnd:MoneyDisplay"));
		Player *viewed = TheControlBar->getCurrentlyViewedPlayer();
		if (moneyWin && viewed && viewed->getMoney()) {
			UnicodeString buffer;
			buffer.format(TheGameText->fetch("GUI:ControlBarMoneyDisplay"), viewed->getMoney()->countMoney());
			GadgetStaticTextSetText(moneyWin, buffer);
		}
	}
	// Order matters: the ESC menu first, Options (which the player opened FROM it) back on top after.
	// Reopening Options first made ToggleQuitMenu() close it and return without reopening the ESC
	// menu -- see gx_rebuildQuitMenu. And Options only comes back if the ESC menu did: an Options
	// popup over a menu-less, unpaused match would be a stranger state than no popup at all.
	Bool optionsWasShowing = FALSE;
	gx_dropCachedOptionsLayout(&optionsWasShowing);   // the ESC menu's Options popup, if it was ever opened this match
	gx_rebuildQuitMenu();
	gx_reopenOptionsLayout(optionsWasShowing && TheInGameUI && TheInGameUI->isQuitMenuVisible());
	if (TheTacticalView) {
		// Limits only. Never touch zoom or position mid-match: that would yank the player's camera.
		TheTacticalView->setCameraHeightAboveGroundLimitsToDefault();
	}
}

// Nothing to re-derive when the engine resolution is unchanged -- but the canvas backing must still
// agree with it. SDL resizes the canvas on its own when the canvas ELEMENT is fullscreened
// (Emscripten_HandleResize fills it to the viewport), and an equal engine resolution must not leave
// that mismatch in place. A C++ (not extern "C") helper because TheSDL3Window is declared with C++
// linkage in SDL3GameEngine.h.
static void gx_syncCanvasBackingTo(Int w, Int h)
{
	extern SDL_Window* TheSDL3Window;
	int cw = 0, ch = 0;
	if (TheSDL3Window && SDL_GetWindowSize(TheSDL3Window, &cw, &ch) && (cw != w || ch != h))
		SDL_SetWindowSize(TheSDL3Window, w, h);
}

static Bool gx_inRealMatch()
{
	return TheGameLogic && TheGameLogic->isInGame() && !TheGameLogic->isInShellGame();
}

// When a shell rebuild is safe. The Options menu's own path only ever reaches
// recreateWindowLayouts() from an idle main menu, and that idleness is load-bearing:
//   * TheTransitionHandler binds the GameWindow POINTERS of the group it is animating
//     (TransitionWindow::init) and isFinished() only asks the current group. Rebuild while a
//     group is mid-flight -- e.g. the menu's own reveal after a mouse move, or the logo fade a
//     previous rebuild's MainMenuInit just queued -- and the group holds destroyed windows,
//     never finishes, and every setGroup() after it (the fresh menu's own logo fade included)
//     sits in the pending slot forever: menu gone, no crash. Reproduced 2026-08-28 by a â¶ click
//     (which moves the mouse) followed by a resize.
//   * In a real match the shell's screens are hidden and MainMenuInit's showShellMap(TRUE) would
//     tear the match down (see the header comment), so wait for the shell game.
//   * isInShellGame() specifically, not "no game": in the gap between exitGame and the shell
//     map loading, showShellMap(TRUE) would post a second MSG_NEW_GAME. The exception is a
//     configuration with the shell map off, where the menus run over a blank background and no
//     game ever comes.
static Bool gx_shellRebuildSafeNow()
{
	if (!TheShell || !TheGameLogic || TheShell->getScreenCount() == 0) return FALSE;
	if (gx_inRealMatch()) return FALSE;
	if (!TheGameLogic->isInShellGame() && TheGlobalData && TheGlobalData->m_shellMapOn) return FALSE;
	if (!TheShell->isAnimFinished()) return FALSE;   // wraps TheTransitionHandler->isFinished() plus the shell's own AnimateWindowManager
	return TRUE;
}

// Run the deferred shell rebuild as soon as gx_shellRebuildSafeNow() allows -- normally the same
// frame the resolution changed. A menu animation that never settles must not pin the menus at a
// stale layout for good, so after ~3 s of waiting in the shell game the transition handler is
// reset (dropping whatever stuck group it holds) and the rebuild goes ahead.
static void gx_flushShellRebuildIfDue()
{
	if (!s_shellLayoutsStale) return;
	if (gx_shellRebuildSafeNow()) {
		s_shellLayoutsStale = FALSE;
		s_shellStaleShellFrames = 0;
		gx_rebuildShellForResolution();
		return;
	}
	const Bool waitingOnAnimation = TheShell && TheGameLogic && TheGameLogic->isInShellGame() && TheShell->getScreenCount() > 0 && !gx_inRealMatch();
	if (!waitingOnAnimation) { s_shellStaleShellFrames = 0; return; }
	if (++s_shellStaleShellFrames < 180) return;
	fprintf(stderr, "WARNING: gx_apply_pending_render_resolution: menu animation never settled; resetting TheTransitionHandler to rebuild the shell\n");
	if (TheTransitionHandler) TheTransitionHandler->reset();
	s_shellLayoutsStale = FALSE;
	s_shellStaleShellFrames = 0;
	gx_rebuildShellForResolution();
}

extern "C" void gx_apply_pending_render_resolution()
{
	gx_flushShellRebuildIfDue();   // a rebuild an earlier frame had to defer (match running, menu animating)

	const uint64_t packed = s_pendingRes.exchange(0, std::memory_order_relaxed);
	int width = (int)(uint32_t)(packed >> 32);
	int height = (int)(uint32_t)(packed & 0xffffffffu);
	if (width == 0 || height == 0 || !TheDisplay) return;
	gx_clamp_render_resolution(&width, &height);   // the page CSS-scales whatever this yields into the viewport
	Int w = (Int)width, h = (Int)height;
	if (w == (Int)TheDisplay->getWidth() && h == (Int)TheDisplay->getHeight()) {
		gx_syncCanvasBackingTo(w, h);
		return;
	}
	if (!TheDisplay->setDisplayMode(w, h, TheDisplay->getBitDepth(), TRUE)) return;

	if (TheWritableGlobalData) {
		TheWritableGlobalData->m_xResolution = w;
		TheWritableGlobalData->m_yResolution = h;
	}
	if (TheHeaderTemplateManager) TheHeaderTemplateManager->onResolutionChanged();
	if (TheMouse) TheMouse->onResolutionChanged();

	// The shell's screens are now built for the wrong resolution either way; the rebuild runs
	// this very frame when gx_shellRebuildSafeNow() allows, otherwise as soon as it does.
	s_shellLayoutsStale = TRUE;
	s_shellStaleShellFrames = 0;
	if (gx_inRealMatch()) gx_rebuildHudForResolution();
	gx_flushShellRebuildIfDue();
}

// Boot: called once by SDL3Main.cpp, after the window exists and before the engine reads the command line.
extern "C" void gx_apply_browser_viewport()
{
	SDL_Window *window = TheSDL3Window;
	if (!window) return;

	// Mouse accuracy: keep every coordinate space equal to the browser viewport.
	// Resize the SDL window/canvas backing to the real viewport, then inject
	// -xres/-yres = the canvas pixel size so the engine's internal resolution (which
	// scaleMouseCoordinates divides into the click position) matches 1:1. Without this
	// the internal res stays a fixed 1024x768 unrelated to the canvas the browser
	// composites at DPR, and clicks drift. Ported from Generals-WebAssembly WebMain.cpp.
	{
		// Device pixels, same rule as web/game-keys.js's resize path (incl. its `?dpr=` override),
		// so the boot resolution and every later one agree on what "native" means. Without this
		// the first resize after boot would visibly re-render a HiDPI page from soft to sharp.
		int vpW = MAIN_THREAD_EM_ASM_INT({
			var dpr = window.devicePixelRatio || 1;
			try { var o = parseFloat(new URLSearchParams(location.search).get('dpr')); if (o > 0) dpr = o; } catch (e) {}
			return Math.round(window.innerWidth * dpr);
		});
		int vpH = MAIN_THREAD_EM_ASM_INT({
			var dpr = window.devicePixelRatio || 1;
			try { var o = parseFloat(new URLSearchParams(location.search).get('dpr')); if (o > 0) dpr = o; } catch (e) {}
			return Math.round(window.innerHeight * dpr);
		});
		// (the canvas is sized below, once the clamp has been applied)

		bool userSetRes = false;
		for (int i = 1; i < __argc; ++i)
			if (!strcmp(__argv[i], "-xres") || !strcmp(__argv[i], "-yres")) { userSetRes = true; break; }

		// Render at the NATIVE canvas resolution (widescreen), matching the reference web
		// port (WebMain.cpp). The engine supports non-4:3 (W3DDisplay filters/clamps widths
		// to 4:3..16:9 and rescales the HUD/fonts to the resolution), so no 4:3 pillarbox is
		// needed. The old 4:3 box left black side-bars + a gap under the HUD, and forced a
		// non-1024x768 backbuffer that (before the d3d8.cpp adapter-mode fix) degraded to
		// 16-bit and stripped texture alpha. -xres/-yres = the full canvas; d3d8.cpp
		// enumerates this exact size as a 32-bit mode, so the backbuffer stays 32-bit.
		// Same clamp every later resolution change goes through (W3DDisplay.cpp): the 4:3..16:9
		// band and the engine floor. Without it a 21:9 screen booted at 21:9 and snapped to 16:9
		// on the first resize.
		int winW = vpW, winH = vpH;
		if (winW >= 640 && winH >= 480) {
			gx_clamp_render_resolution(&winW, &winH);
			SDL_SetWindowSize(window, winW, winH);
		}
		if (!userSetRes && winW >= 640 && winH >= 480) {
			static char xv[16], yv[16], xf[] = "-xres", yf[] = "-yres";
			static char* nargv[64];
			snprintf(xv, sizeof(xv), "%d", winW);   // gx_clamp_render_resolution already made these even
			snprintf(yv, sizeof(yv), "%d", winH);
			int n = 0;
			for (int i = 0; i < __argc && n < 59; ++i) nargv[n++] = __argv[i];
			nargv[n++] = xf; nargv[n++] = xv; nargv[n++] = yf; nargv[n++] = yv; nargv[n] = nullptr;
			__argv = nargv; __argc = n;
			fprintf(stderr, "INFO: Web internal resolution set to %sx%s\n", xv, yv);
		}
	}
}

#endif // defined(SAGE_GFX_DX8WASM) && defined(RTS_ZEROHOUR)
