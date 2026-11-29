/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey (2006) beam decls, beams/*.beam (docs/prey-port.md 3.6). Engine-only: no game
// library includes this. Prey's beam render model draws these (P3) and its game library spawns
// them (P5); until then they are parsed so lintDecls covers them.
//
// Grammar, as the retail files write it:
//
//	beam <name> {
//		numNodes	<n>			// spline nodes per beam
//		numBeams	<n>			// beam blocks that follow, at most BEAM_MAX_BEAMS
//		<material> {			// one beam
//			thickness	<f>
//			taperEnds	<0|1>
//			flat		<0|1>		// not view-facing
//			quadOriginShader <material>	quadOriginSize <f>	// sprite at the start
//			quadEndShader	<material>	quadEndSize	<f>	// sprite at the end
//			<command> ...			// how the nodes move, in order: see beamCommand_t
//		}
//	}

#ifndef __DECL_BEAM_H__
#define __DECL_BEAM_H__

#include "framework/DeclManager.h"

class idMaterial;

const int BEAM_MAX_BEAMS = 8;
const int BEAM_MAX_NODES = 32;		// nodes per beam (Prey's hhBeamNodes_t)

typedef enum {
	BEAMCMD_SPLINE_LINEAR_TO_TARGET,		// SplineLinearToTarget
	BEAMCMD_SPLINE_ARC_TO_TARGET,			// SplineArcToTarget
	BEAMCMD_SPLINE_ADD,						// SplineAdd <node> ( offset )
	BEAMCMD_SPLINE_ADD_SIN_TIME,			// SplineAddSinTime <node> ( offset ) ( phase )
	BEAMCMD_SPLINE_ADD_SIN_TIME_SCALED,		// SplineAddSinTimeScaled <node> ( offset ) ( phase )
	BEAMCMD_CONVERT_SPLINE_TO_NODES,		// ConvertSplineToNodes
	BEAMCMD_NODE_LINEAR_TO_TARGET,			// NodeLinearToTarget
	BEAMCMD_NODE_ELECTRIC,					// NodeElectric ( offset )
	BEAMCMD_SPLINE_ADD_SIN					// SplineAddSin <node> ( offset ) ( phase ): the sine at a fixed phase
											// (Prey's game has it; no retail beam uses it)
} beamCommandType_t;

typedef struct {
	beamCommandType_t	type;
	int					index;			// the spline control or node it acts on
	idVec3				offset;
	idVec3				phase;
} beamCommand_t;

typedef struct {
	const idMaterial *	material;
	float				thickness;
	bool				flat;
	bool				taperEnds;
	const idMaterial *	quadMaterial[2];	// [0] origin, [1] end; NULL = none
	float				quadSize[2];
	idList<beamCommand_t> commands;
} beamDef_t;

class idDeclBeam : public idDecl {
public:
							idDeclBeam( void );

	virtual size_t			Size( void ) const;
	virtual const char *	DefaultDefinition( void ) const;
	virtual bool			Parse( const char *text, const int textLength );
	virtual void			FreeData( void );

	int						numNodes;
	int						numBeams;
	beamDef_t				beams[BEAM_MAX_BEAMS];

private:
	bool					ParseBeam( idLexer &src, beamDef_t &beam );
};

#endif /* !__DECL_BEAM_H__ */
