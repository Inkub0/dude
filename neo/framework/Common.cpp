/*
===========================================================================

Doom 3 GPL Source Code
Copyright (C) 1999-2011 id Software LLC, a ZeniMax Media company.

This file is part of the Doom 3 GPL Source Code ("Doom 3 Source Code").

Doom 3 Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "sys/sys_sdl.h"

#include <mutex>

#if SDL_VERSION_ATLEAST(3, 0, 0)
  // DG: compat with SDL2
  #define SDL_setenv SDL_setenv_unsafe
#endif

#include "sys/platform.h"
#include "idlib/containers/HashTable.h"
#include "idlib/LangDict.h"
#include "idlib/MapFile.h"
#include "cm/CollisionModel.h"
#include "framework/async/AsyncNetwork.h"
#include "framework/async/NetworkSystem.h"
#include "framework/BuildVersion.h"
#include "framework/Licensee.h"
#include "framework/Console.h"
#include "framework/Session.h"
#include "framework/Game.h"
#include "framework/KeyInput.h"
#include "framework/EventLoop.h"
#include "framework/ModCvarTranslation.h"
#include "framework/ModDownload.h"
#include "framework/DlssDownload.h"
#include "framework/GameTitle.h"
#include "renderer/Image.h"
#include "renderer/Model.h"
#include "renderer/ModelManager.h"
#include "renderer/RenderSystem.h"
#include "renderer/tr_local.h" // to get swapinterval and refreshrate
#include "tools/compilers/compiler_public.h"
#include "tools/compilers/aas/AASFileManager.h"
#include "tools/edit_public.h"

#include "sys/sys_imgui.h"

#include "framework/Common.h"

#include "GameCallbacks_local.h"
#include "Session_local.h" // DG: For FT_IsDemo/isDemo() hack
#include "quake4/GameLoaderQ4.h"
#include "prey/GameLoaderPrey.h"
#include "quake4/SettingsQ4.h"
#include <atomic>

#define	MAX_PRINT_MSG_SIZE	4096
#define MAX_WARNING_LIST	256

// DG: implemented in Dhewm3SettingsMenu.cpp (the only Com_*_f() function not implemented in this file)
extern void Com_Dhewm3Settings_f( const idCmdArgs &args );
// DUDE: in-game PBR material editor, also implemented in Dhewm3SettingsMenu.cpp
extern void Com_EditPbrMaterial_f( const idCmdArgs &args );
// DUDE: apply an enhancement quality preset by index (drives the classic quality
// selector); implemented in Dhewm3SettingsMenu.cpp
extern void Com_DudePreset_f( const idCmdArgs &args );
extern void Com_DudeAA_f( const idCmdArgs &args );

typedef enum {
	ERP_NONE,
	ERP_FATAL,						// exit the entire game with a popup window
	ERP_DROP,						// print to console and disconnect from game
	ERP_DISCONNECT					// don't kill server
} errorParm_t;

#if defined( _DEBUG )
	#define BUILD_DEBUG "-debug"
#else
	#define BUILD_DEBUG ""
#endif

struct version_s {
			version_s( void ) { sprintf( string, "%s.%d%s %s-%s %s %s", ENGINE_VERSION, BUILD_NUMBER, BUILD_DEBUG, BUILD_OS, D3_ARCH, ID__DATE__, ID__TIME__ ); }
	char	string[256];
} version;

idCVar com_version( "si_version", version.string, CVAR_SYSTEM|CVAR_ROM|CVAR_SERVERINFO, "engine version" );
idCVar com_skipRenderer( "com_skipRenderer", "0", CVAR_BOOL|CVAR_SYSTEM, "skip the renderer completely" );
idCVar com_machineSpec( "com_machineSpec", "-1", CVAR_INTEGER | CVAR_ARCHIVE | CVAR_SYSTEM, "hardware classification, -1 = not detected, 0 = low quality, 1 = medium quality, 2 = high quality, 3 = ultra quality" );
// DUDE: chosen enhancement quality tier for the in-game quality selector (choiceDef in
// mainmenu.gui binds to this). -1 = Custom/unset, 0 = Potato .. 6 = Ultra Nightmare. The
// "dudePreset" command applies it; see Dhewm3SettingsMenu.cpp.
idCVar dude_preset( "dude_preset", "-1", CVAR_INTEGER | CVAR_ARCHIVE | CVAR_SYSTEM, "DUDE enhancement quality tier (raster): -1 = custom, 0 = Potato, 1 = Low, 2 = Medium, 3 = High, 4 = Ultra, 5 = Nightmare. Ray tracing is the separate dude_rtx axis", -1, 5 );
// DUDE: the ray-tracing axis, orthogonal to dude_preset. 0 = off (any card), 1 = on (hybrid RT
// layered on the chosen raster tier; Vulkan + ray-query hardware only), 2 = reserved for H7 full
// path tracing. "dude_preset 5 + dude_rtx 1" reproduces the retired Ultra Nightmare tier. Applied
// together with the raster tier by the "dudePreset" command / the Graphics menu's Apply button.
idCVar dude_rtx( "dude_rtx", "0", CVAR_INTEGER | CVAR_ARCHIVE | CVAR_SYSTEM, "DUDE ray-tracing axis: 0 = off, 1 = on (hybrid RT, Vulkan + RT hardware), 2 = Path Tracing (full RT: ReSTIR direct lighting lights the scene, GI bounce in the same denoise), 3 = Path Tracing + DLSS Ray Reconstruction (r_dlssRR; the classic menu's row, NVIDIA RTX), layered on top of the dude_preset raster tier", 0, 3 );
// DUDE: the config-schema version the saved settings were last written against. Compared to
// DUDE_CONFIG_SCHEMA (Licensee.h) at launch; a lower value triggers a one-time reset of the
// graphics/enhancement cvars to their defaults, or from schema 3 on a targeted one-time step
// (see idCommonLocal::CheckConfigSchema). Never edit by hand - it is stamped automatically.
idCVar dude_cfgSchema( "dude_cfgSchema", "0", CVAR_INTEGER | CVAR_ARCHIVE | CVAR_SYSTEM, "internal: config-schema version the saved DUDE settings were written against", 0, 1000000 );
// DUDE: menu bridge for the RHI antialiasing selector (choiceDef in mainmenu.gui binds to
// this on the opengl3/Vulkan backends; legacy keeps the MSAA r_multisamples row). NOT
// archived — the truth lives in r_rhiAA + r_fsr (both archived); this is synced from them
// when the menu opens and applied to them by the "dudeAA" command (Dhewm3SettingsMenu.cpp).
// DUDE: NOCHEAT on code-written bridge cvars -- unflagged cvars count as cheats, which multiplayer refuses
// to set (and logs "cannot be changed in multiplayer" on every write).
idCVar dude_aa( "dude_aa", "0", CVAR_INTEGER | CVAR_SYSTEM | CVAR_NOCHEAT,"DUDE menu antialiasing selection: 0 = off, 1 = FXAA, 2 = SMAA, 3 = FSR2, 4 = DLSS (3 and 4 Vulkan only)", 0, 4 );
// DUDE: Prey's profanity setting (its Options menu's Profanity choice writes it); retail's default, on
idCVar com_profanity( "com_profanity", "1", CVAR_BOOL | CVAR_ARCHIVE | CVAR_SYSTEM | CVAR_NOCHEAT, "Prey: if off, blocks profanity (subtitle text and the voice lines' bleeps)" );
idCVar com_purgeAll( "com_purgeAll", "0", CVAR_BOOL | CVAR_ARCHIVE | CVAR_SYSTEM, "purge everything between level loads" );
idCVar com_memoryMarker( "com_memoryMarker", "-1", CVAR_INTEGER | CVAR_SYSTEM | CVAR_INIT, "used as a marker for memory stats" );
idCVar com_preciseTic( "com_preciseTic", "1", CVAR_BOOL|CVAR_SYSTEM, "run one game tick every async thread update" );
#define ASYNCSOUND_INFO "0: mix sound inline, 1 or 3: async update every 16ms 2: async update about every 100ms (original behavior)"
idCVar com_asyncSound( "com_asyncSound", "1", CVAR_INTEGER|CVAR_SYSTEM, ASYNCSOUND_INFO, 0, 3 );
idCVar com_forceGenericSIMD( "com_forceGenericSIMD", "0", CVAR_BOOL | CVAR_SYSTEM | CVAR_NOCHEAT, "force generic platform independent SIMD" );
idCVar com_developer( "developer", "0", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "developer mode" );
idCVar com_allowConsole( "com_allowConsole", "0", CVAR_BOOL | CVAR_SYSTEM | CVAR_NOCHEAT, "allow toggling console with the tilde key" );
idCVar com_speeds( "com_speeds", "0", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "print engine timings every frame, in ms: all = the whole frame, "
	"gfr = game logic (0 on frames without a game tic), rf = renderer frontend, bk = renderer backend (the previous frame's; on Vulkan and GL3 it includes waiting for the GPU), gpu = GPU time of the latest finished frame" );
idCVar com_showFPS( "com_showFPS", "0", CVAR_INTEGER|CVAR_SYSTEM|CVAR_ARCHIVE|CVAR_NOCHEAT, "show frames rendered per second" );
idCVar com_showMemoryUsage( "com_showMemoryUsage", "0", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "show total and per frame memory usage" );
idCVar com_showAsyncStats( "com_showAsyncStats", "0", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "show async network stats" );
idCVar com_showSoundDecoders( "com_showSoundDecoders", "0", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "show sound decoders" );
idCVar com_timestampPrints( "com_timestampPrints", "0", CVAR_SYSTEM, "print time with each console print, 1 = msec, 2 = sec", 0, 2, idCmdSystem::ArgCompletion_Integer<0,2> );
idCVar com_timescale( "timescale", "1", CVAR_SYSTEM | CVAR_FLOAT, "scales the time", 0.1f, 10.0f );
idCVar com_makingBuild( "com_makingBuild", "0", CVAR_BOOL | CVAR_SYSTEM, "1 when making a build" );
idCVar com_updateLoadSize( "com_updateLoadSize", "0", CVAR_BOOL | CVAR_SYSTEM | CVAR_NOCHEAT, "update the load size after loading a map" );

idCVar com_enableDebuggerServer( "com_enableDebuggerServer", "0", CVAR_BOOL | CVAR_SYSTEM, "toggle debugger server and try to connect to com_dbgClientAdr" );
idCVar com_dbgClientAdr( "com_dbgClientAdr", "localhost", CVAR_SYSTEM | CVAR_ARCHIVE, "debuggerApp client address" );
idCVar com_dbgServerAdr( "com_dbgServerAdr", "localhost", CVAR_SYSTEM | CVAR_ARCHIVE, "debugger server address" );

idCVar com_product_lang_ext( "com_product_lang_ext", "1", CVAR_INTEGER | CVAR_SYSTEM | CVAR_ARCHIVE, "Extension to use when creating language files." );

// Decouple rendering from the fixed USERCMD_HZ game tics: when set, the renderer draws as fast
// as the display allows (paced by vsync) and the game view is interpolated between tics for
// smooth motion above 60 fps. The simulation itself still steps at USERCMD_HZ. Off by default
// to keep the faithful, unmodified 60 fps behavior. See idPlayer::InterpolateRenderView().
idCVar com_interpolate( "com_interpolate", "0", CVAR_BOOL | CVAR_SYSTEM | CVAR_ARCHIVE, "render smoothly above 60fps by interpolating the view between the fixed 60Hz game tics (requires vsync to cap fps)" );
// com_interpolate refinements (ported from the best parts of dhewm3 PR #771; all no-ops unless com_interpolate is set)
idCVar com_interpolateAim( "com_interpolateAim", "1", CVAR_BOOL | CVAR_SYSTEM | CVAR_ARCHIVE, "with com_interpolate: overlay pending (un-simulated) mouse look onto the rendered view so aiming has no added latency above 60fps; shooting still resolves at the game tic" );
idCVar com_interpolateCubic( "com_interpolateCubic", "1", CVAR_BOOL | CVAR_SYSTEM | CVAR_ARCHIVE, "with com_interpolate: cubic (Catmull-Rom) instead of linear position interpolation for moving world entities; smoother through accelerations" );
idCVar com_interpolateAnim( "com_interpolateAnim", "1", CVAR_BOOL | CVAR_SYSTEM | CVAR_ARCHIVE, "with com_interpolate: interpolate animated entities' (and the view weapon's) skeletal pose between tics, walk IK, head look and ragdolls included, so limbs move smoothly above 60fps, not just their root transform" );
// DG/DUDE: render-side frame-rate cap. Paces each frame to an even wall-clock interval so
// motion stays smooth even without a clean vsync — the intended companion to running vsync
// off (r_swapInterval 0) on a multi-monitor X11 setup where vsync clamps to the wrong
// (lowest) refresh. 0 = uncapped. Only ever adds delay, never speeds anything up.

idCVar com_maxFPS( "com_maxFPS", "0", CVAR_INTEGER | CVAR_SYSTEM | CVAR_ARCHIVE, "cap the render frame rate (0 = uncapped). Best paired with vsync off; set it to your monitor's refresh or a clean divisor of it for even, tear-minimized pacing", 0, 1000 );

// DUDE: Doom 3 1.3.1 ticked its game every 16 msec (62.5 Hz); dhewm3 ticks at 60 Hz and its game
// code alternates 16/17/17 msec per tic. This runs Doom 3's original tic again (for speedrunning),
// latched at each map load by Com_LatchGameTicRate - only for a game library that asked for
// FT_GameTicMSec (DUDE's own Doom 3 / RoE / Lost Mission libraries), never Quake 4 or multiplayer.
idCVar com_classicTics( "com_classicTics", "0", CVAR_BOOL | CVAR_SYSTEM | CVAR_ARCHIVE, "Doom 3's original 62.5 Hz game tic (16 ms) instead of 60 Hz; DUDE's own Doom 3 game libraries only; applies at the next map load" );

// in the high-fps branch, the next three values will be set based on com_gameHz
// here (in the old 60fps-only code) they're const and just to reduce difference to the other branch
//const int    com_gameHzVal = 60;
//const int    com_gameFrameLengthMS = 16; // length of one frame in msec, 1000 / com_gameHz
// DUDE: wall-clock length of one game tic: 1000/60 msec, or USERCMD_MSEC (16) while a map runs
// Doom 3's original tic (com_classicTics). Only Com_LatchGameTicRate / Com_ResetGameTicRate
// change it, on the main thread at a map load; the async thread only reads it to pace itself.
static volatile double	com_preciseFrameLengthMS = 1000.0 / 60.0;
static bool				com_classicTicsActive = false;	// the current map runs 16 msec tics
static bool				com_gameTicRateAware = false;	// the game library asked for FT_GameTicMSec

double com_preciseFrameTimeMS = 0; // like com_frameTime but as double: time (since start) for the current frame in milliseconds

// com_speeds times
int				time_gameFrame;
int				time_gameDraw;
int				time_frontend;			// renderSystem frontend time
int				time_backend;			// renderSystem backend time
double			time_gameFrameMs;		// DUDE: precise game logic time (com_speeds)

int				com_frameTime;			// time (since start) for the current frame in milliseconds
int				com_frameNumber;		// variable frame number
volatile int	com_ticNumber;			// 60 hz tics
int				com_editors;			// currently opened editor(s)
bool			com_editorActive;		//  true if an editor has focus

bool			com_debuggerSupported;	// only set to true when the updateDebugger function is set. see GetAdditionalFunction()

#ifdef _WIN32
HWND			com_hwndMsg = NULL;
bool			com_outputMsg = false;
unsigned int	com_msgID = -1;
#endif

#ifdef __DOOM_DLL__
idGame *		game = NULL;
idGameEdit *	gameEdit = NULL;
#endif

// writes si_version to the config file - in a kinda obfuscated way
//#define ID_WRITE_VERSION

class idCommonLocal : public idCommon {
public:
								idCommonLocal( void );

	virtual void				Init( int argc, char **argv );
	virtual void				Shutdown( void );
	virtual void				Quit( void );
	virtual bool				IsInitialized( void ) const;
	virtual void				Frame( void );
	virtual void				GUIFrame( bool execCmd, bool network );
	virtual void				Async( void );
	virtual void				StartupVariable( const char *match, bool once );
	virtual void				InitTool( const toolFlag_t tool, const idDict *dict );
	virtual void				ActivateTool( bool active );
	virtual void				WriteConfigToFile( const char *filename );
	virtual void				WriteFlaggedCVarsToFile( const char *filename, int flags, const char *setCmd );
	virtual void				BeginRedirect( char *buffer, int buffersize, void (*flush)( const char * ) );
	virtual void				EndRedirect( void );
	virtual void				SetRefreshOnPrint( bool set );
	virtual void				Printf( const char *fmt, ... ) id_attribute((format(printf,2,3)));
	virtual void				VPrintf( const char *fmt, va_list arg );
	virtual void				DPrintf( const char *fmt, ... ) id_attribute((format(printf,2,3)));
	virtual void				Warning( const char *fmt, ... ) id_attribute((format(printf,2,3)));
	virtual void				DWarning( const char *fmt, ...) id_attribute((format(printf,2,3)));
	virtual void				PrintWarnings( void );
	virtual void				ClearWarnings( const char *reason );
	virtual void				Error( const char *fmt, ... ) id_attribute((format(printf,2,3)));
	virtual void				FatalError( const char *fmt, ... ) id_attribute((format(printf,2,3)));
	virtual const idLangDict *	GetLanguageDict( void );

	virtual const char *		KeysFromBinding( const char *bind );
	virtual const char *		BindingFromKey( const char *key );

	virtual int					ButtonState( int key );
	virtual int					KeyState( int key );

	// DG: hack to allow adding callbacks and exporting additional functions without breaking the game ABI
	//     see Common.h for longer explanation...

	// returns true if setting the callback was successful, else false
	// When a game DLL is unloaded the callbacks are automatically removed from the Engine
	// so you usually don't have to worry about that; but you can call this with cb = NULL
	// and userArg = NULL to remove a callback manually (e.g. if userArg refers to an object you deleted)
	virtual bool				SetCallback(idCommon::CallbackType cbt, idCommon::FunctionPointer cb, void* userArg);

	// returns true if that function is available in this version of DUDE
	// *out_fnptr will be the function (you'll have to cast it probably)
	// *out_userArg will be an argument you have to pass to the function, if appropriate (else NULL)
	// NOTE: this doesn't do anything yet, but allows to add ugly mod-specific hacks without breaking the Game interface
	virtual bool				GetAdditionalFunction(idCommon::FunctionType ft, idCommon::FunctionPointer* out_fnptr, void** out_userArg);

	virtual float				GetTicInterpolation( void );
	virtual void				GetPendingViewAngleDelta( float &yaw, float &pitch );

	// DG end

	// Quake 4 game library (idCommon's appended entries)
	virtual int					GetUserCmdHz( void ) const { return USERCMD_HZ; }
	virtual int					GetUserCmdMSec( void ) const { return USERCMD_MSEC; }
	virtual bool				DoingDeclValidation( void ) { return false; }
	virtual int					GetRModeForMachineSpec( int machineSpec ) const;
	virtual void				SetDesiredMachineSpec( int machineSpec );
	virtual void				RunAlwaysThinkGUIs( int time );
	virtual void				LoadToolsDLL( void ) {}
	virtual void				ModViewThink( void ) {}
	virtual void				FixupKeyTranslations( const char *src, char *dst, int dstSize );
	virtual void				MaterialKeyForBinding( const char *binding, char *keyMaterial, char *key, bool &isWide );
	virtual void				SetGameSensitivityFactor( float factor );

	void						InitGame( void );
	void						ShutdownGame( bool reloading );

	// localization
	void						InitLanguageDict( void );
	void						AddEngineStringFallbacks( void );	// DUDE
	idStr						InstalledLanguages( const idStrList &langList );	// DUDE
	void						LocalizeGui( const char *fileName, idLangDict &langDict );
	void						LocalizeMapData( const char *fileName, idLangDict &langDict );
	void						LocalizeSpecificMapData( const char *fileName, idLangDict &langDict, const idLangDict &replaceArgs );

	void						SetMachineSpec( void );

private:
	void						InitCommands( void );
	void						InitRenderSystem( void );
	void						InitSIMD( void );
	bool						AddStartupCommands( void );
	void						ParseCommandLine( int argc, char **argv );
	void						ClearCommandLine( void );
	bool						SafeMode( void );
	void						CheckToolMode( void );
	void						CheckConfigSchema( void );
	void						WriteConfiguration( void );
	void						DumpWarnings( void );
	void						LoadGameDLL( void );
	void						LoadGameDLLbyName( const char *dll, const char *gamedir, idStr& s );
	void						UnloadGameDLL( void );
	void						PrintLoadingMessage( const char *msg );
	void						FilterLangList( idStrList* list, idStr lang );

	bool						com_fullyInitialized;
	bool						com_refreshOnPrint;		// update the screen every print for dmap
	int							com_errorEntered;		// 0, ERP_DROP, etc

	char						errorMessage[MAX_PRINT_MSG_SIZE];

	char *						rd_buffer;
	int							rd_buffersize;
	void						(*rd_flush)( const char *buffer );

	idStr						warningCaption;
	idStrList					warningList;
	idStrList					errorList;

	uintptr_t					gameDLL;
	bool						gameIsQuake4;		// DUDE: game / gameEdit are the Quake 4 library's adapters
	bool						gameIsPrey;			// DUDE: game / gameEdit are the Prey library's adapters

	idLangDict					languageDict;

#ifdef ID_WRITE_VERSION
	idCompressor *				config_compressor;
#endif

	static int					AsyncThread(void* arg);
	xthreadInfo					asyncThread;
	volatile bool				runAsyncThread;
};

idCommonLocal	commonLocal;
idCommon *		common = &commonLocal;

static double nextTicTime = 0.0;

// com_interpolate: the wall-clock time (Sys_MillisecondsPrecise) Com_UpdateFrameTime last latched the
// tic schedule at, i.e. the instant the current frame decided which game tics are due. The frame's
// sub-tic interpolation alpha is measured at this same instant (GetTicInterpolation), not when the
// game draws: a frame that runs a tic draws later by that tic's CPU time, so reading the clock there
// biased its alpha late by it and the alpha jittered between frames that run a tic and frames that
// don't. 0.0 = not latched yet.
static double ticScheduleTime = 0.0;

// DG: updates the tic number based on the (real) time expired since it has last been updated
static void Com_UpdateTicNumberAt( double now ) {
	double timeDiff = now - nextTicTime + 0.1; // 0.1 ms tolerance in case we're just a little early
	if ( timeDiff >= 0.0) {
		if ( nextTicTime == 0.0 ) {
			nextTicTime = now + com_preciseFrameLengthMS;
			com_ticNumber = 1;
		} else {
			// usually numTics should be 1, except if timeDiff > one tic (skipped a frame?)
			// DUDE: `1 + timediff / com_preciseFrameLengthMS` (dhewm3 hardcoded its 60 Hz form,
			// 1 + timediff * 0.06; the tic length is com_classicTics' 16 msec or 1000/60)
			int numTics = 1 + (int)( timeDiff / com_preciseFrameLengthMS );
			com_ticNumber += numTics;

			// the number of msec per tic can be varied with the timescale cvar
			float timescale = com_timescale.GetFloat();
			if ( timescale == 1.0f ) {
				nextTicTime += numTics * com_preciseFrameLengthMS;
			} else {
				nextTicTime += numTics * com_preciseFrameLengthMS / timescale;
			}
		}
	}
}

void Com_UpdateTicNumber() {
	D3P_CPUSampleFn();
	Com_UpdateTicNumberAt( Sys_MillisecondsPrecise() );
}

// DG: updates com_frameTime based on the current tic number (which is also updated if necessary)
//     and com_preciseFrameLengthMS
void Com_UpdateFrameTime() {
	static int lastTicNum = 0;

	D3P_CPUSampleFn();
	// one timestamp for both the tic schedule and this frame's interpolation alpha (ticScheduleTime)
	const double now = Sys_MillisecondsPrecise();
	Com_UpdateTicNumberAt( now );
	ticScheduleTime = now;

	int ticNum = com_ticNumber;
	int ticDiff = ticNum - lastTicNum;

	com_preciseFrameTimeMS += ticDiff * com_preciseFrameLengthMS;
	com_frameTime = idMath::Rint( com_preciseFrameTimeMS );

	lastTicNum = ticNum;
}

// DG: waits until com_ticNumber should be increased and then calls Com_UpdateFrameTime() to make that happen
void Com_WaitForNextTicStart() {
	D3P_CPUSampleFn();
	if ( nextTicTime != 0.0 ) {
		Sys_SleepUntilPrecise( nextTicTime );
	}
	Com_UpdateFrameTime();
}

// DUDE: com_classicTics - sets the wall-clock tic length. Takes effect from the next tic: the one
// already scheduled (nextTicTime) keeps its time, so the tic clock never jumps.
static void Com_SetGameTicRate( bool classic ) {
	com_classicTicsActive = classic;
	com_preciseFrameLengthMS = classic ? (double)USERCMD_MSEC : 1000.0 / USERCMD_HZ;
}

/*
==================
Com_LatchGameTicRate

DUDE: com_classicTics. Picks the game tic for the map being loaded: idSessionLocal::ExecuteMapChange
calls this before the game initializes the map, and the game reads the same answer through
FT_GameTicMSec. wantClassic is com_classicTics, or the tic a command demo was recorded at.
Doom 3's original 62.5 Hz runs only for a game library that asked for FT_GameTicMSec (a dhewm3
library adds 16/17/17 msec per tic whatever the engine does, so it would run 4% fast), never for
Quake 4 (its game code is built around 60 Hz) and never in multiplayer (servers, clients and
their demos all assume 60 Hz). Returns whether the map runs at 62.5 Hz.
==================
*/
bool Com_LatchGameTicRate( bool wantClassic, bool multiplayer ) {
	const char *why = NULL;
	idStr titleWhy;
	if ( wantClassic ) {
		if ( GameTitle::Get().title != GAME_TITLE_DOOM3 ) {
			// Quake 4's and Prey's game code are built around 60 Hz (Prey SDK USERCMD_HZ)
			titleWhy = va( "%s runs at 60 Hz", GameTitle::Get().displayName );
			why = titleWhy.c_str();
		} else if ( multiplayer ) {
			why = "multiplayer runs at 60 Hz";
		} else if ( !com_gameTicRateAware ) {
			why = "this game library doesn't support it (a dhewm3 mod library would run 4% fast)";
		}
	}
	const bool classic = wantClassic && why == NULL;
	Com_SetGameTicRate( classic );
	if ( classic ) {
		common->Printf( "com_classicTics: game tic at Doom 3's original 62.5 Hz (16 msec)\n" );
	} else if ( wantClassic ) {
		common->Printf( "com_classicTics: game tic stays at 60 Hz - %s\n", why );
	}
	return classic;
}

// DUDE: com_classicTics - back to 60 Hz when no map runs (menus, render demos, a game library change)
void Com_ResetGameTicRate() {
	Com_SetGameTicRate( false );
}

// DUDE: FT_GameTicMSec (see Common.h): 16 while the map runs Doom 3's original tic, else 0
static int gameTicMSec( void ) {
	return com_classicTicsActive ? USERCMD_MSEC : 0;
}

// DG: sub-tic interpolation fraction, see idCommon::GetTicInterpolation().
//     nextTicTime is the wall-clock time (Sys_MillisecondsPrecise) at which the next tic
//     starts, so the current tic started one (timescaled) tic-length earlier. The fraction
//     of that interval already elapsed is the interpolation alpha between the previous and
//     current game state.
float idCommonLocal::GetTicInterpolation( void ) {
	if ( nextTicTime == 0.0 ) {
		// no tics have run yet
		return 0.0f;
	}

	// wall-clock length of one tic, accounting for timescale (see Com_UpdateTicNumber)
	double ticLen = com_preciseFrameLengthMS;
	float timescale = com_timescale.GetFloat();
	if ( timescale > 0.0f && timescale != 1.0f ) {
		ticLen /= timescale;
	}
	if ( ticLen <= 0.0 ) {
		return 0.0f;
	}

	// measured when this frame latched its tic schedule (ticScheduleTime), so the alpha isn't
	// skewed by however long the tics this frame ran took
	const double now = ( ticScheduleTime != 0.0 ) ? ticScheduleTime : Sys_MillisecondsPrecise();
	double frac = 1.0 - ( nextTicTime - now ) / ticLen;

	// clamp to [0,1]: below 0 can happen right after a tic boundary due to timing jitter,
	// above 1 means we're rendering slower than the sim runs (never extrapolate past the
	// current state, just hold it)
	if ( frac < 0.0 ) {
		frac = 0.0;
	} else if ( frac > 1.0 ) {
		frac = 1.0;
	}
	return (float)frac;
}

// Low-latency aim (com_interpolate + com_interpolateAim): forwards to the usercmd generator, which
// owns the mouse buffer and the look scale/invert cvars. Reading the buffer here is non-consuming
// (only the game tic clears it), so this just previews the not-yet-simulated mouse motion.
void idCommonLocal::GetPendingViewAngleDelta( float &yaw, float &pitch ) {
	yaw = 0.0f;
	pitch = 0.0f;
	if ( usercmdGen != NULL ) {
		usercmdGen->GetPendingViewAngleDelta( yaw, pitch );
	}
}

/*
==================
idCommonLocal::GetRModeForMachineSpec, SetDesiredMachineSpec

Quake 4's multiplayer menu: the resolution a machine spec preset picks (Com_SetMachineSpec's),
and taking the spec the player chose.
==================
*/
int idCommonLocal::GetRModeForMachineSpec( int machineSpec ) const {
	switch ( machineSpec ) {
		case 3:	return 5;		// ultra
		case 2:	return 4;		// high
		default:	return 3;		// medium, low
	}
}

void idCommonLocal::SetDesiredMachineSpec( int machineSpec ) {
	com_machineSpec.SetInteger( machineSpec );
}

/*
==================
idCommonLocal::RunAlwaysThinkGUIs

Quake 4: GUIs whose windows are marked "alwaysThink" (WIN_ALWAYSTHINK) keep their timelines
running while not drawn. The flag is parsed; running those windows comes with the in-game GUI
work (docs/quake4-port.md 5.6, Q5.5) - until then they advance when drawn, as in Doom 3.
==================
*/
void idCommonLocal::RunAlwaysThinkGUIs( int time ) {
}

/*
==================
idCommonLocal::FixupKeyTranslations

Prey: its console's testtext command prints text through this. DUDE's GUIs resolve their own key
references, so the text comes back as it is.
==================
*/
void idCommonLocal::FixupKeyTranslations( const char *src, char *dst, int dstSize ) {
	if ( dst == NULL || dstSize <= 0 ) {
		return;
	}
	if ( src == NULL ) {
		src = "";
	}
	idStr::Copynz( dst, src, dstSize );
}

/*
==================
idCommonLocal::MaterialKeyForBinding

Prey's HUD tips ("press E to use"): a key picture from Prey's textures/interface/tips/ materials, and
the text the GUI prints on it, for a key bound to the binding. The rules follow openPREY's reading of
retail (its idCommonLocal::MaterialKeyForBinding): mouse buttons, the wheel, the arrows, enter,
backspace, tab, menu and shift have pictures of their own; any other key is the plain key picture with
its name printed on it, the wide one for Print Screen, Pause, Caps Lock, the Windows keys, Ctrl, Alt,
Space, the keypad and any name longer than three characters; an unbound binding shows the wide picture
with Prey's "<empty>" (#str_07133) in lower case. DUDE's own, as retail had no controller: the key is
the first bound one of the device last used (a controller button when the last key pressed was one,
else a keyboard or mouse key), else the first of the other; a controller button shows the plain key
picture with its name without the "Pad " prefix (docs/prey-port.md 6.1).
==================
*/
static const int PREY_TIP_BUFFER = 256;		// what the game passes (hhGameLocal::GetTip)
static const char *PREY_TIP_DIR = "textures/interface/tips/";	// the key plates all live here

static int Com_PreyTipKey( const char *binding, bool controller ) {
	for ( int i = 0; i < K_LAST_KEY; i++ ) {
		const bool isController = i >= K_FIRST_JOY && i <= K_LAST_JOY;
		if ( isController != controller ) {
			continue;
		}
		const char *bound = idKeyInput::GetBinding( i );
		if ( bound != NULL && bound[0] != '\0' && idStr::Icmp( bound, binding ) == 0 ) {
			return i;
		}
	}
	return -1;
}

void idCommonLocal::MaterialKeyForBinding( const char *binding, char *keyMaterial, char *key, bool &isWide ) {
	// key name -> its own plate (leaf under PREY_TIP_DIR) and whether that plate is the wide one
	static const struct {
		const char *	keyName;		// idKeyInput's (unlocalized) name
		const char *	plate;			// leaf, joined to PREY_TIP_DIR below
		bool			wide;
	} pictures[] = {
		{ "mouse1",		"mouse1",		false },
		{ "mouse2",		"mouse2",		false },
		{ "mouse3",		"mouse3",		false },
		{ "mwheelup",	"mouseup",		false },
		{ "mwheeldown",	"mousedn",		false },
		{ "uparrow",	"uparrow",		false },
		{ "downarrow",	"downarrow",	false },
		{ "leftarrow",	"leftarrow",	false },
		{ "rightarrow",	"rightarrow",	false },
		{ "enter",		"enter",		true },
		{ "backspace",	"backspace",	true },
		{ "tab",		"tab",			true },
		{ "menu",		"menu",			false },
		{ "shift",		"shift",		true },
	};
	static const char *wideKeys[] = { "printscreen", "pause", "capslock", "lwin", "rwin", "ctrl", "alt", "space" };

	isWide = false;
	if ( keyMaterial == NULL || key == NULL ) {
		return;
	}
	keyMaterial[0] = '\0';
	key[0] = '\0';
	if ( binding == NULL || binding[0] == '\0' ) {
		return;
	}

	const bool controller = idKeyInput::LastKeyWasController();
	int keyNum = Com_PreyTipKey( binding, controller );
	if ( keyNum < 0 ) {
		keyNum = Com_PreyTipKey( binding, !controller );
	}
	if ( keyNum < 0 ) {
		idStr empty = languageDict.GetString( "#str_07133" );
		empty.ToLower();
		idStr::snPrintf( keyMaterial, PREY_TIP_BUFFER, "%skeywide", PREY_TIP_DIR );
		idStr::Copynz( key, empty, PREY_TIP_BUFFER );
		isWide = true;
		return;
	}

	idStr label = idKeyInput::KeyNumToString( keyNum, true );
	if ( keyNum >= K_FIRST_JOY && keyNum <= K_LAST_JOY ) {
		if ( !label.Icmpn( "Pad ", 4 ) ) {
			label = label.Right( label.Length() - 4 );
		}
		isWide = label.Length() > 3;
	} else {
		const char *name = idKeyInput::KeyNumToString( keyNum, false );
		for ( int i = 0; i < (int)( sizeof( pictures ) / sizeof( pictures[0] ) ); i++ ) {
			if ( !idStr::Icmp( name, pictures[i].keyName ) ) {
				idStr::snPrintf( keyMaterial, PREY_TIP_BUFFER, "%s%s", PREY_TIP_DIR, pictures[i].plate );
				isWide = pictures[i].wide;
				return;
			}
		}
		isWide = label.Length() > 3 || !idStr::Icmpn( name, "kp_", 3 );
		for ( int i = 0; i < (int)( sizeof( wideKeys ) / sizeof( wideKeys[0] ) ) && !isWide; i++ ) {
			isWide = !idStr::Icmp( name, wideKeys[i] );
		}
	}
	idStr::snPrintf( keyMaterial, PREY_TIP_BUFFER, "%s%s", PREY_TIP_DIR, isWide ? "keywide" : "key" );
	idStr::Copynz( key, label, PREY_TIP_BUFFER );
}

/*
==================
idCommonLocal::SetGameSensitivityFactor
==================
*/
void idCommonLocal::SetGameSensitivityFactor( float factor ) {
	if ( usercmdGen != NULL ) {
		usercmdGen->SetGameSensitivityFactor( factor );
	}
}

/*
==================
idCommonLocal::idCommonLocal
==================
*/
idCommonLocal::idCommonLocal( void ) {
	com_fullyInitialized = false;
	com_refreshOnPrint = false;
	com_errorEntered = 0;
	com_debuggerSupported = false;

	strcpy( errorMessage, "" );

	rd_buffer = NULL;
	rd_buffersize = 0;
	rd_flush = NULL;

	gameDLL = 0;
	gameIsQuake4 = false;
	gameIsPrey = false;

#ifdef ID_WRITE_VERSION
	config_compressor = NULL;
#endif

	memset( &asyncThread, 0, sizeof(asyncThread) );
	runAsyncThread = false;
}

/*
==================
idCommonLocal::BeginRedirect
==================
*/
void idCommonLocal::BeginRedirect( char *buffer, int buffersize, void (*flush)( const char *) ) {
	if ( !buffer || !buffersize || !flush ) {
		return;
	}
	rd_buffer = buffer;
	rd_buffersize = buffersize;
	rd_flush = flush;

	*rd_buffer = 0;
}

/*
==================
idCommonLocal::EndRedirect
==================
*/
void idCommonLocal::EndRedirect( void ) {
	if ( rd_flush && rd_buffer[ 0 ] ) {
		rd_flush( rd_buffer );
	}

	rd_buffer = NULL;
	rd_buffersize = 0;
	rd_flush = NULL;
}

#ifdef _WIN32

/*
==================
EnumWindowsProc
==================
*/
BOOL CALLBACK EnumWindowsProc( HWND hwnd, LPARAM lParam ) {
	char buff[1024];

	::GetWindowText( hwnd, buff, sizeof( buff ) );
	if ( idStr::Icmpn( buff, EDITOR_WINDOWTEXT, strlen( EDITOR_WINDOWTEXT ) ) == 0 ) {
		com_hwndMsg = hwnd;
		return FALSE;
	}
	return TRUE;
}

/*
==================
FindEditor
==================
*/
bool FindEditor( void ) {
	com_hwndMsg = NULL;
	EnumWindows( EnumWindowsProc, 0 );
	return !( com_hwndMsg == NULL );
}

#endif

/*
==================
idCommonLocal::SetRefreshOnPrint
==================
*/
void idCommonLocal::SetRefreshOnPrint( bool set ) {
	com_refreshOnPrint = set;
}

/*
==================
idCommonLocal::VPrintf

A raw string should NEVER be passed as fmt, because of "%f" type crashes.
==================
*/
// DUDE: parallel image load. Worker threads must never touch the console, the
// warning list, the screen refresh/pacifier, or the error longjmp (all main-thread /
// renderer state). While capture is enabled for a thread, common->Printf/Warning/
// Error just format their message and append it to a shared buffer; the main thread
// flushes it (in order-independent lumps) after the workers join. See r_parallelImageLoad.
static thread_local bool	com_threadCapture = false;
static std::mutex			com_captureMutex;
static idStr				com_captureBuffer;
static volatile bool		com_captureHadError = false;

void Com_BeginThreadCapture( void )		{ com_threadCapture = true; }
void Com_EndThreadCapture( void )		{ com_threadCapture = false; }
bool Com_ThreadCaptureActive( void )	{ return com_threadCapture; }
bool Com_ThreadCaptureHadError( void )	{ return com_captureHadError; }

static void Com_CaptureAppend( const char *msg ) {
	std::lock_guard<std::mutex> lk( com_captureMutex );
	com_captureBuffer += msg;
}

void Com_FlushThreadCapture( void ) {
	// main thread only, after the workers have joined
	std::lock_guard<std::mutex> lk( com_captureMutex );
	if ( com_captureBuffer.Length() ) {
		common->Printf( "%s", com_captureBuffer.c_str() );
		com_captureBuffer.Clear();
	}
	com_captureHadError = false;
}

bool Com_FlushThreadCaptureWarn( const char *warning ) {
	const bool hadErr = Com_ThreadCaptureHadError();
	Com_FlushThreadCapture();
	if ( hadErr ) {
		common->Warning( "%s", warning );
	}
	return hadErr;
}

void idCommonLocal::VPrintf( const char *fmt, va_list args ) {
	char		msg[MAX_PRINT_MSG_SIZE];
	int			timeLength;

	// if the cvar system is not initialized
	if ( !cvarSystem->IsInitialized() ) {
		return;
	}

	// optionally put a timestamp at the beginning of each print,
	// so we can see how long different init sections are taking
	if ( com_timestampPrints.GetInteger() ) {
		int	t = Sys_Milliseconds();
		if ( com_timestampPrints.GetInteger() == 1 ) {
			t /= 1000;
		}
		sprintf( msg, "[%i]", t );
		timeLength = strlen( msg );
	} else {
		timeLength = 0;
	}

	// don't overflow
	if ( idStr::vsnPrintf( msg+timeLength, MAX_PRINT_MSG_SIZE-timeLength-1, fmt, args ) < 0 ) {
		msg[sizeof(msg)-2] = '\n'; msg[sizeof(msg)-1] = '\0'; // avoid output garbling
		Sys_Printf( "idCommon::VPrintf: truncated to %zd characters\n", strlen(msg)-1 );
	}

	// DUDE: on a parallel-load worker thread, capture and bail before any console /
	// screen / Sys_Printf work (none of which is thread-safe).
	if ( com_threadCapture ) {
		Com_CaptureAppend( msg );
		return;
	}

	if ( rd_buffer ) {
		if ( (int)( strlen( msg ) + strlen( rd_buffer ) ) > ( rd_buffersize - 1 ) ) {
			rd_flush( rd_buffer );
			*rd_buffer = 0;
		}
		strcat( rd_buffer, msg );
		return;
	}

	// echo to console buffer
	console->Print( msg );

	// remove any color codes
	idStr::RemoveColors( msg );

	if ( com_enableDebuggerServer.GetBool( ) ) 	{
		// print to script debugger server
		if ( com_editors & EDITOR_DEBUGGER )
			DebuggerServerPrint( msg );
		else
			// only echo to dedicated console and early console when debugger is not running so no 
			// deadlocks occur if engine functions called from the debuggerthread trace stuff..
			Sys_Printf( "%s", msg );
	} else {
		Sys_Printf( "%s", msg );
	}
#if 0	// !@#
#if defined(_DEBUG) && defined(WIN32)
	if ( strlen( msg ) < 512 ) {
		TRACE( msg );
	}
#endif
#endif

	// don't trigger any updates if we are in the process of doing a fatal error
	if ( com_errorEntered != ERP_FATAL ) {
		// update the console if we are in a long-running command, like dmap
		if ( com_refreshOnPrint ) {
			session->UpdateScreen();
		}

		// let session redraw the animated loading screen if necessary
		session->PacifierUpdate();
	}

#ifdef _WIN32

	if ( com_outputMsg ) {
		if ( com_msgID == -1 ) {
			com_msgID = ::RegisterWindowMessage( DMAP_MSGID );
			if ( !FindEditor() ) {
				com_outputMsg = false;
			} else {
				Sys_ShowWindow( false );
			}
		}
		if ( com_hwndMsg ) {
			ATOM atom = ::GlobalAddAtom( msg );
			::PostMessage( com_hwndMsg, com_msgID, 0, static_cast<LPARAM>(atom) );
		}
	}

#endif
}

/*
==================
idCommonLocal::Printf

Both client and server can use this, and it will output to the appropriate place.

A raw string should NEVER be passed as fmt, because of "%f" type crashers.
==================
*/
void idCommonLocal::Printf( const char *fmt, ... ) {
	va_list argptr;
	va_start( argptr, fmt );
	VPrintf( fmt, argptr );
	va_end( argptr );
}

/*
==================
idCommonLocal::DPrintf

prints message that only shows up if the "developer" cvar is set
==================
*/
void idCommonLocal::DPrintf( const char *fmt, ... ) {
	va_list		argptr;
	char		msg[MAX_PRINT_MSG_SIZE];

	if ( !cvarSystem->IsInitialized() || !com_developer.GetBool() ) {
		return;			// don't confuse non-developers with techie stuff...
	}

	va_start( argptr, fmt );
	idStr::vsnPrintf( msg, sizeof(msg), fmt, argptr );
	va_end( argptr );
	msg[sizeof(msg)-1] = '\0';

	// never refresh the screen, which could cause reentrency problems
	bool temp = com_refreshOnPrint;
	com_refreshOnPrint = false;

	Printf( S_COLOR_RED"%s", msg );

	com_refreshOnPrint = temp;
}

/*
==================
idCommonLocal::DWarning

prints warning message in yellow that only shows up if the "developer" cvar is set
==================
*/
void idCommonLocal::DWarning( const char *fmt, ... ) {
	va_list		argptr;
	char		msg[MAX_PRINT_MSG_SIZE];

	if ( !com_developer.GetBool() ) {
		return;			// don't confuse non-developers with techie stuff...
	}

	va_start( argptr, fmt );
	idStr::vsnPrintf( msg, sizeof(msg), fmt, argptr );
	va_end( argptr );
	msg[sizeof(msg)-1] = '\0';

	// DUDE: mod-compat — tag warnings while a foreign mod is active so the
	// terminal attributes them to the offending mod ("-phobos-", etc.).
	const char *tag = ModCompat::WarningTag();
	if ( tag[0] ) {
		Printf( S_COLOR_YELLOW "WARNING: -%s- %s\n", tag, msg );
	} else {
		Printf( S_COLOR_YELLOW"WARNING: %s\n", msg );
	}
}

/*
==================
idCommonLocal::Warning

prints WARNING %s and adds the warning message to a queue to be printed later on
==================
*/
static std::atomic<int> comNumWarnings( 0 );		// DUDE: Com_NumWarnings (parallel-load workers warn too)

int Com_NumWarnings( void ) {
	return comNumWarnings.load();
}

void idCommonLocal::Warning( const char *fmt, ... ) {
	va_list		argptr;
	char		msg[MAX_PRINT_MSG_SIZE];

	comNumWarnings++;

	va_start( argptr, fmt );
	idStr::vsnPrintf( msg, sizeof(msg), fmt, argptr );
	va_end( argptr );
	msg[sizeof(msg)-1] = 0;

	// DUDE: mod-compat — tag warnings while a foreign mod is active so the
	// terminal attributes them to the offending mod ("-phobos-", etc.).
	const char *tag = ModCompat::WarningTag();
	if ( tag[0] ) {
		Printf( S_COLOR_YELLOW "WARNING: " S_COLOR_CYAN "-%s- " S_COLOR_RED "%s\n", tag, msg );
	} else {
		Printf( S_COLOR_YELLOW "WARNING: " S_COLOR_RED "%s\n", msg );
	}

	// DUDE: don't mutate the shared warning list from a parallel-load worker; the
	// text was already captured via Printf->VPrintf above.
	if ( !com_threadCapture && warningList.Num() < MAX_WARNING_LIST ) {
		warningList.AddUnique( msg );
	}
}

/*
==================
idCommonLocal::PrintWarnings
==================
*/
void idCommonLocal::PrintWarnings( void ) {
	int i;

	if ( !warningList.Num() ) {
		return;
	}

	warningList.Sort();

	Printf( "----- Warnings -----\n" );
	Printf( "during %s...\n", warningCaption.c_str() );

	for ( i = 0; i < warningList.Num(); i++ ) {
		Printf( S_COLOR_YELLOW "WARNING: " S_COLOR_RED "%s\n", warningList[i].c_str() );
	}
	if ( warningList.Num() ) {
		if ( warningList.Num() >= MAX_WARNING_LIST ) {
			Printf( "more than %d warnings\n", MAX_WARNING_LIST );
		} else {
			Printf( "%d warnings\n", warningList.Num() );
		}
	}
}

/*
==================
idCommonLocal::ClearWarnings
==================
*/
void idCommonLocal::ClearWarnings( const char *reason ) {
	warningCaption = reason;
	warningList.Clear();
}

/*
==================
idCommonLocal::DumpWarnings
==================
*/
void idCommonLocal::DumpWarnings( void ) {
	int			i;
	idFile		*warningFile;

	if ( !warningList.Num() ) {
		return;
	}

	warningFile = fileSystem->OpenFileWrite( "warnings.txt", "fs_savepath" );
	if ( warningFile ) {

		warningFile->Printf( "----- Warnings -----\n\n" );
		warningFile->Printf( "during %s...\n", warningCaption.c_str() );
		warningList.Sort();
		for ( i = 0; i < warningList.Num(); i++ ) {
			warningList[i].RemoveColors();
			warningFile->Printf( "WARNING: %s\n", warningList[i].c_str() );
		}
		if ( warningList.Num() >= MAX_WARNING_LIST ) {
			warningFile->Printf( "\nmore than %d warnings!\n", MAX_WARNING_LIST );
		} else {
			warningFile->Printf( "\n%d warnings.\n", warningList.Num() );
		}

		warningFile->Printf( "\n\n----- Errors -----\n\n" );
		errorList.Sort();
		for ( i = 0; i < errorList.Num(); i++ ) {
			errorList[i].RemoveColors();
			warningFile->Printf( "ERROR: %s", errorList[i].c_str() );
		}

		warningFile->ForceFlush();

		fileSystem->CloseFile( warningFile );

#if defined(_WIN32) && !defined(_DEBUG)
		idStr	osPath;
		osPath = fileSystem->RelativePathToOSPath( "warnings.txt", "fs_savepath" );
		WinExec( va( "Notepad.exe %s", osPath.c_str() ), SW_SHOW );
#endif
	}
}

/*
==================
idCommonLocal::Error
==================
*/
void idCommonLocal::Error( const char *fmt, ... ) {
	va_list		argptr;
	static int	lastErrorTime;
	static int	errorCount;
	int			currentTime;

	// DUDE: a parallel-load worker cannot take the error longjmp (it targets a
	// setjmp made on the main thread). Capture the message, flag it, and return so
	// the worker unwinds normally; the main thread inspects the flag after joining.
	if ( com_threadCapture ) {
		char msg[MAX_PRINT_MSG_SIZE];
		va_start( argptr, fmt );
		idStr::vsnPrintf( msg, sizeof(msg), fmt, argptr );
		va_end( argptr );
		msg[sizeof(msg)-1] = '\0';
		com_captureHadError = true;
		Com_CaptureAppend( "ERROR: " );
		Com_CaptureAppend( msg );
		Com_CaptureAppend( "\n" );
		return;
	}

	int code = ERP_DROP;

	// always turn this off after an error
	com_refreshOnPrint = false;

	// when we are running automated scripts, make sure we
	// know if anything failed
	if ( cvarSystem->GetCVarInteger( "fs_copyfiles" ) ) {
		code = ERP_FATAL;
	}

	// if we don't have GL running, make it a fatal error
	if ( !renderSystem->IsOpenGLRunning() ) {
		code = ERP_FATAL;
	}

	// if we got a recursive error, make it fatal
	if ( com_errorEntered ) {
		// if we are recursively erroring while exiting
		// from a fatal error, just kill the entire
		// process immediately, which will prevent a
		// full screen rendering window covering the
		// error dialog
		if ( com_errorEntered == ERP_FATAL ) {
			Sys_Quit();
		}
		code = ERP_FATAL;
	}

	// if we are getting a solid stream of ERP_DROP, do an ERP_FATAL
	currentTime = Sys_Milliseconds();
	if ( currentTime - lastErrorTime < 100 ) {
		if ( ++errorCount > 3 ) {
			code = ERP_FATAL;
		}
	} else {
		errorCount = 0;
	}
	lastErrorTime = currentTime;

	com_errorEntered = code;

	va_start (argptr,fmt);
	idStr::vsnPrintf( errorMessage, sizeof(errorMessage), fmt, argptr );
	va_end (argptr);
	errorMessage[sizeof(errorMessage)-1] = '\0';

	// copy the error message to the clip board
	Sys_SetClipboardData( errorMessage );

	// add the message to the error list
	errorList.AddUnique( errorMessage );

	// Dont shut down the session for gui editor or debugger
	if ( !( com_editors & ( EDITOR_GUI | EDITOR_DEBUGGER ) ) ) {
		session->Stop();
	}

	if ( code == ERP_DISCONNECT ) {
		com_errorEntered = 0;
		throw idException( errorMessage );
	// The gui editor doesnt want thing to com_error so it handles exceptions instead
	} else if( com_editors & ( EDITOR_GUI | EDITOR_DEBUGGER ) ) {
		com_errorEntered = 0;
		throw idException( errorMessage );
	} else if ( code == ERP_DROP ) {
		Printf( "********************\nERROR: %s\n********************\n", errorMessage );
		com_errorEntered = 0;
		throw idException( errorMessage );
	} else {
		Printf( "********************\nERROR: %s\n********************\n", errorMessage );
	}

	if ( cvarSystem->GetCVarBool( "r_fullscreen" ) ) {
		cmdSystem->BufferCommandText( CMD_EXEC_NOW, "vid_restart partial windowed\n" );
	}

	Shutdown();

	Sys_Error( "%s", errorMessage );
}

/*
==================
idCommonLocal::FatalError

Dump out of the game to a system dialog
==================
*/
void idCommonLocal::FatalError( const char *fmt, ... ) {
	va_list		argptr;

	// DUDE: never longjmp / Sys_Quit from a parallel-load worker; capture and flag
	// so the main thread can raise the real fatal error after joining.
	if ( com_threadCapture ) {
		char msg[MAX_PRINT_MSG_SIZE];
		va_start( argptr, fmt );
		idStr::vsnPrintf( msg, sizeof(msg), fmt, argptr );
		va_end( argptr );
		msg[sizeof(msg)-1] = '\0';
		com_captureHadError = true;
		Com_CaptureAppend( "FATAL: " );
		Com_CaptureAppend( msg );
		Com_CaptureAppend( "\n" );
		return;
	}

	// if we got a recursive error, make it fatal
	if ( com_errorEntered ) {
		// if we are recursively erroring while exiting
		// from a fatal error, just kill the entire
		// process immediately, which will prevent a
		// full screen rendering window covering the
		// error dialog

		Sys_Printf( "FATAL: recursed fatal error:\n%s\n", errorMessage );

		va_start( argptr, fmt );
		idStr::vsnPrintf( errorMessage, sizeof(errorMessage), fmt, argptr );
		va_end( argptr );
		errorMessage[sizeof(errorMessage)-1] = '\0';

		Sys_Printf( "%s\n", errorMessage );

		// write the console to a log file?
		Sys_Quit();
	}
	com_errorEntered = ERP_FATAL;

	va_start( argptr, fmt );
	idStr::vsnPrintf( errorMessage, sizeof(errorMessage), fmt, argptr );
	va_end( argptr );
	errorMessage[sizeof(errorMessage)-1] = '\0';

	if ( cvarSystem->GetCVarBool( "r_fullscreen" ) ) {
		cmdSystem->BufferCommandText( CMD_EXEC_NOW, "vid_restart partial windowed\n" );
	}

	Sys_Printf( "shutting down: %s\n", errorMessage );

	Shutdown();

	Sys_Error( "%s", errorMessage );
}

/*
==================
idCommonLocal::Quit
==================
*/
void idCommonLocal::Quit( void ) {

#ifdef ID_ALLOW_TOOLS
	if ( com_editors & EDITOR_RADIANT ) {
		RadiantInit();
		return;
	}
#endif

	// don't try to shutdown if we are in a recursive error
	if ( !com_errorEntered ) {
		Shutdown();
	}

	Sys_Quit();
}


/*
============================================================================

COMMAND LINE FUNCTIONS

+ characters separate the commandLine string into multiple console
command lines.

All of these are valid:

doom +set test blah +map test
doom set test blah+map test
doom set test blah + map test

============================================================================
*/

#define		MAX_CONSOLE_LINES	32
int			com_numConsoleLines;
idCmdArgs	com_consoleLines[MAX_CONSOLE_LINES];
static int	com_droppedConsoleLines;	// DUDE: "+" commands past MAX_CONSOLE_LINES, warned about in Init

/*
==================
idCommonLocal::ParseCommandLine
==================
*/
void idCommonLocal::ParseCommandLine( int argc, char **argv ) {
	int i;

	com_numConsoleLines = 0;
	// DUDE: id wrote a "+" command past MAX_CONSOLE_LINES beyond com_consoleLines (a command line of 88 "+"
	// commands overwrote the console's cvars: a crash in RegisterStaticVars). Those commands and their
	// arguments are dropped now, with a warning once the console prints (Init).
	com_droppedConsoleLines = 0;
	bool dropping = false;
	// API says no program path
	for ( i = 0; i < argc; i++ ) {
		if ( argv[ i ][ 0 ] == '+' ) {
			dropping = ( com_numConsoleLines == MAX_CONSOLE_LINES );
			if ( dropping ) {
				com_droppedConsoleLines++;
				continue;
			}
			com_numConsoleLines++;
			com_consoleLines[ com_numConsoleLines-1 ].AppendArg( argv[ i ] + 1 );
		} else {
			if ( dropping ) {
				continue;
			}
			if ( !com_numConsoleLines ) {
				com_numConsoleLines++;
			}
			com_consoleLines[ com_numConsoleLines-1 ].AppendArg( argv[ i ] );
		}
	}
}

/*
==================
idCommonLocal::ClearCommandLine
==================
*/
void idCommonLocal::ClearCommandLine( void ) {
	com_numConsoleLines = 0;
}

/*
==================
idCommonLocal::SafeMode

Check for "safe" on the command line, which will
skip loading of config file (DoomConfig.cfg)
==================
*/
bool idCommonLocal::SafeMode( void ) {
	int			i;

	for ( i = 0 ; i < com_numConsoleLines ; i++ ) {
		if ( !idStr::Icmp( com_consoleLines[ i ].Argv(0), "safe" )
			|| !idStr::Icmp( com_consoleLines[ i ].Argv(0), "cvar_restart" ) ) {
			com_consoleLines[ i ].Clear();
			return true;
		}
	}
	return false;
}

/*
==================
idCommonLocal::CheckToolMode

Check for "renderbump", "dmap", or "editor" on the command line,
and force fullscreen off in those cases
==================
*/
void idCommonLocal::CheckToolMode( void ) {
	int			i;

	for ( i = 0 ; i < com_numConsoleLines ; i++ ) {
		if ( !idStr::Icmp( com_consoleLines[ i ].Argv(0), "guieditor" ) ) {
			com_editors |= EDITOR_GUI;
		}
		else if ( !idStr::Icmp( com_consoleLines[ i ].Argv(0), "debugger" ) ) {
			com_editors |= EDITOR_DEBUGGER;
		}
		else if ( !idStr::Icmp( com_consoleLines[ i ].Argv(0), "editor" ) ) {
			com_editors |= EDITOR_RADIANT;
		}
		// Nerve: Add support for the material editor
		else if ( !idStr::Icmp( com_consoleLines[ i ].Argv(0), "materialEditor" ) ) {
			com_editors |= EDITOR_MATERIAL;
		}

		if ( !idStr::Icmp( com_consoleLines[ i ].Argv(0), "renderbump" )
			|| !idStr::Icmp( com_consoleLines[ i ].Argv(0), "editor" )
			|| !idStr::Icmp( com_consoleLines[ i ].Argv(0), "guieditor" )
			|| !idStr::Icmp( com_consoleLines[ i ].Argv(0), "debugger" )
			|| !idStr::Icmp( com_consoleLines[ i ].Argv(0), "dmap" )
			|| !idStr::Icmp( com_consoleLines[ i ].Argv(0), "materialEditor" )
			) {
			cvarSystem->SetCVarBool( "r_fullscreen", false );
			return;
		}
	}
}

/*
==================
idCommonLocal::StartupVariable

Searches for command line parameters that are set commands.
If match is not NULL, only that cvar will be looked for.
That is necessary because cddir and basedir need to be set
before the filesystem is started, but all other sets should
be after execing the config and default.
==================
*/
void idCommonLocal::StartupVariable( const char *match, bool once ) {
	int			i;
	const char *s;

	i = 0;
	while (	i < com_numConsoleLines ) {
		if ( strcmp( com_consoleLines[ i ].Argv( 0 ), "set" ) ) {
			i++;
			continue;
		}

		s = com_consoleLines[ i ].Argv(1);

		if ( !match || !idStr::Icmp( s, match ) ) {
			cvarSystem->SetCVarString( s, com_consoleLines[ i ].Argv( 2 ) );
			if ( once ) {
				// kill the line
				int j = i + 1;
				while ( j < com_numConsoleLines ) {
					com_consoleLines[ j - 1 ] = com_consoleLines[ j ];
					j++;
				}
				com_numConsoleLines--;
				continue;
			}
		}
		i++;
	}
}

/*
==================
idCommonLocal::AddStartupCommands

Adds command line parameters as script statements
Commands are separated by + signs

Returns true if any late commands were added, which
will keep the demoloop from immediately starting
==================
*/
bool idCommonLocal::AddStartupCommands( void ) {
	int		i;
	bool	added;

	added = false;
	// quote every token, so args with semicolons can work
	for ( i = 0; i < com_numConsoleLines; i++ ) {
		if ( !com_consoleLines[i].Argc() ) {
			continue;
		}

		// set commands won't override menu startup
		if ( idStr::Icmpn( com_consoleLines[i].Argv(0), "set", 3 ) ) {
			added = true;
		}
		// directly as tokenized so nothing gets screwed
		cmdSystem->BufferCommandArgs( CMD_EXEC_APPEND, com_consoleLines[i] );
	}

	return added;
}

/*
=================
idCommonLocal::InitTool
=================
*/
void idCommonLocal::InitTool( const toolFlag_t tool, const idDict *dict ) {
#ifdef ID_ALLOW_TOOLS
	if ( tool & EDITOR_SOUND ) {
		SoundEditorInit( dict );
	} else if ( tool & EDITOR_LIGHT ) {
		LightEditorInit( dict );
	} else if ( tool & EDITOR_PARTICLE ) {
		ParticleEditorInit( dict );
	} else if ( tool & EDITOR_AF ) {
		AFEditorInit( dict );
	}
#endif
}

/*
==================
idCommonLocal::ActivateTool

Activates or Deactivates a tool
==================
*/
void idCommonLocal::ActivateTool( bool active ) {
	com_editorActive = active;
}

/*
==================
idCommonLocal::WriteFlaggedCVarsToFile
==================
*/
void idCommonLocal::WriteFlaggedCVarsToFile( const char *filename, int flags, const char *setCmd ) {
	idFile *f;

	f = fileSystem->OpenFileWrite( filename, "fs_configpath" );
	if ( !f ) {
		Printf( "Couldn't write %s.\n", filename );
		return;
	}
	cvarSystem->WriteFlaggedVariables( flags, setCmd, f );
	fileSystem->CloseFile( f );
}

/*
==================
idCommonLocal::WriteConfigToFile
==================
*/
void idCommonLocal::WriteConfigToFile( const char *filename ) {
	idFile *f;
#ifdef ID_WRITE_VERSION
	ID_TIME_T t;
	char *curtime;
	idStr runtag;
	idFile_Memory compressed( "compressed" );
	idBase64 out;
#endif

	f = fileSystem->OpenFileWrite( filename, "fs_configpath" );
	if ( !f ) {
		Printf ("Couldn't write %s.\n", filename );
		return;
	}

#ifdef ID_WRITE_VERSION
	assert( config_compressor );
	t = time( NULL );
	curtime = ctime( &t );
	sprintf( runtag, "%s - %s", cvarSystem->GetCVarString( "si_version" ), curtime );
	config_compressor->Init( &compressed, true, 8 );
	config_compressor->Write( runtag.c_str(), runtag.Length() );
	config_compressor->FinishCompress( );
	out.Encode( (const byte *)compressed.GetDataPtr(), compressed.Length() );
	f->Printf( "// %s\n", out.c_str() );
#endif

	idKeyInput::WriteBindings( f );
	cvarSystem->WriteFlaggedVariables( CVAR_ARCHIVE, "seta", f );
	fileSystem->CloseFile( f );
}

// DUDE: a fresh install, or a config carried over from dhewm3 (whose binds live in dhewm.cfg,
// which DUDE never reads), has no gamepad bindings, so a pad did nothing in game - only Start
// opened the menu (issue #3). Once per install: if no gamepad button or stick is bound, load
// the default Xbox-style layout, the same cfg F10's "Reset Gamepad Bindings" applies.
static idCVar in_gamepadAutoBind( "in_gamepadAutoBind", "1", CVAR_BOOL | CVAR_ARCHIVE | CVAR_SYSTEM,
	"1 = at startup, load the default gamepad layout (gamepad.cfg / gamepad-d3xp.cfg) if no gamepad button is bound; turns itself off afterwards" );

// DUDE: Prey's Xbox-style gamepad layout, built in (a Prey run reads Prey's install, not DUDE's base/
// where gamepad.cfg lives). Retail Prey had no controller support; DUDE's layout, after Doom 3's:
// sticks move and look, triggers fire and alt-fire (the rifle's zoom), A jump, B crouch, X lighter,
// Y spirit walk, shoulders and D-pad left/right weapons (zoom in/out while zoomed), D-pad up crawler
// grenade, left stick click walk/run, right stick click centre view. NULL for other titles.
const char *Com_BuiltInGamepadBindings( void ) {
	if ( GameTitle::Get().title != GAME_TITLE_PREY ) {
		return NULL;
	}
	return
		"bind \"JOY_STICK1_UP\" \"_forward\"\n"
		"bind \"JOY_STICK1_DOWN\" \"_back\"\n"
		"bind \"JOY_STICK1_LEFT\" \"_moveLeft\"\n"
		"bind \"JOY_STICK1_RIGHT\" \"_moveRight\"\n"
		"bind \"JOY_STICK2_UP\" \"_lookUp\"\n"
		"bind \"JOY_STICK2_DOWN\" \"_lookDown\"\n"
		"bind \"JOY_STICK2_LEFT\" \"_left\"\n"
		"bind \"JOY_STICK2_RIGHT\" \"_right\"\n"
		"bind \"JOY_TRIGGER2\" \"_attack\"\n"
		"bind \"JOY_TRIGGER1\" \"_attackalt\"\n"
		"bind \"JOY_BTN_SOUTH\" \"_moveUp\"\n"
		"bind \"JOY_BTN_EAST\" \"_moveDown\"\n"
		"bind \"JOY_BTN_WEST\" \"_impulse16\"\n"
		"bind \"JOY_BTN_NORTH\" \"_impulse54\"\n"
		"bind \"JOY_BTN_LSHOULDER\" \"_impulse15\"\n"
		"bind \"JOY_BTN_RSHOULDER\" \"_impulse14\"\n"
		"bind \"JOY_DPAD_LEFT\" \"_impulse15\"\n"
		"bind \"JOY_DPAD_RIGHT\" \"_impulse14\"\n"
		"bind \"JOY_DPAD_UP\" \"_impulse25\"\n"
		"bind \"JOY_BTN_LSTICK\" \"_speed\"\n"
		"bind \"JOY_BTN_RSTICK\" \"_impulse18\"\n";
}

static void Com_AutoBindGamepad( void ) {
	const char *builtIn = Com_BuiltInGamepadBindings();
	if ( !in_gamepadAutoBind.GetBool() || ( GameTitle::Get().title != GAME_TITLE_DOOM3 && builtIn == NULL ) ) {
		return;		// Quake 4's impulses differ and no default layout ships for it
	}
	// Resurrection of Evil, the Lost Mission and mods built on them number their weapons differently
	const char *game = cvarSystem->GetCVarString( "fs_game" );
	const char *gameBase = cvarSystem->GetCVarString( "fs_game_base" );
	const bool d3xp = idStr::Icmp( game, "d3xp" ) == 0 || idStr::Icmp( game, "d3le" ) == 0
					  || idStr::Icmp( gameBase, "d3xp" ) == 0 || idStr::Icmp( gameBase, "d3le" ) == 0;
	const char *cfg = builtIn != NULL ? "Prey's built-in layout" : d3xp ? "gamepad-d3xp.cfg" : "gamepad.cfg";
	if ( builtIn == NULL && fileSystem->ReadFile( cfg, NULL, NULL ) <= 0 ) {
		return;
	}
	in_gamepadAutoBind.SetBool( false );
	for ( int k = K_FIRST_JOY; k <= K_LAST_JOY; k++ ) {
		const char *binding = idKeyInput::GetBinding( k );
		if ( k != K_JOY_BTN_START && binding != NULL && binding[0] != '\0' ) {
			return;		// the player has gamepad bindings already: leave them alone
		}
	}
	common->Printf( "No gamepad bindings: loading the default layout from %s\n", cfg );
	if ( builtIn != NULL ) {
		// one line at a time: CMD_EXEC_NOW runs its text as a single command line, so the whole
		// layout went to the first bind as its command
		idStr line;
		for ( const char *c = builtIn; *c != '\0'; c++ ) {
			if ( *c == '\n' ) {
				if ( line.Length() ) {
					cmdSystem->BufferCommandText( CMD_EXEC_NOW, line.c_str() );
				}
				line.Clear();
			} else {
				line += *c;
			}
		}
		if ( line.Length() ) {
			cmdSystem->BufferCommandText( CMD_EXEC_NOW, line.c_str() );
		}
	} else {
		cmdSystem->BufferCommandText( CMD_EXEC_NOW, va( "exec %s\n", cfg ) );
	}
}

// a config value still on a cvar's OLD default moves to the new one; a deliberate other value stays
// (the schema steps below retune defaults this way)
struct comOldDefault_t { const char *name; float oldDefault; };
static void Com_MoveOldDefaults( const comOldDefault_t *list, int num ) {
	for ( int i = 0; i < num; i++ ) {
		idCVar *cv = cvarSystem->Find( list[i].name );	// absent without the renderer
		if ( cv != NULL && cv->GetFloat() == list[i].oldDefault ) {
			cv->SetString( cv->GetResetString() );
		}
	}
}

// DUDE: per-title tuned HDR defaults (user, 2026-12-04). The eye-adaptation response and, for Prey, a
// touch of bloom suit each game's lighting; Prey's spirit-fire glow overlay is added in linear HDR
// space, so brighter scenes exposed its green halo more and a little bloom evens it out. The registered
// defaults are Quake 4's; Doom 3 (base, RoE, Lost Mission) and Prey move off them here. A cvar still on
// the registered default moves, a deliberate other value stays. Called on both schema paths, so a fresh
// config (which takes the full reset below) gets them too.
static void Com_ApplyTitleHdrDefaults( void ) {
	struct titleHdrDefault_t { const char *name; float registered, value; };
	static const titleHdrDefault_t preyHdr[] = {
		{ "r_hdrBloom",         0.1f,  0.2f   },
		{ "r_hdrAdaptBrighten", 1.22f, 1.5f   },
		{ "r_hdrAdaptDarken",   0.85f, 0.15f  },
		{ "r_hdrAdaptKey",      0.03f, 0.035f },
	};
	static const titleHdrDefault_t doom3Hdr[] = {
		{ "r_hdrAdaptBrighten", 1.22f, 1.35f  },
		{ "r_hdrAdaptDarken",   0.85f, 0.10f  },
		{ "r_hdrAdaptKey",      0.03f, 0.045f },
	};
	const titleHdrDefault_t *list = NULL;
	int num = 0;
	switch ( GameTitle::Get().title ) {
		case GAME_TITLE_PREY:  list = preyHdr;  num = (int)( sizeof( preyHdr )  / sizeof( preyHdr[0] ) );  break;
		case GAME_TITLE_DOOM3: list = doom3Hdr; num = (int)( sizeof( doom3Hdr ) / sizeof( doom3Hdr[0] ) ); break;
		default: return;		// Quake 4 keeps the registered defaults
	}
	for ( int i = 0; i < num; i++ ) {
		idCVar *cv = cvarSystem->Find( list[i].name );	// absent without the renderer
		if ( cv != NULL && cv->GetFloat() == list[i].registered ) {
			cv->SetFloat( list[i].value );
		}
	}
}

/*
===============
idCommonLocal::CheckConfigSchema

One-time reset of the graphics / enhancement settings when the saved config was written
against an older DUDE_CONFIG_SCHEMA. DUDE adds a lot of archived quality cvars (the preset
table, the RT tier, FSR2, GPU skinning, ...) and restructures them between releases; a value
left over from a previous schema can silently mis-drive the renderer (a preset index that no
longer exists, a tier cvar that moved). Rather than carry a migration shim per change, we
stamp the schema and reset the whole graphics group to defaults when it is out of date.

Preserved across the wipe: keybinds (handled by the bind system, not cvars), audio
(CVAR_SOUND), and the display/output cvars listed below (resolution, fullscreen, gamma,
vsync, MSAA, monitor choice) - these are not part of the enhancement schema and resetting
them would only confuse the user at launch. Everything else flagged CVAR_RENDERER, plus the
non-renderer preset selectors, goes back to its registered default.

From schema 3 on, a bump can instead be a TARGETED step: one retuned default moved, every
other setting kept. Every archived cvar is written to the config (default or not), so a changed
default never reaches an existing config by itself; a step moves the value only where it still
holds the previous default.

Runs after the config exec AND after the init-time ClearModifiedFlags, so the reset leaves the
CVAR_ARCHIVE modified flag set and WriteConfiguration persists the new schema + defaults on
shutdown (otherwise the stamp would never reach disk and the wipe would re-fire every launch).
===============
*/
// Dhewm3SettingsMenu.cpp: a raster tier's contact shadows (0 / 1, *steps), -1 for none (stub without ImGui)
extern int Com_DudePresetContactShadows( int tier, int *steps );
// Dhewm3SettingsMenu.cpp: whether a tier's RT overlay has RT contact shadows (0 / 1), -1 for none (stub without ImGui)
extern int Com_DudePresetRtContactShadows( int tier );
// Dhewm3SettingsMenu.cpp: a tier's RT skip-below-penumbra threshold where it blurs, -1 for none (stub without ImGui)
extern float Com_DudePresetBlurMinPenumbra( int tier );
// Dhewm3SettingsMenu.cpp: whether a tier + dude_rtx gets the weapon-light bounce (0 / 1), -1 for none (stub without ImGui)
extern int Com_DudePresetFlashBounce( int tier, int rtx );

void idCommonLocal::CheckConfigSchema( void ) {
	if ( dude_cfgSchema.GetInteger() >= DUDE_CONFIG_SCHEMA ) {
		return;		// settings already match the current schema
	}

	const int from = dude_cfgSchema.GetInteger();

	// 4 -> 5 (every path, a fresh config too): Quake 4 runs by default and the run button walks, as
	// the retail game did (its in_alwaysRun defaulted to 1 and worked in single player). DUDE's
	// in_alwaysRun defaults to 0 for Doom 3, so every Quake 4 config so far holds a 0 the player
	// never chose (no menu option, and no effect in single player until now): move it, once.
	if ( from < 5 && GameTitle::Get().runByDefault && !cvarSystem->GetCVarBool( "in_alwaysRun" ) ) {
		cvarSystem->SetCVarBool( "in_alwaysRun", true );
	}
	// 5 -> 6 (every path): the title's retail brightness - Quake 4 shipped r_brightness 1.2, DUDE's
	// registered default is Doom 3's 1, which every Quake 4 config so far holds. Move a config
	// still on 1, once; a deliberate other value stays. (The full reset below keeps r_brightness.)
	const float titleBrightness = GameTitle::Get().defaultBrightness;
	if ( from < 6 && titleBrightness != 1.0f && cvarSystem->GetCVarFloat( "r_brightness" ) == 1.0f ) {
		cvarSystem->SetCVarFloat( "r_brightness", titleBrightness );
	}

	if ( from >= 3 ) {
		// 14 -> 15: the weapon-light bounce (r_rtFlashBounce) is Nightmare + Path Tracing only (user, 2026-12-19; with or
		// without Ray Reconstruction): its registered default moved 1 -> 0 and the presets own it. A config on a preset gets
		// that tier's value once, so it keeps reading as that preset; a custom config still on the old default 1 moves to 0.
		if ( from < 15 ) {
			idCVar *flashBounce = cvarSystem->Find( "r_rtFlashBounce" );	// absent without the renderer
			const int tierBounce = Com_DudePresetFlashBounce( dude_preset.GetInteger(), dude_rtx.GetInteger() );
			if ( flashBounce != NULL ) {
				if ( tierBounce >= 0 ) {
					flashBounce->SetBool( tierBounce != 0 );
				} else if ( flashBounce->GetBool() ) {
					flashBounce->SetBool( false );
				}
			}
		}
		// 12 -> 13: textures are uploaded uncompressed by default for every title and preset, compression is an
		// opt-in (user, 2026-11-25). Every config so far holds the old default 1, or a 1 a preset / machine spec
		// wrote, which the player never chose: move both to 0, once. A 2 (BC7) only comes from the Graphics
		// settings, so it stays.
		if ( from < 13 ) {
			static const char * const compressionCvars[] = { "image_useCompression", "image_usePrecompressedTextures" };
			for ( int i = 0; i < 2; i++ ) {
				idCVar *cv = cvarSystem->Find( compressionCvars[i] );	// absent without the renderer
				if ( cv != NULL && cv->GetInteger() == 1 ) {
					cv->SetInteger( 0 );
				}
			}
		}
		// 11 -> 12: RT shadow blur retuned (user, 2026-11-22): intensity 1.0 -> 0.33, falloff curve 0.47 -> 0.75 - a config
		// still on an old default moves, a deliberate other value stays. The skip-below-penumbra threshold is the preset's
		// where the RT overlay blurs: Nightmare's moved 2 -> 3 px, so a config on that tier with its ray tracing applied and
		// still on 2 moves too (the registered default moved 2 -> 3 alongside, for configs off the presets).
		if ( from < 12 ) {
			static const comOldDefault_t rtBlurRetune2[] = {
				{ "r_rtShadowBlurIntensity", 1.0f }, { "r_rtShadowBlurCurve", 0.47f },
			};
			Com_MoveOldDefaults( rtBlurRetune2, (int)( sizeof( rtBlurRetune2 ) / sizeof( rtBlurRetune2[0] ) ) );
			const float tierPenumbra = Com_DudePresetBlurMinPenumbra( dude_preset.GetInteger() );
			idCVar *minPenumbra = cvarSystem->Find( "r_rtShadowBlurMinPenumbra" );
			if ( dude_rtx.GetInteger() > 0 && tierPenumbra == 3.0f && minPenumbra != NULL && minPenumbra->GetFloat() == 2.0f ) {
				minPenumbra->SetFloat( tierPenumbra );
			}
		}
		// 10 -> 11: screen-space contact shadows retuned with the between-steps hit and the new penumbra cone
		// (r_contactShadowSoftness, user, 2026-11-16): occluder thickness 25 -> 23. A config still on the old
		// default moves; a deliberate other value stays.
		if ( from < 11 ) {
			static const comOldDefault_t contactRetune2[] = {
				{ "r_contactShadowThickness", 25.0f },
			};
			Com_MoveOldDefaults( contactRetune2, (int)( sizeof( contactRetune2 ) / sizeof( contactRetune2[0] ) ) );
		}
		// 9 -> 10: RT shadow look retuned (user, 2026-11-10): blur intensity 0.13 -> 1.0, blur falloff curve 0.5 -> 0.47,
		// RT contact shadows strength 0.5 -> 0.4, ray length 4 -> 14, softness 15 -> 12. A config still on an old default
		// moves; a deliberate other value stays. (The skip-below-penumbra default moved 1.0 -> 2.0 too, but the presets
		// that blur set it themselves, so a config's value there is the preset's, not a default to move.)
		if ( from < 10 ) {
			static const comOldDefault_t rtRetune[] = {
				{ "r_rtShadowBlurIntensity", 0.13f }, { "r_rtShadowBlurCurve", 0.5f },
				{ "r_rtContactShadowStrength", 0.5f }, { "r_rtContactShadowLength", 4.0f }, { "r_rtContactShadowSoftness", 15.0f },
			};
			Com_MoveOldDefaults( rtRetune, (int)( sizeof( rtRetune ) / sizeof( rtRetune[0] ) ) );
		}
		// 8 -> 9: RT contact shadows (r_rtContactShadows) are part of the RT presets from High up. A config on such a
		// tier with its ray tracing applied (RT sun shadows live - every RT tier from Medium has them) gets them on,
		// once, so it keeps reading as that preset. A raster-only or non-RT config is left alone.
		if ( from < 9 && dude_preset.GetInteger() >= 0 && dude_rtx.GetInteger() > 0
		     && Com_DudePresetRtContactShadows( dude_preset.GetInteger() ) == 1 ) {
			idCVar *rtSun = cvarSystem->Find( "r_rtSunShadows" );
			idCVar *rtContact = cvarSystem->Find( "r_rtContactShadows" );
			if ( rtSun != NULL && rtContact != NULL && rtSun->GetBool() ) {
				rtContact->SetBool( true );
			}
		}
		// 7 -> 8: screen-space contact shadows retuned once the march stopped dotting (soft scores + quad
		// average, docs/contact-shadows.md): strength 0.8 -> 0.5, march length 12 -> 4, occluder thickness
		// 8 -> 25 - a config still on an old default moves, a deliberate other value stays. And the quality
		// presets now own them (off on Potato / Low, on from Medium up with 2 / 4 / 6 / 8 march steps): a
		// config on a preset gets that tier's values once, so it keeps reading as that preset.
		if ( from < 8 ) {
			static const comOldDefault_t contactRetune[] = {
				{ "r_contactShadowStrength", 0.8f }, { "r_contactShadowLength", 12.0f }, { "r_contactShadowThickness", 8.0f },
			};
			Com_MoveOldDefaults( contactRetune, (int)( sizeof( contactRetune ) / sizeof( contactRetune[0] ) ) );
			idCVar *onOff = cvarSystem->Find( "r_contactShadows" );
			idCVar *steps = cvarSystem->Find( "r_contactShadowSteps" );
			int tierSteps = 0;
			const int tierOn = Com_DudePresetContactShadows( dude_preset.GetInteger(), &tierSteps );
			if ( onOff != NULL && steps != NULL && tierOn >= 0 ) {
				onOff->SetBool( tierOn != 0 );
				steps->SetInteger( tierSteps );
			}
		}
		// 6 -> 7: r_decalLitHighlights (decals' painted-on highlights follow the light) arrives on by default
		// and off on Potato, the faithful floor. It is a new cvar, so every config gets the new default; one
		// already on the Potato preset gets the preset's value instead, so it keeps reading "Potato".
		if ( from < 7 && dude_preset.GetInteger() == 0 ) {
			idCVar *litHighlights = cvarSystem->Find( "r_decalLitHighlights" );	// absent without the renderer
			if ( litHighlights != NULL ) {
				litHighlights->SetBool( false );
			}
		}
		// 3 -> 4: 0.9.7 shipped r_rtReStirDIBoostHistory 4, ~1.9 ms per frame at Path Tracing for no visible gain once
		// the 2026-10-28 gradient shadow-edge fix had stopped the shadow smear (docs/rtx-sigma-shadows.md, M1). The
		// default is 2 again (0.9.6's); move a config still on the old default, keep a deliberate other value.
		if ( from < 4 ) {
			idCVar *boostHistory = cvarSystem->Find( "r_rtReStirDIBoostHistory" );	// absent without the renderer
			if ( boostHistory != NULL && boostHistory->GetFloat() == 4.0f ) {
				cvarSystem->SetCVarFloat( "r_rtReStirDIBoostHistory", 2.0f );
			}
		}
		Com_ApplyTitleHdrDefaults();			// 13 -> 14: per-title HDR defaults
		dude_cfgSchema.SetInteger( DUDE_CONFIG_SCHEMA );
		common->Printf( "DUDE: config schema %d -> %d - retuned defaults moved, other settings kept.\n", from, DUDE_CONFIG_SCHEMA );
		return;
	}

	// Display / output cvars are CVAR_RENDERER too but are NOT part of the enhancement
	// schema - snapshot them, reset the renderer group, then restore them. That includes the
	// renderer itself: r_graphicsAPI defaults to the legacy "opengl", and this runs before the
	// renderer starts, so a reset without it brought every Vulkan user up on legacy OpenGL.
	static const char * const keep[] = {
		"r_mode", "r_fullscreen", "r_fullscreenDesktop", "r_fullscreenDisplay", "r_fullscreenDisplayName",
		"r_customWidth", "r_customHeight", "r_swapInterval", "r_multiSamples",
		"r_gamma", "r_brightness", "r_gammaInShader",
		"r_graphicsAPI", "r_vkDevice", "r_vrr", "r_windowResizable",
	};
	const int keepCount = sizeof( keep ) / sizeof( keep[0] );
	idStr saved[ sizeof( keep ) / sizeof( keep[0] ) ];
	bool exists[ sizeof( keep ) / sizeof( keep[0] ) ];
	for ( int i = 0; i < keepCount; i++ ) {
		exists[i] = cvarSystem->Find( keep[i] ) != NULL;	// r_vkDevice: Vulkan builds only
		saved[i] = cvarSystem->GetCVarString( keep[i] );
	}

	// reset the whole graphics/enhancement group to defaults
	cvarSystem->ResetFlaggedVariables( CVAR_RENDERER );

	// restore the preserved display settings
	for ( int i = 0; i < keepCount; i++ ) {
		if ( exists[i] ) {
			cvarSystem->SetCVarString( keep[i], saved[i] );
		}
	}

	// preset selectors / interpolation live outside CVAR_RENDERER (CVAR_SYSTEM) - reset them too
	dude_preset.SetInteger( -1 );
	dude_rtx.SetInteger( 0 );
	com_interpolate.SetBool( false );

	Com_ApplyTitleHdrDefaults();			// 13 -> 14: per-title HDR defaults, after the reset put them back at the registered defaults
	dude_cfgSchema.SetInteger( DUDE_CONFIG_SCHEMA );

	common->Printf( "DUDE: config schema %d -> %d - graphics/enhancement settings reset to "
		"defaults (keybinds, audio, resolution, renderer and GPU kept).\n", from, DUDE_CONFIG_SCHEMA );
}

/*
===============
idCommonLocal::WriteConfiguration

Writes key bindings and archived cvars to config file if modified
===============
*/
void idCommonLocal::WriteConfiguration( void ) {
	D3P_ScopedCPUSample(WriteConfiguration);
	// if we are quiting without fully initializing, make sure
	// we don't write out anything
	if ( !com_fullyInitialized ) {
		return;
	}

	if ( !( cvarSystem->GetModifiedFlags() & CVAR_ARCHIVE ) ) {
		return;
	}
	cvarSystem->ClearModifiedFlags( CVAR_ARCHIVE );

	// disable printing out the "Writing to:" message
	bool developer = com_developer.GetBool();
	com_developer.SetBool( false );

	WriteConfigToFile( CONFIG_FILE );
	session->WriteCDKey( );

	// restore the developer cvar
	com_developer.SetBool( developer );
}

/*
===============
KeysFromBinding()
Returns the key bound to the command
===============
*/
const char* idCommonLocal::KeysFromBinding( const char *bind ) {
	return idKeyInput::KeysFromBinding( bind );
}

/*
===============
BindingFromKey()
Returns the binding bound to key
===============
*/
const char* idCommonLocal::BindingFromKey( const char *key ) {
	return idKeyInput::BindingFromKey( key );
}

/*
===============
ButtonState()
Returns the state of the button
===============
*/
int	idCommonLocal::ButtonState( int key ) {
	return usercmdGen->ButtonState(key);
}

/*
===============
ButtonState()
Returns the state of the key
===============
*/
int	idCommonLocal::KeyState( int key ) {
	return usercmdGen->KeyState(key);
}

//============================================================================

#ifdef ID_ALLOW_TOOLS
/*
==================
Com_Editor_f

  we can start the editor dynamically, but we won't ever get back
==================
*/
static void Com_Editor_f( const idCmdArgs &args ) {
	RadiantInit();
}

/*
=============
Com_ScriptDebugger_f
=============
*/
static void Com_ScriptDebugger_f( const idCmdArgs &args ) {
	// Make sure it wasnt on the command line
	if ( !( com_editors & EDITOR_DEBUGGER ) ) {
		
		//start debugger server if needed
		if ( !com_enableDebuggerServer.GetBool() )
			com_enableDebuggerServer.SetBool( true );

		//start debugger client.
		DebuggerClientLaunch();

	}
}

/*
=============
Com_EditGUIs_f
=============
*/
static void Com_EditGUIs_f( const idCmdArgs &args ) {
	GUIEditorInit();
}

/*
=============
Com_MaterialEditor_f
=============
*/
static void Com_MaterialEditor_f( const idCmdArgs &args ) {
	// Turn off sounds
	soundSystem->SetMute( true );
	MaterialEditorInit();
}
#endif // ID_ALLOW_TOOLS

/*
============
idCmdSystemLocal::PrintMemInfo_f

This prints out memory debugging data
============
*/
static void PrintMemInfo_f( const idCmdArgs &args ) {
	MemInfo_t mi;

	memset( &mi, 0, sizeof( mi ) );
	mi.filebase = session->GetCurrentMapName();

	renderSystem->PrintMemInfo( &mi );			// textures and models
	soundSystem->PrintMemInfo( &mi );			// sounds

	common->Printf( " Used image memory: %s bytes\n", idStr::FormatNumber( mi.imageAssetsTotal ).c_str() );
	mi.assetTotals += mi.imageAssetsTotal;

	common->Printf( " Used model memory: %s bytes\n", idStr::FormatNumber( mi.modelAssetsTotal ).c_str() );
	mi.assetTotals += mi.modelAssetsTotal;

	common->Printf( " Used sound memory: %s bytes\n", idStr::FormatNumber( mi.soundAssetsTotal ).c_str() );
	mi.assetTotals += mi.soundAssetsTotal;

	common->Printf( " Used asset memory: %s bytes\n", idStr::FormatNumber( mi.assetTotals ).c_str() );

	// write overview file
	idFile *f;

	f = fileSystem->OpenFileAppend( "maps/printmeminfo.txt" );
	if ( !f ) {
		return;
	}

	f->Printf( "total(%s ) image(%s ) model(%s ) sound(%s ): %s\n", idStr::FormatNumber( mi.assetTotals ).c_str(), idStr::FormatNumber( mi.imageAssetsTotal ).c_str(),
		idStr::FormatNumber( mi.modelAssetsTotal ).c_str(), idStr::FormatNumber( mi.soundAssetsTotal ).c_str(), mi.filebase.c_str() );

	fileSystem->CloseFile( f );
}

#ifdef ID_ALLOW_TOOLS
/*
==================
Com_EditLights_f
==================
*/
static void Com_EditLights_f( const idCmdArgs &args ) {
	LightEditorInit( NULL );
	cvarSystem->SetCVarInteger( "g_editEntityMode", 1 );
}

/*
==================
Com_EditSounds_f
==================
*/
static void Com_EditSounds_f( const idCmdArgs &args ) {
	SoundEditorInit( NULL );
	cvarSystem->SetCVarInteger( "g_editEntityMode", 2 );
}

/*
==================
Com_EditDecls_f
==================
*/
static void Com_EditDecls_f( const idCmdArgs &args ) {
	DeclBrowserInit( NULL );
}

/*
==================
Com_EditAFs_f
==================
*/
static void Com_EditAFs_f( const idCmdArgs &args ) {
	AFEditorInit( NULL );
}

/*
==================
Com_EditParticles_f
==================
*/
static void Com_EditParticles_f( const idCmdArgs &args ) {
	ParticleEditorInit( NULL );
}

/*
==================
Com_EditScripts_f
==================
*/
static void Com_EditScripts_f( const idCmdArgs &args ) {
	ScriptEditorInit( NULL );
}

/*
==================
Com_EditPDAs_f
==================
*/
static void Com_EditPDAs_f( const idCmdArgs &args ) {
	PDAEditorInit( NULL );
}
#endif // ID_ALLOW_TOOLS

/*
==================
Com_Error_f

Just throw a fatal error to test error shutdown procedures.
==================
*/
static void Com_Error_f( const idCmdArgs &args ) {
	if ( !com_developer.GetBool() ) {
		commonLocal.Printf( "error may only be used in developer mode\n" );
		return;
	}

	if ( args.Argc() > 1 ) {
		commonLocal.FatalError( "Testing fatal error" );
	} else {
		commonLocal.Error( "Testing drop error" );
	}
}

/*
==================
Com_Freeze_f

Just freeze in place for a given number of seconds to test error recovery.
==================
*/
static void Com_Freeze_f( const idCmdArgs &args ) {
	float	s;
	int		start, now;

	if ( args.Argc() != 2 ) {
		commonLocal.Printf( "freeze <seconds>\n" );
		return;
	}

	if ( !com_developer.GetBool() ) {
		commonLocal.Printf( "freeze may only be used in developer mode\n" );
		return;
	}

	s = atof( args.Argv(1) );

	start = eventLoop->Milliseconds();

	while ( 1 ) {
		now = eventLoop->Milliseconds();
		if ( ( now - start ) * 0.001f > s ) {
			break;
		}
	}
}

/*
=================
Com_Crash_f

A way to force a bus error for development reasons
=================
*/
static void Com_Crash_f( const idCmdArgs &args ) {
	if ( !com_developer.GetBool() ) {
		commonLocal.Printf( "crash may only be used in developer mode\n" );
		return;
	}

#ifdef __GNUC__
	__builtin_trap();
#else
	* ( int * ) 0 = 0x12345678;
#endif
}

/*
=================
Com_Quit_f
=================
*/
static void Com_Quit_f( const idCmdArgs &args ) {
	commonLocal.Quit();
}

/*
===============
Com_WriteConfig_f

Write the config file to a specific name
===============
*/
void Com_WriteConfig_f( const idCmdArgs &args ) {
	idStr	filename;

	if ( args.Argc() != 2 ) {
		commonLocal.Printf( "Usage: writeconfig <filename>\n" );
		return;
	}

	filename = args.Argv(1);
	filename.DefaultFileExtension( ".cfg" );
	commonLocal.Printf( "Writing %s.\n", filename.c_str() );
	commonLocal.WriteConfigToFile( filename );
}

/*
=================
Com_SetMachineSpecs_f
=================
*/
void Com_SetMachineSpec_f( const idCmdArgs &args ) {
	commonLocal.SetMachineSpec();
}

/*
=================
Com_ExecMachineSpecs_f
=================
*/
#ifdef MACOS_X
void OSX_GetVideoCard( int& outVendorId, int& outDeviceId );
bool OSX_GetCPUIdentification( int& cpuId, bool& oldArchitecture );
#endif
void Com_ExecMachineSpec_f( const idCmdArgs &args ) {
	// DG: add an optional "nores" argument for "don't change the resolution" (r_mode)
	bool nores = args.Argc() > 1 && idStr::Icmp( args.Argv(1), "nores" ) == 0;
	cvarSystem->SetCVarInteger( "r_useSoftParticles", 0, CVAR_ARCHIVE ); // DG: disable soft particles for all but ultra
	if ( com_machineSpec.GetInteger() == 3 ) { // ultra
		//cvarSystem->SetCVarInteger( "image_anisotropy", 1, CVAR_ARCHIVE ); DG: redundant, set again below
		cvarSystem->SetCVarInteger( "image_lodbias", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_forceDownSize", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_roundDown", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_preload", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useAllFormats", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecular", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBump", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecularLimit", 64, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBumpLimit", 256, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_usePrecompressedTextures", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downsize", 0			, CVAR_ARCHIVE );
		cvarSystem->SetCVarString( "image_filter", "GL_LINEAR_MIPMAP_LINEAR", CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_anisotropy", 8, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useCompression", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_ignoreHighQuality", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "s_maxSoundsPerShader", 0, CVAR_ARCHIVE );
		if ( !nores ) // DG: added optional "nores" argument
			cvarSystem->SetCVarInteger( "r_mode", 5, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useNormalCompression", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "r_multiSamples", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "r_useSoftParticles", 1, CVAR_ARCHIVE ); // DG: enable soft particles for ultra preset
	} else if ( com_machineSpec.GetInteger() == 2 ) { // high
		cvarSystem->SetCVarString( "image_filter", "GL_LINEAR_MIPMAP_LINEAR", CVAR_ARCHIVE );
		//cvarSystem->SetCVarInteger( "image_anisotropy", 1, CVAR_ARCHIVE ); DG: redundant, set again below
		cvarSystem->SetCVarInteger( "image_lodbias", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_forceDownSize", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_roundDown", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_preload", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useAllFormats", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecular", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBump", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecularLimit", 64, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBumpLimit", 256, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_usePrecompressedTextures", 0, CVAR_ARCHIVE );	// DUDE: compression is opt-in
		cvarSystem->SetCVarInteger( "image_downsize", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_anisotropy", 8, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useCompression", 0, CVAR_ARCHIVE );	// DUDE: compression is opt-in
		cvarSystem->SetCVarInteger( "image_ignoreHighQuality", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "s_maxSoundsPerShader", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useNormalCompression", 0, CVAR_ARCHIVE );
		if ( !nores ) // DG: added optional "nores" argument
			cvarSystem->SetCVarInteger( "r_mode", 4, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "r_multiSamples", 0, CVAR_ARCHIVE );
	} else if ( com_machineSpec.GetInteger() == 1 ) { // medium
		cvarSystem->SetCVarString( "image_filter", "GL_LINEAR_MIPMAP_LINEAR", CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_anisotropy", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_lodbias", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSize", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_forceDownSize", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_roundDown", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_preload", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useCompression", 0, CVAR_ARCHIVE );	// DUDE: compression is opt-in
		cvarSystem->SetCVarInteger( "image_useAllFormats", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_usePrecompressedTextures", 0, CVAR_ARCHIVE );	// DUDE: compression is opt-in
		cvarSystem->SetCVarInteger( "image_downSizeSpecular", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBump", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecularLimit", 64, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBumpLimit", 256, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useNormalCompression", 2, CVAR_ARCHIVE );
		if ( !nores ) // DG: added optional "nores" argument
			cvarSystem->SetCVarInteger( "r_mode", 3, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "r_multiSamples", 0, CVAR_ARCHIVE );
	} else { // low
		cvarSystem->SetCVarString( "image_filter", "GL_LINEAR_MIPMAP_LINEAR", CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_anisotropy", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_lodbias", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_roundDown", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_preload", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useAllFormats", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_usePrecompressedTextures", 0, CVAR_ARCHIVE );	// DUDE: compression is opt-in
		cvarSystem->SetCVarInteger( "image_downSize", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_anisotropy", 0, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useCompression", 0, CVAR_ARCHIVE );	// DUDE: compression is opt-in
		cvarSystem->SetCVarInteger( "image_ignoreHighQuality", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "s_maxSoundsPerShader", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecular", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBump", 1, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeSpecularLimit", 64, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_downSizeBumpLimit", 256, CVAR_ARCHIVE );
		if ( !nores ) // DG: added optional "nores" argument
			cvarSystem->SetCVarInteger( "r_mode", 3	, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "image_useNormalCompression", 2, CVAR_ARCHIVE );
		cvarSystem->SetCVarInteger( "r_multiSamples", 0, CVAR_ARCHIVE );
	}

	cvarSystem->SetCVarBool( "com_purgeAll", false, CVAR_ARCHIVE );
	cvarSystem->SetCVarBool( "r_forceLoadImages", false, CVAR_ARCHIVE );

	cvarSystem->SetCVarBool( "g_decals", true, CVAR_ARCHIVE );
	cvarSystem->SetCVarBool( "g_projectileLights", true, CVAR_ARCHIVE );
	cvarSystem->SetCVarBool( "g_doubleVision", true, CVAR_ARCHIVE );
	cvarSystem->SetCVarBool( "g_muzzleFlash", true, CVAR_ARCHIVE );

#if MACOS_X
	// On low settings, G4 systems & 64MB FX5200/NV34 Systems should default shadows off
	bool oldArch;
	int vendorId, deviceId, cpuId;
	OSX_GetVideoCard( vendorId, deviceId );
	OSX_GetCPUIdentification( cpuId, oldArch );
	bool isFX5200 = vendorId == 0x10DE && ( deviceId & 0x0FF0 ) == 0x0320;
	if ( oldArch && ( com_machineSpec.GetInteger() == 0 ) ) {
		cvarSystem->SetCVarBool( "r_shadows", false, CVAR_ARCHIVE );
	} else {
		cvarSystem->SetCVarBool( "r_shadows", true, CVAR_ARCHIVE );
	}
#endif
}

/*
=================
Com_ReloadEngine_f
=================
*/
void Com_ReloadEngine_f( const idCmdArgs &args ) {
	bool menu = false;

	if ( !commonLocal.IsInitialized() ) {
		return;
	}

	if ( args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "menu" ) == 0 ) {
		menu = true;
	}

	common->Printf( "============= ReloadEngine start =============\n" );
	if ( !menu ) {
		Sys_ShowConsole( 1, false );
	}
	commonLocal.ShutdownGame( true );
	commonLocal.InitGame();
	if ( !menu && !idAsyncNetwork::serverDedicated.GetBool() ) {
		Sys_ShowConsole( 0, false );
	}
	common->Printf( "============= ReloadEngine end ===============\n" );

	if ( !cmdSystem->PostReloadEngine() ) {
		if ( menu ) {
			session->StartMenu( );
		}
	}
}

/*
===============
idCommonLocal::GetLanguageDict
===============
*/
const idLangDict *idCommonLocal::GetLanguageDict( void ) {
	return &languageDict;
}

/*
===============
idCommonLocal::FilterLangList
===============
*/
void idCommonLocal::FilterLangList( idStrList* list, idStr lang ) {

	idStr temp;
	for( int i = 0; i < list->Num(); i++ ) {
		temp = (*list)[i];
		temp = temp.Right(temp.Length()-strlen("strings/"));
		temp = temp.Left(lang.Length());
		if(idStr::Icmp(temp, lang) != 0) {
			list->RemoveIndex(i);
			i--;
		}
	}
}

/*
===============
idCommonLocal::InstalledLanguages

DUDE: the languages the string tables are in, comma separated. A table belongs to the language
its name starts with, as FilterLangList matches them ("strings/englishctf.lang" is English); a
name no sys_lang language starts (a community translation) counts by its own name, without
trailing digits.
===============
*/
extern const char *sysLanguageNames[];

idStr idCommonLocal::InstalledLanguages( const idStrList &langList ) {
	idStrList names;
	for ( int i = 0; i < langList.Num(); i++ ) {
		idStr name = langList[i];
		name.StripPath();
		name.StripFileExtension();
		name.ToLower();
		bool known = false;
		for ( int l = 0; sysLanguageNames[l] != NULL; l++ ) {
			if ( name.Icmpn( sysLanguageNames[l], idStr::Length( sysLanguageNames[l] ) ) == 0 ) {
				names.AddUnique( sysLanguageNames[l] );
				known = true;
				break;
			}
		}
		if ( !known ) {
			int len = name.Length();
			while ( len > 0 && idStr::CharIsNumeric( name[len - 1] ) ) {
				len--;
			}
			name.CapLength( len );
			if ( name.Length() > 0 ) {
				names.AddUnique( name );
			}
		}
	}
	names.Sort();
	idStr out;
	for ( int i = 0; i < names.Num(); i++ ) {
		if ( i > 0 ) {
			out += ", ";
		}
		out += names[i];
	}
	return out.Length() > 0 ? out : idStr( "none" );
}

/*
===============
idCommonLocal::InitLanguageDict
===============
*/
void idCommonLocal::InitLanguageDict( void ) {
	idStr fileName;
	languageDict.Clear();

	//D3XP: Instead of just loading a single lang file for each language
	//we are going to load all files that begin with the language name
	//similar to the way pak files work. So you can place english001.lang
	//to add new strings to the english language dictionary
	idFileList*	langFiles;
	langFiles =  fileSystem->ListFilesTree( "strings", ".lang", true );

	idStrList langList = langFiles->GetList();

	StartupVariable( "sys_lang", false );	// let it be set on the command line - this is needed because this init happens very early
	idStr langName = cvarSystem->GetCVarString( "sys_lang" );

	//Loop through the list and filter
	idStrList currentLangList = langList;
	FilterLangList(&currentLangList, langName);

	if ( currentLangList.Num() == 0 ) {
		// reset cvar to default and try to load again
		const idStr wanted = langName;
		cmdSystem->BufferCommandText( CMD_EXEC_NOW, "reset sys_lang" );
		langName = cvarSystem->GetCVarString( "sys_lang" );
		currentLangList = langList;
		FilterLangList(&currentLangList, langName);
		// DUDE: say so - Doom 3 fell back silently
		Warning( "sys_lang '%s' is not installed - using '%s'%s (installed: %s)", wanted.c_str(), langName.c_str(),
			currentLangList.Num() == 0 ? ", which is not installed either" : "", InstalledLanguages( langList ).c_str() );
	}

	// DUDE: English first, as a base under the chosen language: a string a partial (community)
	// translation lacks then shows in English instead of as its "#str_" id. The chosen language's
	// tables load after it and win, idLangDict finding the newest entry of an id first; the
	// official tables are complete, so they read exactly as before.
	if ( langName.Icmp( "english" ) != 0 ) {
		idStrList englishList = langList;
		FilterLangList( &englishList, "english" );
		for ( int i = 0; i < englishList.Num(); i++ ) {
			languageDict.Load( englishList[i], false );
		}
	}

	for( int i = 0; i < currentLangList.Num(); i++ ) {
		//common->Printf("%s\n", currentLangList[i].c_str());
		languageDict.Load( currentLangList[i], false );
	}

	fileSystem->FreeFileList(langFiles);

	AddEngineStringFallbacks();

	Sys_InitScanTable();
}

/*
===============
idCommonLocal::AddEngineStringFallbacks

DUDE: the engine's own text - loading messages, message-box buttons, key names, the settings
menu's control names - is looked up by Doom 3's "#str_" ids in the game's string tables.
Quake 4's tables hold most of them renumbered (idLangDict::FindString), but not all, and a few
of the renumbered ones mean something else. Those get the English here: an id neither table
form has is added, and the misnumbered ones are added under Doom 3's id so they win over
Quake 4's. Doom 3's tables carry every id but the two RoE ones (base Doom 3 lacked them), so
nothing else changes there. tools/quake4/check_engine_strings.py checks this list against the
ids the engine uses and both titles' tables.
===============
*/
void idCommonLocal::AddEngineStringFallbacks( void ) {
	static const struct {
		const char *	id;
		const char *	text;
		bool			replaceOtherNumbering;	// Quake 4's renumbered string is a different message
	} fallbacks[] = {
		// loading messages, message boxes, network
		{ "#str_04344", "INITIALIZING EVENTS...", false },
		{ "#str_04345", "EXECUTING STARTUP COMMANDS...", false },
		{ "#str_04320", "Disconnected from server", false },
		{ "#str_04304", "The CD Key is printed on the game's packaging.", true },
		{ "#str_07195", "Expansion CD Key is invalid", false },
		{ "#str_07202", "Both;Game;Expansion", false },
		{ "#str_07232", "Cannot enable EAX: no suitable hardware found.", true },
		{ "#str_07233", "EAX is not available on this platform.", true },
		{ "#str_00100625", "A dedicated server is recommended for internet games with more than 4 players. Continue as a listen server?", false },
		{ "#str_00100626", "Poor Network Performance", false },
		// control names of the settings menu's bindings
		{ "#str_01416", "Weapons", false },
		{ "#str_02068", "Chat", false },
		{ "#str_02100", "Forward", false },
		{ "#str_02101", "Backpedal", false },
		{ "#str_02102", "Move Left", false },
		{ "#str_02103", "Move Right", false },
		{ "#str_02104", "Jump", false },
		{ "#str_02105", "Crouch", false },
		{ "#str_02106", "Turn Left", false },
		{ "#str_02107", "Turn Right", false },
		{ "#str_02108", "Strafe", false },
		{ "#str_02109", "Sprint", false },
		{ "#str_02112", "Attack", false },
		{ "#str_02113", "Prev. Weapon", false },
		{ "#str_02114", "Next Weapon", false },
		{ "#str_02115", "Reload", false },
		{ "#str_02116", "Look Up", false },
		{ "#str_02117", "Look Down", false },
		{ "#str_02119", "Center View", false },
		{ "#str_02120", "Zoom View", false },
		{ "#str_02122", "Team Chat", false },
		{ "#str_02125", "Spectate", false },
		{ "#str_02126", "Ready", false },
		{ "#str_02127", "Vote Yes", false },
		{ "#str_02128", "Vote No", false },
		{ "#str_02403", "Look", false },
		{ "#str_02404", "Move", false },
		{ "#str_02406", "Misc", false },
		{ "#str_04064", "Other", false },
		{ "#str_04066", "PDA / Score", false },
		{ "#str_04067", "Quick Save", false },
		{ "#str_04068", "Quick Load", false },
		{ "#str_04069", "Screenshot", false },
		{ "#str_04070", "Toggle team", false },
		{ "#str_04071", "Drop Weapon", false },
	};

	int added = 0;
	for ( int i = 0; i < (int)( sizeof( fallbacks ) / sizeof( fallbacks[0] ) ); i++ ) {
		// a misnumbered one counts as missing unless Doom 3's own id is there: added under
		// Doom 3's id, the exact lookup finds it before Quake 4's renumbered form
		if ( languageDict.FindString( fallbacks[i].id, fallbacks[i].replaceOtherNumbering ) == NULL ) {
			languageDict.AddKeyVal( fallbacks[i].id, fallbacks[i].text );
			added++;
		}
	}
	if ( added > 0 ) {
		Printf( "%d engine strings not in the string tables, using English\n", added );
	}
}

/*
===============
idCommonLocal::LocalizeSpecificMapData
===============
*/
void idCommonLocal::LocalizeSpecificMapData( const char *fileName, idLangDict &langDict, const idLangDict &replaceArgs ) {
	idStr out, ws, work;

	idMapFile map;
	if ( map.Parse( fileName, false, false ) ) {
		int count = map.GetNumEntities();
		for ( int i = 0; i < count; i++ ) {
			idMapEntity *ent = map.GetEntity( i );
			if ( ent ) {
				for ( int j = 0; j < replaceArgs.GetNumKeyVals(); j++ ) {
					const idLangKeyValue *kv = replaceArgs.GetKeyVal( j );
					const char *temp = ent->epairs.GetString( kv->key );
					if ( temp && *temp ) {
						idStr val = kv->value;
						if ( val == temp ) {
							ent->epairs.Set( kv->key, langDict.AddString( temp ) );
						}
					}
				}
			}
		}
	map.Write( fileName, ".map" );
	}
}

/*
===============
idCommonLocal::LocalizeMapData
===============
*/
void idCommonLocal::LocalizeMapData( const char *fileName, idLangDict &langDict ) {
	const char *buffer = NULL;
	idLexer src( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_ALLOWMULTICHARLITERALS | LEXFL_ALLOWBACKSLASHSTRINGCONCAT );

	common->SetRefreshOnPrint( true );

	if ( fileSystem->ReadFile( fileName, (void**)&buffer ) > 0 ) {
		src.LoadMemory( buffer, strlen(buffer), fileName );
		if ( src.IsLoaded() ) {
			common->Printf( "Processing %s\n", fileName );
			idStr mapFileName;
			idToken token, token2;
			idLangDict replaceArgs;
			while ( src.ReadToken( &token ) ) {
				mapFileName = token;
				replaceArgs.Clear();
				src.ExpectTokenString( "{" );
				while ( src.ReadToken( &token) ) {
					if ( token == "}" ) {
						break;
					}
					if ( src.ReadToken( &token2 ) ) {
						if ( token2 == "}" ) {
							break;
						}
						replaceArgs.AddKeyVal( token, token2 );
					}
				}
				common->Printf( "  localizing map %s...\n", mapFileName.c_str() );
				LocalizeSpecificMapData( mapFileName, langDict, replaceArgs );
			}
		}
		fileSystem->FreeFile( (void*)buffer );
	}

	common->SetRefreshOnPrint( false );
}

/*
===============
idCommonLocal::LocalizeGui
===============
*/
void idCommonLocal::LocalizeGui( const char *fileName, idLangDict &langDict ) {
	idStr out, ws, work;
	const char *buffer = NULL;
	out.Empty();
	int k;
	char ch;
	char slash = '\\';
	char tab = 't';
	char nl = 'n';
	idLexer src( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_ALLOWMULTICHARLITERALS | LEXFL_ALLOWBACKSLASHSTRINGCONCAT );
	if ( fileSystem->ReadFile( fileName, (void**)&buffer ) > 0 ) {
		src.LoadMemory( buffer, strlen(buffer), fileName );
		if ( src.IsLoaded() ) {
			idFile *outFile = fileSystem->OpenFileWrite( fileName );
			common->Printf( "Processing %s\n", fileName );
			session->UpdateScreen();
			idToken token;
			while( src.ReadToken( &token ) ) {
				src.GetLastWhiteSpace( ws );
				out += ws;
				if ( token.type == TT_STRING ) {
					out += va( "\"%s\"", token.c_str() );
				} else {
					out += token;
				}
				if ( out.Length() > 200000 ) {
					outFile->Write( out.c_str(), out.Length() );
					out = "";
				}
				work = token.Right( 6 );
				if ( token.Icmp( "text" ) == 0 || work.Icmp( "::text" ) == 0 || token.Icmp( "choices" ) == 0 ) {
					if ( src.ReadToken( &token ) ) {
						// see if already exists, if so save that id to this position in this file
						// otherwise add this to the list and save the id to this position in this file
						src.GetLastWhiteSpace( ws );
						out += ws;
						token = langDict.AddString( token );
						out += "\"";
						for ( k = 0; k < token.Length(); k++ ) {
							ch = token[k];
							if ( ch == '\t' ) {
								out += slash;
								out += tab;
							} else if ( ch == '\n' || ch == '\r' ) {
								out += slash;
								out += nl;
							} else {
								out += ch;
							}
						}
						out += "\"";
					}
				} else if ( token.Icmp( "comment" ) == 0 ) {
					if ( src.ReadToken( &token ) ) {
						// need to write these out by hand to preserve any \n's
						// see if already exists, if so save that id to this position in this file
						// otherwise add this to the list and save the id to this position in this file
						src.GetLastWhiteSpace( ws );
						out += ws;
						out += "\"";
						for ( k = 0; k < token.Length(); k++ ) {
							ch = token[k];
							if ( ch == '\t' ) {
								out += slash;
								out += tab;
							} else if ( ch == '\n' || ch == '\r' ) {
								out += slash;
								out += nl;
							} else {
								out += ch;
							}
						}
						out += "\"";
					}
				}
			}
			outFile->Write( out.c_str(), out.Length() );
			fileSystem->CloseFile( outFile );
		}
		fileSystem->FreeFile( (void*)buffer );
	}
}

/*
=================
ReloadLanguage_f
=================
*/
void Com_ReloadLanguage_f( const idCmdArgs &args ) {
	commonLocal.InitLanguageDict();
}

/*
=================
Com_ListLanguages_f

DUDE: the languages installed, for sys_lang
=================
*/
static void Com_ListLanguages_f( const idCmdArgs &args ) {
	idFileList *langFiles = fileSystem->ListFilesTree( "strings", ".lang", true );
	common->Printf( "installed languages: %s\n", commonLocal.InstalledLanguages( langFiles->GetList() ).c_str() );
	common->Printf( "sys_lang: %s (set it, then reloadLanguage or restart)\n", cvarSystem->GetCVarString( "sys_lang" ) );
	fileSystem->FreeFileList( langFiles );
}

typedef idHashTable<idStrList> ListHash;
void LoadMapLocalizeData(ListHash& listHash) {

	idStr fileName = "map_localize.cfg";
	const char *buffer = NULL;
	idLexer src( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_ALLOWMULTICHARLITERALS | LEXFL_ALLOWBACKSLASHSTRINGCONCAT );

	if ( fileSystem->ReadFile( fileName, (void**)&buffer ) > 0 ) {
		src.LoadMemory( buffer, strlen(buffer), fileName );
		if ( src.IsLoaded() ) {
			idStr classname;
			idToken token;



			while ( src.ReadToken( &token ) ) {
				classname = token;
				src.ExpectTokenString( "{" );

				idStrList list;
				while ( src.ReadToken( &token) ) {
					if ( token == "}" ) {
						break;
					}
					list.Append(token);
				}

				listHash.Set(classname, list);
			}
		}
		fileSystem->FreeFile( (void*)buffer );
	}

}

void LoadGuiParmExcludeList(idStrList& list) {

	idStr fileName = "guiparm_exclude.cfg";
	const char *buffer = NULL;
	idLexer src( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_ALLOWMULTICHARLITERALS | LEXFL_ALLOWBACKSLASHSTRINGCONCAT );

	if ( fileSystem->ReadFile( fileName, (void**)&buffer ) > 0 ) {
		src.LoadMemory( buffer, strlen(buffer), fileName );
		if ( src.IsLoaded() ) {
			idStr classname;
			idToken token;



			while ( src.ReadToken( &token ) ) {
				list.Append(token);
			}
		}
		fileSystem->FreeFile( (void*)buffer );
	}
}

bool TestMapVal(idStr& str) {
	//Already Localized?
	if(str.Find("#str_") != -1) {
		return false;
	}

	return true;
}

bool TestGuiParm(const char* parm, const char* value, idStrList& excludeList) {

	idStr testVal = value;

	//Already Localized?
	if(testVal.Find("#str_") != -1) {
		return false;
	}

	//Numeric
	if(testVal.IsNumeric()) {
		return false;
	}

	//Contains ::
	if(testVal.Find("::") != -1) {
		return false;
	}

	//Contains /
	if(testVal.Find("/") != -1) {
		return false;
	}

	if(excludeList.Find(testVal)) {
		return false;
	}

	return true;
}

void GetFileList(const char* dir, const char* ext, idStrList& list) {

	//Recurse Subdirectories
	idStrList dirList;
	Sys_ListFiles(dir, "/", dirList);
	for(int i = 0; i < dirList.Num(); i++) {
		if(dirList[i] == "." || dirList[i] == "..") {
			continue;
		}
		idStr fullName = va("%s/%s", dir, dirList[i].c_str());
		GetFileList(fullName, ext, list);
	}

	idStrList fileList;
	Sys_ListFiles(dir, ext, fileList);
	for(int i = 0; i < fileList.Num(); i++) {
		idStr fullName = va("%s/%s", dir, fileList[i].c_str());
		list.Append(fullName);
	}
}

int LocalizeMap(const char* mapName, idLangDict &langDict, ListHash& listHash, idStrList& excludeList, bool writeFile) {

	common->Printf("Localizing Map '%s'\n", mapName);

	int strCount = 0;

	idMapFile map;
	if ( map.Parse(mapName, false, false ) ) {
		int count = map.GetNumEntities();
		for ( int j = 0; j < count; j++ ) {
			idMapEntity *ent = map.GetEntity( j );
			if ( ent ) {

				idStr classname = ent->epairs.GetString("classname");

				//Hack: for info_location
				bool hasLocation = false;

				idStrList* list;
				listHash.Get(classname, &list);
				if(list) {

					for(int k = 0; k < list->Num(); k++) {

						idStr val = ent->epairs.GetString((*list)[k], "");

						if(val.Length() && classname == "info_location" && (*list)[k] == "location") {
							hasLocation = true;
						}

						if(val.Length() && TestMapVal(val)) {

							if(!hasLocation || (*list)[k] == "location") {
								//Localize it!!!
								strCount++;
								ent->epairs.Set( (*list)[k], langDict.AddString( val ) );
							}
						}
					}
				}

				listHash.Get("all", &list);
				if(list) {
					for(int k = 0; k < list->Num(); k++) {
						idStr val = ent->epairs.GetString((*list)[k], "");
						if(val.Length() && TestMapVal(val)) {
							//Localize it!!!
							strCount++;
							ent->epairs.Set( (*list)[k], langDict.AddString( val ) );
						}
					}
				}

				//Localize the gui_parms
				const idKeyValue* kv = ent->epairs.MatchPrefix("gui_parm");
				while( kv ) {
					if(TestGuiParm(kv->GetKey(), kv->GetValue(), excludeList)) {
						//Localize It!
						strCount++;
						ent->epairs.Set( kv->GetKey(), langDict.AddString( kv->GetValue() ) );
					}
					kv = ent->epairs.MatchPrefix( "gui_parm", kv );
				}
			}
		}
		if(writeFile && strCount > 0)  {
			//Before we write the map file lets make a backup of the original
			idStr file =  fileSystem->RelativePathToOSPath(mapName);
			idStr bak = file.Left(file.Length() - 4);
			bak.Append(".bak_loc");
			fileSystem->CopyFile( file, bak );

			map.Write( mapName, ".map" );
		}
	}

	common->Printf("Count: %d\n", strCount);
	return strCount;
}

/*
=================
LocalizeMaps_f
=================
*/
void Com_LocalizeMaps_f( const idCmdArgs &args ) {
	if ( args.Argc() < 2 ) {
		common->Printf( "Usage: localizeMaps <count | dictupdate | all> <map>\n" );
		return;
	}

	int strCount = 0;

	bool count = false;
	bool dictUpdate = false;
	bool write = false;

	if ( idStr::Icmp( args.Argv(1), "count" ) == 0 ) {
		count = true;
	} else if ( idStr::Icmp( args.Argv(1), "dictupdate" ) == 0 ) {
		count = true;
		dictUpdate = true;
	} else if ( idStr::Icmp( args.Argv(1), "all" ) == 0 ) {
		count = true;
		dictUpdate = true;
		write = true;
	} else {
		common->Printf( "Invalid Command\n" );
		common->Printf( "Usage: localizeMaps <count | dictupdate | all>\n" );
		return;

	}

	idLangDict strTable;
	idStr filename = va("strings/english%.3i.lang", com_product_lang_ext.GetInteger());
	if(strTable.Load( filename ) == false) {
		//This is a new file so set the base index
		strTable.SetBaseID(com_product_lang_ext.GetInteger()*100000);
	}

	common->SetRefreshOnPrint( true );

	ListHash listHash;
	LoadMapLocalizeData(listHash);

	idStrList excludeList;
	LoadGuiParmExcludeList(excludeList);

	if(args.Argc() == 3) {
		strCount += LocalizeMap(args.Argv(2), strTable, listHash, excludeList, write);
	} else {
		idStrList files;
		//wow, what now? a hardcoded path?
		GetFileList("z:/d3xp/d3xp/maps/game", "*.map", files);
		for ( int i = 0; i < files.Num(); i++ ) {
			idStr file =  fileSystem->OSPathToRelativePath(files[i]);
			strCount += LocalizeMap(file, strTable, listHash, excludeList, write);
		}
	}

	if(count) {
		common->Printf("Localize String Count: %d\n", strCount);
	}

	common->SetRefreshOnPrint( false );

	if(dictUpdate) {
		strTable.Save( filename );
	}
}

/*
=================
LocalizeGuis_f
=================
*/
void Com_LocalizeGuis_f( const idCmdArgs &args ) {

	if ( args.Argc() != 2 ) {
		common->Printf( "Usage: localizeGuis <all | gui>\n" );
		return;
	}

	idLangDict strTable;

	idStr filename = va("strings/english%.3i.lang", com_product_lang_ext.GetInteger());
	if(strTable.Load( filename ) == false) {
		//This is a new file so set the base index
		strTable.SetBaseID(com_product_lang_ext.GetInteger()*100000);
	}

	idFileList *files;
	if ( idStr::Icmp( args.Argv(1), "all" ) == 0 ) {
		idStr game = cvarSystem->GetCVarString( "fs_game" );
		if(game.Length()) {
			files = fileSystem->ListFilesTree( "guis", "*.gui", true, game );
		} else {
			files = fileSystem->ListFilesTree( "guis", "*.gui", true );
		}
		for ( int i = 0; i < files->GetNumFiles(); i++ ) {
			commonLocal.LocalizeGui( files->GetFile( i ), strTable );
		}
		fileSystem->FreeFileList( files );

		if(game.Length()) {
			files = fileSystem->ListFilesTree( "guis", "*.pd", true, game );
		} else {
			files = fileSystem->ListFilesTree( "guis", "*.pd", true, "d3xp" );
		}

		for ( int i = 0; i < files->GetNumFiles(); i++ ) {
			commonLocal.LocalizeGui( files->GetFile( i ), strTable );
		}
		fileSystem->FreeFileList( files );

	} else {
		commonLocal.LocalizeGui( args.Argv(1), strTable );
	}
	strTable.Save( filename );
}

void Com_LocalizeGuiParmsTest_f( const idCmdArgs &args ) {

	common->SetRefreshOnPrint( true );

	idFile *localizeFile = fileSystem->OpenFileWrite( "gui_parm_localize.csv" );
	idFile *noLocalizeFile = fileSystem->OpenFileWrite( "gui_parm_nolocalize.csv" );

	idStrList excludeList;
	LoadGuiParmExcludeList(excludeList);

	idStrList files;
	GetFileList("z:/d3xp/d3xp/maps/game", "*.map", files);

	for ( int i = 0; i < files.Num(); i++ ) {

		common->Printf("Testing Map '%s'\n", files[i].c_str());
		idMapFile map;

		idStr file =  fileSystem->OSPathToRelativePath(files[i]);
		if ( map.Parse(file, false, false ) ) {
			int count = map.GetNumEntities();
			for ( int j = 0; j < count; j++ ) {
				idMapEntity *ent = map.GetEntity( j );
				if ( ent ) {
					const idKeyValue* kv = ent->epairs.MatchPrefix("gui_parm");
					while( kv ) {
						if(TestGuiParm(kv->GetKey(), kv->GetValue(), excludeList)) {
							idStr out = va("%s,%s,%s\r\n", kv->GetValue().c_str(), kv->GetKey().c_str(), file.c_str());
							localizeFile->Write( out.c_str(), out.Length() );
						} else {
							idStr out = va("%s,%s,%s\r\n", kv->GetValue().c_str(), kv->GetKey().c_str(), file.c_str());
							noLocalizeFile->Write( out.c_str(), out.Length() );
						}
						kv = ent->epairs.MatchPrefix( "gui_parm", kv );
					}
				}
			}
		}
	}

	fileSystem->CloseFile( localizeFile );
	fileSystem->CloseFile( noLocalizeFile );

	common->SetRefreshOnPrint( false );
}


void Com_LocalizeMapsTest_f( const idCmdArgs &args ) {

	ListHash listHash;
	LoadMapLocalizeData(listHash);


	common->SetRefreshOnPrint( true );

	idFile *localizeFile = fileSystem->OpenFileWrite( "map_localize.csv" );

	idStrList files;
	GetFileList("z:/d3xp/d3xp/maps/game", "*.map", files);

	for ( int i = 0; i < files.Num(); i++ ) {

		common->Printf("Testing Map '%s'\n", files[i].c_str());
		idMapFile map;

		idStr file =  fileSystem->OSPathToRelativePath(files[i]);
		if ( map.Parse(file, false, false ) ) {
			int count = map.GetNumEntities();
			for ( int j = 0; j < count; j++ ) {
				idMapEntity *ent = map.GetEntity( j );
				if ( ent ) {

					//Temp code to get a list of all entity key value pairs
					/*idStr classname = ent->epairs.GetString("classname");
					if(classname == "worldspawn" || classname == "func_static" || classname == "light" || classname == "speaker" || classname.Left(8) == "trigger_") {
						continue;
					}
					for( int i = 0; i < ent->epairs.GetNumKeyVals(); i++) {
						const idKeyValue* kv = ent->epairs.GetKeyVal(i);
						idStr out = va("%s,%s,%s,%s\r\n", classname.c_str(), kv->GetKey().c_str(), kv->GetValue().c_str(), file.c_str());
						localizeFile->Write( out.c_str(), out.Length() );
					}*/

					idStr classname = ent->epairs.GetString("classname");

					//Hack: for info_location
					bool hasLocation = false;

					idStrList* list;
					listHash.Get(classname, &list);
					if(list) {

						for(int k = 0; k < list->Num(); k++) {

							idStr val = ent->epairs.GetString((*list)[k], "");

							if(classname == "info_location" && (*list)[k] == "location") {
								hasLocation = true;
							}

							if(val.Length() && TestMapVal(val)) {

								if(!hasLocation || (*list)[k] == "location") {
									idStr out = va("%s,%s,%s\r\n", val.c_str(), (*list)[k].c_str(), file.c_str());
									localizeFile->Write( out.c_str(), out.Length() );
								}
							}
						}
					}

					listHash.Get("all", &list);
					if(list) {
						for(int k = 0; k < list->Num(); k++) {
							idStr val = ent->epairs.GetString((*list)[k], "");
							if(val.Length() && TestMapVal(val)) {
								idStr out = va("%s,%s,%s\r\n", val.c_str(), (*list)[k].c_str(), file.c_str());
								localizeFile->Write( out.c_str(), out.Length() );
							}
						}
					}
				}
			}
		}
	}

	fileSystem->CloseFile( localizeFile );

	common->SetRefreshOnPrint( false );
}

/*
=================
Com_StartBuild_f
=================
*/
void Com_StartBuild_f( const idCmdArgs &args ) {
	globalImages->StartBuild();
}

/*
=================
Com_FinishBuild_f
=================
*/
void Com_FinishBuild_f( const idCmdArgs &args ) {
	if ( game ) {
		game->CacheDictionaryMedia( NULL );
	}
	globalImages->FinishBuild( ( args.Argc() > 1 ) );
}

/*
==============
Com_Help_f
==============
*/
void Com_Help_f( const idCmdArgs &args ) {
	common->Printf( "\nCommonly used commands:\n" );
	common->Printf( "  spawnServer      - start the server.\n" );
	common->Printf( "  disconnect       - shut down the server.\n" );
	common->Printf( "  listCmds         - list all console commands.\n" );
	common->Printf( "  listCVars        - list all console variables.\n" );
	common->Printf( "  kick             - kick a client by number.\n" );
	common->Printf( "  gameKick         - kick a client by name.\n" );
	common->Printf( "  serverNextMap    - immediately load next map.\n" );
	common->Printf( "  serverMapRestart - restart the current map.\n" );
	common->Printf( "  serverForceReady - force all players to ready status.\n" );
	common->Printf( "\nCommonly used variables:\n" );
	common->Printf( "  si_name          - server name (change requires a restart to see)\n" );
	common->Printf( "  si_gametype      - type of game.\n" );
	common->Printf( "  si_fragLimit     - max kills to win (or lives in Last Man Standing).\n" );
	common->Printf( "  si_timeLimit     - maximum time a game will last.\n" );
	common->Printf( "  si_warmup        - do pre-game warmup.\n" );
	common->Printf( "  si_pure          - pure server.\n" );
	common->Printf( "  g_mapCycle       - name of .scriptcfg file for cycling maps.\n" );
	common->Printf( "See mapcycle.scriptcfg for an example of a mapcyle script.\n\n" );
}

/*
=================
idCommonLocal::InitCommands
=================
*/
// CVarSystem.cpp: an archived setting changed for this session only (the config keeps the original)
extern void CVar_SetSessionOnly( const char *name, const char *originalValue, const char *sessionValue );

/*
==================
Com_DudeRtStepDown_f

DUDE: lower the ray-tracing tier (dude_rtx) by one for this session and re-apply the current
raster preset with it. The Vulkan backend queues it, ahead of its vid_restart, from the second
GPU device loss of a session on (VK_OnDeadDevice): a GPU that hangs again under the same load
gets a lighter one. Every archived setting the preset changes is session-only - the config keeps
the player's own values - unless the player sets it again.
==================
*/
static void Com_DudeRtStepDown_f( const idCmdArgs &args ) {
	static const char *tierNames[] = { "off", "Ray Tracing", "Path Tracing", "Path Tracing + Ray Reconstruction" };
	const int rtx = idMath::ClampInt( 0, 3, dude_rtx.GetInteger() );
	if ( rtx == 0 ) {
		common->Printf( "dudeRtStepDown: ray tracing is already off\n" );
		return;
	}
	if ( dude_preset.GetInteger() < 0 ) {
		common->Warning( "dudeRtStepDown: custom settings (no quality preset), no tier to step down from - lower ray tracing by hand" );
		return;
	}
	const idDict before = *cvarSystem->MoveCVarsToDict( CVAR_ARCHIVE );
	dude_rtx.SetInteger( rtx - 1 );
	cmdSystem->BufferCommandText( CMD_EXEC_NOW, "dudePreset\n" );
	const idDict *after = cvarSystem->MoveCVarsToDict( CVAR_ARCHIVE );
	int changed = 0;
	for ( int i = 0; i < before.GetNumKeyVals(); i++ ) {
		const idKeyValue *kv = before.GetKeyVal( i );
		const char *now = after->GetString( kv->GetKey().c_str() );
		if ( kv->GetValue() != now ) {
			CVar_SetSessionOnly( kv->GetKey().c_str(), kv->GetValue().c_str(), now );
			changed++;
		}
	}
	common->Warning( "Ray tracing lowered from %s to %s for this session (%d settings); your saved settings are unchanged",
		tierNames[rtx], tierNames[rtx - 1], changed );
}

void idCommonLocal::InitCommands( void ) {
	cmdSystem->AddCommand( "error", Com_Error_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "causes an error" );
	cmdSystem->AddCommand( "crash", Com_Crash_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "causes a crash" );
	cmdSystem->AddCommand( "freeze", Com_Freeze_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "freezes the game for a number of seconds" );
	cmdSystem->AddCommand( "quit", Com_Quit_f, CMD_FL_SYSTEM, "quits the game" );
	cmdSystem->AddCommand( "exit", Com_Quit_f, CMD_FL_SYSTEM, "exits the game" );
	cmdSystem->AddCommand( "writeConfig", Com_WriteConfig_f, CMD_FL_SYSTEM, "writes a config file" );
	cmdSystem->AddCommand( "reloadEngine", Com_ReloadEngine_f, CMD_FL_SYSTEM, "reloads the engine down to including the file system" );
	cmdSystem->AddCommand( "setMachineSpec", Com_SetMachineSpec_f, CMD_FL_SYSTEM, "detects system capabilities and sets com_machineSpec to appropriate value" );
	cmdSystem->AddCommand( "execMachineSpec", Com_ExecMachineSpec_f, CMD_FL_SYSTEM, "execs the appropriate config files and sets cvars based on com_machineSpec" );

	cmdSystem->AddCommand( "dudeSettings", Com_Dhewm3Settings_f, CMD_FL_SYSTEM, "Toggles (opens/closes) the (advanced) DUDE settings menu" );
	// DUDE: keep the legacy name as an alias so existing binds/configs (e.g. F10) keep working
	cmdSystem->AddCommand( "dhewm3Settings", Com_Dhewm3Settings_f, CMD_FL_SYSTEM, "alias of dudeSettings (legacy name)" );

	cmdSystem->AddCommand( "editPbrMaterial", Com_EditPbrMaterial_f, CMD_FL_SYSTEM, "opens the in-game PBR material editor for the surface under the crosshair (docs/pbr-materials.md); bind it to a key" );

	cmdSystem->AddCommand( "dudePreset", Com_DudePreset_f, CMD_FL_SYSTEM, "applies a DUDE enhancement quality raster preset by index (0 = Potato .. 5 = Nightmare); ray tracing is the separate dude_rtx axis; drives the in-game quality selector" );

	cmdSystem->AddCommand( "dudeRtStepDown", Com_DudeRtStepDown_f, CMD_FL_SYSTEM, "lowers the ray-tracing tier (dude_rtx) by one for this session only and re-applies the quality preset; the Vulkan backend runs it after repeated GPU device losses (r_vkDeviceLostRestart)" );

	cmdSystem->AddCommand( "dudeAA", Com_DudeAA_f, CMD_FL_SYSTEM, "applies the dude_aa menu antialiasing selection to r_rhiAA / r_fsr / r_dlss; drives the in-game AA selector on the opengl3/Vulkan backends" );

	DlssDownload_RegisterCommands();	// dlssDownload (docs/dlss.md, "Downloading the library")

#if	!defined( ID_DEDICATED )
	// compilers
	cmdSystem->AddCommand( "dmap", Dmap_f, CMD_FL_TOOL, "compiles a map", idCmdSystem::ArgCompletion_MapName );
	cmdSystem->AddCommand( "renderbump", RenderBump_f, CMD_FL_TOOL, "renders a bump map", idCmdSystem::ArgCompletion_ModelName );
	cmdSystem->AddCommand( "renderbumpFlat", RenderBumpFlat_f, CMD_FL_TOOL, "renders a flat bump map", idCmdSystem::ArgCompletion_ModelName );
	cmdSystem->AddCommand( "bakeAO", BakeAO_f, CMD_FL_TOOL, "bakes a model self-occlusion AO map into generated/aomaps", idCmdSystem::ArgCompletion_ModelName );
	cmdSystem->AddCommand( "bakeAOFolder", BakeAOFolder_f, CMD_FL_TOOL, "bakes AO maps for every static model under a folder" );
	cmdSystem->AddCommand( "runAAS", RunAAS_f, CMD_FL_TOOL, "compiles an AAS file for a map", idCmdSystem::ArgCompletion_MapName );
	cmdSystem->AddCommand( "runAASDir", RunAASDir_f, CMD_FL_TOOL, "compiles AAS files for all maps in a folder", idCmdSystem::ArgCompletion_MapName );
	cmdSystem->AddCommand( "runReach", RunReach_f, CMD_FL_TOOL, "calculates reachability for an AAS file", idCmdSystem::ArgCompletion_MapName );
	cmdSystem->AddCommand( "roq", RoQFileEncode_f, CMD_FL_TOOL, "encodes a roq file" );
#endif

#ifdef ID_ALLOW_TOOLS
	// editors
	cmdSystem->AddCommand( "editor", Com_Editor_f, CMD_FL_TOOL, "launches the level editor Radiant" );
	cmdSystem->AddCommand( "editLights", Com_EditLights_f, CMD_FL_TOOL, "launches the in-game Light Editor" );
	cmdSystem->AddCommand( "editSounds", Com_EditSounds_f, CMD_FL_TOOL, "launches the in-game Sound Editor" );
	cmdSystem->AddCommand( "editDecls", Com_EditDecls_f, CMD_FL_TOOL, "launches the in-game Declaration Editor" );
	cmdSystem->AddCommand( "editAFs", Com_EditAFs_f, CMD_FL_TOOL, "launches the in-game Articulated Figure Editor" );
	cmdSystem->AddCommand( "editParticles", Com_EditParticles_f, CMD_FL_TOOL, "launches the in-game Particle Editor" );
	cmdSystem->AddCommand( "editScripts", Com_EditScripts_f, CMD_FL_TOOL, "launches the in-game Script Editor" );
	cmdSystem->AddCommand( "editGUIs", Com_EditGUIs_f, CMD_FL_TOOL, "launches the GUI Editor" );
	cmdSystem->AddCommand( "editPDAs", Com_EditPDAs_f, CMD_FL_TOOL, "launches the in-game PDA Editor" );
	cmdSystem->AddCommand( "debugger", Com_ScriptDebugger_f, CMD_FL_TOOL, "launches the Script Debugger" );

	//BSM Nerve: Add support for the material editor
	cmdSystem->AddCommand( "materialEditor", Com_MaterialEditor_f, CMD_FL_TOOL, "launches the Material Editor" );
#endif

	cmdSystem->AddCommand( "printMemInfo", PrintMemInfo_f, CMD_FL_SYSTEM, "prints memory debugging data" );

	// idLib commands
	cmdSystem->AddCommand( "memoryDump", Mem_Dump_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "creates a memory dump" );
	cmdSystem->AddCommand( "memoryDumpCompressed", Mem_DumpCompressed_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "creates a compressed memory dump" );
	cmdSystem->AddCommand( "showStringMemory", idStr::ShowMemoryUsage_f, CMD_FL_SYSTEM, "shows memory used by strings" );
	cmdSystem->AddCommand( "showDictMemory", idDict::ShowMemoryUsage_f, CMD_FL_SYSTEM, "shows memory used by dictionaries" );
	cmdSystem->AddCommand( "listDictKeys", idDict::ListKeys_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "lists all keys used by dictionaries" );
	cmdSystem->AddCommand( "listDictValues", idDict::ListValues_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "lists all values used by dictionaries" );
	cmdSystem->AddCommand( "testSIMD", idSIMD::Test_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "test SIMD code" );

	// localization
	cmdSystem->AddCommand( "localizeGuis", Com_LocalizeGuis_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "localize guis" );
	cmdSystem->AddCommand( "localizeMaps", Com_LocalizeMaps_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "localize maps" );
	cmdSystem->AddCommand( "reloadLanguage", Com_ReloadLanguage_f, CMD_FL_SYSTEM, "reload language dict" );
	cmdSystem->AddCommand( "listLanguages", Com_ListLanguages_f, CMD_FL_SYSTEM, "lists the installed languages (for sys_lang)" );

	//D3XP Localization
	cmdSystem->AddCommand( "localizeGuiParmsTest", Com_LocalizeGuiParmsTest_f, CMD_FL_SYSTEM, "Create test files that show gui parms localized and ignored." );
	cmdSystem->AddCommand( "localizeMapsTest", Com_LocalizeMapsTest_f, CMD_FL_SYSTEM, "Create test files that shows which strings will be localized." );

	// build helpers
	cmdSystem->AddCommand( "startBuild", Com_StartBuild_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "prepares to make a build" );
	cmdSystem->AddCommand( "finishBuild", Com_FinishBuild_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "finishes the build process" );

#ifdef ID_DEDICATED
	cmdSystem->AddCommand( "help", Com_Help_f, CMD_FL_SYSTEM, "shows help" );
#endif
}

/*
=================
idCommonLocal::InitRenderSystem
=================
*/
void idCommonLocal::InitRenderSystem( void ) {
	if ( com_skipRenderer.GetBool() ) {
		return;
	}

	renderSystem->InitOpenGL();
	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04343" ) );
}

/*
=================
idCommonLocal::PrintLoadingMessage
=================
*/
extern idCVar r_scaleMenusTo43;	// DUDE: also used for the loading splash

void idCommonLocal::PrintLoadingMessage( const char *msg ) {
	if ( !( msg && *msg ) ) {
		return;
	}
	renderSystem->BeginFrame( renderSystem->GetScreenWidth(), renderSystem->GetScreenHeight() );

	// DUDE: draw the 4:3 splash aspect-correct (black bars) on wide/tall windows
	// instead of stretching it, consistent with r_scaleMenusTo43's menu behavior
	float x = 0.0f, y = 0.0f, w = SCREEN_WIDTH, h = SCREEN_HEIGHT;
	if ( r_scaleMenusTo43.GetBool() && renderSystem->GetScreenHeight() > 0 ) {
		const float virtualAspect = (float)SCREEN_WIDTH / (float)SCREEN_HEIGHT;	// 4:3
		float aspect = (float)renderSystem->GetScreenWidth() / (float)renderSystem->GetScreenHeight();
		if ( aspect > virtualAspect + 0.01f ) {			// wider: pillarbox
			w = SCREEN_WIDTH * ( virtualAspect / aspect );
			x = ( SCREEN_WIDTH - w ) * 0.5f;
		} else if ( aspect < virtualAspect - 0.01f ) {	// taller: letterbox
			h = SCREEN_HEIGHT * ( aspect / virtualAspect );
			y = ( SCREEN_HEIGHT - h ) * 0.5f;
		}
	}
	const gameTitleProfile_t &title = GameTitle::Get();
	const idMaterial *splash = declManager->FindMaterial( title.splashMaterial );
	if ( x != 0.0f || y != 0.0f ) {
		const int imageWidth = splash->GetImageWidth();
		const int imageHeight = splash->GetImageHeight();
		if ( title.splashEdgeFill && imageWidth > 0 && imageHeight > 0 ) {
			// the bars carry on the splash's edge columns (rows): its outermost texels' centres,
			// so filtering takes nothing from the texels beside them
			const float s0 = 0.5f / imageWidth, s1 = 1.0f - s0;
			const float t0 = 0.5f / imageHeight, t1 = 1.0f - t0;
			if ( x != 0.0f ) {
				renderSystem->DrawStretchPic( 0, 0, x, SCREEN_HEIGHT, s0, 0, s0, 1, splash );
				renderSystem->DrawStretchPic( x + w, 0, SCREEN_WIDTH - ( x + w ), SCREEN_HEIGHT, s1, 0, s1, 1, splash );
			} else {
				renderSystem->DrawStretchPic( 0, 0, SCREEN_WIDTH, y, 0, t0, 1, t0, splash );
				renderSystem->DrawStretchPic( 0, y + h, SCREEN_WIDTH, SCREEN_HEIGHT - ( y + h ), 0, t1, 1, t1, splash );
			}
		} else {
			// black out the bars
			renderSystem->DrawStretchPic( 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, 0, 0, 1, 1, declManager->FindMaterial( "_black" ) );
		}
	}
	renderSystem->DrawStretchPic( x, y, w, h, 0, 0, 1, 1, splash );
	int len = strlen( msg );
	renderSystem->DrawSmallStringExt( ( 640 - len * SMALLCHAR_WIDTH ) / 2, 410, msg, idVec4( 0.0f, 0.81f, 0.94f, 1.0f ), true, declManager->FindMaterial( title.charsetMaterial ) );
	renderSystem->EndFrame( NULL, NULL );
}

/*
=================
idCommonLocal::InitSIMD
=================
*/
void idCommonLocal::InitSIMD( void ) {
	idSIMD::InitProcessor( "doom", com_forceGenericSIMD.GetBool() );
	com_forceGenericSIMD.ClearModified();
}

/*
=================
idCommonLocal::Frame
=================
*/
extern void R_LowLatencyFrameStart( void );	// renderer/RenderSystem.cpp (r_lowLatency, docs/low-latency.md)

void idCommonLocal::Frame( void ) {
	D3P_ScopedCPUSample(Common_Frame);
	try {
		// r_lowLatency (NVIDIA Reflex): wait here - before any input is read - until the GPU is about to be free,
		// so the frame is built from fresh input. A no-op unless the Vulkan swapchain runs in low-latency mode.
		R_LowLatencyFrameStart();

		// DG: update tic number here for ticNumAtStart (used below to decide whether to sleep before next frame)
		Com_UpdateTicNumber();
		int ticNumAtStart = com_ticNumber;

		// pump all the events
		Sys_GenerateEvents();

		// write config file if anything changed
		WriteConfiguration();

		// change SIMD implementation if required
		if ( com_forceGenericSIMD.IsModified() ) {
			InitSIMD();
		}

		if ( com_enableDebuggerServer.IsModified() ) {
			if ( com_enableDebuggerServer.GetBool() ) {
				DebuggerServerInit();
			} else {
				DebuggerServerShutdown();
			}
		}

		eventLoop->RunEventLoop();

		// DUDE: Quake 4's menu settings that mirror DUDE's own (master volume, sound device)
		Q4Settings_Frame();

		// DUDE: a finished DLSS library download - report it and restart NGX, between frames
		DlssDownload_Frame();

		// DG: prepare new ImGui frame - I guess this is a good place, as all new events should be available?
		D3::ImGuiHooks::NewFrame();

		Com_UpdateFrameTime(); // DG: put updating com_frameTime into a function

		idAsyncNetwork::RunFrame();

		if ( idAsyncNetwork::IsActive() ) {
			if ( idAsyncNetwork::serverDedicated.GetInteger() != 1 ) {
				session->GuiFrameEvents();
				session->UpdateScreen( false );
			}
		} else {
			session->Frame();

			// normal, in-sequence screen update
			session->UpdateScreen( false );
		}

		// report timing information
		// DUDE: precise times. id's whole-ms ints printed a 0.3 ms frontend as 0, and bk was always 0 on the RHI
		// (a sub-ms float truncated to int). The frame clock and the game-time sum also run while com_speeds is
		// off, so the first line after enabling it covers one frame, not everything since the map loaded.
		static double	lastFrameTime = 0.0;
		const double	nowFrameTime = Sys_MillisecondsPrecise();
		const double	frameMs = lastFrameTime > 0.0 ? nowFrameTime - lastFrameTime : 0.0;
		lastFrameTime = nowFrameTime;
		static bool		speedsWasOn = false;
		if ( com_speeds.GetBool() != speedsWasOn ) {
			// gpu column: the RHI GPU timer runs while com_speeds is on (a timeDemo owns it while it plays)
			speedsWasOn = com_speeds.GetBool();
			if ( speedsWasOn || sessLocal.timeDemo == TD_NO ) {
				renderSystem->SetGpuTimerRequested( speedsWasOn );
			}
		}
		if ( speedsWasOn ) {
			renderFrameStats_t fs;
			renderSystem->GetFrameStats( fs );
			// the GPU sample is a frame or two old (query readback); show it while it is still being refreshed
			static int	lastGpuSerial = 0;
			static int	lastGpuSerialFrame = 0;
			if ( fs.gpuValid && fs.gpuSerial != lastGpuSerial ) {
				lastGpuSerial = fs.gpuSerial;
				lastGpuSerialFrame = com_frameNumber;
			}
			char gpu[32];
			if ( fs.gpuValid && com_frameNumber - lastGpuSerialFrame <= 8 ) {
				idStr::snPrintf( gpu, sizeof( gpu ), "%5.2f", fs.gpuMs );
			} else {
				idStr::Copynz( gpu, "    -", sizeof( gpu ) );
			}
			Printf( "frame:%i all:%6.2f gfr:%5.2f rf:%5.2f bk:%5.2f gpu:%s\n", com_frameNumber, frameMs, time_gameFrameMs,
				fs.frontEndMs, fs.backEndMs, gpu );
		}
		time_gameFrame = 0;
		time_gameDraw = 0;
		time_gameFrameMs = 0.0;

		com_frameNumber++;

		// set idLib frame number for frame based memory dumps
		idLib::frameNumber = com_frameNumber;

#if defined(_WIN32) && defined(ID_ALLOW_TOOLS)
		// DG: when Radiant is open (unsure about other editors), sleeping here until
		//   the next frame start somehow makes camera updates (in 2D and 3D windows) crawl?!
		//   Doesn't *really* make sense (the editor updates run before common->Frame()),
		//   but what can you do.. maybe MFC just doesn't like sleeping, maybe too many events pile up?
		if ( com_editors == 0 )
#endif
		{
			if ( com_interpolate.GetBool() || sessLocal.timeDemo != TD_NO ) {
				// (a timeDemo benchmark free-runs the same way: the demo advances on the
				// tic clock inside AdvanceRenderDemo, so waiting for a tic here would
				// just cap the measured fps at the tic rate)
				// Decoupled rendering: draw as fast as the display allows and let the sim
				// advance only when a tic is actually due (session->Frame no longer blocks
				// for one, see idSessionLocal::Frame). Don't sleep to the next tic here;
				// pacing comes from vsync in the frame swap. With vsync off this free-runs
				// (uncapped fps), which is the expected behavior for an fps-unlock setting.
			}
			else if ( com_timescale.GetFloat() == 1.0f && GLimp_GetSwapInterval() != 0
				&& fabs( 1000.0 / com_preciseFrameLengthMS - GLimp_GetDisplayRefresh() ) < 1.0 ) {
				// if we're using vsync and the display is running at about the tic rate (60Hz, or
				// 62.5Hz with com_classicTics - a 60Hz display would pull those back to 60), start
				// next tic immediately so our internal tic time and vsync don't drift apart
				double now = Sys_MillisecondsPrecise();
				if ( nextTicTime > now ) {
					nextTicTime = now;
				} // else a new tic is started anyway (which often means that this frame was too long)
			}
			else if ( com_ticNumber == ticNumAtStart ) {
				// Server: skip the full-frame sleep (it only adds latency).
				// Clients keep the wait for proper pacing.
				if ( idAsyncNetwork::server.IsActive() ) {
					Com_UpdateFrameTime();
				} else {
					Com_WaitForNextTicStart();
				}
			}
			// else the com_ticNumber has already been updated and it's past time to start the next frame
		}

		// com_maxFPS: hard upper bound on the render rate. Runs last, after the tic-sync
		// sleep above, so it can only *add* delay. Paced to an absolute target time (not a
		// per-frame "sleep N ms") so frames land at even intervals regardless of how long
		// this frame's work took — that even cadence is what actually looks smooth. Most
		// useful with vsync off, where nothing else bounds the rate.
		// VRR mode: VSync stays on (FIFO), but we pace a few fps below the panel's
		// refresh so frames land inside the variable-refresh window and never hit the
		// vsync ceiling (which would re-add a frame of latency). Re-query the live
		// refresh at most once a second (GLimp_GetDisplayRefresh() hits SDL).
		int effMaxFPS = com_maxFPS.GetInteger();
		if ( r_vrr.GetBool() ) {
			static double vrrNextProbe = 0.0;
			static int vrrCap = 0;
			const double nowProbe = Sys_MillisecondsPrecise();
			if ( vrrCap == 0 || nowProbe >= vrrNextProbe ) {
				vrrNextProbe = nowProbe + 1000.0;
				const int hz = idMath::Ftoi( GLimp_GetDisplayRefresh() );
				if ( hz > 0 ) {
					const int margin = hz >= 200 ? 5 : 3;
					const int newCap = ( hz - margin < 30 ) ? 30 : ( hz - margin );
					if ( newCap != vrrCap ) {
						common->Printf( "VRR: pacing render at %d fps (display %d Hz)\n", newCap, hz );
					}
					vrrCap = newCap;
				} else {
					vrrCap = 0;		// unknown refresh: fall back to the manual cap
				}
			}
			if ( vrrCap > 0 ) {
				// honor a lower manual cap, but never let the rate climb to the ceiling
				effMaxFPS = ( effMaxFPS > 0 && effMaxFPS < vrrCap ) ? effMaxFPS : vrrCap;
			}
		}
		if ( effMaxFPS > 0 ) {
			static double nextFrameStart = 0.0;
			const double interval = 1000.0 / (double)effMaxFPS;
			const double now = Sys_MillisecondsPrecise();
			nextFrameStart += interval;
			if ( now < nextFrameStart ) {
				// ahead of schedule: sleep the remainder so frames land on an even cadence
				Sys_SleepUntilPrecise( nextFrameStart );
			} else if ( nextFrameStart < now - interval ) {
				// first frame, or already slower than the cap (a hitch, or vsync / the tic
				// wait is pacing below com_maxFPS): resync the baseline so we neither add
				// delay this frame nor sprint through a burst of catch-up frames next.
				nextFrameStart = now;
			}
		}

		D3P_FRAMEMARK // tell profiler (tracy) that this is the end of a frame
	}

	catch( idException & ) {
		return;			// an ERP_DROP was thrown
	}
}

/*
=================
idCommonLocal::GUIFrame
=================
*/
void idCommonLocal::GUIFrame( bool execCmd, bool network ) {
	Sys_GenerateEvents();
	eventLoop->RunEventLoop( execCmd );	// and execute any commands
	Com_UpdateFrameTime(); // DG: put updating com_frameTime into a function
	if ( network ) {
		idAsyncNetwork::RunFrame();
	}
	session->Frame();
	session->UpdateScreen( false );
}

/*
=================
idCommonLocal::Async

Called 60 times per second (by AsyncThread), updates audio.

We are not using thread safe libraries, so any functionality put here must
be VERY VERY careful about what it calls.
=================
*/
void idCommonLocal::Async( void ) {
	// main thread code can prevent this from happening while modifying
	// critical data structures

	Sys_EnterCriticalSection();

	int now = Sys_Milliseconds();

	switch ( com_asyncSound.GetInteger() ) {
		case 1:
		case 3:
			// DG: these are now used for the new default behavior of "update every async tic (every 16ms)"
			soundSystem->AsyncUpdateWrite( now );
			break;
		case 2:
			// DG: use 2 for the old "update only 10x/second" behavior in case anyone likes that..
			soundSystem->AsyncUpdate( now );
			break;
	}

	// Note: com_ticNumber is now updated in the main thread.

	Sys_LeaveCriticalSection();
}

/*
=================
idCommonLocal::LoadGameDLLbyName

Helper for LoadGameDLL() to make it less painful to try different dll names.
=================
*/
void idCommonLocal::LoadGameDLLbyName( const char *dll, const char *gamedir, idStr& s ) {
	// try fs_dllpath first, if set
	const char* dllpath = cvarSystem->GetCVarString("fs_gameDllPath");
	if (dllpath != NULL && dllpath[0] != '\0') {
		s = dllpath;
		s.AppendPath(dll);
		gameDLL = sys->DLL_Load(s);
	}

	#if defined(__AROS__)
	if (!gameDLL) {
		s.CapLength(0);
		// check in the launch (mod) directory first on AROS
		if (Sys_GetPath(PATH_LAUNCH, s)) {
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
			if (gameDLL)
				return;
		}
	}
	#endif

	// try next to the binary second (build tree)
	if (!gameDLL && Sys_GetPath(PATH_EXE, s)) {
		// "s = " seems superfluous, but works around g++ 4.7 bug else StripFilename()
		// (and possibly even CapLength()) seems to be "optimized" away and the string contains garbage
		s = s.StripFilename();
		s.AppendPath(dll);
		gameDLL = sys->DLL_Load(s);
	}

	#if defined(_WIN32)
		// then the lib/ dir relative to the binary on windows
		if (!gameDLL && Sys_GetPath(PATH_EXE, s)) {
			s.StripFilename();
			s.AppendPath("lib");
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
		}
	#elif defined(MACOS_X)
		// then the binary dir in the bundle on osx
		if (!gameDLL && Sys_GetPath(PATH_EXE, s)) {
			s.StripFilename();
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
		}

		// if not found in the bundle's directory, try in the bundle itself
		if (!gameDLL && Sys_GetPath(PATH_EXE, s)) {
			s.AppendPath("Contents/MacOS/base");
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
		}
	#elif !defined(__AROS__)
		// then the install folder on *nix
		if (!gameDLL) {
			s = BUILD_LIBDIR;
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
		}
	#endif

	// DUDE: last, look in the mod's own folder under the fs search paths. The
	// classic id Tech 4 layout ships a mod's game DLL alongside its assets
	// (e.g. <basepath>/tfphobos/tfphobos.so), but the stock loader only searched
	// next to the engine binary and the install libdir, so a recompiled-for-dude
	// mod DLL was invisible unless the user set fs_gameDllPath by hand. Searched
	// last so the engine's own freshly-built base.so/d3xp.so (next to the binary)
	// always win over a stale copy in a data folder. Safe for foreign mods: dude
	// loads "<fsgame><suffix>" (tfphobos.so), never the retail "gamex86.dll", so
	// an ABI-incompatible retail binary in the mod folder is never picked up.
	if (!gameDLL && gamedir != NULL && gamedir[0] != '\0') {
		const char *roots[2] = {
			cvarSystem->GetCVarString("fs_savepath"),
			cvarSystem->GetCVarString("fs_basepath")
		};
		for (int i = 0; i < 2 && !gameDLL; i++) {
			if (roots[i] == NULL || roots[i][0] == '\0')
				continue;
			// <root>/<gamedir>/<dll> — the canonical in-mod-folder location
			s = roots[i];
			s.AppendPath(gamedir);
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
			if (gameDLL)
				break;
			// <root>/<dll> — DLL dropped loose next to the game data
			s = roots[i];
			s.AppendPath(dll);
			gameDLL = sys->DLL_Load(s);
		}
	}
}

/*
=================
idCommonLocal::LoadGameDLL
=================
*/
void idCommonLocal::LoadGameDLL( void ) {
#ifdef __DOOM_DLL__
	const char		*fs_game;
	char			dll[MAX_OSPATH];
	idStr			s;

	gameImport_t	gameImport;
	gameExport_t	gameExport;
	GetGameAPI_t	GetGameAPI;

	// DUDE: the base game library is named after the active title's base folder
	// (base.so for Doom 3, q4base.so for Quake 4) or its own library name (prey.so for
	// Prey, whose base folder is Doom 3's) - see GameTitle
	const gameTitleProfile_t &title = GameTitle::Get();
	const char *baseLibrary = GameTitle::BaseGameLibrary();

	// DUDE: a title whose game library may only run with the full game (Quake 4's SDK licence)
	// stops here on a demo or incomplete install, before any game library is loaded
	GameTitle::RequireFullGame();

	fs_game = cvarSystem->GetCVarString("fs_game");
	if (!fs_game || !fs_game[0])
		fs_game = title.baseGameDir;

	gameDLL = 0;

	// DUDE: the null game speaks Doom 3's game interface whatever the title; the Quake 4
	// title's own library speaks Quake 4's (quake4/GameLoaderQ4.h)
	const bool nullGame = idStr::Icmp( fs_game, GAME_NULL_LIBRARY ) == 0;

	// fs_game names the library, except the base game's own folder, whose library the title names
	sys->DLL_GetFileName( idStr::Icmp( fs_game, title.baseGameDir ) == 0 ? baseLibrary : fs_game, dll, sizeof(dll) );

	bool registryAsked = false;	// the registry library was offered already (Windows)
#if defined(_WIN32)
	// DUDE: on Windows a mod listed in the auto-download registry always runs the
	// library its pinned release ships (checked by SHA-256, downloaded or updated
	// on consent), before any other copy is searched: dhewm3's Windows mod DLLs are
	// all 32-bit, so whatever else is installed (next to the exe, in the mod
	// folder) is either unloadable or an older build. fs_gameDllPath, a modder's
	// own build, still wins. See framework/ModDownload.
	{
		const char *dllPath = cvarSystem->GetCVarString( "fs_gameDllPath" );
		idStr registryLib;
		registryAsked = ( dllPath == NULL || dllPath[0] == '\0' ) && ModDownload_IsRegistryMod( fs_game );
		if ( registryAsked && ModDownload_RegistryLibrary( fs_game, registryLib ) ) {
			gameDLL = sys->DLL_Load( registryLib );
			if ( gameDLL ) {
				s = registryLib;
			}
		}
	}
#endif

	if ( !gameDLL ) {
		LoadGameDLLbyName(dll, fs_game, s);
	}

	// DUDE: a mod listed in the auto-download registry can fetch its missing
	// library from its pinned release (with user consent) and we retry, before
	// falling back to another library. See framework/ModDownload and
	// docs/mod-auto-download.md.
	if ( !gameDLL && !registryAsked && ModDownload_EnsureLibrary( fs_game ) ) {
		sys->DLL_GetFileName(fs_game, dll, sizeof(dll));
		LoadGameDLLbyName(dll, fs_game, s);
	}

	// there was no gamelib for this mod, use default one from base game
	if (!gameDLL) {
		common->Printf( "\n" );

		const char *fs_base = cvarSystem->GetCVarString("fs_game_base");
		if (fs_base && fs_base[0]) {
			common->Warning( "couldn't load mod-specific %s, defaulting to library of fs_game_base (%s)!\n", dll, fs_base);
			sys->DLL_GetFileName(fs_base, dll, sizeof(dll));
			LoadGameDLLbyName(dll, fs_base, s);
			if ( !gameDLL ) {
				common->Warning( "couldn't load fs_game_base lib %s either, defaulting to base game's library!\n", dll);
			}
		} else {
			common->Warning( "couldn't load mod-specific %s, defaulting to base game's library!\n", dll );
		}

		if ( !gameDLL ) {
			sys->DLL_GetFileName(baseLibrary, dll, sizeof(dll));
			LoadGameDLLbyName(dll, title.baseGameDir, s);
		}

	}

	if ( !gameDLL ) {
		// DUDE: a title whose library is a separate download (Quake 4, Prey) says which archive
		// to get and where it goes, and can fetch it (then load again); otherwise the usual fatal error
		if ( GameTitle::GameLibraryMissing( dll, false ) ) {
			LoadGameDLL();
		}
		return;
	}

	common->Printf("loaded game library '%s'.\n", s.c_str());

	GetGameAPI = (GetGameAPI_t) Sys_DLL_GetProcAddress( gameDLL, "GetGameAPI" );
	if ( !GetGameAPI ) {
		Sys_DLL_Unload( gameDLL );
		gameDLL = 0;
		common->FatalError( "couldn't find game DLL API" );
		return;
	}

	// DUDE: a title game library (Quake 4, Prey) from another DUDE release - or from before 0.9.12, when the
	// libraries started recording theirs (framework/DudeVersion.h) - may still load, but the matching release
	// is offered on consent; it is unloaded before the download replaces it (Windows cannot replace a loaded DLL)
	if ( ( title.title == GAME_TITLE_QUAKE4 || title.title == GAME_TITLE_PREY ) && !nullGame ) {
		dudeGameLibraryVersion_t libVersion = (dudeGameLibraryVersion_t)Sys_DLL_GetProcAddress( gameDLL, DUDE_GAME_LIBRARY_VERSION_SYMBOL );
		const char *built = ( libVersion != NULL ) ? libVersion() : NULL;
		if ( idStr::Cmp( ( built != NULL ) ? built : DUDE_LAST_UNVERSIONED_LIBRARY, DUDE_VERSION ) != 0 ) {
			const idStr builtFor = ( built != NULL ) ? built : "";		// copied: the library goes away below
			if ( GameTitle::GameLibraryOutdated( s.c_str(), builtFor.c_str() ) ) {
				Sys_DLL_Unload( gameDLL );
				gameDLL = 0;
				if ( GameTitle::InstallGameLibrary() ) {
					common->Printf( "game library replaced with DUDE %s's; loading it\n", DUDE_VERSION );
				}
				LoadGameDLL();		// the new library, or the old one again when the download failed
				return;
			}
		}
	}

	if ( title.title == GAME_TITLE_PREY && !nullGame ) {
		// DUDE: Prey's library speaks Prey's interface (prey/GameLoaderPrey.h, docs/prey-port.md 3.10)
		if ( !GamePrey_Load( (void *)GetGameAPI, &game, &gameEdit ) ) {
			Sys_DLL_Unload( gameDLL );
			gameDLL = 0;
			common->Printf( "'%s' is not a Prey game library for this engine\n", s.c_str() );
			if ( GameTitle::GameLibraryMissing( dll, true ) ) {
				LoadGameDLL();		// the release's library was just installed
			}
			return;
		}
		gameIsPrey = true;
	} else if ( title.title == GAME_TITLE_QUAKE4 && !nullGame ) {
		if ( !GameQ4_Load( (void *)GetGameAPI, &game, &gameEdit ) ) {
			Sys_DLL_Unload( gameDLL );
			gameDLL = 0;
			common->Printf( "'%s' is not a Quake 4 game library for this engine\n", s.c_str() );
			if ( GameTitle::GameLibraryMissing( dll, true ) ) {
				LoadGameDLL();		// the release's library was just installed
			}
			return;
		}
		gameIsQuake4 = true;
	} else {

	gameImport.version					= GAME_API_VERSION;
	gameImport.sys						= ::sys;
	gameImport.common					= ::common;
	gameImport.cmdSystem				= ::cmdSystem;
	gameImport.cvarSystem				= ::cvarSystem;
	gameImport.fileSystem				= ::fileSystem;
	gameImport.networkSystem			= ::networkSystem;
	gameImport.renderSystem				= ::renderSystem;
	gameImport.soundSystem				= ::soundSystem;
	gameImport.renderModelManager		= ::renderModelManager;
	gameImport.uiManager				= ::uiManager;
	gameImport.declManager				= ::declManager;
	gameImport.AASFileManager			= ::AASFileManager;
	gameImport.collisionModelManager	= ::collisionModelManager;

	gameExport							= *GetGameAPI( &gameImport);

	if ( gameExport.version != GAME_API_VERSION ) {
		Sys_DLL_Unload( gameDLL );
		gameDLL = 0;
		common->FatalError( "wrong game DLL API version" );
		return;
	}

	game								= gameExport.game;
	gameEdit							= gameExport.gameEdit;

	}

#endif

	// initialize the game object
	if ( game != NULL ) {
		game->Init();
	}
}

/*
=================
idCommonLocal::UnloadGameDLL
=================
*/
void idCommonLocal::UnloadGameDLL( void ) {

	// shut down the game object
	if ( game != NULL ) {
		game->Shutdown();
	}

#ifdef __DOOM_DLL__

	if ( gameIsQuake4 ) {
		GameQ4_Unload();
		gameIsQuake4 = false;
	}
	if ( gameIsPrey ) {
		GamePrey_Unload();
		gameIsPrey = false;
	}
	if ( gameDLL ) {
		Sys_DLL_Unload( gameDLL );
		gameDLL = 0;
	}
	game = NULL;
	gameEdit = NULL;

#endif

	com_debuggerSupported = false; // HvG: Reset debugger availability.
	gameCallbacks.Reset(); // DG: these callbacks are invalid now because DLL has been unloaded
	// DUDE: com_classicTics - the next game library has to ask for FT_GameTicMSec again
	com_gameTicRateAware = false;
	Com_ResetGameTicRate();
}

/*
=================
idCommonLocal::IsInitialized
=================
*/
bool idCommonLocal::IsInitialized( void ) const {
	return com_fullyInitialized;
}

/*
=================
idCommonLocal::SetMachineSpec
=================
*/
void idCommonLocal::SetMachineSpec( void ) {
	int sysRam = Sys_GetSystemRam();

	Printf( "Detected\n\t%i MB of System memory\n\n", sysRam );

	if ( sysRam >= 1024 ) {
		Printf( "This system qualifies for Ultra quality!\n" );
		com_machineSpec.SetInteger( 3 );
	} else if ( sysRam >= 512 ) {
		Printf( "This system qualifies for High quality!\n" );
		com_machineSpec.SetInteger( 2 );
	} else if ( sysRam >= 384 ) {
		Printf( "This system qualifies for Medium quality.\n" );
		com_machineSpec.SetInteger( 1 );
	} else {
		Printf( "This system qualifies for Low quality.\n" );
		com_machineSpec.SetInteger( 0 );
	}
}


int idCommonLocal::AsyncThread(void* arg)
{
	idCommonLocal* self = (idCommonLocal*)arg;

	double nextTicTargetMsec = Sys_MillisecondsPrecise();

	while ( self->runAsyncThread ) {
		D3P_ScopedCPUSample(Async_Frame);
		self->Async();

		// TODO: Should this be synchronized with the main thread somehow?
		//       Might make sense to run this when game tics are done, while main thread is rendering?
		//       For now I'll assume that just doing this 60 times per second works well enough...
		// DUDE: once per game tic: 60 Hz, or 62.5 Hz with com_classicTics (Doom 3 1.3.1's async rate)
		nextTicTargetMsec += com_preciseFrameLengthMS;
		Sys_SleepUntilPrecise( nextTicTargetMsec );
	}
	return 0;
}

#ifdef _WIN32
#include "../sys/win32/win_local.h" // for Conbuf_AppendText()
#endif // _WIN32

static bool checkForHelp(int argc, char **argv)
{
	const char* helpArgs[] = { "--help", "-h", "-help", "-?", "/?" };
	const int numHelpArgs = sizeof(helpArgs)/sizeof(helpArgs[0]);

	for (int i=0; i<argc; ++i)
	{
		const char* arg = argv[i];
		for (int h=0; h<numHelpArgs; ++h)
		{
			if (idStr::Icmp(arg, helpArgs[h]) == 0)
			{
#ifdef _WIN32
				// write it to the Windows-only console window
				#define WriteString(s) Conbuf_AppendText(s)
#else // not windows
				// write it to stdout
				#define WriteString(s) fputs(s, stdout);
#endif // _WIN32
				WriteString(ENGINE_VERSION " - Doom3 Unified Development Engine (fork of dhewm3, http://dhewm3.org)\n");
				WriteString("Commandline arguments:\n");
				WriteString("-h or --help: Show this help\n");
				WriteString("+<command> [command arguments]\n");
				WriteString("  executes a command (with optional arguments)\n");

				WriteString("\nSome interesting commands:\n");
				WriteString("+map <map>\n");
				WriteString("  directly loads the given level, e.g. +map game/hell1\n");
				WriteString("+exec <config>\n");
				WriteString("  execute the given config (mainly relevant for dedicated servers)\n");
				WriteString("+disconnect\n");
				WriteString("  starts the game, goes directly into main menu without showing\n  logo video\n");
				WriteString("+connect <host>[:port]\n");
				WriteString("  directly connect to multiplayer server at given host/port\n");
				WriteString("  e.g. +connect d3.example.com\n");
				WriteString("  e.g. +connect d3.example.com:27667\n");
				WriteString("  e.g. +connect 192.168.0.42:27666\n");
				WriteString("+set <cvarname> <value>\n");
				WriteString("  Set the given cvar to the given value, e.g. +set r_fullscreen 0\n");
				WriteString("+seta <cvarname> <value>\n");
				WriteString("  like +set, but also makes sure the changed cvar is saved (\"archived\")\n  in a cfg\n");

				WriteString("\nSome interesting cvars:\n");
				WriteString("+set fs_basepath <gamedata path>\n");
				WriteString("  set path to your Doom3 game data (the directory base/ is in)\n");
				WriteString("+set fs_game <modname>\n");
				WriteString("  start the given addon/mod, e.g. +set fs_game d3xp\n");
				WriteString("+set fs_game_base <base-modname>\n");
				WriteString("  some mods are based on other mods, usually d3xp.\n");
				WriteString("  This specifies the base mod e.g. +set fs_game d3le +set fs_game_base d3xp\n");
				WriteString("+set fs_gameDllPath <additional game lib path>");
				WriteString("  sets a path to look for game/mod libs (.dll/.so/.dylib) in.");
				WriteString("  It's searched before all the other default paths (like next to the executable");
				WriteString("  Especially useful when developing/testing/debugging a mod DLL");
#ifndef ID_DEDICATED
				WriteString("+set r_fullscreen <0 or 1>\n");
				WriteString("  start game in windowed (0) or fullscreen (1) mode\n");
				WriteString("+set r_mode <modenumber>\n");
				WriteString("  start game in resolution belonging to <modenumber>,\n");
				WriteString("  use -1 for custom resolutions:\n");
				WriteString("+set r_customWidth  <size in pixels>\n");
				WriteString("+set r_customHeight <size in pixels>\n");
				WriteString("  if r_mode is set to -1, these cvars allow you to specify the\n");
				WriteString("  width/height of your custom resolution\n");
#endif // !ID_DEDICATED
				WriteString("\nSee https://modwiki.dhewm3.org/CVars_%28Doom_3%29 for more cvars\n");
				WriteString("See https://modwiki.dhewm3.org/Commands_%28Doom_3%29 for more commands\n");

				#undef WriteString

				return true;
			}
		}
	}
	return false;
}

#ifdef UINTPTR_MAX // DG: make sure D3_SIZEOFPTR is consistent with reality

#if D3_SIZEOFPTR == 4
  #if UINTPTR_MAX != 0xFFFFFFFFUL
    #error "CMake assumes that we're building for a 32bit architecture, but UINTPTR_MAX doesn't match!"
  #endif
#elif D3_SIZEOFPTR == 8
  #if UINTPTR_MAX != 18446744073709551615ULL
    #error "CMake assumes that we're building for a 64bit architecture, but UINTPTR_MAX doesn't match!"
  #endif
#else
  // Hello future person with a 128bit(?) CPU, I hope the future doesn't suck too much and that you don't still use CMake.
  // Also, please adapt this check and send a pull request (or whatever way we have to send patches in the future)
  #error "D3_SIZEOFPTR should really be 4 (for 32bit targets) or 8 (for 64bit targets), what kind of machine is this?!"
#endif

#endif // UINTPTR_MAX defined

/*
=================
idCommonLocal::Init
=================
*/
void idCommonLocal::Init( int argc, char **argv ) {

	// in case UINTPTR_MAX isn't defined (or wrong), do a runtime check at startup
	if ( D3_SIZEOFPTR != sizeof(void*) ) {
		Sys_Error( "Something went wrong in your build: CMake assumed that sizeof(void*) == %d but in reality it's %d!\n",
		           (int)D3_SIZEOFPTR, (int)sizeof(void*) );
	}

	if(checkForHelp(argc, argv))
	{
		// game has been started with --help (or similar), usage message has been shown => quit
#ifdef _WIN32
		// this enforces that the console window is shown until the user closes it
		// => checkForHelp() writes to the console window on Windows
		Sys_Error(".");
#endif // _WIN32
		exit(1);
	}

#ifdef ID_DEDICATED
	// we want to use the SDL event queue for dedicated servers. That
	// requires video to be initialized, so we just use the dummy
	// driver for headless boxen
#if SDL_VERSION_ATLEAST(3, 0, 0)
	SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
#elif SDL_VERSION_ATLEAST(2, 0, 0)
	SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
#else
	char dummy[] = "SDL_VIDEODRIVER=dummy\0";
	SDL_putenv(dummy);
#endif
#endif

#if SDL_VERSION_ATLEAST(3, 0, 0)
	if ( ! SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD) )
	{
		if ( SDL_Init(SDL_INIT_VIDEO) ) { // retry without joystick/gamepad if it failed
			Sys_Printf( "WARNING: Couldn't get SDL gamepad support! Gamepads won't work!\n" );
		} else
#elif SDL_VERSION_ATLEAST(2, 0, 0)
	if (SDL_Init(SDL_INIT_TIMER | SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) != 0)
	{
		if (SDL_Init(SDL_INIT_TIMER | SDL_INIT_VIDEO) == 0) { // retry without joystick/gamecontroller if it failed
			Sys_Printf( "WARNING: Couldn't get SDL gamecontroller support! Gamepads won't work!\n" );
		} else
#else // SDL1.2
	if (SDL_Init(SDL_INIT_TIMER | SDL_INIT_VIDEO) != 0) // no gamecontroller support in SDL1
	{
#endif
		{
			Sys_Error("Error while initializing SDL: %s", SDL_GetError());
		}
	}

	Sys_InitThreads();

#if SDL_VERSION_ATLEAST(2, 0, 0)
	/* Force the window to minimize when focus is lost. This was the
	 * default behavior until SDL 2.0.12 and changed with 2.0.14.
	 * The windows staying maximized has some odd implications for
	 * window ordering under Windows and some X11 window managers
	 * like kwin. See:
	 *  * https://github.com/libsdl-org/SDL/issues/4039
	 *  * https://github.com/libsdl-org/SDL/issues/3656 */
	SDL_SetHint( SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "1" );
  #ifdef SDL_HINT_ENABLE_SCREEN_KEYBOARD
	SDL_SetHint( SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0" );
  #else
	// fallback for older SDL2 versions, maybe at least the runtime version is new enough
	// for this hint if the compile time SDL2 version wasn't (and if not this won't hurt)
	if (SDL_getenv("SDL_ENABLE_SCREEN_KEYBOARD") == NULL) {
		SDL_setenv("SDL_ENABLE_SCREEN_KEYBOARD", "0", 0);
	}
  #endif
#endif

	try {

		// set interface pointers used by idLib
		idLib::sys			= sys;
		idLib::common		= common;
		idLib::cvarSystem	= cvarSystem;
		idLib::fileSystem	= fileSystem;

		// initialize idLib
		idLib::Init();

		// clear warning buffer
		ClearWarnings( GAME_NAME " initialization" );

		// parse command line options
		ParseCommandLine( argc, argv );

		// init console command system
		cmdSystem->Init();

		// init CVar system
		cvarSystem->Init();

		// start file logging right away, before early console or whatever
		StartupVariable( "win_outputDebugString", false );

		// register all static CVars
		idCVar::RegisterStaticVars();

		// print engine version
#if SDL_VERSION_ATLEAST(3, 0, 0)
		int sdlv = SDL_GetVersion();
		int sdlvmaj = SDL_VERSIONNUM_MAJOR(sdlv);
		int sdlvmin = SDL_VERSIONNUM_MINOR(sdlv);
		int sdlvmicro = SDL_VERSIONNUM_MICRO(sdlv);
		Printf( "%s using SDL v%d.%d.%d\n", version.string, sdlvmaj, sdlvmin, sdlvmicro );
#else
  #if SDL_VERSION_ATLEAST(2, 0, 0)
		SDL_version sdlv;
		SDL_GetVersion(&sdlv);
  #else
		SDL_version sdlv = *SDL_Linked_Version();
  #endif
		Printf( "%s using SDL v%u.%u.%u\n",
				version.string, sdlv.major, sdlv.minor, sdlv.patch );
#endif

		// DUDE: ParseCommandLine's dropped commands, now that the console prints
		if ( com_droppedConsoleLines > 0 ) {
			Warning( "command line: %d \"+\" commands past the first %d were ignored (exec a config file for long command lists)",
				com_droppedConsoleLines, MAX_CONSOLE_LINES );
		}

#if SDL_VERSION_ATLEAST(2, 0, 0)
		Printf( "SDL video driver: %s\n", SDL_GetCurrentVideoDriver() );
#endif

		// initialize key input/binding, done early so bind command exists
		idKeyInput::Init();

		// init the console so we can take prints
		console->Init();

		// get architecture info
		Sys_Init();

		// initialize networking
		Sys_InitNetworking();

		// override cvars from command line
		StartupVariable( NULL, false );

		// set fpu double extended precision
		Sys_FPU_SetPrecision();

		// initialize processor specific SIMD implementation
		InitSIMD();

		// init commands
		InitCommands();

#ifdef ID_WRITE_VERSION
		config_compressor = idCompressor::AllocArithmetic();
#endif

		// game specific initialization
		InitGame();

		// don't add startup commands if no CD key is present
#if ID_ENFORCE_KEY
		if ( !session->CDKeysAreValid( false ) || !AddStartupCommands() ) {
#else
		if ( !AddStartupCommands() ) {
#endif
			// if the user didn't give any commands, run default action
			session->StartMenu( true );
		}

		// print all warnings queued during initialization
		PrintWarnings();

#ifdef	ID_DEDICATED
		Printf( "\nType 'help' for dedicated server info.\n\n" );
#endif

		// remove any prints from the notify lines
		console->ClearNotifyLines();

		ClearCommandLine();

		// load the persistent console history
		console->LoadHistory();

		com_fullyInitialized = true;
	}

	catch( idException & ) {
		Sys_Error( "Error during initialization" );
	}

	runAsyncThread = true;
	Sys_CreateThread( AsyncThread, this, asyncThread, "AsyncThread" );
}


/*
=================
idCommonLocal::Shutdown
=================
*/
void idCommonLocal::Shutdown( void ) {
	if ( asyncThread.threadHandle != NULL ) {
		runAsyncThread = false;
		Sys_DestroyThread( asyncThread );
		memset( &asyncThread, 0, sizeof(asyncThread) );
	}

	idAsyncNetwork::server.Kill();
	idAsyncNetwork::client.Shutdown();

	// save persistent console history
	console->SaveHistory();

	// game specific shut down
	ShutdownGame( false );

	// shut down non-portable system services
	Sys_Shutdown();

	// shut down the console
	console->Shutdown();

	// shut down the key system
	idKeyInput::Shutdown();

	// shut down the cvar system
	cvarSystem->Shutdown();

	// shut down the console command system
	cmdSystem->Shutdown();

#ifdef ID_WRITE_VERSION
	delete config_compressor;
	config_compressor = NULL;
#endif

	// free any buffered warning messages
	ClearWarnings( GAME_NAME " shutdown" );
	warningCaption.Clear();
	errorList.Clear();

	// free language dictionary
	languageDict.Clear();

	// enable leak test
	Mem_EnableLeakTest( "doom" );

	// shutdown idLib
	idLib::ShutDown();

	Sys_ShutdownThreads();

	SDL_Quit();
}

/*
=================
idCommonLocal::InitGame
=================
*/
void idCommonLocal::InitGame( void ) {
	// initialize the file system
	fileSystem->Init();

	// DUDE: the engine settings Quake 4's menus expect, now that the title is known and before
	// the config files set them (quake4/SettingsQ4.h; nothing for Doom 3)
	Q4Settings_Init();

	// DUDE: load mod cvar translation table once fs can read base/. Cvar hooks
	// are safe before this — ResolveAlias no-ops until Init succeeds.
	ModCompat::Init();

	// initialize the declaration manager
	declManager->Init();

	// force r_fullscreen 0 if running a tool
	CheckToolMode();

	idFile *file = fileSystem->OpenExplicitFileRead( fileSystem->RelativePathToOSPath( CONFIG_SPEC, "fs_configpath" ) );
	bool sysDetect = ( file == NULL );
	if ( file ) {
		fileSystem->CloseFile( file );
	} else {
		file = fileSystem->OpenFileWrite( CONFIG_SPEC, "fs_configpath" );
		fileSystem->CloseFile( file );
	}

	idCmdArgs args;
	if ( sysDetect ) {
		SetMachineSpec();
		Com_ExecMachineSpec_f( args );
	}

	// initialize the renderSystem data structures, but don't start OpenGL yet
	renderSystem->Init();

	// initialize string database right off so we can use it for loading messages
	InitLanguageDict();

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04344" ) );

	// load the font, etc
	console->LoadGraphics();

	// init journalling, etc
	eventLoop->Init();

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04345" ) );

	// exec the startup scripts
	cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "exec editor.cfg\n" );
	cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "exec default.cfg\n" );

	// skip the config file if "safe" is on the command line
	if ( !SafeMode() ) {
		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "exec " CONFIG_FILE "\n" );
	}
	cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "exec autoexec.cfg\n" );

	// reload the language dictionary now that we've loaded config files
	cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "reloadLanguage\n" );

	// run cfg execution
	cmdSystem->ExecuteCommandBuffer();

	// re-override anything from the config files with command line args
	StartupVariable( NULL, false );

	// if any archived cvars are modified after this, we will trigger a writing of the config file
	cvarSystem->ClearModifiedFlags( CVAR_ARCHIVE );

	// DUDE: if the saved settings predate the current config schema, reset the graphics /
	// enhancement group to defaults. Deliberately AFTER the ClearModifiedFlags above so the
	// reset marks the archived cvars modified again and WriteConfiguration persists the new
	// schema stamp on shutdown (otherwise it would re-fire every launch).
	CheckConfigSchema();

	// DUDE: likewise after ClearModifiedFlags, so the bindings and the flag reach the config
	Com_AutoBindGamepad();

	// init the user command input code
	usercmdGen->Init();

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04346" ) );

	// start the sound system, but don't do any hardware operations yet
	soundSystem->Init();

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04347" ) );

	// init async network
	idAsyncNetwork::Init();

#ifdef	ID_DEDICATED
	idAsyncNetwork::server.InitPort();
	cvarSystem->SetCVarBool( "s_noSound", true );
#else
	if ( idAsyncNetwork::serverDedicated.GetInteger() == 1 ) {
		idAsyncNetwork::server.InitPort();
		cvarSystem->SetCVarBool( "s_noSound", true );
	} else {
		// init OpenGL, which will open a window and connect sound and input hardware
		PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04348" ) );
		InitRenderSystem();
	}
#endif

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04349" ) );

	// initialize the user interfaces
	uiManager->Init();

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04350" ) );

	// load the game dll
	LoadGameDLL();

	// startup the script debugger
	if ( com_enableDebuggerServer.GetBool( ) )
		DebuggerServerInit( );

	PrintLoadingMessage( common->GetLanguageDict()->GetString( "#str_04351" ) );

	// init the session
	session->Init();

	// have to do this twice.. first one sets the correct r_mode for the renderer init
	// this time around the backend is all setup correct.. a bit fugly but do not want
	// to mess with all the gl init at this point.. an old vid card will never qualify for
	if ( sysDetect ) {
		SetMachineSpec();
		Com_ExecMachineSpec_f( args );
		cvarSystem->SetCVarInteger( "s_numberOfSpeakers", 6 );
		cmdSystem->BufferCommandText( CMD_EXEC_NOW, "s_restart\n" );
		cmdSystem->ExecuteCommandBuffer();
	}
}

/*
=================
idCommonLocal::ShutdownGame
=================
*/
void idCommonLocal::ShutdownGame( bool reloading ) {

	// kill sound first
	idSoundWorld *sw = soundSystem->GetPlayingSoundWorld();
	if ( sw ) {
		sw->StopAllSounds();
	}

	// shutdown the script debugger
	if ( com_enableDebuggerServer.GetBool() )	
		DebuggerServerShutdown();

	idAsyncNetwork::client.Shutdown();

	// shut down the session
	session->Shutdown();

	// shut down the user interfaces
	uiManager->Shutdown();

	// shut down the sound system
	soundSystem->Shutdown();

	// shut down async networking
	idAsyncNetwork::Shutdown();

	// shut down the user command input code
	usercmdGen->Shutdown();

	// shut down the event loop
	eventLoop->Shutdown();

	// shut down the renderSystem
	renderSystem->Shutdown();

	// shutdown the decl manager
	declManager->Shutdown();

	// unload the game dll
	UnloadGameDLL();

	// dump warnings to "warnings.txt"
#ifdef DEBUG
	DumpWarnings();
#endif

	// shut down the file system
	fileSystem->Shutdown( reloading );
}

// DG: below here are hacks to allow adding callbacks and exporting additional functions to the
//     Game DLL without breaking the ABI. See Common.h for longer explanation...


// returns true if setting the callback was successful, else false
// When a game DLL is unloaded the callbacks are automatically removed from the Engine
// so you usually don't have to worry about that; but you can call this with cb = NULL
// and userArg = NULL to remove a callback manually (e.g. if userArg refers to an object you deleted)
bool idCommonLocal::SetCallback(idCommon::CallbackType cbt, idCommon::FunctionPointer cb, void* userArg)
{
	switch(cbt)
	{
		case idCommon::CB_ReloadImages:
			gameCallbacks.reloadImagesCB = (idGameCallbacks::ReloadImagesCallback)cb;
			gameCallbacks.reloadImagesUserArg = userArg;
			return true;

		default:
			Warning("Called idCommon::SetCallback() with unknown CallbackType %d!\n", cbt);
			return false;
	}
}

static bool isDemo( void )
{
	return sessLocal.IsDemoVersion();
}

static bool updateDebugger( idInterpreter *interpreter, idProgram *program, int instructionPointer )
{
	if (com_editors & EDITOR_DEBUGGER) 
	{
		DebuggerServerCheckBreakpoint( interpreter, program, instructionPointer );
		return true;
	}
	return false;
}

// returns true if that function is available in this version of DUDE
// *out_fnptr will be the function (you'll have to cast it probably)
// *out_userArg will be an argument you have to pass to the function, if appropriate (else NULL)
bool idCommonLocal::GetAdditionalFunction(idCommon::FunctionType ft, idCommon::FunctionPointer* out_fnptr, void** out_userArg)
{
	if(out_userArg != NULL)
		*out_userArg = NULL;

	if(out_fnptr == NULL)
	{
		Warning("Called idCommon::GetAdditionalFunction() with out_fnptr == NULL!\n");
		return false;
	}

	switch(ft)
	{
		case idCommon::FT_IsDemo:
			*out_fnptr = (idCommon::FunctionPointer)isDemo;
			// don't set *out_userArg, this function takes no arguments
			return true;

		case idCommon::FT_UpdateDebugger:
			*out_fnptr = (idCommon::FunctionPointer)updateDebugger;
			com_debuggerSupported = true;
			return true;

		case idCommon::FT_GameTicMSec:
			// DUDE: asking marks the game library as able to run com_classicTics' 62.5 Hz
			*out_fnptr = (idCommon::FunctionPointer)gameTicMSec;
			com_gameTicRateAware = true;
			return true;

		default:
			*out_fnptr = NULL;
			Warning("Called idCommon::SetCallback() with unknown FunctionType %d!\n", ft);
			return false;
	}
}

idGameCallbacks gameCallbacks;

idGameCallbacks::idGameCallbacks()
: reloadImagesCB(NULL), reloadImagesUserArg(NULL)
{}

void idGameCallbacks::Reset()
{
	reloadImagesCB = NULL;
	reloadImagesUserArg = NULL;
}
