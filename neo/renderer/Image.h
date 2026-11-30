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

#ifndef __IMAGE_H__
#define __IMAGE_H__

#include "idlib/containers/List.h"
#include "framework/FileSystem.h"
#include "renderer/Material.h"
#include "renderer/qgl.h"

/*
====================================================================

IMAGE

idImage have a one to one correspondance with OpenGL textures.

No texture is ever used that does not have a corresponding idImage.

no code outside this unit should call any of these OpenGL functions:

qglGenTextures
qglDeleteTextures
qglBindTexture

qglTexParameter

qglTexImage
qglTexSubImage

qglCopyTexImage
qglCopyTexSubImage

qglEnable( GL_TEXTURE_* )
qglDisable( GL_TEXTURE_* )

====================================================================
*/

typedef enum {
	IS_UNLOADED,	// no gl texture number
	IS_PARTIAL,		// has a texture number and the low mip levels loaded
	IS_LOADED		// has a texture number and the full mip hierarchy
} imageState_t;

static const int	MAX_TEXTURE_LEVELS = 14;

// surface description flags
const unsigned int DDSF_CAPS           = 0x00000001l;
const unsigned int DDSF_HEIGHT         = 0x00000002l;
const unsigned int DDSF_WIDTH          = 0x00000004l;
const unsigned int DDSF_PITCH          = 0x00000008l;
const unsigned int DDSF_PIXELFORMAT    = 0x00001000l;
const unsigned int DDSF_MIPMAPCOUNT    = 0x00020000l;
const unsigned int DDSF_LINEARSIZE     = 0x00080000l;
const unsigned int DDSF_DEPTH          = 0x00800000l;

// pixel format flags
const unsigned int DDSF_ALPHAPIXELS    = 0x00000001l;
const unsigned int DDSF_FOURCC         = 0x00000004l;
const unsigned int DDSF_RGB            = 0x00000040l;
const unsigned int DDSF_RGBA           = 0x00000041l;

// our extended flags
const unsigned int DDSF_ID_INDEXCOLOR	= 0x10000000l;
const unsigned int DDSF_ID_MONOCHROME	= 0x20000000l;

// dwCaps1 flags
const unsigned int DDSF_COMPLEX         = 0x00000008l;
const unsigned int DDSF_TEXTURE         = 0x00001000l;
const unsigned int DDSF_MIPMAP          = 0x00400000l;

#define DDS_MAKEFOURCC(a, b, c, d) ((a) | ((b) << 8) | ((c) << 16) | ((d) << 24))

typedef struct {
	unsigned int dwSize;
	unsigned int dwFlags;
	unsigned int dwFourCC;
	unsigned int dwRGBBitCount;
	unsigned int dwRBitMask;
	unsigned int dwGBitMask;
	unsigned int dwBBitMask;
	unsigned int dwABitMask;
} ddsFilePixelFormat_t;

typedef struct
{
	unsigned int dwSize;
	unsigned int dwFlags;
	unsigned int dwHeight;
	unsigned int dwWidth;
	unsigned int dwPitchOrLinearSize;
	unsigned int dwDepth;
	unsigned int dwMipMapCount;
	unsigned int dwReserved1[11];
	ddsFilePixelFormat_t ddspf;
	unsigned int dwCaps1;
	unsigned int dwCaps2;
	unsigned int dwReserved2[3];
} ddsFileHeader_t;

// DG: additional header that's right behind the ddsFileHeader_t
//     ONLY IF ddsHeader.ddspf.dwFourCC == 'DX10'
// https://learn.microsoft.com/en-us/windows/win32/direct3ddds/dds-header-dxt10
typedef struct
{
	// https://learn.microsoft.com/en-us/windows/win32/api/dxgiformat/ne-dxgiformat-dxgi_format
	unsigned int dxgiFormat; // we only support DXGI_FORMAT_BC7_UNORM = 98;
	// we *could* probably support DXGI_FORMAT_BC1_UNORM = 71, DXGI_FORMAT_BC2_UNORM = 74, DXGI_FORMAT_BC3_UNORM = 77
	// and map that to the old S3TC stuff, but I hope that tools writing those formats
	// stick to just DX9-style ddsFileHeader_t to be more compatible?

	unsigned int resourceDimension; // 0: unknown, 2: Texture1D, 3: Texture2D, 4: Texture3D
	unsigned int miscFlag;   // 4 if 2D texture is cubemap, else 0
	unsigned int arraySize;  // number of elements in texture array
	unsigned int miscFlags2; // must be 0 for DX10, for DX11 has info about alpha channel (in lower 3 bits)
} ddsDXT10addHeader_t;


// increasing numeric values imply more information is stored
typedef enum {
	TD_MONO,				// DUDE: only the red channel is kept, stored uncompressed as R8 (baked AO maps); samples as (r,0,0,1)
	TD_SPECULAR,			// may be compressed, and always zeros the alpha channel
	TD_DIFFUSE,				// may be compressed
	TD_DEFAULT,				// will use compressed formats when possible
	TD_BUMP,				// may be compressed with 8 bit lookup
	TD_HIGH_QUALITY			// either 32 bit or a component format, no loss at all
} textureDepth_t;

typedef enum {
	TT_DISABLED,
	TT_2D,
	TT_3D,
	TT_CUBIC,
	TT_RECT
} textureType_t;

typedef enum {
	CF_2D,			// not a cube map
	CF_NATIVE,		// _px, _nx, _py, etc, directly sent to GL
	CF_CAMERA		// _forward, _back, etc, rotated and flipped as needed before sending to GL
} cubeFiles_t;

#define	MAX_IMAGE_NAME	256

// DUDE: the extents of an image's bright texels (RT emissive table). st rectangle [minST, maxST), mean linear RGB of
// the bright texels, their share of all texels; valid = at least one bright texel; entire = the rectangle spans
// (almost) the whole image (a plain light tile: no clipping needed).
typedef struct imageEmissiveExtents_s {
	float	minST[2], maxST[2];
	float	mean[3];
	float	coverage;
	bool	valid;
	bool	entire;
} imageEmissiveExtents_t;

// DUDE: what the source's alpha holds, sampled at load with averageColor (R_ImageStatsRGBA). An ORM / RMAO sidecar with
// a varying alpha carries a parallax height field there (docs/pbr-texture-maps.md); a plain RGB sidecar loads with
// alpha 255 and reads varies = false.
typedef struct imageAlphaStats_s {
	bool	varies;			// neither all 255 nor all 0 (SelectInternalFormat's needAlpha test)
	byte	plane;			// the level most of the image sits at (the mode of a smoothed alpha histogram): for a height,
							// the surface's main face, which parallax keeps on the polygon
} imageAlphaStats_t;

class idImage {
public:
				idImage();

	// Makes this image active on the current GL texture unit.
	// automatically enables or disables cube mapping or texture3D
	// May perform file loading if the image was not preloaded.
	// May start a background image read.
	void		Bind();

	// for use with fragment programs, doesn't change any enable2D/3D/cube states
	void		BindFragment();

	// deletes the texture object, but leaves the structure so it can be reloaded
	void		PurgeImage();

	// used by callback functions to specify the actual data
	// data goes from the bottom to the top line of the image, as OpenGL expects it
	// These perform an implicit Bind() on the current texture unit
	// FIXME: should we implement cinematics this way, instead of with explicit calls?
	void		GenerateImage( const byte *pic, int width, int height,
					   textureFilter_t filter, bool allowDownSize,
					   textureRepeat_t repeat, textureDepth_t depth );
	void		Generate3DImage( const byte *pic, int width, int height, int depth,
						textureFilter_t filter, bool allowDownSize,
						textureRepeat_t repeat, textureDepth_t minDepth );
	void		GenerateCubeImage( const byte *pic[6], int size,
						textureFilter_t filter, bool allowDownSize,
						textureDepth_t depth );

	void		CopyFramebuffer( int x, int y, int width, int height, bool useOversizedBuffer );

	void		CopyDepthbuffer( int x, int y, int width, int height, bool useOversizedBuffer );


	void		UploadScratch( const byte *pic, int width, int height );

	// just for resource tracking
	void		SetClassification( int tag );

	// estimates size of the GL image based on dimensions and storage type
	int			StorageSize() const;

	// print a one line summary of the image
	void		Print() const;

	// check for changed timestamp on disk and reload if necessary
	void		Reload( bool checkPrecompressed, bool force );

	void		AddReference()				{ refCount++; };

//==========================================================

	void		GetDownsize( int &scaled_width, int &scaled_height ) const;
	void		MakeDefault();	// fill with a grid pattern
	void		SetImageFilterAndRepeat() const;
	bool		ShouldImageBePartialCached();
	void		WritePrecompressedImage();
	bool		CheckPrecompressedImage( bool fullLoad );
	// DUDE: the read+validate half of CheckPrecompressedImage (allocates *dataOut with
	// R_StaticAlloc; caller frees). Split out so the parallel loader can read/inflate the
	// .dds on a worker and keep the GL upload (UploadPrecompressedImage) on the main thread.
	bool		ReadPrecompressedImage( byte **dataOut, int *lenOut );
	void		UploadPrecompressedImage( byte *data, int len, bool sampleStats = true );
	void		UploadPrecompressedImageRhi( const byte *data, int len, bool sampleStats );	// DUDE: the Vulkan half (BC blocks through the RHI)
	void		ActuallyLoadImage( bool checkForPrecompressed, bool fromBackEnd );
	void		StartBackgroundImageLoad();
	int			BitsForInternalFormat( int internalFormat ) const;
	void		UploadCompressedNormalMap( int width, int height, const byte *rgba, int mipLevel );
	GLenum		SelectInternalFormat( const byte **dataPtrs, int numDataPtrs, int width, int height,
									 textureDepth_t minimumDepth ) const;
	void		ImageProgramStringToCompressedFileName( const char *imageProg, char *fileName ) const;
	int			NumLevelsForImageSize( int width, int height ) const;

	// DUDE: parallel level load (r_parallelImageLoad, Vulkan backend). LoadImageCpu()
	// runs on a worker thread: it decodes the source and builds the RGBA8 mip pyramid
	// into parallelData, touching no GPU/GL state. UploadImageCpu() runs afterwards on
	// the main thread: it hands the pyramid to the RHI and frees parallelData. Split so
	// the CPU-heavy decode+mipmap work parallelizes while the (non-thread-safe) GPU
	// submit stays serial. Mirrors the Vulkan branch of ActuallyLoadImage/GenerateImage.
	bool		LoadImageCpu();
	bool		LoadImageCpuGL();		// DUDE: the GL3 non-.dds worker half (GenerateImage before its first GL call)
	int			VulkanBlockFormat( const byte *pic, int width, int height ) const;	// DUDE: the block format a compressing tier encodes this image in on Vulkan, -1 = none
	void		UploadImageCpu();
	// DUDE: a classic generator (_white, _fog, ...) is permanent: never purged, never level
	// loaded. One with a generatorCpu hook is LEVEL content (the parallax / tessellation
	// height fields): deferred past the material parse, purged and reloaded like a file
	// image, and produced on a worker thread when the level load is parallel.
	bool		IsPermanentGenerator( void ) const { return generatorFunction != NULL && generatorCpu == NULL; }

	// data commonly accessed is grouped here
	static const int TEXTURE_NOT_LOADED = -1;
	GLuint				texnum;					// gl texture binding, will be TEXTURE_NOT_LOADED if not loaded
	unsigned int		rhiHandle;				// DUDE Phase 4 M2: RHI image handle under the Vulkan
												// backend (0 = not uploaded); GL backends keep texnum
	bool				rhiCaptured;			// DUDE Phase 4 M5 (Vulkan): rhiHandle holds a real screen
												// capture. On GL "was it captured" is uploadWidth > 0, but
												// under Vulkan a demand-load can set uploadWidth first
	textureType_t		type;
	int					frameUsed;				// for texture usage in frame statistics
	int					bindCount;				// incremented each bind

	// background loading information
	idImage				*partialImage;			// shrunken, space-saving version
	bool				isPartialImage;			// true if this is pointed to by another image
	bool				backgroundLoadInProgress;	// true if another thread is reading the complete d3t file
	backgroundDownload_t	bgl;
	idImage *			bglNext;				// linked from tr.backgroundImageLoads

	// parameters that define this image
	idStr				imgName;				// game path, including extension (except for cube maps), may be an image program
	void				(*generatorFunction)( idImage *image );	// NULL for files
	bool				(*generatorCpu)( idImage *image, byte **pic, int *width, int *height );	// DUDE: level-asset generator's produce-pixels half, NULL otherwise (see IsPermanentGenerator)
	bool				allowDownSize;			// this also doubles as a don't-partially-load flag
	textureFilter_t		filter;
	textureRepeat_t		repeat;
	textureDepth_t		depth;
	cubeFiles_t			cubeFiles;				// determines the naming and flipping conventions for the six images

	bool				referencedOutsideLevelLoad;
	bool				levelLoadReferenced;	// for determining if it needs to be purged
	bool				precompressedFile;		// true when it was loaded from a .d3t file
	bool				defaulted;				// true if the default image was generated because a file couldn't be loaded
	ID_TIME_T				timestamp;				// the most recent of all images used in creation, for reloadImages command

	int					imageHash;				// for identical-image checking

	int					classification;			// just for resource profiling

	// data for listImages
	int					uploadWidth, uploadHeight, uploadDepth;	// after power of two, downsample, and MAX_TEXTURE_SIZE
	int					internalFormat;

	float				averageColor[3];		// DUDE: mean RGB (0..1) of the source pixels, sampled at GenerateImage; used to tint emissive GUI fill lights. Defaults to white.
	// DUDE RT emissive table (docs/rtx-emissive-triangles.md, the Q2RTX recipe): where the image's BRIGHT texels are -
	// the st rectangle enclosing them, their mean LINEAR colour and their share of the texels - sampled at load like
	// averageColor. glowExtents = texels above a low threshold (a glow map's lit part: an LED panel's LEDs). The table
	// clips an emissive triangle to the rectangle so the light covers only what glows.
	imageEmissiveExtents_t	glowExtents;
	imageAlphaStats_t	alphaStats;				// DUDE: what the alpha holds (imageAlphaStats_t), sampled at load
	ID_TIME_T			statsTimestamp;			// DUDE: the source timestamp averageColor / glowExtents were taken from (0 = none); a
												// same-source reload keeps them (R_ImageStatsCurrent)

	idImage				*cacheUsagePrev, *cacheUsageNext;	// for dynamic cache purging of old images

	idImage *			hashNext;				// for hash chains to speed lookup

	int					refCount;				// overall ref count

	// DUDE: parallel level load. Worker-built RGBA8 mip pyramid, handed to the main
	// thread for GPU upload. NULL except between LoadImageCpu() and UploadImageCpu().
	static const int	PARALLEL_MAX_LEVELS = 16;	// covers up to 32768px (log2)+1
	struct parallelLoad_t {
		// Vulkan: worker-decoded RGBA8 mip pyramid → CreateTexture2DPrebuilt on main
		byte *			levelData[PARALLEL_MAX_LEVELS];	// R_StaticAlloc'd, level 0 = base
		int				levelW[PARALLEL_MAX_LEVELS];
		int				levelH[PARALLEL_MAX_LEVELS];
		int				numLevels;
		int				width, height;					// base level dimensions
		// Vulkan at a compressing tier: the worker block-encoded the pyramid (VulkanBlockFormat /
		// R_CompressBcLevel); levelData then holds each level's blocks, levelBytes their sizes
		int				bcFormat;						// rhi::RHI::CompressedFormat, -1 = RGBA8 levels
		int				levelBytes[PARALLEL_MAX_LEVELS];
		// GL3: worker-read raw .dds bytes → UploadPrecompressedImage on main
		byte *			precompressedData;				// R_StaticAlloc'd, NULL if not a .dds load
		int				precompressedLen;
		// GL3 without a .dds: the worker ran GenerateImage's CPU half (LoadImageCpuGL) into the
		// pyramid above; main creates the texture and uploads the levels with this format
		bool			glPyramid;
		int				glInternalFormat;
		// GL3 non-.dds: worker can't replicate the GL decode path → main runs the serial load
		bool			needsSerial;
		bool			failed;							// decode failed → MakeDefault on main
		// DUDE: mean source RGB, sampled on the worker (GenerateImage's GL path does this inline;
		// the Vulkan paths return early, so we carry it here and copy it to averageColor on main)
		float			averageColor[3];
		bool			hasAverageColor;
		imageEmissiveExtents_t	glowExtents;		// DUDE: sampled on the worker beside averageColor
		imageAlphaStats_t	alphaStats;				// DUDE: likewise (idImage::alphaStats)
	};
	parallelLoad_t *	parallelData;
};

ID_INLINE idImage::idImage() {
	texnum = TEXTURE_NOT_LOADED;
	rhiHandle = 0;
	rhiCaptured = false;
	partialImage = NULL;
	type = TT_DISABLED;
	isPartialImage = false;
	frameUsed = 0;
	classification = 0;
	backgroundLoadInProgress = false;
	bgl.opcode = DLTYPE_FILE;
	bgl.f = NULL;
	bglNext = NULL;
	imgName[0] = '\0';
	generatorFunction = NULL;
	generatorCpu = NULL;		// DUDE: NULL = a classic (permanent) generator or a file
	allowDownSize = false;
	filter = TF_DEFAULT;
	repeat = TR_REPEAT;
	depth = TD_DEFAULT;
	cubeFiles = CF_2D;
	referencedOutsideLevelLoad = false;
	levelLoadReferenced = false;
	precompressedFile = false;
	defaulted = false;
	timestamp = 0;
	bindCount = 0;
	uploadWidth = uploadHeight = uploadDepth = 0;
	internalFormat = 0;
	averageColor[0] = averageColor[1] = averageColor[2] = 1.0f;
	memset( &glowExtents, 0, sizeof( glowExtents ) );
	alphaStats.varies = false;
	alphaStats.plane = 255;
	statsTimestamp = 0;
	cacheUsagePrev = cacheUsageNext = NULL;
	hashNext = NULL;
	refCount = 0;
	parallelData = NULL;
}


// data is RGBA
void	R_WriteTGA( const char *filename, const byte *data, int width, int height, bool flipVertical = false );
// data is 8 bit grayscale (TGA type 3; LoadTGA expands it to R = G = B, A = 255)
void	R_WriteGrayTGA( const char *filename, const byte *data, int width, int height, bool flipVertical = false );
// data is an 8 bit index into palette, which is RGB (no A)
void	R_WritePalTGA( const char *filename, const byte *data, const byte *palette, int width, int height, bool flipVertical = false );
// data is in top-to-bottom raster order unless flipVertical is set


class idImageManager {
public:
	void				Init();
	void				Shutdown();

	// If the exact combination of parameters has been asked for already, an existing
	// image will be returned, otherwise a new image will be created.
	// Be careful not to use the same image file with different filter / repeat / etc parameters
	// if possible, because it will cause a second copy to be loaded.
	// If the load fails for any reason, the image will be filled in with the default
	// grid pattern.
	// Will automatically resample non-power-of-two images and execute image programs if needed.
	idImage *			ImageFromFile( const char *name,
							 textureFilter_t filter, bool allowDownSize,
							 textureRepeat_t repeat, textureDepth_t depth, cubeFiles_t cubeMap = CF_2D );

	// look for a loaded image, whatever the parameters
	idImage *			GetImage( const char *name ) const;

	// The callback will be issued immediately, and later if images are reloaded or vid_restart
	// The callback function should call one of the idImage::Generate* functions to fill in the data
	idImage *			ImageFromFunction( const char *name, void (*generatorFunction)( idImage *image ));
	// DUDE: a generated image that is LEVEL content, not a permanent built-in: deferred past
	// the material parse to EndLevelLoad, purged when a level stops referencing it, and produced
	// on a worker thread by generatorCpu under r_parallelImageLoad (Vulkan). generatorFunction
	// stays the serial / reloadImages path and must upload the same pixels.
	idImage *			ImageFromLevelGenerator( const char *name, void (*generatorFunction)( idImage *image ),
							bool (*generatorCpu)( idImage *image, byte **pic, int *width, int *height ) );

	// called once a frame to allow any background loads that have been completed
	// to turn into textures.
	void				CompleteBackgroundImageLoads();

	// returns the number of bytes of image data bound in the previous frame
	int					SumOfUsedImages();

	// called each frame to allow some cvars to automatically force changes
	void				CheckCvars();

	// purges all the images before a vid_restart
	void				PurgeAllImages();

	// reloads all apropriate images after a vid_restart
	void				ReloadAllImages();

	// disable the active texture unit
	void				BindNull();

	// Mark all file based images as currently unused,
	// but don't free anything.  Calls to ImageFromFile() will
	// either mark the image as used, or create a new image without
	// loading the actual data.
	// Called only by renderSystem::BeginLevelLoad
	void				BeginLevelLoad();

	// Free all images marked as unused, and load all images that are necessary.
	// This architecture prevents us from having the union of two level's
	// worth of data present at one time.
	// Called only by renderSystem::EndLevelLoad
	void				EndLevelLoad();

	// used to clear and then write the dds conversion batch file
	void				StartBuild();
	void				FinishBuild( bool removeDups = false );
	void				AddDDSCommand( const char *cmd );

	void				PrintMemInfo( MemInfo_t *mi );

	// cvars
	static idCVar		image_roundDown;			// round bad sizes down to nearest power of two
	static idCVar		image_colorMipLevels;		// development aid to see texture mip usage
	static idCVar		image_downSize;				// controls texture downsampling
	static idCVar		image_useCompression;		// 0 = force everything to high quality 1 = compress with S3TC (DXT) 2 = compress with BPTC if possible
	static idCVar		image_filter;				// changes texture filtering on mipmapped images
	static idCVar		image_anisotropy;			// set the maximum texture anisotropy if available
	static idCVar		image_lodbias;				// change lod bias on mipmapped images
	static idCVar		image_useAllFormats;		// allow alpha/intensity/luminance/luminance+alpha
	static idCVar		image_usePrecompressedTextures;	// use .dds files if present
	static idCVar		image_writePrecompressedTextures; // write .dds files if necessary
	static idCVar		image_writeNormalTGA;		// debug tool to write out .tgas of the final normal maps
	static idCVar		image_writeNormalTGAPalletized;		// debug tool to write out palletized versions of the final normal maps
	static idCVar		image_writeTGA;				// debug tool to write out .tgas of the non normal maps
	static idCVar		image_useNormalCompression;	// 1 = use 256 color compression for normal maps if available, 2 = use rxgb compression
	static idCVar		image_useOffLineCompression; // will write a batch file with commands for the offline compression
	static idCVar		image_preload;				// if 0, dynamically load all images
	static idCVar		image_cacheMinK;			// maximum K of precompressed files to read at specification time,
													// the remainder will be dynamically cached
	static idCVar		image_cacheMegs;			// maximum bytes set aside for temporary loading of full-sized precompressed images
	static idCVar		image_useCache;				// 1 = do background load image caching
	static idCVar		image_showBackgroundLoads;	// 1 = print number of outstanding background loads
	static idCVar		image_forceDownSize;		// allows the ability to force a downsize
	static idCVar		image_downSizeSpecular;		// downsize specular
	static idCVar		image_downSizeSpecularLimit;// downsize specular limit
	static idCVar		image_downSizeBump;			// downsize bump maps
	static idCVar		image_downSizeBumpLimit;	// downsize bump limit
	static idCVar		image_ignoreHighQuality;	// ignore high quality on materials
	static idCVar		image_downSizeLimit;		// downsize diffuse limit

	// built-in images
	idImage *			defaultImage;
	idImage *			flatNormalMap;				// 128 128 255 in all pixels
	idImage *			ambientNormalMap;			// tr.ambientLightVector encoded in all pixels
	idImage *			rampImage;					// 0-255 in RGBA in S
	idImage *			alphaRampImage;				// 0-255 in alpha, 255 in RGB
	idImage *			alphaNotchImage;			// 2x1 texture with just 1110 and 1111 with point sampling
	idImage *			whiteImage;					// full of 0xff
	idImage *			blackImage;					// full of 0x00
	idImage *			normalCubeMapImage;			// cube map to normalize STR into RGB
	idImage *			noFalloffImage;				// all 255, but zero clamped
	idImage *			screenFalloffImage;			// DUDE: brightest at its start, easing to 0 (a weapon screen's light, #28)
	idImage *			fogImage;					// increasing alpha is denser fog
	idImage *			fogEnterImage;				// adjust fogImage alpha based on terminator plane
	idImage *			cinematicImage;
	idImage *			scratchImage;
	idImage *			scratchImage2;
	idImage *			accumImage;
	idImage *			currentRenderImage;			// for SS_POST_PROCESS shaders
	idImage *			portalSkyImage;				// DUDE: the portal sky subview's capture (R_PortalSkyRender)
	idImage *			preyGlowSceneImage;			// DUDE: Prey's glow overlay: the scene under the glow-only view
	idImage *			preyGlowImage;				// DUDE: ... and that glow-only view (RB_RHI_PreyGlowOverlay)
	idImage *			scratchCubeMapImage;
	idImage *			specularTableImage;			// 1D intensity texture with our specular function
	idImage *			specular2DTableImage;		// 2D intensity texture with our specular function with variable specularity
	idImage *			borderClampImage;			// white inside, black outside


	idImage *			currentDepthImage;			// #3877. Allow shaders to access scene depth
	idImage *			worldDepthImage;			// DUDE ReSTIR DI: scene depth captured BEFORE the view weapon is drawn (world only)

	//--------------------------------------------------------

	idImage *			AllocImage( const char *name );
	void				SetNormalPalette();
	void				ChangeTextureFilter();

	idList<idImage*>	images;
	idStrList			ddsList;
	idHashIndex			ddsHash;

	bool				insideLevelLoad;			// don't actually load images now

	byte				originalToCompressed[256];	// maps normal maps to 8 bit textures
	byte				compressedPalette[768];		// the palette that normal maps use

	// default filter modes for images
	GLenum				textureMinFilter;
	GLenum				textureMaxFilter;
	float				textureAnisotropy;
	float				textureLODBias;

	idImage *			imageHashTable[FILE_HASH_SIZE];

	idImage *			backgroundImageLoads;		// chain of images that have background file loads active
	idImage				cacheLRU;					// head/tail of doubly linked list
	int					totalCachedImageSize;		// for determining when something should be purged

	int	numActiveBackgroundImageLoads;
	const static int MAX_BACKGROUND_IMAGE_LOADS = 8;
};

extern idImageManager	*globalImages;		// pointer to global list for the rest of the system

int MakePowerOfTwo( int num );
bool R_DecodeDDSLevelRGBA( const byte *blocks, int w, int h, unsigned int fourCC, byte *out );	// DUDE: Image_files.cpp
int  R_BcLevelBytes( int format, int w, int h );												// DUDE: Image_compress.cpp (format = rhi::RHI::CompressedFormat)
bool R_CompressBcLevel( int format, const byte *rgba, int w, int h, byte *out );				// DUDE: Image_compress.cpp

/*
====================================================================

IMAGEPROCESS

FIXME: make an "imageBlock" type to hold byte*,width,height?
====================================================================
*/

byte *R_Dropsample( const byte *in, int inwidth, int inheight,
							int outwidth, int outheight );
byte *R_ResampleTexture( const byte *in, int inwidth, int inheight,
							int& outwidth, int& outheight );
byte *R_MipMapWithAlphaSpecularity( const byte *in, int width, int height );
byte *R_MipMap( const byte *in, int width, int height, bool preserveBorder );
byte *R_MipMap3D( const byte *in, int width, int height, int depth, bool preserveBorder );

// these operate in-place on the provided pixels
void R_SetBorderTexels( byte *inBase, int width, int height, const byte border[4] );
void R_SetBorderTexels3D( byte *inBase, int width, int height, int depth, const byte border[4] );
void R_BlendOverTexture( byte *data, int pixelCount, const byte blend[4] );
void R_HorizontalFlip( byte *data, int width, int height );
void R_VerticalFlip( byte *data, int width, int height );
void R_RotatePic( byte *data, int width );

/*
====================================================================

IMAGEFILES

====================================================================
*/

void R_LoadImage( const char *name, byte **pic, int *width, int *height, ID_TIME_T *timestamp, bool makePowerOf2 );
// pic is in top to bottom raster format
bool R_LoadCubeImages( const char *cname, cubeFiles_t extensions, byte *pic[6], int *size, ID_TIME_T *timestamp );

/*
====================================================================

IMAGEPROGRAM

====================================================================
*/

void R_LoadImageProgram( const char *name, byte **pic, int *width, int *height, ID_TIME_T *timestamp, textureDepth_t *depth = NULL );
// DUDE: after a timestamp-only load (pic == NULL): the length of the file R_LoadImage found (this thread), and the
// summed lengths of every file a timestamp-only R_LoadImageProgram touched (this thread) - a content signature for
// the height-field cache, since files inside a pak report timestamp 0
int R_LastImageFileLength( void );
unsigned int R_LastImageProgramBytes( void );
// DUDE: the parallel image load's worker phase timers (CPU seconds summed over the threads; Image_load.cpp)
void R_ImageWorkerTimersReset( void );
void R_ImageWorkerTimersGet( float &sourceSec, float &generatorSec, float &statsSec, float &mipsSec, float &encodeSec );
const char *R_ParsePastImageProgram( idLexer &src );

// DUDE: build a parallax height image by integrating a bump stage's combined normal-map
// program into a scalar height field (docs/parallax.md). NULL if the program is empty.
idImage *R_CreateParallaxHeightImage( const char *bumpProgram );

// DUDE: build the SIGNED height image tessellation displaces with (docs/tessellation.md).
// Prefers the authored `_h` the bump was baked from; falls back to integrating the height
// out of the combined normal map. Re-centred so 0.5 is the flat level in every material.
// NULL only when neither source is usable.
idImage *R_CreateTessHeightImage( const char *bumpProgram, const char *authoredHeight );

// DUDE: 1x1 mid-grey "no height data" image; (h - 0.5) == 0 => PN smoothing, no displacement.
idImage *R_TessFlatHeightImage( void );

// DUDE: drop the cached flat-height pointer; MUST be called wherever idImage objects
// are destroyed (idImageManager::Shutdown) or the cache dangles across a vid_restart.
void R_TessFlatHeightForget( void );

// DUDE: the same pixels the tess height image uploads, for CPU-side sampling (the
// r_tessDeform pre-deform path, which must match dudeTessDisplace). Caller R_StaticFree()s *pic.
bool R_TessHeightPixelsForImage( const idImage *image, byte **pic, int *w, int *h );
// DUDE: the height-field cache (Image_program.cpp): the fields solved on worker threads are written by the main
// thread after they join; the hits / misses since the last call, for the load report
void R_HeightFieldCacheFlush( void );
void R_HeightFieldCacheStats( int &hits, int &misses );

#endif
