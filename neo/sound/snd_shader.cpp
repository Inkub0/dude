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
#include "framework/FileSystem.h"
#include "framework/GameTitle.h"
#include "framework/DeclLenient.h"

#include "sound/snd_local.h"

/*
===============
idSoundShader::Init
===============
*/
void idSoundShader::Init( void ) {
	desc = "<no description>";
	errorDuringParse = false;
	onDemand = false;
	numEntries = 0;
	numLeadins = 0;
	leadinVolume = 0;
	altSound = NULL;
	minFrequencyShift = 1.0f;
	maxFrequencyShift = 1.0f;
	frequentlyUsed = false;
	noShakes = false;
	preyBleepSample = -1;
	preyBleepDelay = 0.0f;
	preyBleepDuration = 0.0f;
}

/*
===============
idSoundShader::idSoundShader
===============
*/
idSoundShader::idSoundShader( void ) {
	Init();
}

/*
===============
idSoundShader::~idSoundShader
===============
*/
idSoundShader::~idSoundShader( void ) {
}

/*
=================
idSoundShader::Size
=================
*/
size_t idSoundShader::Size( void ) const {
	return sizeof( idSoundShader ) + shakeData.Allocated() + preySubtitles.Allocated();
}

/*
===============
idSoundShader::idSoundShader::FreeData
===============
*/
void idSoundShader::FreeData() {
	numEntries = 0;
	numLeadins = 0;
	shakeData.Clear();
	preySubtitles.Clear();
	preyBleepSample = -1;
	preyBleepDelay = 0.0f;
	preyBleepDuration = 0.0f;
}

/*
===================
idSoundShader::SetDefaultText
===================
*/
bool idSoundShader::SetDefaultText( void ) {
	idStr wavname;

	wavname = GetName();
	wavname.DefaultFileExtension( ".wav" );		// if the name has .ogg in it, that will stay

	// if there exists a wav file with the same name
	if ( 1 ) { //fileSystem->ReadFile( wavname, NULL ) != -1 ) {
		char generated[2048];
		idStr::snPrintf( generated, sizeof( generated ),
						"sound %s // IMPLICITLY GENERATED\n"
						"{\n"
						"%s\n"
						"}\n", GetName(), wavname.c_str() );
		SetText( generated );
		return true;
	} else {
		return false;
	}
}

/*
===================
DefaultDefinition
===================
*/
const char *idSoundShader::DefaultDefinition() const {
	return
		"{\n"
	"\t"	"_default.wav\n"
		"}";
}

/*
===============
idSoundShader::Parse

  this is called by the declManager
===============
*/
bool idSoundShader::Parse( const char *text, const int textLength ) {
	idLexer	src;

	src.LoadMemory( text, textLength, GetFileName(), GetLineNum() );
	src.SetFlags( DECL_LEXER_FLAGS );
	src.SkipUntilString( "{" );

	// deeper functions can set this, which will cause MakeDefault() to be called at the end
	errorDuringParse = false;

	if ( !ParseShader( src ) || errorDuringParse ) {
		MakeDefault();
		return false;
	}
	return true;
}

/*
===============
idSoundShader::ParseShader
===============
*/
/*
===============
DUDE: Prey (2006) sound shaders (docs/prey-port.md 3.4)

Prey names its sound classes (its SDK's sound.h SOUNDCLASS_*: normal 0, voice ducker 1, spirit
walk 2, voice 3, music 4 - one more than Doom 3's four) and adds keywords its game and mixer act
on: subtitles, profanity bleeps, jaw flapping, no reverb, no portal flow, omni when close. Doom 3's
parser rejects each of them and the whole shader plays the default sound instead.
===============
*/
static bool Snd_IsPrey( void ) {
	return GameTitle::Get().title == GAME_TITLE_PREY;
}

// Prey's soundclass value: a class name or a number; -1 when it is neither
static int Snd_PreySoundClass( idToken &token ) {
	static const char *names[] = { "SC_NORMAL", "SC_VOICEDUCKER", "SC_SPIRIT", "SC_VOICE", "SC_MUSIC" };
	for ( int i = 0; i < (int)( sizeof( names ) / sizeof( names[0] ) ); i++ ) {
		if ( !token.Icmp( names[i] ) ) {
			return i;
		}
	}
	return ( token.type == TT_NUMBER ) ? token.GetIntValue() : -1;
}

/*
===============
Snd_ParsePreySubtitle

"subtitleN [cK] <seconds> <text>" and "subtitlecombatN ...", as retail Prey reads them: N from 1
(none = 1), K 1-4 the subtitles.gui line, a combat line three lines further down. A line with the
number of an earlier one replaces it; the list stays in number order, which is their order in time.
===============
*/
static bool Snd_ParsePreySubtitle( idLexer &src, const idToken &directive, idList<soundPreySubtitle_t> &list ) {
	const bool combat = !directive.IcmpPrefix( "subtitlecombat" );
	const char *suffix = directive.c_str() + idStr::Length( combat ? "subtitlecombat" : "subtitle" );
	for ( const char *p = suffix; *p != '\0'; p++ ) {
		if ( *p < '0' || *p > '9' ) {
			src.Warning( "unknown keyword '%s' (a subtitle is subtitleN or subtitlecombatN)", directive.c_str() );
			return false;
		}
	}
	const int number = ( suffix[0] != '\0' ) ? atoi( suffix ) : 1;
	if ( number < 1 ) {
		src.Warning( "subtitle number out of range in '%s'", directive.c_str() );
		return false;
	}
	idToken token;
	if ( !src.ReadTokenOnLine( &token ) ) {
		src.Warning( "expected time after %s", directive.c_str() );
		return false;
	}
	int slot = 0;
	if ( token[0] == 'c' || token[0] == 'C' ) {
		const int channel = atoi( token.c_str() + 1 );
		if ( channel < 1 || channel > 4 ) {
			src.Warning( "subtitle line '%s' out of range 1-4", token.c_str() );
			return false;
		}
		slot = channel - 1;
		if ( !src.ReadTokenOnLine( &token ) ) {
			src.Warning( "expected time after subtitle channel" );
			return false;
		}
	}
	soundPreySubtitle_t sub;
	sub.number = number;
	sub.time = token.GetFloatValue();
	sub.slot = combat ? slot + 3 : slot;
	if ( !src.ReadTokenOnLine( &token ) ) {
		src.Warning( "expected text after %s and its time", directive.c_str() );
		return false;
	}
	sub.text = token;
	int i;
	for ( i = 0; i < list.Num() && list[i].number < number; i++ ) {
	}
	if ( i < list.Num() && list[i].number == number ) {
		list[i] = sub;
	} else {
		list.Insert( sub, i );
	}
	return true;
}

// A Prey keyword parsed but not acted on yet: once per keyword
static void Snd_PreyReportOnce( const char *keyword, const char *shader, const char *what ) {
	static idStrList reported;
	idStr key = keyword;
	key.ToLower();
	if ( reported.FindIndex( key ) >= 0 ) {
		return;
	}
	reported.Append( key );
	common->Printf( "sound shader '%s': Prey keyword '%s' %s (docs/prey-port.md; reported once)\n", shader, keyword, what );
}

bool idSoundShader::ParseShader( idLexer &src ) {
	int			i;
	idToken		token;

	parms.minDistance = 1;
	parms.maxDistance = 10;
	parms.volume = 1;
	parms.shakes = 0;
	parms.soundShaderFlags = 0;
	parms.soundClass = 0;

	speakerMask = 0;
	altSound = NULL;
	minFrequencyShift = 1.0f;
	maxFrequencyShift = 1.0f;
	frequentlyUsed = false;
	noShakes = false;
	shakeData.Clear();

	// DUDE: Quake 4 authors distances in map units; the mixer works in metres
	const float distanceScale = GameTitle::Get().soundUnitsToMeters;

	for( i = 0; i < SOUND_MAX_LIST_WAVS; i++ ) {
		leadins[i] = NULL;
		entries[i] = NULL;
	}
	numEntries = 0;
	numLeadins = 0;

	int	maxSamples = idSoundSystemLocal::s_maxSoundsPerShader.GetInteger();
	if ( com_makingBuild.GetBool() || maxSamples <= 0 || maxSamples > SOUND_MAX_LIST_WAVS ) {
		maxSamples = SOUND_MAX_LIST_WAVS;
	}

	while ( 1 ) {
		if ( !src.ExpectAnyToken( &token ) ) {
			return false;
		}
		// end of definition
		else if ( token == "}" ) {
			break;
		}
		// minimum number of sounds
		else if ( !token.Icmp( "minSamples" ) ) {
			maxSamples = idMath::ClampInt( src.ParseInt(), SOUND_MAX_LIST_WAVS, maxSamples );
		}
		// description
		else if ( !token.Icmp( "description" ) ) {
			src.ReadTokenOnLine( &token );
			desc = token.c_str();
		}
		// mindistance
		else if ( !token.Icmp( "mindistance" ) ) {
			parms.minDistance = src.ParseFloat() * distanceScale;
		}
		// maxdistance
		else if ( !token.Icmp( "maxdistance" ) ) {
			parms.maxDistance = src.ParseFloat() * distanceScale;
		}
		// shakes screen
		else if ( !token.Icmp( "shakes" ) ) {
			src.ExpectAnyToken( &token );
			if ( token.type == TT_NUMBER ) {
				parms.shakes = token.GetFloatValue();
			} else {
				src.UnreadToken( &token );
				parms.shakes = 1.0f;
			}
		}
		// reverb
		else if ( !token.Icmp( "reverb" ) ) {
			src.ParseFloat();
			if ( !src.ExpectTokenString( "," ) ) {
				src.FreeSource();
				return false;
			}
			src.ParseFloat();
			// no longer supported
		}
		// volume
		else if ( !token.Icmp( "volume" ) ) {
			parms.volume = src.ParseFloat();
		}
		// DUDE: Quake 4 keywords
		// volumeDb: Raven's name for volume, which is in dB here too
		else if ( !token.Icmp( "volumeDb" ) ) {
			parms.volume = src.ParseFloat();
		}
		// shakeData <entry> <envelope>: precomputed screen-shake amplitudes for one sample
		else if ( !token.Icmp( "shakeData" ) ) {
			const int index = src.ParseInt();
			if ( !src.ReadTokenOnLine( &token ) ) {
				src.Warning( "shakeData without amplitudes" );
				return false;
			}
			if ( index >= 0 && index < SOUND_MAX_LIST_WAVS ) {
				while ( shakeData.Num() <= index ) {
					shakeData.Append( "" );
				}
				shakeData[index] = token;
			}
		}
		// no_shakes: never shakes, even when the game asks
		else if ( !token.Icmp( "no_shakes" ) ) {
			parms.shakes = 0.0f;
			noShakes = true;
		}
		// frequencyShift <min>, <max>: each play picks a pitch in the range
		else if ( !token.Icmp( "frequencyShift" ) ) {
			minFrequencyShift = src.ParseFloat();
			if ( !src.ExpectTokenString( "," ) ) {
				return false;
			}
			maxFrequencyShift = src.ParseFloat();
		}
		// frequentlyUsed: keep decoded in memory (every sample already is here)
		else if ( !token.Icmp( "frequentlyUsed" ) ) {
			frequentlyUsed = true;
		}
		else if ( !token.Icmp( "noRandomStart" ) ) {
			parms.soundShaderFlags |= SSF_NO_RANDOMSTART;
		}
		else if ( !token.Icmp( "voForPlayer" ) ) {
			parms.soundShaderFlags |= SSF_VO_FOR_PLAYER;
		}
		// leadinVolume is used to allow light breaking leadin sounds to be much louder than the broken loop
		else if ( !token.Icmp( "leadinVolume" ) ) {
			leadinVolume = src.ParseFloat();
		}
		// speaker mask
		else if ( !token.Icmp( "mask_center" ) ) {
			speakerMask |= 1<<SPEAKER_CENTER;
		}
		// speaker mask
		else if ( !token.Icmp( "mask_left" ) ) {
			speakerMask |= 1<<SPEAKER_LEFT;
		}
		// speaker mask
		else if ( !token.Icmp( "mask_right" ) ) {
			speakerMask |= 1<<SPEAKER_RIGHT;
		}
		// speaker mask
		else if ( !token.Icmp( "mask_backright" ) ) {
			speakerMask |= 1<<SPEAKER_BACKRIGHT;
		}
		// speaker mask
		else if ( !token.Icmp( "mask_backleft" ) ) {
			speakerMask |= 1<<SPEAKER_BACKLEFT;
		}
		// speaker mask
		else if ( !token.Icmp( "mask_lfe" ) ) {
			speakerMask |= 1<<SPEAKER_LFE;
		}
		// soundClass
		else if ( !token.Icmp( "soundClass" ) ) {
			if ( Snd_IsPrey() ) {
				// DUDE: Prey writes the class by name (SC_VOICE ...) and has five of them
				src.ReadToken( &token );
				parms.soundClass = Snd_PreySoundClass( token );
				if ( parms.soundClass < 0 || parms.soundClass >= SOUND_CLASS_SLOTS ) {
					src.Warning( "SoundClass '%s' out of range", token.c_str() );
					return false;
				}
			} else {
				parms.soundClass = src.ParseInt();
				if ( parms.soundClass < 0 || parms.soundClass >= SOUND_MAX_CLASSES ) {
					src.Warning( "SoundClass out of range" );
					return false;
				}
			}
		}
		// DUDE: Prey (2006) flags (its SDK's SSF_*, at DUDE's bits: sound.h). The mixer acts on noReverb and
		// omniWhenClose; noPortalFlow keeps a sound out of the game portals, which carry no sound in DUDE yet;
		// jawFlap's voice amplitude is the game library's to read (P5)
		else if ( Snd_IsPrey() && !token.Icmp( "noReverb" ) ) {
			parms.soundShaderFlags |= SSF_PREY_NOREVERB;
		}
		else if ( Snd_IsPrey() && !token.Icmp( "omniWhenClose" ) ) {
			parms.soundShaderFlags |= SSF_PREY_OMNI_WHEN_CLOSE;
		}
		else if ( Snd_IsPrey() && !token.Icmp( "noPortalFlow" ) ) {
			parms.soundShaderFlags |= SSF_PREY_NOPORTALFLOW;
		}
		else if ( Snd_IsPrey() && !token.Icmp( "jawFlap" ) ) {
			parms.soundShaderFlags |= SSF_PREY_VOICEAMPLITUDE;
		}
		else if ( Snd_IsPrey() && !token.IcmpPrefix( "subtitle" ) ) {
			// shown by the session (subtitles.gui) while the sound plays
			if ( !Snd_ParsePreySubtitle( src, token, preySubtitles ) ) {
				Decl_SkipValuesOnLine( src );
			}
		}
		else if ( Snd_IsPrey() && !token.Icmp( "bleep" ) ) {
			// "bleep <entry> <delay> <duration>": the mixer silences that part of that entry with com_profanity 0
			preyBleepSample = src.ParseInt();
			preyBleepDelay = src.ParseFloat();
			preyBleepDuration = src.ParseFloat();
		}
		else if ( Snd_IsPrey() && !token.Icmp( "if" ) ) {
			// "if ( parm6 == 0 ) <sample>": one retail shader, which its own comment calls
			// unfinished; the condition is read past and every sample kept
			Snd_PreyReportOnce( token, GetName(), "condition ignored, every sample kept" );
			if ( src.ExpectTokenString( "(" ) ) {
				int depth = 1;
				while ( depth > 0 && src.ReadToken( &token ) ) {
					if ( token == "(" ) {
						depth++;
					} else if ( token == ")" ) {
						depth--;
					}
				}
			}
		}
		// altSound
		else if ( !token.Icmp( "altSound" ) ) {
			if ( !src.ExpectAnyToken( &token ) ) {
				return false;
			}
			altSound = declManager->FindSound( token.c_str() );
		}
		// ordered
		else if ( !token.Icmp( "ordered" ) ) {
			// no longer supported
		}
		// no_dups
		else if ( !token.Icmp( "no_dups" ) ) {
			parms.soundShaderFlags |= SSF_NO_DUPS;
		}
		// no_flicker
		else if ( !token.Icmp( "no_flicker" ) ) {
			parms.soundShaderFlags |= SSF_NO_FLICKER;
		}
		// plain
		else if ( !token.Icmp( "plain" ) ) {
			// no longer supported
		}
		// looping
		else if ( !token.Icmp( "looping" ) ) {
			parms.soundShaderFlags |= SSF_LOOPING;
		}
		// no occlusion
		else if ( !token.Icmp( "no_occlusion" ) ) {
			parms.soundShaderFlags |= SSF_NO_OCCLUSION;
		}
		// private
		else if ( !token.Icmp( "private" ) ) {
			parms.soundShaderFlags |= SSF_PRIVATE_SOUND;
		}
		// antiPrivate
		else if ( !token.Icmp( "antiPrivate" ) ) {
			parms.soundShaderFlags |= SSF_ANTI_PRIVATE_SOUND;
		}
		// once
		else if ( !token.Icmp( "playonce" ) ) {
			parms.soundShaderFlags |= SSF_PLAY_ONCE;
		}
		// global
		else if ( !token.Icmp( "global" ) ) {
			parms.soundShaderFlags |= SSF_GLOBAL;
		}
		// unclamped
		else if ( !token.Icmp( "unclamped" ) ) {
			parms.soundShaderFlags |= SSF_UNCLAMPED;
		}
		// omnidirectional
		else if ( !token.Icmp( "omnidirectional" ) ) {
			parms.soundShaderFlags |= SSF_OMNIDIRECTIONAL;
		}
		// onDemand can't be a parms, because we must track all references and overrides would confuse it
		else if ( !token.Icmp( "onDemand" ) ) {
			// no longer loading sounds on demand
			//onDemand = true;
		}

		// the wave files
		else if ( !token.Icmp( "leadin" ) ) {
			// add to the leadin list
			if ( !src.ReadToken( &token ) ) {
				src.Warning( "Expected sound after leadin" );
				return false;
			}
			if ( soundSystemLocal.soundCache && numLeadins < maxSamples ) {
				leadins[ numLeadins ] = soundSystemLocal.soundCache->FindSound( token.c_str(), onDemand );
				numLeadins++;
			}
		} else if ( token.Find( ".wav", false ) != -1 || token.Find( ".ogg", false ) != -1
				|| ( GameTitle::Get().bareSampleNames && ( token.Find( '/' ) != -1 || token.Find( '\\' ) != -1 ) ) ) {
			// add to the wav list (DUDE: Quake 4 names samples by path without an extension;
			// the sample loader finds the .ogg, or the .wav)
			if ( soundSystemLocal.soundCache && numEntries < maxSamples ) {
				token.BackSlashesToSlashes();
				idStr lang = cvarSystem->GetCVarString( "sys_lang" );
				const char *voPrefix = GameTitle::Get().voLanguagePrefix;
				if ( voPrefix != NULL ) {
					// DUDE: Quake 4 keeps every language's voice-over in its own folder, English
					// included: sound/vo/x plays sound/vo_<lang>/x
					if ( !token.IcmpPrefix( "sound/vo/" ) ) {
						const idStr line = token.c_str() + 9;
						idStr work = va( "%s%s/%s", voPrefix, lang.c_str(), line.c_str() );
						if ( lang.Icmp( "english" ) != 0 ) {
							// a language pack that does not voice this line falls back to English
							idStr probe = work;
							probe.SetFileExtension( ".ogg" );
							if ( fileSystem->ReadFile( probe, NULL, NULL ) <= 0 && fileSystem->ReadFile( work, NULL, NULL ) <= 0 ) {
								work = va( "%senglish/%s", voPrefix, line.c_str() );
							}
						}
						token = work;
					}
				} else if ( lang.Icmp( "english" ) != 0 && token.Find( "sound/vo/", false ) >= 0 ) {
					idStr work = token;
					work.ToLower();
					work.StripLeading( "sound/vo/" );
					work = va( "sound/vo/%s/%s", lang.c_str(), work.c_str() );
					if ( fileSystem->ReadFile( work, NULL, NULL ) > 0 ) {
						token = work;
					} else {
						// also try to find it with the .ogg extension
						work.SetFileExtension( ".ogg" );
						if ( fileSystem->ReadFile( work, NULL, NULL ) > 0 ) {
							token = work;
						}
					}
				}
				entries[ numEntries ] = soundSystemLocal.soundCache->FindSound( token.c_str(), onDemand );
				numEntries++;
			}
		} else {
			// DUDE: an unknown keyword (framework/DeclLenient.h): retail defaults the shader
			if ( decl_skipUnknown.GetBool() ) {
				src.Warning( "unknown sound shader keyword '%s' in '%s': SKIPPED, the rest of the shader is kept "
					"(decl_skipUnknown 1)", token.c_str(), GetName() );
				Decl_SkipValuesOnLine( src );
				continue;
			}
			src.Warning( "unknown sound shader keyword '%s' in '%s': the WHOLE SOUND SHADER IS DEFAULTED (it plays the "
				"default sound), as in retail - decl_skipUnknown 1 skips unknown keywords instead", token.c_str(), GetName() );
			return false;
		}
	}

	if ( parms.shakes > 0.0f ) {
		CheckShakesAndOgg();
	}

	return true;
}

/*
===============
idSoundShader::CheckShakesAndOgg
===============
*/
bool idSoundShader::CheckShakesAndOgg( void ) const {
	// DUDE: only called once, when the shader is parsed (id also ran it on every start of a
	// shaking sound - Quake 4 starts shaking OGG sounds constantly, airdefense1's cannons).
	// Only a developer note: shakes from OGG work - idSoundWorldLocal::FindAmplitude decodes the
	// playing channel (GatherChannelSamples -> DecodeOGG on the kept compressed data) whenever a
	// sample has no amplitudeData, which DUDE never builds for any format.
	bool ret = false;
	for ( int i = 0; i < numLeadins + numEntries; i++ ) {
		const idSoundSample *sample = ( i < numLeadins ) ? leadins[ i ] : entries[ i - numLeadins ];
		if ( sample->objectInfo.wFormatTag == WAVE_FORMAT_TAG_OGG ) {
			common->DPrintf( "sound shader '%s' has shakes and uses OGG file '%s' (amplitude decoded at play)\n",
								GetName(), sample->name.c_str() );
			ret = true;
		}
	}
	return ret;
}

/*
===============
idSoundShader::GetShakeData
===============
*/
const char *idSoundShader::GetShakeData( int index ) const {
	if ( index < 0 || index >= shakeData.Num() || shakeData[index].Length() == 0 ) {
		return NULL;
	}
	return shakeData[index].c_str();
}

/*
===============
idSoundShader::List
===============
*/
void idSoundShader::List() const {
	idStrList	shaders;

	common->Printf( "%4i: %s\n", Index(), GetName() );
	if ( idStr::Icmp( GetDescription(), "<no description>" ) != 0 ) {
		common->Printf( "      description: %s\n", GetDescription() );
	}
	for( int k = 0; k < numLeadins ; k++ ) {
		const idSoundSample *objectp = leadins[k];
		if ( objectp ) {
			common->Printf( "      %5dms %4dKb %s (LEADIN)\n", soundSystemLocal.SamplesToMilliseconds(objectp->LengthIn44kHzSamples()), (objectp->objectMemSize/1024)
				,objectp->name.c_str() );
		}
	}
	for( int k = 0; k < numEntries; k++ ) {
		const idSoundSample *objectp = entries[k];
		if ( objectp ) {
			common->Printf( "      %5dms %4dKb %s\n", soundSystemLocal.SamplesToMilliseconds(objectp->LengthIn44kHzSamples()), (objectp->objectMemSize/1024)
				,objectp->name.c_str() );
		}
	}
}

/*
===============
idSoundShader::GetAltSound
===============
*/
const idSoundShader *idSoundShader::GetAltSound( void ) const {
	return altSound;
}

/*
===============
idSoundShader::GetMinDistance
===============
*/
float idSoundShader::GetMinDistance() const {
	return parms.minDistance;
}

/*
===============
idSoundShader::GetMaxDistance
===============
*/
float idSoundShader::GetMaxDistance() const {
	return parms.maxDistance;
}

/*
===============
idSoundShader::GetDescription
===============
*/
const char *idSoundShader::GetDescription() const {
	return desc;
}

/*
===============
idSoundShader::HasDefaultSound
===============
*/
bool idSoundShader::HasDefaultSound() const {
	for ( int i = 0; i < numEntries; i++ ) {
		if ( entries[i] && entries[i]->defaultSound ) {
			return true;
		}
	}
	return false;
}

/*
===============
idSoundShader::GetTimeLength

DUDE: the longest sample's play time; a sample's size counts every channel.
===============
*/
float idSoundShader::GetTimeLength( void ) const {
	float longest = 0.0f;
	for ( int i = 0; i < numEntries; i++ ) {
		const idSoundSample *sample = entries[i];
		if ( sample != NULL ) {
			const int channels = Max( 1, (int)sample->objectInfo.nChannels );
			longest = Max( longest, (float)sample->LengthIn44kHzSamples() / (float)( channels * PRIMARYFREQ ) );
		}
	}
	return longest;
}

/*
===============
idSoundShader::GetParms
===============
*/
const soundShaderParms_t *idSoundShader::GetParms() const {
	return &parms;
}

/*
===============
idSoundShader::GetNumSounds
===============
*/
int idSoundShader::GetNumSounds() const {
	return numLeadins + numEntries;
}

/*
===============
idSoundShader::GetSound
===============
*/
const char *idSoundShader::GetSound( int index ) const {
	if ( index >= 0 ) {
		if ( index < numLeadins ) {
			return leadins[index]->name.c_str();
		}
		index -= numLeadins;
		if ( index < numEntries ) {
			return entries[index]->name.c_str();
		}
	}
	return "";
}
