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
#include "idlib/hashing/MD4.h"
#include "renderer/tr_local.h"
#include "renderer/FrameTrace.h"

#include "renderer/Image.h"
#include "renderer/rhi/RHI.h"		// DUDE Phase 4 M2: Vulkan-backend image uploads
#include <atomic>					// DUDE: the parallel load's worker phase timers

// DUDE: modern GL enums for the RGBA16F _currentRender capture (r_hdr). The legacy
// renderer pulls SDL_opengl.h, which may predate GL3, so guard like rhi/GL3Local.h does.
#ifndef GL_RGBA16F
#define GL_RGBA16F  0x881A
#endif
#ifndef GL_TEXTURE_SWIZZLE_A
#define GL_TEXTURE_SWIZZLE_A  0x8E45
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT  0x140B
#endif
#ifndef GL_R8
#define GL_R8  0x8229
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0  0x8CE0
#endif

/*
PROBLEM: compressed textures may break the zero clamp rule!
*/

static bool FormatIsDXT( int internalFormat ) {
	if ( (internalFormat < GL_COMPRESSED_RGB_S3TC_DXT1_EXT
	       || internalFormat > GL_COMPRESSED_RGBA_S3TC_DXT5_EXT)
	    && internalFormat != GL_COMPRESSED_RGBA_BPTC_UNORM ) {
		return false;
	}
	return true;
}

int MakePowerOfTwo( int num ) {
	int		pot;
	for (pot = 1 ; pot < num ; pot<<=1) {
	}
	return pot;
}

/*
================
BitsForInternalFormat

Used for determining memory utilization
================
*/
int idImage::BitsForInternalFormat( int internalFormat ) const {
	switch ( internalFormat ) {
	case GL_INTENSITY8:
	case 1:
		return 8;
	case 2:
	case GL_LUMINANCE8_ALPHA8:
		return 16;
	case 3:
		return 32;		// on some future hardware, this may actually be 24, but be conservative
	case 4:
		return 32;
	case GL_LUMINANCE8:
		return 8;
	case GL_ALPHA8:
		return 8;
	case GL_R8:
		return 8;		// DUDE: TD_MONO (baked AO maps)
	case GL_RGBA8:
		return 32;
	case GL_RGB8:
		return 32;		// on some future hardware, this may actually be 24, but be conservative
	case GL_RGBA16F:
		return 64;		// DUDE: _currentRender float capture while r_hdr is active
	case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
		return 4;
	case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
		return 4;
	case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
		return 8;
	case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
		return 8;
	case GL_COMPRESSED_RGBA_BPTC_UNORM:
		return 8;
	case GL_RGBA4:
		return 16;
	case GL_RGB5:
		return 16;
	case GL_COLOR_INDEX8_EXT:
		return 8;
	case GL_COLOR_INDEX:
		return 8;
	case GL_COMPRESSED_RGB_ARB:
		return 4;			// not sure
	case GL_COMPRESSED_RGBA_ARB:
		return 8;			// not sure
	default:
		common->Error( "R_BitsForInternalFormat: BAD FORMAT:%i", internalFormat );
	}
	return 0;
}

/*
==================
UploadCompressedNormalMap

Create a 256 color palette to be used by compressed normal maps
==================
*/
void idImage::UploadCompressedNormalMap( int width, int height, const byte *rgba, int mipLevel ) {
	byte	*normals;
	const byte	*in;
	byte	*out;
	int		i, j;
	int		x, y, z;
	int		row;

	// OpenGL's pixel packing rule
	row = width < 4 ? 4 : width;

	normals = (byte *)_alloca( row * height );
	if ( !normals ) {
		common->Error( "R_UploadCompressedNormalMap: _alloca failed" );
	}

	in = rgba;
	out = normals;
	for ( i = 0 ; i < height ; i++, out += row, in += width * 4 ) {
		for ( j = 0 ; j < width ; j++ ) {
			x = in[ j * 4 + 0 ];
			y = in[ j * 4 + 1 ];
			z = in[ j * 4 + 2 ];

			int c;
			if ( x == 128 && y == 128 && z == 128 ) {
				// the "nullnormal" color
				c = 255;
			} else {
				c = ( globalImages->originalToCompressed[x] << 4 ) | globalImages->originalToCompressed[y];
				if ( c == 255 ) {
					c = 254;	// don't use the nullnormal color
				}
			}
			out[j] = c;
		}
	}

	if ( mipLevel == 0 ) {
		// Optionally write out the paletized normal map to a .tga
		if ( globalImages->image_writeNormalTGAPalletized.GetBool() ) {
			char filename[MAX_IMAGE_NAME];
			ImageProgramStringToCompressedFileName( imgName, filename );
			char *ext = strrchr(filename, '.');
			if ( ext ) {
				strcpy(ext, "_pal.tga");
				R_WritePalTGA( filename, normals, globalImages->compressedPalette, width, height);
			}
		}
	}

	if ( glConfig.sharedTexturePaletteAvailable ) {
		qglTexImage2D( GL_TEXTURE_2D,
					mipLevel,
					GL_COLOR_INDEX8_EXT,
					width,
					height,
					0,
					GL_COLOR_INDEX,
					GL_UNSIGNED_BYTE,
					normals );
	}
}


//=======================================================================


static byte	mipBlendColors[16][4] = {
	{0,0,0,0},
	{255,0,0,128},
	{0,255,0,128},
	{0,0,255,128},
	{255,0,0,128},
	{0,255,0,128},
	{0,0,255,128},
	{255,0,0,128},
	{0,255,0,128},
	{0,0,255,128},
	{255,0,0,128},
	{0,255,0,128},
	{0,0,255,128},
	{255,0,0,128},
	{0,255,0,128},
	{0,0,255,128},
};

/*
===============
R_CoreSafeInternalFormat

DUDE: core profiles removed the component-selection internal formats
(LUMINANCE/INTENSITY/ALPHA families). The upload data is always RGBA8888
and those formats were only chosen when the relevant channels are identical,
so promoting to RGBA8 samples the exact same values — costs memory only.
===============
*/
// DUDE Vulkan "compress on upload" helpers, defined beside idImage::VulkanBlockFormat below
static int  R_BcGlFormat( int format );
static void R_EncodeBlockLevels( int format, byte **levelData, const int *levelW, const int *levelH, int *levelBytes, int numLevels );

static GLenum R_CoreSafeInternalFormat( GLenum f ) {
	if ( !glConfig.coreProfile ) {
		return f;
	}
	switch ( f ) {
	case GL_INTENSITY8:
	case GL_LUMINANCE8_ALPHA8:
	case GL_ALPHA8:
		return GL_RGBA8;
	case GL_LUMINANCE8:
		return GL_RGB8;
	default:
		return f;
	}
}

/*
===============
SelectInternalFormat

This may need to scan six cube map images
===============
*/
GLenum idImage::SelectInternalFormat( const byte **dataPtrs, int numDataPtrs, int width, int height,
									 textureDepth_t minimumDepth ) const {
	int		i, c;
	const byte	*scan;
	int		rgbOr, rgbAnd, aOr, aAnd;
	int		rgbDiffer, rgbaDiffer;

	// DUDE: single-channel images (baked AO maps, only .r is sampled) keep just the red
	// channel. GL converts the RGBA upload data itself; R8 is core-only here, so the legacy
	// context falls back to the lossless 32 bit formats.
	if ( minimumDepth == TD_MONO ) {
		if ( glConfig.coreProfile ) {
			return GL_R8;
		}
		minimumDepth = TD_HIGH_QUALITY;
	}

	// TODO: or always use BC7 if available? do textures take longer to load then?
	//       would look better at least...
	const bool useBC7compression = glConfig.bptcTextureCompressionAvailable
						&& globalImages->image_useCompression.GetInteger() == 2;

	// determine if the rgb channels are all the same
	// and if either all rgb or all alpha are 255
	c = width*height;
	rgbDiffer = 0;
	rgbaDiffer = 0;
	rgbOr = 0;
	rgbAnd = -1;
	aOr = 0;
	aAnd = -1;

	for ( int side = 0 ; side < numDataPtrs ; side++ ) {
		scan = dataPtrs[side];
		for ( i = 0; i < c; i++, scan += 4 ) {
			int		cor, cand;

			aOr |= scan[3];
			aAnd &= scan[3];

			cor = scan[0] | scan[1] | scan[2];
			cand = scan[0] & scan[1] & scan[2];

			// if rgb are all the same, the or and and will match
			rgbDiffer |= ( cor ^ cand );

			rgbOr |= cor;
			rgbAnd &= cand;

			cor |= scan[3];
			cand &= scan[3];

			rgbaDiffer |= ( cor ^ cand );
		}
	}

	// we assume that all 0 implies that the alpha channel isn't needed,
	// because some tools will spit out 32 bit images with a 0 alpha instead
	// of 255 alpha, but if the alpha actually is referenced, there will be
	// different behavior in the compressed vs uncompressed states.
	bool needAlpha;
	if ( aAnd == 255 || aOr == 0 ) {
		needAlpha = false;
	} else {
		needAlpha = true;
	}

	// catch normal maps first
	if ( minimumDepth == TD_BUMP ) {
		// DG: put the glConfig.sharedTexturePaletteAvailable check first because nowadays it's usually false
		if ( glConfig.sharedTexturePaletteAvailable && globalImages->image_useCompression.GetBool() && globalImages->image_useNormalCompression.GetInteger() == 1 ) {
			// image_useNormalCompression should only be set to 1 on nv_10 and nv_20 paths
			return GL_COLOR_INDEX8_EXT;
		} else if ( globalImages->image_useCompression.GetBool() && globalImages->image_useNormalCompression.GetInteger() && glConfig.textureCompressionAvailable ) {
			if ( useBC7compression ) {
				return GL_COMPRESSED_RGBA_BPTC_UNORM;
			} else {
				// image_useNormalCompression == 2 uses rxgb format which produces really good quality for medium settings
				return GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
			}
		} else {
			// we always need the alpha channel for bump maps for swizzling
			return GL_RGBA8;
		}
	}

	// allow a complete override of image compression with a cvar
	if ( !globalImages->image_useCompression.GetBool() ) {
		minimumDepth = TD_HIGH_QUALITY;
	}

	if ( minimumDepth == TD_SPECULAR ) {
		// we are assuming that any alpha channel is unintentional
		if ( glConfig.textureCompressionAvailable ) {
			return useBC7compression ? GL_COMPRESSED_RGBA_BPTC_UNORM : GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
		} else {
			return GL_RGB5;
		}
	}
	if ( minimumDepth == TD_DIFFUSE ) {
		// we might intentionally have an alpha channel for alpha tested textures
		if ( glConfig.textureCompressionAvailable ) {
			if ( useBC7compression ) {
				return GL_COMPRESSED_RGBA_BPTC_UNORM;
			}
			if ( !needAlpha ) {
				return GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
			} else {
				return GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
			}
		} else if ( ( aAnd == 255 || aOr == 0 ) ) {
			return GL_RGB5;
		} else {
			return GL_RGBA4;
		}
	}

	// there will probably be some drivers that don't
	// correctly handle the intensity/alpha/luminance/luminance+alpha
	// formats, so provide a fallback that only uses the rgb/rgba formats
	if ( !globalImages->image_useAllFormats.GetBool() ) {
		// pretend rgb is varying and inconsistant, which
		// prevents any of the more compact forms
		rgbDiffer = 1;
		rgbaDiffer = 1;
		rgbAnd = 0;
	}

	// cases without alpha
	if ( !needAlpha ) {
		if ( minimumDepth == TD_HIGH_QUALITY ) {
			return GL_RGB8;			// four bytes
		}
		if ( glConfig.textureCompressionAvailable ) {
			return useBC7compression ? GL_COMPRESSED_RGBA_BPTC_UNORM    // 1byte/pixel
			                         : GL_COMPRESSED_RGB_S3TC_DXT1_EXT; // half byte
		}
		return GL_RGB5;			// two bytes
	}

	// cases with alpha
	if ( !rgbaDiffer ) {
		if ( minimumDepth != TD_HIGH_QUALITY && glConfig.textureCompressionAvailable ) {
			return useBC7compression ? GL_COMPRESSED_RGBA_BPTC_UNORM : GL_COMPRESSED_RGBA_S3TC_DXT3_EXT; // one byte
		}
		return GL_INTENSITY8;	// single byte for all channels
	}

#if 0
	// we don't support alpha textures any more, because there
	// is a discrepancy in the definition of TEX_ENV_COMBINE that
	// causes them to be treated as 0 0 0 A, instead of 1 1 1 A as
	// normal texture modulation treats them
	if ( rgbAnd == 255 ) {
		return GL_ALPHA8;		// single byte, only alpha
	}
#endif

	if ( minimumDepth == TD_HIGH_QUALITY ) {
		return GL_RGBA8;	// four bytes
	}
	if ( glConfig.textureCompressionAvailable ) {
		return useBC7compression ? GL_COMPRESSED_RGBA_BPTC_UNORM : GL_COMPRESSED_RGBA_S3TC_DXT3_EXT; // one byte
	}
	if ( !rgbDiffer ) {
		return GL_LUMINANCE8_ALPHA8;	// two bytes, max quality
	}
	return GL_RGBA4;	// two bytes
}

/*
==================
SetImageFilterAndRepeat
==================
*/
void idImage::SetImageFilterAndRepeat() const {
	// set the minimize / maximize filtering
	switch( filter ) {
	case TF_DEFAULT:
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, globalImages->textureMinFilter );
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, globalImages->textureMaxFilter );
		break;
	case TF_LINEAR:
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
		break;
	case TF_NEAREST:
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
		break;
	default:
		common->FatalError( "R_CreateImage: bad texture filter" );
	}

	if ( glConfig.anisotropicAvailable ) {
		// only do aniso filtering on mip mapped images
		if ( filter == TF_DEFAULT ) {
			qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, globalImages->textureAnisotropy );
		} else {
			qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1 );
		}
	}
	if ( glConfig.textureLODBiasAvailable ) {
		qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS_EXT, globalImages->textureLODBias );
	}

	// set the wrap/clamp modes
	switch( repeat ) {
	case TR_REPEAT:
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT );
		break;
	case TR_CLAMP_TO_BORDER:
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER );
		break;
	case TR_CLAMP_TO_ZERO:
	case TR_CLAMP_TO_ZERO_ALPHA:
	case TR_CLAMP:
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		break;
	default:
		common->FatalError( "R_CreateImage: bad texture repeat" );
	}
}

/*
================
idImage::Downsize
helper function that takes the current width/height and might make them smaller
================
*/
void idImage::GetDownsize( int &scaled_width, int &scaled_height ) const {
	int size = 0;

	// perform optional picmip operation to save texture memory
	if ( depth == TD_SPECULAR && globalImages->image_downSizeSpecular.GetInteger() ) {
		size = globalImages->image_downSizeSpecularLimit.GetInteger();
		if ( size == 0 ) {
			size = 64;
		}
	} else if ( depth == TD_BUMP && globalImages->image_downSizeBump.GetInteger() ) {
		size = globalImages->image_downSizeBumpLimit.GetInteger();
		if ( size == 0 ) {
			size = 64;
		}
	} else if ( ( allowDownSize || globalImages->image_forceDownSize.GetBool() ) && globalImages->image_downSize.GetInteger() ) {
		size = globalImages->image_downSizeLimit.GetInteger();
		if ( size == 0 ) {
			size = 256;
		}
	}

	if ( size > 0 ) {
		while ( scaled_width > size || scaled_height > size ) {
			if ( scaled_width > 1 ) {
				scaled_width >>= 1;
			}
			if ( scaled_height > 1 ) {
				scaled_height >>= 1;
			}
		}
	}

	// clamp to minimum size
	if ( scaled_width < 1 ) {
		scaled_width = 1;
	}
	if ( scaled_height < 1 ) {
		scaled_height = 1;
	}

	// clamp size to the hardware specific upper limit
	// scale both axis down equally so we don't have to
	// deal with a half mip resampling
	// This causes a 512*256 texture to sample down to
	// 256*128 on a voodoo3, even though it could be 256*256
	while ( scaled_width > glConfig.maxTextureSize
		|| scaled_height > glConfig.maxTextureSize ) {
		scaled_width >>= 1;
		scaled_height >>= 1;
	}
}

/*
================
GenerateImage

The alpha channel bytes should be 255 if you don't
want the channel.

We need a material characteristic to ask for specific texture modes.

Designed limitations of flexibility:

No support for texture borders.

No support for texture border color.

No support for texture environment colors or GL_BLEND or GL_DECAL
texture environments, because the automatic optimization to single
or dual component textures makes those modes potentially undefined.

No non-power-of-two images.

No palettized textures.

There is no way to specify separate wrap/clamp values for S and T

There is no way to specify explicit mip map levels

================
*/
static const float R_EMISSIVE_GLOW_THRESHOLD   = 0.08f;	// a glow map's lit texels (its black is not light)

// sRGB -> linear for every byte value: the expression the extents pass evaluated per bright texel channel
// (powf), tabled once at start-up with the same floats. On a bright 2K texture that powf was most of the pass.
struct srgbToLinearTable_t {
	float	v[256];
	srgbToLinearTable_t() {
		for ( int i = 0; i < 256; i++ ) {
			const float g = i * ( 1.0f / 255.0f );
			v[i] = ( g <= 0.04045f ) ? g / 12.92f : powf( ( g + 0.055f ) / 1.055f, 2.4f );
		}
	}
};
static const srgbToLinearTable_t r_srgbToLinear;

/*
================
R_ImageStatsRGBA

DUDE: the per-image statistics taken from the decoded RGBA8 source at load, in one place:

averageColor (avg, 0..1): alpha-weighted mean RGB, strided so large textures stay cheap (at most ~4096 samples). Tints
the emissive GUI fill lights toward the screen's actual content and stands in as the RT emissive table's fallback
albedo. Left untouched when there is nothing meaningful to sample (NULL / fully transparent).

glowExtents (ext, when given; filled only when wantExtents): the RT emissive table's clip rectangle (Q2RTX's
recipe, textures.c) - the st rectangle enclosing the texels whose gamma luminance exceeds the glow threshold,
their mean LINEAR colour and their share of the samples, on a grid of at most ~256 x 256 texels (exact to 1/256
of the image; 65k reads for a 2K texture). Zeroed (= not valid) when not wanted: a normal map is never a glow
or diffuse stage, so its extents are never read.

alpha (when given): whether the alpha carries data - neither all 255 nor all 0, SelectInternalFormat's needAlpha
test, over every texel (a height field in an ORM sidecar's alpha may dip in only a few grooves) - and the level most
of it sits at: the peak of the alpha histogram smoothed over +-4 levels, so texel noise on a flat face does not split
its peak. For a height that is the surface's main face (a wall panel's front, not its vents), the plane parallax
keeps glued to the polygon.
================
*/
static void R_ImageStatsRGBA( const byte *pic, int w, int h, float avg[3], imageEmissiveExtents_t *ext, bool wantExtents,
                              imageAlphaStats_t *alpha ) {
	if ( ext ) {
		memset( ext, 0, sizeof( *ext ) );
	}
	if ( alpha ) {
		alpha->varies = false;
		alpha->plane = 255;
	}
	const int numTexels = w * h;
	if ( pic == NULL || w <= 0 || h <= 0 ) {
		return;
	}

	if ( alpha ) {
		int hist[256] = { 0 };
		for ( int i = 0; i < numTexels; i++ ) {
			hist[ pic[i * 4 + 3] ]++;
		}
		alpha->varies = !( hist[255] == numTexels || hist[0] == numTexels );
		int best = -1, bestLevel = 255;
		for ( int v = 0; v < 256; v++ ) {
			int sum = 0;
			for ( int k = ( v > 4 ? v - 4 : 0 ); k <= ( v < 251 ? v + 4 : 255 ); k++ ) {
				sum += hist[k];
			}
			if ( sum > best ) {
				best = sum;
				bestLevel = v;
			}
		}
		alpha->plane = (byte)bestLevel;
	}

	// the mean
	{
		const int stride = ( numTexels > 4096 ) ? ( numTexels / 4096 ) : 1;
		double sum[3] = { 0.0, 0.0, 0.0 };
		double wsum = 0.0;
		for ( int i = 0; i < numTexels; i += stride ) {
			const byte *p = pic + i * 4;
			const double a = p[3] * ( 1.0 / 255.0 );
			sum[0] += p[0] * a;
			sum[1] += p[1] * a;
			sum[2] += p[2] * a;
			wsum += a;
		}
		if ( wsum > 0.0 ) {
			const double inv = 1.0 / ( wsum * 255.0 );
			avg[0] = (float)( sum[0] * inv );
			avg[1] = (float)( sum[1] * inv );
			avg[2] = (float)( sum[2] * inv );
		}
	}

	// the bright extents
	if ( !ext || !wantExtents ) {
		return;
	}
	const float threshold = R_EMISSIVE_GLOW_THRESHOLD;
	const int sx = ( w > 256 ) ? w / 256 : 1, sy = ( h > 256 ) ? h / 256 : 1;
	int minX = w, minY = h, maxX = -1, maxY = -1, bright = 0, samples = 0;
	double sum[3] = { 0.0, 0.0, 0.0 };
	for ( int y = 0; y < h; y += sy ) {
		for ( int x = 0; x < w; x += sx ) {
			const byte *px = pic + ( y * w + x ) * 4;
			samples++;
			const float lum = ( 0.2126f * px[0] + 0.7152f * px[1] + 0.0722f * px[2] ) * ( 1.0f / 255.0f );
			if ( lum <= threshold ) {
				continue;
			}
			bright++;
			sum[0] += r_srgbToLinear.v[px[0]];		// sRGB -> linear
			sum[1] += r_srgbToLinear.v[px[1]];
			sum[2] += r_srgbToLinear.v[px[2]];
			if ( x < minX ) { minX = x; }	if ( x > maxX ) { maxX = x; }
			if ( y < minY ) { minY = y; }	if ( y > maxY ) { maxY = y; }
		}
	}
	if ( bright == 0 ) {
		return;
	}
	ext->valid = true;
	ext->minST[0] = (float)minX / w;			ext->minST[1] = (float)minY / h;
	ext->maxST[0] = (float)( maxX + sx ) / w;	ext->maxST[1] = (float)( maxY + sy ) / h;
	for ( int c = 0; c < 3; c++ ) { ext->mean[c] = (float)( sum[c] / bright ); }
	ext->coverage = (float)bright / (float)samples;
	ext->entire = ( ext->maxST[0] - ext->minST[0] ) >= 0.9f && ( ext->maxST[1] - ext->minST[1] ) >= 0.9f;
}

/*
==============
R_VulkanAlphaReadsOne

DUDE: Vulkan uploads RGBA8 levels as they are, where GL stores an image whose alpha is all 0
without alpha (SelectInternalFormat: "all 0 implies that the alpha channel isn't needed" -
GL_RGB8, DXT1, ...), so the texture samples alpha 1 there. Vulkan's compressing tiers make the
same choice (BC1, VulkanBlockFormat); its uncompressed ones kept the 0, so a material that blends
by that alpha drew nothing: "_black" behind every Prey menu panel (blend blend, matColor 0.7) from
the High tier up, and any other all-zero-alpha image. True when every alpha byte of the texels is
0: the caller then uploads them with alpha 255, which samples as GL does. Not for normal maps (the
RXGB swizzle puts red in alpha) or TD_MONO (R8, alpha 1 already).
==============
*/
static bool R_VulkanAlphaReadsOne( const byte *pic, int texels ) {
	for ( int i = 0; i < texels; i++ ) {
		if ( pic[i * 4 + 3] != 0 ) {
			return false;
		}
	}
	return texels > 0;
}

static void R_SetAlphaOpaque( byte *pic, int texels ) {
	for ( int i = 0; i < texels; i++ ) {
		pic[i * 4 + 3] = 255;
	}
}

/*
================
R_ImageStatsCurrent

DUDE: true when the image already holds the statistics of this very source (statsTimestamp stamps the source
timestamp they were taken from), so a reload of the same file - the preset change's texture reload, a purged
image loaded again on demand - keeps them instead of decoding for them again. A changed file (reloadImages
after an edit) carries a new timestamp. Generators and defaulted images are never current.
================
*/
static bool R_ImageStatsCurrent( const idImage *img ) {
	return img->statsTimestamp != 0 && img->statsTimestamp != FILE_NOT_FOUND_TIMESTAMP
	    && img->statsTimestamp == img->timestamp && img->generatorFunction == NULL;
}

void idImage::GenerateImage( const byte *pic, int width, int height,
					   textureFilter_t filterParm, bool allowDownSizeParm,
					   textureRepeat_t repeatParm, textureDepth_t depthParm ) {
	bool	preserveBorder;
	byte		*scaledBuffer;
	int			scaled_width, scaled_height;
	byte		*shrunk;

	PurgeImage();

	filter = filterParm;
	allowDownSize = allowDownSizeParm;
	repeat = repeatParm;
	depth = depthParm;

	// if we don't have a rendering context, just return after we
	// have filled in the parms.  We must have the values set, or
	// an image match from a shader before OpenGL starts would miss
	// the generated texture
	if ( !glConfig.isInitialized ) {
		return;
	}

	// DUDE Phase 4 M2: under the Vulkan backend (no qgl) the upload goes
	// through the RHI instead — RGBA8 + CPU mip chain + sampler derived from
	// filter/repeat. The GL-side format shaping (compression, intensity
	// formats, downsizing) is deliberately not replicated; pic is the
	// full-resolution RGBA8 source here.
	if ( qglGenTextures == NULL ) {
		if ( glConfig.rhiBackend ) {
			if ( rhiHandle ) {
				rhi::GetRHI()->DestroyImage( rhiHandle );
				rhiHandle = 0;
			}
			// DUDE: the source statistics (emissive GUI fill-light tint, RT emissive extents), before the
			// RXGB swizzle below — the GL path samples them further down, but the Vulkan branch returns
			// before reaching it, so sample here or averageColor stays white
			if ( !R_ImageStatsCurrent( this ) ) {
				R_ImageStatsRGBA( pic, width, height, averageColor, &glowExtents, depth != TD_BUMP, &alphaStats );
				statsTimestamp = timestamp;
			}
			// normal maps: the shaders decode the RXGB layout unconditionally
			// (interaction.frag does bump.x = bump.a), and the GL upload path
			// swaps red into alpha "even on tga normal maps so we only have to
			// use one fragment program" — mirror that here or every normal's x
			// reads as +1 (the M4 bright-left/dark-right lighting bug)
			const byte *upload = pic;
			byte *swizzled = NULL;
			if ( depth == TD_BUMP && globalImages->image_useNormalCompression.GetInteger() != 1 ) {
				const int bytes = width * height * 4;
				swizzled = (byte *)R_StaticAlloc( bytes );
				memcpy( swizzled, pic, bytes );
				for ( int i = 0; i < bytes; i += 4 ) {
					swizzled[ i + 3 ] = swizzled[ i ];
					swizzled[ i ] = 0;
				}
				upload = swizzled;
			} else if ( depth != TD_BUMP && depth != TD_MONO && R_VulkanAlphaReadsOne( upload, width * height ) ) {
				// all-zero alpha samples as 1 on GL (R_VulkanAlphaReadsOne)
				const int bytes = width * height * 4;
				swizzled = (byte *)R_StaticAlloc( bytes );
				memcpy( swizzled, upload, bytes );
				R_SetAlphaOpaque( swizzled, width * height );
				upload = swizzled;
			}
			const int bcFormat = VulkanBlockFormat( upload, width, height );
			if ( bcFormat >= 0 ) {
				// DUDE "compress on upload" at a compressing tier: the mip chain CreateTexture2D
				// would have built, encoded here (R_CompressBcLevel) and uploaded as blocks - the
				// serial twin of LoadImageCpu's, so a demand load matches the level load
				static const int MAX_LEVELS = 16;
				byte *levelData[MAX_LEVELS];
				int levelW[MAX_LEVELS], levelH[MAX_LEVELS], levelBytes[MAX_LEVELS];
				int numLevels = 1;
				levelData[0] = (byte *)R_StaticAlloc( width * height * 4 );
				memcpy( levelData[0], upload, width * height * 4 );
				levelW[0] = width;
				levelH[0] = height;
				if ( filter == TF_DEFAULT ) {
					const bool preserveBorder = ( repeat == TR_CLAMP_TO_ZERO );
					const byte *src = levelData[0];
					int lw = width, lh = height;
					while ( ( lw > 1 || lh > 1 ) && numLevels < MAX_LEVELS ) {
						byte *shrunk = R_MipMap( src, lw, lh, preserveBorder );
						lw = lw > 1 ? lw >> 1 : 1;
						lh = lh > 1 ? lh >> 1 : 1;
						levelData[numLevels] = shrunk;
						levelW[numLevels] = lw;
						levelH[numLevels] = lh;
						numLevels++;
						src = shrunk;
					}
				}
				R_EncodeBlockLevels( bcFormat, levelData, levelW, levelH, levelBytes, numLevels );
				rhi::RHI::CompressedMip mips[MAX_LEVELS];
				for ( int i = 0; i < numLevels; i++ ) {
					mips[i].data = levelData[i];
					mips[i].w = levelW[i];
					mips[i].h = levelH[i];
					mips[i].bytes = levelBytes[i];
				}
				rhiHandle = rhi::GetRHI()->CreateTexture2DCompressed( width, height, (rhi::RHI::CompressedFormat)bcFormat,
					mips, numLevels, (int)filter, (int)repeat );
				for ( int i = 0; i < numLevels; i++ ) {
					R_StaticFree( levelData[i] );
				}
				internalFormat = R_BcGlFormat( bcFormat );
			} else {
				rhiHandle = rhi::GetRHI()->CreateTexture2D( width, height, upload,
					(int)filter, (int)repeat, filter == TF_DEFAULT, depth == TD_MONO );
			}
			if ( swizzled ) {
				R_StaticFree( swizzled );
			}
			type = TT_2D;
			uploadWidth = width;
			uploadHeight = height;
		}
		return;
	}

	// don't let mip mapping smear the texture into the clamped border
	if ( repeat == TR_CLAMP_TO_ZERO ) {
		preserveBorder = true;
	} else {
		preserveBorder = false;
	}

	// make sure it is a power of 2
	scaled_width = MakePowerOfTwo( width );
	scaled_height = MakePowerOfTwo( height );

	if ( scaled_width != width || scaled_height != height ) {
		common->Error( "R_CreateImage: not a power of 2 image" );
	}

	// DUDE: the source statistics (emissive GUI fill-light tint, RT emissive extents)
	if ( !R_ImageStatsCurrent( this ) ) {
		R_ImageStatsRGBA( pic, width, height, averageColor, &glowExtents, depth != TD_BUMP, &alphaStats );
		statsTimestamp = timestamp;
	}

	// Optionally modify our width/height based on options/hardware
	GetDownsize( scaled_width, scaled_height );

	scaledBuffer = NULL;

	// generate the texture number
	qglGenTextures( 1, &texnum );

	// select proper internal format before we resample
	internalFormat = R_CoreSafeInternalFormat( SelectInternalFormat( &pic, 1, width, height, depth ) );

	// copy or resample data as appropriate for first MIP level
	if ( ( scaled_width == width ) && ( scaled_height == height ) ) {
		// we must copy even if unchanged, because the border zeroing
		// would otherwise modify const data
		scaledBuffer = (byte *)R_StaticAlloc( sizeof( unsigned ) * scaled_width * scaled_height );
		memcpy (scaledBuffer, pic, width*height*4);
	} else {
		// resample down as needed (FIXME: this doesn't seem like it resamples anymore!)
		// scaledBuffer = R_ResampleTexture( pic, width, height, width >>= 1, height >>= 1 );
		scaledBuffer = R_MipMap( pic, width, height, preserveBorder );
		width >>= 1;
		height >>= 1;
		if ( width < 1 ) {
			width = 1;
		}
		if ( height < 1 ) {
			height = 1;
		}

		while ( width > scaled_width || height > scaled_height ) {
			shrunk = R_MipMap( scaledBuffer, width, height, preserveBorder );
			R_StaticFree( scaledBuffer );
			scaledBuffer = shrunk;

			width >>= 1;
			height >>= 1;
			if ( width < 1 ) {
				width = 1;
			}
			if ( height < 1 ) {
				height = 1;
			}
		}

		// one might have shrunk down below the target size
		scaled_width = width;
		scaled_height = height;
	}

	uploadHeight = scaled_height;
	uploadWidth = scaled_width;
	type = TT_2D;

	// zero the border if desired, allowing clamped projection textures
	// even after picmip resampling or careless artists.
	if ( repeat == TR_CLAMP_TO_ZERO ) {
		byte	rgba[4];

		rgba[0] = rgba[1] = rgba[2] = 0;
		rgba[3] = 255;
		R_SetBorderTexels( (byte *)scaledBuffer, width, height, rgba );
	}
	if ( repeat == TR_CLAMP_TO_ZERO_ALPHA ) {
		byte	rgba[4];

		rgba[0] = rgba[1] = rgba[2] = 255;
		rgba[3] = 0;
		R_SetBorderTexels( (byte *)scaledBuffer, width, height, rgba );
	}

	if ( generatorFunction == NULL && ( (depth == TD_BUMP && globalImages->image_writeNormalTGA.GetBool()) || (depth != TD_BUMP && globalImages->image_writeTGA.GetBool()) ) ) {
		// Optionally write out the texture to a .tga
		char filename[MAX_IMAGE_NAME];
		ImageProgramStringToCompressedFileName( imgName, filename );
		char *ext = strrchr(filename, '.');
		if ( ext ) {
			strcpy( ext, ".tga" );
			// swap the red/alpha for the write
			/*
			if ( depth == TD_BUMP ) {
				for ( int i = 0; i < scaled_width * scaled_height * 4; i += 4 ) {
					scaledBuffer[ i ] = scaledBuffer[ i + 3 ];
					scaledBuffer[ i + 3 ] = 0;
				}
			}
			*/
			R_WriteTGA( filename, scaledBuffer, scaled_width, scaled_height, false );

			// put it back
			/*
			if ( depth == TD_BUMP ) {
				for ( int i = 0; i < scaled_width * scaled_height * 4; i += 4 ) {
					scaledBuffer[ i + 3 ] = scaledBuffer[ i ];
					scaledBuffer[ i ] = 0;
				}
			}
			*/
		}
	}

	// swap the red and alpha for rxgb support
	// do this even on tga normal maps so we only have to use
	// one fragment program
	// if the image is precompressed ( either in palletized mode or true rxgb mode )
	// then it is loaded above and the swap never happens here
	if ( depth == TD_BUMP && globalImages->image_useNormalCompression.GetInteger() != 1 ) {
		for ( int i = 0; i < scaled_width * scaled_height * 4; i += 4 ) {
			scaledBuffer[ i + 3 ] = scaledBuffer[ i ];
			scaledBuffer[ i ] = 0;
		}
	}
	// upload the main image level
	Bind();


	if ( internalFormat == GL_COLOR_INDEX8_EXT ) {
		/*
		if ( depth == TD_BUMP ) {
			for ( int i = 0; i < scaled_width * scaled_height * 4; i += 4 ) {
				scaledBuffer[ i ] = scaledBuffer[ i + 3 ];
				scaledBuffer[ i + 3 ] = 0;
			}
		}
		*/
		UploadCompressedNormalMap( scaled_width, scaled_height, scaledBuffer, 0 );
	} else {
		qglTexImage2D( GL_TEXTURE_2D, 0, internalFormat, scaled_width, scaled_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, scaledBuffer );
	}

	// create and upload the mip map levels, which we do in all cases, even if we don't think they are needed
	int		miplevel;

	miplevel = 0;
	while ( scaled_width > 1 || scaled_height > 1 ) {
		// preserve the border after mip map unless repeating
		shrunk = R_MipMap( scaledBuffer, scaled_width, scaled_height, preserveBorder );
		R_StaticFree( scaledBuffer );
		scaledBuffer = shrunk;

		scaled_width >>= 1;
		scaled_height >>= 1;
		if ( scaled_width < 1 ) {
			scaled_width = 1;
		}
		if ( scaled_height < 1 ) {
			scaled_height = 1;
		}
		miplevel++;

		// this is a visualization tool that shades each mip map
		// level with a different color so you can see the
		// rasterizer's texture level selection algorithm
		// Changing the color doesn't help with lumminance/alpha/intensity formats...
		if ( depth == TD_DIFFUSE && globalImages->image_colorMipLevels.GetBool() ) {
			R_BlendOverTexture( (byte *)scaledBuffer, scaled_width * scaled_height, mipBlendColors[miplevel] );
		}

		// upload the mip map
		if ( internalFormat == GL_COLOR_INDEX8_EXT ) {
			UploadCompressedNormalMap( scaled_width, scaled_height, scaledBuffer, miplevel );
		} else {
			qglTexImage2D( GL_TEXTURE_2D, miplevel, internalFormat, scaled_width, scaled_height,
				0, GL_RGBA, GL_UNSIGNED_BYTE, scaledBuffer );
		}
	}

	if ( scaledBuffer != 0 ) {
		R_StaticFree( scaledBuffer );
	}

	SetImageFilterAndRepeat();

	// see if we messed anything up
	GL_CheckErrors();
}


/*
==================
Generate3DImage
==================
*/
void idImage::Generate3DImage( const byte *pic, int width, int height, int picDepth,
					   textureFilter_t filterParm, bool allowDownSizeParm,
					   textureRepeat_t repeatParm, textureDepth_t minDepthParm ) {
	int			scaled_width, scaled_height, scaled_depth;

	PurgeImage();

	filter = filterParm;
	allowDownSize = allowDownSizeParm;
	repeat = repeatParm;
	depth = minDepthParm;

	// if we don't have a rendering context, just return after we
	// have filled in the parms.  We must have the values set, or
	// an image match from a shader before OpenGL starts would miss
	// the generated texture
	// DUDE Phase 4 M1: also inert under the Vulkan backend (no qgl until M2)
	if ( !glConfig.isInitialized || qglGenTextures == NULL ) {
		return;
	}

	// make sure it is a power of 2
	scaled_width = MakePowerOfTwo( width );
	scaled_height = MakePowerOfTwo( height );
	scaled_depth = MakePowerOfTwo( picDepth );
	if ( scaled_width != width || scaled_height != height || scaled_depth != picDepth ) {
		common->Error( "R_Create3DImage: not a power of 2 image" );
	}

	// FIXME: allow picmip here

	// generate the texture number
	qglGenTextures( 1, &texnum );

	// select proper internal format before we resample
	// this function doesn't need to know it is 3D, so just make it very "tall"
	internalFormat = R_CoreSafeInternalFormat( SelectInternalFormat( &pic, 1, width, height * picDepth, minDepthParm ) );

	uploadHeight = scaled_height;
	uploadWidth = scaled_width;
	uploadDepth = scaled_depth;


	type = TT_3D;

	// upload the main image level
	Bind();

	qglTexImage3D(GL_TEXTURE_3D, 0, internalFormat, scaled_width, scaled_height, scaled_depth,
		0, GL_RGBA, GL_UNSIGNED_BYTE, pic );

	// create and upload the mip map levels
	int		miplevel;
	byte	*scaledBuffer, *shrunk;

	scaledBuffer = (byte *)R_StaticAlloc( scaled_width * scaled_height * scaled_depth * 4 );
	memcpy( scaledBuffer, pic, scaled_width * scaled_height * scaled_depth * 4 );
	miplevel = 0;
	while ( scaled_width > 1 || scaled_height > 1 || scaled_depth > 1 ) {
		// preserve the border after mip map unless repeating
		shrunk = R_MipMap3D( scaledBuffer, scaled_width, scaled_height, scaled_depth,
			(bool)(repeat != TR_REPEAT) );
		R_StaticFree( scaledBuffer );
		scaledBuffer = shrunk;

		scaled_width >>= 1;
		scaled_height >>= 1;
		scaled_depth >>= 1;
		if ( scaled_width < 1 ) {
			scaled_width = 1;
		}
		if ( scaled_height < 1 ) {
			scaled_height = 1;
		}
		if ( scaled_depth < 1 ) {
			scaled_depth = 1;
		}
		miplevel++;

		// upload the mip map
		qglTexImage3D(GL_TEXTURE_3D, miplevel, internalFormat, scaled_width, scaled_height, scaled_depth,
			0, GL_RGBA, GL_UNSIGNED_BYTE, scaledBuffer );
	}
	R_StaticFree( scaledBuffer );

	// set the minimize / maximize filtering
	switch( filter ) {
	case TF_DEFAULT:
		qglTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, globalImages->textureMinFilter );
		qglTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, globalImages->textureMaxFilter );
		break;
	case TF_LINEAR:
		qglTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
		break;
	case TF_NEAREST:
		qglTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
		qglTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
		break;
	default:
		common->FatalError( "R_CreateImage: bad texture filter" );
	}

	// set the wrap/clamp modes
	switch( repeat ) {
	case TR_REPEAT:
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_REPEAT );
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_REPEAT );
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_REPEAT );
		break;
	case TR_CLAMP_TO_BORDER:
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER );
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER );
		break;
	case TR_CLAMP_TO_ZERO:
	case TR_CLAMP_TO_ZERO_ALPHA:
	case TR_CLAMP:
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		qglTexParameterf( GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE );
		break;
	default:
		common->FatalError( "R_CreateImage: bad texture repeat" );
	}

	// see if we messed anything up
	GL_CheckErrors();
}


/*
====================
GenerateCubeImage

Non-square cube sides are not allowed
====================
*/
void idImage::GenerateCubeImage( const byte *pic[6], int size,
					   textureFilter_t filterParm, bool allowDownSizeParm,
					   textureDepth_t depthParm ) {
	int			scaled_width, scaled_height;
	int			width, height;
	int			i;

	PurgeImage();

	filter = filterParm;
	allowDownSize = allowDownSizeParm;
	depth = depthParm;

	type = TT_CUBIC;

	// if we don't have a rendering context, just return after we
	// have filled in the parms.  We must have the values set, or
	// an image match from a shader before OpenGL starts would miss
	// the generated texture
	if ( !glConfig.isInitialized ) {
		return;
	}

	// DUDE Phase 4 M4: under the Vulkan backend (no qgl) the six faces upload
	// through the RHI — RGBA8 + CPU mip chain, clamp-to-edge sampler.
	if ( qglGenTextures == NULL ) {
		if ( glConfig.rhiBackend ) {
			if ( rhiHandle ) {
				rhi::GetRHI()->DestroyImage( rhiHandle );
				rhiHandle = 0;
			}
			// all six faces' alpha 0 samples as 1 on GL, which decides over the six (R_VulkanAlphaReadsOne)
			const int texels = size * size;
			bool alphaReadsOne = true;
			for ( int f = 0; f < 6 && alphaReadsOne; f++ ) {
				alphaReadsOne = R_VulkanAlphaReadsOne( pic[f], texels );
			}
			byte *opaque[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
			const byte *faces[6];
			for ( int f = 0; f < 6; f++ ) {
				faces[f] = pic[f];
				if ( alphaReadsOne ) {
					opaque[f] = (byte *)R_StaticAlloc( texels * 4 );
					memcpy( opaque[f], pic[f], texels * 4 );
					R_SetAlphaOpaque( opaque[f], texels );
					faces[f] = opaque[f];
				}
			}
			rhiHandle = rhi::GetRHI()->CreateTextureCube( size, (const void * const *)faces,
				(int)filter, true );
			for ( int f = 0; f < 6; f++ ) {
				if ( opaque[f] ) {
					R_StaticFree( opaque[f] );
				}
			}
			uploadWidth = size;
			uploadHeight = size;
		}
		return;
	}

	if ( ! glConfig.cubeMapAvailable ) {
		return;
	}

	width = height = size;

	// generate the texture number
	qglGenTextures( 1, &texnum );

	// select proper internal format before we resample
	internalFormat = R_CoreSafeInternalFormat( SelectInternalFormat( pic, 6, width, height, depth ) );

	// don't bother with downsample for now
	scaled_width = width;
	scaled_height = height;

	uploadHeight = scaled_height;
	uploadWidth = scaled_width;

	Bind();

	// no other clamp mode makes sense
	qglTexParameteri(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	qglTexParameteri(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	// set the minimize / maximize filtering
	switch( filter ) {
	case TF_DEFAULT:
		qglTexParameterf(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_MIN_FILTER, globalImages->textureMinFilter );
		qglTexParameterf(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_MAG_FILTER, globalImages->textureMaxFilter );
		break;
	case TF_LINEAR:
		qglTexParameterf(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameterf(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
		break;
	case TF_NEAREST:
		qglTexParameterf(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
		qglTexParameterf(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
		break;
	default:
		common->FatalError( "R_CreateImage: bad texture filter" );
	}

	// upload the base level
	// FIXME: support GL_COLOR_INDEX8_EXT?
	for ( i = 0 ; i < 6 ; i++ ) {
		qglTexImage2D( GL_TEXTURE_CUBE_MAP_POSITIVE_X_EXT+i, 0, internalFormat, scaled_width, scaled_height, 0,
			GL_RGBA, GL_UNSIGNED_BYTE, pic[i] );
	}


	// create and upload the mip map levels
	int		miplevel;
	byte	*shrunk[6];

	for ( i = 0 ; i < 6 ; i++ ) {
		shrunk[i] = R_MipMap( pic[i], scaled_width, scaled_height, false );
	}

	miplevel = 1;
	while ( scaled_width > 1 ) {
		for ( i = 0 ; i < 6 ; i++ ) {
			byte	*shrunken;

			qglTexImage2D( GL_TEXTURE_CUBE_MAP_POSITIVE_X_EXT+i, miplevel, internalFormat,
				scaled_width / 2, scaled_height / 2, 0,
				GL_RGBA, GL_UNSIGNED_BYTE, shrunk[i] );

			if ( scaled_width > 2 ) {
				shrunken = R_MipMap( shrunk[i], scaled_width/2, scaled_height/2, false );
			} else {
				shrunken = NULL;
			}

			R_StaticFree( shrunk[i] );
			shrunk[i] = shrunken;
		}

		scaled_width >>= 1;
		scaled_height >>= 1;
		miplevel++;
	}

	// see if we messed anything up
	GL_CheckErrors();
}


/*
================
ImageProgramStringToFileCompressedFileName
================
*/
void idImage::ImageProgramStringToCompressedFileName( const char *imageProg, char *fileName ) const {
	const char	*s;
	char	*f;

	strcpy( fileName, "dds/" );
	f = fileName + strlen( fileName );

	int depth = 0;

	// convert all illegal characters to underscores
	// this could conceivably produce a duplicated mapping, but we aren't going to worry about it
	for ( s = imageProg ; *s ; s++ ) {
		if ( *s == '/' || *s == '\\' || *s == '(') {
			if ( depth < 4 ) {
				*f = '/';
				depth ++;
			} else {
				*f = ' ';
			}
			f++;
		} else if ( *s == '<' || *s == '>' || *s == ':' || *s == '|' || *s == '"' || *s == '.' ) {
			*f = '_';
			f++;
		} else if ( *s == ' ' && *(f-1) == '/' ) {	// ignore a space right after a slash
		} else if ( *s == ')' || *s == ',' ) {		// always ignore these
		} else {
			*f = *s;
			f++;
		}
	}
	*f++ = 0;
	strcat( fileName, ".dds" );
}

/*
==================
NumLevelsForImageSize
==================
*/
int	idImage::NumLevelsForImageSize( int width, int height ) const {
	int	numLevels = 1;

	while ( width > 1 || height > 1 ) {
		numLevels++;
		width >>= 1;
		height >>= 1;
	}

	return numLevels;
}

/*
================
WritePrecompressedImage

When we are happy with our source data, we can write out precompressed
versions of everything to speed future load times.
================
*/
void idImage::WritePrecompressedImage() {

	// Always write the precompressed image if we're making a build
	if ( !com_makingBuild.GetBool() ) {
		if ( !globalImages->image_writePrecompressedTextures.GetBool() || !globalImages->image_usePrecompressedTextures.GetBool() ) {
			return;
		}
	}

	if ( !glConfig.isInitialized ) {
		return;
	}
	if ( qglGenTextures == NULL ) {
		return;		// DUDE: reads the texture back through qgl; nothing to read on Vulkan
	}

	char filename[MAX_IMAGE_NAME];
	ImageProgramStringToCompressedFileName( imgName, filename );



	int numLevels = NumLevelsForImageSize( uploadWidth, uploadHeight );
	if ( numLevels > MAX_TEXTURE_LEVELS ) {
		common->Warning( "R_WritePrecompressedImage: level > MAX_TEXTURE_LEVELS for image %s", filename );
		return;
	}

	// glGetTexImage only supports a small subset of all the available internal formats
	// We have to use BGRA because DDS is a windows based format
	int altInternalFormat = 0;
	int bitSize = 0;
	switch ( internalFormat ) {
		case GL_COLOR_INDEX8_EXT:
		case GL_COLOR_INDEX:
			// this will not work with dds viewers but we need it in this format to save disk
			// load speed ( i.e. size )
			altInternalFormat = GL_COLOR_INDEX;
			bitSize = 24;
		break;
		case 1:
		case GL_INTENSITY8:
		case GL_LUMINANCE8:
		case 3:
		case GL_RGB8:
			altInternalFormat = GL_BGR_EXT;
			bitSize = 24;
		break;
		case GL_LUMINANCE8_ALPHA8:
		case 4:
		case GL_RGBA8:
			altInternalFormat = GL_BGRA_EXT;
			bitSize = 32;
		break;
		case GL_ALPHA8:
			altInternalFormat = GL_ALPHA;
			bitSize = 8;
		break;
		default:
			if ( FormatIsDXT( internalFormat ) ) {
				altInternalFormat = internalFormat;
			} else {
				common->Warning("Unknown or unsupported format for %s", filename);
				return;
			}
	}

	if ( globalImages->image_useOffLineCompression.GetBool() && FormatIsDXT( altInternalFormat ) ) {
		idStr outFile = fileSystem->RelativePathToOSPath( filename, "fs_basepath" );
		idStr inFile = outFile;
		inFile.StripFileExtension();
		inFile.SetFileExtension( "tga" );
		idStr format;
		if ( depth == TD_BUMP ) {
			format = "RXGB +red 0.0 +green 0.5 +blue 0.5";
		} else {
			switch ( altInternalFormat ) {
				case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
					format = "DXT1";
					break;
				case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
					format = "DXT1 -alpha_threshold";
					break;
				case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
					format = "DXT3";
					break;
				case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
					format = "DXT5";
					break;
			}
		}
		globalImages->AddDDSCommand( va( "z:/d3xp/compressonator/thecompressonator -convert \"%s\" \"%s\" %s -mipmaps\n", inFile.c_str(), outFile.c_str(), format.c_str() ) );
		return;
	}


	ddsFileHeader_t header;
	memset( &header, 0, sizeof(header) );
	header.dwSize = sizeof(header);
	header.dwFlags = DDSF_CAPS | DDSF_PIXELFORMAT | DDSF_WIDTH | DDSF_HEIGHT;
	header.dwHeight = uploadHeight;
	header.dwWidth = uploadWidth;

	if ( FormatIsDXT( altInternalFormat ) ) {
		// size (in bytes) of the compressed base image
		header.dwFlags |= DDSF_LINEARSIZE;
		header.dwPitchOrLinearSize = ( ( uploadWidth + 3 ) / 4 ) * ( ( uploadHeight + 3 ) / 4 )*
			(altInternalFormat <= GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ? 8 : 16);
	}
	else {
		// 4 Byte aligned line width (from nv_dds)
		header.dwFlags |= DDSF_PITCH;
		header.dwPitchOrLinearSize = ( ( uploadWidth * bitSize + 31 ) & -32 ) >> 3;
	}

	header.dwCaps1 = DDSF_TEXTURE;

	if ( numLevels > 1 ) {
		header.dwMipMapCount = numLevels;
		header.dwFlags |= DDSF_MIPMAPCOUNT;
		header.dwCaps1 |= DDSF_MIPMAP | DDSF_COMPLEX;
	}

	header.ddspf.dwSize = sizeof(header.ddspf);
	if ( FormatIsDXT( altInternalFormat ) ) {
		header.ddspf.dwFlags = DDSF_FOURCC;
		switch ( altInternalFormat ) {
		case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
			header.ddspf.dwFourCC = DDS_MAKEFOURCC('D','X','T','1');
			break;
		case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
			header.ddspf.dwFlags |= DDSF_ALPHAPIXELS;
			header.ddspf.dwFourCC = DDS_MAKEFOURCC('D','X','T','1');
			break;
		case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
			header.ddspf.dwFourCC = DDS_MAKEFOURCC('D','X','T','3');
			break;
		case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
			header.ddspf.dwFourCC = DDS_MAKEFOURCC('D','X','T','5');
			break;
		case GL_COMPRESSED_RGBA_BPTC_UNORM:
			header.ddspf.dwFourCC = DDS_MAKEFOURCC('B','C','7','0');
			break;
		}
	} else {
		header.ddspf.dwFlags = ( internalFormat == GL_COLOR_INDEX8_EXT ) ? DDSF_RGB | DDSF_ID_INDEXCOLOR : DDSF_RGB;
		header.ddspf.dwRGBBitCount = bitSize;
		switch ( altInternalFormat ) {
		case GL_BGRA_EXT:
		case GL_LUMINANCE_ALPHA:
			header.ddspf.dwFlags |= DDSF_ALPHAPIXELS;
			header.ddspf.dwABitMask = 0xFF000000;
			// Fall through
		case GL_BGR_EXT:
		case GL_LUMINANCE:
		case GL_COLOR_INDEX:
			header.ddspf.dwRBitMask = 0x00FF0000;
			header.ddspf.dwGBitMask = 0x0000FF00;
			header.ddspf.dwBBitMask = 0x000000FF;
			break;
		case GL_ALPHA:
			header.ddspf.dwFlags = DDSF_ALPHAPIXELS;
			header.ddspf.dwABitMask = 0xFF000000;
			break;
		default:
			common->Warning( "Unknown or unsupported format for %s", filename );
			return;
		}
	}

	idFile *f = fileSystem->OpenFileWrite( filename );
	if ( f == NULL ) {
		common->Warning( "Could not open %s trying to write precompressed image", filename );
		return;
	}
	common->Printf( "Writing precompressed image: %s\n", filename );

	f->Write( "DDS ", 4 );
	f->Write( &header, sizeof(header) );

	// bind to the image so we can read back the contents
	Bind();

	qglPixelStorei( GL_PACK_ALIGNMENT, 1 );	// otherwise small rows get padded to 32 bits

	int uw = uploadWidth;
	int uh = uploadHeight;

	// Will be allocated first time through the loop
	byte *data = NULL;

	for ( int level = 0 ; level < numLevels ; level++ ) {

		int size = 0;
		if ( FormatIsDXT( altInternalFormat ) ) {
			size = ( ( uw + 3 ) / 4 ) * ( ( uh + 3 ) / 4 ) *
				(altInternalFormat <= GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ? 8 : 16);
		} else {
			size = uw * uh * (bitSize / 8);
		}

		if (data == NULL) {
			data = (byte *)R_StaticAlloc( size );
		}

		if ( FormatIsDXT( altInternalFormat ) ) {
			qglGetCompressedTexImageARB( GL_TEXTURE_2D, level, data );
		} else {
			qglGetTexImage( GL_TEXTURE_2D, level, altInternalFormat, GL_UNSIGNED_BYTE, data );
		}

		f->Write( data, size );

		uw /= 2;
		uh /= 2;
		if (uw < 1) {
			uw = 1;
		}
		if (uh < 1) {
			uh = 1;
		}
	}

	if (data != NULL) {
		R_StaticFree( data );
	}

	fileSystem->CloseFile( f );
}

/*
================
ShouldImageBePartialCached

Returns true if there is a precompressed image, and it is large enough
to be worth caching
================
*/
bool idImage::ShouldImageBePartialCached() {
	if ( !glConfig.textureCompressionAvailable ) {
		return false;
	}

	if ( !globalImages->image_useCache.GetBool() ) {
		return false;
	}

	// the allowDownSize flag does double-duty as don't-partial-load
	if ( !allowDownSize ) {
		return false;
	}

	if ( globalImages->image_cacheMinK.GetInteger() <= 0 ) {
		return false;
	}

	// if we are doing a copyFiles, make sure the original images are referenced
	if ( fileSystem->PerformingCopyFiles() ) {
		return false;
	}

	char	filename[MAX_IMAGE_NAME];
	ImageProgramStringToCompressedFileName( imgName, filename );

	// get the file timestamp
	fileSystem->ReadFile( filename, NULL, &timestamp );

	if ( timestamp == FILE_NOT_FOUND_TIMESTAMP ) {
		return false;
	}

	// open it and get the file size
	idFile *f;

	f = fileSystem->OpenFileRead( filename );
	if ( !f ) {
		return false;
	}

	int	len = f->Length();
	fileSystem->CloseFile( f );

	if ( len <= globalImages->image_cacheMinK.GetInteger() * 1024 ) {
		return false;
	}

	// we do want to do a partial load
	return true;
}

/*
================
CheckPrecompressedImage

If fullLoad is false, only the small mip levels of the image will be loaded
================
*/
bool idImage::ReadPrecompressedImage( byte **dataOut, int *lenOut ) {
	*dataOut = NULL;
	*lenOut = 0;

	if ( !glConfig.isInitialized || !glConfig.textureCompressionAvailable ) {
		return false;
	}

#if 1 // ( _D3XP had disabled ) - Allow grabbing of DDS's from original Doom pak files
	// if we are doing a copyFiles, make sure the original images are referenced
	if ( fileSystem->PerformingCopyFiles() ) {
		return false;
	}
#endif

	if ( depth == TD_BUMP && globalImages->image_useNormalCompression.GetInteger() != 2 ) {
		return false;
	}

	// god i love last minute hacks :-)
	if ( com_machineSpec.GetInteger() >= 1 && imgName.Icmpn( "lights/", 7 ) == 0 ) {
		return false;
	}

	char filename[MAX_IMAGE_NAME];
	ImageProgramStringToCompressedFileName( imgName, filename );

	// get the file timestamp
	ID_TIME_T precompTimestamp;
	fileSystem->ReadFile( filename, NULL, &precompTimestamp );


	if ( precompTimestamp == FILE_NOT_FOUND_TIMESTAMP ) {
		return false;
	}

	if ( !generatorFunction && timestamp != FILE_NOT_FOUND_TIMESTAMP ) {
		if ( precompTimestamp < timestamp ) {
			// The image has changed after being precompressed
			return false;
		}
	}

	timestamp = precompTimestamp;

	// open it and just read the header
	idFile *f;

	f = fileSystem->OpenFileRead( filename );
	if ( !f ) {
		return false;
	}

	int	len = f->Length();
	if ( len < sizeof( ddsFileHeader_t ) + 4 ) { // +4 for the magic 'DDS ' fourcc at the beginning
		fileSystem->CloseFile( f );
		return false;
	}

#if 0 // DG: no idea what this was exactly meant to achieve, but it's definitely a bad idea:
	//     we might try to load the lower mipmap levels of the image, but we'd still have
	//     to load the whole .dds file first.
	//     What's even weirder: idImage::ShouldImageBePartiallyCached() returns false
	//     if the file size is LESS THAN image_cacheMinK * 1024...
	if ( !fullLoad && len > globalImages->image_cacheMinK.GetInteger() * 1024 ) {
		len = globalImages->image_cacheMinK.GetInteger() * 1024;
	}
#endif

	byte *data = (byte *)R_StaticAlloc( len );

	f->Read( data, len );

	fileSystem->CloseFile( f );

	unsigned int magic = LittleInt( *(unsigned int *)data );
	ddsFileHeader_t	*_header = (ddsFileHeader_t *)(data + 4);
	int ddspf_dwFlags = LittleInt( _header->ddspf.dwFlags );
	unsigned int ddspf_dwFourCC = LittleInt( _header->ddspf.dwFourCC );

	if ( magic != DDS_MAKEFOURCC('D', 'D', 'S', ' ')) {
		common->Printf( "CheckPrecompressedImage( %s ): magic != 'DDS '\n", imgName.c_str() );
		R_StaticFree( data );
		return false;
	}

	// if we don't support color index textures, we must load the full image
	// should we just expand the 256 color image to 32 bit for upload?
	if ( (ddspf_dwFlags & DDSF_ID_INDEXCOLOR) && !glConfig.sharedTexturePaletteAvailable ) {
		R_StaticFree( data );
		return false;
	}

	// DG: same if this is a BC7 (BPTC) texture but the GPU doesn't support that
	//     or if it uses the additional DX10 header and is *not* a BC7 texture
	bool isBC7 = false;
	if ( ddspf_dwFourCC == DDS_MAKEFOURCC( 'D', 'X', '1', '0' ) ) {
		ddsDXT10addHeader_t *dx10Header = (ddsDXT10addHeader_t *)( data + 4 + sizeof(ddsFileHeader_t) );
		unsigned int dxgiFormat = LittleInt( dx10Header->dxgiFormat );
		if ( dxgiFormat == 98 ) {
			isBC7 = true;
		} else {
			common->Warning( "Image file '%s' has unsupported dxgiFormat %d - DUDE only supports DXGI_FORMAT_BC7_UNORM (98)!",
			                 filename, dxgiFormat);
			R_StaticFree( data );
			return false;
		}
	} else if ( ddspf_dwFourCC == DDS_MAKEFOURCC( 'B', 'C', '7', '0' )
	           || ddspf_dwFourCC == DDS_MAKEFOURCC( 'B', 'C', '7', 'L' ) )
	{
		isBC7 = true;
	}
	if ( isBC7 && !glConfig.bptcTextureCompressionAvailable ) {
		R_StaticFree( data );
		return false;
	}
	// DUDE Vulkan: the backend uploads DXT1/3/5, RXGB and BC7 blocks as they are
	// (UploadPrecompressedImageRhi); any other .dds (uncompressed, index colour) is left
	// alone and the source decodes instead
	if ( qglGenTextures == NULL && glConfig.rhiBackend ) {
		const bool blockFormat = ( ddspf_dwFlags & DDSF_FOURCC ) && !( ddspf_dwFlags & DDSF_ID_INDEXCOLOR )
			&& ( isBC7
			     || ddspf_dwFourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '1' )
			     || ddspf_dwFourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '3' )
			     || ddspf_dwFourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '5' )
			     || ddspf_dwFourCC == DDS_MAKEFOURCC( 'R', 'X', 'G', 'B' ) );
		if ( !blockFormat ) {
			R_StaticFree( data );
			return false;
		}
	}
	if ( glConfig.bptcTextureCompressionAvailable
	    && globalImages->image_usePrecompressedTextures.GetInteger() == 2 )
	{
		// only high quality compressed textures, i.e. BC7 (BPTC), are welcome
		// or uncompressed ones (that have no FOURCC flag set)
		if ( !isBC7 && (ddspf_dwFlags & DDSF_FOURCC) != 0 ) {
			R_StaticFree( data );
			return false;
		}
	}

	*dataOut = data;
	*lenOut = len;
	return true;
}

/*
================
idImage::CheckPrecompressedImage

Load a precompressed .dds if one exists and is usable: read + validate it, then upload
all its levels. DUDE: the read/validate half lives in ReadPrecompressedImage so the
parallel loader (r_parallelImageLoad) can do the CPU-heavy read+inflate on a worker
thread and leave only the GL upload here on the main thread.
================
*/
bool idImage::CheckPrecompressedImage( bool fullLoad ) {
	byte *	data = NULL;
	int		len = 0;
	if ( !ReadPrecompressedImage( &data, &len ) ) {
		return false;
	}
	// upload all the levels
	UploadPrecompressedImage( data, len );
	R_StaticFree( data );
	return true;
}

/*
===================
UploadPrecompressedImage

This can be called by the front end during nromal loading,
or by the backend after a background read of the file
has completed
===================
*/
/*
===============
R_DdsEmissiveStats

DUDE: the mean colour and glow extents a decoded source would have given (averageColor /
glowExtents, the emissive GUI fill-light tint and the RT emissive table's clip rectangle),
taken from the first mip of a DXT1/3/5/RXGB .dds that is 256 texels or smaller - the
rectangle is a texel-threshold bound, which a quarter-size mip places within one texel of
st. false (stats untouched) for a BC7 file, which has no CPU decoder here.
===============
*/
static bool R_DdsEmissiveStats( const byte *data, int len, float averageColor[3], imageEmissiveExtents_t *ext, imageAlphaStats_t *alpha ) {
	if ( len < (int)sizeof( ddsFileHeader_t ) + 4 ) {
		return false;
	}
	const ddsFileHeader_t *header = (const ddsFileHeader_t *)( data + 4 );
	const unsigned int pfFlags = LittleInt( header->ddspf.dwFlags );
	const unsigned int fourCC = LittleInt( header->ddspf.dwFourCC );
	if ( !( pfFlags & DDSF_FOURCC ) ) {
		return false;
	}
	int blockBytes;
	if ( fourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '1' ) ) {
		blockBytes = 8;
	} else if ( fourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '3' ) || fourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '5' )
	            || fourCC == DDS_MAKEFOURCC( 'R', 'X', 'G', 'B' ) ) {
		blockBytes = 16;
	} else {
		return false;
	}
	const int numMipmaps = ( LittleInt( header->dwFlags ) & DDSF_MIPMAPCOUNT ) ? LittleInt( header->dwMipMapCount ) : 1;
	int w = LittleInt( header->dwWidth ), h = LittleInt( header->dwHeight );
	const byte *level = data + sizeof( ddsFileHeader_t ) + 4;
	const byte *end = data + len;
	for ( int i = 0; i < numMipmaps; i++ ) {
		const int size = ( ( w + 3 ) / 4 ) * ( ( h + 3 ) / 4 ) * blockBytes;
		if ( level + size > end || w < 1 || h < 1 ) {
			return false;
		}
		if ( ( w <= 256 && h <= 256 ) || i == numMipmaps - 1 ) {
			byte *rgba = (byte *)R_StaticAlloc( w * h * 4 );
			const bool ok = R_DecodeDDSLevelRGBA( level, w, h, fourCC, rgba );
			if ( ok ) {
				R_ImageStatsRGBA( rgba, w, h, averageColor, ext, true, alpha );
			}
			R_StaticFree( rgba );
			return ok;
		}
		level += size;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	return false;
}

/*
===============
idImage::UploadPrecompressedImageRhi

DUDE: the Vulkan half of UploadPrecompressedImage. The .dds blocks go to the RHI as they
are (CreateTexture2DCompressed, BC1/2/3/7); ReadPrecompressedImage already rejected every
other format on this backend. Mirrors the GL upload's decisions: the downsize skips the
top levels, a single level turns mipmapping off, a truncated chain uploads what is there.
===============
*/
void idImage::UploadPrecompressedImageRhi( const byte *data, int len, bool sampleStats ) {
	const ddsFileHeader_t *header = (const ddsFileHeader_t *)( data + 4 );
	const unsigned int pfFlags = LittleInt( header->ddspf.dwFlags );
	const unsigned int fourCC = LittleInt( header->ddspf.dwFourCC );
	const int width = LittleInt( header->dwWidth );
	const int height = LittleInt( header->dwHeight );
	const int numMipmaps = ( LittleInt( header->dwFlags ) & DDSF_MIPMAPCOUNT ) ? LittleInt( header->dwMipMapCount ) : 1;
	size_t additionalHeaderOffset = 0;
	rhi::RHI::CompressedFormat format;
	int blockBytes;

	if ( fourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '1' ) ) {
		const bool alpha = ( pfFlags & DDSF_ALPHAPIXELS ) != 0;
		format = alpha ? rhi::RHI::CF_BC1_RGBA : rhi::RHI::CF_BC1_RGB;
		internalFormat = alpha ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT : GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
		blockBytes = 8;
	} else if ( fourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '3' ) ) {
		format = rhi::RHI::CF_BC2;
		internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
		blockBytes = 16;
	} else if ( fourCC == DDS_MAKEFOURCC( 'D', 'X', 'T', '5' ) || fourCC == DDS_MAKEFOURCC( 'R', 'X', 'G', 'B' ) ) {
		format = rhi::RHI::CF_BC3;
		internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
		blockBytes = 16;
	} else if ( fourCC == DDS_MAKEFOURCC( 'B', 'C', '7', '0' ) || fourCC == DDS_MAKEFOURCC( 'B', 'C', '7', 'L' )
	            || fourCC == DDS_MAKEFOURCC( 'D', 'X', '1', '0' ) ) {
		// a DX10 header is BC7 UNORM here: CheckPrecompressedImage accepts nothing else under it
		format = rhi::RHI::CF_BC7;
		internalFormat = GL_COMPRESSED_RGBA_BPTC_UNORM;
		blockBytes = 16;
		if ( fourCC == DDS_MAKEFOURCC( 'D', 'X', '1', '0' ) ) {
			additionalHeaderOffset = 20;
		}
	} else {
		common->Warning( "UploadPrecompressedImageRhi( %s ): unsupported .dds format", imgName.c_str() );
		MakeDefault();
		return;
	}

	// the downsize skips the top levels, as the GL upload does
	uploadWidth = width;
	uploadHeight = height;
	GetDownsize( uploadWidth, uploadHeight );

	static const int MAX_LEVELS = 16;		// 32768 texels
	rhi::RHI::CompressedMip levels[MAX_LEVELS];
	int numLevels = 0;
	const byte *imagedata = data + sizeof( ddsFileHeader_t ) + 4 + additionalHeaderOffset;
	const byte *end = data + len;
	int uw = width, uh = height;
	for ( int i = 0; i < numMipmaps && numLevels < MAX_LEVELS; i++ ) {
		const int size = ( ( uw + 3 ) / 4 ) * ( ( uh + 3 ) / 4 ) * blockBytes;
		if ( imagedata + size > end ) {
			break;		// truncated: upload what is there
		}
		if ( uw <= uploadWidth && uh <= uploadHeight ) {
			levels[numLevels].data = imagedata;
			levels[numLevels].w = uw;
			levels[numLevels].h = uh;
			levels[numLevels].bytes = size;
			numLevels++;
		}
		imagedata += size;
		uw = uw > 1 ? uw >> 1 : 1;
		uh = uh > 1 ? uh >> 1 : 1;
	}
	if ( numLevels == 0 ) {
		common->Warning( "UploadPrecompressedImageRhi( %s ): no usable mip level", imgName.c_str() );
		MakeDefault();
		return;
	}
	if ( numLevels == 1 && filter == TF_DEFAULT ) {
		filter = TF_LINEAR;		// one level: no mipmapping, as the GL upload decides
	}

	if ( rhiHandle ) {
		rhi::GetRHI()->DestroyImage( rhiHandle );
		rhiHandle = 0;
	}
	rhiHandle = rhi::GetRHI()->CreateTexture2DCompressed( levels[0].w, levels[0].h, format, levels, numLevels, (int)filter, (int)repeat );
	if ( rhiHandle == 0 ) {
		common->Warning( "UploadPrecompressedImageRhi( %s ): the backend refused the upload", imgName.c_str() );
		MakeDefault();
		return;
	}
	type = TT_2D;
	uploadWidth = levels[0].w;
	uploadHeight = levels[0].h;
	precompressedFile = true;

	// the stats the decoded source would have given (see R_DdsEmissiveStats); a normal map has
	// no use for them, and the parallel load sampled them on the worker already (sampleStats false)
	if ( sampleStats && depth != TD_BUMP && !R_ImageStatsCurrent( this ) ) {
		R_DdsEmissiveStats( data, len, averageColor, &glowExtents, &alphaStats );
		statsTimestamp = timestamp;
	}
}

void idImage::UploadPrecompressedImage( byte *data, int len, bool sampleStats ) {
	// DUDE: the Vulkan backend has no qgl; its RHI takes the blocks as they are
	if ( qglGenTextures == NULL && glConfig.rhiBackend ) {
		UploadPrecompressedImageRhi( data, len, sampleStats );
		return;
	}

	ddsFileHeader_t	*header = (ddsFileHeader_t *)(data + 4);

	// ( not byte swapping dwReserved1 dwReserved2 )
	header->dwSize = LittleInt( header->dwSize );
	header->dwFlags = LittleInt( header->dwFlags );
	header->dwHeight = LittleInt( header->dwHeight );
	header->dwWidth = LittleInt( header->dwWidth );
	header->dwPitchOrLinearSize = LittleInt( header->dwPitchOrLinearSize );
	header->dwDepth = LittleInt( header->dwDepth );
	header->dwMipMapCount = LittleInt( header->dwMipMapCount );
	header->dwCaps1 = LittleInt( header->dwCaps1 );
	header->dwCaps2 = LittleInt( header->dwCaps2 );

	header->ddspf.dwSize = LittleInt( header->ddspf.dwSize );
	header->ddspf.dwFlags = LittleInt( header->ddspf.dwFlags );
	header->ddspf.dwFourCC = LittleInt( header->ddspf.dwFourCC );
	header->ddspf.dwRGBBitCount = LittleInt( header->ddspf.dwRGBBitCount );
	header->ddspf.dwRBitMask = LittleInt( header->ddspf.dwRBitMask );
	header->ddspf.dwGBitMask = LittleInt( header->ddspf.dwGBitMask );
	header->ddspf.dwBBitMask = LittleInt( header->ddspf.dwBBitMask );
	header->ddspf.dwABitMask = LittleInt( header->ddspf.dwABitMask );

	// generate the texture number
	qglGenTextures( 1, &texnum );

	int externalFormat = 0;

	precompressedFile = true;

	uploadWidth = header->dwWidth;
	uploadHeight = header->dwHeight;
	size_t additionalHeaderOffset = 0; // used if the DDS has a DDS_HEADER_DXT10
	if ( header->ddspf.dwFlags & DDSF_FOURCC ) {
		switch ( header->ddspf.dwFourCC ) {
		case DDS_MAKEFOURCC( 'D', 'X', 'T', '1' ):
			if ( header->ddspf.dwFlags & DDSF_ALPHAPIXELS ) {
				internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
			} else {
				internalFormat = GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
			}
			break;
		case DDS_MAKEFOURCC( 'D', 'X', 'T', '3' ):
			internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
			break;
		case DDS_MAKEFOURCC( 'D', 'X', 'T', '5' ):
			internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
			break;
		case DDS_MAKEFOURCC( 'R', 'X', 'G', 'B' ):
			internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
			break;
		case DDS_MAKEFOURCC( 'B', 'C', '7', '0' ): // BC7 aka BPTC - inofficial FourCCs
		case DDS_MAKEFOURCC( 'B', 'C', '7', 'L' ):
			internalFormat = GL_COMPRESSED_RGBA_BPTC_UNORM;
			break;
		case DDS_MAKEFOURCC( 'D', 'X', '1', '0' ): // BC7 aka BPTC - the official dxgi way
			additionalHeaderOffset = 20;
			// Note: this is a bit hacky, but in CheckPrecompressedImage() we made sure
			//       that only BC7 UNORM is accepted if the FourCC is 'DX10'
			internalFormat = GL_COMPRESSED_RGBA_BPTC_UNORM;
			break;
		default:
			common->Warning( "Invalid compressed internal format\n" );
			return;
		}
	} else if ( ( header->ddspf.dwFlags & DDSF_RGBA ) && header->ddspf.dwRGBBitCount == 32 ) {
		externalFormat = GL_BGRA_EXT;
		internalFormat = GL_RGBA8;
	} else if ( ( header->ddspf.dwFlags & DDSF_RGB ) && header->ddspf.dwRGBBitCount == 32 ) {
		externalFormat = GL_BGRA_EXT;
		internalFormat = GL_RGBA8;
	} else if ( ( header->ddspf.dwFlags & DDSF_RGB ) && header->ddspf.dwRGBBitCount == 24 ) {
		if ( header->ddspf.dwFlags & DDSF_ID_INDEXCOLOR ) {
			externalFormat = GL_COLOR_INDEX;
			internalFormat = GL_COLOR_INDEX8_EXT;
		} else {
			externalFormat = GL_BGR_EXT;
			internalFormat = GL_RGB8;
		}
	} else if ( header->ddspf.dwRGBBitCount == 8 ) {
		externalFormat = GL_ALPHA;
		internalFormat = GL_ALPHA8;
	} else {
		common->Warning( "Invalid uncompressed internal format\n" );
		return;
	}

	type = TT_2D;			// FIXME: we may want to support pre-compressed cube maps in the future

	Bind();

	int numMipmaps = 1;
	if ( header->dwFlags & DDSF_MIPMAPCOUNT ) {
		numMipmaps = header->dwMipMapCount;
	}

	int uw = uploadWidth;
	int uh = uploadHeight;
	int lastUW = uw, lastUH = uh;

	// We may skip some mip maps if we are downsizing
	int skipMip = 0;
	GetDownsize( uploadWidth, uploadHeight );

	byte *imagedata = data + sizeof(ddsFileHeader_t) + 4 + additionalHeaderOffset;

	for ( int i = 0 ; i < numMipmaps; i++ ) {
		int size = 0;
		if ( FormatIsDXT( internalFormat ) ) {
			size = ( ( uw + 3 ) / 4 ) * ( ( uh + 3 ) / 4 ) *
				(internalFormat <= GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ? 8 : 16);
		} else {
			size = uw * uh * (header->ddspf.dwRGBBitCount / 8);
		}

		if ( uw > uploadWidth || uh > uploadHeight ) {
			skipMip++;
		} else {
			if ( FormatIsDXT( internalFormat ) ) {
				qglCompressedTexImage2DARB( GL_TEXTURE_2D, i - skipMip, internalFormat, uw, uh, 0, size, imagedata );
			} else {
				qglTexImage2D( GL_TEXTURE_2D, i - skipMip, internalFormat, uw, uh, 0, externalFormat, GL_UNSIGNED_BYTE, imagedata );
			}
		}
		lastUW = uw;
		lastUH = uh;

		imagedata += size;
		uw /= 2;
		uh /= 2;
		if (uw < 1) {
			uw = 1;
		}
		if (uh < 1) {
			uh = 1;
		}
	}
	// in case the mipmap chain is incomplete (doesn't go down to 1x1 pixel)
	// the texture may be shown as black unless GL_TEXTURE_MAX_LEVEL is set accordingly
	if ( lastUW > 1 || lastUH > 1 ) {
		numMipmaps -= skipMip;
		if ( numMipmaps == 1 ) {
			// if there is only one mipmap, just don't use mipmapping for this texture
			if ( filter == TF_DEFAULT ) {
				filter = TF_LINEAR;
			}
		} else {
			qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, numMipmaps - 1 );
		}
	}

	SetImageFilterAndRepeat();
}

/*
===============
ActuallyLoadImage

Absolutely every image goes through this path
On exit, the idImage will have a valid OpenGL texture number that can be bound
===============
*/
void	idImage::ActuallyLoadImage( bool checkForPrecompressed, bool fromBackEnd ) {
	frameTraceScope_t fts( FTS_EV_IMAGE );	// r_frameTrace: an image loaded this frame
	int		width, height;
	byte	*pic;

	// this is the ONLY place generatorFunction will ever be called
	if ( generatorFunction ) {
		// DUDE Phase 4 M2: generators also run under the Vulkan backend (the
		// RHI image path) — see idImage::Reload
		if ( qglGenTextures == NULL && !glConfig.rhiBackend ) {
			return;
		}
		generatorFunction( this );
		return;
	}

	// if we are a partial image, we are only going to load from a compressed file
	if ( isPartialImage ) {
		if ( CheckPrecompressedImage( false ) ) {
			return;
		}
		// this is an error -- the partial image failed to load
		MakeDefault();
		return;
	}

	//
	// load the image from disk
	//
	if ( cubeFiles != CF_2D ) {
		byte	*pics[6];

		// we don't check for pre-compressed cube images currently
		R_LoadCubeImages( imgName, cubeFiles, pics, &width, &timestamp );

		if ( pics[0] == NULL ) {
			common->Warning( "Couldn't load cube image: %s", imgName.c_str() );
			MakeDefault();
			return;
		}

		GenerateCubeImage( (const byte **)pics, width, filter, allowDownSize, depth );
		precompressedFile = false;

		for ( int i = 0 ; i < 6 ; i++ ) {
			if ( pics[i] ) {
				R_StaticFree( pics[i] );
			}
		}
	} else {
		// see if we have a pre-generated image file that is
		// already image processed and compressed
		if ( checkForPrecompressed && globalImages->image_usePrecompressedTextures.GetBool() ) {
			if ( CheckPrecompressedImage( true ) ) {
				// we got the precompressed image
				return;
			}
			// fall through to load the normal image
		}

		R_LoadImageProgram( imgName, &pic, &width, &height, &timestamp, &depth );

		if ( pic == NULL ) {
			common->Warning( "Couldn't load image: %s", imgName.c_str() );
			MakeDefault();
			return;
		}
/*
		// swap the red and alpha for rxgb support
		// do this even on tga normal maps so we only have to use
		// one fragment program
		// if the image is precompressed ( either in palletized mode or true rxgb mode )
		// then it is loaded above and the swap never happens here
		if ( depth == TD_BUMP && globalImages->image_useNormalCompression.GetInteger() != 1 ) {
			for ( int i = 0; i < width * height * 4; i += 4 ) {
				pic[ i + 3 ] = pic[ i ];
				pic[ i ] = 0;
			}
		}
*/
		// build a hash for checking duplicate image files
		// NOTE: takes about 10% of image load times (SD)
		// may not be strictly necessary, but some code uses it, so let's leave it in
		imageHash = MD4_BlockChecksum( pic, width * height * 4 );

		GenerateImage( pic, width, height, filter, allowDownSize, repeat, depth );
		timestamp = timestamp;
		precompressedFile = false;

		R_StaticFree( pic );

		// write out the precompressed version of this file if needed
		WritePrecompressedImage();
	}
}

/*
==============
idImage::VulkanBlockFormat

DUDE "compress on upload" on Vulkan. The GL driver compresses a texture as it uploads it
when a tier asks for it (image_useCompression; SelectInternalFormat picks the format);
Vulkan has no such upload, so the engine encodes the levels itself (R_CompressBcLevel,
Image_compress.cpp) in the format the same decision would have picked, and uploads the
blocks (CreateTexture2DCompressed). Returns the rhi::RHI::CompressedFormat, or -1 to upload
the RGBA8 (or R8) levels as before: the non-compressing tiers, TD_MONO, and the formats the
GL decision leaves uncompressed. There is no BC7 encoder here, so image_useCompression 2
takes the S3TC the decision makes without it.
==============
*/
int idImage::VulkanBlockFormat( const byte *pic, int width, int height ) const {
	if ( !globalImages->image_useCompression.GetBool() || !glConfig.textureCompressionAvailable || depth == TD_MONO ) {
		return -1;
	}
	const byte *scan = pic;
	switch ( SelectInternalFormat( &scan, 1, width, height, depth ) ) {
		case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
			return rhi::RHI::CF_BC1_RGB;
		case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
			return rhi::RHI::CF_BC3;		// not a choice the decision makes; the alpha is kept
		case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
			return rhi::RHI::CF_BC2;
		case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
			return rhi::RHI::CF_BC3;
		case GL_COMPRESSED_RGBA_BPTC_UNORM: {
			// what the decision makes without BC7: normal maps DXT5, specular DXT1, the rest by alpha
			if ( depth == TD_BUMP ) {
				return rhi::RHI::CF_BC3;
			}
			if ( depth == TD_SPECULAR ) {
				return rhi::RHI::CF_BC1_RGB;
			}
			int aOr = 0, aAnd = 255;
			const int count = width * height;
			for ( int i = 0; i < count; i++ ) {
				aOr |= pic[i * 4 + 3];
				aAnd &= pic[i * 4 + 3];
			}
			return ( aAnd == 255 || aOr == 0 ) ? rhi::RHI::CF_BC1_RGB : rhi::RHI::CF_BC2;
		}
		default:
			return -1;
	}
}

// the GL enum listImages reports for a block format
static int R_BcGlFormat( int format ) {
	switch ( format ) {
		case rhi::RHI::CF_BC1_RGB:	return GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
		case rhi::RHI::CF_BC1_RGBA:	return GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
		case rhi::RHI::CF_BC2:		return GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
		case rhi::RHI::CF_BC3:		return GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
		default:					return GL_COMPRESSED_RGBA_BPTC_UNORM;
	}
}

// replaces each RGBA8 level with its blocks (R_CompressBcLevel); levelBytes = the block sizes
static void R_EncodeBlockLevels( int format, byte **levelData, const int *levelW, const int *levelH, int *levelBytes, int numLevels ) {
	for ( int i = 0; i < numLevels; i++ ) {
		const int bytes = R_BcLevelBytes( format, levelW[i], levelH[i] );
		byte *blocks = (byte *)R_StaticAlloc( bytes );
		R_CompressBcLevel( format, levelData[i], levelW[i], levelH[i], blocks );
		R_StaticFree( levelData[i] );
		levelData[i] = blocks;
		levelBytes[i] = bytes;
	}
}

/*
==============
R_ImageWorkerTimers

DUDE: where the parallel image load's worker time goes, summed over the threads (CPU seconds, not wall):
reading / decoding the source (or inflating a .dds), a level generator producing its pixels, the per-image
statistics and format decision (pixel scans), the mip chain (incl. the downsize), and the Vulkan block
encode. Reset per R_ParallelLoadImages call and printed with its decode / upload wall times, so a slow
level load or preset reload says which phase to look at.
==============
*/
static std::atomic<long long> r_imgWorkerSourceUs( 0 ), r_imgWorkerGenUs( 0 ), r_imgWorkerStatsUs( 0 ), r_imgWorkerMipsUs( 0 ), r_imgWorkerEncodeUs( 0 );

static ID_INLINE void R_ImageWorkerAdd( std::atomic<long long> &acc, double t0 ) {
	acc.fetch_add( (long long)( ( Sys_MillisecondsPrecise() - t0 ) * 1000.0 ), std::memory_order_relaxed );
}

void R_ImageWorkerTimersReset( void ) {
	r_imgWorkerSourceUs = 0;	r_imgWorkerGenUs = 0;	r_imgWorkerStatsUs = 0;	r_imgWorkerMipsUs = 0;	r_imgWorkerEncodeUs = 0;
}

void R_ImageWorkerTimersGet( float &sourceSec, float &generatorSec, float &statsSec, float &mipsSec, float &encodeSec ) {
	sourceSec = r_imgWorkerSourceUs.load() * 1e-6f;
	generatorSec = r_imgWorkerGenUs.load() * 1e-6f;
	statsSec  = r_imgWorkerStatsUs.load() * 1e-6f;
	mipsSec   = r_imgWorkerMipsUs.load() * 1e-6f;
	encodeSec = r_imgWorkerEncodeUs.load() * 1e-6f;
}

/*
==============
idImage::LoadImageCpuGL

DUDE parallel texture load, GL3 without a .dds: the worker half of GenerateImage. Decodes
the source (or produces it, for a level-content generator) and does everything GenerateImage
does before its first GL call - the power-of-two
check, the downsize, the border texels, the RXGB swizzle, the internal format choice and the
full mip chain - into parallelData; UploadImageCpu then creates the texture and uploads the
levels on the main thread, as GenerateImage would have. Returns false when the serial path
must run instead: the dev cvars that write files or colour the mips, the palettised normal
format, a non-power-of-two source (the serial path raises the error).
==============
*/
bool idImage::LoadImageCpuGL() {
	if ( globalImages->image_writePrecompressedTextures.GetBool() || globalImages->image_writeTGA.GetBool()
	     || globalImages->image_writeNormalTGA.GetBool() || globalImages->image_colorMipLevels.GetBool() ) {
		return false;
	}

	byte *pic = NULL;
	int width = 0, height = 0;
	double t0 = Sys_MillisecondsPrecise();
	if ( generatorCpu ) {
		// DUDE level-content generator (parallax / tessellation height field): its worker-safe
		// produce-pixels half; the image's filter/repeat/depth are what its serial generator
		// passes to GenerateImage (ImageFromLevelGenerator sets them)
		generatorCpu( this, &pic, &width, &height );
	} else {
		R_LoadImageProgram( imgName, &pic, &width, &height, &timestamp, &depth );
	}
	R_ImageWorkerAdd( generatorCpu ? r_imgWorkerGenUs : r_imgWorkerSourceUs, t0 );
	if ( pic == NULL ) {
		parallelData->failed = true;		// the main thread warns and makes the default image
		return true;
	}
	if ( MakePowerOfTwo( width ) != width || MakePowerOfTwo( height ) != height ) {
		R_StaticFree( pic );
		return false;
	}

	// NOTE: the MD4 imageHash is skipped as on the Vulkan worker (it feeds a dev-only report)
	t0 = Sys_MillisecondsPrecise();
	if ( !R_ImageStatsCurrent( this ) ) {		// a same-source reload keeps the statistics it has
		parallelData->averageColor[0] = parallelData->averageColor[1] = parallelData->averageColor[2] = 1.0f;
		R_ImageStatsRGBA( pic, width, height, parallelData->averageColor, &parallelData->glowExtents, depth != TD_BUMP,
		                  &parallelData->alphaStats );
		parallelData->hasAverageColor = true;
	}

	// the format is a pure function of the pixels, the cvars and glConfig
	const byte *picConst = pic;
	const GLenum format = R_CoreSafeInternalFormat( SelectInternalFormat( &picConst, 1, width, height, depth ) );
	R_ImageWorkerAdd( r_imgWorkerStatsUs, t0 );
	if ( format == GL_COLOR_INDEX8_EXT ) {
		R_StaticFree( pic );			// the palettised normal map upload stays serial
		return false;
	}

	int scaledWidth = width, scaledHeight = height;
	GetDownsize( scaledWidth, scaledHeight );
	const bool preserveBorder = ( repeat == TR_CLAMP_TO_ZERO );

	// first level: a copy, or the source mipped down to the downsized size, as GenerateImage does
	t0 = Sys_MillisecondsPrecise();
	byte *scaled;
	if ( scaledWidth == width && scaledHeight == height ) {
		scaled = (byte *)R_StaticAlloc( sizeof( unsigned ) * width * height );
		memcpy( scaled, pic, width * height * 4 );
	} else {
		scaled = R_MipMap( pic, width, height, preserveBorder );
		width >>= 1;
		height >>= 1;
		if ( width < 1 ) {
			width = 1;
		}
		if ( height < 1 ) {
			height = 1;
		}
		while ( width > scaledWidth || height > scaledHeight ) {
			byte *shrunk = R_MipMap( scaled, width, height, preserveBorder );
			R_StaticFree( scaled );
			scaled = shrunk;
			width >>= 1;
			height >>= 1;
			if ( width < 1 ) {
				width = 1;
			}
			if ( height < 1 ) {
				height = 1;
			}
		}
		// one might have shrunk down below the target size
		scaledWidth = width;
		scaledHeight = height;
	}
	R_StaticFree( pic );

	// zero the border if desired, allowing clamped projection textures
	if ( repeat == TR_CLAMP_TO_ZERO ) {
		byte rgba[4] = { 0, 0, 0, 255 };
		R_SetBorderTexels( scaled, scaledWidth, scaledHeight, rgba );
	}
	if ( repeat == TR_CLAMP_TO_ZERO_ALPHA ) {
		byte rgba[4] = { 255, 255, 255, 0 };
		R_SetBorderTexels( scaled, scaledWidth, scaledHeight, rgba );
	}

	// swap the red and alpha for rxgb support, as GenerateImage does on every normal map
	if ( depth == TD_BUMP && globalImages->image_useNormalCompression.GetInteger() != 1 ) {
		const int bytes = scaledWidth * scaledHeight * 4;
		for ( int i = 0; i < bytes; i += 4 ) {
			scaled[ i + 3 ] = scaled[ i ];
			scaled[ i ] = 0;
		}
	}

	// the mip chain, down to 1x1 in all cases like GenerateImage
	parallelData->levelData[0] = scaled;
	parallelData->levelW[0] = scaledWidth;
	parallelData->levelH[0] = scaledHeight;
	parallelData->numLevels = 1;
	{
		const byte *src = scaled;
		int lw = scaledWidth, lh = scaledHeight;
		while ( ( lw > 1 || lh > 1 ) && parallelData->numLevels < PARALLEL_MAX_LEVELS ) {
			byte *shrunk = R_MipMap( src, lw, lh, preserveBorder );
			lw = lw > 1 ? lw >> 1 : 1;
			lh = lh > 1 ? lh >> 1 : 1;
			const int n = parallelData->numLevels;
			parallelData->levelData[n] = shrunk;
			parallelData->levelW[n] = lw;
			parallelData->levelH[n] = lh;
			parallelData->numLevels++;
			src = shrunk;
		}
	}

	R_ImageWorkerAdd( r_imgWorkerMipsUs, t0 );

	parallelData->width = scaledWidth;
	parallelData->height = scaledHeight;
	parallelData->glInternalFormat = (int)format;
	parallelData->glPyramid = true;
	return true;
}

/*
==============
idImage::LoadImageCpu

DUDE parallel level load (Vulkan): the worker-thread half of an image load. Decodes
the source and builds the RGBA8 mip pyramid into parallelData, touching no GPU/GL
state — only the heap, filesystem and captured-print paths, all made thread-safe for
the duration of the parallel phase (see r_parallelImageLoad). Mirrors the Vulkan
branch of ActuallyLoadImage + GenerateImage. Returns false on decode failure, so
UploadImageCpu makes the default image on the main thread. Callers must have already
excluded generator/cube/partial images (those stay on the serial path).
==============
*/
bool idImage::LoadImageCpu() {
	parallelData = (parallelLoad_t *)R_StaticAlloc( sizeof( parallelLoad_t ) );
	memset( parallelData, 0, sizeof( *parallelData ) );
	parallelData->bcFormat = -1;

	const bool isVulkan = ( glConfig.rhiBackend && rhi::GetActiveBackendType() == rhi::BT_VULKAN );

	// 1) A precompressed .dds, when the cvars allow one (the serial load's gate: a tier that
	//    turned precompressed files off decodes the source instead, so the level load and a
	//    later reload agree on the texture), is read + inflated here on the worker and the
	//    main thread uploads the blocks: GL through UploadPrecompressedImage (qgl), Vulkan
	//    through UploadPrecompressedImageRhi (BC formats, when the device has them -
	//    ReadPrecompressedImage returns false otherwise). A level-content generator has no file.
	double t0 = Sys_MillisecondsPrecise();
	if ( !generatorCpu && globalImages->image_usePrecompressedTextures.GetBool() ) {
		byte *dds = NULL;
		int   ddsLen = 0;
		const bool haveDds = ReadPrecompressedImage( &dds, &ddsLen );
		R_ImageWorkerAdd( r_imgWorkerSourceUs, t0 );
		if ( haveDds ) {
			parallelData->precompressedData = dds;
			parallelData->precompressedLen = ddsLen;
			// Vulkan's RT emissive table wants the mean colour and glow extents the decoded
			// source would have given: take them from a small mip of the blocks, here on the worker
			if ( isVulkan && depth != TD_BUMP && !R_ImageStatsCurrent( this ) ) {
				t0 = Sys_MillisecondsPrecise();
				parallelData->hasAverageColor = R_DdsEmissiveStats( dds, ddsLen, parallelData->averageColor, &parallelData->glowExtents,
				                                                    &parallelData->alphaStats );
				R_ImageWorkerAdd( r_imgWorkerStatsUs, t0 );
			}
			return true;
		}
	}

	// 2) GL3 without a .dds: LoadImageCpuGL, GenerateImage's CPU half, and the main thread
	//    uploads its levels; the few cases that stay serial are listed there.
	if ( !isVulkan ) {
		if ( !LoadImageCpuGL() ) {
			parallelData->needsSerial = true;
		}
		return true;
	}

	// 3) Vulkan without a .dds: decode the source and build the RGBA8 mip pyramid.
	byte *pic = NULL;
	int width = 0, height = 0;

	t0 = Sys_MillisecondsPrecise();
	if ( generatorCpu ) {
		// DUDE level-content generator (parallax / tessellation height field): produce the
		// pixels here on the worker instead of decoding a file; everything below is identical
		generatorCpu( this, &pic, &width, &height );
	} else {
		R_LoadImageProgram( imgName, &pic, &width, &height, &timestamp, &depth );
	}
	R_ImageWorkerAdd( generatorCpu ? r_imgWorkerGenUs : r_imgWorkerSourceUs, t0 );

	if ( pic == NULL ) {
		parallelData->failed = true;
		return false;
	}

	// NOTE: the MD4 imageHash the serial path computes here is deliberately skipped —
	// it feeds only a dev-only duplicate-image report and costs ~10% of load time.

	// DUDE: the source statistics (emissive GUI fill-light tint, RT emissive extents), sampled before the
	// RXGB swizzle. Stashed in parallelData and copied to the image on the main thread; a same-source
	// reload keeps the statistics it has.
	t0 = Sys_MillisecondsPrecise();
	if ( !R_ImageStatsCurrent( this ) ) {
		parallelData->averageColor[0] = parallelData->averageColor[1] = parallelData->averageColor[2] = 1.0f;
		R_ImageStatsRGBA( pic, width, height, parallelData->averageColor, &parallelData->glowExtents, depth != TD_BUMP,
		                  &parallelData->alphaStats );
		parallelData->hasAverageColor = true;
	}
	R_ImageWorkerAdd( r_imgWorkerStatsUs, t0 );

	// swap red into alpha for RXGB normal maps, matching GenerateImage's Vulkan branch
	// (interaction.frag decodes bump.x from the alpha channel). Done in place — pic is
	// this worker's private buffer.
	if ( depth == TD_BUMP && globalImages->image_useNormalCompression.GetInteger() != 1 ) {
		const int bytes = width * height * 4;
		for ( int i = 0; i < bytes; i += 4 ) {
			pic[ i + 3 ] = pic[ i ];
			pic[ i ] = 0;
		}
	} else if ( isVulkan && depth != TD_BUMP && depth != TD_MONO && R_VulkanAlphaReadsOne( pic, width * height ) ) {
		R_SetAlphaOpaque( pic, width * height );		// all-zero alpha samples as 1 on GL (R_VulkanAlphaReadsOne)
	}

	// build the mip chain; allowMips == (filter == TF_DEFAULT) and preserveBorder ==
	// (repeat == TR_CLAMP_TO_ZERO) exactly mirror CreateTexture2D's caller in GenerateImage
	t0 = Sys_MillisecondsPrecise();
	parallelData->levelData[0] = pic;
	parallelData->levelW[0] = width;
	parallelData->levelH[0] = height;
	parallelData->numLevels = 1;

	if ( filter == TF_DEFAULT ) {
		const bool preserveBorder = ( repeat == TR_CLAMP_TO_ZERO );
		const byte *src = pic;
		int lw = width, lh = height;
		while ( ( lw > 1 || lh > 1 ) && parallelData->numLevels < PARALLEL_MAX_LEVELS ) {
			byte *shrunk = R_MipMap( src, lw, lh, preserveBorder );
			lw = lw > 1 ? lw >> 1 : 1;
			lh = lh > 1 ? lh >> 1 : 1;
			const int n = parallelData->numLevels;
			parallelData->levelData[n] = shrunk;
			parallelData->levelW[n] = lw;
			parallelData->levelH[n] = lh;
			parallelData->numLevels++;
			src = shrunk;
		}
	}

	R_ImageWorkerAdd( r_imgWorkerMipsUs, t0 );

	// DUDE Vulkan "compress on upload": at a compressing tier the worker encodes the levels to
	// the block format the GL decision would have picked (VulkanBlockFormat), and the main
	// thread uploads the blocks
	t0 = Sys_MillisecondsPrecise();
	parallelData->bcFormat = VulkanBlockFormat( pic, width, height );
	if ( parallelData->bcFormat >= 0 ) {
		R_EncodeBlockLevels( parallelData->bcFormat, parallelData->levelData, parallelData->levelW, parallelData->levelH,
			parallelData->levelBytes, parallelData->numLevels );
	}
	R_ImageWorkerAdd( r_imgWorkerEncodeUs, t0 );

	parallelData->width = width;
	parallelData->height = height;
	return true;
}

/*
==============
idImage::UploadImageCpu

DUDE parallel level load (Vulkan): the main-thread half. Uploads the worker-built mip
pyramid through the RHI (GPU submit is not thread-safe) and frees parallelData. Sets
the same state GenerateImage's Vulkan branch does (type / uploadWidth / uploadHeight /
rhiHandle).
==============
*/
void idImage::UploadImageCpu() {
	if ( parallelData == NULL ) {
		return;
	}

	if ( parallelData->failed ) {
		common->Warning( "Couldn't load image: %s", imgName.c_str() );
		MakeDefault();
	} else if ( parallelData->needsSerial ) {
		// GL3, no usable .dds: run the normal serial load on the main thread (it redoes
		// the cheap ReadPrecompressedImage miss, then decodes + uploads via GL)
		ActuallyLoadImage( true, false );
	} else if ( parallelData->precompressedData ) {
		// upload the worker-read .dds, exactly as CheckPrecompressedImage would (GL: the
		// compressed blocks through qgl; Vulkan: through the RHI, see UploadPrecompressedImageRhi;
		// the worker sampled the emissive stats, so the upload must not decode them again)
		UploadPrecompressedImage( parallelData->precompressedData, parallelData->precompressedLen, false );
	} else if ( parallelData->glPyramid ) {
		// GL3: the worker-built pyramid (LoadImageCpuGL) goes up as GenerateImage's GL upload does
		PurgeImage();
		qglGenTextures( 1, &texnum );
		internalFormat = parallelData->glInternalFormat;
		uploadWidth = parallelData->width;
		uploadHeight = parallelData->height;
		type = TT_2D;
		Bind();
		for ( int i = 0; i < parallelData->numLevels; i++ ) {
			qglTexImage2D( GL_TEXTURE_2D, i, internalFormat, parallelData->levelW[i], parallelData->levelH[i],
				0, GL_RGBA, GL_UNSIGNED_BYTE, parallelData->levelData[i] );
		}
		SetImageFilterAndRepeat();
		precompressedFile = false;
		GL_CheckErrors();
	} else {
		// Vulkan: upload the worker-built mip pyramid - the RGBA8 (or R8) levels, or at a
		// compressing tier the blocks the worker encoded them to (bcFormat, VulkanBlockFormat)
		PurgeImage();		// drop any previous binding, matching GenerateImage

		if ( parallelData->bcFormat >= 0 ) {
			rhi::RHI::CompressedMip mips[PARALLEL_MAX_LEVELS];
			for ( int i = 0; i < parallelData->numLevels; i++ ) {
				mips[i].data = parallelData->levelData[i];
				mips[i].w = parallelData->levelW[i];
				mips[i].h = parallelData->levelH[i];
				mips[i].bytes = parallelData->levelBytes[i];
			}
			rhiHandle = rhi::GetRHI()->CreateTexture2DCompressed( parallelData->width, parallelData->height,
				(rhi::RHI::CompressedFormat)parallelData->bcFormat, mips, parallelData->numLevels, (int)filter, (int)repeat );
			internalFormat = R_BcGlFormat( parallelData->bcFormat );
		} else {
			rhi::RHI::PrebuiltMip mips[PARALLEL_MAX_LEVELS];
			for ( int i = 0; i < parallelData->numLevels; i++ ) {
				mips[i].data = parallelData->levelData[i];
				mips[i].w = parallelData->levelW[i];
				mips[i].h = parallelData->levelH[i];
			}
			rhiHandle = rhi::GetRHI()->CreateTexture2DPrebuilt( parallelData->width, parallelData->height,
				mips, parallelData->numLevels, (int)filter, (int)repeat, depth == TD_MONO );
		}
		type = TT_2D;
		uploadWidth = parallelData->width;
		uploadHeight = parallelData->height;
		precompressedFile = false;
	}

	// DUDE: carry the worker-sampled mean RGB across to the live image (serial GenerateImage
	// writes averageColor directly; the parallel worker can't touch the member safely)
	if ( parallelData->hasAverageColor ) {
		averageColor[0] = parallelData->averageColor[0];
		averageColor[1] = parallelData->averageColor[1];
		averageColor[2] = parallelData->averageColor[2];
		glowExtents   = parallelData->glowExtents;
		alphaStats    = parallelData->alphaStats;
		statsTimestamp = timestamp;
	}

	// free worker-allocated buffers
	if ( parallelData->precompressedData ) {
		R_StaticFree( parallelData->precompressedData );
	}
	for ( int i = 0; i < parallelData->numLevels; i++ ) {
		if ( parallelData->levelData[i] ) {
			R_StaticFree( parallelData->levelData[i] );
		}
	}
	R_StaticFree( parallelData );
	parallelData = NULL;
}

//=========================================================================================================

/*
===============
PurgeImage
===============
*/
void idImage::PurgeImage() {
	r_imagePurgeGen++;		// DUDE: R_PreloadFrameImages re-checks every material (an image of one may be gone)
	if ( texnum != TEXTURE_NOT_LOADED ) {
		// DUDE Phase 4: after a GL→Vulkan backend switch there is no GL and
		// qgl is NULL — the old context died with the switch, taking its
		// texture objects with it, so only the handle needs forgetting
		if ( qglDeleteTextures != NULL ) {
			qglDeleteTextures( 1, &texnum );	// this should be the ONLY place it is ever called!
		}
		texnum = TEXTURE_NOT_LOADED;
	}

	// DUDE Phase 4 M2: release the Vulkan-backend image, if any (no-op once
	// the backend is down — it frees everything wholesale at Shutdown)
	if ( rhiHandle ) {
		rhi::GetRHI()->DestroyImage( rhiHandle );
		rhiHandle = 0;
	}
	rhiCaptured = false;

	// clear all the current binding caches, so the next bind will do a real one
	for ( int i = 0 ; i < MAX_MULTITEXTURE_UNITS ; i++ ) {
		backEnd.glState.tmu[i].current2DMap = -1;
		backEnd.glState.tmu[i].current3DMap = -1;
		backEnd.glState.tmu[i].currentCubeMap = -1;
	}
}

/*
==============
Bind

Automatically enables 2D mapping, cube mapping, or 3D texturing if needed
==============
*/
void idImage::Bind() {
	// DUDE Phase 4 M2: under the Vulkan backend Bind() demand-loads only —
	// the upload happens inside GenerateImage (RHI image path) and the
	// executor passes rhiHandle through DrawArgs instead of binding here.
	if ( qglBindTexture == NULL ) {
		if ( glConfig.rhiBackend && rhiHandle == 0 && texnum == TEXTURE_NOT_LOADED && !partialImage ) {
			// load the image on demand here, mirroring the GL path below
			ActuallyLoadImage( true, true );
		}
		frameUsed = backEnd.frameCount;
		bindCount++;
		return;
	}
	// if this is an image that we are caching, move it to the front of the LRU chain
	if ( partialImage ) {
		if ( cacheUsageNext ) {
			// unlink from old position
			cacheUsageNext->cacheUsagePrev = cacheUsagePrev;
			cacheUsagePrev->cacheUsageNext = cacheUsageNext;
		}
		// link in at the head of the list
		cacheUsageNext = globalImages->cacheLRU.cacheUsageNext;
		cacheUsagePrev = &globalImages->cacheLRU;

		cacheUsageNext->cacheUsagePrev = this;
		cacheUsagePrev->cacheUsageNext = this;
	}

	// load the image if necessary (FIXME: not SMP safe!)
	if ( texnum == TEXTURE_NOT_LOADED ) {
		if ( partialImage ) {
			// if we have a partial image, go ahead and use that
			this->partialImage->Bind();

			// start a background load of the full thing if it isn't already in the queue
			if ( !backgroundLoadInProgress ) {
				StartBackgroundImageLoad();
			}
			return;
		}

		// load the image on demand here, which isn't our normal game operating mode
		ActuallyLoadImage( true, true );	// check for precompressed, load is from back end
	}


	// bump our statistic counters
	frameUsed = backEnd.frameCount;
	bindCount++;

	tmu_t			*tmu = &backEnd.glState.tmu[backEnd.glState.currenttmu];

	// enable or disable apropriate texture modes
	// (DUDE: not on a core profile — texture targets are always-on there, and
	// these glEnable/glDisable calls are invalid enums)
	if ( !glConfig.coreProfile && tmu->textureType != type && ( backEnd.glState.currenttmu <	glConfig.maxTextureUnits ) ) {
		if ( tmu->textureType == TT_CUBIC ) {
			qglDisable( GL_TEXTURE_CUBE_MAP_EXT );
		} else if ( tmu->textureType == TT_3D ) {
			qglDisable( GL_TEXTURE_3D );
		} else if ( tmu->textureType == TT_2D ) {
			qglDisable( GL_TEXTURE_2D );
		}

		if ( type == TT_CUBIC ) {
			qglEnable( GL_TEXTURE_CUBE_MAP_EXT );
		} else if ( type == TT_3D ) {
			qglEnable( GL_TEXTURE_3D );
		} else if ( type == TT_2D ) {
			qglEnable( GL_TEXTURE_2D );
		}
		tmu->textureType = type;
	}

	// bind the texture
	if ( type == TT_2D ) {
		if ( tmu->current2DMap != texnum ) {
			tmu->current2DMap = texnum;
			qglBindTexture( GL_TEXTURE_2D, texnum );
		}
	} else if ( type == TT_CUBIC ) {
		if ( tmu->currentCubeMap != texnum ) {
			tmu->currentCubeMap = texnum;
			qglBindTexture( GL_TEXTURE_CUBE_MAP_EXT, texnum );
		}
	} else if ( type == TT_3D ) {
		if ( tmu->current3DMap != texnum ) {
			tmu->current3DMap = texnum;
			qglBindTexture( GL_TEXTURE_3D, texnum );
		}
	}

	if ( com_purgeAll.GetBool() && !glConfig.coreProfile ) {
		GLclampf priority = 1.0f;
		qglPrioritizeTextures( 1, &texnum, &priority );
	}
}

/*
==============
BindFragment

Fragment programs explicitly say which type of map they want, so we don't need to
do any enable / disable changes
==============
*/
void idImage::BindFragment() {
	// DUDE Phase 4 M1: see Bind() — no GL under the Vulkan backend until M2
	if ( qglBindTexture == NULL ) {
		return;
	}
	// if this is an image that we are caching, move it to the front of the LRU chain
	if ( partialImage ) {
		if ( cacheUsageNext ) {
			// unlink from old position
			cacheUsageNext->cacheUsagePrev = cacheUsagePrev;
			cacheUsagePrev->cacheUsageNext = cacheUsageNext;
		}
		// link in at the head of the list
		cacheUsageNext = globalImages->cacheLRU.cacheUsageNext;
		cacheUsagePrev = &globalImages->cacheLRU;

		cacheUsageNext->cacheUsagePrev = this;
		cacheUsagePrev->cacheUsageNext = this;
	}

	// load the image if necessary (FIXME: not SMP safe!)
	if ( texnum == TEXTURE_NOT_LOADED ) {
		if ( partialImage ) {
			// if we have a partial image, go ahead and use that
			this->partialImage->BindFragment();

			// start a background load of the full thing if it isn't already in the queue
			if ( !backgroundLoadInProgress ) {
				StartBackgroundImageLoad();
			}
			return;
		}

		// load the image on demand here, which isn't our normal game operating mode
		ActuallyLoadImage( true, true );	// check for precompressed, load is from back end
	}


	// bump our statistic counters
	frameUsed = backEnd.frameCount;
	bindCount++;

	// bind the texture
	if ( type == TT_2D ) {
		qglBindTexture( GL_TEXTURE_2D, texnum );
	} else if ( type == TT_RECT ) {
		qglBindTexture( GL_TEXTURE_RECTANGLE_NV, texnum );
	} else if ( type == TT_CUBIC ) {
		qglBindTexture( GL_TEXTURE_CUBE_MAP_EXT, texnum );
	} else if ( type == TT_3D ) {
		qglBindTexture( GL_TEXTURE_3D, texnum );
	}
}


/*
====================
CopyFramebuffer
====================
*/
void idImage::CopyFramebuffer( int x, int y, int imageWidth, int imageHeight, bool useOversizedBuffer ) {
	// DUDE Phase 4 M5: Vulkan captures copy out of the offscreen scene image.
	// Same POT-oversize bookkeeping as the GL path below (the shaders' NPOT
	// correction factors derive from uploadWidth/Height). M7: in an HDR frame the
	// capture is RGBA16F so glass refraction / heat haze sample the un-clamped float
	// scene, matching GL3; format is keyed to the whole frame (HdrFrameActive) so it
	// never flips mid-frame, and a change forces a realloc just like the GL path.
	if ( glConfig.rhiBackend && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		if ( cvarSystem->GetCVarBool( "g_lowresFullscreenFX" ) ) {
			imageWidth = 512;
			imageHeight = 512;
		}
		int	potWidth = MakePowerOfTwo( imageWidth );
		int	potHeight = MakePowerOfTwo( imageHeight );
		GetDownsize( imageWidth, imageHeight );
		GetDownsize( potWidth, potHeight );

		rhi::RHI *r = rhi::GetRHI();
		const bool	hdrFloat = RB_RHI_HdrFrameActive();
		const GLint	captureFormat = hdrFloat ? GL_RGBA16F : GL_RGB8;
		const bool	formatChanged = ( internalFormat != captureFormat );
		const bool wrongSize = useOversizedBuffer
			? ( uploadWidth < potWidth || uploadHeight < potHeight )
			: ( uploadWidth != potWidth || uploadHeight != potHeight );
		if ( rhiHandle == 0 || !rhiCaptured || wrongSize || formatChanged ) {
			if ( rhiHandle ) {
				r->RetireImage( rhiHandle );	// mid-frame safe (demand-load leftovers, resizes)
			}
			rhiHandle = r->CreateCaptureImage( potWidth, potHeight, false, hdrFloat );
			rhiCaptured = rhiHandle != 0;
			type = TT_2D;
			uploadWidth = potWidth;
			uploadHeight = potHeight;
			internalFormat = captureFormat;
		}
		if ( rhiHandle ) {
			r->CopyFramebufferToImage( rhiHandle, 0, 0, x, y, imageWidth, imageHeight, false );
			// duplicate an edge row/column when the content is NPOT, fixing bilerps
			if ( imageWidth != potWidth ) {
				r->CopyFramebufferToImage( rhiHandle, imageWidth, 0, x + imageWidth - 1, y, 1, imageHeight, false );
			}
			if ( imageHeight != potHeight ) {
				r->CopyFramebufferToImage( rhiHandle, 0, imageHeight, x, y + imageHeight - 1, imageWidth, 1, false );
			}
		}
		backEnd.c_copyFrameBuffer++;
		return;
	}

	Bind();

	if ( cvarSystem->GetCVarBool( "g_lowresFullscreenFX" ) ) {
		imageWidth = 512;
		imageHeight = 512;
	}

	// if the size isn't a power of 2, the image must be increased in size
	int	potWidth, potHeight;

	potWidth = MakePowerOfTwo( imageWidth );
	potHeight = MakePowerOfTwo( imageHeight );

	GetDownsize( imageWidth, imageHeight );
	GetDownsize( potWidth, potHeight );

	// DUDE: in an HDR frame (r_hdr) capture _currentRender as RGBA16F so refraction/heat-haze
	// surfaces sample the un-clamped, un-banded scene instead of an 8-bit copy. The *format* is
	// keyed to the whole frame (HdrFrameActive) so it never flips between the view's float capture
	// and the post-resolve gamma pass' capture — a flip forces a full-screen realloc, and thrashing
	// it every frame was a heavy stall. The *read source* is keyed to what's bound right now
	// (HdrCaptureActive): the float FBO's color attachment during the view, else the backbuffer.
	// Off HDR (and on the legacy backend) both are false → the vanilla GL_RGB8 / GL_BACK path
	// (GL_RGB8 for both realloc branches so the tracked format is coherent; vanilla used GL_RGB in
	// the POT branch, functionally identical 8-bit RGB).
	const GLint	captureFormat = RB_RHI_HdrFrameActive() ? GL_RGBA16F : GL_RGB8;

	qglReadBuffer( RB_RHI_HdrCaptureActive() ? GL_COLOR_ATTACHMENT0 : GL_BACK );

	// a format flip (toggling r_hdr at runtime) forces a full reallocation even at the same
	// size, since qglCopyTexSubImage2D can't change a texture's internal format
	const bool	formatChanged = ( internalFormat != captureFormat );

	// only resize if the current dimensions can't hold it at all,
	// otherwise subview renderings could thrash this
	if ( ( useOversizedBuffer && ( uploadWidth < potWidth || uploadHeight < potHeight || formatChanged ) )
		|| ( !useOversizedBuffer && ( uploadWidth != potWidth || uploadHeight != potHeight || formatChanged ) ) ) {
		uploadWidth = potWidth;
		uploadHeight = potHeight;
		internalFormat = captureFormat;
		if ( potWidth == imageWidth && potHeight == imageHeight ) {
			qglCopyTexImage2D( GL_TEXTURE_2D, 0, captureFormat, x, y, imageWidth, imageHeight, 0 );
		} else {
			byte	*junk;
			// we need to create a dummy image with power of two dimensions,
			// then do a qglCopyTexSubImage2D of the data we want
			// this might be a 16+ meg allocation, which could fail on _alloca
			junk = (byte *)Mem_Alloc( potWidth * potHeight * 4 );
			memset( junk, 0, potWidth * potHeight * 4 );		//!@#
#if 0 // Disabling because it's unnecessary and introduces a green strip on edge of _currentRender
			for ( int i = 0 ; i < potWidth * potHeight * 4 ; i+=4 ) {
				junk[i+1] = 255;
			}
#endif
			// ubyte junk uploads fine into an RGBA16F texture (GL converts); the real content
			// is copied in by qglCopyTexSubImage2D below, so only the padding uses this fill
			qglTexImage2D( GL_TEXTURE_2D, 0, captureFormat, potWidth, potHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, junk );
			Mem_Free( junk );

			qglCopyTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, x, y, imageWidth, imageHeight );
		}
	} else {
		// otherwise, just subimage upload it so that drivers can tell we are going to be changing
		// it and don't try and do a texture compression or some other silliness
		qglCopyTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, x, y, imageWidth, imageHeight );
	}

	// if the image isn't a full power of two, duplicate an extra row and/or column to fix bilerps
	if ( imageWidth != potWidth ) {
		qglCopyTexSubImage2D( GL_TEXTURE_2D, 0, imageWidth, 0, x+imageWidth-1, y, 1, imageHeight );
	}
	if ( imageHeight != potHeight ) {
		qglCopyTexSubImage2D( GL_TEXTURE_2D, 0, 0, imageHeight, x, y+imageHeight-1, imageWidth, 1 );
	}

	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );

	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );

	// DUDE: the float capture carries the scene buffer's alpha (unbounded there: additive light
	// passes accumulate it past 1), where the vanilla GL_RGB8 capture samples as opaque. Read it
	// back as 1 so materials that draw a capture alpha-blended (double vision's _scratch, the D3XP
	// _currentRender blend-backs) blend instead of extrapolating. Core-profile RHI frames only.
	if ( captureFormat == GL_RGBA16F ) {
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE );
	}

	backEnd.c_copyFrameBuffer++;
}

/*
====================
CopyDepthbuffer

This should just be part of copyFramebuffer once we have a proper image type field
====================
*/
void idImage::CopyDepthbuffer( int x, int y, int imageWidth, int imageHeight, bool useOversizedBuffer )
{
	// DUDE Phase 4 M5: Vulkan depth capture — a copy of the scene depth image
	// (native top-down orientation; its consumers address by gl_FragCoord,
	// which is top-down on this backend, so no flip — see the RHI contract)
	if ( glConfig.rhiBackend && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		int	potWidth = MakePowerOfTwo( imageWidth );
		int	potHeight = MakePowerOfTwo( imageHeight );
		GetDownsize( imageWidth, imageHeight );
		GetDownsize( potWidth, potHeight );

		rhi::RHI *r = rhi::GetRHI();
		const bool wrongSize = useOversizedBuffer
			? ( uploadWidth < potWidth || uploadHeight < potHeight )
			: ( uploadWidth != potWidth || uploadHeight != potHeight );
		if ( rhiHandle == 0 || !rhiCaptured || wrongSize ) {
			if ( rhiHandle ) {
				r->RetireImage( rhiHandle );
			}
			rhiHandle = r->CreateCaptureImage( potWidth, potHeight, true );
			rhiCaptured = rhiHandle != 0;
			type = TT_2D;
			uploadWidth = potWidth;
			uploadHeight = potHeight;
			internalFormat = GL_DEPTH_COMPONENT24_ARB;
		}
		if ( rhiHandle ) {
			r->CopyFramebufferToImage( rhiHandle, 0, 0, x, y, imageWidth, imageHeight, true );
		}
		return;
	}

	this->Bind();
	// if the size isn't a power of 2, the image must be increased in size
	int	potWidth, potHeight;

	potWidth = MakePowerOfTwo( imageWidth );
	potHeight = MakePowerOfTwo( imageHeight );
	GetDownsize( imageWidth, imageHeight );
	GetDownsize( potWidth, potHeight );
	// Ensure we are reading from the back buffer:
	qglReadBuffer( GL_BACK );
	// only resize if the current dimensions can't hold it at all,
	// otherwise subview renderings could thrash this
	if ( ( useOversizedBuffer && ( uploadWidth < potWidth || uploadHeight < potHeight ) ) || ( !useOversizedBuffer && ( uploadWidth != potWidth || uploadHeight != potHeight ) ) )
	{
		uploadWidth = potWidth;
		uploadHeight = potHeight;
		// This bit runs once only at map start, because it tests whether the image is too small to hold the screen.
		// It resizes the texture to a power of two that can hold the screen,
		// and then subsequent captures to the texture put the depth component into the RGB channels
		qglTexImage2D( GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24_ARB, potWidth, potHeight, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_BYTE, NULL );
		qglCopyTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, x, y, imageWidth, imageHeight );

	} else {
		// otherwise, just subimage upload it so that drivers can tell we are going to be changing
		// it and don't try and do a texture compression or some other silliness
		qglCopyTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, x, y, imageWidth, imageHeight );
	}

	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );

	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
}

/*
=============
RB_UploadScratchImage

if rows = cols * 6, assume it is a cube map animation
=============
*/
void idImage::UploadScratch( const byte *data, int cols, int rows ) {
	int			i;

	// DUDE Phase 4 M5: Vulkan cinematic upload. Size changes recreate the
	// texture (blocking upload, safe: nothing references the new image yet);
	// steady-state frames restage inside the frame's command stream.
	if ( glConfig.rhiBackend && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		if ( rows == cols * 6 ) {
			static bool warned = false;
			if ( !warned ) {
				warned = true;
				common->Warning( "VK: cube-map cinematics not implemented (unused by stock content)" );
			}
			return;
		}
		// keep the mean colour current for the emissive video-screen fill light
		R_ImageStatsRGBA( data, cols, rows, averageColor, NULL, false, NULL );

		rhi::RHI *r = rhi::GetRHI();
		if ( rhiHandle == 0 || uploadWidth != cols || uploadHeight != rows || type != TT_2D ) {
			if ( rhiHandle ) {
				r->RetireImage( rhiHandle );
			}
			type = TT_2D;
			rhiHandle = r->CreateTexture2D( cols, rows, data, TF_LINEAR, TR_REPEAT, false );
			uploadWidth = cols;
			uploadHeight = rows;
			internalFormat = GL_RGB8;
		} else {
			r->UpdateTexture2D( rhiHandle, cols, rows, data );
		}
		return;
	}

	// if rows = cols * 6, assume it is a cube map animation
	if ( rows == cols * 6 ) {
		if ( type != TT_CUBIC ) {
			type = TT_CUBIC;
			uploadWidth = -1;	// for a non-sub upload
		}

		Bind();

		rows /= 6;
		// if the scratchImage isn't in the format we want, specify it as a new texture
		if ( cols != uploadWidth || rows != uploadHeight ) {
			uploadWidth = cols;
			uploadHeight = rows;

			// upload the base level
			for ( i = 0 ; i < 6 ; i++ ) {
				qglTexImage2D( GL_TEXTURE_CUBE_MAP_POSITIVE_X_EXT+i, 0, GL_RGB8, cols, rows, 0,
					GL_RGBA, GL_UNSIGNED_BYTE, data + cols*rows*4*i );
			}
		} else {
			// otherwise, just subimage upload it so that drivers can tell we are going to be changing
			// it and don't try and do a texture compression
			for ( i = 0 ; i < 6 ; i++ ) {
				qglTexSubImage2D( GL_TEXTURE_CUBE_MAP_POSITIVE_X_EXT+i, 0, 0, 0, cols, rows,
					GL_RGBA, GL_UNSIGNED_BYTE, data + cols*rows*4*i );
			}
		}
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
		// no other clamp mode makes sense
		qglTexParameteri(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		qglTexParameteri(GL_TEXTURE_CUBE_MAP_EXT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	} else {
		// otherwise, it is a 2D image
		if ( type != TT_2D ) {
			type = TT_2D;
			uploadWidth = -1;	// for a non-sub upload
		}

		// DUDE: keep the mean colour current for cinematic/video screens so their
		// emissive fill light tracks what's actually playing
		R_ImageStatsRGBA( data, cols, rows, averageColor, NULL, false, NULL );

		Bind();

		// if the scratchImage isn't in the format we want, specify it as a new texture
		if ( cols != uploadWidth || rows != uploadHeight ) {
			uploadWidth = cols;
			uploadHeight = rows;
			qglTexImage2D( GL_TEXTURE_2D, 0, GL_RGB8, cols, rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, data );
		} else {
			// otherwise, just subimage upload it so that drivers can tell we are going to be changing
			// it and don't try and do a texture compression
			qglTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, cols, rows, GL_RGBA, GL_UNSIGNED_BYTE, data );
		}
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
		// these probably should be clamp, but we have a lot of issues with editor
		// geometry coming out with texcoords slightly off one side, resulting in
		// a smear across the entire polygon
#if 1
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT );
#else
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		qglTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
#endif
	}
}


void idImage::SetClassification( int tag ) {
	classification = tag;
}

/*
==================
StorageSize
==================
*/
int idImage::StorageSize() const {
	int		baseSize;

	if ( texnum == TEXTURE_NOT_LOADED ) {
		return 0;
	}

	switch ( type ) {
	default:
	case TT_2D:
		baseSize = uploadWidth*uploadHeight;
		break;
	case TT_3D:
		baseSize = uploadWidth*uploadHeight*uploadDepth;
		break;
	case TT_CUBIC:
		baseSize = 6 * uploadWidth*uploadHeight;
		break;
	}

	baseSize *= BitsForInternalFormat( internalFormat );

	baseSize /= 8;

	// account for mip mapping
	baseSize = baseSize * 4 / 3;

	return baseSize;
}

/*
==================
Print
==================
*/
void idImage::Print() const {
	if ( precompressedFile ) {
		common->Printf( "P" );
	} else if ( generatorFunction ) {
		common->Printf( "F" );
	} else {
		common->Printf( " " );
	}

	switch ( type ) {
	case TT_2D:
		common->Printf( " " );
		break;
	case TT_3D:
		common->Printf( "3" );
		break;
	case TT_CUBIC:
		common->Printf( "C" );
		break;
	case TT_RECT:
		common->Printf( "R" );
		break;
	default:
		common->Printf( "<BAD TYPE:%i>", type );
		break;
	}

	common->Printf( "%4i %4i ",	uploadWidth, uploadHeight );

	switch( filter ) {
	case TF_DEFAULT:
		common->Printf( "dflt " );
		break;
	case TF_LINEAR:
		common->Printf( "linr " );
		break;
	case TF_NEAREST:
		common->Printf( "nrst " );
		break;
	default:
		common->Printf( "<BAD FILTER:%i>", filter );
		break;
	}

	switch ( internalFormat ) {
	case GL_INTENSITY8:
	case 1:
		common->Printf( "I     " );
		break;
	case 2:
	case GL_LUMINANCE8_ALPHA8:
		common->Printf( "LA    " );
		break;
	case 3:
		common->Printf( "RGB   " );
		break;
	case 4:
		common->Printf( "RGBA  " );
		break;
	case GL_LUMINANCE8:
		common->Printf( "L     " );
		break;
	case GL_ALPHA8:
		common->Printf( "A     " );
		break;
	case GL_RGBA8:
		common->Printf( "RGBA8 " );
		break;
	case GL_RGB8:
		common->Printf( "RGB8  " );
		break;
	case GL_R8:
		common->Printf( "R8    " );
		break;
	case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
		common->Printf( "DXT1  " );
		break;
	case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
		common->Printf( "DXT1A " );
		break;
	case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
		common->Printf( "DXT3  " );
		break;
	case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
		common->Printf( "DXT5  " );
		break;
	case GL_COMPRESSED_RGBA_BPTC_UNORM:
		common->Printf( "BC7  " );
		break;
	case GL_RGBA4:
		common->Printf( "RGBA4 " );
		break;
	case GL_RGB5:
		common->Printf( "RGB5  " );
		break;
	case GL_COLOR_INDEX8_EXT:
		common->Printf( "CI8   " );
		break;
	case GL_COLOR_INDEX:
		common->Printf( "CI    " );
		break;
	case GL_COMPRESSED_RGB_ARB:
		common->Printf( "RGBC  " );
		break;
	case GL_COMPRESSED_RGBA_ARB:
		common->Printf( "RGBAC " );
		break;
	case 0:
		common->Printf( "      " );
		break;
	default:
		common->Printf( "<BAD FORMAT:%i>", internalFormat );
		break;
	}

	switch ( repeat ) {
	case TR_REPEAT:
		common->Printf( "rept " );
		break;
	case TR_CLAMP_TO_ZERO:
		common->Printf( "zero " );
		break;
	case TR_CLAMP_TO_ZERO_ALPHA:
		common->Printf( "azro " );
		break;
	case TR_CLAMP:
		common->Printf( "clmp " );
		break;
	default:
		common->Printf( "<BAD REPEAT:%i>", repeat );
		break;
	}

	common->Printf( "%4ik ", StorageSize() / 1024 );

	common->Printf( " %s\n", imgName.c_str() );
}
