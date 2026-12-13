// SPDX-License-Identifier: GPL-3.0-or-later
// GeneralsX @build dx8wasm - gameplay dataset (R1). Opt-in only; see GlobalData m_wasmAIvsAI /
// m_wasmStateDumpEvery and generals-dx8wasm docs/DATASET.md. Every entry point returns at once
// unless its flag was given on the command line.
#pragma once
#include "Lib/BaseType.h"

class GameMessage;

// Called once after every TheGameLogic->UPDATE() (GameEngine::update): writes -statedump records
// during replay playback.
void DatasetDump_afterLogicFrame();

// Called once per rendered frame (wasm_engine_frame): ends an -aivsai match when a side is
// defeated or -maxframes is reached.
void DatasetDump_onEngineFrame();

// Called by RecorderClass::appendNextCommand for every record it reads from a playback file,
// before the message is queued or discarded. `frame` is the frame stamped in the file.
void DatasetDump_onReplayCommand(const GameMessage* msg, UnsignedInt frame);
