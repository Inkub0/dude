/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey (2006) beam decls - see DeclBeam.h. DUDE's own parser for the grammar the retail
// beams/*.beam files use (Prey's engine code is not available, and per docs/prey-port.md
// decision 5 a reconstruction would be reference only).

#include "sys/platform.h"
#include "idlib/Lexer.h"
#include "framework/Common.h"
#include "framework/DeclLenient.h"
#include "renderer/Material.h"

#include "framework/DeclBeam.h"

/*
================
Beam_ParseVector

"( x, y, z )": commas optional, numbers may carry an f suffix (the lexer takes it)
================
*/
static bool Beam_ParseVector( idLexer &src, idVec3 &v ) {
	if ( !src.ExpectTokenString( "(" ) ) {
		return false;
	}
	for ( int i = 0; i < 3; i++ ) {
		v[i] = src.ParseFloat();
		idToken token;
		if ( src.ReadToken( &token ) && token != "," ) {
			src.UnreadToken( &token );
		}
	}
	return src.ExpectTokenString( ")" ) != 0;
}

static const struct {
	const char *		name;
	beamCommandType_t	type;
	int					args;		// 0: none, 1: node + offset, 2: node + offset + phase, 3: offset
} beamCommands[] = {
	{ "SplineLinearToTarget",	BEAMCMD_SPLINE_LINEAR_TO_TARGET,	0 },
	{ "SplineArcToTarget",		BEAMCMD_SPLINE_ARC_TO_TARGET,		0 },
	{ "SplineAdd",				BEAMCMD_SPLINE_ADD,					1 },
	{ "SplineAddSin",			BEAMCMD_SPLINE_ADD_SIN,				2 },
	{ "SplineAddSinTime",		BEAMCMD_SPLINE_ADD_SIN_TIME,		2 },
	{ "SplineAddSinTimeScaled",	BEAMCMD_SPLINE_ADD_SIN_TIME_SCALED,	2 },
	{ "ConvertSplineToNodes",	BEAMCMD_CONVERT_SPLINE_TO_NODES,	0 },
	{ "NodeLinearToTarget",		BEAMCMD_NODE_LINEAR_TO_TARGET,		0 },
	{ "NodeElectric",			BEAMCMD_NODE_ELECTRIC,				3 },
};

/*
================
idDeclBeam::idDeclBeam
================
*/
idDeclBeam::idDeclBeam( void ) {
	numNodes = 0;
	numBeams = 0;
	for ( int i = 0; i < BEAM_MAX_BEAMS; i++ ) {
		beams[i].material = NULL;
		beams[i].thickness = 0.0f;
		beams[i].flat = false;
		beams[i].taperEnds = false;
		beams[i].quadMaterial[0] = beams[i].quadMaterial[1] = NULL;
		beams[i].quadSize[0] = beams[i].quadSize[1] = 0.0f;
	}
}

/*
================
idDeclBeam::Size
================
*/
size_t idDeclBeam::Size( void ) const {
	return sizeof( idDeclBeam );
}

/*
================
idDeclBeam::DefaultDefinition
================
*/
const char *idDeclBeam::DefaultDefinition( void ) const {
	return
		"{\n"
	"\t"	"numNodes 2\n"
	"\t"	"numBeams 1\n"
	"\t"	"_default {\n"
	"\t\t"		"thickness 4\n"
	"\t\t"		"NodeLinearToTarget\n"
	"\t"	"}\n"
		"}";
}

/*
================
idDeclBeam::FreeData
================
*/
void idDeclBeam::FreeData( void ) {
	numNodes = 0;
	numBeams = 0;
	for ( int i = 0; i < BEAM_MAX_BEAMS; i++ ) {
		beams[i].material = NULL;
		beams[i].thickness = 0.0f;
		beams[i].flat = false;
		beams[i].taperEnds = false;
		beams[i].quadMaterial[0] = beams[i].quadMaterial[1] = NULL;
		beams[i].quadSize[0] = beams[i].quadSize[1] = 0.0f;
		beams[i].commands.Clear();
	}
}

/*
================
idDeclBeam::ParseBeam

One "<material> { ... }" block, its opening brace already read. A keyword nobody knows is
skipped with a warning: a Prey-only decl type has no retail rule to keep (decl_skipUnknown is
for the retail parsers).
================
*/
bool idDeclBeam::ParseBeam( idLexer &src, beamDef_t &beam ) {
	idToken token;
	while ( src.ReadToken( &token ) ) {
		if ( token == "}" ) {
			return true;
		}
		if ( !token.Icmp( "thickness" ) ) {
			beam.thickness = src.ParseFloat();
		} else if ( !token.Icmp( "taperEnds" ) ) {
			beam.taperEnds = src.ParseInt() != 0;
		} else if ( !token.Icmp( "flat" ) ) {
			beam.flat = src.ParseInt() != 0;
		} else if ( !token.Icmp( "quadOriginShader" ) || !token.Icmp( "quadEndShader" ) ) {
			const int end = !token.Icmp( "quadEndShader" ) ? 1 : 0;
			if ( src.ReadToken( &token ) ) {
				beam.quadMaterial[end] = declManager->FindMaterial( token );
			}
		} else if ( !token.Icmp( "quadOriginSize" ) || !token.Icmp( "quadEndSize" ) ) {
			const int end = !token.Icmp( "quadEndSize" ) ? 1 : 0;
			beam.quadSize[end] = src.ParseFloat();
		} else {
			int c;
			for ( c = 0; c < (int)( sizeof( beamCommands ) / sizeof( beamCommands[0] ) ); c++ ) {
				if ( !token.Icmp( beamCommands[c].name ) ) {
					break;
				}
			}
			if ( c == (int)( sizeof( beamCommands ) / sizeof( beamCommands[0] ) ) ) {
				src.Warning( "unknown beam keyword '%s' in '%s': SKIPPED, the rest of the beam is kept", token.c_str(), GetName() );
				Decl_SkipValuesOnLine( src );
				continue;
			}
			beamCommand_t cmd;
			cmd.type = beamCommands[c].type;
			cmd.index = 0;
			cmd.offset.Zero();
			cmd.phase.Zero();
			bool ok = true;
			switch ( beamCommands[c].args ) {
				case 1:
					cmd.index = src.ParseInt();
					ok = Beam_ParseVector( src, cmd.offset );
					break;
				case 2:
					cmd.index = src.ParseInt();
					ok = Beam_ParseVector( src, cmd.offset ) && Beam_ParseVector( src, cmd.phase );
					break;
				case 3:
					ok = Beam_ParseVector( src, cmd.offset );
					break;
				default:
					break;
			}
			if ( !ok ) {
				return false;
			}
			beam.commands.Append( cmd );
		}
	}
	src.Warning( "beam '%s': unexpected end of file in a beam block", GetName() );
	return false;
}

/*
================
idDeclBeam::Parse
================
*/
bool idDeclBeam::Parse( const char *text, const int textLength ) {
	idLexer src;
	idToken token;

	src.LoadMemory( text, textLength, GetFileName(), GetLineNum() );
	src.SetFlags( DECL_LEXER_FLAGS );
	src.SkipUntilString( "{" );

	int beam = 0;
	while ( src.ReadToken( &token ) ) {
		if ( token == "}" ) {
			break;
		}
		if ( !token.Icmp( "numNodes" ) ) {
			numNodes = src.ParseInt();
			continue;
		}
		if ( !token.Icmp( "numBeams" ) ) {
			numBeams = src.ParseInt();
			continue;
		}
		// anything else names a beam's material, its block follows
		idToken brace;
		if ( src.ReadToken( &brace ) && brace == "{" ) {
			if ( beam >= BEAM_MAX_BEAMS ) {
				src.Warning( "beam '%s': more than %d beams, the rest skipped", GetName(), BEAM_MAX_BEAMS );
				src.SkipBracedSection( false );
				continue;
			}
			beams[beam].material = declManager->FindMaterial( token );
			if ( !ParseBeam( src, beams[beam] ) ) {
				MakeDefault();
				return false;
			}
			beam++;
			continue;
		}
		src.UnreadToken( &brace );
		src.Warning( "unknown beam keyword '%s' in '%s': SKIPPED, the rest of the beam is kept", token.c_str(), GetName() );
		Decl_SkipValuesOnLine( src );
	}

	if ( beam != numBeams ) {
		src.Warning( "beam '%s': numBeams says %d, %d beam blocks follow", GetName(), numBeams, beam );
		numBeams = beam;
	}
	if ( numNodes < 2 || numNodes > BEAM_MAX_NODES ) {
		src.Warning( "beam '%s': numNodes %d, kept within 2..%d", GetName(), numNodes, BEAM_MAX_NODES );
		numNodes = idMath::ClampInt( 2, BEAM_MAX_NODES, numNodes );
	}
	if ( src.HadError() ) {
		MakeDefault();
		return false;
	}
	return true;
}
