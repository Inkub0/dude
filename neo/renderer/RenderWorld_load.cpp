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

#include "sys/platform.h"
#include "framework/Session.h"
#include "renderer/ModelManager.h"
#include "renderer/RenderWorld_local.h"

#include "renderer/tr_local.h"

/*
================
idRenderWorldLocal::FreeWorld
================
*/
void idRenderWorldLocal::FreeWorld() {
	int i;

	// this will free all the lightDefs and entityDefs
	FreeDefs();

	// free all the portals and check light/model references
	for ( i = 0 ; i < numPortalAreas ; i++ ) {
		portalArea_t	*area;
		portal_t		*portal, *nextPortal;

		area = &portalAreas[i];
		for ( portal = area->portals ; portal ; portal = nextPortal ) {
			nextPortal = portal->next;
			delete portal->w;
			R_StaticFree( portal );
		}

		// there shouldn't be any remaining lightRefs or entityRefs
		if ( area->lightRefs.areaNext != &area->lightRefs ) {
			common->Error( "FreeWorld: unexpected remaining lightRefs" );
		}
		if ( area->entityRefs.areaNext != &area->entityRefs ) {
			common->Error( "FreeWorld: unexpected remaining entityRefs" );
		}
	}

	if ( portalAreas ) {
		R_StaticFree( portalAreas );
		portalAreas = NULL;
		numPortalAreas = 0;
		R_StaticFree( areaScreenRect );
		areaScreenRect = NULL;
	}

	if ( doublePortals ) {
		R_StaticFree( doublePortals );
		doublePortals = NULL;
		numInterAreaPortals = 0;
	}
	areaSkies.Clear();
	portalSkyCameraSet = false;		// DUDE: the game sets it again for the new map
	portalSkyEntities.Clear();
	appendedMapName.Clear();
	FreePreyGamePortals();

	if ( areaNodes ) {
		R_StaticFree( areaNodes );
		areaNodes = NULL;
	}

	// free all the inline idRenderModels
	for ( i = 0 ; i < localModels.Num() ; i++ ) {
		renderModelManager->RemoveModel( localModels[i] );
		delete localModels[i];
	}
	localModels.Clear();

	areaReferenceAllocator.Shutdown();
	interactionAllocator.Shutdown();
	areaNumRefAllocator.Shutdown();

	mapName = "<FREED>";
}

/*
================
idRenderWorldLocal::TouchWorldModels
================
*/
void idRenderWorldLocal::TouchWorldModels( void ) {
	int i;

	for ( i = 0 ; i < localModels.Num() ; i++ ) {
		renderModelManager->CheckModel( localModels[i]->Name() );
	}
}

/*
================
idRenderWorldLocal::ParseModel
================
*/
idRenderModel *idRenderWorldLocal::ParseModel( idLexer *src ) {
	idRenderModel	*model;
	idToken			token;
	int				i, j;
	srfTriangles_t	*tri;
	modelSurface_t	surf;

	src->ExpectTokenString( "{" );

	// parse the name
	src->ExpectAnyToken( &token );

	// DUDE: an appended map's areas follow the level's (AppendProcFile)
	if ( procAreaOffset >= 0 && !token.Icmpn( "_area", 5 ) ) {
		token = va( "_area%i", procAreaOffset + atoi( token.c_str() + 5 ) );
	}

	model = renderModelManager->AllocModel();
	model->InitEmpty( token );

	int numSurfaces = src->ParseInt();
	if ( numSurfaces < 0 ) {
		src->Error( "R_ParseModel: bad numSurfaces" );
	}

	// DUDE: a Quake 4 area model names the area's sky after its surface count:
	// "_area0" /* numSurfaces = */ 1 /* sky */ 0
	idToken skyToken;
	if ( procVersion >= 4 && src->PeekTokenType( TT_NUMBER, 0, &skyToken ) ) {
		const int sky = src->ParseInt();
		if ( !idStr::Icmpn( model->Name(), "_area", 5 ) ) {
			const int area = atoi( model->Name() + 5 );
			if ( area >= 0 ) {
				while ( areaSkies.Num() <= area ) {
					areaSkies.Append( 0 );
				}
				areaSkies[area] = sky;
			}
		}
	}

	for ( i = 0 ; i < numSurfaces ; i++ ) {
		src->ExpectTokenString( "{" );

		src->ExpectAnyToken( &token );

		surf.shader = declManager->FindMaterial( token );

		((idMaterial*)surf.shader)->AddReference();

		tri = R_AllocStaticTriSurf();
		surf.geometry = tri;

		tri->numVerts = src->ParseInt();
		tri->numIndexes = src->ParseInt();

		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		for ( j = 0 ; j < tri->numVerts ; j++ ) {
			float	vec[8];

			// ( x y z s t nx ny nz ), as Parse1DMatrix( 8 ) reads it; DUDE: a Quake 4 .proc
			// may add the vertex colour, ( ... r g b a ) in 0-255. Raven's writer leaves the
			// colour out when it is the vertex default, and that default is BLACK, not white:
			// airdefense1 writes "255 255 255 255" on thousands of vertices and never a pure
			// black, while its terrain surfaces mix coloured and uncoloured vertices freely.
			// The terrain materials (textures/rock/*_to_*) weight their first layer by
			// vertexColor and the second by inverseVertexColor, so a white default showed the
			// rock layer everywhere and never the sand (the Reddit "blend maps" report).
			src->ExpectTokenString( "(" );
			for ( int k = 0; k < 8; k++ ) {
				vec[k] = src->ParseFloat();
			}
			if ( !src->CheckTokenString( ")" ) ) {
				for ( int k = 0; k < 4; k++ ) {
					tri->verts[j].color[k] = (byte)idMath::ClampInt( 0, 255, idMath::FtoiFast( src->ParseFloat() ) );
				}
				src->ExpectTokenString( ")" );
			} else if ( procVersion >= 4 ) {
				tri->verts[j].color[0] = tri->verts[j].color[1] = tri->verts[j].color[2] = 0;
				tri->verts[j].color[3] = 255;
			}

			tri->verts[j].xyz[0] = vec[0];
			tri->verts[j].xyz[1] = vec[1];
			tri->verts[j].xyz[2] = vec[2];
			tri->verts[j].st[0] = vec[3];
			tri->verts[j].st[1] = vec[4];
			tri->verts[j].normal[0] = vec[5];
			tri->verts[j].normal[1] = vec[6];
			tri->verts[j].normal[2] = vec[7];
		}

		R_AllocStaticTriSurfIndexes( tri, tri->numIndexes );
		for ( j = 0 ; j < tri->numIndexes ; j++ ) {
			tri->indexes[j] = src->ParseInt();
		}
		src->ExpectTokenString( "}" );

		// add the completed surface to the model
		model->AddSurface( surf );
	}

	src->ExpectTokenString( "}" );

	model->FinishSurfaces();

	return model;
}

/*
================
idRenderWorldLocal::ParseShadowModel
================
*/
idRenderModel *idRenderWorldLocal::ParseShadowModel( idLexer *src ) {
	idRenderModel	*model;
	idToken			token;
	int				j;
	srfTriangles_t	*tri;
	modelSurface_t	surf;

	src->ExpectTokenString( "{" );

	// parse the name
	src->ExpectAnyToken( &token );

	model = renderModelManager->AllocModel();
	model->InitEmpty( token );

	surf.shader = tr.defaultMaterial;

	tri = R_AllocStaticTriSurf();
	surf.geometry = tri;

	tri->numVerts = src->ParseInt();
	tri->numShadowIndexesNoCaps = src->ParseInt();
	tri->numShadowIndexesNoFrontCaps = src->ParseInt();
	tri->numIndexes = src->ParseInt();
	tri->shadowCapPlaneBits = src->ParseInt();

	R_AllocStaticTriSurfShadowVerts( tri, tri->numVerts );
	tri->bounds.Clear();
	for ( j = 0 ; j < tri->numVerts ; j++ ) {
		float	vec[8];

		src->Parse1DMatrix( 3, vec );
		tri->shadowVertexes[j].xyz[0] = vec[0];
		tri->shadowVertexes[j].xyz[1] = vec[1];
		tri->shadowVertexes[j].xyz[2] = vec[2];
		tri->shadowVertexes[j].xyz[3] = 1;		// no homogenous value

		tri->bounds.AddPoint( tri->shadowVertexes[j].xyz.ToVec3() );
	}

	R_AllocStaticTriSurfIndexes( tri, tri->numIndexes );
	for ( j = 0 ; j < tri->numIndexes ; j++ ) {
		tri->indexes[j] = src->ParseInt();
	}

	// add the completed surface to the model
	model->AddSurface( surf );

	src->ExpectTokenString( "}" );

	// we do NOT do a model->FinishSurfaceces, because we don't need sil edges, planes, tangents, etc.
//	model->FinishSurfaces();

	return model;
}

/*
================
idRenderWorldLocal::SetupAreaRefs
================
*/
void idRenderWorldLocal::SetupAreaRefs() {
	int		i;

	connectedAreaNum = 0;
	for ( i = 0 ; i < numPortalAreas ; i++ ) {
		portalAreas[i].areaNum = i;
		portalAreas[i].lightRefs.areaNext =
		portalAreas[i].lightRefs.areaPrev =
			&portalAreas[i].lightRefs;
		portalAreas[i].entityRefs.areaNext =
		portalAreas[i].entityRefs.areaPrev =
			&portalAreas[i].entityRefs;
	}
}

/*
================
idRenderWorldLocal::ParseInterAreaPortals
================
*/
void idRenderWorldLocal::ParseInterAreaPortals( idLexer *src ) {
	int i, j;

	src->ExpectTokenString( "{" );

	numPortalAreas = src->ParseInt();
	if ( numPortalAreas < 0 ) {
		src->Error( "R_ParseInterAreaPortals: bad numPortalAreas" );
		return;
	}
	portalAreas = (portalArea_t *)R_ClearedStaticAlloc( numPortalAreas * sizeof( portalAreas[0] ) );
	areaScreenRect = (idScreenRect *) R_ClearedStaticAlloc( numPortalAreas * sizeof( idScreenRect ) );

	// set the doubly linked lists
	SetupAreaRefs();

	numInterAreaPortals = src->ParseInt();
	if ( numInterAreaPortals < 0 ) {
		src->Error(  "R_ParseInterAreaPortals: bad numInterAreaPortals" );
		return;
	}

	doublePortals = (doublePortal_t *)R_ClearedStaticAlloc( numInterAreaPortals *
		sizeof( doublePortals [0] ) );

	for ( i = 0 ; i < numInterAreaPortals ; i++ ) {
		int		numPoints, a1, a2;
		idWinding	*w;
		portal_t	*p;

		numPoints = src->ParseInt();
		a1 = src->ParseInt();
		a2 = src->ParseInt();

		w = new idWinding( numPoints );
		w->SetNumPoints( numPoints );
		for ( j = 0 ; j < numPoints ; j++ ) {
			src->Parse1DMatrix( 3, (*w)[j].ToFloatPtr() );
			// no texture coordinates
			(*w)[j][3] = 0;
			(*w)[j][4] = 0;
		}

		// DUDE: Quake 4's optional portal fade, ( fadeImage distanceNear distanceFar ); the next
		// portal starts with a number, so a "(" here can only be this. The image's implicit
		// material ("blend blend", "colored") draws it - AddPortalFade
		if ( src->CheckTokenString( "(" ) ) {
			idToken image;
			src->ReadToken( &image );
			if ( image.Icmp( "_black" ) == 0 ) {
				// this engine generates _black with zero alpha (R_BlackImage), which "blend
				// blend" would never show: a black fade is the opaque white "_portalFade"
				// built-in tinted black by the shader parms, so only its alpha (255) counts.
				// Its own decl, as "_white" is sorted SS_GUI by the GUI device context and
				// "_flat" has alpha 128 unless image_useNormalCompression is 1.
				// Sorted just before the decals: every retail fade portal has a "sort decal"
				// glass pane in its plane, whose reflection stays on top of the darkened view
				// (the image's default SS_MEDIUM drew the fade over it). Below SS_DECAL, not
				// at it, so the decal-only paths (polygon offset, blood film) leave it alone;
				// set again on every load, since BeginLevelLoad purges the decl
				const idMaterial *fade = declManager->FindMaterial( "_portalFade" );
				fade->SetSort( SS_DECAL - 0.5f );
				doublePortals[i].fadeMaterial = fade;
				doublePortals[i].fadeColor.Zero();
			} else {
				doublePortals[i].fadeMaterial = declManager->FindMaterial( image );
				doublePortals[i].fadeColor.Set( 1.0f, 1.0f, 1.0f );
			}
			doublePortals[i].fadeNear = src->ParseFloat();
			doublePortals[i].fadeFar = src->ParseFloat();
			src->ExpectTokenString( ")" );
		}

		// add the portal to a1
		p = (portal_t *)R_ClearedStaticAlloc( sizeof( *p ) );
		p->intoArea = a2;
		p->doublePortal = &doublePortals[i];
		p->w = w;
		p->w->GetPlane( p->plane );

		p->next = portalAreas[a1].portals;
		portalAreas[a1].portals = p;

		doublePortals[i].portals[0] = p;

		// reverse it for a2
		p = (portal_t *)R_ClearedStaticAlloc( sizeof( *p ) );
		p->intoArea = a1;
		p->doublePortal = &doublePortals[i];
		p->w = w->Reverse();
		p->w->GetPlane( p->plane );

		p->next = portalAreas[a2].portals;
		portalAreas[a2].portals = p;

		doublePortals[i].portals[1] = p;
	}

	src->ExpectTokenString( "}" );
}

/*
================
idRenderWorldLocal::ParseNodes
================
*/
void idRenderWorldLocal::ParseNodes( idLexer *src ) {
	int			i;

	src->ExpectTokenString( "{" );

	numAreaNodes = src->ParseInt();
	if ( numAreaNodes < 0 ) {
		src->Error( "R_ParseNodes: bad numAreaNodes" );
	}
	areaNodes = (areaNode_t *)R_ClearedStaticAlloc( numAreaNodes * sizeof( areaNodes[0] ) );

	for ( i = 0 ; i < numAreaNodes ; i++ ) {
		areaNode_t	*node;

		node = &areaNodes[i];

		src->Parse1DMatrix( 4, node->plane.ToFloatPtr() );
		node->children[0] = src->ParseInt();
		node->children[1] = src->ParseInt();
	}

	src->ExpectTokenString( "}" );
}

/*
================
idRenderWorldLocal::CommonChildrenArea_r
================
*/
int idRenderWorldLocal::CommonChildrenArea_r( areaNode_t *node ) {
	int	nums[2];

	for ( int i = 0 ; i < 2 ; i++ ) {
		if ( node->children[i] <= 0 ) {
			nums[i] = -1 - node->children[i];
		} else {
			nums[i] = CommonChildrenArea_r( &areaNodes[ node->children[i] ] );
		}
	}

	// solid nodes will match any area
	if ( nums[0] == AREANUM_SOLID ) {
		nums[0] = nums[1];
	}
	if ( nums[1] == AREANUM_SOLID ) {
		nums[1] = nums[0];
	}

	int	common;
	if ( nums[0] == nums[1] ) {
		common = nums[0];
	} else {
		common = CHILDREN_HAVE_MULTIPLE_AREAS;
	}

	node->commonChildrenArea = common;

	return common;
}

/*
=================
idRenderWorldLocal::ClearWorld

Sets up for a single area world
=================
*/
void idRenderWorldLocal::ClearWorld() {
	numPortalAreas = 1;
	portalAreas = (portalArea_t *)R_ClearedStaticAlloc( sizeof( portalAreas[0] ) );
	areaScreenRect = (idScreenRect *) R_ClearedStaticAlloc( sizeof( idScreenRect ) );

	SetupAreaRefs();

	// even though we only have a single area, create a node
	// that has both children pointing at it so we don't need to
	//
	areaNodes = (areaNode_t *)R_ClearedStaticAlloc( sizeof( areaNodes[0] ) );
	areaNodes[0].plane[3] = 1;
	areaNodes[0].children[0] = -1;
	areaNodes[0].children[1] = -1;
}

/*
=================
idRenderWorldLocal::FreeDefs

dump all the interactions
=================
*/
void idRenderWorldLocal::FreeDefs() {
	int		i;

	generateAllInteractionsCalled = false;

	// invalidate cached def handles (emissive GUI lights): this world object survives
	// same-map reloads, so a pointer comparison alone can't detect that the defs are gone
	defsGeneration++;

	// drop cached shadow-map cubes: they are keyed to the light indices freed just
	// below, so a reloaded/new map would otherwise reuse those indices against stale
	// cubes (and leak their VRAM until eviction). This covers both world teardown and
	// the same-map reload path in InitFromMap, which frees the defs without FreeWorld.
	RB_RHI_FreeShadowCubeCache();

	if ( interactionTable ) {
		R_StaticFree( interactionTable );
		interactionTable = NULL;
	}

	// free all lightDefs
	for ( i = 0 ; i < lightDefs.Num() ; i++ ) {
		idRenderLightLocal	*light;

		light = lightDefs[i];
		if ( light && light->world == this ) {
			FreeLightDef( i );
			lightDefs[i] = NULL;
		}
	}

	// free all entityDefs
	for ( i = 0 ; i < entityDefs.Num() ; i++ ) {
		idRenderEntityLocal	*mod;

		mod = entityDefs[i];
		if ( mod && mod->world == this ) {
			FreeEntityDef( i );
			entityDefs[i] = NULL;
		}
	}
}

/*
=================
idRenderWorldLocal::InitFromMap

A NULL or empty name will make a world without a map model, which
is still useful for displaying a bare model
=================
*/
bool idRenderWorldLocal::InitFromMap( const char *name ) {
	idLexer *		src;
	idToken			token;
	idStr			filename;
	idRenderModel *	lastModel;

	// if this is an empty world, initialize manually
	if ( !name || !name[0] ) {
		FreeWorld();
		mapName.Clear();
		ClearWorld();
		return true;
	}

	// DG: this must be set to false somewhere as a default, here feels safe
	//     (it will be properly set in idRenderSystemLocal::EndLevelLoad())
	tr.allowNoSpecular = false;

	// load it
	filename = name;
	filename.SetFileExtension( PROC_FILE_EXT );

	// if we are reloading the same map, check the timestamp
	// and try to skip all the work
	ID_TIME_T currentTimeStamp;
	fileSystem->ReadFile( filename, NULL, &currentTimeStamp );

	// DUDE: and with the same map appended (SetAppendedMap)
	if ( name == mapName ) {
		if ( currentTimeStamp != FILE_NOT_FOUND_TIMESTAMP && currentTimeStamp == mapTimeStamp && appendMapRequest.Icmp( appendedMapName ) == 0 ) {
			common->Printf( "idRenderWorldLocal::InitFromMap: retaining existing map\n" );
			FreeDefs();
			TouchWorldModels();
			AddWorldModelEntities();
			ClearPortalStates();
			return true;
		}
		common->Printf( "idRenderWorldLocal::InitFromMap: timestamp has changed, reloading.\n" );
	}

	FreeWorld();

	src = new idLexer( filename, LEXFL_NOSTRINGCONCAT | LEXFL_NODOLLARPRECOMPILE );
	if ( !src->IsLoaded() ) {
		common->Printf( "idRenderWorldLocal::InitFromMap: %s not found\n", filename.c_str() );
		ClearWorld();
		return false;
	}


	mapName = name;
	mapTimeStamp = currentTimeStamp;

	// if we are writing a demo, archive the load command
	if ( session->writeDemo ) {
		WriteLoadMap();
	}

	// DUDE: Doom 3 writes "mapProcFile003"; Quake 4 writes PROC "4" and the map's CRC
	procVersion = 3;
	procMapCrc = 0;
	if ( !src->ReadToken( &token ) ) {
		token.Clear();
	}
	if ( !token.Icmp( "PROC" ) ) {
		idToken version, crc;
		if ( !src->ReadToken( &version ) || version != "4" || !src->ReadToken( &crc ) || crc.type != TT_NUMBER ) {
			common->Printf( "idRenderWorldLocal::InitFromMap: unsupported PROC version '%s'\n", version.c_str() );
			delete src;
			return false;
		}
		procVersion = 4;
		procMapCrc = crc.GetUnsignedIntValue();
	} else if ( token.Icmp( PROC_FILE_ID ) ) {
		common->Printf( "idRenderWorldLocal::InitFromMap: bad id '%s' instead of '%s'\n", token.c_str(), PROC_FILE_ID );
		delete src;
		return false;
	}

	// parse the file
	while ( 1 ) {
		if ( !src->ReadToken( &token ) ) {
			break;
		}

		if ( token == "model" ) {
			lastModel = ParseModel( src );

			// add it to the model manager list
			renderModelManager->AddModel( lastModel );

			// save it in the list to free when clearing this map
			localModels.Append( lastModel );
			continue;
		}

		if ( token == "shadowModel" ) {
			lastModel = ParseShadowModel( src );

			// add it to the model manager list
			renderModelManager->AddModel( lastModel );

			// save it in the list to free when clearing this map
			localModels.Append( lastModel );
			continue;
		}

		if ( token == "interAreaPortals" ) {
			ParseInterAreaPortals( src );
			continue;
		}

		if ( token == "nodes" ) {
			ParseNodes( src );
			continue;
		}

		src->Error( "idRenderWorldLocal::InitFromMap: bad token \"%s\"", token.c_str() );
	}

	delete src;

	// DUDE: Prey's deathwalk - the spirit world's .proc, appended to the level's (SetAppendedMap)
	if ( appendMapRequest.Length() ) {
		if ( numPortalAreas > 0 && numAreaNodes > 0 ) {
			AppendProcFile( appendMapRequest );
		} else {
			common->Warning( "%s: no areas to append %s to", filename.c_str(), appendMapRequest.c_str() );
		}
	}

	// if it was a trivial map without any areas, create a single area
	if ( !numPortalAreas ) {
		ClearWorld();
	}

	// find the points where we can early-our of reference pushing into the BSP tree
	CommonChildrenArea_r( &areaNodes[0] );

	AddWorldModelEntities();
	ClearPortalStates();

	// done!
	return true;
}

/*
=====================
idRenderWorldLocal::SetAppendedMap

DUDE: see RenderWorld.h; InitFromMap reads it.
=====================
*/
void idRenderWorldLocal::SetAppendedMap( const char *name ) {
	appendMapRequest = ( name != NULL ) ? name : "";
}

/*
=====================
idRenderWorldLocal::AppendProcFile

DUDE: Prey's deathwalk. Every level loads the spirit world next to it (DEATHWALK_AUTOLOAD): its
.proc is one area with no portals and no BSP (maps/game/deathwalk1-3, about 120000 units above the
levels), its models already named "dw_". Its area becomes the level's last; a new BSP root on an
axis plane between the two worlds' bounds sends everything on the spirit world's side to that
area, so PointInArea and every reference push reach it, and no portal joins it to the level.
Retail's engine source is not public; this follows from what its data and game code need. Called
from InitFromMap after the level's .proc, before the area entities exist. Anything else (portals,
nodes, more than one area, bounds overlapping the level's) is refused with a warning and the level
loads alone; the shipped maps never hit that.
=====================
*/
bool idRenderWorldLocal::AppendProcFile( const char *name ) {
	idStr filename = name;
	filename.SetFileExtension( PROC_FILE_EXT );

	idLexer src( filename, LEXFL_NOSTRINGCONCAT | LEXFL_NODOLLARPRECOMPILE );
	if ( !src.IsLoaded() ) {
		common->Warning( "appending %s: not found", filename.c_str() );
		return false;
	}
	idToken token;
	if ( !src.ReadToken( &token ) || token.Icmp( PROC_FILE_ID ) ) {
		common->Warning( "appending %s: not a %s file", filename.c_str(), PROC_FILE_ID );
		return false;
	}

	const int area = numPortalAreas;
	const int savedVersion = procVersion;
	procVersion = 3;
	procAreaOffset = area;

	idList<idRenderModel *> models;
	idRenderModel *areaModel = NULL;
	const char *refused = NULL;
	while ( refused == NULL && src.ReadToken( &token ) ) {
		if ( token == "model" || token == "shadowModel" ) {
			idRenderModel *model = ( token == "model" ) ? ParseModel( &src ) : ParseShadowModel( &src );
			models.Append( model );
			if ( !idStr::Icmpn( model->Name(), "_area", 5 ) ) {
				if ( areaModel != NULL || idStr::Icmp( model->Name(), va( "_area%i", area ) ) ) {
					refused = "more than one area";
				}
				areaModel = model;
			}
			continue;
		}
		refused = ( token == "interAreaPortals" ) ? "it has portals" : ( token == "nodes" ) ? "it has a BSP" : "unknown section";
	}
	procAreaOffset = -1;
	procVersion = savedVersion;

	if ( refused == NULL && areaModel == NULL ) {
		refused = "no area";
	}

	// an axis plane between the level's areas and the appended one
	int axis = -1;
	bool appendedAbove = false;
	float split = 0.0f;
	if ( refused == NULL ) {
		idBounds levelBounds;
		levelBounds.Clear();
		for ( int i = 0; i < localModels.Num(); i++ ) {
			if ( !idStr::Icmpn( localModels[i]->Name(), "_area", 5 ) ) {
				levelBounds.AddBounds( localModels[i]->Bounds() );
			}
		}
		// the widest gap (z for every shipped level: harvestera has 4864 units on x, 113000 on z)
		const idBounds appended = areaModel->Bounds();
		float widest = 0.0f;
		for ( int a = 0; a < 3 && !levelBounds.IsCleared(); a++ ) {
			const float above = appended[0][a] - levelBounds[1][a];
			const float below = levelBounds[0][a] - appended[1][a];
			if ( above > widest ) {
				widest = above;
				axis = a;
				appendedAbove = true;
				split = 0.5f * ( appended[0][a] + levelBounds[1][a] );
			}
			if ( below > widest ) {
				widest = below;
				axis = a;
				appendedAbove = false;
				split = 0.5f * ( appended[1][a] + levelBounds[0][a] );
			}
		}
		if ( axis < 0 ) {
			refused = "it overlaps the level";
		}
	}

	if ( refused != NULL ) {
		common->Warning( "appending %s: %s; the level loads without it", filename.c_str(), refused );
		for ( int i = 0; i < models.Num(); i++ ) {
			delete models[i];
		}
		return false;
	}

	for ( int i = 0; i < models.Num(); i++ ) {
		renderModelManager->AddModel( models[i] );
		localModels.Append( models[i] );
	}

	// one more area; no entity or light references exist yet, so the lists are set up afresh
	portalArea_t *areas = (portalArea_t *)R_ClearedStaticAlloc( ( area + 1 ) * sizeof( portalAreas[0] ) );
	idScreenRect *rects = (idScreenRect *)R_ClearedStaticAlloc( ( area + 1 ) * sizeof( idScreenRect ) );
	memcpy( areas, portalAreas, area * sizeof( portalAreas[0] ) );
	memcpy( rects, areaScreenRect, area * sizeof( idScreenRect ) );
	R_StaticFree( portalAreas );
	R_StaticFree( areaScreenRect );
	portalAreas = areas;
	areaScreenRect = rects;
	numPortalAreas = area + 1;
	SetupAreaRefs();

	// the new root is node 0 (a child index of 0 means solid, so nothing points at the root); the
	// level's nodes move up by one
	areaNode_t *nodes = (areaNode_t *)R_ClearedStaticAlloc( ( numAreaNodes + 1 ) * sizeof( areaNodes[0] ) );
	for ( int i = 0; i < numAreaNodes; i++ ) {
		nodes[i + 1] = areaNodes[i];
		for ( int c = 0; c < 2; c++ ) {
			if ( nodes[i + 1].children[c] > 0 ) {
				nodes[i + 1].children[c]++;
			}
		}
	}
	areaNode_t &root = nodes[0];
	root.plane.Zero();
	root.plane[axis] = 1.0f;
	root.plane[3] = -split;
	root.children[0] = appendedAbove ? ( -1 - area ) : 1;		// in front (d > 0)
	root.children[1] = appendedAbove ? 1 : ( -1 - area );
	R_StaticFree( areaNodes );
	areaNodes = nodes;
	numAreaNodes++;

	appendedMapName = name;
	common->Printf( "appended %s as area %i (%i models, split at %c = %.0f)\n", filename.c_str(), area, models.Num(), "xyz"[axis], split );
	return true;
}

/*
=====================
idRenderWorldLocal::ClearPortalStates
=====================
*/
void idRenderWorldLocal::ClearPortalStates() {
	int		i, j;

	// all portals start off open
	for ( i = 0 ; i < numInterAreaPortals ; i++ ) {
		doublePortals[i].blockingBits = PS_BLOCK_NONE;
	}

	// flood fill all area connections
	for ( i = 0 ; i < numPortalAreas ; i++ ) {
		for ( j = 0 ; j < NUM_PORTAL_ATTRIBUTES_LOCAL ; j++ ) {
			connectedAreaNum++;
			FloodConnectedAreas( &portalAreas[i], j );
		}
	}
}

/*
=====================
idRenderWorldLocal::AddWorldModelEntities
=====================
*/
void idRenderWorldLocal::AddWorldModelEntities() {
	int		i;

	// add the world model for each portal area
	// we can't just call AddEntityDef, because that would place the references
	// based on the bounding box, rather than explicitly into the correct area
	for ( i = 0 ; i < numPortalAreas ; i++ ) {
		idRenderEntityLocal	*def;
		int			index;

		def = new idRenderEntityLocal;

		// try and reuse a free spot
		index = entityDefs.FindNull();
		if ( index == -1 ) {
			index = entityDefs.Append(def);
		} else {
			entityDefs[index] = def;
		}

		def->index = index;
		def->world = this;

		def->parms.hModel = renderModelManager->FindModel( va("_area%i", i ) );
		if ( def->parms.hModel->IsDefaultModel() || !def->parms.hModel->IsStaticWorldModel() ) {
			common->Error( "idRenderWorldLocal::InitFromMap: bad area model lookup" );
		}

		idRenderModel *hModel = def->parms.hModel;

		for ( int j = 0; j < hModel->NumSurfaces(); j++ ) {
			const modelSurface_t *surf = hModel->Surface( j );

			if ( ( surf->shader->GetName() ==  idStr( "textures/smf/portal_sky" ) ) || ( surf->shader->GetName() == idStr( "textures/editor/portal_sky" ) ) ) { 
				def->needsPortalSky = true;
			}
		}

		def->referenceBounds = def->parms.hModel->Bounds();

		def->parms.axis[0][0] = 1;
		def->parms.axis[1][1] = 1;
		def->parms.axis[2][2] = 1;

		R_AxisToModelMatrix( def->parms.axis, def->parms.origin, def->modelMatrix );

		// in case an explicit shader is used on the world, we don't
		// want it to have a 0 alpha or color
		def->parms.shaderParms[0] =
		def->parms.shaderParms[1] =
		def->parms.shaderParms[2] =
		def->parms.shaderParms[3] = 1;

		AddEntityRefToArea( def, &portalAreas[i] );
	}
}

/*
=====================
idRenderWorldLocal::SetPortalSkyCamera

DUDE: see RenderWorld.h; R_PortalSkyRender consumes it.
=====================
*/
void idRenderWorldLocal::SetPortalSkyCamera( bool enable, const idVec3 &origin ) {
	portalSkyCameraSet = enable;
	portalSkyCameraOrigin = origin;
}

/*
=====================
idRenderWorldLocal::SetPortalSkyEntity

DUDE: a Prey skybox entity and its camera (enable), or its removal; see portalSkyEntities.
=====================
*/
void idRenderWorldLocal::SetPortalSkyEntity( int entityIndex, bool enable, const idVec3 &cameraOrigin ) {
	for ( int i = 0; i < portalSkyEntities.Num(); i++ ) {
		if ( portalSkyEntities[i].entityIndex == entityIndex ) {
			if ( enable ) {
				portalSkyEntities[i].cameraOrigin = cameraOrigin;
			} else {
				portalSkyEntities.RemoveIndex( i );
			}
			return;
		}
	}
	if ( enable ) {
		portalSkyEntity_t &entry = portalSkyEntities.Alloc();
		entry.entityIndex = entityIndex;
		entry.cameraOrigin = cameraOrigin;
	}
}

/*
=====================
idRenderWorldLocal::SetPreyBeamNodes

DUDE: see RenderWorld.h; Model_preybeam.cpp builds the ribbons from them.
=====================
*/
void idRenderWorldLocal::SetPreyBeamNodes( qhandle_t entityHandle, const idVec3 *nodes, int count ) {
	if ( entityHandle < 0 || entityHandle >= entityDefs.Num() || entityDefs[entityHandle] == NULL ) {
		common->Printf( "SetPreyBeamNodes: no entity %d\n", entityHandle );
		return;
	}
	idList<idVec3> &dest = entityDefs[entityHandle]->preyBeamNodes;
	dest.SetNum( count > 0 && nodes != NULL ? count : 0, false );
	for ( int i = 0; i < dest.Num(); i++ ) {
		dest[i] = nodes[i];
	}
}

/*
=====================
CheckAreaForPortalSky
=====================
*/
bool idRenderWorldLocal::CheckAreaForPortalSky( int areaNum ) {
	areaReference_t	*ref;

	assert( areaNum >= 0 && areaNum < numPortalAreas );

	for ( ref = portalAreas[areaNum].entityRefs.areaNext; ref->entity; ref = ref->areaNext ) {
		assert( ref->area == &portalAreas[areaNum] );

		if ( ref->entity && ref->entity->needsPortalSky ) {
			return true;
		}
	}

	return false;
}
