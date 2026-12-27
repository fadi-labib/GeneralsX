// SPDX-License-Identifier: GPL-3.0-or-later
// GeneralsX @build dx8wasm - gameplay dataset (R1). Opt-in only; see GlobalData m_wasmAIvsAI /
// m_wasmStateDumpEvery and generals-dx8wasm docs/DATASET.md. Every entry point returns at once
// unless its flag was given on the command line.
#pragma once
#include "Lib/BaseType.h"

class GameMessage;
class Player;

// The AIData rates a skirmish AI paces itself with. aiRates() returns the AIData.ini values for every
// player, except a slot given -aitune in an -aivsai match: that is how a tuned AI can play the stock
// one, since AIData itself is one object shared by all players. Types match TAiData exactly, so
// without the flag the arithmetic (and every replay CRC) is unchanged.
struct AiRates
{
	Real m_structureSeconds;
	Real m_teamSecondsOverride;		// < 0 = not tuned (the AI keeps AIPlayer::m_teamSeconds, which scripts may set)
	Int m_resourcesWealthy;
	Int m_resourcesPoor;
	Real m_structuresWealthyMod;
	Real m_teamWealthyMod;
	Real m_structuresPoorMod;
	Real m_teamPoorMod;
	Real m_teamResourcesToBuild;
	Int m_rebuildDelaySeconds;
	Real m_supplyCenterSafeRadius;
	Real m_maxRecruitDistance;
	Real m_skirmishBaseDefenseExtraDistance;
	// Parts of the Maverick AI, 1 = on (always, without -aitune). A tournament of Maverick without
	// one part against the whole shows what that part is worth.
	Int m_mavTactics;
	Int m_mavWaves;
	Int m_mavRetreats;
	Int m_mavEconomy;
	Int m_mavSupplySkip;
	// On since 300 paired matches against Hard: 105 wins with both, 70 without.
	Int m_mavExpandPace;	// extra supply centers arrive one every 4 minutes, close to the stock AI's pace
	Int m_mavExpandSide;	// keep the stock 60/40 rule: no supply center closer to the enemy than to us
	// On since 200 paired matches against Hard: 46 went better, 26 worse.
	Int m_mavRegroupPace;	// order a lone support unit to regroup every 5 seconds, not every half second
};
AiRates aiRates(const Player* player);

// -ailog: decisions of the AI players, one JSON object per line.
Bool DatasetDump_aiLogOn();
void DatasetDump_aiContext(const Player* player);
void DatasetDump_aiMessage(const char* text);

// -aivsai: names the steps of an operation that can stall a frame. Reports a total above 10 ms.
class DatasetStepTimer
{
public:
	explicit DatasetStepTimer(const char* what);
	void step(const char* name);	// the time since the last call belongs to `name`
	~DatasetStepTimer();
private:
	const char* m_what;
	double m_last;
	double m_total;
	Int m_len;
	char m_text[400];
};

// -aivsai: wall-clock milliseconds of one TheGameLogic->UPDATE().
void DatasetDump_logicFrameTime(double ms);

// Called once after every TheGameLogic->UPDATE() (GameEngine::update): writes -statedump records
// during replay playback.
void DatasetDump_afterLogicFrame();

// Called once per rendered frame (wasm_engine_frame): ends an -aivsai match when a side is
// defeated or -maxframes is reached.
void DatasetDump_onEngineFrame();

// Called by RecorderClass::appendNextCommand for every record it reads from a playback file,
// before the message is queued or discarded. `frame` is the frame stamped in the file.
void DatasetDump_onReplayCommand(const GameMessage* msg, UnsignedInt frame);
