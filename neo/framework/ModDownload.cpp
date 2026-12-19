/*
===========================================================================
	Mod library auto-download: user-consent gate and the enable cvar.

	The download itself (Sys_DownloadURL), the SHA-256 check and the loader
	hook live elsewhere; this file owns the policy cvar and the modal consent
	prompt. See docs/mod-auto-download.md.
===========================================================================
*/

#include "sys/sys_sdl.h"	// before idlib, whose Str.h redefines the C string functions

#include "sys/platform.h"
#include "idlib/Str.h"
#include "idlib/hashing/SHA256.h"
#include "framework/Common.h"
#include "framework/FileSystem.h"	// MAX_OSPATH

#include "framework/ModDownload.h"

#include "sys/sys_public.h"
#include "idlib/containers/StrList.h"
#include "framework/Unzip.h"		// the game-library .zip assets

#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>		// _rmdir
#else
#include <unistd.h>		// rmdir
#endif

idCVar com_allowModDownload( "com_allowModDownload", "1", CVAR_SYSTEM | CVAR_INTEGER | CVAR_ARCHIVE,
	"allow DUDE to download a missing mod game library from its pinned release: "
	"0 = never (report the missing library only), 1 = ask, then download on consent" );

static idCVar com_modRegistryUrl( "com_modRegistryUrl",
	"https://raw.githubusercontent.com/Inkub0/dude/master/mod-registry.cfg",
	CVAR_SYSTEM,
	"HTTPS URL of the mod auto-download registry; empty uses only the engine's baked-in copy" );

bool ModDownload_Confirm( const modRegistryMod_t &mod, const modRegistryAsset_t &asset, bool replacing ) {
	// no display (e.g. dedicated server): cannot ask, so treat as declined
	if ( !SDL_WasInit( SDL_INIT_VIDEO ) ) {
		return false;
	}

	const char *licence = mod.license.IsEmpty() ? "see the repository" : mod.license.c_str();
	idStr dataNote;
	if ( !mod.needsData.IsEmpty() ) {
		dataNote = va( "You still need the mod's own game data:\n%s\n\n", mod.needsData.c_str() );
	}

	const idStr caption = va( replacing ? "Update %s?" : "Download %s?", mod.name.c_str() );
	const idStr text = va(
		"%s\n\n"
		"Source: github.com/%s (%s)\n"
		"File: %s\n"
		"Licence: %s\n\n"
		"%s"
		"Download it now from the official release? It will be verified against a known checksum before use.",
		replacing ? "The installed game library for this mod is not the one DUDE's mod registry pins "
			"(an older release, or a build DUDE cannot load: dhewm3's Windows mod DLLs are 32-bit)."
			: "The game library for this mod is not installed.",
		mod.repo.c_str(), mod.release.c_str(),
		asset.url.c_str(),
		licence,
		dataNote.c_str() );

	enum { CHOICE_CANCEL, CHOICE_DOWNLOAD };
	SDL_MessageBoxButtonData buttons[2];
	const SDL_MessageBoxButtonData dl = { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, CHOICE_DOWNLOAD, replacing ? "Update" : "Download" };
	const SDL_MessageBoxButtonData cancel = { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, CHOICE_CANCEL, "Cancel" };
	buttons[0] = dl;
	buttons[1] = cancel;

	const SDL_MessageBoxData box = { SDL_MESSAGEBOX_INFORMATION, NULL, caption.c_str(), text.c_str(), 2, buttons, NULL };
	int choice = CHOICE_CANCEL;
#if SDL_VERSION_ATLEAST( 3, 0, 0 )
	if ( !SDL_ShowMessageBox( &box, &choice ) ) {
		return false;
	}
#else
	if ( SDL_ShowMessageBox( &box, &choice ) != 0 ) {
		return false;
	}
#endif
	return choice == CHOICE_DOWNLOAD;
}

/*
===============================================================================
	orchestration
===============================================================================
*/

// SHA-256 a file on disk, chunked, into lowercase hex. False on read error.
static bool MD_HashFile( const char *path, idStr &hexOut ) {
	FILE *f = fopen( path, "rb" );
	if ( f == NULL ) {
		return false;
	}
	sha256Context_t ctx;
	SHA256_Init( &ctx );
	unsigned char buf[65536];
	size_t n;
	while ( ( n = fread( buf, 1, sizeof( buf ), f ) ) > 0 ) {
		SHA256_Update( &ctx, buf, n );
	}
	const bool ok = ( ferror( f ) == 0 );
	fclose( f );
	if ( !ok ) {
		return false;
	}
	unsigned char digest[32];
	char hex[65];
	SHA256_Final( &ctx, digest );
	SHA256_DigestToHex( digest, hex );
	hexOut = hex;
	return true;
}

bool ModDownload_HashFile( const char *path, idStr &hexOut ) {
	return MD_HashFile( path, hexOut );
}

static bool MD_ReadTextFile( const char *path, idStr &out ) {
	FILE *f = fopen( path, "rb" );
	if ( f == NULL ) {
		return false;
	}
	out.Clear();
	char buf[8192];
	size_t n;
	while ( ( n = fread( buf, 1, sizeof( buf ) - 1, f ) ) > 0 ) {
		buf[n] = '\0';
		out += buf;
	}
	const bool ok = ( ferror( f ) == 0 );
	fclose( f );
	return ok;
}

// Fill reg from the hosted registry (when it can be fetched and parsed) merged
// with the engine's baked-in one: a mod listed in both takes the hosted entry
// (a newer release), and a mod only the baked-in list has is still offered, so
// a hosted copy older than this build cannot hide it.
static void MD_ResolveRegistryUncached( idModRegistry &reg ) {
	idModRegistry baked;
	idStr err;
	if ( !baked.ParseString( idModRegistry::DefaultRegistryText(), "mod-registry(baked)", &err ) ) {
		common->Warning( "mod registry: built-in list failed to parse: %s", err.c_str() );
		baked.Clear();
	}

	const char *url = com_modRegistryUrl.GetString();
	if ( url != NULL && url[0] != '\0' ) {
		const idStr tmp = idStr( cvarSystem->GetCVarString( "fs_savepath" ) ) + "/mod-registry.download";
		if ( Sys_DownloadURL( url, tmp.c_str() ) ) {
			idStr text;
			if ( MD_ReadTextFile( tmp.c_str(), text ) && reg.ParseString( text.c_str(), "mod-registry(remote)", &err ) ) {
				remove( tmp.c_str() );
				const int added = reg.AddMissing( baked );
				if ( added > 0 ) {
					common->Printf( "mod registry: %d mod(s) not in the hosted list taken from the built-in one\n", added );
				}
				return;
			}
			common->Printf( "mod registry: hosted copy unusable, using the built-in list\n" );
			remove( tmp.c_str() );
		}
	}
	reg = baked;
}

// The registry resolved once per session: the loader asks again on every
// reloadEngine / mod switch, and the hosted copy is an HTTPS fetch.
static const idModRegistry &MD_Registry( void ) {
	static idModRegistry reg;
	static bool resolved = false;
	if ( !resolved ) {
		MD_ResolveRegistryUncached( reg );
		resolved = true;
	}
	return reg;
}

// Where the downloader keeps a mod's library: <fs_savepath>/<fsGame>/<lib>,
// which the loader searches before fs_basepath.
static idStr MD_LibraryPath( const char *fsGame ) {
	char libName[MAX_OSPATH];
	sys->DLL_GetFileName( fsGame, libName, sizeof( libName ) );
	return idStr( cvarSystem->GetCVarString( "fs_savepath" ) ) + "/" + fsGame + "/" + libName;
}

// Download asset, verify it against its pinned SHA-256 and move it to
// MD_LibraryPath( fsGame ) (replacing what is there), with a licence note.
static bool MD_Install( const char *fsGame, const modRegistryMod_t *mod, const modRegistryAsset_t *asset ) {
	const idStr dir = idStr( cvarSystem->GetCVarString( "fs_savepath" ) ) + "/" + fsGame;
	Sys_Mkdir( dir.c_str() );
	const idStr finalPath = MD_LibraryPath( fsGame );
	const idStr partPath = finalPath + ".part";

	common->Printf( "downloading %s from %s ...\n", mod->name.c_str(), asset->url.c_str() );
	if ( !Sys_DownloadURL( asset->url.c_str(), partPath.c_str() ) ) {
		common->Warning( "download failed; install %s manually from github.com/%s", mod->name.c_str(), mod->repo.c_str() );
		return false;
	}

	idStr gotHash;
	if ( !MD_HashFile( partPath.c_str(), gotHash ) || gotHash.Icmp( asset->sha256.c_str() ) != 0 ) {
		remove( partPath.c_str() );
		common->Warning( "the downloaded %s library failed checksum verification and was discarded", mod->name.c_str() );
		return false;
	}

	remove( finalPath.c_str() );
	if ( rename( partPath.c_str(), finalPath.c_str() ) != 0 ) {
		remove( partPath.c_str() );
		common->Warning( "could not move the downloaded library into place at %s", finalPath.c_str() );
		return false;
	}

	// a licence/provenance note beside the library
	const idStr notePath = dir + "/" + "LICENSE-" + fsGame + ".txt";
	FILE *nf = fopen( notePath.c_str(), "wb" );
	if ( nf != NULL ) {
		fprintf( nf, "%s\nLicence: %s\nSource: github.com/%s (%s)\n"
			"Downloaded by DUDE and verified against a pinned SHA-256.\n",
			mod->name.c_str(),
			mod->license.IsEmpty() ? "see the repository" : mod->license.c_str(),
			mod->repo.c_str(), mod->release.c_str() );
		fclose( nf );
	}

	common->Printf( "%s library installed and verified at %s\n", mod->name.c_str(), finalPath.c_str() );
	return true;
}

// The registry entry and this platform's asset for fsGame, or false (logged)
// when the mod is not listed or has no library for this platform.
static bool MD_FindAsset( const char *fsGame, const modRegistryMod_t *&mod, const modRegistryAsset_t *&asset ) {
	mod = MD_Registry().FindMod( fsGame );
	if ( mod == NULL ) {
		// not a known downloadable mod; leave it to the caller (it falls back to
		// fs_game_base's or the base game's library)
		common->Printf( "mod registry: no downloadable library listed for '%s'\n", fsGame );
		return false;
	}
	const char *platform = idModRegistry::CurrentPlatformKey();
	asset = mod->FindAsset( platform );
	if ( asset == NULL ) {
		common->Warning( "%s has no downloadable library for this platform (%s); get it from github.com/%s",
			mod->name.c_str(), platform, mod->repo.c_str() );
		return false;
	}
	return true;
}

bool ModDownload_IsRegistryMod( const char *fsGame ) {
	return fsGame != NULL && fsGame[0] != '\0' && com_allowModDownload.GetInteger() != 0
		&& MD_Registry().FindMod( fsGame ) != NULL;
}

bool ModDownload_RegistryLibrary( const char *fsGame, idStr &pathOut ) {
	if ( fsGame == NULL || fsGame[0] == '\0' || com_allowModDownload.GetInteger() == 0 ) {
		return false;
	}
	// a mod the registry does not list keeps the normal search, without a log line
	if ( MD_Registry().FindMod( fsGame ) == NULL ) {
		return false;
	}
	const modRegistryMod_t *mod;
	const modRegistryAsset_t *asset;
	if ( !MD_FindAsset( fsGame, mod, asset ) ) {
		return false;
	}

	const idStr path = MD_LibraryPath( fsGame );
	idStr hash;
	const bool present = MD_HashFile( path.c_str(), hash );
	if ( present && hash.Icmp( asset->sha256.c_str() ) == 0 ) {
		pathOut = path;		// already the pinned library
		return true;
	}

	if ( !ModDownload_Confirm( *mod, *asset, present ) ) {
		common->Printf( "%s library %s declined\n", mod->name.c_str(), present ? "update" : "download" );
		return false;
	}
	if ( !MD_Install( fsGame, mod, asset ) ) {
		return false;
	}
	pathOut = path;
	return true;
}

bool ModDownload_EnsureLibrary( const char *fsGame ) {
	if ( fsGame == NULL || fsGame[0] == '\0' ) {
		return false;
	}
	if ( com_allowModDownload.GetInteger() == 0 ) {
		return false;	// feature disabled by the user
	}

	const modRegistryMod_t *mod;
	const modRegistryAsset_t *asset;
	if ( !MD_FindAsset( fsGame, mod, asset ) ) {
		return false;
	}
	if ( !ModDownload_Confirm( *mod, *asset, false ) ) {
		common->Printf( "%s library download declined\n", mod->name.c_str() );
		return false;
	}
	return MD_Install( fsGame, mod, asset );
}

/*
===============================================================================

	Title game libraries (Quake 4, Prey): the dude-q4 / dude-prey release
	ARCHIVE for this DUDE version, unpacked next to the executable on the
	player's consent (GameTitle::GameLibraryMissing). The pins come from
	game-library-registry.cfg (hosted, a file of its own so 0.9.11 engines,
	which read only mod-registry.cfg and reject unknown blocks, are unaffected),
	merged with the engine's baked-in list. docs/mod-auto-download.md.

===============================================================================
*/

static idCVar com_gameLibraryRegistryUrl( "com_gameLibraryRegistryUrl",
	"https://raw.githubusercontent.com/Inkub0/dude/master/game-library-registry.cfg",
	CVAR_SYSTEM,
	"HTTPS URL of the title game-library registry (Quake 4, Prey); empty uses only the engine's baked-in copy" );

static const idModRegistry &MD_GameLibraryRegistry( void ) {
	static idModRegistry reg;
	static bool resolved = false;
	if ( resolved ) {
		return reg;
	}
	resolved = true;
	idModRegistry baked;
	idStr err;
	if ( !baked.ParseString( idModRegistry::DefaultRegistryText(), "game-library-registry(baked)", &err ) ) {
		common->Warning( "game library registry: built-in list failed to parse: %s", err.c_str() );
		baked.Clear();
	}
	const char *url = com_gameLibraryRegistryUrl.GetString();
	if ( url != NULL && url[0] != '\0' ) {
		const idStr tmp = idStr( cvarSystem->GetCVarString( "fs_savepath" ) ) + "/game-library-registry.download";
		if ( Sys_DownloadURL( url, tmp.c_str() ) ) {
			idStr text;
			if ( MD_ReadTextFile( tmp.c_str(), text ) && reg.ParseString( text.c_str(), "game-library-registry(remote)", &err ) ) {
				remove( tmp.c_str() );
				reg.AddMissing( baked );
				return reg;
			}
			common->Printf( "game library registry: hosted copy unusable, using the built-in list\n" );
			remove( tmp.c_str() );
		}
	}
	reg = baked;
	return reg;
}

bool ModDownload_FindGameLibrary( const char *library, const char *version, const modRegistryMod_t **lib,
		const modRegistryAsset_t **asset ) {
	*lib = NULL;
	*asset = NULL;
	if ( com_allowModDownload.GetInteger() == 0 ) {
		return false;
	}
	const modRegistryMod_t *l = MD_GameLibraryRegistry().FindGameLibrary( library, version );
	if ( l == NULL ) {
		return false;
	}
	const modRegistryAsset_t *a = l->FindAsset( idModRegistry::CurrentPlatformKey() );
	if ( a == NULL ) {
		return false;
	}
	*lib = l;
	*asset = a;
	return true;
}

// --- unpacking: into a staging folder, then each file renamed into place (a new file, never a library rewritten
// in place while something may map it) ---

static bool MD_SafeRelative( const char *path ) {
	if ( path == NULL || path[0] == '\0' || path[0] == '/' || path[0] == '\\' || strchr( path, ':' ) != NULL ) {
		return false;
	}
	idStr p( path );
	p.BackSlashesToSlashes();
	int start = 0;
	for ( int i = 0; i <= p.Length(); i++ ) {
		if ( i == p.Length() || p[i] == '/' ) {
			if ( idStr( p.Mid( start, i - start ) ) == ".." ) {
				return false;
			}
			start = i + 1;
		}
	}
	return true;
}

static void MD_MakeDirs( const idStr &dir ) {
	idStr p( dir );
	p.BackSlashesToSlashes();
	for ( int i = 1; i < p.Length(); i++ ) {
		if ( p[i] == '/' ) {
			Sys_Mkdir( idStr( p.Left( i ) ).c_str() );
		}
	}
	Sys_Mkdir( p.c_str() );
}

static void MD_RemoveDir( const char *dir ) {
#ifdef _WIN32
	_rmdir( dir );
#else
	rmdir( dir );
#endif
}

static void MD_RemoveTree( const idStr &dir ) {
	idStrList files, dirs;
	Sys_ListFiles( dir.c_str(), "", files );
	for ( int i = 0; i < files.Num(); i++ ) {
		remove( ( dir + "/" + files[i] ).c_str() );
	}
	Sys_ListFiles( dir.c_str(), "/", dirs );
	for ( int i = 0; i < dirs.Num(); i++ ) {
		if ( dirs[i] != "." && dirs[i] != ".." ) {
			MD_RemoveTree( dir + "/" + dirs[i] );
		}
	}
	MD_RemoveDir( dir.c_str() );
}

// Move every file under from/ to the same relative place under to/. False on the first failure.
static bool MD_MoveTree( const idStr &from, const idStr &to, idStr &err ) {
	MD_MakeDirs( to );
	idStrList files, dirs;
	Sys_ListFiles( from.c_str(), "", files );
	for ( int i = 0; i < files.Num(); i++ ) {
		const idStr src = from + "/" + files[i];
		const idStr dst = to + "/" + files[i];
#ifdef _WIN32
		remove( dst.c_str() );		// Windows rename does not replace
#endif
		if ( rename( src.c_str(), dst.c_str() ) != 0 ) {
			err = va( "could not place %s", dst.c_str() );
			return false;
		}
	}
	Sys_ListFiles( from.c_str(), "/", dirs );
	for ( int i = 0; i < dirs.Num(); i++ ) {
		if ( dirs[i] != "." && dirs[i] != ".." && !MD_MoveTree( from + "/" + dirs[i], to + "/" + dirs[i], err ) ) {
			return false;
		}
	}
	return true;
}

// .zip through the engine's minizip: every entry below the archive's single top folder, written under dest
static bool MD_UnzipStripTop( const char *archive, const idStr &dest, idStr &err ) {
	unzFile zf = unzOpen( archive );
	if ( zf == NULL ) {
		err = "the archive is not a readable zip";
		return false;
	}
	bool ok = ( unzGoToFirstFile( zf ) == UNZ_OK );
	while ( ok ) {
		char name[1024];
		unz_file_info info;
		if ( unzGetCurrentFileInfo( zf, &info, name, sizeof( name ), NULL, 0, NULL, 0 ) != UNZ_OK ) {
			err = "unreadable zip entry";
			ok = false;
			break;
		}
		idStr entry( name );
		entry.BackSlashesToSlashes();
		const int slash = entry.Find( '/' );
		const idStr rel = ( slash >= 0 ) ? idStr( entry.Right( entry.Length() - slash - 1 ) ) : idStr( "" );
		if ( rel.Length() > 0 ) {
			if ( !MD_SafeRelative( rel.c_str() ) ) {
				err = va( "unsafe path in the archive: %s", name );
				ok = false;
				break;
			}
			const idStr out = dest + "/" + rel;
			if ( rel[rel.Length() - 1] == '/' ) {
				MD_MakeDirs( out );
			} else {
				idStr dir( out );
				dir.StripFilename();
				MD_MakeDirs( dir );
				FILE *f = fopen( out.c_str(), "wb" );
				if ( f == NULL || unzOpenCurrentFile( zf ) != UNZ_OK ) {
					if ( f ) { fclose( f ); }
					err = va( "could not unpack %s", rel.c_str() );
					ok = false;
					break;
				}
				unsigned char buf[65536];
				int n;
				while ( ( n = unzReadCurrentFile( zf, buf, sizeof( buf ) ) ) > 0 ) {
					if ( fwrite( buf, 1, n, f ) != (size_t)n ) {
						n = -1;
						break;
					}
				}
				unzCloseCurrentFile( zf );
				fclose( f );
				if ( n < 0 ) {
					err = va( "could not unpack %s", rel.c_str() );
					ok = false;
					break;
				}
			}
		}
		const int next = unzGoToNextFile( zf );
		if ( next == UNZ_END_OF_LIST_OF_FILE ) {
			break;
		}
		ok = ( next == UNZ_OK );
		if ( !ok ) {
			err = "damaged zip";
		}
	}
	unzClose( zf );
	return ok;
}

bool ModDownload_InstallGameLibrary( const modRegistryMod_t &lib, const modRegistryAsset_t &asset, const char *destDir,
		idStr &err ) {
	const idStr dest( destDir );
	const bool isZip = asset.url.Right( 4 ).Icmp( ".zip" ) == 0;
	const bool isTarGz = asset.url.Right( 7 ).Icmp( ".tar.gz" ) == 0;
	if ( !isZip && !isTarGz ) {
		err = "the registry names an archive type DUDE cannot unpack";
		return false;
	}
	const idStr part = dest + "/.dude-game-library" + ( isZip ? ".zip" : ".tar.gz" );
	const idStr staging = dest + "/.dude-game-library";

	common->Printf( "downloading %s from %s ...\n", lib.name.c_str(), asset.url.c_str() );
	remove( part.c_str() );
	if ( !Sys_DownloadURL( asset.url.c_str(), part.c_str(), 600 ) ) {
		err = "the download failed (no connection, the release is not published yet, or neither curl nor wget is installed)";
		return false;
	}
	idStr got;
	if ( !MD_HashFile( part.c_str(), got ) || got.Icmp( asset.sha256.c_str() ) != 0 ) {
		remove( part.c_str() );
		err = "the downloaded archive failed the checksum check and was discarded";
		return false;
	}

	MD_RemoveTree( staging );		// a leftover from an interrupted run
	MD_MakeDirs( staging );
	bool unpacked;
	if ( isZip ) {
		unpacked = MD_UnzipStripTop( part.c_str(), staging, err );
	} else {
		const char *argv[] = { "tar", "-xzf", part.c_str(), "-C", staging.c_str(), "--strip-components=1",
			"--no-same-owner", (const char *)NULL };
		unpacked = Sys_RunTool( argv );
		if ( !unpacked ) {
			err = "could not unpack the archive (is tar installed?)";
		}
	}
	remove( part.c_str() );
	if ( !unpacked || !MD_MoveTree( staging, dest, err ) ) {
		MD_RemoveTree( staging );
		return false;
	}
	MD_RemoveTree( staging );
	common->Printf( "%s %s installed and verified in %s\n", lib.name.c_str(), lib.release.c_str(), destDir );
	return true;
}
