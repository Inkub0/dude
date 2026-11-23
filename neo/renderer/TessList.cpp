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

// DUDE tessellation hard list (docs/tessellation.md "Hard list").
//
// Which surfaces the Vulkan renderer tessellates (PN-smooths and displaces) is decided by one
// thing: the surface's material is named in a tess/*.cfg list, and the entity is an animated md5
// model. It used to be guessed per draw from the model's folder (monsters/, characters/, chars/,
// heads/, lipsync/) minus a list of skip words, which smoothed every rigid part that happened to
// live in those folders (issue #38: Quake 4's air-defense cannon, Resurrection of Evil's locker).
//
// Files: every tess/*.cfg the game can see is read and merged, lowest search-path priority
// first, so a mod or pack shipping its own (tess/<name>.cfg) is merged with the title's, and the
// dude folder's tess/user.cfg is read last, so its lines win. Shipped: base/tess/doom3.cfg,
// d3xp/tess/roe.cfg, d3le/tess/lostmission.cfg, q4base/tess/quake4.cfg, prey/base/tess/prey.cfg,
// written by tools/tess_list_seed.py and curated by hand. One material per line; "!name" takes a
// name back out; '#' starts a comment. Unknown names are fine (a list may name a pack's material).
//
// In game: tessListAdd / tessListRemove change tess/user.cfg and apply at once; with no argument
// they act on the material under the crosshair, with "model" on every material of the md5 model
// under the crosshair, otherwise on the material named. tools/tess_list_seed.py fold moves the
// edits into a shipped list.

#include "sys/platform.h"
#include "idlib/containers/HashTable.h"
#include "framework/FileSystem.h"
#include "framework/CmdSystem.h"
#include "framework/CVarSystem.h"
#include "framework/DeclManager.h"
#include "framework/DeclSkin.h"
#include "framework/GameTitle.h"
#include "renderer/tr_local.h"
#include "renderer/Model_local.h"
#include "renderer/RenderWorld_local.h"

static const char *TESS_LIST_DIR	= "tess";
static const char *TESS_USER_FILE	= "tess/user.cfg";

// lowercased material name -> the file that listed it (for the messages). idHashTables, not
// idDicts: idDict strings live in global pools idLib clears before static destructors run.
static idHashTable<idStr>	tessShipped( 1024 );	// every tess/*.cfg but the dude folder's user.cfg
static idHashTable<idStr>	tessList( 1024 );		// the above + user.cfg: what the renderer uses
static idStrList			tessListNames;			// every name either table ever held (Get filters)
static bool					tessListLoaded = false;
static idStr				tessListKey;			// the game the list was read for
static int					tessListFileCount = 0;

// the title + mod the list belongs to: a game or mod switch re-parses every material, and the
// list must be the new game's by then
static idStr R_TessListGameKey( void ) {
	return va( "%s|%s|%s", GameTitle::Get().name, cvarSystem->GetCVarString( "fs_game" ),
	           cvarSystem->GetCVarString( "fs_game_base" ) );
}

static idStr R_TessListKeyOf( const char *name ) {
	idStr key( name );
	key.BackSlashesToSlashes();
	key.ToLower();
	return key;
}

// one file's lines onto a table, in order: "name" lists it, "!name" takes it out again
static void R_TessListParse( const char *text, const char *fileName, idHashTable<idStr> &table ) {
	idStr all( text );
	all.Replace( "\r", "" );
	all.Replace( "\t", " " );
	int start = 0;
	while ( start < all.Length() ) {
		int end = all.Find( '\n', start );
		if ( end < 0 ) {
			end = all.Length();
		}
		idStr line = all.Mid( start, end - start );
		start = end + 1;
		const int hash = line.Find( '#' );
		if ( hash >= 0 ) {
			line = line.Left( hash );
		}
		line.StripLeading( ' ' );
		line.StripTrailingWhitespace();
		const int space = line.Find( ' ' );
		if ( space > 0 ) {
			line = line.Left( space );
		}
		if ( line.Length() == 0 || ( line[0] == '!' && line.Length() == 1 ) ) {
			continue;
		}
		if ( line[0] == '!' ) {
			table.Remove( R_TessListKeyOf( line.c_str() + 1 ).c_str() );
		} else {
			const idStr key = R_TessListKeyOf( line.c_str() );
			idStr from( fileName );
			table.Set( key.c_str(), from );
			tessListNames.AddUnique( key );
		}
	}
}

static idStr R_TessUserOSPath( void ) {
	return idStr( fileSystem->RelativePathToOSPath( TESS_USER_FILE, "fs_savepath" ) );	// copy out of the rotating buffer
}

static bool R_TessReadOSFile( const char *osPath, idStr &out ) {
	out.Clear();
	idFile *f = fileSystem->OpenExplicitFileRead( osPath );
	if ( !f ) {
		return false;
	}
	const int len = f->Length();
	if ( len > 0 ) {
		char *buf = (char *)Mem_Alloc( len + 1 );
		f->Read( buf, len );
		buf[len] = '\0';
		out = buf;
		Mem_Free( buf );
	}
	fileSystem->CloseFile( f );
	return true;
}

static void R_TessListLoad( void ) {
	tessShipped.Clear();
	tessList.Clear();
	tessListNames.Clear();
	tessListFileCount = 0;
	tessListLoaded = true;
	tessListKey = R_TessListGameKey();

	// unsorted = search-path order, highest priority first: read them backwards so a file with a
	// higher priority (a mod over the title, the title over its base game) has the last word
	idFileList *files = fileSystem->ListFiles( TESS_LIST_DIR, ".cfg", false );
	for ( int f = files->GetNumFiles() - 1; f >= 0; f-- ) {
		const idStr name = files->GetFile( f );
		if ( name.Icmp( "user.cfg" ) == 0 ) {
			continue;			// read last, below, straight from the dude folder
		}
		const idStr path = idStr( TESS_LIST_DIR ) + "/" + name;
		char *buf = NULL;
		if ( fileSystem->ReadFile( path.c_str(), (void **)&buf ) < 0 || buf == NULL ) {
			continue;
		}
		R_TessListParse( buf, path.c_str(), tessShipped );
		fileSystem->FreeFile( buf );
		tessListFileCount++;
	}
	fileSystem->FreeFileList( files );

	for ( int i = 0; i < tessListNames.Num(); i++ ) {
		idStr *from = NULL;
		if ( tessShipped.Get( tessListNames[i].c_str(), &from ) ) {
			idStr copy = *from;
			tessList.Set( tessListNames[i].c_str(), copy );
		}
	}
	// the in-game edits: read from the dude folder itself, not the search path, so a file the
	// game wrote a moment ago is seen even where a directory listing is cached
	idStr user;
	if ( R_TessReadOSFile( R_TessUserOSPath().c_str(), user ) ) {
		R_TessListParse( user.c_str(), TESS_USER_FILE, tessList );
		tessListFileCount++;
	}

	common->Printf( "tessellation list: %d materials from %d tess/*.cfg file%s\n", tessList.Num(),
	                tessListFileCount, tessListFileCount == 1 ? "" : "s" );
	if ( tessListFileCount == 0 && r_tessellation.GetBool() ) {
		common->Warning( "tessellation list: no tess/*.cfg in this game's folders - nothing will be tessellated "
		                 "(docs/tessellation.md \"Hard list\")" );
	}
}

static void R_TessListEnsureLoaded( void ) {
	if ( !tessListLoaded || tessListKey != R_TessListGameKey() ) {
		R_TessListLoad();
	}
}

bool R_TessListContains( const char *materialName ) {
	if ( materialName == NULL || materialName[0] == '\0' ) {
		return false;
	}
	R_TessListEnsureLoaded();
	return tessList.Get( R_TessListKeyOf( materialName ).c_str() );
}

// the file that lists a name, or NULL
static const char *R_TessListSource( const char *materialName ) {
	R_TessListEnsureLoaded();
	idStr *from = NULL;
	return tessList.Get( R_TessListKeyOf( materialName ).c_str(), &from ) ? from->c_str() : NULL;
}

bool R_TessModelIsMD5( const idRenderModel *model ) {
	return model != NULL && dynamic_cast<const idRenderModelMD5 *>( model ) != NULL;
}

// re-read the files and re-apply to every parsed material; returns how many are tessellated
static int R_TessListReloadApply( void ) {
	R_TessListLoad();
	int listed = 0;
	const int n = declManager->GetNumDecls( DECL_MATERIAL );
	for ( int i = 0; i < n; i++ ) {
		const idMaterial *m = declManager->MaterialByIndex( i, false );
		if ( m && m->IsValid() ) {
			const_cast<idMaterial *>( m )->ApplyTessList();
			if ( m->IsTessListed() ) {
				listed++;
			}
		}
	}
	return listed;
}

static void R_ReloadTessList_f( const idCmdArgs &args ) {
	const int listed = R_TessListReloadApply();
	common->Printf( "reloadTessList: %d parsed materials are tessellated\n", listed );
}

/*
=================
In-game editing
=================
*/

// the entity and material under the crosshair: the PBR editor picker's trace, but through animated
// models, past blood / grime decals and past the player's own body
static bool R_TessPickCrosshair( const idMaterial *&mat, idRenderEntityLocal *&def ) {
	mat = NULL;
	def = NULL;
	if ( !tr.primaryView || !tr.primaryWorld ) {
		common->Printf( "no view yet - load a map first\n" );
		return false;
	}
	modelTrace_t mt;
	const idVec3 dir = tr.primaryView->renderView.viewaxis[0];
	idVec3 start = tr.primaryView->renderView.vieworg + dir * 16.0f;
	const idVec3 end = start + dir * 4096.0f;
	// the trace stops at any surface with triangles, drawn or not: step through the never-drawn ones
	// (the shadow-only hull textures/common/shadow around the fat zombie, clip hulls) to what is seen
	for ( int tries = 0; ; tries++ ) {
		if ( !tr.primaryWorld->TraceExt( mt, start, end, 0.0f, false, true, true ) || mt.material == NULL ) {
			common->Printf( "nothing under the crosshair\n" );
			return false;
		}
		if ( mt.material->IsDrawn() ) {
			break;
		}
		if ( tries == 7 ) {
			common->Printf( "only invisible surfaces under the crosshair (last: '%s')\n", mt.material->GetName() );
			return false;
		}
		start = mt.point + dir * 0.5f;
	}
	mat = mt.material;
	for ( int i = 0; i < tr.primaryWorld->entityDefs.Num(); i++ ) {
		idRenderEntityLocal *d = tr.primaryWorld->entityDefs[i];
		if ( d && &d->parms == mt.entity ) {
			def = d;
			break;
		}
	}
	return true;
}

// every material the entity's model draws (after its skin), once each
static void R_TessModelMaterials( idRenderEntityLocal *def, idList<const idMaterial *> &out ) {
	out.Clear();
	idRenderModel *model = R_EntityDefDynamicModel( def );
	if ( !model ) {
		return;
	}
	for ( int s = 0; s < model->NumSurfaces(); s++ ) {
		const modelSurface_t *surf = model->Surface( s );
		if ( surf->id < 0 ) {
			continue;		// a decal overlay, not the model's own surface
		}
		const idMaterial *m = R_RemapShaderBySkin( surf->shader, def->parms.customSkin, def->parms.customShader );
		if ( m && m->IsDrawn() ) {
			out.AddUnique( m );
		}
	}
}

// tess/user.cfg in the dude folder, rewritten so that `name` ends up listed (add) or not: the
// name's old line goes, and a new one is written only when the other files disagree with the
// wanted state ("name" if none lists it, "!name" if one does)
static bool R_TessUserFileEdit( const char *name, bool add ) {
	idStr content;
	R_TessReadOSFile( R_TessUserOSPath().c_str(), content );
	content.Replace( "\r", "" );
	const idStr key = R_TessListKeyOf( name );

	idStr out;
	int start = 0;
	while ( start < content.Length() ) {
		int end = content.Find( '\n', start );
		if ( end < 0 ) {
			end = content.Length();
		}
		const idStr line = content.Mid( start, end - start );
		start = end + 1;
		idStr word = line;
		const int hash = word.Find( '#' );
		if ( hash >= 0 ) {
			word = word.Left( hash );
		}
		word.Replace( "\t", " " );
		word.StripLeading( ' ' );
		word.StripTrailingWhitespace();
		if ( word.Find( ' ' ) > 0 ) {
			word = word.Left( word.Find( ' ' ) );
		}
		if ( word.Length() && word[0] == '!' ) {
			word = word.Right( word.Length() - 1 );
		}
		if ( word.Length() && R_TessListKeyOf( word.c_str() ) == key ) {
			continue;		// this name's old line: its new state is written below
		}
		out += line;
		out += "\n";
	}
	if ( out.Length() == 0 ) {
		out = "# DUDE tessellation list: in-game edits (tessListAdd / tessListRemove), read after every other\n"
		      "# tess/*.cfg. Fold them into a shipped list with tools/tess_list_seed.py fold (docs/tessellation.md).\n";
	}
	const bool shipped = tessShipped.Get( key.c_str() );
	if ( add && !shipped ) {
		out += key + "\n";
	} else if ( !add && shipped ) {
		out += "!" + key + "\n";
	}

	idFile *wf = fileSystem->OpenFileWrite( TESS_USER_FILE, "fs_savepath" );		// also drops the listing cache
	if ( !wf ) {
		common->Warning( "tessellation list: could not write %s", R_TessUserOSPath().c_str() );
		return false;
	}
	wf->Write( out.c_str(), out.Length() );
	fileSystem->CloseFile( wf );
	return true;
}

static const char *R_TessStateText( const idMaterial *m, const char *name ) {
	if ( m != NULL && m->IsTessListed() ) {
		return "tessellated";
	}
	if ( R_TessListContains( name ) ) {
		return m != NULL ? "listed, but refused (see the warning)" : "listed (material not loaded)";
	}
	return "flat";
}

static void R_TessListEdit( const idCmdArgs &args, bool add ) {
	const char *cmd = add ? "tessListAdd" : "tessListRemove";
	R_TessListEnsureLoaded();
	idStrList names;
	idStr modelName;
	if ( args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "model" ) != 0 ) {
		for ( int i = 1; i < args.Argc(); i++ ) {
			names.Append( args.Argv( i ) );		// a name, loaded or not (a list may name a pack's material)
		}
	} else {
		const idMaterial *hit = NULL;
		idRenderEntityLocal *def = NULL;
		if ( !R_TessPickCrosshair( hit, def ) ) {
			return;
		}
		const idRenderModel *model = def ? def->parms.hModel : NULL;
		if ( !R_TessModelIsMD5( model ) ) {
			common->Printf( "%s: '%s' under the crosshair is on %s, not an animated md5 model - the list only acts on md5 models\n",
			                cmd, hit->GetName(), model ? model->Name() : "the world" );
			return;
		}
		modelName = model->Name();
		if ( args.Argc() > 1 ) {
			idList<const idMaterial *> mats;
			R_TessModelMaterials( def, mats );
			for ( int i = 0; i < mats.Num(); i++ ) {
				names.Append( mats[i]->GetName() );
			}
		} else {
			names.Append( hit->GetName() );
		}
	}

	int changed = 0;
	for ( int i = 0; i < names.Num(); i++ ) {
		if ( R_TessListContains( names[i].c_str() ) == add ) {
			continue;
		}
		if ( !R_TessUserFileEdit( names[i].c_str(), add ) ) {
			return;
		}
		changed++;
	}
	if ( changed ) {
		R_TessListReloadApply();
	}
	if ( modelName.Length() ) {
		common->Printf( "%s: %s\n", cmd, modelName.c_str() );
	}
	for ( int i = 0; i < names.Num(); i++ ) {
		const idMaterial *m = declManager->FindMaterial( names[i].c_str(), false );
		const char *from = R_TessListSource( names[i].c_str() );
		common->Printf( "  %-64s %s%s%s\n", names[i].c_str(), R_TessStateText( m, names[i].c_str() ),
		                from ? "  <- " : "", from ? from : "" );
	}
	common->Printf( "%s: %d change%s in %s\n", cmd, changed, changed == 1 ? "" : "s", R_TessUserOSPath().c_str() );
}

static void R_TessListAdd_f( const idCmdArgs &args ) {
	R_TessListEdit( args, true );
}

static void R_TessListRemove_f( const idCmdArgs &args ) {
	R_TessListEdit( args, false );
}

// the md5 models in the level and their materials: by default only the ones the list leaves flat
// (what a mod or texture pack may need listed), with "all" every one
static void R_ListTessMaterials_f( const idCmdArgs &args ) {
	const bool all = args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "all" ) == 0;
	R_TessListEnsureLoaded();
	common->Printf( "tessellation list: %d materials from %d file%s; r_tessellation %d\n", tessList.Num(),
	                tessListFileCount, tessListFileCount == 1 ? "" : "s", r_tessellation.GetInteger() );
	if ( !tr.primaryWorld ) {
		return;
	}
	idStrList seen;
	int flat = 0, tess = 0;
	for ( int e = 0; e < tr.primaryWorld->entityDefs.Num(); e++ ) {
		idRenderEntityLocal *def = tr.primaryWorld->entityDefs[e];
		if ( !def || !R_TessModelIsMD5( def->parms.hModel ) || def->parms.weaponDepthHack ) {
			continue;		// not an md5 model, or the view weapon (never tessellated)
		}
		const idStr key = va( "%s (%s)", def->parms.hModel->Name(),
		                      def->parms.customSkin ? def->parms.customSkin->GetName() : "no skin" );
		if ( seen.FindIndex( key ) >= 0 ) {
			continue;
		}
		seen.Append( key );
		idList<const idMaterial *> mats;
		R_TessModelMaterials( def, mats );
		bool header = false;
		for ( int i = 0; i < mats.Num(); i++ ) {
			const bool on = mats[i]->IsTessListed();
			on ? tess++ : flat++;
			if ( on && !all ) {
				continue;
			}
			if ( !header ) {
				common->Printf( "%s\n", key.c_str() );
				header = true;
			}
			common->Printf( "  [%s] %s\n", on ? "T" : ( R_TessListContains( mats[i]->GetName() ) ? "!" : " " ), mats[i]->GetName() );
		}
	}
	common->Printf( "%d md5 models in this level: %d materials tessellated, %d flat ([T] tessellated, [!] listed but refused)\n",
	                seen.Num(), tess, flat );
}

void R_TessListInitCommands( void ) {
	cmdSystem->AddCommand( "reloadTessList", R_ReloadTessList_f, CMD_FL_RENDERER,
		"re-reads the tessellation hard list (every tess/*.cfg, then the dude folder's tess/user.cfg) and re-applies it (docs/tessellation.md)" );
	cmdSystem->AddCommand( "tessListAdd", R_TessListAdd_f, CMD_FL_RENDERER,
		"tessellates the material under the crosshair ('model': every material of the md5 model under the crosshair; or names): writes the dude folder's tess/user.cfg" );
	cmdSystem->AddCommand( "tessListRemove", R_TessListRemove_f, CMD_FL_RENDERER,
		"leaves the material under the crosshair flat ('model': every material of the md5 model under the crosshair; or names): writes the dude folder's tess/user.cfg" );
	cmdSystem->AddCommand( "listTessMaterials", R_ListTessMaterials_f, CMD_FL_RENDERER,
		"lists the md5 models in the level with the materials the tessellation list leaves flat ('all': every material)" );
}
