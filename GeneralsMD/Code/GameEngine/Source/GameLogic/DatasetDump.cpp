// SPDX-License-Identifier: GPL-3.0-or-later
// GeneralsX @build dx8wasm - gameplay dataset (R1): the engine half of generals-dx8wasm's
// web-runtime/dataset/ tools. Two opt-in jobs, both inert without their flag:
//
//  * -aivsai (recording): ends an all-AI -file skirmish by itself -- exitGame() as soon as at most
//    one skirmish AI is undefeated, or at -maxframes. exitGame() queues MSG_CLEAR_GAME_DATA, which
//    the Recorder writes as the last record and then closes the replay with its header (frame
//    count, end time) filled in, i.e. exactly the shape a normal quit leaves.
//
//  * -statedump K (playback of a -replay): every K logic frames, plus once when playback ends,
//    appends one NDJSON line with the FULL-information game state (schema 2: every player's money,
//    power, score counters, general's rank/points/sciences, completed upgrades and production
//    queues; every unit/building with owner, position, health, current order and what it is
//    producing; supply left in every supply source; each side's shroud grid every -fogevery frames)
//    and every command the replay fed the simulation since the previous line. The output is a MEMFS file, /tmp/gxdataset/states.ndjson, which the
//    harness reads once with FS.readFile: a match-hour of state is tens of MB, far beyond what the
//    telemetry ring (96-byte details) or per-line console logging can carry without loss.
//
// Why not ControlBridge::observe(): it is a per-player, fog-limited summary (template counts, not
// objects) and it is stateful (loss deltas, start-waypoint aliases resolved for ONE bound player),
// so calling it for every player would corrupt its own caches. This reads the same engine
// interfaces it does (Money, Energy, ScoreKeeper, VictoryConditions, Object/Body).
#include "PreRTS.h"
#include "GameLogic/DatasetDump.h"
#include "Common/GlobalData.h"
#include "Common/MessageStream.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/PlayerTemplate.h"
#include "Common/Recorder.h"
#include "Common/ScoreKeeper.h"
#include "Common/ThingTemplate.h"
#include "Common/KindOf.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/Object.h"
#include "GameLogic/VictoryConditions.h"
#include "GameLogic/Module/BodyModule.h"
#include "GameLogic/Module/AIUpdate.h"
#include "GameLogic/Module/DozerAIUpdate.h"
#include "GameLogic/Module/ProductionUpdate.h"
#include "GameLogic/Module/SupplyWarehouseDockUpdate.h"
#include "GameLogic/AIStateMachine.h"
#include "GameLogic/AI.h"
#include "GameLogic/PartitionManager.h"
#include "GameLogic/TerrainLogic.h"
#include "Common/NameKeyGenerator.h"
#include "Common/Science.h"
#include "Common/Upgrade.h"
#include <vector>
#include "Common/GameEngine.h"
#include <cstdarg>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#include <dx8wasm/telemetry.h>
#endif

namespace
{
const char* const kDumpDir  = "/tmp/gxdataset";
const char* const kDumpPath = "/tmp/gxdataset/states.ndjson";

enum DumpState { DUMP_IDLE, DUMP_ACTIVE, DUMP_DONE };
DumpState s_dumpState = DUMP_IDLE;
FILE* s_out = nullptr;
std::string s_cmdBuf;              // commands read since the last state line, comma-joined JSON
UnsignedInt s_cmdsPending = 0;
UnsignedInt s_cmdsTotal = 0;
UnsignedInt s_records = 0;
Bool s_matchEnded = FALSE;

void telLog(const char* name, const char* detail)
{
#ifdef __EMSCRIPTEN__
	dx8wasm_tel_log(name, detail);
	MAIN_THREAD_EM_ASM({ console.log('[DATASET] ' + UTF8ToString($0) + ' ' + UTF8ToString($1)); }, name, detail);
#else
	fprintf(stderr, "[DATASET] %s %s\n", name, detail);
#endif
}

void appendf(std::string& out, const char* fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) out.append(buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
}

void appendJsonString(std::string& out, const char* s)
{
	out.push_back('"');
	for (; s && *s; ++s)
	{
		const char c = *s;
		if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
		else if ((unsigned char)c < 0x20) appendf(out, "\\u%04x", (unsigned)(unsigned char)c);
		else out.push_back(c);
	}
	out.push_back('"');
}

// ---------------------------------------------------------------------------------------------
// -aivsai: per-slot AI rates (-aitune), decision log (-ailog) and the match summary.
// ---------------------------------------------------------------------------------------------
const char* const kDecisionPath = "/tmp/gxdataset/decisions.ndjson";
const long kDecisionMaxBytes = 16L << 20;   // MEMFS lives in the page's heap: bounded, and says when it stopped
FILE* s_decisions = nullptr;
Bool s_decisionsClosed = FALSE;
UnsignedInt s_decisionCount = 0;
Int s_decisionPlayer = -1;

// 0/1 for the two -aivsai slots (sides are added in slot order), -1 for anybody else.
Int aivsaiSlot(const Player* player)
{
	if (!player || !ThePlayerList) return -1;
	for (Int i = 0, slot = 0; i < ThePlayerList->getPlayerCount(); ++i)
	{
		Player* p = ThePlayerList->getNthPlayer(i);
		if (!p || !p->isSkirmishAIPlayer() || !p->isPlayableSide()) continue;
		if (p == player) return slot < 2 ? slot : -1;
		++slot;
	}
	return -1;
}

struct RateKey { const char* key; Real AiRates::*real; Int AiRates::*integer; };
const RateKey kRateKeys[] = {   // AIData.ini's own names
	{ "StructureSeconds", &AiRates::m_structureSeconds, nullptr },
	{ "TeamSeconds", &AiRates::m_teamSecondsOverride, nullptr },
	{ "Wealthy", nullptr, &AiRates::m_resourcesWealthy },
	{ "Poor", nullptr, &AiRates::m_resourcesPoor },
	{ "StructuresWealthyRate", &AiRates::m_structuresWealthyMod, nullptr },
	{ "TeamsWealthyRate", &AiRates::m_teamWealthyMod, nullptr },
	{ "StructuresPoorRate", &AiRates::m_structuresPoorMod, nullptr },
	{ "TeamsPoorRate", &AiRates::m_teamPoorMod, nullptr },
	{ "TeamResourcesToStart", &AiRates::m_teamResourcesToBuild, nullptr },
	{ "RebuildDelayTimeSeconds", nullptr, &AiRates::m_rebuildDelaySeconds },
	{ "SupplyCenterSafeRadius", &AiRates::m_supplyCenterSafeRadius, nullptr },
	{ "MaxRecruitRadius", &AiRates::m_maxRecruitDistance, nullptr },
	{ "SkirmishBaseDefenseExtraDistance", &AiRates::m_skirmishBaseDefenseExtraDistance, nullptr },
	{ "MavTactics", nullptr, &AiRates::m_mavTactics },
	{ "MavWaves", nullptr, &AiRates::m_mavWaves },
	{ "MavRetreats", nullptr, &AiRates::m_mavRetreats },
	{ "MavEconomy", nullptr, &AiRates::m_mavEconomy },
	{ "MavSupplySkip", nullptr, &AiRates::m_mavSupplySkip },
	{ "MavExpandPace", nullptr, &AiRates::m_mavExpandPace },
	{ "MavExpandSide", nullptr, &AiRates::m_mavExpandSide },
	{ "MavRegroupPace", nullptr, &AiRates::m_mavRegroupPace },
};

void applyTune(AiRates& r, Int slot)
{
	static Bool s_reported[2] = { FALSE, FALSE };
	AsciiString all = TheGlobalData->m_wasmSlotAITune[slot], item;
	while (all.nextToken(&item, ","))
	{
		const char* eq = strchr(item.str(), '=');
		const std::string key(item.str(), eq ? (size_t)(eq - item.str()) : strlen(item.str()));
		Bool known = FALSE;
		for (const RateKey& k : kRateKeys)
		{
			if (!eq || key != k.key) continue;
			if (k.real) r.*(k.real) = (Real)atof(eq + 1); else r.*(k.integer) = atoi(eq + 1);
			known = TRUE;
		}
		// Say what was applied: a typo that silently tuned nothing would look like "no effect".
		if (!s_reported[slot])
		{
			char st[160];
			snprintf(st, sizeof(st), "slot=%d %s %s", slot, item.str(), known ? "applied" : "UNKNOWN");
			telLog(known ? "dataset.tune" : "dataset.tune_error", st);
		}
	}
	s_reported[slot] = TRUE;
}

// Logic frame times in 0.1 ms buckets (last bucket = 200 ms and up), and the slowest one.
UnsignedInt s_msHist[2001] = { 0 };
UnsignedInt s_msCount = 0, s_msOver33 = 0;
double s_msSum = 0, s_msMax = 0;
UnsignedInt s_msMaxFrame = 0, s_msMaxObjects = 0, s_peakObjects = 0;

const Int kSlowest = 10;
double s_slowMs[kSlowest] = { 0 };
UnsignedInt s_slowFrame[kSlowest] = { 0 };

double msPercentile(double q)
{
	const double want = q * s_msCount;
	double seen = 0;
	for (Int i = 0; i <= 2000; ++i) { seen += s_msHist[i]; if (seen >= want) return (i + 1) * 0.1; }
	return 200.0;
}

// One console line per AI slot plus one for speed. Read from the console by generate-replays.mjs.
void matchSummary()
{
	for (Int i = 0; i < ThePlayerList->getPlayerCount(); ++i)
	{
		Player* p = ThePlayerList->getNthPlayer(i);
		const Int slot = aivsaiSlot(p);
		if (slot < 0) continue;
		Int units = 0, structures = 0, worth = 0;
		for (Object* o = TheGameLogic->getFirstObject(); o; o = o->getNextObject())
		{
			if (o->getControllingPlayer() != p || o->isEffectivelyDead()) continue;
			if (o->isKindOf(KINDOF_STRUCTURE)) ++structures;
			else if (o->isKindOf(KINDOF_CAN_ATTACK)) ++units;
			else continue;
			worth += o->getTemplate()->friend_getBuildCost();
		}
		ScoreKeeper* sk = p->getScoreKeeper();
		char st[400];
		snprintf(st, sizeof(st), "slot=%d player=%d defeated=%d money=%u units=%d structures=%d worth=%d built=%d lost=%d killed=%d "
			"bbuilt=%d blost=%d bkilled=%d earned=%d spent=%d rank=%d", slot, i,
			TheVictoryConditions && TheVictoryConditions->hasBeenDefeated(p) ? 1 : 0,
			p->getMoney() ? p->getMoney()->countMoney() : 0, units, structures, worth,
			sk ? sk->getTotalUnitsBuilt() : 0, sk ? sk->getTotalUnitsLost() : 0, sk ? sk->getTotalUnitsDestroyed() : 0,
			sk ? sk->getTotalBuildingsBuilt() : 0, sk ? sk->getTotalBuildingsLost() : 0, sk ? sk->getTotalBuildingsDestroyed() : 0,
			sk ? sk->getTotalMoneyEarned() : 0, sk ? sk->getTotalMoneySpent() : 0, p->getRankLevel());
		telLog("dataset.player", st);
	}
	char st[600];
	snprintf(st, sizeof(st), "frames=%u mean_ms=%.2f p50_ms=%.1f p95_ms=%.1f p99_ms=%.1f max_ms=%.1f max_frame=%u max_objects=%u "
		"peak_objects=%u over33=%u", s_msCount, s_msCount ? s_msSum / s_msCount : 0.0, msPercentile(0.5), msPercentile(0.95),
		msPercentile(0.99), s_msMax, s_msMaxFrame, s_msMaxObjects, s_peakObjects, s_msOver33);
	telLog("dataset.speed", st);
	std::string slow = "list=";
	for (Int i = 0; i < kSlowest; ++i) appendf(slow, "%s%u:%.1f", i ? "," : "", s_slowFrame[i], s_slowMs[i]);
	telLog("dataset.slowest", slow.c_str());
	if (s_decisions)
	{
		fclose(s_decisions);
		s_decisions = nullptr;
		s_decisionsClosed = TRUE;
		snprintf(st, sizeof(st), "count=%u", s_decisionCount);
		telLog("dataset.decisions", st);
	}
}

// ---------------------------------------------------------------------------------------------
// -aivsai: end the match by itself.
// ---------------------------------------------------------------------------------------------
void aivsaiCheck()
{
	if (s_matchEnded || !TheGameLogic || !ThePlayerList || !TheRecorder) return;
	if (!TheGameLogic->isInGame() || TheGameLogic->isInReplayGame()) return;
	if (TheRecorder->getMode() != RECORDERMODETYPE_RECORD) return;

	const UnsignedInt frame = TheGameLogic->getFrame();
	Int ais = 0, alive = 0, winner = -1;
	// Defeat is only meaningful once the starting bases exist; 10 s is far past that.
	if (TheVictoryConditions && frame >= 300)
	{
		for (Int i = 0; i < ThePlayerList->getPlayerCount(); ++i)
		{
			Player* p = ThePlayerList->getNthPlayer(i);
			// Playable sides only: the map's Civilian player is an AISkirmishPlayer too, and counting
			// it meant "one side left" was never reached (the game's own victory screen took over).
			if (!p || !p->isSkirmishAIPlayer() || !p->isPlayableSide()) continue;
			++ais;
			if (!TheVictoryConditions->hasBeenDefeated(p)) { ++alive; winner = i; }
		}
	}
	// Status heartbeat (console, every ~2000 rendered frames): a stalled match is otherwise
	// invisible from outside -- telemetry can be saturated at this speed and says nothing about why.
	static UnsignedInt s_renders = 0;
	if (++s_renders % 2000 == 0)
	{
		Int objs[2] = { 0, 0 };
		Int aiIdx[2] = { -1, -1 };
		for (Int i = 0, n = 0; i < ThePlayerList->getPlayerCount() && n < 2; ++i)
		{
			Player* p = ThePlayerList->getNthPlayer(i);
			if (p && p->isSkirmishAIPlayer() && p->isPlayableSide()) aiIdx[n++] = i;
		}
		for (Object* o = TheGameLogic->getFirstObject(); o; o = o->getNextObject())
		{
			const Player* op = o->getControllingPlayer();
			if (!op) continue;
			for (Int k = 0; k < 2; ++k) if (aiIdx[k] == (Int)op->getPlayerIndex()) ++objs[k];
		}
		char st[96];
		snprintf(st, sizeof(st), "frame=%u paused=%d halted=%d frozen=%d alive=%d/%d objs=%d,%d",
			frame, TheGameLogic->isGamePaused() ? 1 : 0, GameEngine::isGameHalted() ? 1 : 0,
			GameEngine::isTimeFrozen() ? 1 : 0, alive, ais, objs[0], objs[1]);
		telLog("dataset.status", st);
	}

	const char* reason = nullptr;
	if (ais >= 2 && alive <= 1) reason = "defeat";
	else if (TheGlobalData->m_wasmMatchMaxFrames > 0 && frame >= (UnsignedInt)TheGlobalData->m_wasmMatchMaxFrames) reason = "maxframes";
	if (!reason) return;

	s_matchEnded = TRUE;
	char detail[96];
	snprintf(detail, sizeof(detail), "frame=%u reason=%s winner=%d alive=%d ais=%d",
		frame, reason, alive == 1 ? winner : -1, alive, ais);
	matchSummary();   // before match_end: the reader stops at that line
	telLog("dataset.match_end", detail);
	// Queues MSG_CLEAR_GAME_DATA; RecorderClass::updateRecord writes it and closes the replay.
	TheGameLogic->exitGame();
}

// ---------------------------------------------------------------------------------------------
// -statedump K: full-information state during replay playback.
//
// Everything below only READS simulation state (const getters, findUpdateModule, findObjectByID,
// the partition cells' shroud counters). Nothing here allocates name keys after the first record,
// rolls a random number, or touches an object, so the CRC comparator that keeps running during the
// dump is the proof that the dump does not perturb the simulation (replay-determinism-test).
// ---------------------------------------------------------------------------------------------
const Int kStateSchema = 2;
const Int kDefaultFogEvery = 300;   // 10 game-seconds

// Names for AIStateType (AIStateMachine.h), indexed by value; written once into the header so a
// record can carry the integer.
const char* const kAIStateNames[] = {
	"IDLE", "MOVE_TO", "FOLLOW_WAYPOINT_PATH_AS_TEAM", "FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS",
	"FOLLOW_WAYPOINT_PATH_AS_TEAM_EXACT", "FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS_EXACT", "FOLLOW_PATH",
	"FOLLOW_EXITPRODUCTION_PATH", "WAIT", "ATTACK_POSITION", "ATTACK_OBJECT", "FORCE_ATTACK_OBJECT",
	"ATTACK_AND_FOLLOW_OBJECT", "DEAD", "DOCK", "ENTER", "GUARD", "HUNT", "WANDER", "PANIC", "ATTACK_SQUAD",
	"GUARD_TUNNEL_NETWORK", "GET_REPAIRED", "MOVE_OUT_OF_THE_WAY", "MOVE_AND_TIGHTEN", "MOVE_AND_EVACUATE",
	"MOVE_AND_EVACUATE_AND_EXIT", "MOVE_AND_DELETE", "ATTACK_AREA", "HACK_INTERNET", "ATTACK_MOVE_TO",
	"ATTACKFOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS", "ATTACKFOLLOW_WAYPOINT_PATH_AS_TEAM", "FACE_OBJECT",
	"FACE_POSITION", "RAPPEL_INTO", "COMBATDROP", "EXIT", "PICK_UP_CRATE", "MOVE_AWAY_FROM_REPULSORS",
	"WANDER_IN_PLACE", "BUSY", "EXIT_INSTANTLY", "GUARD_RETALIATE",
};
static_assert(sizeof(kAIStateNames) / sizeof(kAIStateNames[0]) == (size_t)AI_GUARD_RETALIATE + 1,
	"kAIStateNames is out of step with AIStateType");

// AI modules with their own state machines use state IDs from 1000 up, outside AIStateType ("note
// that these must be distinct (numerically) from AIStateType" in each). The enums live in the
// modules' .cpp files, so the names are copied here, in enum order; a row whose state is >= 1000
// carries the module key as a 6th element and the header maps it ("ai_module_states").
struct ModuleStates { const char* key; const char* module; Int first; const char* const* names; Int count; };
const char* const kJetStates[] = {   // JetAIUpdate.cpp JetAIStateType, JETAISTATETYPE_FIRST = 1000
	"TAXI_FROM_HANGAR", "TAKING_OFF_AWAIT_CLEARANCE", "TAXI_TO_TAKEOFF", "PAUSE_BEFORE_TAKEOFF", "TAKING_OFF",
	"LANDING_AWAIT_CLEARANCE", "LANDING", "TAXI_FROM_LANDING", "ORIENT_FOR_PARKING_PLACE", "RELOAD_AMMO",
	"RETURNING_FOR_LANDING", "RETURN_TO_DEAD_AIRFIELD", "CIRCLING_DEAD_AIRFIELD",
};
const char* const kChinookStates[] = {   // ChinookAIUpdate.cpp ChinookAIStateType, _FIRST = 1000
	"TAKING_OFF", "LANDING", "MOVE_TO_AND_LAND", "MOVE_TO_AND_EVAC", "LAND_AND_EVAC", "EVAC_AND_TAKEOFF",
	"MOVE_TO_AND_EVAC_AND_EXIT", "LAND_AND_EVAC_AND_EXIT", "EVAC_AND_EXIT", "TAKEOFF_AND_EXIT", "HEAD_OFF_MAP",
	"MOVE_TO_COMBAT_DROP", "DO_COMBAT_DROP", "MOVE_TO_AND_EVAC_AND_EXIT_INIT",
};
const char* const kHackStates[] = {   // HackInternetAIUpdate.h, UNPACKING = 1000
	"UNPACKING", "HACK_INTERNET", "PACKING",
};
const ModuleStates kModuleStates[] = {
	{ "jet", "JetAIUpdate", 1001, kJetStates, (Int)(sizeof(kJetStates) / sizeof(kJetStates[0])) },
	{ "chinook", "ChinookAIUpdate", 1001, kChinookStates, (Int)(sizeof(kChinookStates) / sizeof(kChinookStates[0])) },
	{ "hack_internet", "HackInternetAIUpdate", 1000, kHackStates, (Int)(sizeof(kHackStates) / sizeof(kHackStates[0])) },
};
NameKeyType s_chinookKey = NAMEKEY_INVALID, s_hackKey = NAMEKEY_INVALID;

struct ScienceName { ScienceType type; AsciiString name; };
std::vector<ScienceName> s_sciences;          // every science in Science.ini, resolved once
NameKeyType s_warehouseKey = NAMEKEY_INVALID;  // "SupplyWarehouseDockUpdate"
Int s_fogEvery = 0;
UnsignedInt s_droppedTotal = 0;

char kindLetter(const Object* o)
{
	if (o->isKindOf(KINDOF_STRUCTURE)) return 'S';
	if (o->isKindOf(KINDOF_AIRCRAFT))  return 'A';
	if (o->isKindOf(KINDOF_INFANTRY))  return 'I';
	if (o->isKindOf(KINDOF_VEHICLE))   return 'V';
	return 'O';
}

// The "Dropped objects" rule of docs/DATASET.md, word for word: an object of kind O (not a
// structure, aircraft, infantry or vehicle) is dropped when it has zero max health, or is a hulk or
// a parachute -- unless it is a crate, mine, demo/booby trap, supply source, tech building, drone,
// or something that can attack. -keephulks keeps them all.
Bool isNonGameplay(const Object* o, char kind, Real maxHp)
{
	if (kind != 'O') return FALSE;
	if (o->isKindOf(KINDOF_CRATE) || o->isKindOf(KINDOF_MINE) || o->isKindOf(KINDOF_DEMOTRAP)
		|| o->isKindOf(KINDOF_BOOBY_TRAP) || o->isKindOf(KINDOF_SUPPLY_SOURCE) || o->isKindOf(KINDOF_TECH_BUILDING)
		|| o->isKindOf(KINDOF_DRONE) || o->isKindOf(KINDOF_CAN_ATTACK))
		return FALSE;
	return maxHp <= 0.0f || o->isKindOf(KINDOF_HULK) || o->isKindOf(KINDOF_PARACHUTE);
}

Bool wantObject(const Object* o, const Player* owner)
{
	if (o->isKindOf(KINDOF_PROJECTILE) || o->isKindOf(KINDOF_SHRUBBERY) || o->isKindOf(KINDOF_INERT))
		return FALSE;
	if (owner && owner->isPlayableSide())
		return TRUE;
	// Neutral / civilian: only what a player can use or capture (tech buildings, supply sources,
	// civilian structures). Trees, props and ambient units are scenery and would dominate the size.
	return o->isKindOf(KINDOF_STRUCTURE) || o->isKindOf(KINDOF_TECH_BUILDING) || o->isKindOf(KINDOF_SUPPLY_SOURCE);
}

void writeLine(const std::string& line)
{
	if (!s_out) return;
	fwrite(line.data(), 1, line.size(), s_out);
	fputc('\n', s_out);
}

// ---- fog: run-length coded shroud grid -----------------------------------------------------
// One value per partition cell, row-major from the map's low corner (y outer, x inner):
// 0 clear (a unit of that side sees it now), 1 fogged (seen before), 2 shrouded (never seen).
// Runs of equal values become LEB128 varints of (runLength << 2 | value), base64-encoded.
void appendBase64(std::string& out, const std::vector<unsigned char>& b)
{
	static const char* const T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t i = 0;
	for (; i + 2 < b.size(); i += 3)
	{
		const unsigned v = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2];
		out.push_back(T[(v >> 18) & 63]); out.push_back(T[(v >> 12) & 63]);
		out.push_back(T[(v >> 6) & 63]);  out.push_back(T[v & 63]);
	}
	if (i < b.size())
	{
		const unsigned v = (b[i] << 16) | (i + 1 < b.size() ? b[i + 1] << 8 : 0);
		out.push_back(T[(v >> 18) & 63]); out.push_back(T[(v >> 12) & 63]);
		out.push_back(i + 1 < b.size() ? T[(v >> 6) & 63] : '=');
		out.push_back('=');
	}
}

void appendFog(std::string& j, Int playerIndex)
{
	const Int w = ThePartitionManager->getCellCountX(), h = ThePartitionManager->getCellCountY();
	std::vector<unsigned char> bytes;
	bytes.reserve(256);
	UnsignedInt counts[3] = { 0, 0, 0 };
	Int runVal = -1;
	UnsignedInt runLen = 0;
	auto flush = [&]() {
		if (runLen == 0) return;
		UnsignedInt v = (runLen << 2) | (UnsignedInt)runVal;
		do { unsigned char c = v & 0x7f; v >>= 7; if (v) c |= 0x80; bytes.push_back(c); } while (v);
	};
	for (Int y = 0; y < h; ++y)
		for (Int x = 0; x < w; ++x)
		{
			const CellShroudStatus st = ThePartitionManager->getShroudStatusForPlayer(playerIndex, x, y);
			const Int v = st == CELLSHROUD_CLEAR ? 0 : (st == CELLSHROUD_FOGGED ? 1 : 2);
			++counts[v];
			if (v == runVal) { ++runLen; continue; }
			flush();
			runVal = v;
			runLen = 1;
		}
	flush();
	appendf(j, "{\"index\":%d,\"counts\":[%u,%u,%u],\"rle\":\"", playerIndex, counts[0], counts[1], counts[2]);
	appendBase64(j, bytes);
	j.append("\"}");
}

void writeHeader()
{
	// Resolved once, before any state is read. Every name looked up here already has a key (Science.ini
	// and the module factory registered them at startup), so this adds nothing to the name-key table.
	s_sciences.clear();
	if (TheScienceStore)
	{
		std::vector<AsciiString> names = TheScienceStore->friend_getScienceNames();
		for (size_t i = 0; i < names.size(); ++i)
		{
			ScienceName sn;
			sn.type = (ScienceType)NAMEKEY(names[i]);
			sn.name = names[i];
			s_sciences.push_back(sn);
		}
	}
	s_warehouseKey = NAMEKEY("SupplyWarehouseDockUpdate");
	s_chinookKey = NAMEKEY("ChinookAIUpdate");
	s_hackKey = NAMEKEY("HackInternetAIUpdate");
	s_fogEvery = TheGlobalData->m_wasmStateDumpFogEvery < 0 ? kDefaultFogEvery : TheGlobalData->m_wasmStateDumpFogEvery;

	std::string j;
	appendf(j, "{\"type\":\"header\",\"schema\":%d,\"every\":%d,\"map\":", kStateSchema, TheGlobalData->m_wasmStateDumpEvery);
	appendJsonString(j, TheGlobalData->m_mapName.str());
	j.append(",\"players\":[");
	Bool first = TRUE;
	for (Int i = 0; i < ThePlayerList->getPlayerCount(); ++i)
	{
		Player* p = ThePlayerList->getNthPlayer(i);
		if (!p) continue;
		if (!first) j.push_back(',');
		first = FALSE;
		appendf(j, "{\"index\":%d,\"side\":", (Int)p->getPlayerIndex());
		appendJsonString(j, p->getSide().str());
		j.append(",\"template\":");
		appendJsonString(j, p->getPlayerTemplate() ? p->getPlayerTemplate()->getName().str() : "");
		appendf(j, ",\"playable\":%s,\"ai\":%s}", p->isPlayableSide() ? "true" : "false",
			p->isSkirmishAIPlayer() ? "true" : "false");
	}
	j.append("],\"ai_states\":[");
	for (size_t i = 0; i < sizeof(kAIStateNames) / sizeof(kAIStateNames[0]); ++i)
	{
		if (i) j.push_back(',');
		appendJsonString(j, kAIStateNames[i]);
	}
	j.append("],\"ai_module_states\":{");
	for (size_t m = 0; m < sizeof(kModuleStates) / sizeof(kModuleStates[0]); ++m)
	{
		const ModuleStates& ms = kModuleStates[m];
		appendf(j, "%s\"%s\":{\"module\":\"%s\",\"first\":%d,\"names\":[", m ? "," : "", ms.key, ms.module, ms.first);
		for (Int i = 0; i < ms.count; ++i)
		{
			if (i) j.push_back(',');
			appendJsonString(j, ms.names[i]);
		}
		j.append("]}");
	}
	j.push_back('}');
	Region3D ext;
	ext.lo.x = ext.lo.y = ext.lo.z = ext.hi.x = ext.hi.y = ext.hi.z = 0.0f;
	if (TheTerrainLogic) TheTerrainLogic->getExtent(&ext);
	appendf(j, ",\"fog\":{\"every\":%d,\"w\":%d,\"h\":%d,\"cell\":%.1f,\"origin\":[%.1f,%.1f],\"enc\":\"rle2-leb128-b64\"}",
		s_fogEvery, ThePartitionManager ? ThePartitionManager->getCellCountX() : 0,
		ThePartitionManager ? ThePartitionManager->getCellCountY() : 0, TheGlobalData->m_partitionCellSize, ext.lo.x, ext.lo.y);
	appendf(j, ",\"supply_box_value\":%d,\"keep_hulks\":%s}", TheGlobalData->m_baseValuePerSupplyBox,
		TheGlobalData->m_wasmStateDumpKeepHulks ? "true" : "false");
	writeLine(j);
}

// [state, target, goalX, goalY, dozerTask] for an object with an AI, else 0; a module-private state
// (>= 1000) adds the module key ("jet", "chinook", "hack_internet" or "other").
void appendOrder(std::string& j, Object* o)
{
	AIUpdateInterface* ai = o->getAI();
	if (!ai) { j.append(",0"); return; }
	const Int state = (Int)ai->getAIStateType();
	ObjectID target = INVALID_ID;
	Int task = -1;
	DozerAIInterface* dozer = ai->getDozerAIInterface();
	if (dozer)
	{
		const DozerTask t = dozer->getCurrentTask();
		if (t >= 0 && t < DOZER_NUM_TASKS) { task = (Int)t; target = dozer->getTaskTarget(t); }
	}
	if (target == INVALID_ID)
	{
		if (const Object* victim = ai->getCurrentVictim()) target = victim->getID();
	}
	if (target == INVALID_ID)
	{
		if (const Object* goal = ai->getGoalObject()) target = goal->getID();
	}
	const Coord3D* goal = nullptr;
	if (state == AI_GUARD || state == AI_GUARD_RETALIATE) goal = ai->getGuardLocation();
	else if (ai->isMoving() || state == AI_ATTACK_POSITION || state == AI_ATTACK_AREA || state == AI_ATTACK_MOVE_TO)
		goal = ai->getGoalPosition();
	if (goal) appendf(j, ",[%d,%u,%.1f,%.1f,%d", state, (unsigned)target, goal->x, goal->y, task);
	else appendf(j, ",[%d,%u,null,null,%d", state, (unsigned)target, task);
	if (state >= 1000)
	{
		const char* key = "other";
		if (ai->getJetAIUpdate()) key = "jet";
		else if (o->findUpdateModule(s_chinookKey)) key = "chinook";
		else if (o->findUpdateModule(s_hackKey)) key = "hack_internet";
		appendf(j, ",\"%s\"", key);
	}
	j.push_back(']');
}

void appendProductionEntry(std::string& j, const ProductionEntry* e)
{
	if (e->getProductionType() == PRODUCTION_UPGRADE && e->getProductionUpgrade())
	{
		j.append("\"R\",");
		appendJsonString(j, e->getProductionUpgrade()->getUpgradeName().str());
	}
	else
	{
		j.append("\"U\",");
		appendJsonString(j, e->getProductionObject() ? e->getProductionObject()->getName().str() : "");
	}
	appendf(j, ",%.1f,%d", e->getPercentComplete(), e->getProductionQuantityRemaining());
}

void writeState(UnsignedInt frame, Bool final)
{
	std::string j;
	j.reserve(64 * 1024);
	appendf(j, "{\"type\":\"state\",\"frame\":%u,\"final\":%s,\"players\":[", frame, final ? "true" : "false");
	Bool first = TRUE;
	for (Int i = 0; i < ThePlayerList->getPlayerCount(); ++i)
	{
		Player* p = ThePlayerList->getNthPlayer(i);
		if (!p || !p->isPlayableSide()) continue;
		if (!first) j.push_back(',');
		first = FALSE;
		const Int pi = (Int)p->getPlayerIndex();
		const UnsignedInt cash = p->getMoney() ? p->getMoney()->countMoney() : 0;
		const Int prod = p->getEnergy() ? p->getEnergy()->getProduction() : 0;
		const Int cons = p->getEnergy() ? p->getEnergy()->getConsumption() : 0;
		const Bool defeated = TheVictoryConditions ? TheVictoryConditions->hasBeenDefeated(p) : FALSE;
		ScoreKeeper* sk = p->getScoreKeeper();
		appendf(j, "{\"index\":%d,\"money\":%u,\"power\":[%d,%d],\"defeated\":%s",
			pi, cash, prod, cons, defeated ? "true" : "false");
		if (sk)
			appendf(j, ",\"score\":[%d,%d,%d,%d,%d,%d,%d,%d]",
				sk->getTotalUnitsBuilt(), sk->getTotalUnitsLost(), sk->getTotalUnitsDestroyed(),
				sk->getTotalBuildingsBuilt(), sk->getTotalBuildingsLost(), sk->getTotalBuildingsDestroyed(),
				sk->getTotalMoneyEarned(), sk->getTotalMoneySpent());
		// General's promotions: rank, experience, unspent purchase points, and every science held.
		appendf(j, ",\"rank\":%d,\"xp\":%d,\"spp\":%d,\"sciences\":[", p->getRankLevel(), p->getSkillPoints(),
			p->getSciencePurchasePoints());
		Bool f2 = TRUE;
		for (size_t s = 0; s < s_sciences.size(); ++s)
		{
			if (!p->hasScience(s_sciences[s].type)) continue;
			if (!f2) j.push_back(',');
			f2 = FALSE;
			appendJsonString(j, s_sciences[s].name.str());
		}
		// Completed player-wide upgrades.
		j.append("],\"upgrades\":[");
		f2 = TRUE;
		if (TheUpgradeCenter)
			for (const UpgradeTemplate* ut = TheUpgradeCenter->firstUpgradeTemplate(); ut; ut = ut->friend_getNext())
			{
				if (ut->getUpgradeType() != UPGRADE_TYPE_PLAYER || !p->hasUpgradeComplete(ut)) continue;
				if (!f2) j.push_back(',');
				f2 = FALSE;
				appendJsonString(j, ut->getUpgradeName().str());
			}
		// Every production queue this side owns: [producerId, "U"nit|"R"esearch, name, percent, left].
		j.append("],\"production\":[");
		f2 = TRUE;
		std::string objUpg;
		for (Object* o = TheGameLogic->getFirstObject(); o; o = o->getNextObject())
		{
			const Player* owner = o->getControllingPlayer();
			if (!owner || (Int)owner->getPlayerIndex() != pi) continue;
			if (ProductionUpdateInterface* pu = o->getProductionUpdateInterface())
				for (const ProductionEntry* e = pu->firstProduction(); e; e = pu->nextProduction(e))
				{
					if (!f2) j.push_back(',');
					f2 = FALSE;
					appendf(j, "[%u,", (unsigned)o->getID());
					appendProductionEntry(j, e);
					j.push_back(']');
				}
			// Completed object-level upgrades (one building's or unit's own): [objectId, [names]].
			if (TheUpgradeCenter && o->getObjectCompletedUpgradeMask().any())
			{
				objUpg.append(objUpg.empty() ? "" : ",");
				appendf(objUpg, "[%u,[", (unsigned)o->getID());
				Bool f3 = TRUE;
				for (const UpgradeTemplate* ut = TheUpgradeCenter->firstUpgradeTemplate(); ut; ut = ut->friend_getNext())
				{
					if (ut->getUpgradeType() != UPGRADE_TYPE_OBJECT || !o->hasUpgrade(ut)) continue;
					if (!f3) objUpg.push_back(',');
					f3 = FALSE;
					appendJsonString(objUpg, ut->getUpgradeName().str());
				}
				objUpg.append("]]");
			}
		}
		j.append("],\"obj_upgrades\":[");
		j.append(objUpg);
		j.append("]}");
	}
	j.append("],\"objects\":[");
	first = TRUE;
	UnsignedInt dropped = 0;
	std::string supply;
	for (Object* o = TheGameLogic->getFirstObject(); o; o = o->getNextObject())
	{
		const Player* owner = o->getControllingPlayer();
		if (!wantObject(o, owner)) continue;
		const ThingTemplate* tt = o->getTemplate();
		if (!tt) continue;
		const BodyModuleInterface* body = o->getBodyModule();
		const Real maxHp = body ? body->getMaxHealth() : 0.0f;
		const char kind = kindLetter(o);
		if (!TheGlobalData->m_wasmStateDumpKeepHulks && isNonGameplay(o, kind, maxHp)) { ++dropped; continue; }
		if (!first) j.push_back(',');
		first = FALSE;
		const Coord3D* pos = o->getPosition();
		appendf(j, "[%u,", (unsigned)o->getID());
		appendJsonString(j, tt->getName().str());
		appendf(j, ",%d,\"%c\",%.1f,%.1f,%.2f,%.0f,%.0f,%d,%d",
			owner ? (Int)owner->getPlayerIndex() : -1, kind, pos->x, pos->y, o->getOrientation(),
			body ? body->getHealth() : 0.0f, maxHp,
			(Int)o->getVeterancyLevel(), o->testStatus(OBJECT_STATUS_UNDER_CONSTRUCTION) ? 1 : 0);
		appendOrder(j, o);
		// What it is producing right now (head of its queue), else 0.
		const ProductionUpdateInterface* pu = (owner && owner->isPlayableSide()) ? o->getProductionUpdateInterface() : nullptr;
		const ProductionEntry* head = pu ? pu->firstProduction() : nullptr;
		if (head)
		{
			j.push_back(',');
			appendJsonString(j, head->getProductionType() == PRODUCTION_UPGRADE && head->getProductionUpgrade()
				? head->getProductionUpgrade()->getUpgradeName().str()
				: (head->getProductionObject() ? head->getProductionObject()->getName().str() : ""));
		}
		else j.append(",0");
		j.push_back(']');
		// Supply left in every supply dock / pile.
		if (s_warehouseKey != NAMEKEY_INVALID)
			if (const SupplyWarehouseDockUpdate* wh = (const SupplyWarehouseDockUpdate*)o->findUpdateModule(s_warehouseKey))
			{
				if (!supply.empty()) supply.push_back(',');
				appendf(supply, "[%u,%d]", (unsigned)o->getID(), wh->getBoxesStored());
			}
	}
	j.append("],\"supply\":[");
	j.append(supply);
	s_droppedTotal += dropped;
	appendf(j, "],\"dropped\":%u", dropped);
	// Fog of war, at its own cadence (and always on the final record).
	if (s_fogEvery > 0 && ThePartitionManager && (final || frame % (UnsignedInt)s_fogEvery == 0))
	{
		j.append(",\"fog\":[");
		first = TRUE;
		for (Int i = 0; i < ThePlayerList->getPlayerCount(); ++i)
		{
			Player* p = ThePlayerList->getNthPlayer(i);
			if (!p || !p->isPlayableSide()) continue;
			if (!first) j.push_back(',');
			first = FALSE;
			appendFog(j, (Int)p->getPlayerIndex());
		}
		j.push_back(']');
	}
	appendf(j, ",\"ncmds\":%u,\"cmds\":[", s_cmdsPending);
	j.append(s_cmdBuf);
	j.append("]}");
	writeLine(j);
	s_cmdBuf.clear();
	s_cmdsPending = 0;
	++s_records;
}

void finishDump(UnsignedInt frame)
{
	writeState(frame, TRUE);
	long bytes = 0;
	if (s_out)
	{
		fflush(s_out);
		bytes = ftell(s_out);
		fclose(s_out);
		s_out = nullptr;
	}
	s_dumpState = DUMP_DONE;
	// The engine's own CRC verdict, read straight from the Recorder rather than from telemetry:
	// at fast-forward speed the telemetry ring can be busy, and a console line cannot be lost.
	char detail[96];
	snprintf(detail, sizeof(detail), "records=%u cmds=%u frame=%u bytes=%ld compared=%u mismatch=%d",
		s_records, s_cmdsTotal, frame, bytes, TheRecorder->getCRCCompareCount(), TheRecorder->sawCRCMismatch() ? 1 : 0);
	telLog("dataset.dump_done", detail);
}

void dumpTick()
{
	if (s_dumpState == DUMP_DONE || !TheGameLogic || !TheRecorder || !ThePlayerList) return;
	const Bool inPlayback = TheRecorder->isPlaybackInProgress();
	const UnsignedInt frame = TheGameLogic->getFrame();

	if (s_dumpState == DUMP_IDLE)
	{
		// Not before frame 1: the player list is populated by the first logic update. Commands
		// read before then are still buffered (DatasetDump_onReplayCommand) for the first line.
		if (!inPlayback || !TheGameLogic->isInGame() || frame == 0) return;
		mkdir(kDumpDir, 0777);
		s_out = fopen(kDumpPath, "wb");
		if (!s_out)
		{
			telLog("dataset.dump_error", "cannot open /tmp/gxdataset/states.ndjson");
			s_dumpState = DUMP_DONE;
			return;
		}
		static char s_buf[1 << 20];
		setvbuf(s_out, s_buf, _IOFBF, sizeof(s_buf));
		s_dumpState = DUMP_ACTIVE;
		writeHeader();
		char detail[96];
		snprintf(detail, sizeof(detail), "every=%d frame=%u", TheGlobalData->m_wasmStateDumpEvery, frame);
		telLog("dataset.dump_start", detail);
	}

	// Pacing only: a replay's simulation is fixed-step, so fast-forward cannot change its outcome
	// (the CRC comparator keeps checking that). GameLogic resets this flag at every game start.
	TheWritableGlobalData->m_TiVOFastMode = TRUE;

	// A divergence pauses the game (RecorderClass::handleCRCMessage), so playback would never end:
	// close the dump now, flagged, instead of leaving the caller to time out.
	if (!inPlayback || TheRecorder->sawCRCMismatch()) { finishDump(frame); return; }
	if (frame % (UnsignedInt)TheGlobalData->m_wasmStateDumpEvery == 0)
		writeState(frame, FALSE);
}

void appendArg(std::string& j, const GameMessage* msg, Int i)
{
	const GameMessageArgumentType* a = msg->getArgument(i);
	if (!a) { j.append("null"); return; }
	switch (msg->getArgumentDataType(i))
	{
		case ARGUMENTDATATYPE_INTEGER:     appendf(j, "%d", a->integer); break;
		case ARGUMENTDATATYPE_REAL:        appendf(j, "%.9g", a->real); break;
		case ARGUMENTDATATYPE_BOOLEAN:     j.append(a->boolean ? "true" : "false"); break;
		case ARGUMENTDATATYPE_OBJECTID:    appendf(j, "%u", (unsigned)a->objectID); break;
		case ARGUMENTDATATYPE_DRAWABLEID:  appendf(j, "%u", (unsigned)a->drawableID); break;
		case ARGUMENTDATATYPE_TEAMID:      appendf(j, "%u", a->teamID); break;
		case ARGUMENTDATATYPE_LOCATION:    appendf(j, "[%.9g,%.9g,%.9g]", a->location.x, a->location.y, a->location.z); break;
		case ARGUMENTDATATYPE_PIXEL:       appendf(j, "[%d,%d]", a->pixel.x, a->pixel.y); break;
		case ARGUMENTDATATYPE_PIXELREGION: appendf(j, "[[%d,%d],[%d,%d]]", a->pixelRegion.lo.x, a->pixelRegion.lo.y,
		                                           a->pixelRegion.hi.x, a->pixelRegion.hi.y); break;
		case ARGUMENTDATATYPE_TIMESTAMP:   appendf(j, "%u", a->timestamp); break;
		case ARGUMENTDATATYPE_WIDECHAR:    appendf(j, "%u", (unsigned)a->wChar); break;
		default:                           j.append("null"); break;
	}
}
} // namespace

AiRates aiRates(const Player* player)
{
	const TAiData* d = TheAI->getAiData();
	AiRates r;
	r.m_structureSeconds = d->m_structureSeconds;
	r.m_teamSecondsOverride = -1.0f;
	r.m_resourcesWealthy = d->m_resourcesWealthy;
	r.m_resourcesPoor = d->m_resourcesPoor;
	r.m_structuresWealthyMod = d->m_structuresWealthyMod;
	r.m_teamWealthyMod = d->m_teamWealthyMod;
	r.m_structuresPoorMod = d->m_structuresPoorMod;
	r.m_teamPoorMod = d->m_teamPoorMod;
	r.m_teamResourcesToBuild = d->m_teamResourcesToBuild;
	r.m_rebuildDelaySeconds = d->m_rebuildDelaySeconds;
	r.m_supplyCenterSafeRadius = d->m_supplyCenterSafeRadius;
	r.m_maxRecruitDistance = d->m_maxRecruitDistance;
	r.m_skirmishBaseDefenseExtraDistance = d->m_skirmishBaseDefenseExtraDistance;
	r.m_mavTactics = r.m_mavWaves = r.m_mavRetreats = r.m_mavEconomy = r.m_mavSupplySkip = 1;
	r.m_mavExpandPace = r.m_mavExpandSide = 1;
	r.m_mavRegroupPace = 1;
	if (TheGlobalData->m_wasmAIvsAI && !(TheGlobalData->m_wasmSlotAITune[0].isEmpty() && TheGlobalData->m_wasmSlotAITune[1].isEmpty()))
	{
		const Int slot = aivsaiSlot(player);
		if (slot >= 0) applyTune(r, slot);
	}
	return r;
}

Bool DatasetDump_aiLogOn()
{
	return TheGlobalData && TheGlobalData->m_wasmAILog && TheGlobalData->m_wasmAIvsAI && !s_decisionsClosed;
}

void DatasetDump_aiContext(const Player* player)
{
	if (DatasetDump_aiLogOn()) s_decisionPlayer = aivsaiSlot(player);
}

void DatasetDump_aiMessage(const char* text)
{
	if (!DatasetDump_aiLogOn() || !TheGameLogic || !text) return;
	if (!s_decisions)
	{
		mkdir(kDumpDir, 0777);
		s_decisions = fopen(kDecisionPath, "wb");
		if (!s_decisions) { s_decisionsClosed = TRUE; telLog("dataset.decisions_error", "cannot open decisions.ndjson"); return; }
	}
	std::string j;
	// "slot" is the AI whose update ran last. Map scripts run in the same frame and also write messages,
	// so a script's line can carry the previous AI's slot; the text names the player when it has one.
	appendf(j, "{\"frame\":%u,\"slot\":%d,\"text\":", TheGameLogic->getFrame(), s_decisionPlayer);
	appendJsonString(j, text);
	j.append("}\n");
	fwrite(j.data(), 1, j.size(), s_decisions);
	++s_decisionCount;
	if (ftell(s_decisions) > kDecisionMaxBytes)
	{
		fclose(s_decisions);
		s_decisions = nullptr;
		s_decisionsClosed = TRUE;
		telLog("dataset.decisions_error", "size limit reached; later decisions are not logged");
	}
}

DatasetStepTimer::DatasetStepTimer(const char* what) : m_what(what), m_last(0), m_total(0), m_len(0)
{
	m_text[0] = 0;
	if (TheGlobalData->m_wasmAIvsAI) m_last = emscripten_get_now();
}

void DatasetStepTimer::step(const char* name)
{
	if (m_last == 0) return;
	const double now = emscripten_get_now();
	if (m_len < (Int)sizeof(m_text) - 1)
		m_len += snprintf(m_text + m_len, sizeof(m_text) - m_len, " %s=%.1f", name, now - m_last);
	m_total += now - m_last;
	m_last = now;
}

DatasetStepTimer::~DatasetStepTimer()
{
	if (m_last == 0 || m_total < 10.0) return;
	char st[600];
	snprintf(st, sizeof(st), "frame=%u what=%s total=%.1f%s", TheGameLogic->getFrame(), m_what, m_total, m_text);
	telLog("dataset.slow", st);
}

void DatasetDump_logicFrameTime(double ms)
{
	if (s_matchEnded || !TheGameLogic || !TheGameLogic->isInGame()) return;
	const UnsignedInt frame = TheGameLogic->getFrame();
	if (frame < 30) return;   // map load
	const Int b = (Int)(ms * 10.0);
	++s_msHist[b < 0 ? 0 : (b > 2000 ? 2000 : b)];
	++s_msCount;
	s_msSum += ms;
	if (ms > 33.3) ++s_msOver33;
	// The ten slowest frames, slowest first.
	for (Int i = 0; i < kSlowest; ++i)
	{
		if (ms <= s_slowMs[i]) continue;
		for (Int k = kSlowest - 1; k > i; --k) { s_slowMs[k] = s_slowMs[k - 1]; s_slowFrame[k] = s_slowFrame[k - 1]; }
		s_slowMs[i] = ms;
		s_slowFrame[i] = frame;
		break;
	}
	if (frame % 150 == 0 || ms > s_msMax)
	{
		const UnsignedInt n = TheGameLogic->getObjectCount();
		if (n > s_peakObjects) s_peakObjects = n;
		if (ms > s_msMax) { s_msMax = ms; s_msMaxFrame = frame; s_msMaxObjects = n; }
	}
}

void DatasetDump_afterLogicFrame()
{
	if (TheGlobalData && TheGlobalData->m_wasmStateDumpEvery > 0) dumpTick();
}

void DatasetDump_onEngineFrame()
{
	// Per RENDERED frame, not per logic frame: the end-of-match check must still run if the
	// simulation stops advancing (game over halts or pauses logic, and exitGame() unpauses it).
	if (TheGlobalData && TheGlobalData->m_wasmAIvsAI) aivsaiCheck();
	// Paused after a CRC mismatch, no logic frame runs, so check here as well.
	if (TheGlobalData && TheGlobalData->m_wasmStateDumpEvery > 0 && s_dumpState == DUMP_ACTIVE
		&& TheRecorder && TheRecorder->sawCRCMismatch() && TheGameLogic)
		finishDump(TheGameLogic->getFrame());
}

void DatasetDump_onReplayCommand(const GameMessage* msg, UnsignedInt frame)
{
	if (!TheGlobalData || TheGlobalData->m_wasmStateDumpEvery <= 0 || s_dumpState == DUMP_DONE || !msg) return;
	if (!s_cmdBuf.empty()) s_cmdBuf.push_back(',');
	appendf(s_cmdBuf, "{\"frame\":%u,\"t\":%d,\"type\":", frame, (Int)msg->getType());
	appendJsonString(s_cmdBuf, GameMessage::getCommandTypeAsString(msg->getType()));
	appendf(s_cmdBuf, ",\"player\":%d,\"args\":[", msg->getPlayerIndex());
	for (Int i = 0; i < (Int)msg->getArgumentCount(); ++i)
	{
		if (i) s_cmdBuf.push_back(',');
		appendArg(s_cmdBuf, msg, i);
	}
	s_cmdBuf.append("]}");
	++s_cmdsPending;
	++s_cmdsTotal;
}
