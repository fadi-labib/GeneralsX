// SPDX-License-Identifier: GPL-3.0-or-later
// GeneralsX @build dx8wasm - click-consumer trace (generals-dx8wasm docs/OPEN-ITEMS.md §0p,
// docs/TELEMETRY.md "input.click"). Says, for every left press that reached the engine, WHO took it:
// a named GUI window (and by which route), the shell or the "input disabled" gate, or the world --
// and, for a world click, which in-game translator acted on it and how many game commands it made.
//
// Client-side only and observational: it reads the window manager's routing decision and the
// message stream's dispositions, never changes either, and touches no simulation state. Emitted
// through the dx8wasm telemetry ring (one log record per press, one per world click, plus a
// counter per outcome); the page keeps the last few as its click-outcome ring (web/game-html.mjs).
// Compiled out of non-wasm builds.
#pragma once

#ifdef __EMSCRIPTEN__
#include "Lib/BaseType.h"

class GameWindow;

// GameWindowManager::winProcessMouseEvent: a GWM_LEFT_DOWN arrived (resets the consumer) /
// `w` took it by `route` ("captor", "grab", "modal" or "hit").
void gxClickTrace_wmLeftDown();
void gxClickTrace_wmConsumer(GameWindow* w, const char* route);

// WindowTranslator: the GUI's verdict on a raw left press. `outcome` is "gui", "shell",
// "disabled", "locked" or "world"; `shell` says the shell (front-end menus) was active. Emits
// input.click: "n=<press> o=<outcome> s=<0|1> r=<route> g=<gadget 0|1> w=<window name or ->".
void gxClickTrace_leftPress(const char* outcome, Bool wmUsed, Bool shell);

// MessageStream::propagateMessages: a MSG_MOUSE_LEFT_(DOUBLE_)CLICK was in this frame's stream.
// `handlerPriority` is the priority of the translator that destroyed it (0 = none did); emits
// input.click_world with the network commands that reached the end of the stream.
void gxClickTrace_worldClick(UnsignedInt handlerPriority, Int netCommands, const char* firstCommand);
#endif
