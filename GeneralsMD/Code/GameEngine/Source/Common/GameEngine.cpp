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

// GameEngine.cpp /////////////////////////////////////////////////////////////////////////////////
// Implementation of the Game Engine singleton
// Author: Michael S. Booth, April 2001

#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine
#ifdef __EMSCRIPTEN__
#include <emscripten.h>  // emscripten_set_main_loop for the browser render loop
#include <pthread.h>
#include <exception>     // std::exception in the wasm frame's resilient catch
#include <dx8wasm/telemetry.h>
// W3DDisplay.cpp: applies a fullscreen resolution request queued by web/game-keys.js. Must run
// from THIS thread (the PROXY_TO_PTHREAD worker main() lives on, where the GL context is
// current) -- calling the equivalent logic straight from the DOM event handler that queues the
// request crashes, since that handler runs on the browser's separate main JS thread.
extern "C" void gx_apply_pending_render_resolution();
// GeneralsX @build dx8wasm — per-frame timing for the web build. Two spans plus one
// gauge a frame at 60 FPS is 180 ring records/second against a 1024-record ring
// drained at 1 Hz: fits with headroom, and dx8wasm_tel_dropped() reports it if it
// ever stops fitting.
#define GX_TEL_SPAN_BEGIN() const double gx_t0 = emscripten_get_now()
#define GX_TEL_SPAN_END(name) dx8wasm_tel_span(name, emscripten_get_now() - gx_t0)
#define GX_TEL_GAUGE(name, value) dx8wasm_tel_gauge(name, (double)(value))
#else
#define GX_TEL_SPAN_BEGIN() do {} while (0)
#define GX_TEL_SPAN_END(name) do {} while (0)
#define GX_TEL_GAUGE(name, value) do {} while (0)
#endif

#include "Common/ActionManager.h"
#include "Common/AudioAffect.h"
#include "Common/BuildAssistant.h"
#include "Common/CRCDebug.h"
#include "Common/FramePacer.h"
#include "Common/Radar.h"
#include "Common/PlayerTemplate.h"
#include "Common/Team.h"
#include "Common/PlayerList.h"
#include "Common/Player.h"
#include "Common/GameAudio.h"
#include "Common/GameEngine.h"
#include "Common/INI.h"
#include "Common/INIException.h"
#include "Common/MessageStream.h"
#include "Common/ThingFactory.h"
#include "Common/file.h"
#include "Common/FileSystem.h"
#include "Common/ArchiveFileSystem.h"
#include "Common/LocalFileSystem.h"
#include "Common/GlobalData.h"
#include "Common/PerfTimer.h"
#include "Common/RandomValue.h"
#include "Common/NameKeyGenerator.h"
#include "Common/ModuleFactory.h"
#include "Common/Debug.h"
#include "Common/GameState.h"
#include "Common/GameStateMap.h"
#include "Common/Science.h"
#include "Common/FunctionLexicon.h"
#include "Common/CommandLine.h"
#include "Common/DamageFX.h"
#include "Common/MultiplayerSettings.h"
#include "Common/Recorder.h"
#include "Common/SpecialPower.h"
#include "Common/TerrainTypes.h"
#include "Common/Upgrade.h"
#include "Common/OptionPreferences.h"
#include "Common/Xfer.h"
#include "Common/XferCRC.h"
#include "Common/GameLOD.h"
#include "Common/Registry.h"
#include "Common/GameCommon.h"	// FOR THE ALLOW_DEBUG_CHEATS_IN_RELEASE #define

#include "GameLogic/Armor.h"
#include "GameLogic/AI.h"
#include "GameLogic/CaveSystem.h"
#include "GameLogic/CrateSystem.h"
#include "GameLogic/Damage.h"
#include "GameLogic/VictoryConditions.h"
#include "GameLogic/ObjectCreationList.h"
#include "GameLogic/Weapon.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/ControlBridge.h"
#include "GameLogic/DatasetDump.h"
#include "GameLogic/Object.h"
#include "GameLogic/Locomotor.h"
#include "GameLogic/RankInfo.h"
#include "GameLogic/ScriptEngine.h"
#include "GameLogic/SidesList.h"

#include "GameClient/ClientInstance.h"
#include "GameClient/FXList.h"
#include "GameClient/GameClient.h"
#include "GeneralsX/Diagnostics/PerfStats.h"
#include "Lib/Profile.h"

#include "GeneralsX/Online/OnlineLifecycle.h"
#include "GameClient/Keyboard.h"
#include "GameClient/Shell.h"
#include "GameClient/GameText.h"
#include "GameClient/ParticleSys.h"
#include "GameClient/Water.h"
#include "GameClient/TerrainRoads.h"
#include "GameClient/MetaEvent.h"
#include "GameClient/MapUtil.h"
#include "GameClient/GameWindowManager.h"
#include "GameClient/GlobalLanguage.h"
#include "GameClient/Drawable.h"
#include "GameClient/GUICallbacks.h"

#include "GameNetwork/GameInfo.h"
#include "GameNetwork/NetworkInterface.h"
#include "GameNetwork/LANAPI.h"
#if defined(SAGE_USE_GAMESPY)
#include "GameNetwork/GameSpy/GameResultsThread.h"
#endif

#include "Common/version.h"

#include <Utility/algorithm_adapter.h>


//-------------------------------------------------------------------------------------------------

#ifdef DEBUG_CRC
class DeepCRCSanityCheck : public SubsystemInterface
{
public:
	DeepCRCSanityCheck() {}
	virtual ~DeepCRCSanityCheck() {}

	virtual void init() {}
	virtual void reset();
	virtual void update() {}

protected:
};

DeepCRCSanityCheck *TheDeepCRCSanityCheck = nullptr;

void DeepCRCSanityCheck::reset()
{
	static Int timesThrough = 0;
	static UnsignedInt lastCRC = 0;

	AsciiString fname;
	fname.format("%sCRCAfter%dMaps.dat", TheGlobalData->getPath_UserData().str(), timesThrough);
	UnsignedInt thisCRC = TheGameLogic->getCRC( CRC_RECALC, fname );

	DEBUG_LOG(("DeepCRCSanityCheck: CRC is %X", thisCRC));
	DEBUG_ASSERTCRASH(timesThrough == 0 || thisCRC == lastCRC,
		("CRC after reset did not match beginning CRC!\nNetwork games won't work after this.\nOld: 0x%8.8X, New: 0x%8.8X",
		lastCRC, thisCRC));
	lastCRC = thisCRC;

	timesThrough++;
}
#endif // DEBUG_CRC

//-------------------------------------------------------------------------------------------------
/// The GameEngine singleton instance
GameEngine *TheGameEngine = nullptr;

//-------------------------------------------------------------------------------------------------
SubsystemInterfaceList* TheSubsystemList = nullptr;

//-------------------------------------------------------------------------------------------------
template<class SUBSYSTEM>
void initSubsystem(
	SUBSYSTEM*& sysref,
	AsciiString name,
	SUBSYSTEM* sys,
	Xfer *pXfer,
	const char* path1 = nullptr,
	const char* path2 = nullptr)
{
	sysref = sys;
	TheSubsystemList->initSubsystem(sys, path1, path2, pXfer, name);
}

//-------------------------------------------------------------------------------------------------
extern HINSTANCE ApplicationHInstance;  ///< our application instance

//-------------------------------------------------------------------------------------------------
static void updateTGAtoDDS();

//-------------------------------------------------------------------------------------------------
static void updateWindowTitle()
{
	// TheSuperHackers @tweak Now prints product and version information in the Window title.

	DEBUG_ASSERTCRASH(TheVersion != nullptr, ("TheVersion is null"));
	DEBUG_ASSERTCRASH(TheGameText != nullptr, ("TheGameText is null"));

	UnicodeString title;

	if (rts::ClientInstance::getInstanceId() > 1u)
	{
		UnicodeString str;
		str.format(L"Instance:%.2u", rts::ClientInstance::getInstanceId());
		title.concat(str);
	}

	UnicodeString productString = TheVersion->getUnicodeProductString();

	if (!productString.isEmpty())
	{
		if (!title.isEmpty())
			title.concat(L" ");
		title.concat(productString);
	}

#if RTS_GENERALS
	UnicodeString gameTitle = TheGameText->FETCH_OR_SUBSTITUTE("GUI:Command&ConquerGenerals", L"Command and Conquer Generals");
#elif RTS_ZEROHOUR
	UnicodeString gameTitle = TheGameText->FETCH_OR_SUBSTITUTE("GUI:Command&ConquerGenerals", L"Command and Conquer Generals Zero Hour");
#endif

	if (!gameTitle.isEmpty())
	{
		UnicodeString gameTitleFinal;
		UnicodeString gameVersion = TheVersion->getUnicodeVersion();

		if (productString.isEmpty())
		{
			gameTitleFinal = gameTitle;
		}
		else
		{
			UnicodeString gameTitleFormat = TheGameText->FETCH_OR_SUBSTITUTE("Version:GameTitle", L"for %ls");
			gameTitleFinal.format(gameTitleFormat.str(), gameTitle.str());
		}

		if (!title.isEmpty())
			title.concat(L" ");
		title.concat(gameTitleFinal.str());
		title.concat(L" ");
		title.concat(gameVersion.str());
	}

	if (!title.isEmpty())
	{
		AsciiString titleA;
		titleA.translate(title);	//get ASCII version for Win 9x

		extern HWND ApplicationHWnd;  ///< our application window handle
		if (ApplicationHWnd) {
// TheSuperHackers @build fighter19 11/02/2026 SetWindowText is Windows-only
#ifdef _WIN32
			//Set it twice because Win 9x does not support SetWindowTextW.
			::SetWindowText(ApplicationHWnd, titleA.str());
			::SetWindowTextW(ApplicationHWnd, title.str());
#else
			// Linux: SDL3 handles window title (set via SDL_SetWindowTitle if needed)
#endif
		}
	}
}

//-------------------------------------------------------------------------------------------------
GameEngine::GameEngine()
{
	// initialize to non garbage values
	m_logicTimeAccumulator = 0.0f;
	m_exitCode = 0;
	m_quitting = FALSE;
	m_isActive = FALSE;
}

//-------------------------------------------------------------------------------------------------
GameEngine::~GameEngine()
{
	//extern std::vector<std::string>	preloadTextureNamesGlobalHack;
	//preloadTextureNamesGlobalHack.clear();

	delete TheMapCache;
	TheMapCache = nullptr;

//	delete TheShell;
//	TheShell = nullptr;

#if defined(SAGE_USE_GAMESPY)
	TheGameResultsQueue->endThreads();
#endif

	GeneralsX::Online::shutdownOnlineServices();

	// TheSuperHackers @fix helmutbuhler 03/06/2025
	// Reset all subsystems before deletion to prevent crashing due to cross dependencies.
	reset();

	TheSubsystemList->shutdownAll();
	delete TheSubsystemList;
	TheSubsystemList = nullptr;

	delete TheSkirmishGameInfo;
	TheSkirmishGameInfo = nullptr;

	delete TheChallengeGameInfo;
	TheChallengeGameInfo = nullptr;

	delete TheNetwork;
	TheNetwork = nullptr;

	delete TheCommandList;
	TheCommandList = nullptr;

	delete TheNameKeyGenerator;
	TheNameKeyGenerator = nullptr;

	delete TheFileSystem;
	TheFileSystem = nullptr;

	delete TheGameLODManager;
	TheGameLODManager = nullptr;

	Drawable::killStaticImages();

#ifdef PERF_TIMERS
	PerfGather::termPerfDump();
#endif
}

//-------------------------------------------------------------------------------------------------
Bool GameEngine::isTimeFrozen()
{
	// TheSuperHackers @fix The time can no longer be frozen in Network games. It would disconnect the player.
	if (TheNetwork != nullptr)
		return false;

	if (TheTacticalView != nullptr)
	{
		if (TheTacticalView->isTimeFrozen() && !TheTacticalView->isCameraMovementFinished())
			return true;
	}

	if (TheScriptEngine != nullptr)
	{
		if (TheScriptEngine->isTimeFrozenDebug() || TheScriptEngine->isTimeFrozenScript())
			return true;
	}

	return false;
}

//-------------------------------------------------------------------------------------------------
Bool GameEngine::isGameHalted()
{
	if (TheNetwork != nullptr)
	{
		if (TheNetwork->isStalling())
			return true;
	}
	else
	{
		if (TheGameLogic != nullptr && TheGameLogic->isGamePaused())
			return true;
	}

	return false;
}

/** -----------------------------------------------------------------------------------------------
 * Initialize the game engine by initializing the GameLogic and GameClient.
 */
void GameEngine::init()
{
	try {
		//create an INI object to use for loading stuff
		INI ini;

#ifdef DEBUG_LOGGING
		if (TheVersion)
		{
			DEBUG_LOG(("================================================================================"));
			DEBUG_LOG(("Generals version %s", TheVersion->getAsciiVersion().str()));
			DEBUG_LOG(("Build date: %s", TheVersion->getAsciiBuildTime().str()));
			DEBUG_LOG(("Build location: %s", TheVersion->getAsciiBuildLocation().str()));
			DEBUG_LOG(("Build user: %s", TheVersion->getAsciiBuildUser().str()));
			DEBUG_LOG(("Build git revision: %s", TheVersion->getAsciiGitCommitCount().str()));
			DEBUG_LOG(("Build git version: %s", TheVersion->getAsciiGitTagOrHash().str()));
			DEBUG_LOG(("Build git commit time: %s", TheVersion->getAsciiGitCommitTime().str()));
			DEBUG_LOG(("Build git commit author: %s", Version::getGitCommitAuthorName()));
			DEBUG_LOG(("================================================================================"));
		}
#endif

	#if defined(PERF_TIMERS) || defined(DUMP_PERF_STATS)
		DEBUG_LOG(("Calculating CPU frequency for performance timers."));
		InitPrecisionTimer();
	#endif
	#ifdef PERF_TIMERS
		PerfGather::initPerfDump("AAAPerfStats", PerfGather::PERF_NETTIME);
	#endif




	#ifdef DUMP_PERF_STATS////////////////////////////////////////////////////////////
	__int64 startTime64;//////////////////////////////////////////////////////////////
	__int64 endTime64,freq64;///////////////////////////////////////////////////////////
	GetPrecisionTimerTicksPerSec(&freq64);///////////////////////////////////////////////
	GetPrecisionTimer(&startTime64);////////////////////////////////////////////////////
	#endif//////////////////////////////////////////////////////////////////////////////


		TheSubsystemList = MSGNEW("GameEngineSubsystem") SubsystemInterfaceList;

		TheSubsystemList->addSubsystem(this);

		// initialize the random number system
		InitRandom();

		// Create the low-level file system interface
		TheFileSystem = createFileSystem();

		// not part of the subsystem list, because it should normally never be reset!
		TheNameKeyGenerator = MSGNEW("GameEngineSubsystem") NameKeyGenerator;
		TheNameKeyGenerator->init();


    	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheNameKeyGenerator  = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		// not part of the subsystem list, because it should normally never be reset!
		TheCommandList = MSGNEW("GameEngineSubsystem") CommandList;
		TheCommandList->init();

    	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheCommandList  = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		XferCRC xferCRC;
		xferCRC.open("lightCRC");


		initSubsystem(TheLocalFileSystem, "TheLocalFileSystem", createLocalFileSystem(), nullptr);


    	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheLocalFileSystem  = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		initSubsystem(TheArchiveFileSystem, "TheArchiveFileSystem", createArchiveFileSystem(), nullptr); // this MUST come after TheLocalFileSystem creation

    	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheArchiveFileSystem  = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		// Mods must be mounted before GameData.ini is loaded, or the mod's GameData.ini is ignored.
		CommandLine::parseCommandLineForModInit();
		TheArchiveFileSystem->loadMods();

		DEBUG_ASSERTCRASH(TheWritableGlobalData,("TheWritableGlobalData expected to be created"));
	initSubsystem(TheWritableGlobalData, "TheWritableGlobalData", TheWritableGlobalData, &xferCRC, "Data\\INI\\Default\\GameData", "Data\\INI\\GameData");
	TheWritableGlobalData->parseCustomDefinition();

	// GeneralsX @feature felipebraz 08/06/2026 Auto-create SagePatch.ini in user data dir with defaults.
	// This replaces the run.sh copy approach with engine-managed defaults.
	{
		static const char *const USER_GAME_DATA_INI_PATH = "Data\\INI\\GameData.ini";

		AsciiString sagePatchPath = TheWritableGlobalData->getPath_UserData();
		sagePatchPath.concat("SagePatch.ini");

		if (!TheLocalFileSystem->doesFileExist(sagePatchPath.str()))
		{
			FILE *f = fopen(sagePatchPath.str(), "w");
			if (f)
			{
				fprintf(f,
				"; -----------------------------------------------------------------------------\n"
				"; SagePatch - Casual QoL overrides for GeneralsX\n"
				";\n"
				"; Loaded by the engine after the BIG-archived Data/INI/GameData.ini, so values here\n"
				"; override (not append to) the originals. A loose Data/INI/GameData.ini that you author\n"
				"; yourself is applied after this file and therefore still wins over it.\n"
				"; -----------------------------------------------------------------------------\n"
				"\n"
				"GameData\n"
				"  ; Slightly higher than vanilla (310); further out without seeing past the map border.\n"
				"  MaxCameraHeight = 350.0\n"
				"  ; Slightly lower than vanilla (120) so casual zoom-in feels useful.\n"
				"  MinCameraHeight = 100.0\n"
					"  ; Still soft-disabled so the user can push past max without a hard clamp.\n"
					"  EnforceMaxCameraHeight = No\n"
					"  ; Keyboard scroll - vanilla 0.5 is sluggish, double it.\n"
					"  KeyboardScrollSpeedFactor = 1.0\n"
					"  ; ~5%% more terrain drawn at max zoom to fix terrain pop-in.\n"
					"  TerrainDrawDistanceScale = 1.05\n"
					// GeneralsX @tweak felipebraz 20/06/2026 Default render FPS limit to 60 FPS in SagePatch.ini
					"  UseFPSLimit = Yes\n"
					"  FramesPerSecondLimit = 60\n"
					"End\n"
				);
				fclose(f);
			}
		}

		if (TheLocalFileSystem->doesFileExist(sagePatchPath.str()))
		{
			// Check and migrate existing SagePatch.ini for 60 FPS
			FILE *f = fopen(sagePatchPath.str(), "rb");
			if (f)
			{
				fseek(f, 0, SEEK_END);
				long size = ftell(f);
				fseek(f, 0, SEEK_SET);
				char *buffer = new char[size + 1];
				fread(buffer, 1, size, f);
				buffer[size] = 0;
				fclose(f);

				if (!strstr(buffer, "FramesPerSecondLimit"))
				{
					char *endPos = strstr(buffer, "End");
					if (endPos != nullptr)
					{
						*endPos = '\0';
						FILE *fw = fopen(sagePatchPath.str(), "wb");
						if (fw)
						{
							fprintf(fw, "%s  ; Migrated 60 FPS defaults\n  UseFPSLimit = Yes\n  FramesPerSecondLimit = 60\nEnd\n", buffer);
							fclose(fw);
						}
					}
				}
				delete[] buffer;
			}

			ini.load(sagePatchPath, INI_LOAD_OVERWRITE, nullptr);

			// GeneralsX @bugfix kumait 13/08/2026 SagePatch defaults must not clobber a user-authored
			// Data/INI/GameData.ini. That loose file shadows the BIG-archived one when the engine loads
			// GameData above, so replaying it here restores user precedence over SagePatch. Installs
			// without a loose GameData.ini are unaffected, and the archived original is never reloaded.
			if (TheLocalFileSystem->doesFileExist(USER_GAME_DATA_INI_PATH))
			{
				ini.load(USER_GAME_DATA_INI_PATH, INI_LOAD_OVERWRITE, nullptr);
			}
		}
	}

	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After  TheWritableGlobalData = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////



	#if defined(RTS_DEBUG)
		// If we're in Debug, load the Debug settings as well.
		ini.loadFileDirectory( "Data\\INI\\GameDataDebug", INI_LOAD_OVERWRITE, nullptr );
	#endif

		// special-case: parse command-line parameters after loading global data
		CommandLine::parseCommandLineForEngineInit();

		// doesn't require resets so just create a single instance here.
		TheGameLODManager = MSGNEW("GameEngineSubsystem") GameLODManager;
		TheGameLODManager->init();

		// after parsing the command line, we may want to perform dds stuff. Do that here.
		if (TheGlobalData->m_shouldUpdateTGAToDDS) {
			// update any out of date targas here.
			updateTGAtoDDS();
		}

		// read the water settings from INI (must do prior to initing GameClient, apparently)
		ini.loadFileDirectory( "Data\\INI\\Default\\Water", INI_LOAD_OVERWRITE, &xferCRC );
		ini.loadFileDirectory( "Data\\INI\\Water", INI_LOAD_OVERWRITE, &xferCRC );
		ini.loadFileDirectory( "Data\\INI\\Default\\Weather", INI_LOAD_OVERWRITE, &xferCRC );
		ini.loadFileDirectory( "Data\\INI\\Weather", INI_LOAD_OVERWRITE, &xferCRC );



	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After water INI's = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


#ifdef DEBUG_CRC
		initSubsystem(TheDeepCRCSanityCheck, "TheDeepCRCSanityCheck", MSGNEW("GameEngineSubystem") DeepCRCSanityCheck, nullptr);
#endif // DEBUG_CRC
		initSubsystem(TheGameText, "TheGameText", CreateGameTextInterface(), nullptr);
		updateWindowTitle();

	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheGameText = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


#if RETAIL_COMPATIBLE_CRC
		if (xferCRC.getCRC() == 0xA1E7F8E6)
			TheNameKeyGenerator->verifyNameKeyID(1);
#endif

		initSubsystem(TheScienceStore,"TheScienceStore", MSGNEW("GameEngineSubsystem") ScienceStore(), &xferCRC, "Data\\INI\\Default\\Science", "Data\\INI\\Science");
		initSubsystem(TheMultiplayerSettings,"TheMultiplayerSettings", MSGNEW("GameEngineSubsystem") MultiplayerSettings(), &xferCRC, "Data\\INI\\Default\\Multiplayer", "Data\\INI\\Multiplayer");
		initSubsystem(TheTerrainTypes,"TheTerrainTypes", MSGNEW("GameEngineSubsystem") TerrainTypeCollection(), &xferCRC, "Data\\INI\\Default\\Terrain", "Data\\INI\\Terrain");
		initSubsystem(TheTerrainRoads,"TheTerrainRoads", MSGNEW("GameEngineSubsystem") TerrainRoadCollection(), &xferCRC, "Data\\INI\\Default\\Roads", "Data\\INI\\Roads");
		initSubsystem(TheGlobalLanguageData,"TheGlobalLanguageData",MSGNEW("GameEngineSubsystem") GlobalLanguage, nullptr); // must be before the game text
		TheGlobalLanguageData->parseCustomDefinition();
	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheGlobalLanguageData = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////
		initSubsystem(TheAudio,"TheAudio", createAudioManager(TheGlobalData->m_headless), nullptr);
#ifndef __EMSCRIPTEN__
		// GeneralsX @build dx8wasm - audio is stubbed on wasm (MiniAudio, no music
		// yet), so "music not loaded" is expected, not a fatal condition. Guarding
		// this prevents the engine from quitting before the main loop starts.
		// GeneralsX @bugfix fbraz3 28/11/2026 Do not abort headless replay simulation when music files are absent.
		if (!TheGlobalData->m_headless && !TheAudio->isMusicAlreadyLoaded())
			setQuitting(TRUE);
#endif

#if RTS_ZEROHOUR && RETAIL_COMPATIBLE_CRC
		TheNameKeyGenerator->syncNameKeyID();
#endif

	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheAudio = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		initSubsystem(TheFunctionLexicon,"TheFunctionLexicon", createFunctionLexicon(), nullptr);
		initSubsystem(TheModuleFactory,"TheModuleFactory", createModuleFactory(), nullptr);
		initSubsystem(TheMessageStream,"TheMessageStream", createMessageStream(), nullptr);
		initSubsystem(TheSidesList,"TheSidesList", MSGNEW("GameEngineSubsystem") SidesList(), nullptr);
		initSubsystem(TheCaveSystem,"TheCaveSystem", MSGNEW("GameEngineSubsystem") CaveSystem(), nullptr);
		initSubsystem(TheRankInfoStore,"TheRankInfoStore", MSGNEW("GameEngineSubsystem") RankInfoStore(), &xferCRC, nullptr, "Data\\INI\\Rank");
		initSubsystem(ThePlayerTemplateStore,"ThePlayerTemplateStore", MSGNEW("GameEngineSubsystem") PlayerTemplateStore(), &xferCRC, "Data\\INI\\Default\\PlayerTemplate", "Data\\INI\\PlayerTemplate");
		initSubsystem(TheParticleSystemManager,"TheParticleSystemManager", createParticleSystemManager(TheGlobalData->m_headless), nullptr);

	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheParticleSystemManager = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		initSubsystem(TheFXListStore,"TheFXListStore", MSGNEW("GameEngineSubsystem") FXListStore(), &xferCRC, "Data\\INI\\Default\\FXList", "Data\\INI\\FXList");
		// GeneralsX @feature fbraz3 08/10/2026 Load dynamic light pulses for explosions & superweapons without altering multiplayer CRC
		if (TheFileSystem && TheFileSystem->doesFileExist("Data\\INI\\FXListGeneralsX.ini"))
		{
			try
			{
				INI iniGeneralsX;
				iniGeneralsX.load(AsciiString("Data\\INI\\FXListGeneralsX.ini"), INI_LOAD_OVERWRITE, nullptr);
			}
			catch (const INIException& ex)
			{
				fprintf(stderr, "[INI] WARNING: Failed to load Data\\INI\\FXListGeneralsX.ini: %s\n", ex.mFailureMessage ? ex.mFailureMessage : "");
				fflush(stderr);
			}
			catch (...)
			{
				fprintf(stderr, "[INI] WARNING: Unexpected exception loading Data\\INI\\FXListGeneralsX.ini\n");
				fflush(stderr);
			}
		}
		initSubsystem(TheWeaponStore,"TheWeaponStore", MSGNEW("GameEngineSubsystem") WeaponStore(), &xferCRC, nullptr, "Data\\INI\\Weapon");
		initSubsystem(TheObjectCreationListStore,"TheObjectCreationListStore", MSGNEW("GameEngineSubsystem") ObjectCreationListStore(), &xferCRC, "Data\\INI\\Default\\ObjectCreationList", "Data\\INI\\ObjectCreationList");
		initSubsystem(TheLocomotorStore,"TheLocomotorStore", MSGNEW("GameEngineSubsystem") LocomotorStore(), &xferCRC, nullptr, "Data\\INI\\Locomotor");
		initSubsystem(TheSpecialPowerStore,"TheSpecialPowerStore", MSGNEW("GameEngineSubsystem") SpecialPowerStore(), &xferCRC, "Data\\INI\\Default\\SpecialPower", "Data\\INI\\SpecialPower");
		initSubsystem(TheDamageFXStore,"TheDamageFXStore", MSGNEW("GameEngineSubsystem") DamageFXStore(), &xferCRC, nullptr, "Data\\INI\\DamageFX");
		initSubsystem(TheArmorStore,"TheArmorStore", MSGNEW("GameEngineSubsystem") ArmorStore(), &xferCRC, nullptr, "Data\\INI\\Armor");
		initSubsystem(TheBuildAssistant,"TheBuildAssistant", MSGNEW("GameEngineSubsystem") BuildAssistant, nullptr);


	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheBuildAssistant = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////



		initSubsystem(TheThingFactory,"TheThingFactory", createThingFactory(), &xferCRC, "Data\\INI\\Default\\Object", "Data\\INI\\Object");

	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheThingFactory = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


#if RETAIL_COMPATIBLE_CRC
		if (xferCRC.getCRC() == 0x6209AF6E)
			TheNameKeyGenerator->verifyNameKeyID(2265);
#endif

		initSubsystem(TheUpgradeCenter,"TheUpgradeCenter", MSGNEW("GameEngineSubsystem") UpgradeCenter, &xferCRC, "Data\\INI\\Default\\Upgrade", "Data\\INI\\Upgrade");
		initSubsystem(TheGameClient,"TheGameClient", createGameClient(), nullptr);

		GeneralsX::Online::initOnlineServices(TheGlobalData->m_headless != FALSE);


	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheGameClient = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		initSubsystem(TheAI,"TheAI", MSGNEW("GameEngineSubsystem") AI(), &xferCRC,  "Data\\INI\\Default\\AIData", "Data\\INI\\AIData");
		initSubsystem(TheGameLogic,"TheGameLogic", createGameLogic(), nullptr);
		initSubsystem(TheTeamFactory,"TheTeamFactory", MSGNEW("GameEngineSubsystem") TeamFactory(), nullptr);
		initSubsystem(TheCrateSystem,"TheCrateSystem", MSGNEW("GameEngineSubsystem") CrateSystem(), &xferCRC, "Data\\INI\\Default\\Crate", "Data\\INI\\Crate");
		initSubsystem(ThePlayerList,"ThePlayerList", MSGNEW("GameEngineSubsystem") PlayerList(), nullptr);
		initSubsystem(TheRecorder,"TheRecorder", createRecorder(), nullptr);
		initSubsystem(TheRadar,"TheRadar", createRadar(TheGlobalData->m_headless), nullptr);
		initSubsystem(TheVictoryConditions,"TheVictoryConditions", createVictoryConditions(), nullptr);



	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheVictoryConditions = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		AsciiString fname;
		fname.format("Data\\%s\\CommandMap", GetRegistryLanguage().str());
		initSubsystem(TheMetaMap,"TheMetaMap", MSGNEW("GameEngineSubsystem") MetaMap(), nullptr, fname.str(), "Data\\INI\\CommandMap");

#if defined(RTS_DEBUG)
		ini.loadFileDirectory("Data\\INI\\CommandMapDebug", INI_LOAD_MULTIFILE, nullptr);
#endif

#if defined(_ALLOW_DEBUG_CHEATS_IN_RELEASE)
		ini.loadFileDirectory("Data\\INI\\CommandMapDemo", INI_LOAD_MULTIFILE, nullptr, INI::LoadFlags_SearchSubDirs); // Added in Zero Hour
#endif

		TheMetaMap->generateMetaMap();
		TheMetaMap->verifyMetaMap();


		initSubsystem(TheActionManager,"TheActionManager", MSGNEW("GameEngineSubsystem") ActionManager(), nullptr);
		initSubsystem(TheGameStateMap,"TheGameStateMap", MSGNEW("GameEngineSubsystem") GameStateMap, nullptr );
		initSubsystem(TheGameState,"TheGameState", MSGNEW("GameEngineSubsystem") GameState, nullptr );

#if defined(SAGE_USE_GAMESPY)
		// Create the interface for sending game results
		initSubsystem(TheGameResultsQueue,"TheGameResultsQueue", GameResultsInterface::createNewGameResultsInterface(), nullptr);
#endif


	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheGameResultsQueue = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		xferCRC.close();
		TheWritableGlobalData->m_iniCRC = xferCRC.getCRC();
		DEBUG_LOG(("INI CRC is 0x%8.8X", TheGlobalData->m_iniCRC));

		TheSubsystemList->postProcessLoadAll();

		// GeneralsX @bugfix Copilot 11/05/2026 Prevent uncapped render when FPS limiter is enabled but no valid limit value was loaded.
		if (TheGlobalData->m_useFpsLimit && TheGlobalData->m_framesPerSecondLimit <= 0)
		{
			TheWritableGlobalData->m_framesPerSecondLimit = LOGICFRAMES_PER_SECOND;
		}

		TheFramePacer->setFramesPerSecondLimit(TheGlobalData->m_framesPerSecondLimit);

		TheAudio->setOn(TheGlobalData->m_audioOn && TheGlobalData->m_musicOn, AudioAffect_Music);
		TheAudio->setOn(TheGlobalData->m_audioOn && TheGlobalData->m_soundsOn, AudioAffect_Sound);
		TheAudio->setOn(TheGlobalData->m_audioOn && TheGlobalData->m_sounds3DOn, AudioAffect_Sound3D);
		TheAudio->setOn(TheGlobalData->m_audioOn && TheGlobalData->m_speechOn, AudioAffect_Speech);

		// We're not in a network game yet, so set the network singleton to nullptr.
		TheNetwork = nullptr;

		//Create a default ini file for options if it doesn't already exist.
		//OptionPreferences prefs( TRUE );

		// If we turn m_quitting to FALSE here, then we throw away any requests to quit that
		// took place during loading. :-\ - jkmcd
		// If this really needs to take place, please make sure that pressing cancel on the audio
		// load music dialog will still cause the game to quit.
		// m_quitting = FALSE;

		// initialize the MapCache
		TheMapCache = MSGNEW("GameEngineSubsystem") MapCache;
		TheMapCache->updateCache();


	#ifdef DUMP_PERF_STATS///////////////////////////////////////////////////////////////////////////
	GetPrecisionTimer(&endTime64);//////////////////////////////////////////////////////////////////
	DEBUG_LOG(("----------------------------------------------------------------------------After TheMapCache->updateCache = %f seconds", ((double)(endTime64-startTime64)/(double)(freq64))));////////////////////////////////////////////////////////////////////////////
  startTime64 = endTime64;//Reset the clock ////////////////////////////////////////////////////////
	#endif/////////////////////////////////////////////////////////////////////////////////////////////


		if (TheGlobalData->m_buildMapCache)
		{
			// just quit, since the map cache has already updated
			//populateMapListbox(nullptr, true, true);
			m_quitting = TRUE;
		}

		// GeneralsX @bugfix elmeriniemela 17/10/2026 Do not start the shell map during the intro.
		// The main menu is not pushed here, as in the original code. MainMenuInit() calls
		// showShellMap(TRUE), which would start the shell map (and its music and sounds)
		// while the intro movies are still playing. GameClient::update() starts the shell map
		// when the intro is done, and GameLogic::startNewGame() pushes the main menu once the
		// shell map has loaded (or Shell::showShell() does it when the shell map is off).

#ifdef __EMSCRIPTEN__
		// GeneralsX @build dx8wasm - unless the movie files are there, skip the EA logo + sizzle intro on the normal (menu)
		// boot. The Bink intro movies aren't packaged on web (MOVIES=0), and the intro
		// state machine (GameClient::update) otherwise parks in the movie branch for a long
		// time before showShellMap()/showShell() run. Clearing PlayIntro/PlaySizzle makes
		// the "after intro" path run on the first frame (see the !m_playIntro -> m_afterIntro
		// assignment below), so the main menu + shell-map backdrop appear immediately. The
		// -file skirmish path below disables these separately for its own reasons.
		if (TheGlobalData->m_initialFile.isEmpty() && !TheFileSystem->doesFileExist("Data\\English\\Movies\\EA_LOGO.BIK"))
		{
			TheWritableGlobalData->m_playIntro = FALSE;
			TheWritableGlobalData->m_playSizzle = FALSE;
		}
#endif

		// This allows us to run a map from the command line
		if (TheGlobalData->m_initialFile.isEmpty() == FALSE)
		{
			AsciiString fname = TheGlobalData->m_initialFile;
			fname.toLower();

			if (fname.endsWithNoCase(".map"))
			{
				TheWritableGlobalData->m_shellMapOn = FALSE;
				TheWritableGlobalData->m_playIntro = FALSE;

#ifdef __EMSCRIPTEN__
				// Skip the logo and sizzle movies entirely. With both off, the Intro state machine
				// (upstream #2267) has nothing to play and reaches Done on its first update, so
				// GameClient stops routing through its intro branch and the world is drawn.
				TheWritableGlobalData->m_playSizzle = FALSE;

				// GeneralsX @build dx8wasm - `-campaign` runs the map as a SINGLE-PLAYER
				// mission (its own scripts, objectives and scripted opponents) rather than
				// the synthetic skirmish below. This is the same start the desktop build uses
				// for -file, and it exists because campaign is otherwise unreachable for
				// testing: it sits behind shell menu buttons, and synthetic clicks register
				// hover without activating SDL buttons.
				//   -file Maps/USA01/USA01.map -campaign
				// -aidifficulty still applies, mapping to the mission difficulty.
				if (TheGlobalData->m_wasmCampaign)
				{
					const Int cDiff = TheGlobalData->m_wasmAIDifficulty < 0 ? 1 : TheGlobalData->m_wasmAIDifficulty;
					const GameDifficulty campDiff =
						(cDiff >= 2) ? DIFFICULTY_HARD : (cDiff == 1) ? DIFFICULTY_NORMAL : DIFFICULTY_EASY;
					MAIN_THREAD_EM_ASM({ console.log('[CAMPAIGN] single-player mission, difficulty=' + $0); }, cDiff);

					TheWritableGlobalData->m_pendingFile = TheGlobalData->m_initialFile;
					TheWritableGlobalData->m_mapName = TheGlobalData->m_initialFile;
					GameMessage *cmsg = TheMessageStream->appendMessage( GameMessage::MSG_NEW_GAME );
					cmsg->appendIntegerArgument(GAME_SINGLE_PLAYER);
					cmsg->appendIntegerArgument(campDiff);
					cmsg->appendIntegerArgument(0);
					InitRandom(0);
				}
				else
				{
				// GeneralsX @build dx8wasm - a bare -file launch loads the map with no
				// armies (GAME_SINGLE_PLAYER + null TheGameInfo). Build a minimal
				// 2-player skirmish (human USA vs Easy-AI China) so units actually
				// spawn and the game is playable. Sequence adapted from the Start path
				// in SkirmishGameOptionsMenu.cpp (init/reset/enterGame, two slots,
				// startGame, MSG_NEW_GAME(GAME_SKIRMISH)).
				// The full map cache is normally populated when a map-select menu
				// opens; at engine-init launch time only the static MapCache.ini
				// subset is loaded, so scan now (needed for start-position waypoints).
				if (TheMapCache)
					TheMapCache->updateCache();

				// The bare -file launch has no skirmish UI, so computer players are otherwise
				// created as solo/scripted AI (AIPlayer) that never build a base -> the opponent
				// just sits. Force skirmish AI (AISkirmishPlayer) so it builds and fights. This is
				// exactly what AIData's ForceSkirmishAI flag is for ("...until the skirmish ui is
				// done"). getAiData() is const; cast to set the one dev flag.
				if (TheAI && TheAI->getAiData())
					const_cast<TAiData*>(TheAI->getAiData())->m_forceSkirmishAI = TRUE;

				if (!TheSkirmishGameInfo)
					TheSkirmishGameInfo = NEW SkirmishGameInfo;
				TheSkirmishGameInfo->init();
				TheSkirmishGameInfo->clearSlotList();
				TheSkirmishGameInfo->reset();
				TheSkirmishGameInfo->setLocalIP(TheSkirmishGameInfo->getSlot(0)->getIP());
				TheSkirmishGameInfo->enterGame();

				Int usaTmpl   = ThePlayerTemplateStore->getTemplateNumByName("FactionAmerica");
				Int chinaTmpl = ThePlayerTemplateStore->getTemplateNumByName("FactionChina");
				// Dataset (R1): -factions A,B overrides the two slots' PlayerTemplates. An unknown
				// name keeps the default and says so, rather than starting a match nobody asked for
				// silently. Without -factions both stay FactionAmerica / FactionChina.
				for (Int fs = 0; fs < 2; ++fs)
				{
					const AsciiString& want = TheGlobalData->m_wasmSlotFaction[fs];
					if (want.isEmpty()) continue;
					const Int t = ThePlayerTemplateStore->getTemplateNumByName(want);
					if (t >= 0) { if (fs == 0) usaTmpl = t; else chinaTmpl = t; }
					else MAIN_THREAD_EM_ASM({ console.error('[DATASET] unknown faction "' + UTF8ToString($0) + '" for slot ' + $1 + '; keeping the default'); }, want.str(), fs);
				}

				// -stress forces Brutal AI + huge cash for the headless perf repro. Otherwise
				// the AI level comes from -aidifficulty (easy|medium|hard), default Easy. The
				// skirmish setup UI isn't wired on web yet, so this launcher flag is how the
				// player picks difficulty; it drives both the AI slot skill and the game
				// difficulty (which scales AI resource/handicap bonuses).
				const Bool stress = TheGlobalData->m_wasmStressSkirmish;
				const Int aiDiff = stress ? 2
					: (TheGlobalData->m_wasmAIDifficulty < 0 ? 0 : TheGlobalData->m_wasmAIDifficulty);
				const SlotState aiState =
					(aiDiff >= 2) ? SLOT_BRUTAL_AI : (aiDiff == 1) ? SLOT_MED_AI : SLOT_EASY_AI;
				const GameDifficulty gameDiff =
					(aiDiff >= 2) ? DIFFICULTY_HARD : (aiDiff == 1) ? DIFFICULTY_NORMAL : DIFFICULTY_EASY;
				MAIN_THREAD_EM_ASM({ console.log('[SKIRMISH] AI difficulty=' + $0 + ' (0=easy,1=med,2=hard)'); }, aiDiff);

				// Task 4.3 (-bridge only): give the match a REAL fighting opponent. Slot 0
				// is normally the human, who never fights headless, so the bridge AI would
				// have no adversary. Under -bridge, slot 0 is a SEPARATE skirmish AI
				// instead: m_forceSkirmishAI (set above) turns it into an AISkirmishPlayer
				// that builds AND attacks autonomously. Slot 0 (USA) is then the autonomous
				// opponent and slot 1 (China) the bridge-steered "knob-having" AI; team -1
				// on both = free-for-all, so the two AIs fight each other and any real
				// human is an observer. Opponent = Brutal under -stress, else the
				// -aidifficulty level if given, else Medium (a fighting difficulty; the
				// bridge AI's strategy comes from the external LLM, not its AI level).
				// Without -bridge slot 0 stays the human: this -file path is how a normal
				// web skirmish starts, so it must never lose its player.
				// Dataset (R1): -aivsai = no human at all. Both slots are skirmish AIs (this -file path
				// already forces AISkirmishPlayer via m_forceSkirmishAI above), each at its own level
				// from -aidiffs, else the -aidifficulty level. Same shape as -bridge's slot 0 below,
				// without the bridge or slow-mo.
				const Bool aiVsAi = TheGlobalData->m_wasmAIvsAI;
				SlotState slotAIState[2] = { aiState, aiState };
				for (Int ds = 0; ds < 2; ++ds)
				{
					const Int d = TheGlobalData->m_wasmSlotAIDifficulty[ds];
					if (aiVsAi && d >= 0)
						slotAIState[ds] = (d == 3) ? SLOT_MAVERICK_AI : (d >= 2) ? SLOT_BRUTAL_AI : (d == 1) ? SLOT_MED_AI : SLOT_EASY_AI;
				}
				if (aiVsAi)
				{
					GameSlot ai0;
					ai0.setState(slotAIState[0]);
					ai0.setColor(0);
					ai0.setPlayerTemplate(usaTmpl);
					ai0.setStartPos(0);
					ai0.setTeamNumber(-1);
					TheSkirmishGameInfo->setSlot(0, ai0);
					MAIN_THREAD_EM_ASM({ console.log('[DATASET] aivsai slots: ' + $0 + ' vs ' + $1 + ' (SlotState)'); },
						(Int)slotAIState[0], (Int)slotAIState[1]);
				}
				else if (TheGlobalData->m_wasmBridgeSkirmish)
				{
					const SlotState oppState = stress ? SLOT_BRUTAL_AI
						: (TheGlobalData->m_wasmAIDifficulty < 0 ? SLOT_MED_AI : aiState);
					GameSlot oppSlot;
					oppSlot.setState(oppState);
					oppSlot.setColor(0);
					oppSlot.setPlayerTemplate(usaTmpl);
					oppSlot.setStartPos(0);         // explicit valid pos avoids the random-assign while-loops
					oppSlot.setTeamNumber(-1);      // -1 => no team (free-for-all: they fight)
					TheSkirmishGameInfo->setSlot(0, oppSlot);
				}
				else
				{
					GameSlot humanSlot;
					humanSlot.setState(SLOT_PLAYER, UnicodeString(L"Player"));
					humanSlot.setColor(0);
					humanSlot.setPlayerTemplate(usaTmpl);
					humanSlot.setStartPos(0);       // explicit valid pos avoids the random-assign while-loops
					humanSlot.setTeamNumber(-1);    // -1 => no team (free-for-all: they fight)
					TheSkirmishGameInfo->setSlot(0, humanSlot);
				}

				GameSlot aiSlot;
				aiSlot.setState(aiVsAi ? slotAIState[1] : aiState);
				aiSlot.setColor(1);
				aiSlot.setPlayerTemplate(chinaTmpl);
				aiSlot.setStartPos(1);
				aiSlot.setTeamNumber(-1);
				TheSkirmishGameInfo->setSlot(1, aiSlot);

				// Task 4.3/4.2: two skirmish AIs now own build lists, so the
				// ControlBridge binding must be DETERMINISTIC about which one it
				// steers. Record the bridge faction's side (slot 1 = China); tick()
				// binds only to the build-list owner whose getSide() matches, and so
				// never binds to the opponent (slot 0 = USA). A resulting player's
				// getSide() equals its template side, so this comparison is exact.
				// Only under -bridge: the value outlives this match, and a designated side
				// turns off tick()'s fallback binding for every later game in the session.
				if (TheGlobalData->m_wasmBridgeSkirmish)
				{
					const PlayerTemplate *bridgeTmpl = ThePlayerTemplateStore->getNthPlayerTemplate(chinaTmpl);
					if (bridgeTmpl)
						TheWritableGlobalData->m_wasmBridgeSide = bridgeTmpl->getSide();
				}

				TheSkirmishGameInfo->setMap(TheGlobalData->m_initialFile);
				const MapMetaData *md = TheMapCache ? TheMapCache->findMap(TheGlobalData->m_initialFile) : NULL;
				if (md) { TheSkirmishGameInfo->setMapCRC(md->m_CRC); TheSkirmishGameInfo->setMapSize(md->m_filesize); }
				else    { TheSkirmishGameInfo->setMapCRC(0); TheSkirmishGameInfo->setMapSize(0); }
				TheSkirmishGameInfo->setSeed(TheGlobalData->m_wasmGameSeed >= 0 ? TheGlobalData->m_wasmGameSeed : 1);
				Money stressCash; stressCash.setStartingCash(500000);
				TheSkirmishGameInfo->setStartingCash(stress ? stressCash : TheGlobalData->m_defaultStartingCash);
				TheSkirmishGameInfo->startGame(0);
				InitRandom(TheSkirmishGameInfo->getSeed());

				// LLM-general MCP bridge (opt-in, -slowmo only): scale the simulation
				// time down so a slow external strategist loop (LLM round-trips of
				// 1-5s) can keep up with a live skirmish. Rendering keeps running at
				// full rate; only logic time is scaled. 8 logic fps vs the ~30fps
				// base is roughly a 0.25x slow-mo. OFF unless -slowmo was passed on
				// the command line -- a normal launch never touches TheFramePacer here.
				if (TheGlobalData->m_wasmSlowmoSkirmish && TheFramePacer
				    && TheGlobalData->m_wasmSlowmoFps < LOGICFRAMES_PER_SECOND)
				{
					TheFramePacer->setLogicTimeScaleFps(TheGlobalData->m_wasmSlowmoFps);
					TheFramePacer->enableLogicTimeScale(TRUE);
					fprintf(stderr, "[BRIDGE] logic slow-mo enabled: %d fps\n", TheGlobalData->m_wasmSlowmoFps);
				}

				// -bridge: LLM-general MCP opt-in. The actual bridge-player binding
				// happens lazily in ControlBridge::tick() once the match is fully up
				// (build lists + production team prototypes exist only after the
				// players are populated, which is later than this bootstrap point):
				// tick() binds m_bridgePlayerIndex to the first player that owns BOTH
				// a build list AND production teams — the knob-having skirmish AI, not
				// the human slot. This marker just records that the opt-in was taken.
				if (TheGlobalData->m_wasmBridgeSkirmish)
					fprintf(stderr, "[BRIDGE] bridge opt-in enabled (-bridge): bridge player = knob-having skirmish AI\n");

				// Dataset (R1): nobody watches an -aivsai match, so let logic run once per rendered
				// frame with the render cap lifted (GameLogicDispatch raises the fps limit to the
				// tick rate). Wall-clock pacing only: the simulation is fixed-step, so the replay
				// is the same at any speed.
				// The observer's idle camera would otherwise be recorded every frame
				// (MSG_SET_REPLAY_CAMERA, ~95% of the replay's bytes) and carries no information.
				if (aiVsAi)
				{
					TheWritableGlobalData->m_skirmishTickRate = 1000;
					TheWritableGlobalData->m_saveCameraInReplay = FALSE;
				}

				TheWritableGlobalData->m_mapName = TheGlobalData->m_initialFile;
				GameMessage *msg = TheMessageStream->appendMessage( GameMessage::MSG_NEW_GAME );
				msg->appendIntegerArgument(GAME_SKIRMISH);
				msg->appendIntegerArgument(gameDiff);
				msg->appendIntegerArgument(0);
				msg->appendIntegerArgument(60);   // FPS limit
				}   // end of the non-campaign (synthetic skirmish) branch
#else
				TheWritableGlobalData->m_pendingFile = TheGlobalData->m_initialFile;

				// shutdown the top, but do not pop it off the stack
	//			TheShell->hideShell();

				// send a message to the logic for a new game
				GameMessage *msg = TheMessageStream->appendMessage( GameMessage::MSG_NEW_GAME );
				msg->appendIntegerArgument(GAME_SINGLE_PLAYER);
				msg->appendIntegerArgument(DIFFICULTY_NORMAL);
				msg->appendIntegerArgument(0);
				InitRandom(0);
#endif
			}
		}

		//
		if (TheMapCache && TheGlobalData->m_shellMapOn)
		{
			// GeneralsX @bugfix felipebraz 06/11/2026 Use findMap to handle mixed/normalized path separators on macOS/Linux (Issue #372).
			const MapMetaData *shellMapData = TheMapCache->findMap(TheGlobalData->m_shellMapName);
			if (shellMapData == nullptr)
			{
				TheWritableGlobalData->m_shellMapOn = FALSE;
			}
			else
			{
				// GeneralsX @bugfix felipebraz 07/11/2026 Ensure shell map name aligns with the resolved local file path.
				TheWritableGlobalData->m_shellMapName = shellMapData->m_fileName;
			}
		}

	}
	catch (ErrorCode ec)
	{
		if (ec == ERROR_INVALID_D3D)
		{
			RELEASE_CRASHLOCALIZED("ERROR:D3DFailurePrompt", "ERROR:D3DFailureMessage");
		}
	}
	catch (INIException e)
	{
		if (e.mFailureMessage)
			RELEASE_CRASH((e.mFailureMessage));
		else
			RELEASE_CRASH(("Uncaught Exception during initialization."));

	}
	catch (...)
	{
		RELEASE_CRASH(("Uncaught Exception during initialization."));
	}

	resetSubsystems();

	HideControlBar();
}

/** -----------------------------------------------------------------------------------------------
	* Reset all necessary parts of the game engine to be ready to accept new game data
	*/
void GameEngine::reset()
{

	WindowLayout *background = TheWindowManager->winCreateLayout("Menus/BlankWindow.wnd");
	DEBUG_ASSERTCRASH(background,("We Couldn't Load Menus/BlankWindow.wnd"));
	background->hide(FALSE);
	background->bringForward();
	background->getFirstWindow()->winClearStatus(WIN_STATUS_IMAGE);
	Bool deleteNetwork = false;
	if (TheGameLogic->isInMultiplayerGame())
		deleteNetwork = true;

	resetSubsystems();

	if (deleteNetwork)
	{
		DEBUG_ASSERTCRASH(TheNetwork, ("Deleting null TheNetwork!"));
		delete TheNetwork;
		TheNetwork = nullptr;
	}
	if(background)
	{
		background->destroyWindows();
		deleteInstance(background);
		background = nullptr;
	}
}

/// -----------------------------------------------------------------------------------------------
void GameEngine::resetSubsystems()
{
	// TheSuperHackers @fix xezon 09/06/2025 Reset GameLogic first to purge all world objects early.
	// This avoids potentially catastrophic issues when objects and subsystems have cross dependencies.
	TheGameLogic->reset();

	TheSubsystemList->resetAll();
}

/// -----------------------------------------------------------------------------------------------
Int GameEngine::getPendingLogicFrames(UnsignedInt logicTimeQueryFlags)
{
	// This updates the paused game status of the game logic.
	TheGameLogic->preUpdate();

	TheFramePacer->setTimeFrozen(isTimeFrozen());
	TheFramePacer->setGameHalted(isGameHalted());

	if (TheNetwork != nullptr)
	{
		return canUpdateNetworkGameLogic();
	}
	else
	{
		return getPendingOfflineLogicFrames(logicTimeQueryFlags);
	}
}

/// -----------------------------------------------------------------------------------------------
Bool GameEngine::canUpdateNetworkGameLogic()
{
	DEBUG_ASSERTCRASH(TheNetwork != nullptr, ("TheNetwork is null"));

	if (TheNetwork->isFrameDataReady())
	{
		// Important: The Network is definitely no longer stalling.
		TheFramePacer->setGameHalted(false);

		return true;
	}

	return false;
}

/// -----------------------------------------------------------------------------------------------
Int GameEngine::getPendingOfflineLogicFrames(MAYBE_UNUSED UnsignedInt logicTimeQueryFlags)
{
#if defined(_ALLOW_DEBUG_CHEATS_IN_RELEASE)
	const Bool useFastMode = TheGlobalData->m_TiVOFastMode;
#else	//always allow this cheat key if we're in a replay game.
	const Bool useFastMode = TheGlobalData->m_TiVOFastMode && TheGameLogic->isInReplayGame();
#endif
#ifdef __EMSCRIPTEN__
	// Dataset: -aivsai -logicbatch N. Inert without the flags.
	if (TheGlobalData->m_wasmAIvsAI && TheGlobalData->m_wasmLogicBatch > 1 && TheGameLogic->isInGame()
		&& !TheGameLogic->isInReplayGame() && !TheFramePacer->isGameHalted())
		return TheGlobalData->m_wasmLogicBatch;
#endif
	if (getSimulationRate() == 60)
		return TheFramePacer->takeOfflineLogicFrames(useFastMode);
	const Int logicTimeScaleFps = TheFramePacer->getActualLogicTimeScaleFps(logicTimeQueryFlags);

	if (logicTimeScaleFps <= 0)
	{
		return false;
	}

	const Bool enabled = TheFramePacer->isLogicTimeScaleEnabled();
	const Int maxRenderFps = TheFramePacer->getActualFramesPerSecondLimit();

	if (useFastMode || !enabled || logicTimeScaleFps >= maxRenderFps)
	{
		// Logic time scale is uncapped or larger equal Render FPS. Update straight away.
		return true;
	}
	else
	{
		// TheSuperHackers @tweak xezon 06/08/2025
		// The logic time step is now decoupled from the render update.
		const Real targetFrameTime = 1.0f / logicTimeScaleFps;
		m_logicTimeAccumulator += std::min(targetFrameTime, TheFramePacer->getUpdateTime());

		if (m_logicTimeAccumulator >= targetFrameTime)
		{
			m_logicTimeAccumulator -= targetFrameTime;
			return true;
		}
	}

	return false;
}

/// -----------------------------------------------------------------------------------------------
DECLARE_PERF_TIMER(GameEngine_update)

#ifdef __EMSCRIPTEN__
static double g_wasmStressLogicMs = 0.0;   // last GameLogic::UPDATE() cost (ms), for the -stress perf log
#endif

/** -----------------------------------------------------------------------------------------------
 * Update the game engine by updating the GameClient and GameLogic singletons.
 */
void GameEngine::update()
{
#ifdef __EMSCRIPTEN__
	// GeneralsX @build dx8wasm - a -file launch whose map does not resolve renders a silent
	// black screen: the game starts, the HUD draws and the clock runs, but the world is empty.
	// That cost a long debugging session (the map path was doubled; see
	// ConvertShortMapPathToLongMapPath). Say so once instead, so the next wrong path is
	// obvious from the console rather than looking like a rendering bug.
	if (!TheGlobalData->m_initialFile.isEmpty())
	{
		static Int s_mapCheckFrames = 0;
		if (++s_mapCheckFrames == 600)   // ~10s in: well past map load, cheap one-shot
		{
			Int objs = 0;
			if (TheGameLogic)
				for (Object *o = TheGameLogic->getFirstObject(); o; o = o->getNextObject()) ++objs;
			if (objs == 0)
			{
				MAIN_THREAD_EM_ASM({
					console.error('[MAP] no objects in the world - map "' + UTF8ToString($0) +
						'" did not load (exists=' + $1 + '). Pass the SHORT map path, e.g. ' +
						'maps\\\\USA01.map, not maps\\\\USA01\\\\USA01.map.');
				},
					TheGlobalData->m_mapName.str(),
					(Int)(TheFileSystem ? TheFileSystem->doesFileExist(TheGlobalData->m_mapName.str()) : 0));
			}
		}
	}
#endif
	USE_PERF_TIMER(GameEngine_update)
	{
		{
			// VERIFY CRC needs to be in this code block.  Please to not pull TheGameLogic->update() inside this block.
			VERIFY_CRC

			TheRadar->UPDATE();

			/// @todo Move audio init, update, etc, into GameClient update

			{
				GeneralsX::Diagnostics::PerfStats::ScopedTimer timer(GeneralsX::Diagnostics::PerfStats::addAudioUs);
				TheAudio->UPDATE();
			}
			{
				GeneralsX::Diagnostics::PerfStats::ScopedTimer timer(GeneralsX::Diagnostics::PerfStats::addClientUs);
				{ GX_TEL_SPAN_BEGIN(); TheGameClient->UPDATE(); GX_TEL_SPAN_END("frame.client"); }
			}
			TheMessageStream->propagateMessages();

			if (TheNetwork != nullptr)
			{
				TheNetwork->UPDATE();
			}

			GeneralsX::Online::updateOnlineServices(TheGlobalData->m_headless != FALSE);
		}

		// TheSuperHackers @info Ignores frozen time because the script engine needs updating in the logic update regardless.
		// GeneralsX @feature Codex 26/11/2026 Service each offline tick due between renders; lockstep grants one at a time.
		const Int pendingFrames = getPendingLogicFrames(FramePacer::IgnoreFrozenTime);
		const GameMode mode = TheGameLogic->getGameMode();
		{
			GeneralsX::Diagnostics::PerfStats::ScopedTimer timer(GeneralsX::Diagnostics::PerfStats::addLogicUs);
			for (Int i = 0; i < pendingFrames; ++i)
			{
				if (i > 0)
				{
					if (TheGameLogic->hasUpdated())
						TheParticleSystemManager->UPDATE();
					TheMessageStream->propagateMessages();
					TheGameLogic->preUpdate();
					TheFramePacer->setTimeFrozen(isTimeFrozen());
					TheFramePacer->setGameHalted(isGameHalted());
					if (TheFramePacer->isGameHalted())
						break;
				}
#ifdef __EMSCRIPTEN__
				// Under -stress, isolate pure sim (logic) time from the render-inclusive frame so
				// CPU-logic growth stays visible even when software rendering dominates wall-clock.
				if (TheGlobalData && TheGlobalData->m_wasmStressSkirmish) {
					double lt0 = emscripten_get_now();
					{ GX_TEL_SPAN_BEGIN(); TheGameLogic->UPDATE(); GX_TEL_SPAN_END("frame.logic"); }
					g_wasmStressLogicMs = emscripten_get_now() - lt0;
				} else
				if (TheGlobalData && TheGlobalData->m_wasmAIvsAI) {
					// Dataset: time every logic frame for the match summary (slowest frames, percentiles).
					const double at0 = emscripten_get_now();
					{ GX_TEL_SPAN_BEGIN(); TheGameLogic->UPDATE(); GX_TEL_SPAN_END("frame.logic"); }
					DatasetDump_logicFrameTime(emscripten_get_now() - at0);
				} else
#endif
				{ GX_TEL_SPAN_BEGIN(); TheGameLogic->UPDATE(); GX_TEL_SPAN_END("frame.logic"); }

				// GeneralsX @build dx8wasm — the simulation frame number, sampled after the
				// update that advanced it. Emitted once here rather than inside each branch
				// above so the -stress path and the normal path cannot diverge.
				//
				// Why a gauge and not a span attribute: this is the only signal that makes a
				// saved-game restore *provable* from outside the engine. m_frame only ever
				// advances during play, so a single backwards step is a reset — and a load is
				// the one thing in normal play that resets it. Every timing-derived
				// alternative was tried and lied (see generals-dx8wasm
				// docs/HARNESS-TRAPS.md §1): a restore is a blocking load with no
				// logic frames at all, not one slow frame, and the ring's own batching means
				// arrival gaps say nothing about when the engine stopped.
				GX_TEL_GAUGE("logic.frame", TheGameLogic->getFrame());
#ifdef __EMSCRIPTEN__
				// Dataset (R1): -statedump playback state. Inert without the flag.
				DatasetDump_afterLogicFrame();
#endif

				if (!TheFramePacer->isTimeFrozen())
				{
					TheGameClient->step();
				}
				if (i + 1 < pendingFrames && (m_quitting || TheNetwork || TheGameLogic->getGameMode() != mode ||
					(!TheGameLogic->hasUpdated() && !TheFramePacer->isTimeFrozen())))
					break;
			}
		}
	}
}

// Horrible reference, but we really, really need to know if we are windowed.
extern bool DX8Wrapper_IsWindowed;
extern HWND ApplicationHWnd;

/** -----------------------------------------------------------------------------------------------
 * The "main loop" of the game engine. It will not return until the game exits.
 */
#ifdef __EMSCRIPTEN__
// Resolve the first available template from a candidate list (missing ones return null).
static const ThingTemplate* wasm_first_template(const char* const* names, int n)
{
	for (int i = 0; i < n; ++i) {
		const ThingTemplate* t = TheThingFactory->findTemplate(AsciiString(names[i]), FALSE);
		if (t) return t;
	}
	return nullptr;
}

// -stress: grow an army over time so per-frame CPU work accumulates, giving the in-game
// slowdown a headless repro without fragile UI automation. Spawns near the local player's
// Command Center in batches, capped. If a non-local playable opponent exists, spawns BOTH
// sides intermixed and close so auto-acquire drives real COMBAT (weapons/projectiles/death/
// collision) — the autonomous skirmish AI doesn't function in this port, so we script it.
// No-op unless -stress is set.
static void wasm_stress_spawn()
{
	if (!TheGlobalData || !TheGlobalData->m_wasmStressSkirmish) return;
	if (!TheGameLogic || !TheGameLogic->isInGame() || !ThePlayerList || !TheThingFactory) return;

	static UnsignedInt s_nextFrame = 300;   // let the base finish placing first
	static int s_spawned = 0;
	const int SPAWN_CAP = 400, BATCH = 20, PERIOD = 150;
	UnsignedInt f = TheGameLogic->getFrame();
	if (f < s_nextFrame || s_spawned >= SPAWN_CAP) return;
	s_nextFrame = f + PERIOD;

	Player* local = ThePlayerList->getLocalPlayer();
	if (!local) return;
	// Enemy = first non-local playable-side player (the opponent), for scripted combat.
	Player* enemy = nullptr;
	for (int i = 0; i < ThePlayerList->getPlayerCount(); ++i) {
		Player* p = ThePlayerList->getNthPlayer(i);
		if (p && p != local && p->isPlayableSide()) { enemy = p; break; }
	}
	// Force mutual hostility once so the two sides auto-acquire and actually fight
	// (the -file skirmish leaves them non-hostile, so units otherwise stand idle).
	static bool s_relSet = false;
	if (enemy && !s_relSet) {
		local->setPlayerRelationship(enemy, ENEMIES);
		enemy->setPlayerRelationship(local, ENEMIES);
		s_relSet = true;
	}
	// Reference position: the local player's first owned object (its Command Center).
	const Coord3D* ref = nullptr;
	for (Object* o = TheGameLogic->getFirstObject(); o; o = o->getNextObject())
		if (o->getControllingPlayer() == local) { ref = o->getPosition(); break; }
	if (!ref) return;

	const char* usaC[] = { "AmericaInfantryRanger", "AmericaVehicleHumvee", "AmericaInfantryMissileDefender" };
	const char* chiC[] = { "ChinaInfantryRedguard", "ChinaTankBattleMaster", "ChinaInfantryTankHunter" };
	const ThingTemplate* usaT = wasm_first_template(usaC, 3);
	const ThingTemplate* chiT = wasm_first_template(chiC, 3);
	if (!usaT) { fprintf(stderr, "[PERF warn] stress-spawn: no unit template found\n"); s_spawned = SPAWN_CAP; return; }

	for (int i = 0; i < BATCH && s_spawned < SPAWN_CAP; ++i, ++s_spawned) {
		// Alternate sides when we have an opponent + a foe template, so enemies are
		// interleaved and (at 40-unit spacing) within acquisition range -> they fight.
		const bool foe = enemy && chiT && (s_spawned & 1);
		Object* u = TheThingFactory->newObject(foe ? chiT : usaT, (foe ? enemy : local)->getDefaultTeam());
		if (!u) break;
		Coord3D p = *ref;
		p.x += (Real)((s_spawned % 20) * 40 - 400);
		p.y += (Real)(((s_spawned / 20) % 20) * 40 - 400);
		u->setPosition(&p);
	}
	fprintf(stderr, "[PERF warn] stress-spawn: total=%d combat=%s (gameFrame %u)\n",
		s_spawned, (enemy && chiT) ? "yes" : "no", f);
}

// Frames drawn by a loop that does not return to the event loop (load screens and their movies).
// The worker cannot commit its OffscreenCanvas mid-task, but it can take the picture out of it and
// post that; the page shows it above the canvas (window.gxBlockingFrame in web/game-html.mjs) until
// the normal frame loop draws again.
static Int s_blockingFrames = 0;	// 0 = none shown, else 1 + normal frames drawn since

EM_JS(void, gx_post_blocking_frame, (int end), {
	if (end) { postMessage({ gxBlockingFrame: null }); return; }
	var gl = GL.currentContext && GL.currentContext.GLctx;
	if (!gl || !gl.canvas || !gl.canvas.transferToImageBitmap) return;
	try {
		var bitmap = gl.canvas.transferToImageBitmap();
		postMessage({ gxBlockingFrame: bitmap }, [bitmap]);
	} catch (e) {}	// a skipped picture, not a failed load
});

void wasm_present_blocking_frame()
{
	static Int s_pageShows = -1;
	if (s_pageShows < 0)
	{
		s_pageShows = MAIN_THREAD_EM_ASM_INT({
			var worker = PThread.pthreads[$0];
			if (!worker || typeof window === 'undefined' || !window.gxBlockingFrame) return 0;
			worker.addEventListener('message', function(e) {
				if (e.data && e.data.gxBlockingFrame !== undefined) window.gxBlockingFrame(e.data.gxBlockingFrame);
			});
			return 1;
		}, (int)(intptr_t)pthread_self());
	}
	if (!s_pageShows) return;
	gx_post_blocking_frame(0);
	s_blockingFrames = 1;
}

// One engine frame, driven by the browser's requestAnimationFrame. A blocking
// while(!quit) loop never returns to the event loop, so rendered frames are never
// composited to the canvas; emscripten_set_main_loop yields each frame so WebGL
// presents. See execute() below.
static void wasm_engine_frame()
{
	if (!TheGameEngine || TheGameEngine->getQuitting()) { emscripten_cancel_main_loop(); return; }
	// Two normal frames after a blocking one: the canvas itself is current again.
	if (s_blockingFrames > 0 && ++s_blockingFrames > 3) { gx_post_blocking_frame(1); s_blockingFrames = 0; }
	gx_apply_pending_render_resolution();
	wasm_stress_spawn();
	DatasetDump_onEngineFrame();   // dataset (R1): -aivsai match end; inert without the flag
	// LLM-general control bridge (-control / -bridge only; NULL otherwise): drain the
	// /control WS at render framerate so the round-trip is responsive (the logic clock is
	// slow headless). tick() is a no-op until a match is up and replies to a throwing op
	// itself; this try only keeps anything else it throws from escaping the main-loop
	// callback, without costing the frame its engine update.
	if (TheControlBridge)
	{
		try { TheControlBridge->tick(); }
		catch (...) { fprintf(stderr, "[BRIDGE] exception in tick() — continuing\n"); }
	}
	double pf_t0 = emscripten_get_now();
	// A single frame's exception must NOT kill the whole game. The old code called
	// emscripten_cancel_main_loop() here, which permanently tears down the rAF loop
	// (nulls MainLoop.scheduler) — the game goes black forever with no recovery, e.g.
	// after a transient hiccup on the first frame back from a backgrounded tab. Log and
	// skip this frame instead; a transient throw self-recovers next frame.
	try { TheGameEngine->update(); }
	catch (const std::exception& e) {
		fprintf(stderr, "[wasm] std::exception in engine update(): %s — skipping frame\n", e.what());
		return;
	}
	catch (...) {
		fprintf(stderr, "[wasm] unknown exception in engine update() — skipping frame\n");
		return;
	}
	TheFramePacer->update();
	// Under -stress (headless perf repro) report per-frame update() cost vs game frame,
	// so a rising trend during the AI battle is visible. Silent in normal runs.
	if (TheGlobalData && TheGlobalData->m_wasmStressSkirmish)
	{
		static int pf_n = 0; static double pf_acc = 0, pf_max = 0;
		double dt = emscripten_get_now() - pf_t0;
		pf_acc += dt; if (dt > pf_max) pf_max = dt; ++pf_n;
		if (pf_n >= 120)
		{
			int gf = (TheGameLogic && TheGameLogic->isInGame()) ? (int)TheGameLogic->getFrame() : -1;
			int objs = TheGameLogic ? (int)TheGameLogic->getObjectCount() : -1;
			fprintf(stderr, "[PERF warn] frame avg=%.2fms max=%.2fms logic=%.2fms /%d frames gameFrame=%d objects=%d\n",
				pf_acc / pf_n, pf_max, g_wasmStressLogicMs, pf_n, gf, objs);
			pf_n = 0; pf_acc = 0; pf_max = 0;
		}
	}
}
#endif

void GameEngine::executeFrame()
{
	PROFILER_SECTION_NAME("GameEngine::executeFrame");
	const bool perfEnabled = GeneralsX::Diagnostics::PerfStats::isEnabled();
	const auto perfFrameStart = perfEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
#if defined(RTS_DEBUG)
	static const DWORD startTime = timeGetTime() / 1000;
#endif

	//if (TheGlobalData->m_vTune)
	{
#ifdef PERF_TIMERS
		PerfGather::resetAll();
#endif
	}

	{

#if defined(RTS_DEBUG)
		{
			// enter only if in benchmark mode
			if (TheGlobalData->m_benchmarkTimer > 0)
			{
				DWORD currentTime = timeGetTime() / 1000;
				if (TheGlobalData->m_benchmarkTimer < currentTime - startTime)
				{
					if (TheGameLogic->isInGame())
					{
						if (TheRecorder->getMode() == RECORDERMODETYPE_RECORD)
						{
							TheRecorder->stopRecording();
						}
						TheGameLogic->clearGameData();
					}
					TheGameEngine->setQuitting(TRUE);
				}
			}
		}
#endif

		{
			try
			{
				// compute a frame
				update();
			}
			catch (INIException e)
			{
				// Release CRASH doesn't return, so don't worry about executing additional code.
				if (e.mFailureMessage)
					RELEASE_CRASH((e.mFailureMessage));
				else
					RELEASE_CRASH(("Uncaught Exception in GameEngine::update"));
			}
			catch (...)
			{
				// try to save info off
				try
				{
					if (TheRecorder && TheRecorder->getMode() == RECORDERMODETYPE_RECORD && TheRecorder->isMultiplayer())
						TheRecorder->cleanUpReplayFile();
				}
				catch (...)
				{
				}
				RELEASE_CRASH(("Uncaught Exception in GameEngine::update"));
			}
		}

		// TheFramePacer->update() sleeps here to hold the render FPS cap (RenderFpsPreset /
		// GlobalData::m_framesPerSecondLimit). Because input is serviced once per iteration of
		// this loop (SDL poll + GameClient::UPDATE message processing, above), this pacing wait
		// also throttles the input sampling rate. A low FPS cap therefore makes the mouse feel
		// laggy (hard to click moving units) even though the fixed 30 Hz simulation is unchanged.
		// See RenderFpsPreset::s_fpsValues in FrameRateLimit.cpp for the full explanation.
		TheFramePacer->update();

		if (perfEnabled)
		{
			const auto perfUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - perfFrameStart).count();
			GeneralsX::Diagnostics::PerfStats::endFrame(perfUs > 0 ? static_cast<uint64_t>(perfUs) : 0u);
		}

		// NOTE: TheDisplay->draw() is called via TheGameClient->UPDATE() above.
		// GameClient::update() dispatches TheDisplay->DRAW() each frame.
		// Do NOT add an extra draw() call here - it would double-present per frame.
	}

#ifdef PERF_TIMERS
	if (!m_quitting && TheGameLogic->isInGame() && !TheGameLogic->isInShellGame() && !TheGameLogic->isGamePaused())
	{
		PerfGather::dumpAll(TheGameLogic->getFrame());
		PerfGather::displayGraph(TheGameLogic->getFrame());
		PerfGather::resetAll();
	}
#endif
}

void GameEngine::execute()
{
#ifdef __EMSCRIPTEN__
	// Non-blocking browser main loop (0 = requestAnimationFrame cadence, 1 =
	// simulate infinite loop so this call unwinds and keeps the runtime alive).
	// wasm_engine_frame() wraps update() itself (control bridge, stress, telemetry,
	// per-frame exception recovery), so it does not go through executeFrame().
	emscripten_set_main_loop(wasm_engine_frame, 0, 1);
	return;
#endif

	// pretty basic for now
	while( !m_quitting )
	{
		executeFrame();
	}
}

/** -----------------------------------------------------------------------------------------------
	* Factory for the message stream
	*/
MessageStream *GameEngine::createMessageStream()
{
	// if you change this update the tools that use the engine systems
	// like GUIEdit, it creates a message stream to run in "test" mode
	return MSGNEW("GameEngineSubsystem") MessageStream;
}

//-------------------------------------------------------------------------------------------------
FileSystem *GameEngine::createFileSystem()
{
	return MSGNEW("GameEngineSubsystem") FileSystem;
}

//-------------------------------------------------------------------------------------------------
Bool GameEngine::isMultiplayerSession()
{
	return TheRecorder->isMultiplayer();
}

//-------------------------------------------------------------------------------------------------
//-------------------------------------------------------------------------------------------------
//-------------------------------------------------------------------------------------------------
#define CONVERT_EXEC1	"..\\Build\\nvdxt -list buildDDS.txt -dxt5 -full -outdir Art\\Textures > buildDDS.out"

void updateTGAtoDDS()
{
	// Here's the scoop. We're going to traverse through all of the files in the Art\Textures folder
	// and determine if there are any .tga files that are newer than associated .dds files. If there
	// are, then we will re-run the compression tool on them.

	File *fp = TheLocalFileSystem->openFile("buildDDS.txt", File::WRITE | File::CREATE | File::TRUNCATE | File::TEXT);
	if (!fp) {
		return;
	}

	FilenameList files;
	TheLocalFileSystem->getFileListInDirectory("Art\\Textures\\", "", "*.tga", files, TRUE);
	FilenameList::iterator it;
	for (it = files.begin(); it != files.end(); ++it) {
		AsciiString filenameTGA = *it;
		AsciiString filenameDDS = *it;
		FileInfo infoTGA;
		TheLocalFileSystem->getFileInfo(filenameTGA, &infoTGA);

		// skip the water textures, since they need to be NOT compressed
		filenameTGA.toLower();
		if (strstr(filenameTGA.str(), "caust"))
		{
			continue;
		}
		// and the recolored stuff.
		if (strstr(filenameTGA.str(), "zhca"))
		{
			continue;
		}

		// replace tga with dds
		filenameDDS.truncateBy(3); // tga
		filenameDDS.concat("dds");

		Bool needsToBeUpdated = FALSE;
		FileInfo infoDDS;
		if (TheFileSystem->doesFileExist(filenameDDS.str())) {
			TheFileSystem->getFileInfo(filenameDDS, &infoDDS);
			if (infoTGA.timestampHigh > infoDDS.timestampHigh ||
					(infoTGA.timestampHigh == infoDDS.timestampHigh &&
					 infoTGA.timestampLow > infoDDS.timestampLow)) {
				needsToBeUpdated = TRUE;
			}
		} else {
			needsToBeUpdated = TRUE;
		}

		if (!needsToBeUpdated) {
			continue;
		}

		filenameTGA.concat("\n");
		fp->write(filenameTGA.str(), filenameTGA.getLength());
	}

	fp->close();

// TheSuperHackers @build fighter19 11/02/2026 Windows-only texture conversion
#ifdef _WIN32
	system(CONVERT_EXEC1);
#else
	// Linux: TGA to DDS conversion not needed (or handle differently)
#endif
}

//-------------------------------------------------------------------------------------------------
// System things

// If we're using the Wide character version of MessageBox, then there's no additional
// processing necessary. Please note that this is a sleazy way to get this information,
// but pending a better one, this'll have to do.
// TheSuperHackers @build fighter19 11/02/2026 MessageBox detection (Windows-only)
#ifdef _WIN32
extern const Bool TheSystemIsUnicode = (((void*) (::MessageBox)) == ((void*) (::MessageBoxW)));
#else
extern const Bool TheSystemIsUnicode = true;  // Linux: Always Unicode (UTF-8)
#endif
