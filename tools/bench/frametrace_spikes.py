#!/usr/bin/env python3
"""What the slow frames of a timeDemo spent their time on (r_frameTrace, docs/benchmark.md "Frame trace").

Usage: frametrace_spikes.py <bench result dir | run dir | *-frames.csv> [...] [--top N] [--threshold X]

Reads every <demo>-<stamp>-frames.csv (a bench result dir: each run's sandbox/save/*/benchmarks/) and prints, per file:
  - the frame-time picture: median, 1% low, how many frames are slow (wall >= the 99th percentile, the 1%-low frames)
  - the TURN test: frames bucketed by how fast the camera turned; are the slow frames the turning ones?
  - what GREW in the slow frames, against the same columns in their neighbourhood (the median of the 60 frames around,
    slow ones excluded): CPU steps, waits, events, and the GPU passes (leaves of the scope tree, so a parent and its
    children are not counted twice). A wall spike in frame N can come from the GPU work of N, N-1 or N-2 (the frame fence
    waits on the slot recorded two frames earlier), so each slow frame takes the worst of those three GPU rows.
  - the worst frames, one line each

Stdlib only.
"""
import csv
import glob
import os
import statistics
import sys

NEIGHBOURS = 30				# frames each side for a column's local baseline
GPU_LAG = 2					# FRAMES_IN_FLIGHT: a frame's wall time can carry the GPU work of up to 2 frames before it


def find_csvs( paths ):
	out = []
	for p in paths:
		if os.path.isfile( p ) and p.endswith( '.csv' ):
			out.append( p )
		elif os.path.isdir( p ):
			out += sorted( glob.glob( os.path.join( p, '**', 'benchmarks', '*-frames.csv' ), recursive=True ) )
	return out


def run_label( path ):
	# <OUT>/run-05-C/sandbox/save/base/benchmarks/demo1-...-frames.csv -> run-05-C (variant C)
	parts = path.split( os.sep )
	for i, part in enumerate( parts ):
		if part.startswith( 'run-' ):
			desc = ''
			meta = os.path.join( os.sep.join( parts[:i] ), 'meta.txt' )
			var = part.rsplit( '-', 1 )[-1]
			if os.path.exists( meta ):
				for line in open( meta ):
					if line.startswith( 'variant %s: ' % var ):
						desc = line.split( ': ', 1 )[1].split( '  [' )[0].strip()
			return '%s  %s' % ( part, desc )
	return os.path.basename( path )


def load( path ):
	with open( path, newline='' ) as f:
		r = csv.reader( f )
		header = next( r )
		rows = []
		for rec in r:
			row = {}
			for k, v in zip( header, rec ):
				if v == '':
					row[k] = None
				else:
					try:
						row[k] = float( v )
					except ValueError:
						row[k] = None
			rows.append( row )
	return header, rows


def pct( sorted_vals, p ):
	if not sorted_vals:
		return 0.0
	i = int( p * ( len( sorted_vals ) - 1 ) + 0.5 )
	return sorted_vals[max( 0, min( len( sorted_vals ) - 1, i ) )]


def local_baseline( rows, col, i, slow ):
	vals = []
	for j in range( max( 0, i - NEIGHBOURS ), min( len( rows ), i + NEIGHBOURS + 1 ) ):
		if j in slow:
			continue
		v = rows[j].get( col )
		if v is not None:
			vals.append( v )
	return statistics.median( vals ) if vals else 0.0


def analyse( path, top, threshold ):
	header, rows = load( path )
	if len( rows ) < 50:
		print( '%s: only %d frames, skipped\n' % ( path, len( rows ) ) )
		return
	walls = [r['wall_ms'] for r in rows]
	sw = sorted( walls )
	median = statistics.median( walls )
	p99 = pct( sw, 0.99 )
	limit = threshold if threshold else p99
	slow = set( i for i, w in enumerate( walls ) if w >= limit )
	have_gpu = sum( 1 for r in rows if r.get( 'gpu_ms' ) is not None )
	gpu_cols = [h for h in header if h.startswith( 'gpu:' )]
	# leaves of the scope tree: no other column is a child of it
	leaves = [c for c in gpu_cols if not any( o != c and o.startswith( c + '/' ) for o in gpu_cols )]
	cpu_cols = ['fe_ms', 'be_ms'] + [h for h in header if h.endswith( '_ms' ) and ( h.startswith( 'fe.' ) or h.startswith( 'be.' )
		or h.startswith( 'wait.' ) or h.startswith( 'ev.' ) )]
	ev_cols = [h for h in header if h.startswith( 'ev.' ) and h.endswith( '_n' )]

	print( '=' * 100 )
	print( run_label( path ) )
	print( path )
	print( '%d frames (%d with GPU passes, %d pass columns)  median %.2f ms (%.0f fps)  99th pct %.2f ms (1%% low %.1f fps)  '
		'max %.1f ms' % ( len( rows ), have_gpu, len( gpu_cols ), median, 1000 / median, p99, 1000 / p99, sw[-1] ) )
	print( 'slow frames (wall >= %.2f ms): %d' % ( limit, len( slow ) ) )

	# ---- the turn test
	turn_rate = []		# deg/s
	for r in rows:
		w = r['wall_ms'] or 1.0
		turn_rate.append( ( r.get( 'turn_deg' ) or 0.0 ) * 1000.0 / w )
	srt = sorted( turn_rate )
	edges = [pct( srt, q ) for q in ( 0.5, 0.75, 0.9, 0.97 )]
	names = ['still..p50', 'p50..p75', 'p75..p90', 'p90..p97', 'fastest 3%']
	buckets = [[] for _ in names]
	for i, tr in enumerate( turn_rate ):
		b = sum( 1 for e in edges if tr > e )
		buckets[b].append( i )
	print( '\nturn test: frames bucketed by camera turn rate (deg/s); a turn-driven spike shows as a rising slow share' )
	print( '  %-12s %8s %8s %10s %10s %10s %9s' % ( 'bucket', 'deg/s<=', 'frames', 'wall med', 'wall p99', 'gpu med', 'slow %' ) )
	for k, idx in enumerate( buckets ):
		if not idx:
			continue
		wv = sorted( walls[i] for i in idx )
		gv = [rows[i]['gpu_ms'] for i in idx if rows[i].get( 'gpu_ms' ) is not None]
		hi = edges[k] if k < len( edges ) else max( turn_rate )
		ns = sum( 1 for i in idx if i in slow )
		print( '  %-12s %8.0f %8d %10.2f %10.2f %10s %8.1f%%' % ( names[k], hi, len( idx ), statistics.median( wv ), pct( wv, 0.99 ),
			'%.2f' % statistics.median( gv ) if gv else '-', 100.0 * ns / len( idx ) ) )

	if not slow:
		return

	# ---- what grew in the slow frames
	excess = {}
	gpu_excess = {}
	gpu_frame_excess = []
	wall_excess = []
	events_in_slow = {c: 0 for c in ev_cols}
	worst = sorted( slow, key=lambda i: -walls[i] )
	per_frame = {}
	for i in slow:
		wall_excess.append( walls[i] - local_baseline( rows, 'wall_ms', i, slow ) )
		for c in cpu_cols:
			v = rows[i].get( c )
			if v is None:
				continue
			excess.setdefault( c, [] ).append( v - local_baseline( rows, c, i, slow ) )
		for c in ev_cols:
			if ( rows[i].get( c ) or 0 ) > 0:
				events_in_slow[c] += 1
		# the GPU row among N-2..N whose frame time grew most
		best = None
		for j in range( max( 0, i - GPU_LAG ), i + 1 ):
			g = rows[j].get( 'gpu_ms' )
			if g is None:
				continue
			e = g - local_baseline( rows, 'gpu_ms', j, slow )
			if best is None or e > best[1]:
				best = ( j, e )
		pf = {'gpu': None, 'top': []}
		if best is not None:
			j, e = best
			gpu_frame_excess.append( e )
			pf['gpu'] = ( j - i, e )
			tops = []
			for c in leaves:
				v = rows[j].get( c )
				if v is None:
					continue
				d = v - local_baseline( rows, c, j, slow )
				gpu_excess.setdefault( c, [] ).append( d )
				tops.append( ( d, c ) )
			tops.sort( reverse=True )
			pf['top'] = tops[:3]
		per_frame[i] = pf

	n = len( slow )
	print( '\nwhat grew in the %d slow frames (mean excess over each frame\'s neighbourhood, ms):' % n )
	print( '  wall %+.2f   GPU frame (worst of N-2..N) %+.2f' % ( statistics.mean( wall_excess ),
		statistics.mean( gpu_frame_excess ) if gpu_frame_excess else float( 'nan' ) ) )
	rows_cpu = sorted( ( ( statistics.mean( v ), c ) for c, v in excess.items() ), reverse=True )
	print( '  CPU (frontend / backend / waits / events):' )
	for m, c in rows_cpu[:top]:
		if abs( m ) < 0.05:
			continue
		print( '    %-28s %+7.2f' % ( c[:-3] if c.endswith( '_ms' ) else c, m ) )
	rows_gpu = sorted( ( ( statistics.mean( v ), c ) for c, v in gpu_excess.items() ), reverse=True )
	print( '  GPU passes (leaves):' )
	for m, c in rows_gpu[:top]:
		if abs( m ) < 0.02:
			continue
		print( '    %-60s %+7.3f' % ( c[4:], m ) )
	ev = [( k, v ) for k, v in events_in_slow.items() if v > 0]
	if ev:
		print( '  slow frames with an event: ' + ', '.join( '%s %d' % ( k[:-2], v ) for k, v in ev ) )

	print( '\nworst %d frames:' % min( top, len( worst ) ) )
	for i in worst[:top]:
		r = rows[i]
		waits = ' '.join( '%s %.1f' % ( c[5:-3], r[c] ) for c in cpu_cols if c.startswith( 'wait.' ) and ( r.get( c ) or 0 ) >= 0.5 )
		evs = ' '.join( '%s %d' % ( c[3:-2], r[c] ) for c in ev_cols if ( r.get( c ) or 0 ) > 0 )
		pf = per_frame.get( i, {} )
		g = ''
		if pf.get( 'gpu' ):
			lag, e = pf['gpu']
			g = 'gpu[%+d] %+.1f: %s' % ( lag, e, ', '.join( '%s %+.2f' % ( c[4:].rsplit( '/', 1 )[-1], d ) for d, c in pf['top'] if d > 0.05 ) )
		print( '  frame %6d  wall %6.1f  fe %5.1f  be %5.1f  turn %5.1f deg  %s%s%s' % ( int( r['frame'] ), r['wall_ms'],
			r.get( 'fe_ms' ) or 0, r.get( 'be_ms' ) or 0, r.get( 'turn_deg' ) or 0, g,
			( '  waits: ' + waits ) if waits else '', ( '  events: ' + evs ) if evs else '' ) )
	print()


def main():
	args = [a for a in sys.argv[1:]]
	top = 12
	threshold = None
	if '--top' in args:
		k = args.index( '--top' ); top = int( args[k + 1] ); del args[k:k + 2]
	if '--threshold' in args:
		k = args.index( '--threshold' ); threshold = float( args[k + 1] ); del args[k:k + 2]
	if not args:
		print( __doc__ )
		sys.exit( 1 )
	csvs = find_csvs( args )
	if not csvs:
		print( 'no *-frames.csv under %s (was r_frameTrace 1 set?)' % ' '.join( args ) )
		sys.exit( 1 )
	for p in csvs:
		analyse( p, top, threshold )


if __name__ == '__main__':
	main()
