/*
===========================================================================

DUDE per-frame trace (r_frameTrace): see FrameTrace.h. Records while a timeDemo times its frames (Session.cpp
calls R_FrameTraceBegin / R_FrameTraceEnd) and r_frameTrace is 1; writes benchmarks/<demo>-<stamp>-frames.csv
next to the report. Off = one bool test per timed block, nothing recorded.

GPL-3.0-or-later (DUDE), see COPYING.txt.
===========================================================================
*/

#include "sys/platform.h"
#include "framework/FileSystem.h"
#include "renderer/tr_local.h"
#include "renderer/FrameTrace.h"

#include <vector>
#include <string>
#include <thread>

idCVar r_frameTrace( "r_frameTrace", "0", CVAR_RENDERER | CVAR_BOOL,
	"Benchmark frame trace (docs/benchmark.md): while a timeDemo runs, record every frame - its wall time, the CPU "
	"frontend steps, every CPU wait on the GPU (frame fence, RT slot fence, queue drains, sync uploads, acquire, "
	"present), the events that cost time (pipelines compiled, images loaded, BLAS builds, emissive table rebuilds), "
	"the camera's turn and move, and with r_vkGpuTime 2+ the GPU time of every named pass - and write it as "
	"benchmarks/<demo>-<stamp>-frames.csv beside the report. tools/bench/frametrace_spikes.py lists the spikes and "
	"what grew in them. 0 = off (default)" );

bool g_frameTraceOn = false;

static const char * const s_slotNames[FTS_NUM] = {
	"fe.findvis", "fe.lights", "fe.models", "fe.rtanim", "fe.rtworld", "fe.rtemissive", "fe.sort", "fe.subviews",
	"be.scenelights",
	"wait.fence", "wait.slot", "wait.drain", "wait.sync", "wait.acquire", "wait.present",
	"ev.pipeline", "ev.image", "ev.preload", "ev.target", "ev.buffer", "ev.blas", "ev.emrebuild", "ev.emappend", "ev.lightadd", "ev.entadd"
};

struct frameTraceCpuRow_t {
	int		frame;
	float	wallMs;
	float	frontEndMs;
	float	backEndMs;
	float	turnDeg;
	float	moveUnits;
	int		viewLights;
	int		viewEntities;
	int		drawCalls;
	float	slotMs[FTS_NUM];
	int		slotCount[FTS_NUM];
};

struct frameTraceGpuRow_t {
	int		frame;
	float	frameMs;
	int		first;		// into s_gpuCells
	int		count;
};
struct frameTraceGpuCell_t {
	int		column;		// into s_gpuColumns
	float	ms;
};

static std::vector<frameTraceCpuRow_t>	s_cpuRows;
static std::vector<frameTraceGpuRow_t>	s_gpuRows;
static std::vector<frameTraceGpuCell_t>	s_gpuCells;
static std::vector<std::string>			s_gpuColumns;		// scope names in first-seen order (copied: never a dangling literal)
static frameTraceCpuRow_t				s_cur;				// the frame being recorded
static double							s_lastEnd = -1.0;
static idVec3							s_lastOrigin;
static idVec3							s_lastForward;
static bool								s_haveLastView = false;
static std::thread::id					s_traceThread;		// the main thread: a timed block on a worker (a ParallelFor job) is not counted

void R_FrameTraceAdd( frameTraceSlot_t slot, double ms, int count ) {
	if ( !g_frameTraceOn || slot < 0 || slot >= FTS_NUM || std::this_thread::get_id() != s_traceThread ) {
		return;
	}
	s_cur.slotMs[slot] += (float)ms;
	s_cur.slotCount[slot] += count;
}

frameTraceScope_t::frameTraceScope_t( frameTraceSlot_t s ) : slot( s ), start( g_frameTraceOn ? Sys_MillisecondsPrecise() : -1.0 ) {
}

frameTraceScope_t::~frameTraceScope_t() {
	if ( start >= 0.0 && g_frameTraceOn ) {
		R_FrameTraceAdd( slot, Sys_MillisecondsPrecise() - start, 1 );
	}
}

int R_FrameTraceFrameId( void ) {
	return tr.frameCount;
}

void R_FrameTraceBegin( void ) {
	s_cpuRows.clear();
	s_gpuRows.clear();
	s_gpuCells.clear();
	s_gpuColumns.clear();
	memset( &s_cur, 0, sizeof( s_cur ) );
	s_lastEnd = -1.0;
	s_haveLastView = false;
	s_traceThread = std::this_thread::get_id();
	g_frameTraceOn = r_frameTrace.GetBool();
	if ( g_frameTraceOn ) {
		s_cpuRows.reserve( 32768 );
		s_gpuRows.reserve( 32768 );
		s_gpuCells.reserve( 32768 * 48 );
		common->Printf( "r_frameTrace: recording every frame%s\n",
			cvarSystem->GetCVarInteger( "r_vkGpuTime" ) >= 2 ? " with its GPU passes" : " (set r_vkGpuTime 2+ for the GPU passes)" );
	}
}

void R_FrameTraceFrontEndDone( void ) {
	if ( !g_frameTraceOn ) {
		return;
	}
	s_cur.frontEndMs = (float)tr.pc.frontEndMs;
	s_cur.viewLights = tr.pc.c_viewLights;
	s_cur.viewEntities = tr.pc.c_visibleViewEntities;
}

void R_FrameTraceEndFrame( void ) {
	if ( !g_frameTraceOn ) {
		return;
	}
	const double now = Sys_MillisecondsPrecise();
	// camera: turn = the angle between this frame's and the last frame's view direction, move = origin distance
	const renderView_t &rv = tr.primaryRenderView;
	const idVec3 fwd = rv.viewaxis[0];
	float turn = 0.0f, move = 0.0f;
	if ( s_haveLastView ) {
		const float d = idMath::ClampFloat( -1.0f, 1.0f, fwd * s_lastForward );
		turn = RAD2DEG( idMath::ACos( d ) );
		move = ( rv.vieworg - s_lastOrigin ).Length();
	}
	s_lastForward = fwd;
	s_lastOrigin = rv.vieworg;
	s_haveLastView = true;

	if ( s_lastEnd >= 0.0 ) {
		s_cur.frame = tr.frameCount;
		s_cur.wallMs = (float)( now - s_lastEnd );
		s_cur.backEndMs = (float)backEnd.pc.ms;
		s_cur.turnDeg = turn;
		s_cur.moveUnits = move;
		s_cur.drawCalls = backEnd.pc.c_drawElements + backEnd.pc.c_shadowElements;
		s_cpuRows.push_back( s_cur );
	}
	s_lastEnd = now;
	memset( &s_cur, 0, sizeof( s_cur ) );
}

void R_FrameTraceGpu( int frame, double frameMs, const char * const *names, const unsigned char *depth, const double *ms, int count ) {
	if ( !g_frameTraceOn ) {
		return;
	}
	frameTraceGpuRow_t row;
	row.frame = frame;
	row.frameMs = (float)frameMs;
	row.first = (int)s_gpuCells.size();
	row.count = 0;
	// the path of each scope: its parent is the last scope one level up (scopes arrive in begin order)
	static const int MAX_DEPTH = 16;
	std::string stack[MAX_DEPTH];
	for ( int i = 0; i < count; i++ ) {
		if ( names[i] == NULL ) {
			continue;
		}
		const int d = idMath::ClampInt( 0, MAX_DEPTH - 1, depth ? (int)depth[i] : 0 );
		stack[d] = ( d > 0 && !stack[d - 1].empty() ) ? stack[d - 1] + "/" + names[i] : std::string( names[i] );
		const std::string &path = stack[d];
		int col = -1;
		for ( size_t c = 0; c < s_gpuColumns.size(); c++ ) {
			if ( s_gpuColumns[c] == path ) {
				col = (int)c;
				break;
			}
		}
		if ( col < 0 ) {
			col = (int)s_gpuColumns.size();
			s_gpuColumns.push_back( path );
		}
		// same path twice in a frame (a scope that runs per light / per view): sum into the frame's one cell
		bool merged = false;
		for ( int k = row.first; k < row.first + row.count; k++ ) {
			if ( s_gpuCells[k].column == col ) {
				s_gpuCells[k].ms += (float)ms[i];
				merged = true;
				break;
			}
		}
		if ( !merged ) {
			frameTraceGpuCell_t cell = { col, (float)ms[i] };
			s_gpuCells.push_back( cell );
			row.count++;
		}
	}
	s_gpuRows.push_back( row );
}

// CSV-safe column name (the scope names carry spaces, parentheses and NRD's " - " pass names)
static std::string R_FrameTraceColumnName( const std::string &s ) {
	std::string out = "gpu:";
	for ( size_t i = 0; i < s.size(); i++ ) {
		const char ch = s[i];
		out += ( ch == ',' || ch == '"' || ch == '\n' ) ? '_' : ch;
	}
	return out;
}

void R_FrameTraceEnd( const char *csvPath ) {
	const bool wasOn = g_frameTraceOn;
	g_frameTraceOn = false;
	if ( !wasOn || csvPath == NULL || s_cpuRows.empty() ) {
		s_cpuRows.clear(); s_gpuRows.clear(); s_gpuCells.clear(); s_gpuColumns.clear();
		return;
	}
	idFile *f = fileSystem->OpenFileWrite( csvPath );
	if ( f == NULL ) {
		common->Warning( "r_frameTrace: cannot write %s", csvPath );
		s_cpuRows.clear(); s_gpuRows.clear(); s_gpuCells.clear(); s_gpuColumns.clear();
		return;
	}
	// header
	idStr line = "frame,wall_ms,fe_ms,be_ms,turn_deg,move,view_lights,view_entities,draw_calls";
	for ( int s = 0; s < FTS_NUM; s++ ) {
		line += va( ",%s_ms,%s_n", s_slotNames[s], s_slotNames[s] );
	}
	line += ",gpu_ms";
	for ( size_t c = 0; c < s_gpuColumns.size(); c++ ) {
		line += ",";
		line += R_FrameTraceColumnName( s_gpuColumns[c] ).c_str();
	}
	line += "\n";
	f->Write( line.c_str(), line.Length() );

	// the GPU rows arrive in frame order (a few frames late), so one forward walk joins them
	std::vector<float> cols( s_gpuColumns.size() );
	size_t g = 0;
	int gpuJoined = 0;
	for ( size_t r = 0; r < s_cpuRows.size(); r++ ) {
		const frameTraceCpuRow_t &c = s_cpuRows[r];
		line = va( "%d,%.3f,%.3f,%.3f,%.3f,%.2f,%d,%d,%d", c.frame, c.wallMs, c.frontEndMs, c.backEndMs, c.turnDeg, c.moveUnits,
			c.viewLights, c.viewEntities, c.drawCalls );
		for ( int s = 0; s < FTS_NUM; s++ ) {
			line += va( ",%.3f,%d", c.slotMs[s], c.slotCount[s] );
		}
		while ( g < s_gpuRows.size() && s_gpuRows[g].frame < c.frame ) {
			g++;
		}
		if ( g < s_gpuRows.size() && s_gpuRows[g].frame == c.frame ) {
			const frameTraceGpuRow_t &gr = s_gpuRows[g];
			std::fill( cols.begin(), cols.end(), 0.0f );
			for ( int k = gr.first; k < gr.first + gr.count; k++ ) {
				cols[s_gpuCells[k].column] = s_gpuCells[k].ms;
			}
			line += va( ",%.4f", gr.frameMs );
			for ( size_t k = 0; k < cols.size(); k++ ) {
				line += va( ",%.4f", cols[k] );
			}
			gpuJoined++;
		} else {
			line += ",";		// no GPU sample for this frame (timer off, or the last in-flight frames)
			for ( size_t k = 0; k < cols.size(); k++ ) {
				line += ",";
			}
		}
		line += "\n";
		f->Write( line.c_str(), line.Length() );
	}
	fileSystem->CloseFile( f );
	common->Printf( "r_frameTrace: %d frames (%d with GPU passes, %d pass columns) -> %s (fs_savepath)\n",
		(int)s_cpuRows.size(), gpuJoined, (int)s_gpuColumns.size(), csvPath );
	s_cpuRows.clear(); s_gpuRows.clear(); s_gpuCells.clear(); s_gpuColumns.clear();
}
