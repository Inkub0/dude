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

#ifndef __DECLFX_H__
#define __DECLFX_H__

#include "idlib/containers/List.h"
#include "idlib/math/Matrix.h"
#include "idlib/Str.h"
#include "framework/DeclManager.h"

/*
===============================================================================

	idDeclFX

===============================================================================
*/

enum {
	FX_LIGHT,
	FX_PARTICLE,
	FX_DECAL,
	FX_MODEL,
	FX_SOUND,
	FX_SHAKE,
	FX_ATTACHLIGHT,
	FX_ATTACHENTITY,
	FX_LAUNCH,
	FX_SHOCKWAVE
};

//
// single fx structure
//
typedef struct {
	int						type;
	int						sibling;

	idStr					data;
	idStr					name;
	idStr					fire;

	float					delay;
	float					duration;
	float					restart;
	float					size;
	float					fadeInTime;
	float					fadeOutTime;
	float					shakeTime;
	float					shakeAmplitude;
	float					shakeDistance;
	float					shakeImpulse;
	float					lightRadius;
	float					rotate;
	float					random1;
	float					random2;

	idVec3					lightColor;
	idVec3					offset;
	idMat3					axis;

	bool					soundStarted;
	bool					shakeStarted;
	bool					shakeFalloff;
	bool					shakeIgnoreMaster;
	bool					bindParticles;
	bool					explicitAxis;
	bool					noshadows;
	bool					particleTrackVelocity;
	bool					trackOrigin;
} idFXSingleAction;

//
// grouped fx structures
//
// DUDE: Prey's per-action orientation (its game library reads it as its fxAxis, prey/GamePrey.h):
// "useAxis" names which axis the action's effect takes - the entity's, the hit surface's normal,
// the bounce, the incoming direction, or the action's own "axis" vector as given (customlocal)
enum {
	FXAXIS_PREY_CURRENT = 0,
	FXAXIS_PREY_NORMAL,
	FXAXIS_PREY_BOUNCE,
	FXAXIS_PREY_INCOMING,
	FXAXIS_PREY_CUSTOMLOCAL
};

typedef struct {
	int						useAxis;			// FXAXIS_PREY_*
	idVec3					dir;				// the action's "axis" vector, normalized (zero without one)
} fxActionPrey_t;

class idDeclFX : public idDecl {
public:
	virtual size_t			Size( void ) const;
	virtual const char *	DefaultDefinition( void ) const;
	virtual bool			Parse( const char *text, const int textLength );
	virtual void			FreeData( void );
	virtual void			Print( void ) const;
	virtual void			List( void ) const;

	idList<idFXSingleAction>events;
	idStr					joint;

	// DUDE (appended: the decl manager allocates decls, so what a dhewm3 game library reads keeps its
	// place): Prey's orientation of each event, events[i]'s in preyActions[i]; empty for other titles
	idList<fxActionPrey_t>	preyActions;
							// an event's, found by its place in events (the current axis for none)
	const fxActionPrey_t &	PreyActionFor( const idFXSingleAction &action ) const {
								static const fxActionPrey_t none = { FXAXIS_PREY_CURRENT, idVec3( 0.0f, 0.0f, 0.0f ) };
								const int i = (int)( &action - events.Ptr() );
								return ( events.Num() > 0 && i >= 0 && i < preyActions.Num() ) ? preyActions[i] : none;
							}

private:
	void					ParseSingleFXAction( idLexer &src, idFXSingleAction& FXAction, fxActionPrey_t &prey );
};

#endif /* !__DECLFX_H__ */
