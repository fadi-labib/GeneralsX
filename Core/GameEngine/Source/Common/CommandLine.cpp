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

////////////////////////////////////////////////////////////////////////////////
//																																						//
//  (c) 2001-2003 Electronic Arts Inc.																				//
//																																						//
////////////////////////////////////////////////////////////////////////////////


#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#ifndef _WIN32
	#include "file_compat.h"
	#define _S_IFDIR S_IFDIR
#endif

#include "Common/ArchiveFileSystem.h"
#include "Common/CommandLine.h"
#include "Common/CRCDebug.h"
#include "Common/GameCommon.h"
#include "Common/Recorder.h"
#include "Common/FileSystem.h"
#include "Common/version.h"
#include "Common/WorkingDirectory.h"
#include "GameClient/ClientInstance.h"
#include "GameClient/TerrainVisual.h" // for TERRAIN_LOD_MIN definition
#include "GameClient/GameText.h"
#include "GameNetwork/NetworkDefs.h"
#include "GeneralsX/Diagnostics/PerfStats.h"
#include "GraphicsDriver/DynamicResolutionController.h"
#include "GraphicsDriver/GraphicsDriver.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <errno.h>
#include <limits.h>




Bool TheDebugIgnoreSyncErrors = FALSE;
Bool TheDebugIgnoreReplaySyncErrors = FALSE;
extern Int DX8Wrapper_PreserveFPU;

#ifdef DEBUG_CRC
Int TheCRCFirstFrameToLog = -1;
UnsignedInt TheCRCLastFrameToLog = 0xffffffff;
Bool g_keepCRCSaves = FALSE;
Bool g_saveDebugCRCPerFrame = FALSE;
AsciiString g_saveDebugCRCPerFrameDir;
Bool g_crcModuleDataFromLogic = FALSE;
Bool g_crcModuleDataFromClient = FALSE;
Bool g_verifyClientCRC = FALSE; // verify that GameLogic CRC doesn't change from client
Bool g_clientDeepCRC = FALSE;
Bool g_logObjectCRCs = FALSE;
#endif

#if defined(RTS_DEBUG)
extern Bool g_useStringFile;
#endif

// Retval is number of cmd-line args eaten
typedef Int (*FuncPtr)( char *args[], int num );

static const UnsignedByte F_NOCASE = 1; // Case-insensitive

struct CommandLineParam
{
	const char *name;
	FuncPtr func;
};

static void ConvertShortMapPathToLongMapPath(AsciiString &mapName)
{
	AsciiString path = mapName;
	AsciiString token;
	AsciiString actualpath;

	if (getFirstPathSeparator(path.str()) == nullptr)
	{
		DEBUG_CRASH(("Invalid map name %s", mapName.str()));
		return;
	}
	path.nextToken(&token, "\\/");
	while (!token.endsWithNoCase(".map") && (!token.isEmpty()))
	{
		actualpath.concat(token);
		actualpath.concat('\\');
		path.nextToken(&token, "\\/");
	}

	if (!token.endsWithNoCase(".map"))
	{
		DEBUG_CRASH(("Invalid map name %s", mapName.str()));
		return;
	}
	// remove the .map from the end.
	token.truncateBy(4);

	// GeneralsX @bugfix dx8wasm - this expansion was not idempotent. Maps live on disk at
	// <dir>\<Name>\<Name>.map and this builds that from the SHORT form <dir>\<Name>.map.
	// Handed a path that was already in the long form, it appended the convention a second
	// time (maps\USA01\USA01.map -> maps\USA01\USA01\USA01.map). DEBUG_CRASH compiles out of
	// a release build, so the only symptom was a silent black screen: no terrain, no objects,
	// no error -- indistinguishable from "campaign is broken on wasm", which is how it was
	// filed. If the directory we just accumulated already ends in the map's own name, the
	// caller gave us the long form; keep it.
	AsciiString dupSuffix = token;
	dupSuffix.concat('\\');
	if (!actualpath.endsWithNoCase(dupSuffix.str()))
	{
		actualpath.concat(token);
		actualpath.concat('\\');
	}
	actualpath.concat(token);
	actualpath.concat(".map");

	mapName = actualpath;
}

//=============================================================================
//=============================================================================
Int parseNoLogOrCrash(char *args[], int)
{
	DEBUG_CRASH(("-NoLogOrCrash not supported in this build"));
	return 1;
}

//=============================================================================
//=============================================================================
Int parseWin(char *args[], int)
{
	TheWritableGlobalData->m_windowed = true;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoMusic(char *args[], int)
{
	TheWritableGlobalData->m_musicOn = false;

	return 1;
}


//=============================================================================
//=============================================================================
Int parseNoVideo(char *args[], int)
{
	TheWritableGlobalData->m_videoOn = false;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseFPUPreserve(char *args[], int argc)
{
	if (argc > 1)
	{
		DX8Wrapper_PreserveFPU = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
//=============================================================================
Int parseUseWaveEditor(char *args[], int num)
{
	TheWritableGlobalData->m_usingWaterTrackEditor = TRUE;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseFullViewport(char *args[], int num)
{
	TheWritableGlobalData->m_viewportHeightScale = 1.0f;

	return 1;
}

#if defined(RTS_DEBUG)

//=============================================================================
//=============================================================================
Int parseUseCSF(char *args[], int)
{
	g_useStringFile = FALSE;
	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoInputDisable(char *args[], int)
{
	TheWritableGlobalData->m_disableScriptedInputDisabling = true;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoFade(char *args[], int)
{
	TheWritableGlobalData->m_disableCameraFade = true;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoMilCap(char *args[], int)
{
	TheWritableGlobalData->m_disableMilitaryCaption = true;

	return 1;
}
#endif // RTS_DEBUG

//=============================================================================
//=============================================================================
Int parseDebugCRCFromFrame(char *args[], int argc)
{
#ifdef DEBUG_CRC
	if (argc > 1)
	{
		TheCRCFirstFrameToLog = atoi(args[1]);
	}
#endif
	return 2;
}

//=============================================================================
//=============================================================================
Int parseDebugCRCUntilFrame(char *args[], int argc)
{
#ifdef DEBUG_CRC
	if (argc > 1)
	{
		TheCRCLastFrameToLog = atoi(args[1]);
	}
#endif
	return 2;
}

//=============================================================================
//=============================================================================
Int parseKeepCRCSave(char *args[], int argc)
{
#ifdef DEBUG_CRC
	g_keepCRCSaves = TRUE;
#endif
	return 1;
}

//=============================================================================
//=============================================================================
Int parseSaveDebugCRCPerFrame(char* args[], int argc)
{
#ifdef DEBUG_CRC
	if (argc > 1)
	{
		g_saveDebugCRCPerFrame = TRUE;
		g_saveDebugCRCPerFrameDir = args[1];
		if (TheCRCFirstFrameToLog == -1)
			TheCRCFirstFrameToLog = 0;
	}
#endif
	return 2;
}

//=============================================================================
//=============================================================================
Int parseCRCLogicModuleData(char *args[], int argc)
{
#ifdef DEBUG_CRC
	g_crcModuleDataFromLogic = TRUE;
#endif
	return 1;
}

//=============================================================================
//=============================================================================
Int parseCRCClientModuleData(char *args[], int argc)
{
#ifdef DEBUG_CRC
	g_crcModuleDataFromClient = TRUE;
#endif
	return 1;
}

//=============================================================================
//=============================================================================
Int parseClientDeepCRC(char *args[], int argc)
{
#ifdef DEBUG_CRC
	g_clientDeepCRC = TRUE;
#endif
	return 1;
}

//=============================================================================
//=============================================================================
Int parseVerifyClientCRC(char *args[], int argc)
{
#ifdef DEBUG_CRC
	g_verifyClientCRC = TRUE;
#endif
	return 1;
}

//=============================================================================
//=============================================================================
Int parseLogObjectCRCs(char *args[], int argc)
{
#ifdef DEBUG_CRC
	g_logObjectCRCs = TRUE;
#endif
	return 1;
}

//=============================================================================
//=============================================================================
Int parseNetCRCInterval(char *args[], int argc)
{
#if defined(DEBUG_CRC) && !RETAIL_COMPATIBLE_NETWORKING
	if (argc > 1)
	{
		NET_CRC_INTERVAL = atoi(args[1]);
	}
#endif
	return 2;
}

//=============================================================================
//=============================================================================
Int parseReplayCRCInterval(char *args[], int argc)
{
#ifdef DEBUG_CRC
	if (argc > 1)
	{
		REPLAY_CRC_INTERVAL = atoi(args[1]);
	}
#endif
	return 2;
}

//=============================================================================
//=============================================================================
Int parseNoDraw(char *args[], int argc)
{
#ifdef DEBUG_CRC
	TheWritableGlobalData->m_noDraw = TRUE;
#endif
	return 1;
}

#if defined(RTS_DEBUG)

//=============================================================================
//=============================================================================
Int parseLogToConsole(char *args[], int)
{
#ifdef ALLOW_DEBUG_UTILS
	DebugSetFlags(DebugGetFlags() | DEBUG_FLAG_LOG_TO_CONSOLE);
#endif
	return 1;
}

#endif // RTS_DEBUG

//=============================================================================
//=============================================================================
Int parseNoAudio(char *args[], int)
{
	TheWritableGlobalData->m_audioOn = false;
	TheWritableGlobalData->m_speechOn = false;
	TheWritableGlobalData->m_soundsOn = false;
	TheWritableGlobalData->m_musicOn = false;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoWin(char *args[], int)
{
	TheWritableGlobalData->m_windowed = false;

	return 1;
}

Int parseFullVersion(char *args[], int num)
{
	if (TheVersion && num > 1)
	{
		TheVersion->setShowFullVersion(atoi(args[1]) != 0);
	}
	return 1;
}

Int parseNoShadows(char *args[], int)
{
	TheWritableGlobalData->m_useShadowVolumes = false;
	TheWritableGlobalData->m_useShadowDecals = false;

	return 1;
}

Int parseMapName(char *args[], int num)
{
	if (num == 2)
	{
		TheWritableGlobalData->m_mapName.set( args[ 1 ] );
		ConvertShortMapPathToLongMapPath(TheWritableGlobalData->m_mapName);
	}
	return 1;
}

Int parseHeadless(char *args[], int num)
{
	TheWritableGlobalData->m_headless = TRUE;
	TheWritableGlobalData->m_playIntro = FALSE;
	TheWritableGlobalData->m_playSizzle = FALSE;

	// TheSuperHackers @fix bobtista 03/02/2026 Set DX8Wrapper_IsWindowed to false in headless
	// mode so that ignoringAsserts() works correctly throughout the entire process lifetime,
	// including during shutdown after TheGlobalData has been destroyed.
	extern bool DX8Wrapper_IsWindowed;
	DX8Wrapper_IsWindowed = false;

	return 1;
}

// GeneralsX @feature Mr. Meeseeks 24/12/2026 Enable lightweight runtime performance telemetry via -perfStats [csv_path]
Int parsePerfStats(char *args[], int num)
{
	if (num > 1 && args[1] != nullptr && args[1][0] != '\0' && args[1][0] != '-')
	{
		GeneralsX::Diagnostics::PerfStats::enable(args[1]);
		return 2;
	}
	GeneralsX::Diagnostics::PerfStats::enable();
	return 1;
}

// GeneralsX @feature Mr. Meeseeks 08/12/2026 Select graphics driver via -graphicsDriver <id>
Int parseGraphicsDriver(char *args[], int num)
{
	if (num > 1 && args[1] != nullptr && args[1][0] != '\0')
	{
		GeneralsX::Graphics::setCommandLineGraphicsDriver(args[1]);
		return 2;
	}
	return 1;
}

// GeneralsX @feature Mr. Meeseeks 29/12/2026 Dynamic Resolution Scaling CLI flags
Int parseDynamicRes(char *args[], int num)
{
	if (num > 1 && args[1] != nullptr && args[1][0] != '\0')
	{
		if (stricmp(args[1], "on") == 0 || stricmp(args[1], "1") == 0 ||
			stricmp(args[1], "true") == 0 || stricmp(args[1], "yes") == 0)
		{
			GeneralsX::Graphics::getDynamicResolutionController().setCommandLineEnabled(true);
			return 2;
		}
		if (stricmp(args[1], "off") == 0 || stricmp(args[1], "0") == 0 ||
			stricmp(args[1], "false") == 0 || stricmp(args[1], "no") == 0)
		{
			GeneralsX::Graphics::getDynamicResolutionController().setCommandLineEnabled(false);
			return 2;
		}
		// Treat a following option (e.g. "-drs -win") as an omitted value.
	}
	GeneralsX::Graphics::getDynamicResolutionController().setCommandLineEnabled(true);
	return 1;
}

static bool parseStrictDrsInt(const char *arg, Int &outVal)
{
	if (arg == nullptr || arg[0] == '\0')
		return false;
	const unsigned char first = static_cast<unsigned char>(arg[0]);
	if (!std::isdigit(first) && arg[0] != '+')
		return false;
	errno = 0;
	char *end = nullptr;
	const long parsed = std::strtol(arg, &end, 10);
	if (end == arg || *end != '\0' || errno == ERANGE || parsed < INT_MIN || parsed > INT_MAX)
		return false;
	outVal = static_cast<Int>(parsed);
	return true;
}

static bool parseStrictDrsFloat(const char *arg, float &outVal)
{
	if (arg == nullptr || arg[0] == '\0')
		return false;
	const unsigned char first = static_cast<unsigned char>(arg[0]);
	if (!std::isdigit(first) && arg[0] != '.' && arg[0] != '+')
		return false;
	errno = 0;
	char *end = nullptr;
	const double parsed = std::strtod(arg, &end);
	if (end == arg || *end != '\0' || errno == ERANGE || !std::isfinite(parsed))
		return false;
	const float narrowed = static_cast<float>(parsed);
	if (!std::isfinite(narrowed))
		return false;
	outVal = narrowed;
	return true;
}

Int parseDrsTargetFps(char *args[], int num)
{
	Int fps = 0;
	if (num > 1 && parseStrictDrsInt(args[1], fps))
	{
		GeneralsX::Graphics::getDynamicResolutionController().setCommandLineTargetFps(fps);
		return 2;
	}
	return 1;
}

Int parseDrsMinScale(char *args[], int num)
{
	float scale = 0.0f;
	if (num > 1 && parseStrictDrsFloat(args[1], scale))
	{
		GeneralsX::Graphics::getDynamicResolutionController().setCommandLineMinScale(scale);
		return 2;
	}
	return 1;
}

Int parseDrsMaxScale(char *args[], int num)
{
	float scale = 0.0f;
	if (num > 1 && parseStrictDrsFloat(args[1], scale))
	{
		GeneralsX::Graphics::getDynamicResolutionController().setCommandLineMaxScale(scale);
		return 2;
	}
	return 1;
}

Int parseReplay(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_simulateReplays.push_back(args[1]);

		TheWritableGlobalData->m_playIntro = FALSE;
		TheWritableGlobalData->m_playSizzle = FALSE;
		TheWritableGlobalData->m_shellMapOn = FALSE;

		// Make replay playback possible while other clients (possible retail) are running
		rts::ClientInstance::setMultiInstance(TRUE);
		rts::ClientInstance::skipPrimaryInstance();

		return 2;
	}
	return 1;
}

Int parseJobs(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_simulateReplayJobs = atoi(args[1]);
		if (TheGlobalData->m_simulateReplayJobs < SIMULATE_REPLAYS_SEQUENTIAL || TheGlobalData->m_simulateReplayJobs == 0)
		{
			printf("Invalid number of jobs: %d\n", TheGlobalData->m_simulateReplayJobs);
			exit(1);
		}
		return 2;
	}
	return 1;
}

Int parseUseCwd(char *[], int)
{
	// -useCwd restores the startup working directory.
	rts::WorkingDirectory::setStartupWorkingDirectory();
	return 1;
}

Int parseSetCwd(char *args[], int num)
{
	// -setCwd <path> overrides the working directory.
	if (num > 1)
	{
		rts::WorkingDirectory::setCustomWorkingDirectory(args[1]);
		return 2;
	}
	return 1;
}

// GeneralsX @feature felipebraz 13/11/2026 Support -assetPath and -generalsAssetPath for launcher workspaces
Int parseAssetPath(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_assetPath = args[1];
		return 2;
	}
	return 1;
}

#if RTS_ZEROHOUR
Int parseGeneralsAssetPath(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_generalsAssetPath = args[1];
		return 2;
	}
	return 1;
}
#endif

Int parseDataDir(char* args[], int num)
{
	if (num > 1)
	{
		// An empty folder would load the game folder a second time.
		AsciiString dataDir = args[1];
		if (dataDir.isNotEmpty())
		{
			// The archive loader appends the file mask straight to the folder, so it needs the separator.
			FileSystem::ensureTrailingPathSeparatorInPath(dataDir);
			TheWritableGlobalData->m_dataDirs.push_back(dataDir);
		}

		return 2;
	}

	return 1;
}
Int parseXRes(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_xResolution = atoi(args[1]);
		return 2;
	}
	return 1;
}

Int parseYRes(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_yResolution = atoi(args[1]);
		return 2;
	}
	return 1;
}

#if defined(RTS_DEBUG)
//=============================================================================
//=============================================================================
Int parseLatencyAverage(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_latencyAverage = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
//=============================================================================
Int parseLatencyAmplitude(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_latencyAmplitude = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
//=============================================================================
Int parseLatencyPeriod(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_latencyPeriod = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
//=============================================================================
Int parseLatencyNoise(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_latencyNoise = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
//=============================================================================
Int parsePacketLoss(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_packetLoss = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
//=============================================================================
Int parseLowDetail(char *args[], int num)
{
	TheWritableGlobalData->m_terrainLOD = TERRAIN_LOD_MIN;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoDynamicLOD(char *args[], int num)
{
	TheWritableGlobalData->m_enableDynamicLOD = FALSE;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseNoStaticLOD(char *args[], int num)
{
	TheWritableGlobalData->m_enableStaticLOD = FALSE;

	return 1;
}

//=============================================================================
//=============================================================================
Int parseFPSLimit(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_framesPerSecondLimit = atoi(args[1]);
	}
	return 2;
}

//=============================================================================
Int parseNoViewLimit(char *args[], int)
{
	TheWritableGlobalData->m_useCameraConstraints = FALSE;

	return 1;
}

Int parseWireframe(char *args[], int)
{
	TheWritableGlobalData->m_wireframe = TRUE;

	return 1;
}

Int parseShowCollision(char *args[], int)
{
	TheWritableGlobalData->m_showCollisionExtents = TRUE;

	return 1;
}

Int parseNoShowClientPhysics(char *args[], int)
{
	TheWritableGlobalData->m_showClientPhysics = FALSE;

	return 1;
}

Int parseShowTerrainNormals(char *args[], int)
{
	TheWritableGlobalData->m_showTerrainNormals = TRUE;

	return 1;
}

Int parseStateMachineDebug(char *args[], int)
{
	TheWritableGlobalData->m_stateMachineDebug = TRUE;

	return 1;
}

Int parseJabber(char *args[], int)
{
	TheWritableGlobalData->m_jabberOn = TRUE;

	return 1;
}

Int parseMunkee(char *args[], int)
{
	TheWritableGlobalData->m_munkeeOn = TRUE;

	return 1;
}
#endif // defined(RTS_DEBUG)

Int parseScriptDebug(char *args[], int)
{
	TheWritableGlobalData->m_scriptDebug = TRUE;
	TheWritableGlobalData->m_winCursors = TRUE;

	return 1;
}

Int parseParticleEdit(char *args[], int)
{
	TheWritableGlobalData->m_particleEdit = TRUE;
	TheWritableGlobalData->m_winCursors = TRUE;
	TheWritableGlobalData->m_windowed = TRUE;

	return 1;
}


Int parseBuildMapCache(char *args[], int)
{
	TheWritableGlobalData->m_buildMapCache = true;

	return 1;
}


#if defined(RTS_DEBUG) || defined(_ALLOW_DEBUG_CHEATS_IN_RELEASE)
Int parsePreload( char *args[], int num )
{
	TheWritableGlobalData->m_preloadAssets = TRUE;

	return 1;
}
#endif


#if defined(RTS_DEBUG)
Int parseDisplayDebug(char *args[], int)
{
	TheWritableGlobalData->m_displayDebug = TRUE;

	return 1;
}

static Bool s_hasSaveTo = FALSE;

static Bool isReservedSaveFilename(const char *filename)
{
	const char *reservedNames[] = {
		"CON", "PRN", "AUX", "NUL",
		"COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
		"LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
	};
	// Windows reserves device names even when followed by an extension.
	size_t baseLength = strcspn(filename, ".");
	while (baseLength > 0 && filename[baseLength - 1] == ' ')
	{
		--baseLength;
	}
	for (size_t i = 0; i < ARRAY_SIZE(reservedNames); ++i)
	{
		if (baseLength == strlen(reservedNames[i]) && strnicmp(filename, reservedNames[i], baseLength) == 0)
		{
			return TRUE;
		}
	}
	return FALSE;
}

Int parseSaveAtFrame(char *args[], int num)
{
	if (num <= 1)
	{
		printf("Missing frame number for -saveatframe\n");
		exit(1);
	}

	if (!TheGlobalData->m_simulateReplays.empty())
	{
		printf("-saveatframe cannot be used with -replay\n");
		exit(1);
	}

	char *end;
	errno = 0;
	const long frame = strtol(args[1], &end, 10);
	if (errno == ERANGE || end == args[1] || *end != '\0' || frame <= 0 || frame > INT_MAX)
	{
		printf("Invalid frame number for -saveatframe: '%s'\n", args[1]);
		exit(1);
	}

	TheWritableGlobalData->m_saveAtFrame = static_cast<Int>(frame);
	return 2;
}

Int parseSaveTo(char *args[], int num)
{
	if (num <= 1 || args[1][0] == '\0' || args[1][0] == '-')
	{
		printf("Missing filename for -saveto\n");
		exit(1);
	}

	if (strpbrk(args[1], "/\\:") != nullptr || strcmp(args[1], ".") == 0 || strcmp(args[1], "..") == 0)
	{
		printf("-saveto requires a filename without a directory\n");
		exit(1);
	}

	if (isReservedSaveFilename(args[1]))
	{
		printf("-saveto cannot use a reserved Windows device name\n");
		exit(1);
	}

	AsciiString filename = args[1];
	if (!filename.endsWithNoCase(".sav"))
	{
		filename.concat(".sav");
	}
	TheWritableGlobalData->m_saveToFile = filename;
	s_hasSaveTo = TRUE;
	return 2;
}

#endif

// GeneralsX @build dx8wasm - the release browser build launches maps from the command line.
#if defined(RTS_DEBUG) || defined(__EMSCRIPTEN__)
Int parseFile(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_initialFile = args[1];
		ConvertShortMapPathToLongMapPath(TheWritableGlobalData->m_initialFile);

		// GeneralsX @bugfix fadi-labib 24/12/2026 Skip the movies here, because the Intro
		// reads these flags when GameClient is created, before GameEngine::init handles the map.
		TheWritableGlobalData->m_playIntro = FALSE;
		TheWritableGlobalData->m_playSizzle = FALSE;
	}
	return 2;
}

// GeneralsX @build dx8wasm - stress the -file skirmish (Brutal AI + huge starting cash)
// so an army builds and fights fast, making the state-dependent in-game slowdown
// reproduce in a headless capture. No-op without -file.
Int parseStress(char *args[], int)
{
	TheWritableGlobalData->m_wasmStressSkirmish = TRUE;
	return 1;
}

// GeneralsX @build dx8wasm - pick the -file skirmish AI level from the launcher
// (easy|medium|hard). The skirmish setup UI isn't wired on web yet, so this is how a
// difficulty is chosen; the -file path (GameEngine.cpp) maps it to the AI slot state
// and the game difficulty. No-op without -file.
// GeneralsX @build dx8wasm - `-campaign` makes `-file <map>` start a SINGLE-PLAYER mission
// (map scripts, objectives, scripted opponents) instead of the synthetic 2-player skirmish
// the bare -file path builds. Campaign is otherwise unreachable headlessly: it lives behind
// shell menu buttons, and synthetic clicks register hover but do not activate SDL buttons.
// No-op without -file.
Int parseCampaign(char *args[], int num)
{
	TheWritableGlobalData->m_wasmCampaign = TRUE;
	return 1;
}

// GeneralsX @build dx8wasm - `-skirmishonly` builds the lean, focused variant: skirmish is the
// whole game. It hides every route that is either impossible on the web or unverified, so a
// player cannot walk into a dead end:
//
//   hidden : campaign (Solo Play faction picks), Generals Challenge, Load Game, Replays
//   forced : cinematics off (the .bik reel is not bundled anyway, so those routes just stall)
//   kept   : Skirmish, Multiplayer (LAN over WebRTC -- the same skirmish, with people),
//            Options, Credits, Exit
//
// LAN is deliberately kept: in this game multiplayer IS skirmish -- same maps, same game-options
// menu, just human opponents. Campaign is the genuinely different mode, and it is the one with
// unverified mission-to-mission progression. Drop LAN too by hiding buttonMultiPlayer alongside
// the others in MainMenuInit.
Int parseSkirmishOnly(char *args[], int num)
{
	TheWritableGlobalData->m_wasmSkirmishOnly = TRUE;
	// No cinematics, ever. The .bik reel is opt-in at packaging time (~282 MB) and is not
	// bundled by default, so on a normal boot GameClient::update would sit in the movie branch
	// waiting for a logo that will never load. Turning both off here means the menu comes up
	// immediately instead of after a stall.
	TheWritableGlobalData->m_playIntro = FALSE;
	TheWritableGlobalData->m_playSizzle = FALSE;
	return 1;
}

Int parseAIDifficulty(char *args[], int num)
{
	if (num > 1)
	{
		AsciiString d = args[1];
		d.toLower();
		if (d == "hard" || d == "brutal") TheWritableGlobalData->m_wasmAIDifficulty = 2;
		else if (d == "medium" || d == "normal" || d == "med") TheWritableGlobalData->m_wasmAIDifficulty = 1;
		else TheWritableGlobalData->m_wasmAIDifficulty = 0;   // easy / anything else
		return 2;
	}
	return 1;
}

// GeneralsX @build dx8wasm - LLM-general MCP bridge: opt-in real-time slow-mo
// (FramePacer logic-time-scale) so a slow external strategist loop (LLM
// round-trips of 1-5s) can keep up with a live skirmish. OFF by default;
// only enabled when this arg is present on the command line, so a normal
// launch (no -slowmo) is completely unaffected.
Int parseSlowmo(char *args[], int)
{
	TheWritableGlobalData->m_wasmSlowmoSkirmish = TRUE;
	return 1;
}

// GeneralsX @build dx8wasm - `-slowmofps N` sets the logic rate slow-mo runs at (1..30, 30 = real
// time). Only matters with -slowmo or -bridge; alone it changes nothing.
Int parseSlowmoFps(char *args[], int num)
{
	if (num > 1)
	{
		Int fps = atoi(args[1]);
		if (fps < 1) fps = 1;
		if (fps > LOGICFRAMES_PER_SECOND) fps = LOGICFRAMES_PER_SECOND;
		TheWritableGlobalData->m_wasmSlowmoFps = fps;
		return 2;
	}
	return 1;
}

// GeneralsX @build dx8wasm - `-control` creates the LLM-general ControlBridge and lets it
// drain the /control channel, without the rest of -bridge (no slow-mo, slot 0 stays human).
// The per-op wire tests use it. Without -control or -bridge no bridge exists at all: its
// per-frame tick is a synchronous call to the browser main thread, which a normal game
// must not pay for.
Int parseControl(char *args[], int)
{
	TheWritableGlobalData->m_wasmControlBridge = TRUE;
	return 1;
}

// GeneralsX @build dx8wasm - LLM-general MCP bridge opt-in. Bundles the pieces a
// live LLM strategist session needs so a plain launch stays untouched:
//  * slow-mo (reuses the -slowmo FramePacer scaling) so a 1-5s LLM round-trip can
//    keep up with the skirmish clock;
//  * marks the boot as bridge-driven (m_wasmBridgeSkirmish) — the ControlBridge
//    binds m_bridgePlayerIndex to the knob-having skirmish AI (the player that
//    owns a build list AND production teams), NOT the human slot, so observe()
//    and every write-op act on one coherent, controllable player (fixes C4).
// Off by default; only set when -bridge is on the command line.
Int parseBridge(char *args[], int)
{
	TheWritableGlobalData->m_wasmControlBridge = TRUE;    // -bridge needs the bridge itself
	TheWritableGlobalData->m_wasmBridgeSkirmish = TRUE;
	TheWritableGlobalData->m_wasmSlowmoSkirmish = TRUE;   // slow the sim so a slow LLM loop keeps up
	return 1;
}

// GeneralsX @build dx8wasm - gameplay dataset (R1, generals-dx8wasm docs/DATASET.md). Every flag
// below is opt-in and only read by the -file skirmish bootstrap (GameEngine.cpp) or, for
// -statedump, by the replay playback path (DatasetDump.cpp). Without them nothing changes.
static Int wasmParseDifficulty(const char* s)
{
	AsciiString d = s;
	d.toLower();
	if (d == "hard" || d == "brutal" || d == "2") return 2;
	if (d == "medium" || d == "normal" || d == "med" || d == "1") return 1;
	return 0;
}

// -aivsai: both -file skirmish slots are skirmish AIs; nobody plays. The match ends by itself
// (exitGame, which also closes the replay cleanly) when a side is defeated or -maxframes is hit.
Int parseAIvsAI(char *args[], int)
{
	TheWritableGlobalData->m_wasmAIvsAI = TRUE;
	return 1;
}

// -factions A,B: PlayerTemplate names for slots 0 and 1, e.g. FactionAmerica,FactionGLAToxinGeneral.
Int parseFactions(char *args[], int num)
{
	if (num > 1)
	{
		AsciiString all = args[1];
		AsciiString a, b;
		all.nextToken(&a, ",");
		all.nextToken(&b, ",");
		TheWritableGlobalData->m_wasmSlotFaction[0] = a;
		TheWritableGlobalData->m_wasmSlotFaction[1] = b;
		return 2;
	}
	return 1;
}

// Per-slot level for -aidiffs: the three classic levels plus "maverick" (3), the Maverick Army AI.
static Int wasmParseSlotDifficulty(const char* s)
{
	AsciiString d = s;
	d.toLower();
	if (d == "maverick" || d == "3") return 3;
	return wasmParseDifficulty(s);
}

// -ailog: under -aivsai, write the AI's decisions to /tmp/gxdataset/decisions.ndjson.
Int parseAILog(char *args[], int)
{
	TheWritableGlobalData->m_wasmAILog = TRUE;
	return 1;
}

// -preloadsides: load the models of the factions in the match on the loading screen (GameLogic::startNewGame).
Int parsePreloadSides(char *args[], int)
{
	TheWritableGlobalData->m_wasmPreloadSides = TRUE;
	return 1;
}

// -logicbatch N: under -aivsai, run N logic frames per rendered frame. Nobody watches these matches and
// drawing is nearly all of their wall time. Results are the same: logic never reads the renderer.
Int parseLogicBatch(char *args[], int num)
{
	if (num > 1)
	{
		const Int n = atoi(args[1]);
		TheWritableGlobalData->m_wasmLogicBatch = n < 1 ? 1 : (n > 120 ? 120 : n);
		return 2;
	}
	return 1;
}

// -aitune SLOT:Key=Value[,Key=Value...]: under -aivsai, override AIData rates for ONE slot (0 or 1).
Int parseAITune(char *args[], int num)
{
	if (num > 1)
	{
		const char* s = args[1];
		if ((s[0] == '0' || s[0] == '1') && s[1] == ':')
			TheWritableGlobalData->m_wasmSlotAITune[s[0] - '0'] = s + 2;
		return 2;
	}
	return 1;
}

// -aidiffs a,b: per-slot AI level for -aivsai (easy|medium|hard|maverick each).
Int parseAIDiffs(char *args[], int num)
{
	if (num > 1)
	{
		AsciiString all = args[1];
		AsciiString a, b;
		all.nextToken(&a, ",");
		all.nextToken(&b, ",");
		if (!a.isEmpty()) TheWritableGlobalData->m_wasmSlotAIDifficulty[0] = wasmParseSlotDifficulty(a.str());
		if (!b.isEmpty()) TheWritableGlobalData->m_wasmSlotAIDifficulty[1] = wasmParseSlotDifficulty(b.str());
		return 2;
	}
	return 1;
}

// -gameseed N: the -file skirmish's game seed (default 1).
Int parseGameSeed(char *args[], int num)
{
	if (num > 1)
	{
		Int seed = atoi(args[1]);
		if (seed < 0) seed = -seed;
		TheWritableGlobalData->m_wasmGameSeed = seed;
		return 2;
	}
	return 1;
}

// -maxframes N: -aivsai ends the match at logic frame N (0 = no cap).
Int parseMaxFrames(char *args[], int num)
{
	if (num > 1)
	{
		Int n = atoi(args[1]);
		TheWritableGlobalData->m_wasmMatchMaxFrames = n > 0 ? n : 0;
		return 2;
	}
	return 1;
}

// -statedump K: while a -replay plays back, write full-information state every K logic frames.
Int parseStateDump(char *args[], int num)
{
	if (num > 1)
	{
		Int k = atoi(args[1]);
		TheWritableGlobalData->m_wasmStateDumpEvery = k > 0 ? k : 0;
		return 2;
	}
	return 1;
}

// -fogevery N: with -statedump, the shroud grid cadence in logic frames (0 = no fog grid).
Int parseFogEvery(char *args[], int num)
{
	if (num > 1)
	{
		Int n = atoi(args[1]);
		TheWritableGlobalData->m_wasmStateDumpFogEvery = n > 0 ? n : 0;
		return 2;
	}
	return 1;
}

// -keephulks: with -statedump, keep the non-gameplay objects (hulks, debris, beams, parachutes).
Int parseKeepHulks(char *args[], int)
{
	TheWritableGlobalData->m_wasmStateDumpKeepHulks = TRUE;
	return 1;
}
#endif

#if defined(RTS_DEBUG)


Int parsePreloadEverything( char *args[], int num )
{
	TheWritableGlobalData->m_preloadAssets = TRUE;
	TheWritableGlobalData->m_preloadEverything = TRUE;

	return 1;
}

Int parseLogAssets( char *args[], int num )
{
	FILE *logfile=fopen("PreloadedAssets.txt","w");
	if (logfile)	//clear the file
		fclose(logfile);
	TheWritableGlobalData->m_preloadReport = TRUE;

	return 1;
}

/// begin stuff for VTUNE
Int parseVTune ( char *args[], int num )
{
	TheWritableGlobalData->m_vTune = TRUE;

	return 1;
}
/// end stuff for VTUNE

#endif // defined(RTS_DEBUG)

Int parseLoadSave(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_loadSaveGame = args[1];
		TheWritableGlobalData->m_shellMapOn = FALSE;
		TheWritableGlobalData->m_playIntro = FALSE;
		TheWritableGlobalData->m_playSizzle = FALSE;

		return 2;
	}
	return 1;
}

Int parseLoadReplay(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_loadReplayGame = args[1];
		TheWritableGlobalData->m_shellMapOn = FALSE;
		TheWritableGlobalData->m_playIntro = FALSE;
		TheWritableGlobalData->m_playSizzle = FALSE;

		return 2;
	}
	return 1;
}

Int parseIgnoreReplaySyncErrors(char *args[], int)
{
	TheDebugIgnoreReplaySyncErrors = true;

	return 1;
}

//=============================================================================
//=============================================================================

Int parseNoFX(char *args[], int)
{
	TheWritableGlobalData->m_useFX = FALSE;

	return 1;
}

#if defined(RTS_DEBUG) && ENABLE_CONFIGURABLE_SHROUD
Int parseNoShroud(char *args[], int)
{
	TheWritableGlobalData->m_shroudOn = FALSE;

	return 1;
}
#endif

Int parseForceBenchmark(char *args[], int)
{
	TheWritableGlobalData->m_forceBenchmark = TRUE;

	return 1;
}

Int parseNoMoveCamera(char *args[], int)
{
	TheWritableGlobalData->m_disableCameraMovement = true;

	return 1;
}

#if defined(RTS_DEBUG)
Int parseNoCinematic(char *args[], int)
{
	TheWritableGlobalData->m_disableCameraMovement = true;
	TheWritableGlobalData->m_disableMilitaryCaption = true;
	TheWritableGlobalData->m_disableCameraFade = true;
	TheWritableGlobalData->m_disableScriptedInputDisabling = true;

	return 1;
}
#endif

Int parseSync(char *args[], int)
{
	TheDebugIgnoreSyncErrors = true;

	return 1;
}

Int parseNoShellMap(char *args[], int)
{
	TheWritableGlobalData->m_shellMapOn = FALSE;

	return 1;
}

Int parseNoShaders(char *args[], int)
{
	TheWritableGlobalData->m_chipSetType = 1;	//force to a voodoo card which uses least amount of features.

	return 1;
}

Int parseNoLogo(char *args[], int)
{
	TheWritableGlobalData->m_playIntro = FALSE;
	TheWritableGlobalData->m_playSizzle = FALSE;

	return 1;
}

Int parseShellMap(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_shellMapName = args[1];
	}
	return 2;
}

Int parseNoWindowAnimation(char *args[], int num)
{
	TheWritableGlobalData->m_animateWindows = FALSE;

	return 1;
}

Int parseWinCursors(char *args[], int num)
{
	TheWritableGlobalData->m_winCursors = TRUE;

	return 1;
}

Int parseQuickStart( char *args[], int num )
{
	parseNoLogo( args, num );
	parseNoShellMap( args, num );
	parseNoWindowAnimation( args, num );
	return 1;
}

Int parseConstantDebug( char *args[], int num )
{
	TheWritableGlobalData->m_constantDebugUpdate = TRUE;

	return 1;
}

#if defined(RTS_DEBUG)
Int parseExtraLogging( char *args[], int num )
{
	TheWritableGlobalData->m_extraLogging = TRUE;

	return 1;
}
#endif

//-allAdvice feature
/*
Int parseAllAdvice( char *args[], int num )
{
	TheWritableGlobalData->m_allAdvice = TRUE;

	return 1;
}
*/

Int parseShowTeamDot( char *args[], int num )
{
	TheWritableGlobalData->m_showTeamDot = TRUE;

	return 1;
}


#if defined(RTS_DEBUG)
Int parseSelectAll( char *args[], int num )
{
	TheWritableGlobalData->m_allowUnselectableSelection = TRUE;

	return 1;
}

Int parseRunAhead( char *args[], Int num )
{
	if (num > 2)
	{
		// GeneralsX @feature Captain97r 12/12/2026 Keep explicit runahead bounds in ticks across network sessions.
		overrideNetworkRunAhead(atoi(args[1]), atoi(args[2]));
	}
	return 3;
}
#endif


Int parseSeed(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_fixedSeed = atoi(args[1]);
	}
	return 2;
}

Int parseIncrAGPBuf(char *args[], int num)
{
	TheWritableGlobalData->m_incrementalAGPBuf = TRUE;

	return 1;
}

Int parseNetMinPlayers(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_netMinPlayers = atoi(args[1]);
	}
	return 2;
}

Int parsePlayStats(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_playStats  = atoi(args[1]);
	}
	return 2;
}

Int parseDemoLoadScreen(char *args[], int num)
{
	TheWritableGlobalData->m_loadScreenDemo = TRUE;

	return 1;
}

#if defined(RTS_DEBUG)
Int parseSaveStats(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_saveStats = TRUE;
		TheWritableGlobalData->m_baseStatsDir = args[1];
	}
	return 2;
}
#endif

#if defined(RTS_DEBUG)
Int parseSaveAllStats(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_saveStats = TRUE;
		TheWritableGlobalData->m_baseStatsDir = args[1];
		TheWritableGlobalData->m_saveAllStats = TRUE;
	}
	return 2;
}
#endif

#if defined(RTS_DEBUG)
Int parseLocalMOTD(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_useLocalMOTD = TRUE;
		TheWritableGlobalData->m_MOTDPath = args[1];
	}
	return 2;
}
#endif

#if defined(RTS_DEBUG)
Int parseCameraDebug(char *args[], int num)
{
	TheWritableGlobalData->m_debugCamera = TRUE;

	return 1;
}
#endif

#if defined(RTS_DEBUG)
Int parseBenchmark(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_benchmarkTimer = atoi(args[1]);
		TheWritableGlobalData->m_playStats  = atoi(args[1]);
	}
	return 2;
}
#endif

#if defined(RTS_DEBUG)
#ifdef DUMP_PERF_STATS
Int parseStats(char *args[], int num)
{
	if (num > 1)
	{
		TheWritableGlobalData->m_dumpStatsAtInterval = TRUE;
		TheWritableGlobalData->m_statsInterval  = atoi(args[1]);
	}
	return 2;
}
#endif
#endif

#ifdef DEBUG_CRASHING
Int parseIgnoreAsserts(char *args[], int num)
{
	if (num > 0)
	{
		TheWritableGlobalData->m_debugIgnoreAsserts = true;
	}
	return 1;
}
#endif

#ifdef DEBUG_STACKTRACE
Int parseIgnoreStackTrace(char *args[], int num)
{
	if (num > 0)
	{
		TheWritableGlobalData->m_debugIgnoreStackTrace = true;
	}
	return 1;
}
#endif

Int parseNoFPSLimit(char *args[], int num)
{
	TheWritableGlobalData->m_useFpsLimit = false;
	TheWritableGlobalData->m_framesPerSecondLimit = 30000;

	return 1;
}

Int parseDumpAssetUsage(char *args[], int num)
{
	TheWritableGlobalData->m_dumpAssetUsage = true;

	return 1;
}

Int parseJumpToFrame(char *args[], int num)
{
	if (num > 1)
	{
		parseNoFPSLimit(args, num);
		TheWritableGlobalData->m_noDraw = atoi(args[1]);
		return 2;
	}
	return 1;
}

Int parseUpdateImages(char *args[], int num)
{
	TheWritableGlobalData->m_shouldUpdateTGAToDDS = TRUE;

	return 1;
}

Int parseMod(char *args[], Int num)
{
	if (num > 1)
	{
		AsciiString modPath = args[1];
		if (strchr(modPath.str(), ':') || modPath.startsWith("/") || modPath.startsWith("\\"))
		{
			// full path passed in.  Don't append base path.
		}
		else
		{
#if RTS_GENERALS
			// TheSuperHackers @info L3-M 12/12/2026 GameData.ini has not set the user data folder yet.
			modPath.format("%s%s", GlobalData::getDefaultUserDataPath().str(), args[1]);
#else
			modPath.format("%s%s", TheGlobalData->getPath_UserData().str(), args[1]);
#endif
		}
		DEBUG_LOG(("Looking for mod '%s'", modPath.str()));

		// now check for dir-ness
		struct _stat statBuf;
		if (_stat(modPath.str(), &statBuf) != 0)
		{
			DEBUG_LOG(("Could not _stat() mod."));
			return 2; // could not stat the file/dir.
		}

		if (statBuf.st_mode & _S_IFDIR)
		{
			FileSystem::ensureTrailingPathSeparatorInPath(modPath);
			DEBUG_LOG(("Mod dir is '%s'.", modPath.str()));
			TheWritableGlobalData->m_modDirs.push_back(modPath);
		}
		else
		{
			DEBUG_LOG(("Mod file is '%s'.", modPath.str()));
		}

		TheWritableGlobalData->m_modPaths.push_back(modPath);
		return 2;
	}
	return 1;
}

#ifdef DEBUG_LOGGING
Int parseSetDebugLevel(char *args[], int num)
{
	if (num > 1)
	{
		AsciiString val = args[1];
		for (Int i=0; i<DEBUG_LEVEL_MAX; ++i)
		{
			if (val == TheDebugLevels[i])
			{
				DebugLevelMask |= 1<<i;
				break;
			}
		}
	}
	return 2;
}

Int parseClearDebugLevel(char *args[], int num)
{
	if (num > 1)
	{
		AsciiString val = args[1];
		for (Int i=0; i<DEBUG_LEVEL_MAX; ++i)
		{
			if (val == TheDebugLevels[i])
			{
				DebugLevelMask &= ~(1<<i);
				break;
			}
		}
	}
	return 2;
}
#endif

// GeneralsX @feature dogefly233/felipebraz 13/11/2026 Allow loose files on disk to override mod archives (#397)
Int parseLooseWins(char *args[], int num)
{
	if (TheWritableGlobalData)
	{
		TheWritableGlobalData->m_looseFilesWin = TRUE;
	}
	return 1;
}

// Initial Params are parsed before Windows Creation.
// Note that except for TheGlobalData, no other global objects exist yet when these are parsed.
static CommandLineParam paramsForStartup[] =
{
	// GeneralsX @feature dogefly233/felipebraz 13/11/2026 Force loose files on disk to override mod archives (#397)
	{ "-looseWins", parseLooseWins },

	{ "-win", parseWin },
	{ "-fullscreen", parseNoWin },

	// TheSuperHackers @feature helmutbuhler 11/04/2025
	// This runs the game without a window, graphics, input and audio. You can combine this with -replay
	{ "-headless", parseHeadless },

	// GeneralsX @feature Mr. Meeseeks 08/12/2026 Select modular graphics driver ("auto", "dxvk", "d3d8to9", "d3d8", "webgpu", "null")
	{ "-graphicsDriver", parseGraphicsDriver },

	// GeneralsX @feature Mr. Meeseeks 29/12/2026 Dynamic Resolution Scaling (DRS) CLI overrides
	{ "-dynamicRes", parseDynamicRes },
	{ "-drs", parseDynamicRes },
	{ "-drsTargetFps", parseDrsTargetFps },
	{ "-drsMinScale", parseDrsMinScale },
	{ "-drsMaxScale", parseDrsMaxScale },

	// GeneralsX @feature Mr. Meeseeks 24/12/2026 Enable lightweight runtime perf telemetry ("-perfStats" or "-perfStats path.csv")
	{ "-perfStats", parsePerfStats },

	// TheSuperHackers @feature helmutbuhler 13/04/2025
	// Play back a replay. Pass the filename including .rep afterwards.
	// You can pass this multiple times to play back multiple replays.
	// You can also include wildcards. The file must be in the replay folder or in a subfolder.
	{ "-replay", parseReplay },

	// TheSuperHackers @feature helmutbuhler 23/05/2025
	// Simulate each replay in a separate process and use 1..N processes at the same time.
	// (If you have 4 cores, call it with -jobs 4)
	// If you do not call this, all replays will be simulated in sequence in the same process.
	{ "-jobs", parseJobs },

	// TheSuperHackers @feature CryoTheRenegade 14/08/2026
	// Use the current working directory as provided by the OS, or an explicit path.
	// The last successful selection wins; otherwise use the executable directory.
	{ "-setCwd", parseSetCwd },
	{ "-useCwd", parseUseCwd },

	// GeneralsX @feature felipebraz 13/11/2026 Support -assetPath and -generalsAssetPath for launcher workspaces
	{ "-assetPath", parseAssetPath },
#if RTS_ZEROHOUR
	{ "-generalsAssetPath", parseGeneralsAssetPath },
#endif
	// TheSuperHackers @feature CryoTheRenegade 17/10/2026
	// Load .big files from this folder after the game folder. Repeat it for more folders. Earlier folders take priority.
	// In Zero Hour, the Generals InstallPath registry folder loads after them. Relative paths are resolved from the working directory.
	{ "-dataDir", parseDataDir },

	// TheSuperHackers @bugfix L3-M 12/12/2026 Load mod BIG files before game BIG files.
	// TheSuperHackers @feature L3-M 12/12/2026 Repeat -mod for each BIG file or folder. Earlier mods take priority.
	{ "-mod", parseMod },
};

// Parsed on its own, before GameData.ini is loaded, so the mod's archives are mounted
// in time for its GameData.ini to override the retail one.
static CommandLineParam paramsForModInit[] =
{
	{ "-mod", parseMod },
};

// These Params are parsed during Engine Init after GameData.ini is loaded
static CommandLineParam paramsForEngineInit[] =
{
	{ "-nologo", parseNoLogo }, // TheSuperHackers @tweak Is now available in Release builds.
	{ "-noshellmap", parseNoShellMap },
	{ "-noShellAnim", parseNoWindowAnimation }, // TheSuperHackers @tweak Is now available in Release builds.
	{ "-xres", parseXRes },
	{ "-yres", parseYRes },
	{ "-fullVersion", parseFullVersion },
	{ "-particleEdit", parseParticleEdit },
	{ "-scriptDebug", parseScriptDebug },
	{ "-playStats", parsePlayStats },
	{ "-noshaders", parseNoShaders },
	{ "-quickstart", parseQuickStart },
	{ "-useWaveEditor", parseUseWaveEditor },

	// TheSuperHackers @feature bobtista 22/07/2026 Load a save game file from the command line.
	{ "-loadsave", parseLoadSave },

	// TheSuperHackers @feature bobtista 08/08/2026 Play a replay file from the command line.
	{ "-loadreplay", parseLoadReplay },

	// TheSuperHackers @feature bobtista 08/08/2026 Continue replay playback on CRC mismatches and only log them.
	{ "-ignoreReplaySyncErrors", parseIgnoreReplaySyncErrors },

	// TheSuperHackers @feature xezon 03/08/2025 Force full viewport for 'Control Bar Pro' Addons like GenTool did it.
	{ "-forcefullviewport", parseFullViewport },

#if defined(RTS_DEBUG)
	{ "-noaudio", parseNoAudio },
	{ "-map", parseMapName },
	{ "-nomusic", parseNoMusic },
	{ "-novideo", parseNoVideo },
	{ "-noLogOrCrash", parseNoLogOrCrash },
	{ "-FPUPreserve", parseFPUPreserve },
	{ "-benchmark", parseBenchmark },
#ifdef DUMP_PERF_STATS
	{ "-stats", parseStats },
#endif
	{ "-saveStats", parseSaveStats },
	{ "-localMOTD", parseLocalMOTD },
	{ "-UseCSF", parseUseCSF },
	{ "-NoInputDisable", parseNoInputDisable },
#endif
#ifdef DEBUG_CRC
	// TheSuperHackers @info helmutbuhler 04/09/2025
	// The following arguments are useful for CRC debugging.
	// Note that you need to have a debug or internal configuration build in order to use this.
	// Release configuration also works if RELEASE_DEBUG_LOGGING is defined in Debug.h
	// Also note that all players need to play in the same configuration, otherwise mismatch will
	// occur almost immediately.
	// Try this if you want to play the game and have useful debug information in case mismatch occurs:
	// -ignoreAsserts -DebugCRCFromFrame 0 -VerifyClientCRC -LogObjectCRCs -NetCRCInterval 1
	// After mismatch occurs, you can examine the logfile and also reproduce the crc from the replay with this (and diff that with the log):
	// -ignoreAsserts -DebugCRCFromFrame xxx -LogObjectCRCs -SaveDebugCRCPerFrame crc

	// After which frame to log crc logging. Call with 0 to log all frames and with -1 to log none (default).
	{ "-DebugCRCFromFrame", parseDebugCRCFromFrame },

	// Last frame to log
	{ "-DebugCRCUntilFrame", parseDebugCRCUntilFrame },

	// Save data involving CRC calculation to a binary file. (This isn't that useful.)
	{ "-KeepCRCSaves", parseKeepCRCSave },

	// TheSuperHackers @feature helmutbuhler 04/09/2025
	// Store CRC Debug Logging into a separate file for each frame.
	// Pass the foldername after this where those files are to be stored.
	// This is useful for replay analysis.
	// Note that the passed folder is deleted if it already exists for every started game.
	{ "-SaveDebugCRCPerFrame", parseSaveDebugCRCPerFrame },

	{ "-CRCLogicModuleData", parseCRCLogicModuleData },
	{ "-CRCClientModuleData", parseCRCClientModuleData },

	// Verify that Game Logic CRC doesn't change during client update.
	// Client update is only for visuals and not supposed to change the crc.
	// (This is implemented using CRCVerification class in GameEngine::update)
	{ "-VerifyClientCRC", parseVerifyClientCRC },

	// Write out binary crc data pre and post client update to "clientPre.crc" and "clientPost.crc"
	{ "-ClientDeepCRC", parseClientDeepCRC },

	// Log CRC of Objects and Weapons (See Object::crc and Weapon::crc)
	{ "-LogObjectCRCs", parseLogObjectCRCs },

	// Number of frames between each CRC check between all players in multiplayer games
	// (if not all crcs are equal, mismatch occurs).
	{ "-NetCRCInterval", parseNetCRCInterval },

	// Number of frames between each CRC that is written to replay files in singleplayer games.
	{ "-ReplayCRCInterval", parseReplayCRCInterval },
#endif
#if defined(RTS_DEBUG)
	{ "-saveAllStats", parseSaveAllStats },
	{ "-noDraw", parseNoDraw },
	{ "-nomilcap", parseNoMilCap },
	{ "-nofade", parseNoFade },
	{ "-nomovecamera", parseNoMoveCamera },
	{ "-nocinematic", parseNoCinematic },
	{ "-packetloss", parsePacketLoss },
	{ "-latAvg", parseLatencyAverage },
	{ "-latAmp", parseLatencyAmplitude },
	{ "-latPeriod", parseLatencyPeriod },
	{ "-latNoise", parseLatencyNoise },
	{ "-noViewLimit", parseNoViewLimit },
	{ "-lowDetail", parseLowDetail },
	{ "-noDynamicLOD", parseNoDynamicLOD },
	{ "-noStaticLOD", parseNoStaticLOD },
	{ "-fps", parseFPSLimit },
	{ "-wireframe", parseWireframe },
	{ "-showCollision", parseShowCollision },
	{ "-noShowClientPhysics", parseNoShowClientPhysics },
	{ "-showTerrainNormals", parseShowTerrainNormals },
	{ "-stateMachineDebug", parseStateMachineDebug },
	{ "-jabber", parseJabber },
	{ "-munkee", parseMunkee },
	{ "-displayDebug", parseDisplayDebug },
	{ "-file", parseFile },
	// TheSuperHackers @feature bobtista 14/08/2026 Save at a chosen logic frame and quit for unattended save/load tests.
	{ "-saveatframe", parseSaveAtFrame },
	{ "-saveto", parseSaveTo },

//	{ "-preload", parsePreload },

	{ "-preloadEverything", parsePreloadEverything },
	{ "-logAssets", parseLogAssets },
	{ "-netMinPlayers", parseNetMinPlayers },
	{ "-DemoLoadScreen", parseDemoLoadScreen },
	{ "-cameraDebug", parseCameraDebug },
	{ "-logToCon", parseLogToConsole },
	{ "-vTune", parseVTune },
	{ "-selectTheUnselectable", parseSelectAll },
	{ "-RunAhead", parseRunAhead },
#if ENABLE_CONFIGURABLE_SHROUD
	{ "-noshroud", parseNoShroud },
#endif
	{ "-forceBenchmark", parseForceBenchmark },
	{ "-buildmapcache", parseBuildMapCache },
	{ "-noshadowvolumes", parseNoShadows },
	{ "-nofx", parseNoFX },
	{ "-ignoresync", parseSync },
	{ "-shellmap", parseShellMap },
	{ "-winCursors", parseWinCursors },
	{ "-constantDebug", parseConstantDebug },
	{ "-seed", parseSeed },
	{ "-noagpfix", parseIncrAGPBuf },
	{ "-noFPSLimit", parseNoFPSLimit },
	{ "-dumpAssetUsage", parseDumpAssetUsage },
	{ "-jumpToFrame", parseJumpToFrame },
	{ "-updateImages", parseUpdateImages },
	{ "-showTeamDot", parseShowTeamDot },
	{ "-extraLogging", parseExtraLogging },
#endif
	// GeneralsX @build dx8wasm - -file/-map are RTS_DEBUG-only above; the browser
	// build is a release config, so re-enable command-line map launch here.
#if defined(__EMSCRIPTEN__) && !defined(RTS_DEBUG)
	{ "-file", parseFile },
	{ "-map", parseMapName },
	{ "-stress", parseStress },
	{ "-aidifficulty", parseAIDifficulty },
	{ "-campaign", parseCampaign },
	{ "-skirmishonly", parseSkirmishOnly },
	{ "-slowmo", parseSlowmo },
	{ "-slowmofps", parseSlowmoFps },
	{ "-control", parseControl },
	{ "-bridge", parseBridge },
	{ "-aivsai", parseAIvsAI },
	{ "-factions", parseFactions },
	{ "-aidiffs", parseAIDiffs },
	{ "-ailog", parseAILog },
	{ "-preloadsides", parsePreloadSides },
	{ "-logicbatch", parseLogicBatch },
	{ "-aitune", parseAITune },
	{ "-gameseed", parseGameSeed },
	{ "-maxframes", parseMaxFrames },
	{ "-statedump", parseStateDump },
	{ "-fogevery", parseFogEvery },
	{ "-keephulks", parseKeepHulks },
#endif

#ifdef DEBUG_LOGGING
	{ "-setDebugLevel", parseSetDebugLevel },
	{ "-clearDebugLevel", parseClearDebugLevel },
#endif

#ifdef DEBUG_CRASHING
	{ "-ignoreAsserts", parseIgnoreAsserts },
#endif

#ifdef DEBUG_STACKTRACE
	{ "-ignoreStackTrace", parseIgnoreStackTrace },
#endif

	//-allAdvice feature
	//{ "-allAdvice", parseAllAdvice },

#if defined(RTS_DEBUG) || defined(_ALLOW_DEBUG_CHEATS_IN_RELEASE)
	{ "-preload", parsePreload },
#endif


};

static void parseCommandLine(const CommandLineParam* params, int numParams, BoolVector &parsedArguments)
{
	// Startup parsing can run from static constructors, before WinMain.
#ifndef _WIN32
	extern int __argc;
	extern char **__argv;
#endif
	int argc = __argc;
	char **argv = __argv;
	if (argc > 0)
	{
		// Skip the first argument which is the executable file name.
		argc -= 1;
		argv += 1;
	}

	// Preserve arguments recorded by the earlier parsing phase.
	parsedArguments.resize(argc, FALSE);

#ifdef DEBUG_LOGGING
	DEBUG_LOG(("Command-line args:"));
	int debugFlags = DebugGetFlags();
	DebugSetFlags(debugFlags & ~DEBUG_FLAG_PREPEND_TIME); // turn off timestamps
	for (int debugArg = 0; debugArg < argc; ++debugArg)
	{
		DEBUG_LOG((" %s", argv[debugArg]));
	}
	DEBUG_LOG_RAW(("\n"));
	DebugSetFlags(debugFlags); // turn timestamps back on iff they were on before
#endif // DEBUG_LOGGING

	// Match complete option names without case sensitivity. Each handler returns
	// the number of arguments consumed, including the option itself.
	for (int parsedArgCount, arg = 0; arg < argc; arg += parsedArgCount)
	{
		parsedArgCount = 1;
		// Skip when already parsed by another pass.
		if (parsedArguments[arg])
			continue;

		// GeneralsX @bugfix Copilot 17/05/2026 Accept GNU-style "--flag" aliases for existing "-flag" command line options.
		const char *normalizedArg = argv[arg];
		if (normalizedArg != nullptr && normalizedArg[0] == '-' && normalizedArg[1] == '-')
		{
			normalizedArg += 1;
		}

		for (int param = 0; param < numParams; ++param)
		{
			if (stricmp(normalizedArg, params[param].name) != 0)
				continue;

			parsedArgCount = params[param].func(argv + arg, argc - arg);
			for (int i = 0; i < parsedArgCount && arg + i < argc; ++i)
				parsedArguments[arg + i] = TRUE;
			break;
		}
	}
}

bool CommandLine::wasCommandLineArgumentParsed(int argIndex)
{
	if (TheGlobalData == nullptr)
		return false;

	const BoolVector &parsedArguments = TheGlobalData->m_commandLineData.m_parsedArguments;
	return argIndex >= 0 && argIndex < static_cast<int>(parsedArguments.size()) && parsedArguments[argIndex];
}

void createGlobalData()
{
	if (TheGlobalData == nullptr)
		TheWritableGlobalData = NEW GlobalData;
}

void CommandLine::parseCommandLineForStartup()
{
	// We need the GlobalData initialized before parsing the command line.
	// Note that this function is potentially called multiple times and only initializes the first time.
	createGlobalData();

	if (TheGlobalData->m_commandLineData.m_hasParsedCommandLineForStartup)
		return;
	TheWritableGlobalData->m_commandLineData.m_hasParsedCommandLineForStartup = true;

	// GeneralsX @feature Mr. Meeseeks 24/12/2026 Initialize perf telemetry from environment before CLI overrides
	GeneralsX::Diagnostics::PerfStats::initializeFromEnv();

	parseCommandLine(paramsForStartup, ARRAY_SIZE(paramsForStartup),
		TheWritableGlobalData->m_commandLineData.m_parsedArguments);

	// GeneralsX @bugfix fbraz 15/09/2026 Restrict default executable working directory fallback to Windows
	// On POSIX/Linux/Flatpak, binaries reside in system paths (/app/bin) while game assets reside in CWD/data dirs.
#ifdef _WIN32
	if (!rts::WorkingDirectory::hasSetWorkingDirectory())
		rts::WorkingDirectory::setExecutableWorkingDirectory();
#endif
}

void CommandLine::parseCommandLineForModInit()
{
	createGlobalData();

	DEBUG_ASSERTCRASH(TheGlobalData->m_commandLineData.m_hasParsedCommandLineForStartup,
		("parseCommandLineForStartup is expected to be called before parseCommandLineForModInit\n"));
	DEBUG_ASSERTCRASH(!TheGlobalData->m_commandLineData.m_hasParsedCommandLineForEngineInit,
		("parseCommandLineForModInit is expected to be called before parseCommandLineForEngineInit\n"));

	parseCommandLine(paramsForModInit, ARRAY_SIZE(paramsForModInit),
		TheWritableGlobalData->m_commandLineData.m_parsedArguments);
}

void CommandLine::parseCommandLineForEngineInit()
{
	createGlobalData();

	DEBUG_ASSERTCRASH(TheGlobalData->m_commandLineData.m_hasParsedCommandLineForStartup,
		("parseCommandLineForStartup is expected to be called before parseCommandLineForEngineInit\n"));
	DEBUG_ASSERTCRASH(!TheGlobalData->m_commandLineData.m_hasParsedCommandLineForEngineInit,
		("parseCommandLineForEngineInit is expected to be called once only\n"));
	TheWritableGlobalData->m_commandLineData.m_hasParsedCommandLineForEngineInit = true;

	parseCommandLine(paramsForEngineInit, ARRAY_SIZE(paramsForEngineInit),
		TheWritableGlobalData->m_commandLineData.m_parsedArguments);

#if defined(RTS_DEBUG)
	if (s_hasSaveTo && TheGlobalData->m_saveAtFrame <= 0)
	{
		printf("-saveto requires -saveatframe\n");
		exit(1);
	}
#endif
}
