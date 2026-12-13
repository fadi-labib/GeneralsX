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
//    appends one NDJSON line with the FULL-information game state (every player's money, power,
//    score counters, and every unit/building with owner, position and health -- not fog-limited;
//    fog can be recomputed later from positions) and every command the replay fed the simulation
//    since the previous line. The output is a MEMFS file, /tmp/gxdataset/states.ndjson, which the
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
	telLog("dataset.match_end", detail);
	// Queues MSG_CLEAR_GAME_DATA; RecorderClass::updateRecord writes it and closes the replay.
	TheGameLogic->exitGame();
}

// ---------------------------------------------------------------------------------------------
// -statedump K: full-information state during replay playback.
// ---------------------------------------------------------------------------------------------
char kindLetter(const Object* o)
{
	if (o->isKindOf(KINDOF_STRUCTURE)) return 'S';
	if (o->isKindOf(KINDOF_AIRCRAFT))  return 'A';
	if (o->isKindOf(KINDOF_INFANTRY))  return 'I';
	if (o->isKindOf(KINDOF_VEHICLE))   return 'V';
	return 'O';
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

void writeHeader()
{
	std::string j;
	appendf(j, "{\"type\":\"header\",\"schema\":1,\"every\":%d,\"map\":", TheGlobalData->m_wasmStateDumpEvery);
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
	j.append("]}");
	writeLine(j);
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
		const UnsignedInt cash = p->getMoney() ? p->getMoney()->countMoney() : 0;
		const Int prod = p->getEnergy() ? p->getEnergy()->getProduction() : 0;
		const Int cons = p->getEnergy() ? p->getEnergy()->getConsumption() : 0;
		const Bool defeated = TheVictoryConditions ? TheVictoryConditions->hasBeenDefeated(p) : FALSE;
		ScoreKeeper* sk = p->getScoreKeeper();
		appendf(j, "{\"index\":%d,\"money\":%u,\"power\":[%d,%d],\"defeated\":%s",
			(Int)p->getPlayerIndex(), cash, prod, cons, defeated ? "true" : "false");
		if (sk)
			appendf(j, ",\"score\":[%d,%d,%d,%d,%d,%d,%d,%d]",
				sk->getTotalUnitsBuilt(), sk->getTotalUnitsLost(), sk->getTotalUnitsDestroyed(),
				sk->getTotalBuildingsBuilt(), sk->getTotalBuildingsLost(), sk->getTotalBuildingsDestroyed(),
				sk->getTotalMoneyEarned(), sk->getTotalMoneySpent());
		j.push_back('}');
	}
	j.append("],\"objects\":[");
	first = TRUE;
	for (Object* o = TheGameLogic->getFirstObject(); o; o = o->getNextObject())
	{
		const Player* owner = o->getControllingPlayer();
		if (!wantObject(o, owner)) continue;
		const ThingTemplate* tt = o->getTemplate();
		if (!tt) continue;
		if (!first) j.push_back(',');
		first = FALSE;
		const Coord3D* pos = o->getPosition();
		const BodyModuleInterface* body = o->getBodyModule();
		appendf(j, "[%u,", (unsigned)o->getID());
		appendJsonString(j, tt->getName().str());
		appendf(j, ",%d,\"%c\",%.1f,%.1f,%.2f,%.0f,%.0f,%d,%d]",
			owner ? (Int)owner->getPlayerIndex() : -1, kindLetter(o), pos->x, pos->y, o->getOrientation(),
			body ? body->getHealth() : 0.0f, body ? body->getMaxHealth() : 0.0f,
			(Int)o->getVeterancyLevel(), o->testStatus(OBJECT_STATUS_UNDER_CONSTRUCTION) ? 1 : 0);
	}
	appendf(j, "],\"ncmds\":%u,\"cmds\":[", s_cmdsPending);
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
