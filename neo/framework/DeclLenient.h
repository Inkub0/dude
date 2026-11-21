/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: what the engine's decl parsers (materials, particles, sound shaders) share for keywords
// they do not know. Engine-only: no game library includes this.
//
// Retail Doom 3 and Quake 4 give up on such a decl and default it - a material draws nothing, a
// particle draws squares, a sound shader plays the default sound. That stays the rule unless the
// player sets decl_skipUnknown 1 (opt-in, a fidelity change), which skips the keyword and its
// values instead. Either way the warning names the keyword, the decl, its file and line, and
// what was done (user, 2026-11-21: "warnings should not stop anything").

#ifndef __DECL_LENIENT_H__
#define __DECL_LENIENT_H__

class idLexer;
class idCVar;

extern idCVar decl_skipUnknown;		// framework/DeclManager.cpp

// Skips the values after a keyword: the rest of its line, and the next line too while a line
// ends with a comma ("fragmentParm 5 a,\n b"), but never a brace.
void Decl_SkipValuesOnLine( idLexer &src );

#endif /* !__DECL_LENIENT_H__ */
