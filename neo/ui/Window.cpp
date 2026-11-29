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
#include "idlib/containers/HashTable.h"
#include "framework/UsercmdGen.h"
#include "framework/KeyInput.h"
#include "ui/DeviceContext.h"
#include "renderer/Image.h"
#include "ui/UserInterfaceLocal.h"
#include "ui/EditWindow.h"
#include "ui/ChoiceWindow.h"
#include "ui/SliderWindow.h"
#include "ui/BindWindow.h"
#include "ui/ListWindow.h"
#include "ui/RenderWindow.h"
#include "ui/MarkerWindow.h"
#include "ui/FieldWindow.h"
#include "ui/GameSSDWindow.h"
#include "ui/GameBearShootWindow.h"
#include "ui/GameBustOutWindow.h"
//  gui editor is more integrated into the window now
#include "tools/guied/GEWindowWrapper.h"

#include "ui/Window.h"
#include "framework/GameTitle.h"

/*
================
DUDE: Prey (2006) GUIs under DUDE's parser (docs/prey-port.md P1; the real window types are P4)

Prey's GUIs use window types DUDE does not have yet (buttonDef, superWindowDef, ...), event
blocks of those types (onTabActivate, onSliderChange, ...) and comma-separated values on
their properties. Doom 3's parser would read each of these as one-token user variables and
lose its place, so for the Prey title only: Prey's window types parse as plain windowDefs,
unknown "onSomething { ... }" blocks are skipped, and an unknown property keeps its whole
comma-separated value. Each case is reported once per name; tools/prey/prey_gui_census.py
lists every one offline. Doom 3 and Quake 4 parse exactly as before.
================
*/
static bool Gui_IsPreyTitle( void ) {
	return GameTitle::Get().title == GAME_TITLE_PREY;
}

// DUDE: Prey's full-screen weapon overlays, drawn for 4:3 and stretched on a wider screen (retail
// too): with the 4:3 fixes for widescreen mode (r_scaleMenusTo43) they are fitted to 4:3 like its
// menus, and a window covering the whole overlay (its backdrop: the rifle's scan lines and turning
// ring) is drawn over the whole screen with its texture widened, not stretched (the fitted-backdrop branch in DrawBackground)
extern idCVar r_scaleMenusTo43;

static const char *preyFit43Overlays[] = {
	"guis/weapons/sniperoverlay.gui",	// the rifle's zoom (weapon_rifle.def gui_zoomOverlay)
};

static bool Gui_IsPreyFit43Overlay( const idUserInterfaceLocal *gui ) {
	if ( !Gui_IsPreyTitle() || gui == NULL || !r_scaleMenusTo43.GetBool() ) {
		return false;
	}
	for ( int i = 0; i < (int)( sizeof( preyFit43Overlays ) / sizeof( preyFit43Overlays[0] ) ); i++ ) {
		if ( !idStr::Icmp( gui->GetSourceFile(), preyFit43Overlays[i] ) ) {
			return true;
		}
	}
	return false;
}

// Prey window types drawn as windowDefs until P4 implements them
static const char *preyStandInWindowTypes[] = {
	"buttonDef", "superWindowDef", "tabContainerDef", "tabDef", "creditDef", "splineDef", "keyDef", "bindKeyDef"
};
static const int NUM_PREY_STANDIN_WINDOW_TYPES = sizeof( preyStandInWindowTypes ) / sizeof( preyStandInWindowTypes[0] );

// the PREY_WIN_* of a Prey window type keyword (Window.h), PREY_WIN_NONE for anything else or another title
static int Gui_PreyWindowTypeOf( const char *token ) {
	if ( !Gui_IsPreyTitle() ) {
		return idWindow::PREY_WIN_NONE;
	}
	for ( int i = 0; i < NUM_PREY_STANDIN_WINDOW_TYPES; i++ ) {
		if ( idStr::Icmp( token, preyStandInWindowTypes[i] ) == 0 ) {
			return i + 1;
		}
	}
	return idWindow::PREY_WIN_NONE;
}

// a Prey window's material property ("leftMat" ...): NULL when the window has none
static const idMaterial *Gui_PreyMaterial( idWindow *win, const char *name ) {
	idWinVar *var = win->GetWinVarByName( name, false );
	if ( var == NULL || var->c_str() == NULL || var->c_str()[0] == '\0' ) {
		return NULL;
	}
	return declManager->FindMaterial( var->c_str() );
}

// a Prey colour property kept as a value list ("1 , 1 , 1 , 1"): false when the window has none
static bool Gui_PreyColor( idWindow *win, const char *name, idVec4 &out ) {
	idWinVar *var = win->GetWinVarByName( name, false );
	if ( var == NULL || var->c_str() == NULL ) {
		return false;
	}
	idStr list = var->c_str();
	list.Replace( ",", " " );
	float c[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	if ( sscanf( list.c_str(), "%f %f %f %f", &c[0], &c[1], &c[2], &c[3] ) < 3 ) {
		return false;
	}
	out.Set( c[0], c[1], c[2], c[3] );
	return true;
}

// a material showing Prey's still of the game (_menushot, idSessionLocal::StartMenu)
static bool Gui_ShowsMenuStill( const idMaterial *mat ) {
	for ( int i = 0; mat != NULL && i < mat->GetNumStages(); i++ ) {
		const idImage *image = mat->GetStage( i )->texture.image;
		if ( image != NULL && image->imgName.Icmp( "_menushot" ) == 0 ) {
			return true;
		}
	}
	return false;
}

// a material showing one of DUDE's 21:9 recaptures of Prey's loading pictures (com_preyWideLoading,
// guis/assets/loading/wide/<map>, tools/prey/capture-wide-loading.sh); the session puts the picture's
// own shape in the GUI's "imageAspect" (from its file), this when it gives none
static const float PREY_WIDE_LOADING_ASPECT = 21.0f / 9.0f;
static bool Gui_ShowsWideLoading( const idMaterial *mat ) {
	for ( int i = 0; mat != NULL && i < mat->GetNumStages(); i++ ) {
		const idImage *image = mat->GetStage( i )->texture.image;
		if ( image != NULL && image->imgName.IcmpPrefixPath( "guis/assets/loading/wide/" ) == 0 ) {
			return true;
		}
	}
	return false;
}

// a save's own screenshot (savegames/<name>.tga): taken at the screen's shape (idSessionLocal::SaveGame's
// 320x240 virtual crop is the whole screen's shape in pixels), so a 16:9 screen saves a 16:9 picture
static bool Gui_ShowsSaveShot( const idMaterial *mat ) {
	for ( int i = 0; mat != NULL && i < mat->GetNumStages(); i++ ) {
		const idImage *image = mat->GetStage( i )->texture.image;
		if ( image != NULL && image->imgName.IcmpPrefixPath( "savegames/" ) == 0 ) {
			return true;
		}
	}
	return false;
}

// the numbers of a Prey value-list property ("tabMargins 40, 0"): how many were read, 0 when the
// window has none; out[] keeps its values past them
static int Gui_PreyNumbers( idWindow *win, const char *name, float *out, int max ) {
	idWinVar *var = win->GetWinVarByName( name, false );
	if ( var == NULL || var->c_str() == NULL ) {
		return 0;
	}
	idStr list = var->c_str();
	list.Replace( ",", " " );
	const char *p = list.c_str();
	int count = 0;
	while ( count < max ) {
		char *next;
		const float value = (float)strtod( p, &next );
		if ( next == p ) {
			break;
		}
		out[count++] = value;
		p = next;
	}
	return count;
}

// a Prey window's art in three pieces along a strip: start edge pieces deep from the start, middle
// stretched over the rest, end at the far edge (start mirrored when there is no end). Left to right,
// or top to bottom when vertical. Shared by buttonDef and the tab buttons of tabContainerDef.
static void Gui_DrawPreyPieces( idDeviceContext *dc, const idRectangle &r, bool vertical, float edge,
		const idMaterial *start, const idMaterial *middle, const idMaterial *end, const idVec4 &color ) {
	const float length = vertical ? r.h : r.w;
	const float first = ( start != NULL ) ? idMath::ClampFloat( 0.0f, length, edge ) : 0.0f;
	const float last = ( end != NULL || start != NULL ) ? idMath::ClampFloat( 0.0f, length - first, edge ) : 0.0f;
	const float rest = length - first - last;
	if ( vertical ) {
		if ( first > 0.0f ) {
			dc->DrawMaterial( r.x, r.y, r.w, first, start, color );
		}
		if ( rest > 0.0f && middle != NULL ) {
			dc->DrawMaterial( r.x, r.y + first, r.w, rest, middle, color );
		}
		if ( last > 0.0f ) {
			if ( end != NULL ) {
				dc->DrawMaterial( r.x, r.y + r.h - last, r.w, last, end, color );
			} else {
				dc->DrawMaterial( r.x, r.y + r.h - last, r.w, -last, start, color );
			}
		}
		return;
	}
	if ( first > 0.0f ) {
		dc->DrawMaterial( r.x, r.y, first, r.h, start, color );
	}
	if ( rest > 0.0f && middle != NULL ) {
		dc->DrawMaterial( r.x + first, r.y, rest, r.h, middle, color );
	}
	if ( last > 0.0f ) {
		if ( end != NULL ) {
			dc->DrawMaterial( r.x + r.w - last, r.y, last, r.h, end, color );
		} else {
			dc->DrawMaterial( r.x + r.w - last, r.y, -last, r.h, start, color );
		}
	}
}

static bool Gui_PreyStandInWindowType( const char *token, const idUserInterfaceLocal *gui ) {
	static bool reported[NUM_PREY_STANDIN_WINDOW_TYPES];
	if ( !Gui_IsPreyTitle() ) {
		return false;
	}
	for ( int i = 0; i < NUM_PREY_STANDIN_WINDOW_TYPES; i++ ) {
		if ( idStr::Icmp( token, preyStandInWindowTypes[i] ) == 0 ) {
			const int type = i + 1;		// PREY_WIN_*
			const bool drawnYet = type == idWindow::PREY_WIN_BUTTON || type == idWindow::PREY_WIN_SUPERWINDOW ||
				type == idWindow::PREY_WIN_TABCONTAINER || type == idWindow::PREY_WIN_TAB ||
				type == idWindow::PREY_WIN_KEY || type == idWindow::PREY_WIN_BINDKEY ||
				type == idWindow::PREY_WIN_CREDIT || type == idWindow::PREY_WIN_SPLINE;
			if ( !reported[i] && !drawnYet ) {
				reported[i] = true;
				common->Printf( "GUI %s: Prey window type '%s' drawn as a windowDef (docs/prey-port.md P4)\n",
					gui != NULL ? gui->GetSourceFile() : "?", preyStandInWindowTypes[i] );
			}
			return true;
		}
	}
	return false;
}

// An event block this window type does not know ("onTabActivate { ... }"): skipped whole
static bool Gui_SkipPreyEventBlock( const char *token, idParser *src, const idUserInterfaceLocal *gui ) {
	static idStrList reported;
	if ( !Gui_IsPreyTitle() || idStr::Icmpn( token, "on", 2 ) != 0 ) {
		return false;
	}
	idToken brace;
	if ( !src->ReadToken( &brace ) ) {
		return false;
	}
	if ( brace != "{" ) {
		src->UnreadToken( &brace );
		return false;
	}
	src->SkipBracedSection( false );
	idStr name = token;
	name.ToLower();
	if ( reported.FindIndex( name ) < 0 ) {
		reported.Append( name );
		common->Printf( "GUI %s: Prey event '%s' not implemented, its script is skipped (docs/prey-port.md P4)\n",
			gui != NULL ? gui->GetSourceFile() : "?", token );
	}
	return true;
}

// Appends the ", value, value" that follows an unknown property's first value: "margins 25, 25, 7, 0"
static void Gui_ReadPreyValueList( idParser *src, idStr &value, const char *name, const idUserInterfaceLocal *gui ) {
	static idStrList reported;
	if ( !Gui_IsPreyTitle() ) {
		return;
	}
	bool isList = false;
	idToken tok;
	while ( src->ReadToken( &tok ) ) {
		if ( tok != "," || tok.type != TT_PUNCTUATION ) {		// a quoted "," is a value, not a separator
			src->UnreadToken( &tok );
			break;
		}
		if ( !src->ReadToken( &tok ) ) {
			break;
		}
		idStr item = tok;
		if ( tok == "-" && tok.type == TT_PUNCTUATION && src->ReadToken( &tok ) ) {	// the lexer splits a negative number
			item += tok;
		}
		value += " ";
		value += item;
		isList = true;
	}
	// the value lists DUDE reads (P4); any other is noted once
	static const char *read[] = {
		"margins", "cornersize", "edgesize", "sepcolor", "tabmargins", "seperatorlines", "activecolor",
		"hovermatcolor", "hoverbordercolor", "focuscolor", "groupcolor"
	};
	for ( int i = 0; i < (int)( sizeof( read ) / sizeof( read[0] ) ) && isList; i++ ) {
		if ( idStr::Icmp( name, read[i] ) == 0 ) {
			return;
		}
	}
	if ( isList && reported.FindIndex( name ) < 0 ) {
		reported.Append( name );
		common->Printf( "GUI %s: Prey property '%s' kept as a value list (docs/prey-port.md P4)\n",
			gui != NULL ? gui->GetSourceFile() : "?", name );
	}
}

bool idWindow::registerIsTemporary[MAX_EXPRESSION_REGISTERS];		// statics to assist during parsing
//float idWindow::shaderRegisters[MAX_EXPRESSION_REGISTERS];
//wexpOp_t idWindow::shaderOps[MAX_EXPRESSION_OPS];

idCVar idWindow::gui_debug( "gui_debug", "0", CVAR_GUI | CVAR_BOOL, "" );
idCVar idWindow::gui_edit( "gui_edit", "0", CVAR_GUI | CVAR_BOOL, "" );
//#modified-fva; BEGIN
idCVar cst_hudAdjustAspect("cst_hudAdjustAspect", "1", CVAR_GUI | CVAR_BOOL | CVAR_ARCHIVE, "adjust the HUD's aspect when the screen aspect ratio isn't 4:3");
//#modified-fva; END

extern idCVar r_skipGuiShaders;		// 1 = don't render any gui elements on surfaces
extern idCVar r_scaleMenusTo43;

//  made RegisterVars a member of idWindow
const idRegEntry idWindow::RegisterVars[] = {
	{ "forecolor", idRegister::VEC4 },
	{ "hovercolor", idRegister::VEC4 },
	{ "backcolor", idRegister::VEC4 },
	{ "bordercolor", idRegister::VEC4 },
	{ "rect", idRegister::RECTANGLE },
	{ "matcolor", idRegister::VEC4 },
	{ "scale", idRegister::VEC2 },
	{ "translate", idRegister::VEC2 },
	{ "rotate", idRegister::FLOAT },
	{ "textscale", idRegister::FLOAT },
	{ "visible", idRegister::BOOL },
	{ "noevents", idRegister::BOOL },
	{ "text", idRegister::STRING },
	{ "background", idRegister::STRING },
	{ "runscript", idRegister::STRING },
	{ "varbackground", idRegister::STRING },
	{ "cvar", idRegister::STRING },
	{ "choices", idRegister::STRING },
	{ "choiceVar", idRegister::STRING },
	{ "bind", idRegister::STRING },
	//#modified-fva; BEGIN - FIXME: why not at the end of the list?
	{ "cstLayer", idRegister::INT },
	{ "cstPseudoBit", idRegister::INT },
	{ "cstResetScrollbar", idRegister::BOOL },
	{ "cstWriteTop", idRegister::BOOL },
	{ "cstAnchor", idRegister::INT },
	{ "cstAnchorTo", idRegister::INT },
	{ "cstAnchorFactor", idRegister::FLOAT },
	//#modified-fva; END
	{ "modelRotate", idRegister::VEC4 },
	{ "modelOrigin", idRegister::VEC4 },
	{ "lightOrigin", idRegister::VEC4 },
	{ "lightColor", idRegister::VEC4 },
	{ "viewOffset", idRegister::VEC4 },
	{ "hideCursor", idRegister::BOOL}
};

const int idWindow::NumRegisterVars = sizeof(RegisterVars) / sizeof(idRegEntry);

const char *idWindow::ScriptNames[] = {
	"onMouseEnter",
	"onMouseExit",
	"onAction",
	"onActivate",
	"onDeactivate",
	"onESC",
	"onEvent",
	"onTrigger",
	"onActionRelease",
	"onEnter",
	"onEnterRelease",
	// DUDE: Quake 4 GUI events (see the ON_BACKACTION enum)
	"onBackAction",
	"onTabRelease",
	"onInit",
	// DUDE: Prey GUI events (see the ON_TABACTIVATE enum)
	"onTabActivate",
	"onSliderChange",
	"onStartup",
	"onMaxChars"
};

/*
================
idWindow::CommonInit
================
*/
void idWindow::CommonInit() {
	childID = 0;
	preyWindowType = PREY_WIN_NONE;
	preyActiveTab = -1;
	preyTextEffectStart = -1;
	preyCreditArmed = false;
	preyShearRegs[0] = preyShearRegs[1] = -1;
	preyCursorSet = false;
	flags = 0;
	lastTimeRun = 0;
	origin.Zero();
	fontNum = 0;
	timeLine = -1;
	xOffset = yOffset = 0.0;
	cursor = 0;
	forceAspectWidth = 640;
	forceAspectHeight = 480;
	matScalex = 1;
	matScaley = 1;
	borderSize = 0;
	noTime = false;
	visible = true;
	textAlign = 0;
	textAlignx = 0;
	textAligny = 0;
	noEvents = false;
	rotate = 0;
	shear.Zero();
	textScale = 0.35f;
	textSpacing = 0.0f;
	textStyle = 0.0f;
	backColor.Zero();
	foreColor = idVec4(1, 1, 1, 1);
	hoverColor = idVec4(1, 1, 1, 1);
	matColor = idVec4(1, 1, 1, 1);
	borderColor.Zero();
	background = NULL;
	backGroundName = "";
	focusedChild = NULL;
	captureChild = NULL;
	overChild = NULL;
	parent = NULL;
	saveOps = NULL;
	saveRegs = NULL;
	timeLine = -1;
	textShadow = 0;
	hover = false;

	for (int i = 0; i < SCRIPT_COUNT; i++) {
		scripts[i] = NULL;
	}

	hideCursor = false;

	//#modified-fva; BEGIN
	cstAnchor = idDeviceContext::CST_ANCHOR_NONE;
	cstAnchorTo = idDeviceContext::CST_ANCHOR_NONE;
	cstAnchorFactor = 0.0f;
	cstNoClipBackground = false;
	//#modified-fva; END
	cstCursorCentered = false;
}

/*
================
idWindow::Size
================
*/
size_t idWindow::Size() {
	int c = children.Num();
	int sz = 0;
	for (int i = 0; i < c; i++) {
		sz += children[i]->Size();
	}
	sz += sizeof(*this) + Allocated();
	return sz;
}

/*
================
idWindow::Allocated
================
*/
size_t idWindow::Allocated() {
	int i, c;
	int sz = name.Allocated();
	sz += text.Size();
	sz += backGroundName.Size();

	c = definedVars.Num();
	for (i = 0; i < c; i++) {
		sz += definedVars[i]->Size();
	}

	for (i = 0; i < SCRIPT_COUNT; i++) {
		if (scripts[i]) {
			sz += scripts[i]->Size();
		}
	}
	c = timeLineEvents.Num();
	for (i = 0; i < c; i++) {
		sz += timeLineEvents[i]->Size();
	}

	c = namedEvents.Num();
	for (i = 0; i < c; i++) {
		sz += namedEvents[i]->Size();
	}

	c = drawWindows.Num();
	for (i = 0; i < c; i++) {
		if (drawWindows[i].simp) {
			sz += drawWindows[i].simp->Size();
		}
	}

	return sz;
}

/*
================
idWindow::idWindow
================
*/
idWindow::idWindow(idUserInterfaceLocal *ui) {
	dc = NULL;
	gui = ui;
	CommonInit();
}

/*
================
idWindow::idWindow
================
*/
idWindow::idWindow(idDeviceContext *d, idUserInterfaceLocal *ui) {
	dc = d;
	gui = ui;
	CommonInit();
}

/*
================
idWindow::CleanUp
================
*/
void idWindow::CleanUp() {
	int i, c = drawWindows.Num();
	for (i = 0; i < c; i++) {
		delete drawWindows[i].simp;
	}

	// ensure the register list gets cleaned up
	regList.Reset ( );

	// Cleanup the named events
	namedEvents.DeleteContents(true);

	// Cleanup the operations and update vars
	// (if it is not fixed, orphane register references are possible)
	ops.Clear();
	updateVars.Clear();

	drawWindows.Clear();
	children.DeleteContents(true);
	definedVars.DeleteContents(true);
	timeLineEvents.DeleteContents(true);
	for (i = 0; i < SCRIPT_COUNT; i++) {
		delete scripts[i];
	}
	CommonInit();
}

/*
================
idWindow::~idWindow
================
*/
idWindow::~idWindow() {
	CleanUp();
}

/*
================
idWindow::Move
================
*/
void idWindow::Move(float x, float y) {
	idRectangle rct = rect;
	rct.x = x;
	rct.y = y;
	idRegister *reg = RegList()->FindReg("rect");
	if (reg) {
		reg->Enable(false);
	}
	rect = rct;
}

/*
================
idWindow::SetFont
================
*/
void idWindow::SetFont() {
	dc->SetFont(fontNum);
}

/*
================
idWindow::GetMaxCharHeight
================
*/
float idWindow::GetMaxCharHeight() {
	SetFont();
	return dc->MaxCharHeight(textScale);
}

/*
================
idWindow::GetMaxCharWidth
================
*/
float idWindow::GetMaxCharWidth() {
	SetFont();
	return dc->MaxCharWidth(textScale);
}

/*
================
idWindow::Draw
================
*/
void idWindow::Draw( int time, float x, float y ) {
	if ( text.Length() == 0 ) {
		return;
	}
	if ( preyWindowType == PREY_WIN_TAB ) {
		return;		// DUDE: a Prey tabDef's text is its tab's label, which its container draws
	}
	if ( preyTextEffectStart >= 0 && DrawPreySplineText() ) {
		return;		// DUDE: a Prey credit's text still flying in
	}
	// DUDE: shadow (Doom 3), textStyle + textSpacing (Quake 4); identical to the old code
	// for Doom 3 windows (style and spacing 0)
	dc->DrawWindowText( text, textScale, textAlign, foreColor, textRect, !( flags & WIN_NOWRAP ), textShadow, (int)textStyle, textSpacing );

	if ( gui_edit.GetBool() ) {
		dc->EnableClipping( false );
		dc->DrawText( va( "x: %i  y: %i", ( int )rect.x(), ( int )rect.y() ), 0.25, 0, dc->colorWhite, idRectangle( rect.x(), rect.y() - 15, 100, 20 ), false );
		dc->DrawText( va( "w: %i  h: %i", ( int )rect.w(), ( int )rect.h() ), 0.25, 0, dc->colorWhite, idRectangle( rect.x() + rect.w(), rect.w() + rect.h() + 5, 100, 20 ), false );
		dc->EnableClipping( true );
	}

}

/*
================
idWindow::BringToTop
================
*/
void idWindow::BringToTop(idWindow *w) {

	if (w && !(w->flags & WIN_MODAL)) {
		return;
	}

	int c = children.Num();
	for (int i = 0; i < c; i++) {
		if (children[i] == w) {
			// this is it move from i - 1 to 0 to i to 1 then shove this one into 0
			for (int j = i+1; j < c; j++) {
				children[j-1] = children[j];
			}
			children[c-1] = w;
			break;
		}
	}
}

/*
================
idWindow::Size
================
*/
void idWindow::Size(float x, float y, float w, float h) {
	idRectangle rct = rect;
	rct.x = x;
	rct.y = y;
	rct.w = w;
	rct.h = h;
	rect = rct;
	CalcClientRect(0,0);
}

/*
================
idWindow::MouseEnter
================
*/
void idWindow::MouseEnter() {

	if (noEvents) {
		return;
	}

	RunScript(ON_MOUSEENTER);
}

/*
================
idWindow::MouseExit
================
*/
void idWindow::MouseExit() {

	if (noEvents) {
		return;
	}

	RunScript(ON_MOUSEEXIT);
}


/*
================
idWindow::RouteMouseCoords
================
*/
const char *idWindow::RouteMouseCoords(float xd, float yd) {
	idStr str;
	if (GetCaptureChild()) {
		//FIXME: unkludge this whole mechanism
		return GetCaptureChild()->RouteMouseCoords(xd, yd);
	}

	if (xd == -2000 || yd == -2000) {
		return "";
	}

	int c = children.Num();
	while (c > 0) {
		idWindow *child = children[--c];
		if (child->visible && !child->noEvents && child->Contains(child->drawRect, gui->CursorX(), gui->CursorY())) {

			if ( !Gui_IsPreyTitle() || child->preyCursorSet ) {
				dc->SetCursor(child->cursor);		// DUDE: in Prey only a window that names its cursor changes it
			}
			child->hover = true;

			if (overChild != child) {
				if (overChild) {
					overChild->MouseExit();
					str = overChild->cmd;
					if (str.Length()) {
						gui->GetDesktop()->AddCommand(str);
						overChild->cmd = "";
					}
				}
				overChild = child;
				overChild->MouseEnter();
				str = overChild->cmd;
				if (str.Length()) {
					gui->GetDesktop()->AddCommand(str);
					overChild->cmd = "";
				}
			} else {
				if (!(child->flags & WIN_HOLDCAPTURE)) {
					child->RouteMouseCoords(xd, yd);
				}
			}
			return "";
		}
	}
	if (overChild) {
		overChild->MouseExit();
		str = overChild->cmd;
		if (str.Length()) {
			gui->GetDesktop()->AddCommand(str);
			overChild->cmd = "";
		}
		overChild = NULL;
	}
	return "";
}

/*
================
idWindow::Activate
================
*/
void idWindow::Activate( bool activate,	idStr &act ) {

	int n = (activate) ? ON_ACTIVATE : ON_DEACTIVATE;

	//  make sure win vars are updated before activation
	UpdateWinVars ( );

	RunScript(n);
	int c = children.Num();
	for (int i = 0; i < c; i++) {
		children[i]->Activate( activate, act );
	}

	if ( act.Length() ) {
		act += " ; ";
	}
}

/*
================
idWindow::Trigger
================
*/
void idWindow::Trigger() {
	RunScript( ON_TRIGGER );
	int c = children.Num();
	for ( int i = 0; i < c; i++ ) {
		children[i]->Trigger();
	}
	StateChanged( true );
}

/*
================
idWindow::StateChanged
================
*/
void idWindow::StateChanged( bool redraw ) {

	UpdateWinVars();

	if (expressionRegisters.Num() && ops.Num()) {
		EvalRegs();
	}

	int c = drawWindows.Num();
	for ( int i = 0; i < c; i++ ) {
		if ( drawWindows[i].win ) {
			drawWindows[i].win->StateChanged( redraw );
		} else {
			drawWindows[i].simp->StateChanged( redraw );
		}
	}

	if ( redraw ) {
		if ( flags & WIN_DESKTOP ) {
			Redraw( 0.0f, 0.0f );
		}
		if ( background && background->CinematicLength() ) {
			background->UpdateCinematic( gui->GetTime() );
		}
	}
}

/*
================
idWindow::SetCapture
================
*/
idWindow *idWindow::SetCapture(idWindow *w) {
	// only one child can have the focus

	idWindow *last = NULL;
	int c = children.Num();
	for (int i = 0; i < c; i++) {
		if ( children[i]->flags & WIN_CAPTURE ) {
			last = children[i];
			//last->flags &= ~WIN_CAPTURE;
			last->LoseCapture();
			break;
		}
	}

	w->flags |= WIN_CAPTURE;
	w->GainCapture();
	gui->GetDesktop()->captureChild = w;
	return last;
}

/*
================
idWindow::ResetChildCapture

DUDE: Prey's "resetCapture <window>": the child of that window holding the mouse capture loses
it, so the button last pressed stops getting mouse-exit events (Prey's main menu comment).
================
*/
void idWindow::ResetChildCapture( void ) {
	idWindow *desktop = gui->GetDesktop();
	for ( int i = 0; i < children.Num(); i++ ) {
		if ( children[i]->flags & WIN_CAPTURE ) {
			children[i]->LoseCapture();
			if ( desktop != NULL && desktop->captureChild == children[i] ) {
				desktop->captureChild = NULL;
			}
		}
	}
}

/*
================
idWindow::AddUpdateVar
================
*/
void idWindow::AddUpdateVar(idWinVar *var) {
	updateVars.AddUnique(var);
}

/*
================
idWindow::UpdateWinVars
================
*/
void idWindow::UpdateWinVars() {
	int c = updateVars.Num();
	for (int i = 0; i < c; i++) {
		updateVars[i]->Update();
	}
}

/*
================
idWindow::RunTimeEvents
================
*/
bool idWindow::RunTimeEvents(int time) {

	if ( time - lastTimeRun < USERCMD_MSEC ) {
		//common->Printf("Skipping gui time events at %i\n", time);
		return false;
	}

	lastTimeRun = time;

	UpdateWinVars();

	if (expressionRegisters.Num() && ops.Num()) {
		EvalRegs();
	}

	if ( flags & WIN_INTRANSITION ) {
		Transition();
	}

	Time();

	if ( preyWindowType == PREY_WIN_CREDIT || preyWindowType == PREY_WIN_SPLINE ) {
		PreyRunCreditTick();		// DUDE: Prey's credits (special variables, the entry line)
	}

	// renamed ON_EVENT to ON_FRAME
	RunScript(ON_FRAME);

	int c = children.Num();
	for (int i = 0; i < c; i++) {
		children[i]->RunTimeEvents(time);
	}

	return true;
}

/*
================
idWindow::RunNamedEvent
================
*/
void idWindow::RunNamedEvent ( const char* eventName )
{
	int i;
	int c;

	// Find and run the event
	c = namedEvents.Num( );
	for ( i = 0; i < c; i ++ ) {
		if ( namedEvents[i]->mName.Icmp( eventName ) ) {
			continue;
		}

		UpdateWinVars();

		// Make sure we got all the current values for stuff
		if (expressionRegisters.Num() && ops.Num()) {
			EvalRegs(-1, true);
		}

		RunScriptList( namedEvents[i]->mEvent );

		break;
	}

	// DUDE: Prey's credits - "Enable" arms a creditDef to start as it scrolls up, "Disable" disarms it, "Reset"
	// stops its fly-in (its own Reset script hides it again)
	if ( preyWindowType == PREY_WIN_CREDIT || preyWindowType == PREY_WIN_SPLINE ) {
		if ( idStr::Icmp( eventName, "Enable" ) == 0 ) {
			preyCreditArmed = true;
		} else if ( idStr::Icmp( eventName, "Disable" ) == 0 ) {
			preyCreditArmed = false;
		} else if ( idStr::Icmp( eventName, "Reset" ) == 0 ) {
			preyTextEffectStart = -1;
		}
	}

	// Run the event in all the children as well
	c = children.Num();
	for ( i = 0; i < c; i++ ) {
		children[i]->RunNamedEvent ( eventName );
	}
}

/*
================
idWindow::Contains
================
*/
bool idWindow::Contains(const idRectangle &sr, float x, float y) {
	idRectangle r = sr;
	r.x += actualX - drawRect.x;
	r.y += actualY - drawRect.y;
	// DG: if cstAnchor is used, the coordinates must adjusted
	if ( cstAnchor != idDeviceContext::CST_ANCHOR_NONE ) {
		// adjust r like idDeviceContext does for drawing
		idVec2 scale, offset;
		if ( idDeviceContext::CstGetParams( cstAnchor, cstAnchorTo, cstAnchorFactor, scale, offset ) ) {
			r.x = r.x * scale.x + offset.x;
			r.y = r.y * scale.y + offset.y;
			r.w *= scale.x;
			r.h *= scale.y;
		}
	}

	return r.Contains(x, y);
}

/*
================
idWindow::Contains
================
*/
bool idWindow::Contains(float x, float y) {
	idRectangle r = drawRect;
	r.x = actualX;
	r.y = actualY;
	// DG: if cstAnchor is used, the coordinates must adjusted
	if ( cstAnchor != idDeviceContext::CST_ANCHOR_NONE ) {
		// adjust r like idDeviceContext does for drawing
		idVec2 scale, offset;
		if ( idDeviceContext::CstGetParams( cstAnchor, cstAnchorTo, cstAnchorFactor, scale, offset ) ) {
			r.x = r.x * scale.x + offset.x;
			r.y = r.y * scale.y + offset.y;
			r.w *= scale.x;
			r.h *= scale.y;
		}
	}

	return r.Contains(x, y);
}

/*
================
idWindow::AddCommand
================
*/
void idWindow::AddCommand(const char *_cmd) {
	idStr str = cmd;
	if (str.Length()) {
		str += " ; ";
		str += _cmd;
	} else {
		str = _cmd;
	}
	cmd = str;
}

/*
================
idWindow::HandleEvent
================
*/
const char *idWindow::HandleEvent(const sysEvent_t *event, bool *updateVisuals) {
	static bool actionDownRun;
	static bool actionUpRun;

	cmd = "";

	if ( flags & WIN_DESKTOP ) {
		actionDownRun = false;
		actionUpRun = false;
		if (expressionRegisters.Num() && ops.Num()) {
			EvalRegs();
		}
		RunTimeEvents(gui->GetTime());
		CalcRects(0,0);
		// DUDE: a Prey desktop's own "cursor" is its GUI's default (the Roadhouse screens' "cursor 2")
		dc->SetCursor( ( Gui_IsPreyTitle() && preyCursorSet ) ? cursor : (unsigned char)idDeviceContext::CURSOR_ARROW );
	}

	if (visible && !noEvents) {

		if ( preyWindowType == PREY_WIN_TABCONTAINER ) {
			PreyUpdateTabs( true );		// DUDE: a script may have set activeTab since the last frame
		}

		if (event->evType == SE_KEY) {
			EvalRegs(-1, true);
			if (updateVisuals) {
				*updateVisuals = true;
			}

			if (event->evValue == K_MOUSE1) {

				if (!event->evValue2 && GetCaptureChild()) {
					GetCaptureChild()->LoseCapture();
					gui->GetDesktop()->captureChild = NULL;
					return "";
				}

				// DUDE: a press on a Prey tab button shows its page; the click is the container's
				// action, so no window under it runs onAction
				if ( preyWindowType == PREY_WIN_TABCONTAINER && event->evValue2 ) {
					const int tab = PreyTabAt( gui->CursorX(), gui->CursorY() );
					if ( tab >= 0 ) {
						idWinVar *activeVar = GetWinVarByName( "activeTab", false );
						if ( activeVar != NULL ) {
							activeVar->Set( va( "%d", tab ) );
						} else {
							idWinInt *added = new idWinInt();
							*added = tab;
							added->SetName( "activetab" );
							definedVars.Append( added );
						}
						PreyUpdateTabs( true );
						actionDownRun = true;
						return "";
					}
				}

				int c = children.Num();
				while (--c >= 0) {
					if (children[c]->visible && children[c]->Contains(children[c]->drawRect, gui->CursorX(), gui->CursorY()) && !(children[c]->noEvents)) {
						idWindow *child = children[c];
						if (event->evValue2) {
							BringToTop(child);
							SetFocus(child);
							if (child->flags & WIN_HOLDCAPTURE) {
								SetCapture(child);
							}
						}
						if (child->Contains(child->clientRect, gui->CursorX(), gui->CursorY())) {
							//if ((gui_edit.GetBool() && (child->flags & WIN_SELECTED)) || (!gui_edit.GetBool() && (child->flags & WIN_MOVABLE))) {
							//	SetCapture(child);
							//}
							SetFocus(child);
							const char *childRet = child->HandleEvent(event, updateVisuals);
							if (childRet && *childRet) {
								return childRet;
							}
							if (child->flags & WIN_MODAL) {
								return "";
							}
						} else {
							if (event->evValue2) {
								SetFocus(child);
								bool capture = true;
								if (capture && ((child->flags & WIN_MOVABLE) || gui_edit.GetBool())) {
									SetCapture(child);
								}
								return "";
							} else {
							}
						}
					}
				}
				if (event->evValue2 && !actionDownRun) {
					actionDownRun = RunScript( ON_ACTION );
				} else if (!actionUpRun) {
					actionUpRun = RunScript( ON_ACTIONRELEASE );
				}
			} else if (event->evValue == K_MOUSE2) {

				if (!event->evValue2 && GetCaptureChild()) {
					GetCaptureChild()->LoseCapture();
					gui->GetDesktop()->captureChild = NULL;
					return "";
				}

				int c = children.Num();
				while (--c >= 0) {
					if (children[c]->visible && children[c]->Contains(children[c]->drawRect, gui->CursorX(), gui->CursorY()) && !(children[c]->noEvents)) {
						idWindow *child = children[c];
						if (event->evValue2) {
							BringToTop(child);
							SetFocus(child);
						}
						if (child->Contains(child->clientRect,gui->CursorX(), gui->CursorY()) || GetCaptureChild() == child) {
							if ((gui_edit.GetBool() && (child->flags & WIN_SELECTED)) || (!gui_edit.GetBool() && (child->flags & WIN_MOVABLE))) {
								SetCapture(child);
							}
							const char *childRet = child->HandleEvent(event, updateVisuals);
							if (childRet && *childRet) {
								return childRet;
							}
							if (child->flags & WIN_MODAL) {
								return "";
							}
						}
					}
				}
				// DUDE: Quake 4 runs a window's onBackAction on a right-click press, the way a
				// left-click press runs onAction (the menu's back buttons, the crosshair picker)
				if (event->evValue2 && !actionDownRun) {
					actionDownRun = RunScript( ON_BACKACTION );
				}
			} else if (event->evValue == K_MOUSE3) {
				if (gui_edit.GetBool()) {
					int c = children.Num();
					for (int i = 0; i < c; i++) {
						if (children[i]->drawRect.Contains(gui->CursorX(), gui->CursorY())) {
							if (event->evValue2) {
								children[i]->flags ^= WIN_SELECTED;
								if (children[i]->flags & WIN_SELECTED) {
									flags &= ~WIN_SELECTED;
									return "childsel";
								}
							}
						}
					}
				}
			} else if (event->evValue == K_TAB && event->evValue2) {
				if (GetFocusedChild()) {
					const char *childRet = GetFocusedChild()->HandleEvent(event, updateVisuals);
					if (childRet && *childRet) {
						return childRet;
					}

					// If the window didn't handle the tab, then move the focus to the next window
					// or the previous window if shift is held down

					int direction = 1;
					if ( idKeyInput::IsDown( K_SHIFT ) ) {
						direction = -1;
					}

					idWindow *currentFocus = GetFocusedChild();
					idWindow *child = GetFocusedChild();
					idWindow *parent = child->GetParent();
					while ( parent ) {
						bool foundFocus = false;
						bool recurse = false;
						int index = 0;
						if ( child ) {
							index = parent->GetChildIndex( child ) + direction;
						} else if ( direction < 0 ) {
							index = parent->GetChildCount() - 1;
						}
						while ( index < parent->GetChildCount() && index >= 0) {
							idWindow *testWindow = parent->GetChild( index );
							if ( testWindow == currentFocus ) {
								// we managed to wrap around and get back to our starting window
								foundFocus = true;
								break;
							}
							if ( testWindow && !testWindow->noEvents && testWindow->visible ) {
								if ( testWindow->flags & WIN_CANFOCUS ) {
									SetFocus( testWindow );
									foundFocus = true;
									break;
								} else if ( testWindow->GetChildCount() > 0 ) {
									parent = testWindow;
									child = NULL;
									recurse = true;
									break;
								}
							}
							index += direction;
						}
						if ( foundFocus ) {
							// We found a child to focus on
							break;
						} else if ( recurse ) {
							// We found a child with children
							continue;
						} else {
							// We didn't find anything, so go back up to our parent
							child = parent;
							parent = child->GetParent();
							if ( parent == gui->GetDesktop() ) {
								// We got back to the desktop, so wrap around but don't actually go to the desktop
								parent = NULL;
								child = NULL;
							}
						}
					}
				}
			} else if (event->evValue == K_ESCAPE && event->evValue2) {
				if (GetFocusedChild()) {
					const char *childRet = GetFocusedChild()->HandleEvent(event, updateVisuals);
					if (childRet && *childRet) {
						return childRet;
					}
				}
				RunScript( ON_ESC );
			} else if (event->evValue == K_ENTER ) {
				if (GetFocusedChild()) {
					const char *childRet = GetFocusedChild()->HandleEvent(event, updateVisuals);
					if (childRet && *childRet) {
						return childRet;
					}
				}
				if ( flags & WIN_WANTENTER ) {
					if ( event->evValue2 ) {
						RunScript( ON_ACTION );
					} else {
						RunScript( ON_ACTIONRELEASE );
					}
				}
			} else {
				if (GetFocusedChild()) {
					const char *childRet = GetFocusedChild()->HandleEvent(event, updateVisuals);
					if (childRet && *childRet) {
						return childRet;
					}
				}
			}

		} else if (event->evType == SE_MOUSE || event->evType == SE_MOUSE_ABS) {
			if (updateVisuals) {
				*updateVisuals = true;
			}
			const char *mouseRet = RouteMouseCoords(event->evValue, event->evValue2);
			if (mouseRet && *mouseRet) {
				return mouseRet;
			}
		} else if (event->evType == SE_NONE) {
		} else if (event->evType == SE_CHAR) {
			if (GetFocusedChild()) {
				const char *childRet = GetFocusedChild()->HandleEvent(event, updateVisuals);
				if (childRet && *childRet) {
					return childRet;
				}
			}
		}
	}

	gui->GetReturnCmd() = cmd;
	if ( gui->GetPendingCmd().Length() ) {
		gui->GetReturnCmd() += " ; ";
		gui->GetReturnCmd() += gui->GetPendingCmd();
		gui->GetPendingCmd().Clear();
	}
	cmd = "";
	return gui->GetReturnCmd();
}

/*
================
idWindow::DebugDraw
================
*/
void idWindow::DebugDraw(int time, float x, float y) {
	static char buff[16384];
	if (dc) {
		dc->EnableClipping(false);
		if (gui_debug.GetInteger() == 1) {
			dc->DrawRect(drawRect.x, drawRect.y, drawRect.w, drawRect.h, 1, idDeviceContext::colorRed);
		} else if (gui_debug.GetInteger() == 2) {
			char out[1024];
			idStr str;
			str = text.c_str();

			if (str.Length()) {
				sprintf(buff, "%s\n", str.c_str());
			}

			sprintf(out, "Rect: %0.1f, %0.1f, %0.1f, %0.1f\n", rect.x(), rect.y(), rect.w(), rect.h());
			strcat(buff, out);
			sprintf(out, "Draw Rect: %0.1f, %0.1f, %0.1f, %0.1f\n", drawRect.x, drawRect.y, drawRect.w, drawRect.h);
			strcat(buff, out);
			sprintf(out, "Client Rect: %0.1f, %0.1f, %0.1f, %0.1f\n", clientRect.x, clientRect.y, clientRect.w, clientRect.h);
			strcat(buff, out);
			sprintf(out, "Cursor: %0.1f : %0.1f\n", gui->CursorX(), gui->CursorY());
			strcat(buff, out);


			//idRectangle tempRect = textRect;
			//tempRect.x += offsetX;
			//drawRect.y += offsetY;
			dc->DrawText(buff, textScale, textAlign, foreColor, textRect, true);
		}
		dc->EnableClipping(true);
	}
}

/*
================
idWindow::Transition
================
*/
void idWindow::Transition() {
	int i, c = transitions.Num();
	bool clear = true;

	for ( i = 0; i < c; i++ ) {
		idTransitionData *data = &transitions[i];
		idWinRectangle *r = NULL;
		idWinVec4 *v4 = dynamic_cast<idWinVec4*>(data->data);
		idWinFloat* val = NULL;
		if (v4 == NULL) {
			r = dynamic_cast<idWinRectangle*>(data->data);
			if ( !r ) {
				val = dynamic_cast<idWinFloat*>(data->data);
			}
		}
		// DUDE: Quake 4 single-channel colour transition (matcolor_w ...)
		idWinVec4Component *comp = ( v4 == NULL && r == NULL && val == NULL ) ? dynamic_cast<idWinVec4Component*>(data->data) : NULL;
		if ( comp ) {
			if ( data->interp.IsDone( gui->GetTime() ) ) {
				comp->SetFloat( data->interp.GetEndValue()[0] );
			} else {
				clear = false;
				comp->SetFloat( data->interp.GetCurrentValue( gui->GetTime() )[0] );
			}
			continue;
		}
		if ( data->interp.IsDone( gui->GetTime() ) && data->data) {
			if (v4) {
				*v4 = data->interp.GetEndValue();
			} else if ( val ) {
				*val = data->interp.GetEndValue()[0];
			} else {
				*r = data->interp.GetEndValue();
			}
		} else {
			clear = false;
			if (data->data) {
				if (v4) {
					*v4 = data->interp.GetCurrentValue( gui->GetTime() );
				} else if ( val ) {
					*val = data->interp.GetCurrentValue( gui->GetTime() )[0];
				} else {
					*r = data->interp.GetCurrentValue( gui->GetTime() );
				}
			} else {
				common->Warning("Invalid transitional data for window %s in gui %s", GetName(), gui->GetSourceFile());
			}
		}
	}

	if ( clear ) {
		transitions.SetNum( 0, false );
		flags &= ~WIN_INTRANSITION;
	}
}

/*
================
idWindow::Time
================
*/
void idWindow::Time() {

	if ( noTime ) {
		return;
	}

	if ( timeLine == -1 ) {
		timeLine = gui->GetTime();
	}

	cmd = "";

	int c = timeLineEvents.Num();
	if ( c > 0 ) {
		for (int i = 0; i < c; i++) {
			if ( timeLineEvents[i]->pending && gui->GetTime() - timeLine >= timeLineEvents[i]->time ) {
				timeLineEvents[i]->pending = false;
				RunScriptList( timeLineEvents[i]->event );
			}
		}
	}
	if ( gui->Active() && cmd.Length() > 0 ) {
		// DG: can't just append the command, must separate commands with " ; "
		idStr& pend = gui->GetPendingCmd();
		if ( pend.Length() > 0 ) {
			pend += " ; ";
		}
		pend += cmd;
	}
}

/*
================
idWindow::EvalRegs
================
*/
float idWindow::EvalRegs(int test, bool force) {
	static float regs[MAX_EXPRESSION_REGISTERS];
	static idWindow *lastEval = NULL;

	if (!force && test >= 0 && test < MAX_EXPRESSION_REGISTERS && lastEval == this) {
		return regs[test];
	}

	lastEval = this;

	if (expressionRegisters.Num()) {
		regList.SetToRegs(regs);
		EvaluateRegisters(regs);
		regList.GetFromRegs(regs);
	}

	if (test >= 0 && test < MAX_EXPRESSION_REGISTERS) {
		return regs[test];
	}

	return 0.0;
}

/*
================
idWindow::DrawBackground
================
*/
void idWindow::DrawBackground(const idRectangle &drawRect) {
	if ( preyWindowType == PREY_WIN_KEY ) {
		if ( backColor.w() ) {
			dc->DrawFilledRect( drawRect.x, drawRect.y, drawRect.w, drawRect.h, backColor );
		}
		DrawPreyKey( drawRect );		// DUDE: its background is the key cap, one of three (DrawPreyKey)
		return;
	}

	// DUDE: a Prey superWindowDef with frame art fills only inside its margins "left, right, top, bottom"
	// (DrawPreySuperWindowFrame); every other window fills its whole rect, as before
	idRectangle fillRect = drawRect;
	bool fillShown = true;
	if ( preyWindowType == PREY_WIN_SUPERWINDOW &&
			( GetWinVarByName( "cornerMat", false ) != NULL || GetWinVarByName( "topMat", false ) != NULL ) ) {
		float margins[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		if ( Gui_PreyNumbers( this, "margins", margins, 4 ) == 4 ) {
			fillRect.x += margins[0];
			fillRect.y += margins[2];
			fillRect.w -= margins[0] + margins[1];
			fillRect.h -= margins[2] + margins[3];
		}
		fillShown = fillRect.w > 0.0f && fillRect.h > 0.0f;
	}

	if ( backColor.w() && fillShown ) {
		dc->DrawFilledRect(fillRect.x, fillRect.y, fillRect.w, fillRect.h, backColor);
	}

	if ( background && matColor.w() && fillShown ) {
		float scalex, scaley;
		if ( flags & WIN_NATURALMAT ) {
			// DG: now also multiplied with matScalex/y, don't see a reason not to support that
			//     (it allows scaling a tiled background image)
			scalex = (drawRect.w / background->GetImageWidth()) * matScalex;
			scaley = (drawRect.h / background->GetImageHeight()) * matScaley;
		} else {
			scalex = matScalex;
			scaley = matScaley;
		}
		// DUDE: Prey's still of the game the menu opens over is a capture of the whole screen: drawn over the whole
		// screen, not into the 4:3 menu (r_scaleMenusTo43), which squeezed a widescreen frame
		const bool wholeScreen = Gui_IsPreyTitle() && dc->GetMenuScaleFix() && Gui_ShowsMenuStill( background );
		// DUDE: a 21:9 loading picture (com_preyWideLoading) fills the whole screen too, cut to its shape rather
		// than stretched: on a narrower screen its sides are cropped, on a wider one its top and bottom
		// DUDE: so does a loading save's screenshot, the loading screen's backdrop (the session puts its shape in
		// "imageAspect"); drawn into the 4:3 menu it was squeezed. The load menu's small thumbnail is left alone.
		const bool fullBackdrop = fillRect.x <= 0.0f && fillRect.y <= 0.0f && fillRect.w >= SCREEN_WIDTH && fillRect.h >= SCREEN_HEIGHT;
		const bool widePicture = Gui_IsPreyTitle() && ( Gui_ShowsWideLoading( background )
				|| ( fullBackdrop && gui->State().GetFloat( "imageAspect", "0" ) > 0.0f && Gui_ShowsSaveShot( background ) ) );
		if ( widePicture ) {
			float imageAspect = gui->State().GetFloat( "imageAspect", "0" );
			if ( imageAspect <= 0.0f ) {
				imageAspect = PREY_WIDE_LOADING_ASPECT;
			}
			const bool fixWasOn = dc->GetMenuScaleFix();
			if ( fixWasOn ) {
				dc->SetMenuScaleFix( false );
			}
			float s0 = 0.0f, t0 = 0.0f, s1 = 1.0f, t1 = 1.0f;
			const float screenW = (float)renderSystem->GetScreenWidth();
			const float screenH = (float)renderSystem->GetScreenHeight();
			if ( screenW > 0.0f && screenH > 0.0f ) {
				const float screenAspect = screenW / screenH;
				if ( screenAspect < imageAspect ) {
					const float k = screenAspect / imageAspect;
					s0 = 0.5f - 0.5f * k;
					s1 = 0.5f + 0.5f * k;
				} else {
					const float k = imageAspect / screenAspect;
					t0 = 0.5f - 0.5f * k;
					t1 = 0.5f + 0.5f * k;
				}
			}
			renderSystem->SetColor( matColor );
			dc->DrawStretchPic( fillRect.x, fillRect.y, fillRect.w, fillRect.h, s0, t0, s1, t1, background, true );
			if ( fixWasOn ) {
				dc->SetMenuScaleFix( true );
			}
		} else if ( dc->GetMenuScaleFix() && Gui_IsPreyFit43Overlay( gui )
				&& fillRect.x <= 0.0f && fillRect.y <= 0.0f && fillRect.w >= SCREEN_WIDTH && fillRect.h >= SCREEN_HEIGHT ) {
			// DUDE: a fitted Prey overlay's backdrop (Gui_IsPreyFit43Overlay): over the whole screen, its
			// texture widened to the screen's shape around the centre, so its 4:3 content keeps its shape
			// and what tiles (the scan lines) reaches the edges
			float s0 = 0.0f, t0 = 0.0f, s1 = 1.0f, t1 = 1.0f;
			const float screenW = (float)renderSystem->GetScreenWidth();
			const float screenH = (float)renderSystem->GetScreenHeight();
			if ( screenW > 0.0f && screenH > 0.0f ) {
				const float k = ( screenW / screenH ) / ( 4.0f / 3.0f );
				if ( k > 1.0f ) {
					s0 = 0.5f - 0.5f * k;
					s1 = 0.5f + 0.5f * k;
				} else {
					t0 = 0.5f - 0.5f / k;
					t1 = 0.5f + 0.5f / k;
				}
			}
			dc->SetMenuScaleFix( false );
			renderSystem->SetColor( matColor );
			dc->DrawStretchPic( 0.0f, 0.0f, SCREEN_WIDTH, SCREEN_HEIGHT, s0, t0, s1, t1, background, true );
			dc->SetMenuScaleFix( true );
		} else {
			if ( wholeScreen ) {
				dc->SetMenuScaleFix( false );
			}
			dc->DrawMaterial(fillRect.x, fillRect.y, fillRect.w, fillRect.h, background, matColor, scalex, scaley);
			if ( wholeScreen ) {
				dc->SetMenuScaleFix( true );
			}
		}
	}

	if ( preyWindowType == PREY_WIN_BUTTON ) {
		DrawPreyButton( drawRect );
	} else if ( preyWindowType == PREY_WIN_TABCONTAINER ) {
		DrawPreyTabs( drawRect );
	} else if ( preyWindowType == PREY_WIN_TAB ) {
		DrawPreyTabOutline( drawRect );
	} else if ( preyWindowType == PREY_WIN_SUPERWINDOW ) {
		DrawPreySuperWindowFrame( drawRect );
	}
}

/*
================
idWindow::DrawPreySuperWindowFrame

DUDE: a Prey superWindowDef (docs/prey-port.md 3.9): a frame drawn over its fill, in matColor.
cornerMat sits in the four corners, cornerSize "width, height" (the art's own size without one): as
drawn top left, mirrored top right, flipped bottom left and bottom right. topMat runs between the top
corners edgeSize's height deep, and flipped between the bottom ones; leftMat between the left corners
edgeSize's width wide, and mirrored on the right (edgeSize "4, 4" without one). A window no taller
than its corners draws only the bottom row. The fill keeps inside margins (DrawBackground). Layout as
openPREY reads the retail engine; DUDE's own code.
================
*/
void idWindow::DrawPreySuperWindowFrame( const idRectangle &drawRect ) {
	const idMaterial *cornerMat = Gui_PreyMaterial( this, "cornerMat" );
	const idMaterial *topMat = Gui_PreyMaterial( this, "topMat" );
	const idMaterial *sideMat = Gui_PreyMaterial( this, "leftMat" );
	if ( cornerMat == NULL && topMat == NULL && sideMat == NULL ) {
		return;
	}
	float corner[2] = { 16.0f, 16.0f };
	if ( cornerMat != NULL && cornerMat->GetImageWidth() > 0 && cornerMat->GetImageHeight() > 0 ) {
		corner[0] = (float)cornerMat->GetImageWidth();
		corner[1] = (float)cornerMat->GetImageHeight();
	}
	Gui_PreyNumbers( this, "cornerSize", corner, 2 );
	float edge[2] = { 4.0f, 4.0f };
	Gui_PreyNumbers( this, "edgeSize", edge, 2 );
	const float cw = idMath::Fabs( corner[0] ), ch = idMath::Fabs( corner[1] );
	const float ex = idMath::Fabs( edge[0] ), ey = idMath::Fabs( edge[1] );
	const idVec4 color = matColor;
	const idRectangle &r = drawRect;
	const bool topRow = r.h > ch;

	if ( cornerMat != NULL && cw > 0.0f && ch > 0.0f ) {
		if ( topRow ) {
			dc->DrawMaterial( r.x, r.y, cw, ch, cornerMat, color );
			dc->DrawMaterial( r.x + r.w - cw, r.y, -cw, ch, cornerMat, color );
		}
		dc->DrawMaterial( r.x, r.y + r.h - ch, cw, -ch, cornerMat, color );
		dc->DrawMaterial( r.x + r.w - cw, r.y + r.h - ch, -cw, -ch, cornerMat, color );
	}
	const float across = r.w - cw * 2.0f;
	if ( topMat != NULL && ey > 0.0f && across > 0.0f ) {
		if ( topRow ) {
			dc->DrawMaterial( r.x + cw, r.y, across, ey, topMat, color );
		}
		dc->DrawMaterial( r.x + cw, r.y + r.h - ey, across, -ey, topMat, color );
	}
	const float down = r.h - ch * 2.0f;
	if ( sideMat != NULL && ex > 0.0f && down > 0.0f ) {
		dc->DrawMaterial( r.x, r.y + ch, ex, down, sideMat, color );
		dc->DrawMaterial( r.x + r.w - ex, r.y + ch, -ex, down, sideMat, color );
	}
}

// DUDE: the key number of a Prey keyDef's "key" name ("ESCAPE", "F1", "SEMICOLON", a character); -1 for none.
// The backslash key is written "\\\\" in help.gui, which the GUI lexer leaves as two backslashes.
static int Gui_PreyKeyNum( idWindow *win ) {
	idWinVar *var = win->GetWinVarByName( "key", false );
	if ( var == NULL || var->c_str() == NULL || var->c_str()[0] == '\0' ) {
		return -1;
	}
	const char *name = var->c_str();
	int keyNum = idKeyInput::StringToKeyNum( name );
	if ( keyNum < 0 && strlen( name ) == 2 && name[0] == name[1] ) {
		keyNum = (unsigned char)name[0];
	}
	return keyNum;
}

// DUDE: the bindKeyDefs a Prey GUI shows this frame (every ancestor visible: the help screen's shown tab), as their
// "bind" command and groupColor, gathered once per GUI frame for the keyDefs of DrawPreyKey
struct preyShownBinding_t {
	idStr	command;
	idVec4	color;
};
static void Gui_GatherPreyBindings( idWindow *win, idList<preyShownBinding_t> &out ) {
	if ( win == NULL || !win->IsVisible() ) {
		return;
	}
	if ( win->GetPreyWindowType() == idWindow::PREY_WIN_BINDKEY ) {
		idWinVar *bind = win->GetWinVarByName( "bind", false );
		preyShownBinding_t b;
		if ( bind != NULL && bind->GetName() != NULL && bind->GetName()[0] != '\0' && Gui_PreyColor( win, "groupColor", b.color ) ) {
			b.command = bind->GetName();
			out.Append( b );
		}
	}
	for ( int i = 0; i < win->GetChildCount(); i++ ) {
		Gui_GatherPreyBindings( win->GetChild( i ), out );
	}
}

static bool Gui_PreyKeyGroupColor( idUserInterfaceLocal *gui, int keyNum, idVec4 &color ) {
	static const idUserInterfaceLocal *cachedGui = NULL;
	static int cachedTime = -1;
	static idList<preyShownBinding_t> shown;
	if ( cachedGui != gui || cachedTime != gui->GetTime() ) {
		cachedGui = gui;
		cachedTime = gui->GetTime();
		shown.SetNum( 0, false );
		Gui_GatherPreyBindings( gui->GetDesktop(), shown );
	}
	const char *binding = idKeyInput::GetBinding( keyNum );
	if ( binding == NULL || binding[0] == '\0' ) {
		return false;
	}
	for ( int i = 0; i < shown.Num(); i++ ) {
		if ( shown[i].command.Icmp( binding ) == 0 ) {
			color = shown[i].color;
			return true;
		}
	}
	return false;
}

/*
================
idWindow::DrawPreyKey

DUDE: a Prey keyDef (docs/prey-port.md 3.9 item 4), one key of the help screen's keyboard, its "key" the key it
stands for. Its cap is one of three, stretched over the window: held down, its pressedImage (white); bound to the
command of a binding the screen shows (a bindKeyDef on the shown tab), its highlightImage in that binding's
groupColor; otherwise its background. Without one of these the engine's own art, which ships with Prey and no
script names: guis/assets/help/key (the plain cap) and keyhighlighted (the lit one, white, made to be tinted).
The label is the window's text, drawn as a windowDef's. DUDE's reading of the shipped art and properties
(openPREY draws keyDef as a plain window); docs/prey-port.md 6.1.
================
*/
void idWindow::DrawPreyKey( const idRectangle &drawRect ) {
	const int keyNum = Gui_PreyKeyNum( this );
	idVec4 color = matColor;
	const idMaterial *art = NULL;
	idVec4 group;
	if ( keyNum >= 0 && idKeyInput::IsDown( keyNum ) ) {
		art = Gui_PreyMaterial( this, "pressedImage" );
		if ( art == NULL ) {
			art = declManager->FindMaterial( "guis/assets/help/keyhighlighted" );
		}
	} else if ( keyNum >= 0 && Gui_PreyKeyGroupColor( gui, keyNum, group ) ) {
		art = Gui_PreyMaterial( this, "highlightImage" );
		if ( art == NULL ) {
			art = declManager->FindMaterial( "guis/assets/help/keyhighlighted" );
		}
		color = group;
		color.w *= matColor.w();
	} else {
		art = background;
		if ( art == NULL ) {
			art = declManager->FindMaterial( "guis/assets/help/key" );
		}
	}
	if ( art != NULL && color.w > 0.0f ) {
		dc->DrawMaterial( drawRect.x, drawRect.y, drawRect.w, drawRect.h, art, color );
	}
}

/*
================
DUDE: Prey's creditDef and splineDef (docs/prey-port.md 3.9 item 5)

The credits screen scrolls one long page of creditDef lines up (VirtualPageCredits, 130 s). The GUI drives
them through variables the engine acts on: a script setting onCallEnable / onCallDisable / onCallReset on
a creditDef raises the named event "Enable" / "Disable" / "Reset" across the whole GUI ("Call disable on
all windows"); "Enable" arms every creditDef, and an armed one waits, timeline stopped (noTime), until it
scrolls up to the entry line, 350 units down the screen, where its timeline starts from 0 (a title then
slides and shears in by its own script, a name or heading sets onStart). onStart starts the fly-in of its
text when splineIn is on: each letter comes from a scattered start along a curve through splinePoints
points over duration ms, slowing as it lands and brightening, trailed by `trails` copies trailOffset of
the flight apart, fading toward the tail. Defaults where a window gives none: splineIn 1, duration 1000,
trailOffset 0.01, splinePoints 5, trails 10.

From the retail credits (a video, 2026-11-25) and the variables the scripts use; the shape of the curves
is DUDE's (docs/prey-port.md 6.1). DUDE's own code.
================
*/
static const float PREY_CREDIT_ENTRY_Y = 350.0f;

void idWindow::PreyCreateCreditVars( void ) {
	static const struct {
		const char *name;
		int kind;			// 0 bool, 1 float, 2 int
		const char *value;
	} vars[] = {
		{ "onCallEnable", 0, "0" }, { "onCallDisable", 0, "0" }, { "onCallReset", 0, "0" }, { "onStart", 0, "0" },
		{ "splineIn", 0, "1" }, { "duration", 1, "1000" }, { "trailOffset", 1, "0.01" },
		{ "splinePoints", 2, "5" }, { "trails", 2, "10" },
	};
	for ( int i = 0; i < (int)( sizeof( vars ) / sizeof( vars[0] ) ); i++ ) {
		bool found = false;
		for ( int j = 0; j < definedVars.Num() && !found; j++ ) {
			found = idStr::Icmp( definedVars[j]->GetName(), vars[i].name ) == 0;
		}
		if ( found ) {
			continue;
		}
		idWinVar *var;
		if ( vars[i].kind == 0 ) {
			var = new idWinBool();
		} else if ( vars[i].kind == 1 ) {
			var = new idWinFloat();
		} else {
			var = new idWinInt();
		}
		var->SetName( vars[i].name );
		var->Set( vars[i].value );
		definedVars.Append( var );
	}
}

// a set flag variable: true once, and cleared
static bool Gui_PreyTakeFlag( idWindow *win, const char *name ) {
	idWinVar *var = win->GetWinVarByName( name, false );
	if ( var == NULL || var->c_str() == NULL || atof( var->c_str() ) == 0.0f ) {
		return false;
	}
	var->Set( "0" );
	return true;
}

void idWindow::PreyRunCreditTick( void ) {
	idWindow *desktop = gui->GetDesktop();
	if ( Gui_PreyTakeFlag( this, "onCallDisable" ) && desktop != NULL ) {
		desktop->RunNamedEvent( "Disable" );
	}
	if ( Gui_PreyTakeFlag( this, "onCallReset" ) && desktop != NULL ) {
		desktop->RunNamedEvent( "Reset" );
	}
	if ( Gui_PreyTakeFlag( this, "onCallEnable" ) && desktop != NULL ) {
		desktop->RunNamedEvent( "Enable" );
	}
	if ( Gui_PreyTakeFlag( this, "onStart" ) ) {
		float splineIn = 1.0f;
		Gui_PreyNumbers( this, "splineIn", &splineIn, 1 );
		preyTextEffectStart = ( splineIn != 0.0f ) ? gui->GetTime() : -1;
	}

	// an armed creditDef starts as it scrolls up to the entry line (its top, on the 640x480 screen)
	if ( preyWindowType == PREY_WIN_CREDIT && preyCreditArmed && noTime ) {
		float y = 0.0f;
		for ( idWindow *w = this; w != NULL; w = w->parent ) {
			y += w->rect.y();
		}
		if ( y <= PREY_CREDIT_ENTRY_Y ) {
			ResetTime( 0 );
		}
	}
}

// a point on the Catmull-Rom curve through p[0..n-1] (ends repeated), u in [0,1]
static idVec2 Gui_PreySplinePoint( const idVec2 *p, int n, float u ) {
	if ( n < 2 ) {
		return p[0];
	}
	const float s = idMath::ClampFloat( 0.0f, 1.0f, u ) * ( n - 1 );
	int i = idMath::ClampInt( 0, n - 2, (int)s );
	const float t = s - i;
	const idVec2 &p0 = p[ Max( i - 1, 0 ) ];
	const idVec2 &p1 = p[i];
	const idVec2 &p2 = p[i + 1];
	const idVec2 &p3 = p[ Min( i + 2, n - 1 ) ];
	const float t2 = t * t, t3 = t2 * t;
	return 0.5f * ( p1 * 2.0f + ( p2 - p0 ) * t + ( p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3 ) * t2 + ( p1 * 3.0f - p0 - p2 * 3.0f + p3 ) * t3 );
}

bool idWindow::DrawPreySplineText( void ) {
	float duration = 1000.0f, trailOffset = 0.01f, trailsF = 10.0f, pointsF = 5.0f;
	Gui_PreyNumbers( this, "duration", &duration, 1 );
	Gui_PreyNumbers( this, "trailOffset", &trailOffset, 1 );
	Gui_PreyNumbers( this, "trails", &trailsF, 1 );
	Gui_PreyNumbers( this, "splinePoints", &pointsF, 1 );
	duration = Max( duration, 1.0f );
	trailOffset = idMath::ClampFloat( 0.0f, 1.0f, trailOffset );
	const int trails = idMath::ClampInt( 0, 64, (int)trailsF );
	const int points = idMath::ClampInt( 2, 32, (int)pointsF );

	const float elapsed = (float)( gui->GetTime() - preyTextEffectStart );
	const float trailTime = trailOffset * duration;
	if ( elapsed >= duration + trailTime * trails || text.Length() == 0 ) {
		preyTextEffectStart = -1;
		return false;		// done: the text draws as a windowDef's again
	}

	// the letters land where the window's own text draws them: one line, aligned in textRect
	const char *str = text.c_str();
	const int len = (int)strlen( str );
	const float lineWidth = (float)dc->TextWidth( str, textScale, 0 );
	float lineX = textRect.x;
	if ( textAlign == idDeviceContext::ALIGN_CENTER ) {
		lineX = textRect.x + ( textRect.w - lineWidth ) * 0.5f;
	} else if ( textAlign == idDeviceContext::ALIGN_RIGHT ) {
		lineX = textRect.x + textRect.w - lineWidth;
	}
	const float lineSkip = (float)dc->MaxCharHeight( textScale );
	const float baseline = textRect.y + lineSkip;
	const float centerX = textRect.x + textRect.w * 0.5f;
	const unsigned int seedBase = (unsigned int)idStr::Hash( name.c_str() );

	// the letters fly over the whole page: out of this window's own clip rect (Redraw pushed it for Draw), inside
	// its parents' (the credits page's clipper)
	const bool ownClip = !( flags & WIN_NOCLIP );
	if ( ownClip ) {
		dc->PopClipRect();
	}

	// once the letters have landed the line is drawn whole, as it will stay; only their trails still run
	const bool landed = elapsed >= duration;
	if ( landed ) {
		dc->DrawWindowText( text, textScale, textAlign, foreColor, textRect, !( flags & WIN_NOWRAP ), textShadow, (int)textStyle, textSpacing );
	}

	idVec2 path[32];
	char glyph[2] = { 0, 0 };
	for ( int g = 0; g < len; g++ ) {
		if ( str[g] == ' ' ) {
			continue;
		}
		glyph[0] = str[g];
		const idVec2 end( lineX + dc->TextWidth( str, textScale, g ), baseline );

		// this letter's curve: a scattered start over the screen around the line, points pulled toward the end
		idRandom rnd( (int)( seedBase ^ ( (unsigned int)g * 2654435761u ) ) );
		path[0].Set( centerX + rnd.CRandomFloat() * 280.0f, end.y - 180.0f + rnd.RandomFloat() * 260.0f );
		for ( int j = 1; j < points - 1; j++ ) {
			const float f = (float)j / (float)( points - 1 );
			const idVec2 along = path[0] + ( end - path[0] ) * f;
			path[j].Set( along.x + rnd.CRandomFloat() * 160.0f * ( 1.0f - f ), along.y + rnd.CRandomFloat() * 110.0f * ( 1.0f - f ) );
		}
		path[points - 1] = end;

		// the letter (k = 0) and its trails, each trailTime earlier along the same curve
		for ( int k = trails; k >= ( landed ? 1 : 0 ); k-- ) {
			const float t = ( elapsed - k * trailTime ) / duration;
			if ( t <= 0.0f || t >= 1.0f ) {
				continue;
			}
			const float eased = 1.0f - idMath::Pow( 1.0f - t, 2.5f );		// fast out of the start, slowing in
			const idVec2 pos = Gui_PreySplinePoint( path, points, eased );
			idVec4 color = foreColor;
			color.w *= 0.15f + 0.85f * t;
			if ( k > 0 ) {
				color.w *= 0.6f * ( 1.0f - (float)k / (float)( trails + 1 ) );
			}
			// (DrawText puts the baseline one line height below the rect's top)
			dc->DrawText( glyph, textScale, 0, color, idRectangle( pos.x, pos.y - lineSkip, 64.0f, lineSkip * 2.0f ), false, -1, false, NULL, 0, textSpacing );
		}
	}
	if ( ownClip ) {
		dc->PushClipRect( clientRect );		// back as Redraw left it
	}
	return true;
}

/*
================
idWindow::DrawPreyButton

DUDE: a Prey buttonDef (docs/prey-port.md 3.9): its art in three pieces across the button - leftMat
edgeWidth wide (half the button's height without one), middleMat stretched over the rest, rightMat at
the right edge, or leftMat mirrored when it has none - in matColor; with the mouse over it the
*HoverMat set where given and hoverMatColor. A button with none of the three draws only what a
windowDef draws. Layout as openPREY reads it from the retail binary; DUDE's own code.
================
*/
void idWindow::DrawPreyButton( const idRectangle &drawRect ) {
	const bool hovered = parent != NULL && parent->overChild == this && !noEvents;
	const idMaterial *leftMat = hovered ? Gui_PreyMaterial( this, "leftHoverMat" ) : NULL;
	const idMaterial *middleMat = hovered ? Gui_PreyMaterial( this, "middleHoverMat" ) : NULL;
	const idMaterial *rightMat = hovered ? Gui_PreyMaterial( this, "rightHoverMat" ) : NULL;
	if ( leftMat == NULL ) {
		leftMat = Gui_PreyMaterial( this, "leftMat" );
	}
	if ( middleMat == NULL ) {
		middleMat = Gui_PreyMaterial( this, "middleMat" );
	}
	if ( rightMat == NULL ) {
		rightMat = Gui_PreyMaterial( this, "rightMat" );
	}
	if ( leftMat == NULL && middleMat == NULL && rightMat == NULL ) {
		return;
	}
	float edge = drawRect.h * 0.5f;
	idWinVar *edgeVar = GetWinVarByName( "edgeWidth", false );
	if ( edgeVar != NULL && edgeVar->c_str() != NULL && atof( edgeVar->c_str() ) >= 0.0f ) {
		edge = atof( edgeVar->c_str() );
	}
	idVec4 color = matColor;
	idVec4 hoverColor;
	if ( hovered && Gui_PreyColor( this, "hoverMatColor", hoverColor ) ) {
		color = hoverColor;
	}

	Gui_DrawPreyPieces( dc, drawRect, false, edge, leftMat, middleMat, rightMat, color );
}

/*
================
DUDE: Prey's tabContainerDef and tabDef (docs/prey-port.md 3.9)

A tabContainerDef shows one of its tabDef children at a time, the one its activeTab names (0 is the
first tabDef), and hides the others. It draws a button for each tabDef in a strip tabHeight deep
(20 without one): along its top edge, or down its left side with "horizontal 1". tabMargins "start,
end" keep the strip's two ends clear; the tabs share the rest equally. A press on a button shows that
tab's page and runs its onTabActivate; a script may also set activeTab.

A tab's button is its buttonLeftMat, buttonMiddleMat and buttonRightMat (the buttonActive* set for
the shown tab), laid out like a buttonDef's along the strip: buttonEdgeWidth deep pieces at the two
ends, 8 without one. Top tabs that name no art draw the engine's own
guis/assets/menu/tabedge and tabstrip, which ship with Prey and no script names. The art takes
matColor, hoverMatColor under the mouse. The label is the tab's text, centred across the button and
moved by textAlignx/textAligny, in foreColor, hoverColor under the mouse, activeColor when shown.

A tabDef's seperatorLines "left, top, right, bottom" outline its page in sepcolor (the tab's, else
its container's), each number a line's width. The shown tab's line is left open where its button
meets the page. seperatorMargin is not used (docs/prey-port.md 6.1).

Layout as openPREY reads the retail engine; DUDE's own code.
================
*/
int idWindow::PreyTabCount( void ) const {
	int count = 0;
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		if ( drawWindows[i].win != NULL && drawWindows[i].win->preyWindowType == PREY_WIN_TAB ) {
			count++;
		}
	}
	return count;
}

idWindow *idWindow::PreyTab( int index ) const {
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		idWindow *win = drawWindows[i].win;
		if ( win != NULL && win->preyWindowType == PREY_WIN_TAB && index-- == 0 ) {
			return win;
		}
	}
	return NULL;
}

// the button of tab <index> in a container at containerRect: false when there is no room for it
bool idWindow::PreyTabRect( const idRectangle &containerRect, int index, idRectangle &out ) {
	const int count = PreyTabCount();
	if ( index < 0 || index >= count ) {
		return false;
	}
	float depth = 20.0f;
	Gui_PreyNumbers( this, "tabHeight", &depth, 1 );
	float vertical = 0.0f;
	Gui_PreyNumbers( this, "horizontal", &vertical, 1 );
	float margins[2] = { 0.0f, 0.0f };
	Gui_PreyNumbers( this, "tabMargins", margins, 2 );

	const bool column = ( vertical != 0.0f );
	const float length = column ? containerRect.h : containerRect.w;
	float start = margins[0];
	float span = length - margins[0] - margins[1];
	if ( span <= 0.0f ) {
		start = 0.0f;
		span = length;
	}
	span /= count;
	depth = idMath::ClampFloat( 0.0f, column ? containerRect.w : containerRect.h, depth );
	if ( span <= 0.0f || depth <= 0.0f ) {
		return false;
	}
	if ( column ) {
		out = idRectangle( containerRect.x, containerRect.y + start + span * index, depth, span );
	} else {
		out = idRectangle( containerRect.x + start + span * index, containerRect.y, span, depth );
	}
	return true;
}

// the tab whose button is under the cursor, -1 for none
int idWindow::PreyTabAt( float x, float y ) {
	const int count = PreyTabCount();
	for ( int i = 0; i < count; i++ ) {
		idRectangle r;
		if ( PreyTabRect( drawRect, i, r ) && Contains( r, x, y ) ) {
			return i;
		}
	}
	return -1;
}

// shows the tabDef that activeTab names and hides the others; a change of tab runs the shown one's
// onTabActivate when runScript is set, its commands queued the way a timeline event's are
void idWindow::PreyUpdateTabs( bool runScript ) {
	const int count = PreyTabCount();
	if ( count == 0 ) {
		return;
	}
	float requested = 0.0f;
	Gui_PreyNumbers( this, "activeTab", &requested, 1 );
	const int shown = idMath::ClampInt( 0, count - 1, (int)requested );
	if ( shown == preyActiveTab ) {
		return;
	}
	const bool change = ( preyActiveTab >= 0 );
	preyActiveTab = shown;
	if ( shown != (int)requested ) {
		idWinVar *activeVar = GetWinVarByName( "activeTab", false );
		if ( activeVar != NULL ) {
			activeVar->Set( va( "%d", shown ) );		// out of range: the tab shown
		}
	}

	idWindow *desktop = gui->GetDesktop();
	idWindow *page = NULL;
	for ( int i = 0; i < count; i++ ) {
		idWindow *tab = PreyTab( i );
		tab->visible = ( i == shown );
		if ( i == shown ) {
			page = tab;
			continue;
		}
		// a hidden page keeps no mouse or keyboard
		if ( overChild == tab ) {
			tab->MouseExit();
			overChild = NULL;
		}
		if ( desktop != NULL ) {
			for ( idWindow *w = desktop->captureChild; w != NULL; w = w->parent ) {
				if ( w == tab ) {
					desktop->captureChild->LoseCapture();
					desktop->captureChild = NULL;
					break;
				}
			}
			for ( idWindow *w = desktop->focusedChild; w != NULL; w = w->parent ) {
				if ( w == tab ) {
					desktop->focusedChild->LoseFocus();
					desktop->focusedChild = NULL;
					break;
				}
			}
		}
	}

	if ( change && runScript && page != NULL ) {
		page->cmd = "";
		page->RunScript( ON_TABACTIVATE );
		if ( gui->Active() && page->cmd.Length() > 0 ) {
			idStr &pend = gui->GetPendingCmd();
			if ( pend.Length() > 0 ) {
				pend += " ; ";
			}
			pend += page->cmd;
		}
		page->cmd = "";
	}
}

void idWindow::DrawPreyTabs( const idRectangle &drawRect ) {
	const int count = PreyTabCount();
	if ( count == 0 ) {
		return;
	}
	float vertical = 0.0f;
	Gui_PreyNumbers( this, "horizontal", &vertical, 1 );
	const bool column = ( vertical != 0.0f );
	const int hovered = noEvents ? -1 : PreyTabAt( gui->CursorX(), gui->CursorY() );

	for ( int i = 0; i < count; i++ ) {
		idWindow *tab = PreyTab( i );
		idRectangle r;
		if ( !PreyTabRect( drawRect, i, r ) ) {
			continue;
		}
		const bool shown = ( i == preyActiveTab );
		const bool over = ( i == hovered );

		const idMaterial *start = shown ? Gui_PreyMaterial( tab, "buttonActiveLeftMat" ) : NULL;
		const idMaterial *middle = shown ? Gui_PreyMaterial( tab, "buttonActiveMiddleMat" ) : NULL;
		const idMaterial *end = shown ? Gui_PreyMaterial( tab, "buttonActiveRightMat" ) : NULL;
		if ( start == NULL ) {
			start = Gui_PreyMaterial( tab, "buttonLeftMat" );
		}
		if ( middle == NULL ) {
			middle = Gui_PreyMaterial( tab, "buttonMiddleMat" );
		}
		if ( end == NULL ) {
			end = Gui_PreyMaterial( tab, "buttonRightMat" );
		}
		if ( start == NULL && middle == NULL && end == NULL && !column ) {
			start = declManager->FindMaterial( shown ? "guis/assets/menu/tabedgeactive" : "guis/assets/menu/tabedge" );
			middle = declManager->FindMaterial( shown ? "guis/assets/menu/tabstripactive" : "guis/assets/menu/tabstrip" );
		}
		float edge = 8.0f;
		Gui_PreyNumbers( tab, "buttonEdgeWidth", &edge, 1 );
		idVec4 artColor = tab->matColor;
		idVec4 hoverArt;
		if ( over && !shown && Gui_PreyColor( tab, "hoverMatColor", hoverArt ) ) {
			artColor = hoverArt;
		}
		if ( start != NULL || middle != NULL || end != NULL ) {
			Gui_DrawPreyPieces( dc, r, column, edge, start, middle, end, artColor );
		}

		if ( tab->text.Length() > 0 ) {
			idVec4 textColor = tab->foreColor;
			if ( shown ) {
				Gui_PreyColor( tab, "activeColor", textColor );
			} else if ( over ) {
				textColor = tab->hoverColor;
			}
			idRectangle label = r;
			label.x += tab->textAlignx;
			label.y += tab->textAligny;
			tab->SetFont();
			dc->DrawWindowText( tab->text, tab->textScale, 1, textColor, label, false, tab->textShadow, (int)tab->textStyle, tab->textSpacing );
		}
	}
	SetFont();
}

void idWindow::DrawPreyTabOutline( const idRectangle &drawRect ) {
	float lines[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	if ( parent == NULL || parent->preyWindowType != PREY_WIN_TABCONTAINER ||
			Gui_PreyNumbers( this, "seperatorLines", lines, 4 ) == 0 ) {
		return;
	}
	idVec4 color;
	if ( !Gui_PreyColor( this, "sepcolor", color ) && !Gui_PreyColor( parent, "sepcolor", color ) ) {
		return;
	}

	// the shown tab's button opens the line it meets
	float gapStart = 0.0f, gapEnd = 0.0f;
	bool gapLeft = false, gapTop = false;
	idRectangle button;
	if ( parent->PreyTab( parent->preyActiveTab ) == this && parent->PreyTabRect( parent->drawRect, parent->preyActiveTab, button ) ) {
		float vertical = 0.0f;
		Gui_PreyNumbers( parent, "horizontal", &vertical, 1 );
		if ( vertical != 0.0f && idMath::Fabs( button.Right() - drawRect.x ) <= 2.0f ) {
			gapLeft = true;
			gapStart = button.y;
			gapEnd = button.Bottom();
		} else if ( vertical == 0.0f && idMath::Fabs( button.Bottom() - drawRect.y ) <= 2.0f ) {
			gapTop = true;
			gapStart = button.x;
			gapEnd = button.Right();
		}
	}

	const idRectangle &r = drawRect;
	if ( lines[0] > 0.0f ) {
		const float w = Min( lines[0], r.w );
		if ( gapLeft ) {
			const float a = idMath::ClampFloat( r.y, r.Bottom(), gapStart );
			const float b = idMath::ClampFloat( r.y, r.Bottom(), gapEnd );
			if ( a > r.y ) {
				dc->DrawFilledRect( r.x, r.y, w, a - r.y, color );
			}
			if ( b < r.Bottom() ) {
				dc->DrawFilledRect( r.x, b, w, r.Bottom() - b, color );
			}
		} else {
			dc->DrawFilledRect( r.x, r.y, w, r.h, color );
		}
	}
	if ( lines[1] > 0.0f ) {
		const float h = Min( lines[1], r.h );
		if ( gapTop ) {
			const float a = idMath::ClampFloat( r.x, r.Right(), gapStart );
			const float b = idMath::ClampFloat( r.x, r.Right(), gapEnd );
			if ( a > r.x ) {
				dc->DrawFilledRect( r.x, r.y, a - r.x, h, color );
			}
			if ( b < r.Right() ) {
				dc->DrawFilledRect( b, r.y, r.Right() - b, h, color );
			}
		} else {
			dc->DrawFilledRect( r.x, r.y, r.w, h, color );
		}
	}
	if ( lines[2] > 0.0f ) {
		const float w = Min( lines[2], r.w );
		dc->DrawFilledRect( r.Right() - w, r.y, w, r.h, color );
	}
	if ( lines[3] > 0.0f ) {
		const float h = Min( lines[3], r.h );
		dc->DrawFilledRect( r.x, r.Bottom() - h, r.w, h, color );
	}
}

/*
================
idWindow::DrawBorderAndCaption
================
*/
void idWindow::DrawBorderAndCaption(const idRectangle &drawRect) {
	idVec4 color = borderColor;
	// DUDE: a Prey buttonDef's border takes hoverBorderColor with the mouse over it
	if ( preyWindowType == PREY_WIN_BUTTON && parent != NULL && parent->overChild == this && !noEvents ) {
		GetPreyColor( "hoverBorderColor", color );
	}
	if ( flags & WIN_BORDER && borderSize && color.w ) {
		dc->DrawRect(drawRect.x, drawRect.y, drawRect.w, drawRect.h, borderSize, color);
	}
}

bool idWindow::GetPreyColor( const char *name, idVec4 &out ) {
	return Gui_PreyColor( this, name, out );
}

/*
================
idWindow::RunScriptCommands

DUDE: runs event n (a Prey event raised outside the timeline: onSliderChange, onMaxChars, ...) and queues the
commands its script sets ("set "cmd" "play ...""), as a timeline event's are; a window's cmd would otherwise be
cleared unread by its next Time()
================
*/
void idWindow::RunScriptCommands( int n ) {
	if ( n < 0 || n >= SCRIPT_COUNT || scripts[n] == NULL ) {
		return;		// no such script: the window's cmd is left as it is (every Doom 3 / Quake 4 window)
	}
	cmd = "";
	RunScript( n );
	if ( gui->Active() && cmd.Length() > 0 ) {
		idStr &pend = gui->GetPendingCmd();
		if ( pend.Length() > 0 ) {
			pend += " ; ";
		}
		pend += cmd;
	}
	cmd = "";
}

/*
================
idWindow::SetupTransforms
================
*/
void idWindow::SetupTransforms(float x, float y) {
	static idMat3 trans;
	static idVec3 org;

	trans.Identity();
	org.Set( origin.x + x, origin.y + y, 0 );

	if ( rotate ) {
		static idRotation rot;
		static idVec3 vec(0, 0, 1);
		rot.Set( org, vec, rotate );
		trans = rot.ToMat3();
	}

	if ( preyShearRegs[0] >= 0 && preyShearRegs[1] >= 0 ) {
		shear.x = EvalRegs( preyShearRegs[0], true );		// DUDE: a Prey shear expression
		shear.y = EvalRegs( preyShearRegs[1] );
	}

	if ( shear.x || shear.y ) {
		static idMat3 smat;
		smat.Identity();
		smat[0][1] = shear.x;
		smat[1][0] = shear.y;
		trans *= smat;
	}

	if ( !trans.IsIdentity() ) {
		dc->SetTransformInfo( org, trans );
	}
}

/*
================
idWindow::CalcRects
================
*/
void idWindow::CalcRects(float x, float y) {
	CalcClientRect(0, 0);
	drawRect.Offset(x, y);
	clientRect.Offset(x, y);
	actualX = drawRect.x;
	actualY = drawRect.y;
	int c = drawWindows.Num();
	for (int i = 0; i < c; i++) {
		if (drawWindows[i].win) {
			drawWindows[i].win->CalcRects(clientRect.x + xOffset, clientRect.y + yOffset);
		}
	}
	drawRect.Offset(-x, -y);
	clientRect.Offset(-x, -y);
}

/*
================
idWindow::Redraw
================
*/
void idWindow::Redraw(float x, float y) {
	idStr str;

	if (r_skipGuiShaders.GetInteger() == 1 || dc == NULL ) {
		return;
	}

	int time = gui->GetTime();

	if ( flags & WIN_DESKTOP && r_skipGuiShaders.GetInteger() != 3 ) {
		RunTimeEvents( time );
	}

	if ( r_skipGuiShaders.GetInteger() == 2 ) {
		return;
	}

	// DG: allow scaling menus to 4:3
	bool fixupFor43 = false;
	if ( flags & WIN_DESKTOP ) {
		// only scale desktop windows (will automatically scale its sub-windows)
		// that EITHER have the scaleto43 flag set OR are fullscreen menus and r_scaleMenusTo43 is 1
		if( (flags & WIN_SCALETO43) ||
			( (flags & WIN_MENUGUI) && r_scaleMenusTo43.GetBool() && !(flags & WIN_NO_SCALETO43) )
			|| Gui_IsPreyFit43Overlay( gui ) )	// DUDE
		{
			fixupFor43 = true;
			dc->SetMenuScaleFix(true);
		}
	}

	if ( flags & WIN_SHOWTIME ) {
		dc->DrawText(va(" %0.1f seconds\n%s", (float)(time - timeLine) / 1000, gui->State().GetString("name")), 0.35f, 0, dc->colorWhite, idRectangle(100, 0, 80, 80), false);
	}

	if ( flags & WIN_SHOWCOORDS ) {
		dc->EnableClipping(false);
		sprintf(str, "x: %i y: %i  cursorx: %i cursory: %i", (int)rect.x(), (int)rect.y(), (int)gui->CursorX(), (int)gui->CursorY());
		dc->DrawText(str, 0.25f, 0, dc->colorWhite, idRectangle(0, 0, 100, 20), false);
		dc->EnableClipping(true);
	}

	if (!visible) {
		if (fixupFor43) { // DG: gotta reset that before returning this function
			dc->SetMenuScaleFix(false);
		}
		return;
	}

	CalcClientRect(0, 0);

	if ( preyWindowType == PREY_WIN_TABCONTAINER ) {
		PreyUpdateTabs( true );		// DUDE: a script may have set activeTab
	}

	SetFont();

	//#modified-fva; BEGIN
	/*
	//if (flags & WIN_DESKTOP) {
		// see if this window forces a new aspect ratio
		dc->SetSize(forceAspectWidth, forceAspectHeight);
	//}
	*/
	if (parent && parent->cstAnchor != idDeviceContext::CST_ANCHOR_NONE) {
		cstAnchor = parent->cstAnchor;
		cstAnchorTo = parent->cstAnchorTo;
		cstAnchorFactor = parent->cstAnchorFactor;
	}
	if (!cst_hudAdjustAspect.GetBool() || cstAnchor == idDeviceContext::CST_ANCHOR_NONE) {
		dc->SetSize(forceAspectWidth, forceAspectHeight);
	} else {
		// DG: if this Window uses anchors, it already is aspect-ratio-aware
		//     so a potentially active menuscalefix must be disabled
		//    (else it's "fixed" twice => wrong ratio in other direction)
		dc->SetMenuScaleFix(false);
		dc->CstSetSize(cstAnchor, cstAnchorTo, cstAnchorFactor);
	}
	//#modified-fva; END

	//FIXME: go to screen coord tracking
	drawRect.Offset(x, y);
	clientRect.Offset(x, y);
	textRect.Offset(x, y);
	actualX = drawRect.x;
	actualY = drawRect.y;

	idVec3	oldOrg;
	idMat3	oldTrans;

	dc->GetTransformInfo( oldOrg, oldTrans );

	SetupTransforms(x, y);
	//#modified-fva; BEGIN
	if (cstNoClipBackground) {
		dc->EnableClipping(false);
	}
	//#modified-fva; END

	DrawBackground(drawRect);

	//#modified-fva; BEGIN
	if (cstNoClipBackground) {
		dc->EnableClipping(true);
	}
	//#modified-fva; END
	DrawBorderAndCaption(drawRect);

	if ( !( flags & WIN_NOCLIP) ) {
		dc->PushClipRect(clientRect);
	}

	if ( r_skipGuiShaders.GetInteger() < 5 ) {
		Draw(time, x, y);
	}

	if ( gui_debug.GetInteger() ) {
		DebugDraw(time, x, y);
	}

	int c = drawWindows.Num();
	for ( int i = 0; i < c; i++ ) {
		if ( drawWindows[i].win ) {
			drawWindows[i].win->Redraw( clientRect.x + xOffset, clientRect.y + yOffset );
		} else {
			drawWindows[i].simp->Redraw( clientRect.x + xOffset, clientRect.y + yOffset );
		}
	}

	// Put transforms back to what they were before the children were processed
	dc->SetTransformInfo(oldOrg, oldTrans);

	if ( ! ( flags & WIN_NOCLIP ) ) {
		dc->PopClipRect();
	}

	if (gui_edit.GetBool()  || (flags & WIN_DESKTOP && !( flags & WIN_NOCURSOR )  && !hideCursor && (gui->Active() || ( flags & WIN_MENUGUI ) ))) {
		dc->SetTransformInfo(vec3_origin, mat3_identity);
		// DUDE: a menu laid out by AutoAnchorMenuFill draws its cursor as an anchored window
		// last in the desktop would leave it (the FakeDesktop of DUDE's main menu): unstretched
		if ( cstCursorCentered && cst_hudAdjustAspect.GetBool() ) {
			dc->SetMenuScaleFix( false );
			dc->CstSetSize( idDeviceContext::CST_ANCHOR_CENTER_CENTER, idDeviceContext::CST_ANCHOR_NONE, 0.0f );
		}
		gui->DrawCursor();
	}

	if (gui_debug.GetInteger() && flags & WIN_DESKTOP) {
		dc->EnableClipping(false);
		sprintf(str, "x: %1.f y: %1.f",  gui->CursorX(), gui->CursorY());
		dc->DrawText(str, 0.25, 0, dc->colorWhite, idRectangle(0, 0, 100, 20), false);
		dc->DrawText(gui->GetSourceFile(), 0.25, 0, dc->colorWhite, idRectangle(0, 20, 300, 20), false);
		dc->EnableClipping(true);
	}

	if (fixupFor43) { // DG: gotta reset that before returning this function
		dc->SetMenuScaleFix(false);
	}

	drawRect.Offset(-x, -y);
	clientRect.Offset(-x, -y);
	textRect.Offset(-x, -y);
}

/*
================
idWindow::SetDC
================
*/
void idWindow::SetDC(idDeviceContext *d) {
	dc = d;
	//if (flags & WIN_DESKTOP) {
		dc->SetSize(forceAspectWidth, forceAspectHeight);
	//}

	//#modified-fva; BEGIN
	if (parent && parent->cstAnchor != idDeviceContext::CST_ANCHOR_NONE) {
		cstAnchor = parent->cstAnchor;
		cstAnchorTo = parent->cstAnchorTo;
		cstAnchorFactor = parent->cstAnchorFactor;
	}
	//#modified-fva; END

	int c = children.Num();
	for (int i = 0; i < c; i++) {
		children[i]->SetDC(d);
	}
}

/*
================
idWindow::ArchiveToDictionary
================
*/
void idWindow::ArchiveToDictionary(idDict *dict, bool useNames) {
	//FIXME: rewrite without state
	int c = children.Num();
	for (int i = 0; i < c; i++) {
		children[i]->ArchiveToDictionary(dict);
	}
}

/*
================
idWindow::InitFromDictionary
================
*/
void idWindow::InitFromDictionary(idDict *dict, bool byName) {
	//FIXME: rewrite without state
	int c = children.Num();
	for (int i = 0; i < c; i++) {
		children[i]->InitFromDictionary(dict);
	}
}

/*
================
idWindow::CalcClientRect
================
*/
void idWindow::CalcClientRect(float xofs, float yofs) {
	drawRect = rect;

	if ( flags & WIN_INVERTRECT ) {
		drawRect.x = rect.x() - rect.w();
		drawRect.y = rect.y() - rect.h();
	}

	if (flags & (WIN_HCENTER | WIN_VCENTER) && parent) {
		// in this case treat xofs and yofs as absolute top left coords
		// and ignore the original positioning
		if (flags & WIN_HCENTER) {
			drawRect.x = (parent->rect.w() - rect.w()) / 2;
		} else {
			drawRect.y = (parent->rect.h() - rect.h()) / 2;
		}
	}

	drawRect.x += xofs;
	drawRect.y += yofs;

	clientRect = drawRect;
	if (rect.h() > 0.0 && rect.w() > 0.0) {

		if (flags & WIN_BORDER && borderSize != 0.0) {
			clientRect.x += borderSize;
			clientRect.y += borderSize;
			clientRect.w -= borderSize;
			clientRect.h -= borderSize;
		}

		textRect = clientRect;
		textRect.x += 2.0;
		textRect.w -= 2.0;
		textRect.y += 2.0;
		textRect.h -= 2.0;

		textRect.x += textAlignx;
		textRect.y += textAligny;

	}
	origin.Set( rect.x() + (rect.w() / 2 ), rect.y() + ( rect.h() / 2 ) );

}

/*
================
idWindow::SetupBackground
================
*/
void idWindow::SetupBackground() {
	if (backGroundName.Length()) {
		background = declManager->FindMaterial(backGroundName);
		background->SetImageClassifications( 1 );	// just for resource tracking
		if ( background && !background->TestMaterialFlag( MF_DEFAULTED ) ) {
			background->SetSort(SS_GUI );
		}
	}
	backGroundName.SetMaterialPtr(&background);
}

/*
================
idWindow::SetupFromState
================
*/
void idWindow::SetupFromState() {
	idStr str;
	background = NULL;

	SetupBackground();

	if (borderSize) {
		flags |= WIN_BORDER;
	}

	if (regList.FindReg("rotate") || regList.FindReg("shear")) {
		flags |= WIN_TRANSFORM;
	}

	CalcClientRect(0,0);
	if ( scripts[ ON_ACTION ] ) {
		cursor = idDeviceContext::CURSOR_HAND;
		preyCursorSet = true;
		flags |= WIN_CANFOCUS;
	}
}

/*
================
idWindow::Moved
================
*/
void idWindow::Moved() {
}

/*
================
idWindow::Sized
================
*/
void idWindow::Sized() {
}

/*
================
idWindow::GainFocus
================
*/
void idWindow::GainFocus() {
}

/*
================
idWindow::LoseFocus
================
*/
void idWindow::LoseFocus() {
}

/*
================
idWindow::GainCapture
================
*/
void idWindow::GainCapture() {
}

/*
================
idWindow::LoseCapture
================
*/
void idWindow::LoseCapture() {
	flags &= ~WIN_CAPTURE;
}

/*
================
idWindow::SetFlag
================
*/
void idWindow::SetFlag(unsigned int f) {
	flags |= f;
}

/*
================
idWindow::ClearFlag
================
*/
void idWindow::ClearFlag(unsigned int f) {
	flags &= ~f;
}


/*
================
idWindow::SetParent
================
*/
void idWindow::SetParent(idWindow *w) {
	parent = w;
}

/*
================
idWindow::GetCaptureChild
================
*/
idWindow *idWindow::GetCaptureChild() {
	if (flags & WIN_DESKTOP) {
		return gui->GetDesktop()->captureChild;
	}
	return NULL;
}

/*
================
idWindow::GetFocusedChild
================
*/
idWindow *idWindow::GetFocusedChild() {
	if (flags & WIN_DESKTOP) {
		return gui->GetDesktop()->focusedChild;
	}
	return NULL;
}


/*
================
idWindow::SetFocus
================
*/
idWindow *idWindow::SetFocus(idWindow *w, bool scripts) {
	// only one child can have the focus
	idWindow *lastFocus = NULL;
	if (w->flags & WIN_CANFOCUS) {
		lastFocus = gui->GetDesktop()->focusedChild;
		if ( lastFocus ) {
			lastFocus->flags &= ~WIN_FOCUS;
			lastFocus->LoseFocus();
		}

		//  call on lose focus
		if ( scripts && lastFocus ) {
			// calling this broke all sorts of guis
			// lastFocus->RunScript(ON_MOUSEEXIT);
		}
		//  call on gain focus
		if ( scripts && w ) {
			// calling this broke all sorts of guis
			// w->RunScript(ON_MOUSEENTER);
		}

		w->flags |= WIN_FOCUS;
		w->GainFocus();
		gui->GetDesktop()->focusedChild = w;
	}

	return lastFocus;
}

/*
================
idWindow::ParseScript
================
*/
bool idWindow::ParseScript(idParser *src, idGuiScriptList &list, int *timeParm, bool elseBlock ) {

	bool	ifElseBlock = false;

	idToken token;

	// scripts start with { ( unless parm is true ) and have ; separated command lists.. commands are command,
	// arg.. basically we want everything between the { } as it will be interpreted at
	// run time

	if ( elseBlock ) {
		src->ReadToken ( &token );

		if ( !token.Icmp ( "if" ) ) {
			ifElseBlock = true;
		}

		src->UnreadToken ( &token );

		if ( !ifElseBlock && !src->ExpectTokenString( "{" ) ) {
			return false;
		}
	}
	else if ( !src->ExpectTokenString( "{" ) ) {
		return false;
	}

	int nest = 0;

	while (1) {
		if ( !src->ReadToken(&token) ) {
			src->Error( "Unexpected end of file" );
			return false;
		}

		if ( token == "{" ) {
			nest++;
		}

		if ( token == "}" ) {
			if (nest-- <= 0) {
				return true;
			}
		}

		idGuiScript *gs = new idGuiScript();
		if (token.Icmp("if") == 0) {
			gs->conditionReg = ParseExpression(src);
			gs->ifList = new idGuiScriptList();
			ParseScript(src, *gs->ifList, NULL);
			if (src->ReadToken(&token)) {
				if (token == "else") {
					gs->elseList = new idGuiScriptList();
					// pass true to indicate we are parsing an else condition
					ParseScript(src, *gs->elseList, NULL, true );
				} else {
					src->UnreadToken(&token);
				}
			}

			list.Append(gs);

			// if we are parsing an else if then return out so
			// the initial "if" parser can handle the rest of the tokens
			if ( ifElseBlock ) {
				return true;
			}
			continue;
		} else {
			src->UnreadToken(&token);
		}

		// empty { } is not allowed
		if ( token == "{" ) {
			 src->Error ( "Unexpected {" );
			 delete gs;
			 return false;
		}

		gs->Parse(src);
		list.Append(gs);
	}

}

/*
================
idWindow::SaveExpressionParseState
================
*/
void idWindow::SaveExpressionParseState() {
	saveTemps = (bool*)Mem_Alloc(MAX_EXPRESSION_REGISTERS * sizeof(bool));
	memcpy(saveTemps, registerIsTemporary, MAX_EXPRESSION_REGISTERS * sizeof(bool));
}

/*
================
idWindow::RestoreExpressionParseState
================
*/
void idWindow::RestoreExpressionParseState() {
	memcpy(registerIsTemporary, saveTemps, MAX_EXPRESSION_REGISTERS * sizeof(bool));
	Mem_Free(saveTemps);
}

/*
================
idWindow::ParseScriptEntry
================
*/
bool idWindow::ParseScriptEntry(const char *name, idParser *src) {
	for (int i = 0; i < SCRIPT_COUNT; i++) {
		if ( i >= ON_TABACTIVATE && !Gui_IsPreyTitle() ) {
			continue;		// DUDE: a Prey event; the other titles parse what they always did
		}
		if (idStr::Icmp(name, ScriptNames[i]) == 0) {
			delete scripts[i];
			scripts[i] = new idGuiScriptList;
			return ParseScript(src, *scripts[i]);
		}
	}
	return false;
}

/*
================
idWindow::DisableRegister
================
*/
void idWindow::DisableRegister(const char *_name) {
	idRegister *reg = RegList()->FindReg(_name);
	if (reg) {
		reg->Enable(false);
	}
}

/*
================
idWindow::PostParse
================
*/
void idWindow::PostParse() {
	if ( preyWindowType == PREY_WIN_CREDIT || preyWindowType == PREY_WIN_SPLINE ) {
		PreyCreateCreditVars();		// DUDE: before FixupParms resolves the scripts' "CreditLine1::onCallReset"
	}
	if ( preyWindowType == PREY_WIN_TABCONTAINER ) {
		preyActiveTab = -1;
		PreyUpdateTabs( false );	// DUDE: show the Prey container's first page, without its onTabActivate
	}
}

/*
================
idWindow::GetWinVarOffset
================
*/
intptr_t idWindow::GetWinVarOffset( idWinVar *wv, drawWin_t* owner) {
	intptr_t ret = -1;

	if ( wv == &rect ) {
		ret = (ptrdiff_t)&this->rect - (ptrdiff_t)this;
	}

	if ( wv == &backColor ) {
		ret = (ptrdiff_t)&this->backColor - (ptrdiff_t)this;
	}

	if ( wv == &matColor ) {
		ret = (ptrdiff_t)&this->matColor - (ptrdiff_t)this;
	}

	if ( wv == &foreColor ) {
		ret = (ptrdiff_t)&this->foreColor - (ptrdiff_t)this;
	}

	if ( wv == &hoverColor ) {
		ret = (ptrdiff_t)&this->hoverColor - (ptrdiff_t)this;
	}

	if ( wv == &borderColor ) {
		ret = (ptrdiff_t)&this->borderColor - (ptrdiff_t)this;
	}

	if ( wv == &textScale ) {
		ret = (ptrdiff_t)&this->textScale - (ptrdiff_t)this;
	}

	if ( wv == &rotate ) {
		ret = (ptrdiff_t)&this->rotate - (ptrdiff_t)this;
	}

	//#modified-fva; BEGIN
	if (wv == &cstAnchorFactor) {
		ret = (ptrdiff_t)&this->cstAnchorFactor - (ptrdiff_t)this;
	}
	//#modified-fva; END

	if ( ret != -1 ) {
		owner->win = this;
		return ret;
	}

	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		if ( drawWindows[i].win ) {
			ret = drawWindows[i].win->GetWinVarOffset( wv, owner );
		} else {
			ret = drawWindows[i].simp->GetWinVarOffset( wv, owner );
		}
		if ( ret != -1 ) {
			break;
		}
	}

	return ret;
}

/*
================
idWindow::GetWinVarByName
================
*/
idWinVar *idWindow::GetWinVarByName(const char *_name, bool fixup, drawWin_t** owner) {
	idWinVar *retVar = NULL;

	if ( owner ) {
		*owner = NULL;
	}

	if (idStr::Icmp(_name, "notime") == 0) {
		retVar = &noTime;
	} // FIXME: why does all this code not use "else if"?!
	if (idStr::Icmp(_name, "background") == 0) {
		retVar = &backGroundName;
	}
	if (idStr::Icmp(_name, "visible") == 0) {
		retVar = &visible;
	}
	if (idStr::Icmp(_name, "rect") == 0) {
		retVar = &rect;
	}
	if (idStr::Icmp(_name, "backColor") == 0) {
		retVar = &backColor;
	}
	if (idStr::Icmp(_name, "matColor") == 0) {
		retVar = &matColor;
	}
	if (idStr::Icmp(_name, "foreColor") == 0) {
		retVar = &foreColor;
	}
	if (idStr::Icmp(_name, "hoverColor") == 0) {
		retVar = &hoverColor;
	}
	if (idStr::Icmp(_name, "borderColor") == 0) {
		retVar = &borderColor;
	}
	if (idStr::Icmp(_name, "textScale") == 0) {
		retVar = &textScale;
	}
	if (idStr::Icmp(_name, "rotate") == 0) {
		retVar = &rotate;
	}
	// DUDE: Quake 4
	if (idStr::Icmp(_name, "textspacing") == 0) {
		retVar = &textSpacing;
	}
	if (idStr::Icmp(_name, "textstyle") == 0) {
		retVar = &textStyle;
	}
	if (idStr::Icmp(_name, "noEvents") == 0) {
		retVar = &noEvents;
	}
	if (idStr::Icmp(_name, "text") == 0) {
		retVar = &text;
	}
	if (idStr::Icmp(_name, "backGroundName") == 0) {
		retVar = &backGroundName;
	}
	if (idStr::Icmp(_name, "hidecursor") == 0) {
		retVar = &hideCursor;
	}
	//#modified-fva; BEGIN
	if (idStr::Icmp(_name, "cstAnchor") == 0) {
		retVar = &cstAnchor;
	} else if (idStr::Icmp(_name, "cstAnchorTo") == 0) {
		retVar = &cstAnchorTo;
	} else if (idStr::Icmp(_name, "cstAnchorFactor") == 0) {
		retVar = &cstAnchorFactor;
	}
	//#modified-fva; END

	idStr key = _name;
	bool guiVar = (key.Find(VAR_GUIPREFIX) >= 0);
	int c = definedVars.Num();
	for (int i = 0; i < c; i++) {
		if (idStr::Icmp(_name, (guiVar) ? va("%s",definedVars[i]->GetName()) : definedVars[i]->GetName()) == 0) {
			retVar = definedVars[i];
			break;
		}
	}

	// DUDE: Quake 4 single-channel colour (matcolor_w ...): a view onto one component of
	// one of this window's colours, created on first use and kept in definedVars, so the
	// lookup above finds it next time and the window frees it
	if ( retVar == NULL ) {
		retVar = ColorComponentVar( _name );
	}

	if (retVar) {
		if (fixup && *_name != '$') {
			DisableRegister(_name);
		}

		if ( owner && parent ) {
			*owner = parent->FindChildByName ( name );
		}

		return retVar;
	}

	int len = key.Length();
	if ( len > 5 && guiVar ) {
		idWinVar *var = new idWinStr;
		var->Init(_name, this);
		definedVars.Append(var);
		return var;
	} else if (fixup) {
		int n = key.Find("::");
		if (n > 0) {
			idStr winName = key.Left(n);
			idStr var = key.Right(key.Length() - n - 2);
			drawWin_t *win = GetGui()->GetDesktop()->FindChildByName(winName);
			if (win) {
				if (win->win) {
					return win->win->GetWinVarByName(var, false, owner);
				} else {
					if ( owner ) {
						*owner = win;
					}
					return win->simp->GetWinVarByName(var);
				}
			}
		}
	}
	return NULL;
}

/*
================
idWindow::ParseString
================
*/
void idWindow::ParseString(idParser *src, idStr &out) {
	idToken tok;
	if (src->ReadToken(&tok)) {
		out = tok;
	}
}

/*
================
idWindow::ParseVec4
================
*/
void idWindow::ParseVec4(idParser *src, idVec4 &out) {
	idToken tok;
	src->ReadToken(&tok);
	out.x = atof(tok);
	src->ExpectTokenString(",");
	src->ReadToken(&tok);
	out.y = atof(tok);
	src->ExpectTokenString(",");
	src->ReadToken(&tok);
	out.z = atof(tok);
	src->ExpectTokenString(",");
	src->ReadToken(&tok);
	out.w = atof(tok);
}

/*
================
idWindow::ParseInternalVar
================
*/
bool idWindow::ParseInternalVar(const char *_name, idParser *src) {

	if (idStr::Icmp(_name, "showtime") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_SHOWTIME;
		}
		return true;
	}
	if (idStr::Icmp(_name, "showcoords") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_SHOWCOORDS;
		}
		return true;
	}
	// DG: added this window flag for Windows that should be scaled to 4:3
	//     (with "empty" bars left/right or above/below)
	if (idStr::Icmp(_name, "scaleto43") == 0) {
		int scaleTo43 = src->ParseInt();
		if(scaleTo43 > 0) {
			flags |= WIN_SCALETO43;
		} else if(scaleTo43 == 0) {
			flags |= WIN_NO_SCALETO43;
		}
		return true;
	}
	// DG end
	if (idStr::Icmp(_name, "forceaspectwidth") == 0) {
		forceAspectWidth = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "forceaspectheight") == 0) {
		forceAspectHeight = src->ParseFloat();
		return true;
	}
	if ( idStr::Icmp( _name, "matscale" ) == 0 && Gui_IsPreyTitle() ) {
		// DUDE: Prey's "matscale x, y" - matScaleX and matScaleY in one (noninteract_meter's tiled border)
		matScalex = src->ParseFloat();
		idToken tok;
		if ( src->ReadToken( &tok ) && tok != "," ) {
			src->UnreadToken( &tok );
		}
		matScaley = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "matscalex") == 0) {
		matScalex = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "matscaley") == 0) {
		matScaley = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "bordersize") == 0) {
		borderSize = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "nowrap") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_NOWRAP;
		}
		return true;
	}
	if (idStr::Icmp(_name, "shadow") == 0) {
		textShadow = src->ParseInt();
		return true;
	}
	if (idStr::Icmp(_name, "textalign") == 0) {
		textAlign = src->ParseInt();
		return true;
	}
	if (idStr::Icmp(_name, "textalignx") == 0) {
		textAlignx = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "textaligny") == 0) {
		textAligny = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "shear") == 0 && Gui_IsPreyTitle()) {
		// DUDE: Prey's shear takes expressions - the credits' "shear 0, ("shearvalue")", the jukebox's
		// "shear 0, "gui::amplitude"" - read every frame (SetupTransforms)
		preyShearRegs[0] = ParseExpression( src );
		idToken tok;
		src->ReadToken( &tok );
		if ( tok.Icmp( "," ) ) {
			src->Error( "Expected comma in shear definiation" );
			return false;
		}
		preyShearRegs[1] = ParseExpression( src );
		return true;
	}
	if (idStr::Icmp(_name, "shear") == 0) {
		shear.x = src->ParseFloat();
		idToken tok;
		src->ReadToken( &tok );
		if ( tok.Icmp( "," ) ) {
			src->Error( "Expected comma in shear definiation" );
			return false;
		}
		shear.y = src->ParseFloat();
		return true;
	}
	if (idStr::Icmp(_name, "wantenter") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_WANTENTER;
		}
		return true;
	}
	if (idStr::Icmp(_name, "naturalmatscale") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_NATURALMAT;
		}
		return true;
	}
	if (idStr::Icmp(_name, "noclip") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_NOCLIP;
		}
		return true;
	}
	if ( idStr::Icmp( _name, "cursor" ) == 0 && Gui_IsPreyTitle() ) {
		// DUDE: Prey's "cursor N" (0 its default pointer, 1 the hand, 2 the Earth cursor; DeviceContext Init)
		cursor = (unsigned char)idMath::ClampInt( 0, idDeviceContext::CURSOR_COUNT - 1, src->ParseInt() );
		preyCursorSet = true;
		return true;
	}
	if (idStr::Icmp(_name, "nocursor") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_NOCURSOR;
		}
		return true;
	}
	if (idStr::Icmp(_name, "menugui") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_MENUGUI;
		}
		return true;
	}
	if (idStr::Icmp(_name, "modal") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_MODAL;
		}
		return true;
	}
	if (idStr::Icmp(_name, "invertrect") == 0) {
		if ( src->ParseBool() ) {
			flags |= WIN_INVERTRECT;
		}
		return true;
	}
	if (idStr::Icmp(_name, "name") == 0) {
		ParseString(src, name);
		return true;
	}
	if (idStr::Icmp(_name, "play") == 0) {
		common->Warning( "play encountered during gui parse.. see Robert\n" );
		idStr playStr;
		ParseString(src, playStr);
		return true;
	}
	if (idStr::Icmp(_name, "comment") == 0) {
		ParseString(src, comment);
		return true;
	}
	if ( idStr::Icmp( _name, "font" ) == 0 ) {
		idStr fontStr;
		ParseString( src, fontStr );
		fontNum = dc->FindFont( fontStr );
		return true;
	}
	// DUDE: Quake 4 window properties
	if ( idStr::Icmp( _name, "textspacing" ) == 0 ) {
		textSpacing = src->ParseFloat();
		return true;
	}
	if ( idStr::Icmp( _name, "textstyle" ) == 0 ) {
		textStyle = src->ParseInt();
		return true;
	}
	if ( idStr::Icmp( _name, "alwaysthink" ) == 0 ) {
		if ( src->ParseBool() ) {
			flags |= WIN_ALWAYSTHINK;
		}
		return true;
	}
	if ( idStr::Icmp( _name, "selected" ) == 0 ) {		// editor selection state saved into a few retail GUIs
		src->ParseInt();
		return true;
	}
	if ( idStr::Icmp( _name, "fontsize" ) == 0 ) {		// unused: the point size comes from textscale
		src->ParseFloat();
		return true;
	}
	if ( idStr::Icmp( _name, "defineicon" ) == 0 ) {
		// defineicon "code" "material" names the icon a ^iCODE text escape draws. Only the
		// multiplayer server browser inserts those (no retail text contains one), so the
		// escape is drawn with the multiplayer work; parsed here so the window stays in sync.
		idStr code, material;
		ParseString( src, code );
		ParseString( src, material );
		return true;
	}

	//#modified-fva; BEGIN
	if (idStr::Icmp(_name, "cstNoClipBackground") == 0) {
		cstNoClipBackground = src->ParseBool();
		return true;
	}
	//#modified-fva; END

	return false;
}

/*
================
idWindow::ParseRegEntry
================
*/
bool idWindow::ParseRegEntry(const char *name, idParser *src) {
	idStr work;
	work = name;
	work.ToLower();

	idWinVar *var = GetWinVarByName(work, false);
	if ( var ) {
		for (int i = 0; i < NumRegisterVars; i++) {
			if (idStr::Icmp(work, RegisterVars[i].name) == 0) {
				regList.AddReg(work, RegisterVars[i].type, src, this, var);
				return true;
			}
		}
	}

	// not predefined so just read the next token and add it to the state
	idToken tok;
	idVec4 v;
	idWinInt *vari;
	idWinFloat *varf;
	idWinStr *vars;
	if (src->ReadToken(&tok)) {
		// DUDE: Prey only - a value list ("margins 25, 25, 7, 0") or a negative number, which the
		// lexer splits in two, stays one string variable
		idStr list = tok;
		// (punctuation only: a quoted "-", help.gui's minus key, is a value of its own)
		if ( tok == "-" && tok.type == TT_PUNCTUATION && Gui_IsPreyTitle() && src->ReadToken( &tok ) ) {
			list += tok;
		}
		Gui_ReadPreyValueList( src, list, work, gui );
		if ( list != tok ) {
			if ( var ) {
				var->Set( list );
			} else {
				vars = new idWinStr();
				*vars = list;
				vars->SetName( work );
				definedVars.Append( vars );
			}
			return true;
		}
		if (var) {
			var->Set(tok);
			return true;
		}
		switch (tok.type) {
			case TT_NUMBER :
				if (tok.subtype & TT_INTEGER) {
					vari = new idWinInt();
					*vari = atoi(tok);
					vari->SetName(work);
					definedVars.Append(vari);
				} else if (tok.subtype & TT_FLOAT) {
					varf = new idWinFloat();
					*varf = atof(tok);
					varf->SetName(work);
					definedVars.Append(varf);
				} else {
					vars = new idWinStr();
					*vars = tok;
					vars->SetName(work);
					definedVars.Append(vars);
				}
				break;
			default :
				vars = new idWinStr();
				*vars = tok;
				vars->SetName(work);
				definedVars.Append(vars);
				break;
		}
	}

	return true;
}

/*
================
idWindow::SetInitialState
================
*/
void idWindow::SetInitialState(const char *_name) {
	name = _name;
	matScalex = 1.0;
	matScaley = 1.0;
	forceAspectWidth = 640.0;
	forceAspectHeight = 480.0;
	noTime = false;
	visible = true;
	flags = 0;
}

/*
================
idWindow::Parse
================
*/
bool idWindow::Parse( idParser *src, bool rebuild) {
	idToken token, token2, token3, token4, token5, token6, token7;
	idStr work;

	if (rebuild) {
		// DUDE: the Prey window type the parent set before this parse (PREY_WIN_NONE for the other
		// titles) outlives CleanUp, whose CommonInit clears it
		const int keepPreyType = preyWindowType;
		CleanUp();
		preyWindowType = keepPreyType;
	}

	drawWin_t dwt;

	timeLineEvents.Clear();
	transitions.Clear();

	namedEvents.DeleteContents( true );

	src->ExpectTokenType( TT_NAME, 0, &token );

	SetInitialState(token);

	src->ExpectTokenString( "{" );
	src->ExpectAnyToken( &token );

	bool ret = true;

	// attach a window wrapper to the window if the gui editor is running
#ifdef ID_ALLOW_TOOLS
	if ( com_editors & EDITOR_GUI ) {
		new rvGEWindowWrapper ( this, rvGEWindowWrapper::WT_NORMAL );
	}
#endif

	while( token != "}" ) {
		// track what was parsed so we can maintain it for the guieditor
		src->SetMarker ( );

		if ( Gui_IsPreyTitle() && token.Icmp( "bindKeyDef" ) == 0 ) {
			// DUDE: Prey's bindKeyDef is Doom 3's bindDef - the keys bound to its "bind" command, a click
			// binds the next key ("Click on the bindings below to associate a key with an action") - with a
			// groupColor the help screen's keyboard paints those keys in (DrawPreyKey)
			idBindWindow *win = new idBindWindow(dc, gui);
			win->SetPreyWindowType( PREY_WIN_BINDKEY );
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "windowDef" || token == "animationDef" || Gui_PreyStandInWindowType( token, gui ) ) {
			if (token == "animationDef") {
				visible = false;
				rect = idRectangle(0,0,0,0);
			}
			const int preyType = Gui_PreyWindowTypeOf( token );		// DUDE: Prey's window types (P4)
			src->ExpectTokenType( TT_NAME, 0, &token );
			token2 = token;
			src->UnreadToken(&token);
			drawWin_t *dw = FindChildByName(token2.c_str());
			if (dw && dw->win) {
				dw->win->SetPreyWindowType( preyType );
				SaveExpressionParseState();
				dw->win->Parse(src, rebuild);
				RestoreExpressionParseState();
			} else {
				idWindow *win = new idWindow(dc, gui);
				win->SetPreyWindowType( preyType );
				SaveExpressionParseState();
				win->Parse(src, rebuild);
				RestoreExpressionParseState();
				win->SetParent(this);
				dwt.simp = NULL;
				dwt.win = NULL;
				if (win->IsSimple()) {
					idSimpleWindow *simple = new idSimpleWindow(win);
					dwt.simp = simple;
					drawWindows.Append(dwt);
					delete win;
				} else {
					AddChild(win);
					SetFocus(win,false);
					dwt.win = win;
					drawWindows.Append(dwt);
				}
			}
		}
		else if ( token == "editDef" ) {
			idEditWindow *win = new idEditWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "choiceDef" ) {
			idChoiceWindow *win = new idChoiceWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "sliderDef" ) {
			idSliderWindow *win = new idSliderWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "markerDef" ) {
			idMarkerWindow *win = new idMarkerWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "bindDef" ) {
			idBindWindow *win = new idBindWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "listDef" ) {
			idListWindow *win = new idListWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "fieldDef" ) {
			idFieldWindow *win = new idFieldWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "renderDef" ) {
			idRenderWindow *win = new idRenderWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "gameSSDDef" ) {
			idGameSSDWindow *win = new idGameSSDWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "gameBearShootDef" ) {
			idGameBearShootWindow *win = new idGameBearShootWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
		else if ( token == "gameBustOutDef" ) {
			idGameBustOutWindow *win = new idGameBustOutWindow(dc, gui);
			SaveExpressionParseState();
			win->Parse(src, rebuild);
			RestoreExpressionParseState();
			AddChild(win);
			win->SetParent(this);
			dwt.simp = NULL;
			dwt.win = win;
			drawWindows.Append(dwt);
		}
//
//  added new onEvent
		else if ( token == "onNamedEvent" ) {
			// Read the event name
			if ( !src->ReadToken(&token) ) {
				src->Error( "Expected event name" );
				return false;
			}

			rvNamedEvent* ev = new rvNamedEvent ( token );

			src->SetMarker ( );

			if ( !ParseScript ( src, *ev->mEvent ) ) {
				ret = false;
				break;
			}

			// If we are in the gui editor then add the internal var to the
			// the wrapper
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;
				idStr out;

				// Grab the string from the last marker
				src->GetStringFromMarker ( str, false );

				// Parse it one more time to knock unwanted tabs out
				idLexer src2( str, str.Length(), "", src->GetFlags() );
				src2.ParseBracedSectionExact ( out, 1);

				// Save the script
				rvGEWindowWrapper::GetWrapper ( this )->GetScriptDict().Set ( va("onEvent %s", token.c_str()), out );
			}
#endif
			namedEvents.Append(ev);
		}
		else if ( token == "onTime" ) {
			idTimeLineEvent *ev = new idTimeLineEvent;

			if ( !src->ReadToken(&token) ) {
				src->Error( "Unexpected end of file" );
				return false;
			}
			// DUDE: Quake 4 "onTime +N" = N ms after this window's previous onTime (0 if none).
			// The lexer returns '+' on its own; reading it as the time (atoi -> 0) used to leave
			// the number where the script's '{' was expected, abandon the rest of the window and
			// desynchronise every window after it.
			bool relativeTime = false;
			if ( token == "+" ) {
				relativeTime = true;
				if ( !src->ReadToken( &token ) ) {
					src->Error( "Unexpected end of file" );
					return false;
				}
			}
			ev->time = atoi(token.c_str());
			if ( relativeTime && timeLineEvents.Num() > 0 ) {
				ev->time += timeLineEvents[timeLineEvents.Num() - 1]->time;
			}

			// reset the mark since we dont want it to include the time
			src->SetMarker ( );

			if (!ParseScript(src, *ev->event, &ev->time)) {
				ret = false;
				break;
			}

			// add the script to the wrappers script list
			// If we are in the gui editor then add the internal var to the
			// the wrapper
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;
				idStr out;

				// Grab the string from the last marker
				src->GetStringFromMarker ( str, false );

				// Parse it one more time to knock unwanted tabs out
				idLexer src2( str, str.Length(), "", src->GetFlags() );
				src2.ParseBracedSectionExact ( out, 1);

				// Save the script
				rvGEWindowWrapper::GetWrapper ( this )->GetScriptDict().Set ( va("onTime %d", ev->time), out );
			}
#endif
			// this is a timeline event
			ev->pending = true;
			timeLineEvents.Append(ev);
		}
		else if ( token == "definefloat" ) {
			src->ReadToken(&token);
			work = token;
			work.ToLower();
			idWinFloat *varf = new idWinFloat();
			varf->SetName(work);
			definedVars.Append(varf);

			// add the float to the editors wrapper dict
			// Set the marker after the float name
			src->SetMarker ( );

			// Read in the float
			regList.AddReg(work, idRegister::FLOAT, src, this, varf);

			// If we are in the gui editor then add the float to the defines
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;

				// Grab the string from the last marker and save it in the wrapper
				src->GetStringFromMarker ( str, true );
				rvGEWindowWrapper::GetWrapper ( this )->GetVariableDict().Set ( va("definefloat\t\"%s\"",token.c_str()), str );
			}
#endif
		}
		else if ( token == "definevec4" ) {
			src->ReadToken(&token);
			work = token;
			work.ToLower();
			idWinVec4 *var = new idWinVec4();
			var->SetName(work);

			// set the marker so we can determine what was parsed
			// set the marker after the vec4 name
			src->SetMarker ( );

			// FIXME: how about we add the var to the desktop instead of this window so it won't get deleted
			//        when this window is destoyed which even happens during parsing with simple windows ?
			//definedVars.Append(var);
			gui->GetDesktop()->definedVars.Append( var );
			gui->GetDesktop()->regList.AddReg( work, idRegister::VEC4, src, gui->GetDesktop(), var );

			// store the original vec4 for the editor
			// If we are in the gui editor then add the float to the defines
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;

				// Grab the string from the last marker and save it in the wrapper
				src->GetStringFromMarker ( str, true );
				rvGEWindowWrapper::GetWrapper ( this )->GetVariableDict().Set ( va("definevec4\t\"%s\"",token.c_str()), str );
			}
#endif
		}
		else if ( token == "float" ) {
			src->ReadToken(&token);
			work = token;
			work.ToLower();
			idWinFloat *varf = new idWinFloat();
			varf->SetName(work);
			definedVars.Append(varf);

			// add the float to the editors wrapper dict
			// set the marker to after the float name
			src->SetMarker ( );

			// Parse the float
			regList.AddReg(work, idRegister::FLOAT, src, this, varf);

			// If we are in the gui editor then add the float to the defines
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;

				// Grab the string from the last marker and save it in the wrapper
				src->GetStringFromMarker ( str, true );
				rvGEWindowWrapper::GetWrapper ( this )->GetVariableDict().Set ( va("float\t\"%s\"",token.c_str()), str );
			}
#endif
		}
		else if (ParseScriptEntry(token, src)) {
			// add the script to the wrappers script list
			// If we are in the gui editor then add the internal var to the
			// the wrapper
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;
				idStr out;

				// Grab the string from the last marker
				src->GetStringFromMarker ( str, false );

				// Parse it one more time to knock unwanted tabs out
				idLexer src2( str, str.Length(), "", src->GetFlags() );
				src2.ParseBracedSectionExact ( out, 1);

				// Save the script
				rvGEWindowWrapper::GetWrapper ( this )->GetScriptDict().Set ( token, out );
			}
#endif
		} else if (ParseInternalVar(token, src)) {
			// gui editor support
			// If we are in the gui editor then add the internal var to the
			// the wrapper
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;
				src->GetStringFromMarker ( str );
				rvGEWindowWrapper::GetWrapper ( this )->SetStateKey ( token, str, false );
			}
#endif
		}
		else if ( Gui_SkipPreyEventBlock( token, src, gui ) ) {
			// DUDE: a Prey event block this window does not have (P4)
		}
		else {
			ParseRegEntry(token, src);
			// hook into the main window parsing for the gui editor
			// If we are in the gui editor then add the internal var to the
			// the wrapper
#ifdef ID_ALLOW_TOOLS
			if ( com_editors & EDITOR_GUI ) {
				idStr str;
				src->GetStringFromMarker ( str );
				rvGEWindowWrapper::GetWrapper ( this )->SetStateKey ( token, str, false );
			}
#endif
		}
		if ( !src->ReadToken( &token ) ) {
			src->Error( "Unexpected end of file" );
			ret = false;
			break;
		}
	}

	if (ret) {
		EvalRegs(-1, true);
	}

	SetupFromState();
	PostParse();

	// hook into the main window parsing for the gui editor
	// If we are in the gui editor then add the internal var to the
	// the wrapper
#ifdef ID_ALLOW_TOOLS
	if ( com_editors & EDITOR_GUI ) {
		rvGEWindowWrapper::GetWrapper ( this )->Finish ( );
	}
#endif

	return ret;
}

/*
================
idWindow::FindSimpleWinByName
================
*/
idSimpleWindow *idWindow::FindSimpleWinByName(const char *_name) {
	int c = drawWindows.Num();
	for (int i = 0; i < c; i++) {
		if (drawWindows[i].simp == NULL) {
			continue;
		}
		if ( idStr::Icmp(drawWindows[i].simp->name, _name) == 0 ) {
			return drawWindows[i].simp;
		}
	}
	return NULL;
}

/*
================
idWindow::FindChildByName
================
*/
drawWin_t *idWindow::FindChildByName(const char *_name) {
	static drawWin_t dw;
	if (idStr::Icmp(name,_name) == 0) {
		dw.simp = NULL;
		dw.win = this;
		return &dw;
	}
	int c = drawWindows.Num();
	for (int i = 0; i < c; i++) {
		if (drawWindows[i].win) {
			if (idStr::Icmp(drawWindows[i].win->name, _name) == 0) {
				return &drawWindows[i];
			}
			drawWin_t *win = drawWindows[i].win->FindChildByName(_name);
			if (win) {
				return win;
			}
		} else {
			if (idStr::Icmp(drawWindows[i].simp->name, _name) == 0) {
				return &drawWindows[i];
			}
		}
	}
	return NULL;
}

/*
================
idWindow::GetStrPtrByName
================
*/
idStr* idWindow::GetStrPtrByName(const char *_name) {
	return NULL;
}

/*
================
idWindow::AddTransition
================
*/
void idWindow::AddTransition(idWinVar *dest, idVec4 from, idVec4 to, int time, float accelTime, float decelTime) {
	idTransitionData data;
	data.data = dest;
	data.interp.Init(gui->GetTime(), accelTime * time, decelTime * time, time, from, to);
	transitions.Append(data);
}

/*
================
idWindow::ClearTransitions

DUDE: Quake 4's stopTransitions "window": drop the transitions that window started (they
are owned by the window whose script ran `transition`), leaving every animated value where
it is. Its timeline keeps running; the GUIs follow it with a resetTime of the reverse
animation.
================
*/
void idWindow::ClearTransitions() {
	transitions.SetNum( 0, false );
	flags &= ~WIN_INTRANSITION;
}

/*
================
idWindow::RunInitScripts

DUDE: Quake 4's onInit, parent first, then every child.
================
*/
void idWindow::RunInitScripts() {
	RunScript( ON_INIT );
	for ( int i = 0; i < children.Num(); i++ ) {
		children[i]->RunInitScripts();
	}
}

/*
================
idWindow::ColorComponentVar

DUDE: "forecolor_w" -> a view onto component 3 of this window's foreColor. Any of the
window's own idWinVec4 vars qualifies (forecolor, backcolor, matcolor, hovercolor,
bordercolor, definevec4 names). Created once and kept in definedVars.
================
*/
idWinVar *idWindow::ColorComponentVar( const char *_name ) {
	// only this window's own plain variable names: "win::var" is split by the caller, and a
	// lookup of a "gui::" or "$" base would create and bind a state variable as a side effect
	if ( _name[0] == '$' || strchr( _name, ':' ) != NULL ) {
		return NULL;
	}
	idStr base;
	int component;
	if ( !idWinVec4Component::SplitName( _name, base, component ) ) {
		return NULL;
	}
	idWinVec4 *vec = dynamic_cast<idWinVec4*>( GetWinVarByName( base, false ) );
	if ( vec == NULL ) {
		return NULL;
	}
	idWinVec4Component *var = new idWinVec4Component( vec, component );
	var->SetName( _name );
	definedVars.Append( var );
	return var;
}


/*
================
idWindow::StartTransition
================
*/
void idWindow::StartTransition() {
	flags |= WIN_INTRANSITION;
}

/*
================
idWindow::ResetCinematics
================
*/
void idWindow::ResetCinematics() {
	if ( background ) {
		background->ResetCinematicTime( gui->GetTime() );
	}
}

/*
================
idWindow::ResetTime
================
*/
void idWindow::ResetTime(int t) {

	timeLine = gui->GetTime() - t;

	int i, c = timeLineEvents.Num();
	for ( i = 0; i < c; i++ ) {
		if ( timeLineEvents[i]->time >= t ) {
			timeLineEvents[i]->pending = true;
		}
	}

	noTime = false;

	c = transitions.Num();
	for ( i = 0; i < c; i++ ) {
		idTransitionData *data = &transitions[i];
		if ( data->interp.IsDone( gui->GetTime() ) && data->data ) {
			transitions.RemoveIndex( i );
			i--;
			c--;
		}
	}

}


/*
================
idWindow::RunScriptList
================
*/
bool idWindow::RunScriptList(idGuiScriptList *src) {
	if (src == NULL) {
		return false;
	}
	src->Execute(this);
	return true;
}

/*
================
idWindow::RunScript
================
*/
bool idWindow::RunScript(int n) {
	if (n >= ON_MOUSEENTER && n < SCRIPT_COUNT) {
		return RunScriptList(scripts[n]);
	}
	return false;
}

/*
================
idWindow::ExpressionConstant
================
*/
int idWindow::ExpressionConstant(float f) {
	int		i;

	for ( i = WEXP_REG_NUM_PREDEFINED ; i < expressionRegisters.Num() ; i++ ) {
		if ( !registerIsTemporary[i] && expressionRegisters[i] == f ) {
			return i;
		}
	}
	if ( expressionRegisters.Num() == MAX_EXPRESSION_REGISTERS ) {
		common->Warning( "expressionConstant: gui %s hit MAX_EXPRESSION_REGISTERS", gui->GetSourceFile() );
		return 0;
	}

	int c = expressionRegisters.Num();
	if (i > c) {
		while (i > c) {
			expressionRegisters.Append(-9999999);
			i--;
		}
	}

	i = expressionRegisters.Append(f);
	registerIsTemporary[i] = false;
	return i;
}

/*
================
idWindow::ExpressionTemporary
================
*/
int idWindow::ExpressionTemporary() {
	if ( expressionRegisters.Num() == MAX_EXPRESSION_REGISTERS ) {
		common->Warning( "expressionTemporary: gui %s hit MAX_EXPRESSION_REGISTERS", gui->GetSourceFile());
		return 0;
	}
	int i = expressionRegisters.Num();
	registerIsTemporary[i] = true;
	i = expressionRegisters.Append(0);
	return i;
}

/*
================
idWindow::ExpressionOp
================
*/
wexpOp_t *idWindow::ExpressionOp() {
	if ( ops.Num() == MAX_EXPRESSION_OPS ) {
		common->Warning( "expressionOp: gui %s hit MAX_EXPRESSION_OPS", gui->GetSourceFile());
		return &ops[0];
	}
	wexpOp_t wop;
	memset(&wop, 0, sizeof(wexpOp_t));
	int i = ops.Append(wop);
	return &ops[i];
}

/*
================
idWindow::EmitOp
================
*/

intptr_t idWindow::EmitOp( intptr_t a, intptr_t b, wexpOpType_t opType, wexpOp_t **opp ) {
	wexpOp_t *op;
/*
	// optimize away identity operations
	if ( opType == WOP_TYPE_ADD ) {
		if ( !registerIsTemporary[a] && shaderRegisters[a] == 0 ) {
			return b;
		}
		if ( !registerIsTemporary[b] && shaderRegisters[b] == 0 ) {
			return a;
		}
		if ( !registerIsTemporary[a] && !registerIsTemporary[b] ) {
			return ExpressionConstant( shaderRegisters[a] + shaderRegisters[b] );
		}
	}
	if ( opType == WOP_TYPE_MULTIPLY ) {
		if ( !registerIsTemporary[a] && shaderRegisters[a] == 1 ) {
			return b;
		}
		if ( !registerIsTemporary[a] && shaderRegisters[a] == 0 ) {
			return a;
		}
		if ( !registerIsTemporary[b] && shaderRegisters[b] == 1 ) {
			return a;
		}
		if ( !registerIsTemporary[b] && shaderRegisters[b] == 0 ) {
			return b;
		}
		if ( !registerIsTemporary[a] && !registerIsTemporary[b] ) {
			return ExpressionConstant( shaderRegisters[a] * shaderRegisters[b] );
		}
	}
*/
	op = ExpressionOp();

	op->opType = opType;
	op->a = a;
	op->b = b;
	op->c = ExpressionTemporary();

	if (opp) {
		*opp = op;
	}
	return op->c;
}

/*
================
idWindow::ParseEmitOp
================
*/
intptr_t idWindow::ParseEmitOp( idParser *src, intptr_t a, wexpOpType_t opType, int priority, wexpOp_t **opp ) {
	intptr_t b = ParseExpressionPriority( src, priority );
	return EmitOp( a, b, opType, opp );
}


/*
================
idWindow::ParseTerm

Returns a register index
=================
*/
intptr_t idWindow::ParseTerm( idParser *src,	idWinVar *var, intptr_t component ) {
	idToken token;
	intptr_t a, b;

	src->ReadToken( &token );

	if ( token == "(" ) {
		a = ParseExpression( src );
		src->ExpectTokenString(")");
		return a;
	}

	if ( !token.Icmp( "time" ) ) {
		return WEXP_REG_TIME;
	}

	// parse negative numbers
	if ( token == "-" ) {
		src->ReadToken( &token );
		if ( token.type == TT_NUMBER || token == "." ) {
			return ExpressionConstant( -(float) token.GetFloatValue() );
		}
		src->Warning( "Bad negative number '%s'", token.c_str() );
		return 0;
	}

	if ( token.type == TT_NUMBER || token == "." || token == "-" ) {
		return ExpressionConstant( (float) token.GetFloatValue() );
	}

	// see if it is a table name
	const idDeclTable *table = static_cast<const idDeclTable *>( declManager->FindType( DECL_TABLE, token.c_str(), false ) );
	if ( table ) {
		a = table->Index();
		// parse a table expression
		src->ExpectTokenString("[");
		b = ParseExpression(src);
		src->ExpectTokenString("]");
		return EmitOp( a, b, WOP_TYPE_TABLE );
	}

	if (var == NULL) {
		var = GetWinVarByName(token, true);
	}
	if (var) {
		a = (intptr_t)var;
		//assert(dynamic_cast<idWinVec4*>(var));
		var->Init(token, this);
		b = component;
		if (dynamic_cast<idWinVec4*>(var)) {
			if (src->ReadToken(&token)) {
				if (token == "[") {
					b = ParseExpression(src);
					src->ExpectTokenString("]");
				} else {
					src->UnreadToken(&token);
				}
			}
			return EmitOp(a, b, WOP_TYPE_VAR);
		} else if (dynamic_cast<idWinFloat*>(var)) {
			return EmitOp(a, b, WOP_TYPE_VARF);
		} else if (dynamic_cast<idWinInt*>(var)) {
			return EmitOp(a, b, WOP_TYPE_VARI);
		} else if (dynamic_cast<idWinBool*>(var)) {
			return EmitOp(a, b, WOP_TYPE_VARB);
		} else if (dynamic_cast<idWinStr*>(var)) {
			return EmitOp(a, b, WOP_TYPE_VARS);
		} else {
			src->Warning("Var expression not vec4, float or int '%s'", token.c_str());
		}
		return 0;
	} else {
		// ugly but used for post parsing to fixup named vars
		char *p = new char[token.Length()+1];
		strcpy(p, token);
		a = (intptr_t)p;
		b = -2;
		return EmitOp(a, b, WOP_TYPE_VAR);
	}

}

/*
=================
idWindow::ParseExpressionPriority

Returns a register index
=================
*/
#define	TOP_PRIORITY 4
intptr_t idWindow::ParseExpressionPriority( idParser *src, int priority, idWinVar *var, intptr_t component ) {
	idToken token;
	intptr_t a;

	if ( priority == 0 ) {
		return ParseTerm( src, var, component );
	}

	a = ParseExpressionPriority( src, priority - 1, var, component );

	if ( !src->ReadToken( &token ) ) {
		// we won't get EOF in a real file, but we can
		// when parsing from generated strings
		return a;
	}

	if ( priority == 1 && token == "*" ) {
		return ParseEmitOp( src, a, WOP_TYPE_MULTIPLY, priority );
	}
	if ( priority == 1 && token == "/" ) {
		return ParseEmitOp( src, a, WOP_TYPE_DIVIDE, priority );
	}
	if ( priority == 1 && token == "%" ) {	// implied truncate both to integer
		return ParseEmitOp( src, a, WOP_TYPE_MOD, priority );
	}
	if ( priority == 2 && token == "+" ) {
		return ParseEmitOp( src, a, WOP_TYPE_ADD, priority );
	}
	if ( priority == 2 && token == "-" ) {
		return ParseEmitOp( src, a, WOP_TYPE_SUBTRACT, priority );
	}
	if ( priority == 3 && token == ">" ) {
		return ParseEmitOp( src, a, WOP_TYPE_GT, priority );
	}
	if ( priority == 3 && token == ">=" ) {
		return ParseEmitOp( src, a, WOP_TYPE_GE, priority );
	}
	if ( priority == 3 && token == "<" ) {
		return ParseEmitOp( src, a, WOP_TYPE_LT, priority );
	}
	if ( priority == 3 && token == "<=" ) {
		return ParseEmitOp( src, a, WOP_TYPE_LE, priority );
	}
	if ( priority == 3 && token == "==" ) {
		return ParseEmitOp( src, a, WOP_TYPE_EQ, priority );
	}
	if ( priority == 3 && token == "!=" ) {
		return ParseEmitOp( src, a, WOP_TYPE_NE, priority );
	}
	if ( priority == 4 && token == "&&" ) {
		return ParseEmitOp( src, a, WOP_TYPE_AND, priority );
	}
	if ( priority == 4 && token == "||" ) {
		return ParseEmitOp( src, a, WOP_TYPE_OR, priority );
	}
	if ( priority == 4 && token == "?" ) {
		wexpOp_t *oop = NULL;
		intptr_t o = ParseEmitOp( src, a, WOP_TYPE_COND, priority, &oop );
		if ( !src->ReadToken( &token ) ) {
			return o;
		}
		if (token == ":") {
			a = ParseExpressionPriority( src, priority - 1, var );
			oop->d = a;
		}
		return o;
	}

	// assume that anything else terminates the expression
	// not too robust error checking...

	src->UnreadToken( &token );

	return a;
}

/*
================
idWindow::ParseExpression

Returns a register index
================
*/
intptr_t idWindow::ParseExpression(idParser *src, idWinVar *var, intptr_t component) {
	return ParseExpressionPriority( src, TOP_PRIORITY, var );
}

/*
================
idWindow::ParseBracedExpression
================
*/
void idWindow::ParseBracedExpression(idParser *src) {
	src->ExpectTokenString("{");
	ParseExpression(src);
	src->ExpectTokenString("}");
}

/*
===============
idWindow::EvaluateRegisters

Parameters are taken from the localSpace and the renderView,
then all expressions are evaluated, leaving the shader registers
set to their apropriate values.
===============
*/
void idWindow::EvaluateRegisters(float *registers) {
	int		i, b;
	wexpOp_t	*op;
	idVec4 v;

	int erc = expressionRegisters.Num();
	int oc = ops.Num();
	// copy the constants
	for ( i = WEXP_REG_NUM_PREDEFINED ; i < erc ; i++ ) {
		registers[i] = expressionRegisters[i];
	}

	// copy the local and global parameters
	registers[WEXP_REG_TIME] = gui->GetTime();

	for ( i = 0 ; i < oc ; i++ ) {
		op = &ops[i];
		if (op->b == -2) {
			continue;
		}
		switch( op->opType ) {
		case WOP_TYPE_ADD:
			registers[op->c] = registers[op->a] + registers[op->b];
			break;
		case WOP_TYPE_SUBTRACT:
			registers[op->c] = registers[op->a] - registers[op->b];
			break;
		case WOP_TYPE_MULTIPLY:
			registers[op->c] = registers[op->a] * registers[op->b];
			break;
		case WOP_TYPE_DIVIDE:
			if ( registers[op->b] == 0.0f ) {
				common->Warning( "Divide by zero in window '%s' in %s", GetName(), gui->GetSourceFile() );
				registers[op->c] = registers[op->a];
			} else {
				registers[op->c] = registers[op->a] / registers[op->b];
			}
			break;
		case WOP_TYPE_MOD:
			b = (int)registers[op->b];
			b = b != 0 ? b : 1;
			registers[op->c] = (int)registers[op->a] % b;
			break;
		case WOP_TYPE_TABLE:
			{
				const idDeclTable *table = static_cast<const idDeclTable *>( declManager->DeclByIndex( DECL_TABLE, op->a ) );
				registers[op->c] = table->TableLookup( registers[op->b] );
			}
			break;
		case WOP_TYPE_GT:
			registers[op->c] = registers[ op->a ] > registers[op->b];
			break;
		case WOP_TYPE_GE:
			registers[op->c] = registers[ op->a ] >= registers[op->b];
			break;
		case WOP_TYPE_LT:
			registers[op->c] = registers[ op->a ] < registers[op->b];
			break;
		case WOP_TYPE_LE:
			registers[op->c] = registers[ op->a ] <= registers[op->b];
			break;
		case WOP_TYPE_EQ:
			registers[op->c] = registers[ op->a ] == registers[op->b];
			break;
		case WOP_TYPE_NE:
			registers[op->c] = registers[ op->a ] != registers[op->b];
			break;
		case WOP_TYPE_COND:
			registers[op->c] = (registers[ op->a ]) ? registers[op->b] : registers[op->d];
			break;
		case WOP_TYPE_AND:
			registers[op->c] = registers[ op->a ] && registers[op->b];
			break;
		case WOP_TYPE_OR:
			registers[op->c] = registers[ op->a ] || registers[op->b];
			break;
		case WOP_TYPE_VAR:
			if ( !op->a ) {
				registers[op->c] = 0.0f;
				break;
			}
			if ( op->b >= 0 && registers[op->b] >= 0 && registers[op->b] < 4 ) {
				// grabs vector components
				idWinVec4 *var = (idWinVec4 *)( op->a );
				registers[op->c] = ((idVec4&)var)[registers[op->b]];
			} else {
				registers[op->c] = ((idWinVar*)(op->a))->x();
			}
			break;
		case WOP_TYPE_VARS:
			if (op->a) {
				idWinStr *var = (idWinStr*)(op->a);
				registers[op->c] = atof(var->c_str());
			} else {
				registers[op->c] = 0;
			}
			break;
		case WOP_TYPE_VARF:
			if (op->a) {
				idWinFloat *var = (idWinFloat*)(op->a);
				registers[op->c] = *var;
			} else {
				registers[op->c] = 0;
			}
			break;
		case WOP_TYPE_VARI:
			if (op->a) {
				idWinInt *var = (idWinInt*)(op->a);
				registers[op->c] = *var;
			} else {
				registers[op->c] = 0;
			}
			break;
		case WOP_TYPE_VARB:
			if (op->a) {
				idWinBool *var = (idWinBool*)(op->a);
				registers[op->c] = *var;
			} else {
				registers[op->c] = 0;
			}
			break;
		default:
			common->FatalError( "R_EvaluateExpression: bad opcode" );
		}
	}

}

/*
================
idWindow::ReadFromDemoFile
================
*/
void idWindow::ReadFromDemoFile( class idDemoFile *f, bool rebuild ) {

	// should never hit unless we re-enable WRITE_GUIS
#ifndef WRITE_GUIS
	assert( false );
#else

	if (rebuild) {
		CommonInit();
	}

	f->SetLog(true, "window1");
	backGroundName = f->ReadHashString();
	f->SetLog(true, backGroundName);
	if ( backGroundName[0] ) {
		background = declManager->FindMaterial(backGroundName);
	} else {
		background = NULL;
	}
	f->ReadUnsignedChar( cursor );
	f->ReadUnsignedInt( flags );
	f->ReadInt( timeLine );
	f->ReadInt( lastTimeRun );
	idRectangle rct = rect;
	f->ReadFloat( rct.x );
	f->ReadFloat( rct.y );
	f->ReadFloat( rct.w );
	f->ReadFloat( rct.h );
	f->ReadFloat( drawRect.x );
	f->ReadFloat( drawRect.y );
	f->ReadFloat( drawRect.w );
	f->ReadFloat( drawRect.h );
	f->ReadFloat( clientRect.x );
	f->ReadFloat( clientRect.y );
	f->ReadFloat( clientRect.w );
	f->ReadFloat( clientRect.h );
	f->ReadFloat( textRect.x );
	f->ReadFloat( textRect.y );
	f->ReadFloat( textRect.w );
	f->ReadFloat( textRect.h );
	f->ReadFloat( xOffset);
	f->ReadFloat( yOffset);
	int i, c;

	idStr work;
	if (rebuild) {
		f->SetLog(true, (work + "-scripts"));
		for (i = 0; i < SCRIPT_COUNT; i++) {
			bool b;
			f->ReadBool( b );
			if (b) {
				delete scripts[i];
				scripts[i] = new idGuiScriptList;
				scripts[i]->ReadFromDemoFile(f);
			}
		}

		f->SetLog(true, (work + "-timelines"));
		f->ReadInt( c );
		for (i = 0; i < c; i++) {
			idTimeLineEvent *tl = new idTimeLineEvent;
			f->ReadInt( tl->time );
			f->ReadBool( tl->pending );
			tl->event->ReadFromDemoFile(f);
			if (rebuild) {
				timeLineEvents.Append(tl);
			} else {
				assert(i < timeLineEvents.Num());
				timeLineEvents[i]->time = tl->time;
				timeLineEvents[i]->pending = tl->pending;
			}
		}
	}

	f->SetLog(true, (work + "-transitions"));
	f->ReadInt( c );
	for (i = 0; i < c; i++) {
		idTransitionData td;
		td.data = NULL;
		f->ReadInt ( td.offset );

		float startTime, accelTime, linearTime, decelTime;
		idVec4 startValue, endValue;
		f->ReadFloat( startTime );
		f->ReadFloat( accelTime );
		f->ReadFloat( linearTime );
		f->ReadFloat( decelTime );
		f->ReadVec4( startValue );
		f->ReadVec4( endValue );
		td.interp.Init( startTime, accelTime, decelTime, accelTime + linearTime + decelTime, startValue, endValue );

		// read this for correct data padding with the win32 savegames
		// the extrapolate is correctly initialized through the above Init call
		int extrapolationType;
		float duration;
		idVec4 baseSpeed, speed;
		float currentTime;
		idVec4 currentValue;
		f->ReadInt( extrapolationType );
		f->ReadFloat( startTime );
		f->ReadFloat( duration );
		f->ReadVec4( startValue );
		f->ReadVec4( baseSpeed );
		f->ReadVec4( speed );
		f->ReadFloat( currentTime );
		f->ReadVec4( currentValue );

		transitions.Append(td);
	}

	f->SetLog(true, (work + "-regstuff"));
	if (rebuild) {
		f->ReadInt( c );
		for (i = 0; i < c; i++) {
			wexpOp_t w;
			f->ReadInt( (int&)w.opType );
			f->ReadInt( w.a );
			f->ReadInt( w.b );
			f->ReadInt( w.c );
			f->ReadInt( w.d );
			ops.Append(w);
		}

		f->ReadInt( c );
		for (i = 0; i < c; i++) {
			float ff;
			f->ReadFloat( ff );
			expressionRegisters.Append(ff);
		}

		regList.ReadFromDemoFile(f);

	}
	f->SetLog(true, (work + "-children"));
	f->ReadInt( c );
	for (i = 0; i < c; i++) {
		if (rebuild) {
			idWindow *win = new idWindow(dc, gui);
			win->ReadFromDemoFile(f);
			AddChild(win);
		} else {
			for (int j = 0; j < c; j++) {
				if (children[j]->childID == i) {
					children[j]->ReadFromDemoFile(f,rebuild);
					break;
				} else {
					continue;
				}
			}
		}
	}
#endif /* WRITE_GUIS */
}

/*
================
idWindow::WriteToDemoFile
================
*/
void idWindow::WriteToDemoFile( class idDemoFile *f ) {
	// should never hit unless we re-enable WRITE_GUIS
#ifndef WRITE_GUIS
	assert( false );
#else

	f->SetLog(true, "window");
	f->WriteHashString(backGroundName);
	f->SetLog(true, backGroundName);
	f->WriteUnsignedChar( cursor );
	f->WriteUnsignedInt( flags );
	f->WriteInt( timeLine );
	f->WriteInt( lastTimeRun );
	idRectangle rct = rect;
	f->WriteFloat( rct.x );
	f->WriteFloat( rct.y );
	f->WriteFloat( rct.w );
	f->WriteFloat( rct.h );
	f->WriteFloat( drawRect.x );
	f->WriteFloat( drawRect.y );
	f->WriteFloat( drawRect.w );
	f->WriteFloat( drawRect.h );
	f->WriteFloat( clientRect.x );
	f->WriteFloat( clientRect.y );
	f->WriteFloat( clientRect.w );
	f->WriteFloat( clientRect.h );
	f->WriteFloat( textRect.x );
	f->WriteFloat( textRect.y );
	f->WriteFloat( textRect.w );
	f->WriteFloat( textRect.h );
	f->WriteFloat( xOffset );
	f->WriteFloat( yOffset );
	idStr work;
	f->SetLog(true, work);

	int i, c;

	f->SetLog(true, (work + "-transitions"));
	c = transitions.Num();
	f->WriteInt( c );
	for (i = 0; i < c; i++) {
		f->WriteInt( 0 );
		f->WriteInt( transitions[i].offset );

		f->WriteFloat( transitions[i].interp.GetStartTime() );
		f->WriteFloat( transitions[i].interp.GetAccelTime() );
		f->WriteFloat( transitions[i].interp.GetLinearTime() );
		f->WriteFloat( transitions[i].interp.GetDecelTime() );
		f->WriteVec4( transitions[i].interp.GetStartValue() );
		f->WriteVec4( transitions[i].interp.GetEndValue() );

		// write to keep win32 render demo format compatiblity - we don't actually read them back anymore
		f->WriteInt( transitions[i].interp.GetExtrapolate()->GetExtrapolationType() );
		f->WriteFloat( transitions[i].interp.GetExtrapolate()->GetStartTime() );
		f->WriteFloat( transitions[i].interp.GetExtrapolate()->GetDuration() );
		f->WriteVec4( transitions[i].interp.GetExtrapolate()->GetStartValue() );
		f->WriteVec4( transitions[i].interp.GetExtrapolate()->GetBaseSpeed() );
		f->WriteVec4( transitions[i].interp.GetExtrapolate()->GetSpeed() );
		f->WriteFloat( transitions[i].interp.GetExtrapolate()->GetCurrentTime() );
		f->WriteVec4( transitions[i].interp.GetExtrapolate()->GetCurrentValue() );
	}

	f->SetLog(true, (work + "-regstuff"));

	f->SetLog(true, (work + "-children"));
	c = children.Num();
	f->WriteInt( c );
	for (i = 0; i < c; i++) {
		for (int j = 0; j < c; j++) {
			if (children[j]->childID == i) {
				children[j]->WriteToDemoFile(f);
				break;
			} else {
				continue;
			}
		}
	}
#endif /* WRITE_GUIS */
}

/*
===============
idWindow::WriteString
===============
*/
void idWindow::WriteSaveGameString( const char *string, idFile *savefile ) {
	int len = strlen( string );

	savefile->Write( &len, sizeof( len ) );
	savefile->Write( string, len );
}

/*
===============
idWindow::WriteSaveGameTransition
===============
*/
void idWindow::WriteSaveGameTransition( idTransitionData &trans, idFile *savefile ) {
	drawWin_t dw, *fdw;
	idStr winName("");
	dw.simp = NULL;
	dw.win = NULL;
	int offset = gui->GetDesktop()->GetWinVarOffset( trans.data, &dw );
	if ( dw.win || dw.simp ) {
		winName = ( dw.win ) ? dw.win->GetName() : dw.simp->name.c_str();
	}
	fdw = gui->GetDesktop()->FindChildByName( winName );
	if ( offset != -1 && fdw && ( fdw->win || fdw->simp ) ) {
		savefile->Write( &offset, sizeof( offset ) );
		WriteSaveGameString( winName, savefile );
		savefile->Write( &trans.interp, sizeof( trans.interp ) );
	} else {
		offset = -1;
		savefile->Write( &offset, sizeof( offset ) );
	}
}

/*
===============
idWindow::ReadSaveGameTransition
===============
*/
void idWindow::ReadSaveGameTransition( idTransitionData &trans, idFile *savefile ) {
	int offset;

	savefile->Read( &offset, sizeof( offset ) );
	if ( offset != -1 ) {
		idStr winName;
		ReadSaveGameString( winName, savefile );
		if ( GuiRestore_Failed() ) {
			return;
		}
		savefile->Read( &trans.interp, sizeof( trans.interp ) );
		trans.data = NULL;
		trans.offset = offset;
		if ( winName.Length() ) {
			idWinStr *strVar = new idWinStr();
			strVar->Set( winName );
			trans.data = dynamic_cast< idWinVar* >( strVar );
		}
	}
}

/*
===============
idWindow::WriteToSaveGame
===============
*/
void idWindow::WriteToSaveGame( idFile *savefile ) {
	int i;

	WriteSaveGameString( cmd, savefile );

	savefile->Write( &actualX, sizeof( actualX ) );
	savefile->Write( &actualY, sizeof( actualY ) );
	savefile->Write( &childID, sizeof( childID ) );
	savefile->Write( &flags, sizeof( flags ) );
	savefile->Write( &lastTimeRun, sizeof( lastTimeRun ) );
	savefile->Write( &drawRect, sizeof( drawRect ) );
	savefile->Write( &clientRect, sizeof( clientRect ) );
	savefile->Write( &origin, sizeof( origin ) );
	savefile->Write( &fontNum, sizeof( fontNum ) );
	savefile->Write( &timeLine, sizeof( timeLine ) );
	savefile->Write( &xOffset, sizeof( xOffset ) );
	savefile->Write( &yOffset, sizeof( yOffset ) );
	savefile->Write( &cursor, sizeof( cursor ) );
	savefile->Write( &forceAspectWidth, sizeof( forceAspectWidth ) );
	savefile->Write( &forceAspectHeight, sizeof( forceAspectHeight ) );
	savefile->Write( &matScalex, sizeof( matScalex ) );
	savefile->Write( &matScaley, sizeof( matScaley ) );
	savefile->Write( &borderSize, sizeof( borderSize ) );
	savefile->Write( &textAlign, sizeof( textAlign ) );
	savefile->Write( &textAlignx, sizeof( textAlignx ) );
	savefile->Write( &textAligny, sizeof( textAligny ) );
	savefile->Write( &textShadow, sizeof( textShadow ) );
	savefile->Write( &shear, sizeof( shear ) );

	WriteSaveGameString( name, savefile );
	WriteSaveGameString( comment, savefile );

	// WinVars
	noTime.WriteToSaveGame( savefile );
	visible.WriteToSaveGame( savefile );
	rect.WriteToSaveGame( savefile );
	backColor.WriteToSaveGame( savefile );
	matColor.WriteToSaveGame( savefile );
	foreColor.WriteToSaveGame( savefile );
	hoverColor.WriteToSaveGame( savefile );
	borderColor.WriteToSaveGame( savefile );
	textScale.WriteToSaveGame( savefile );
	noEvents.WriteToSaveGame( savefile );
	rotate.WriteToSaveGame( savefile );
	text.WriteToSaveGame( savefile );
	backGroundName.WriteToSaveGame( savefile );
	hideCursor.WriteToSaveGame(savefile);

	//#modified-fva; BEGIN // FIXME: savegame version?
	cstAnchor.WriteToSaveGame(savefile);
	cstAnchorTo.WriteToSaveGame(savefile);
	cstAnchorFactor.WriteToSaveGame(savefile);
	savefile->Write(&cstNoClipBackground, sizeof(cstNoClipBackground));
	//#modified-fva; END

	// Defined Vars
	for ( i = 0; i < definedVars.Num(); i++ ) {
		definedVars[i]->WriteToSaveGame( savefile );
	}

	savefile->Write( &textRect, sizeof( textRect ) );

	// Window pointers saved as the child ID of the window
	int winID;

	winID = focusedChild ? focusedChild->childID : -1 ;
	savefile->Write( &winID, sizeof( winID ) );

	winID = captureChild ? captureChild->childID : -1 ;
	savefile->Write( &winID, sizeof( winID ) );

	winID = overChild ? overChild->childID : -1 ;
	savefile->Write( &winID, sizeof( winID ) );


	// Scripts
	for ( i = 0; i < SCRIPT_COUNT; i++ ) {
		if ( scripts[i] ) {
			scripts[i]->WriteToSaveGame( savefile );
		}
	}

	// TimeLine Events
	for ( i = 0; i < timeLineEvents.Num(); i++ ) {
		if ( timeLineEvents[i] ) {
			savefile->Write( &timeLineEvents[i]->pending, sizeof( timeLineEvents[i]->pending ) );
			savefile->Write( &timeLineEvents[i]->time, sizeof( timeLineEvents[i]->time ) );
			if ( timeLineEvents[i]->event ) {
				timeLineEvents[i]->event->WriteToSaveGame( savefile );
			}
		}
	}

	// Transitions
	int num = transitions.Num();

	savefile->Write( &num, sizeof( num ) );
	for ( i = 0; i < transitions.Num(); i++ ) {
		WriteSaveGameTransition( transitions[ i ], savefile );
	}


	// Named Events
	for ( i = 0; i < namedEvents.Num(); i++ ) {
		if ( namedEvents[i] ) {
			WriteSaveGameString( namedEvents[i]->mName, savefile );
			if ( namedEvents[i]->mEvent ) {
				namedEvents[i]->mEvent->WriteToSaveGame( savefile );
			}
		}
	}

	// regList
	regList.WriteToSaveGame( savefile );


	// Save children
	for ( i = 0; i < drawWindows.Num(); i++ ) {
		drawWin_t	window = drawWindows[i];

		if ( window.simp ) {
			window.simp->WriteToSaveGame( savefile );
		} else if ( window.win ) {
			window.win->WriteToSaveGame( savefile );
		}
	}
}

/*
===============
idWindow::ReadSaveGameString
===============
*/
void idWindow::ReadSaveGameString( idStr &string, idFile *savefile ) {
	// DUDE: checked against what's left of the GUI's state (GuiRestore_Count)
	if ( !GuiRestore_ReadString( savefile, string ) ) {
		common->DPrintf( "idWindow::ReadSaveGameString: invalid length\n" );
	}
}

/*
===============
idWindow::ReadFromSaveGame
===============
*/
void idWindow::ReadFromSaveGame( idFile *savefile ) {
	int i;

	// DUDE: stop at the first mismatch with the GUI file (see GuiRestore_Failed)
	if ( GuiRestore_Failed() ) {
		return;
	}

	transitions.Clear();

	ReadSaveGameString( cmd, savefile );

	savefile->Read( &actualX, sizeof( actualX ) );
	savefile->Read( &actualY, sizeof( actualY ) );
	savefile->Read( &childID, sizeof( childID ) );
	savefile->Read( &flags, sizeof( flags ) );
	savefile->Read( &lastTimeRun, sizeof( lastTimeRun ) );
	savefile->Read( &drawRect, sizeof( drawRect ) );
	savefile->Read( &clientRect, sizeof( clientRect ) );
	savefile->Read( &origin, sizeof( origin ) );
	savefile->Read( &fontNum, sizeof( fontNum ) );
	savefile->Read( &timeLine, sizeof( timeLine ) );
	savefile->Read( &xOffset, sizeof( xOffset ) );
	savefile->Read( &yOffset, sizeof( yOffset ) );
	savefile->Read( &cursor, sizeof( cursor ) );
	savefile->Read( &forceAspectWidth, sizeof( forceAspectWidth ) );
	savefile->Read( &forceAspectHeight, sizeof( forceAspectHeight ) );
	savefile->Read( &matScalex, sizeof( matScalex ) );
	savefile->Read( &matScaley, sizeof( matScaley ) );
	savefile->Read( &borderSize, sizeof( borderSize ) );
	savefile->Read( &textAlign, sizeof( textAlign ) );
	savefile->Read( &textAlignx, sizeof( textAlignx ) );
	savefile->Read( &textAligny, sizeof( textAligny ) );
	savefile->Read( &textShadow, sizeof( textShadow ) );
	savefile->Read( &shear, sizeof( shear ) );

	// DUDE: the window this state was saved from - the strongest sign of the file it was written with
	idStr savedName;
	ReadSaveGameString( savedName, savefile );
	if ( GuiRestore_Failed() ) {
		return;
	}
	if ( savedName.Icmp( name ) != 0 ) {
		GuiRestore_Fail( "window \"%s\" saved where the file has \"%s\"", savedName.c_str(), name.c_str() );
		return;
	}
	ReadSaveGameString( comment, savefile );

	// WinVars
	noTime.ReadFromSaveGame( savefile );
	visible.ReadFromSaveGame( savefile );
	rect.ReadFromSaveGame( savefile );
	backColor.ReadFromSaveGame( savefile );
	matColor.ReadFromSaveGame( savefile );
	foreColor.ReadFromSaveGame( savefile );
	hoverColor.ReadFromSaveGame( savefile );
	borderColor.ReadFromSaveGame( savefile );
	textScale.ReadFromSaveGame( savefile );
	noEvents.ReadFromSaveGame( savefile );
	rotate.ReadFromSaveGame( savefile );
	text.ReadFromSaveGame( savefile );
	backGroundName.ReadFromSaveGame( savefile );

	if ( session->GetSaveGameVersion() >= 17 ) {
		hideCursor.ReadFromSaveGame(savefile);
	} else {
		hideCursor = false;
	}

	//#modified-fva; BEGIN
	// TODO: why does this have to be read from the savegame anyway, does it change?
	if ( session->GetSaveGameVersion() >= 18 ) {
		cstAnchor.ReadFromSaveGame(savefile);
		cstAnchorTo.ReadFromSaveGame(savefile);
		cstAnchorFactor.ReadFromSaveGame(savefile);
		savefile->Read(&cstNoClipBackground, sizeof(cstNoClipBackground));
	} // else keep default values, I guess
	//#modified-fva; END

	// Defined Vars
	for ( i = 0; i < definedVars.Num(); i++ ) {
		definedVars[i]->ReadFromSaveGame( savefile );
	}
	if ( GuiRestore_Failed() ) {
		return;
	}

	savefile->Read( &textRect, sizeof( textRect ) );

	// Window pointers saved as the child ID of the window
	int winID = -1;

	savefile->Read( &winID, sizeof( winID ) );
	for ( i = 0; i < children.Num(); i++ ) {
		if ( children[i]->childID == winID ) {
			focusedChild = children[i];
		}
	}
	savefile->Read( &winID, sizeof( winID ) );
	for ( i = 0; i < children.Num(); i++ ) {
		if ( children[i]->childID == winID ) {
			captureChild = children[i];
		}
	}
	savefile->Read( &winID, sizeof( winID ) );
	for ( i = 0; i < children.Num(); i++ ) {
		if ( children[i]->childID == winID ) {
			overChild = children[i];
		}
	}

	// Scripts
	for ( i = 0; i < SCRIPT_COUNT; i++ ) {
		if ( scripts[i] ) {
			scripts[i]->ReadFromSaveGame( savefile );
		}
	}
	if ( GuiRestore_Failed() ) {
		return;
	}

	// TimeLine Events
	for ( i = 0; i < timeLineEvents.Num(); i++ ) {
		if ( timeLineEvents[i] ) {
			savefile->Read( &timeLineEvents[i]->pending, sizeof( timeLineEvents[i]->pending ) );
			savefile->Read( &timeLineEvents[i]->time, sizeof( timeLineEvents[i]->time ) );
			if ( timeLineEvents[i]->event ) {
				timeLineEvents[i]->event->ReadFromSaveGame( savefile );
			}
		}
	}
	if ( GuiRestore_Failed() ) {
		return;
	}


	// Transitions
	int num;
	savefile->Read( &num, sizeof( num ) );
	if ( !GuiRestore_Count( savefile, num, sizeof( int ) ) ) {
		return;
	}
	for ( i = 0; i < num; i++ ) {
		idTransitionData trans;
		trans.data = NULL;
		ReadSaveGameTransition( trans, savefile );
		if ( GuiRestore_Failed() ) {
			return;
		}
		if ( trans.data ) {
			transitions.Append( trans );
		}
	}


	// Named Events
	for ( i = 0; i < namedEvents.Num(); i++ ) {
		if ( namedEvents[i] ) {
			// DUDE: the event's name is fixed by the file: a different one is a different file
			idStr savedName;
			ReadSaveGameString( savedName, savefile );
			if ( GuiRestore_Failed() ) {
				return;
			}
			if ( savedName.Icmp( namedEvents[i]->mName ) != 0 ) {
				GuiRestore_Fail( "named event \"%s\" saved where window \"%s\" has \"%s\"", savedName.c_str(), name.c_str(), namedEvents[i]->mName.c_str() );
				return;
			}
			namedEvents[i]->mName = savedName;
			if ( namedEvents[i]->mEvent ) {
				namedEvents[i]->mEvent->ReadFromSaveGame( savefile );
			}
		}
	}

	// regList
	regList.ReadFromSaveGame( savefile );

	// Read children
	for ( i = 0; i < drawWindows.Num(); i++ ) {
		drawWin_t	window = drawWindows[i];

		if ( GuiRestore_Failed() ) {
			return;
		}
		if ( window.simp ) {
			window.simp->ReadFromSaveGame( savefile );
		} else if ( window.win ) {
			window.win->ReadFromSaveGame( savefile );
		}
	}
	if ( GuiRestore_Failed() ) {
		return;
	}

	if ( flags & WIN_DESKTOP ) {
		FixupTransitions();
	}
}

/*
===============
idWindow::NumTransitions
===============
*/
int idWindow::NumTransitions() {
	int c = transitions.Num();
	for ( int i = 0; i < children.Num(); i++ ) {
		c += children[i]->NumTransitions();
	}
	return c;
}


/*
===============
idWindow::FixupTransitions
===============
*/
void idWindow::FixupTransitions() {
	int i, c = transitions.Num();
	for ( i = 0; i < c; i++ ) {
		drawWin_t *dw = gui->GetDesktop()->FindChildByName( ( ( idWinStr* )transitions[i].data )->c_str() );
		delete transitions[i].data;
		transitions[i].data = NULL;
		if ( dw && ( dw->win || dw->simp ) ){
			if ( dw->win ) {
				if ( transitions[i].offset == (ptrdiff_t)&this->rect - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->rect;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->backColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->backColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->matColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->matColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->foreColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->foreColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->borderColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->borderColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->textScale - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->textScale;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->rotate - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->rotate;
				}
				//#modified-fva; BEGIN
				else if ( transitions[i].offset == (ptrdiff_t)&this->cstAnchorFactor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->win->cstAnchorFactor;
				}
				//#modified-fva; END
			} else {
				if ( transitions[i].offset == (ptrdiff_t)&this->rect - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->rect;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->backColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->backColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->matColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->matColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->foreColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->foreColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->borderColor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->borderColor;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->textScale - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->textScale;
				} else if ( transitions[i].offset == (ptrdiff_t)&this->rotate - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->rotate;
				}
				//#modified-fva; BEGIN
				else if ( transitions[i].offset == (ptrdiff_t)&this->cstAnchorFactor - (ptrdiff_t)this ) {
					transitions[i].data = &dw->simp->cstAnchorFactor;
				}
				//#modified-fva; END
			}
		}
		if ( transitions[i].data == NULL ) {
			transitions.RemoveIndex( i );
			i--;
			c--;
		}
	}
	for ( c = 0; c < children.Num(); c++ ) {
		children[c]->FixupTransitions();
	}
}


/*
===============
idWindow::AddChild
===============
*/
void idWindow::AddChild(idWindow *win) {
	win->childID = children.Append(win);
}

/*
================
idWindow::FixupParms
================
*/
void idWindow::FixupParms() {
	int i;
	int c = children.Num();
	for (i = 0; i < c; i++) {
		children[i]->FixupParms();
	}
	for (i = 0; i < SCRIPT_COUNT; i++) {
		if (scripts[i]) {
			scripts[i]->FixupParms(this);
		}
	}

	c = timeLineEvents.Num();
	for (i = 0; i < c; i++) {
		timeLineEvents[i]->event->FixupParms(this);
	}

	c = namedEvents.Num();
	for (i = 0; i < c; i++) {
		namedEvents[i]->mEvent->FixupParms(this);
	}

	c = ops.Num();
	for (i = 0; i < c; i++) {
		if (ops[i].b == -2) {
			// need to fix this up
			const char *p = (const char*)(ops[i].a);
			idWinVar *var = GetWinVarByName(p, true);
			delete []p;
			ops[i].a = (intptr_t)var;
			ops[i].b = -1;
		}
	}


	if (flags & WIN_DESKTOP) {
		CalcRects(0,0);
	}

}

/*
===============================================================================

	DUDE: CST anchors for Quake 4's HUDs

	Quake 4 draws its HUD over the whole 640x480 virtual screen, stretched to a wider one; its
	objectives overlay (a menu GUI, drawn every frame) is scaled to 4:3 instead, so the two
	"Game Saved..." each draws came apart. Doom 3's HUD keeps its shape through hand-anchored
	GUI files (fva's cstAnchor); Quake 4's files have none, so its HUDs get anchors here, from
	where their parts sit: a part keeps 4:3 proportions and stays at the screen edge it is at,
	else in its third of the screen (cst_hudAdjustAspect 0: stretched, as in the retail game).

	A part is anchored as a whole - a full-screen group (p_health, p_ammo...) whose content sits
	in one place by that content's bounds, so its bars, the value bars the game sizes through
	"gui::" expressions and its icons move together; a smaller window by its own rect, a window
	of text by where its text is (its start, middle or end, as it is aligned). A window the game
	places at run time (the target brackets, at a projected point) and one drawn over the whole
	screen (the hit indicator, fades) keep the stretched full screen. An overlay GUI
	(a vehicle's scope or noise, composed to cover the screen) keeps it too, all but its lines of
	text as wide as the screen.

===============================================================================
*/

static const float HUD_FULL_WIDTH	= 600.0f;	// as wide as the screen, give or take a margin
static const float HUD_FULL_HEIGHT	= 440.0f;
static const float HUD_EDGE			= 64.0f;	// this close to a screen edge, a part keeps to it

// the screen area of a rect: a negative size flips the picture over the same area
// (idDeviceContext::DrawMaterial) - Doom 3's HUD mirrors its right panel that way
static idRectangle HudArea( const idRectangle &rect ) {
	idRectangle r = rect;
	r.w = idMath::Fabs( r.w );
	r.h = idMath::Fabs( r.h );
	return r;
}

static bool HudFullScreen( const idRectangle &r ) {
	return r.w >= HUD_FULL_WIDTH && r.h >= HUD_FULL_HEIGHT;
}

// the anchor for content within bounds r: the screen edge it keeps to, else its third of the
// screen; content as wide (tall) as the screen centres across (down)
static int HudAnchorFor( const idRectangle &r ) {
	int col, row;
	const bool left = r.x < HUD_EDGE, right = r.Right() > 640.0f - HUD_EDGE;
	if ( r.w >= HUD_FULL_WIDTH || ( left && right ) ) {
		col = 1;
	} else if ( left || right ) {
		col = left ? 0 : 2;
	} else {
		const float cx = r.x + r.w * 0.5f;
		col = ( cx < 640.0f / 3.0f ) ? 0 : ( ( cx > 640.0f * 2.0f / 3.0f ) ? 2 : 1 );
	}
	const bool top = r.y < HUD_EDGE, bottom = r.Bottom() > 480.0f - HUD_EDGE;
	if ( r.h >= HUD_FULL_HEIGHT || ( top && bottom ) ) {
		row = 1;
	} else if ( top || bottom ) {
		row = top ? 0 : 2;
	} else {
		const float cy = r.y + r.h * 0.5f;
		row = ( cy < 480.0f / 3.0f ) ? 0 : ( ( cy > 480.0f * 2.0f / 3.0f ) ? 2 : 1 );
	}
	// CST_ANCHOR_TOP_LEFT .. CST_ANCHOR_BOTTOM_RIGHT run row by row
	return idDeviceContext::CST_ANCHOR_TOP_LEFT + row * 3 + col;
}

static void HudAddBounds( idRectangle &bounds, bool &any, const idRectangle &r ) {
	if ( r.w <= 1.0f && r.h <= 1.0f ) {
		return;		// timer and helper windows
	}
	if ( !any ) {
		bounds = r;
		any = true;
		return;
	}
	const float right = Max( bounds.Right(), r.Right() );
	const float bottom = Max( bounds.Bottom(), r.Bottom() );
	bounds.x = Min( bounds.x, r.x );
	bounds.y = Min( bounds.y, r.y );
	bounds.w = right - bounds.x;
	bounds.h = bottom - bounds.y;
}

/*
================
idWindow::HudRectExpressions

Which of the rect's x, y, w, h (bits 0-3) are computed at run time from an expression
("gui::bracket_left" - 10, "gui::player_stamina" * 1.33...)
================
*/
int idWindow::HudRectExpressions( void ) {
	idRegister *reg = regList.FindReg( "rect" );
	if ( reg == NULL ) {
		return 0;
	}
	int computed = 0;
	for ( int i = 0; i < reg->regCount && i < 4; i++ ) {
		for ( int j = 0; j < ops.Num(); j++ ) {
			if ( ops[j].c == reg->regs[i] ) {
				computed |= 1 << i;
				break;
			}
		}
	}
	return computed;
}

/*
================
idWindow::HudPartArea

The screen area a part of a HUD anchors by, at origin x, y: its rect's area (a size computed at
run time counts as none - the part keeps its place). False for a part the game places at run
time (the target brackets, at a projected point): it keeps the stretched full screen.
================
*/
bool idWindow::HudPartArea( float x, float y, idRectangle &area ) {
	const int computed = HudRectExpressions();
	if ( computed & 3 ) {
		return false;
	}
	area = HudArea( rect );
	if ( computed & 4 ) {
		area.w = 0.0f;
	}
	if ( computed & 8 ) {
		area.h = 0.0f;
	}
	area.x += x;
	area.y += y;
	return true;
}

/*
================
idWindow::HudContentBounds

The bounds of what the children draw, at origin x, y; the parts placed by an expression count
nowhere (they belong to the group they sit in). False when nothing has a place.
================
*/
bool idWindow::HudContentBounds( float x, float y, idRectangle &bounds ) {
	bool any = false;
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		if ( drawWindows[i].simp != NULL ) {
			idRectangle r = HudArea( drawWindows[i].simp->rect );
			r.x += x;
			r.y += y;
			HudAddBounds( bounds, any, r );
		} else if ( drawWindows[i].win != NULL ) {
			idWindow *child = drawWindows[i].win;
			idRectangle r;
			if ( !child->HudPartArea( x, y, r ) ) {
				continue;
			}
			if ( HudFullScreen( r ) ) {
				// a full-screen group within: what it holds
				idRectangle inner;
				if ( child->HudContentBounds( r.x, r.y, inner ) ) {
					HudAddBounds( bounds, any, inner );
				}
			} else {
				HudAddBounds( bounds, any, r );
			}
		}
	}
	return any;
}

/*
================
idWindow::AutoAnchorHudChildren

Anchors the parts of a full-screen window at origin x, y; an overlay's only where they are
lines as wide as the screen.
================
*/
void idWindow::AutoAnchorHudChildren( float x, float y, bool overlay ) {
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		idWindow *win = drawWindows[i].win;
		idSimpleWindow *simp = drawWindows[i].simp;
		idRectangle r;
		bool textOnly;		// draws nothing but its text
		int align;
		if ( simp != NULL ) {
			r = HudArea( simp->rect );
			r.x += x;
			r.y += y;
			textOnly = simp->background == NULL && simp->backColor.w() <= 0.0f;
			align = simp->textAlign;
		} else if ( win != NULL && win->HudPartArea( x, y, r ) ) {	// else placed by the game at run time
			textOnly = win->background == NULL && win->backColor.w() <= 0.0f && win->drawWindows.Num() == 0;
			align = win->textAlign;
		} else {
			continue;
		}
		if ( r.w <= 1.0f && r.h <= 1.0f ) {
			continue;			// timer and helper windows
		}
		if ( HudFullScreen( r ) ) {
			// a full-screen part: a group anchored by what it holds, else stretched with its
			// parts anchored each
			if ( win == NULL || win->background != NULL || win->backColor.w() > 0.0f ) {
				continue;		// drawn over the whole screen
			}
			idRectangle content;
			if ( !win->HudContentBounds( r.x, r.y, content ) ) {
				continue;
			}
			if ( overlay || HudFullScreen( content ) ) {
				win->AutoAnchorHudChildren( r.x, r.y, overlay );
			} else {
				win->cstAnchor = HudAnchorFor( content );		// its children follow it
			}
			continue;
		}
		if ( overlay && !( r.w >= HUD_FULL_WIDTH ) ) {
			continue;
		}
		// text keeps to where it is written - left-aligned text by its start (a target's name
		// beside the crosshair, room to the screen edge after it), right-aligned by its end;
		// a line as wide as the screen too, unless centred (Doom 3's left-aligned messages and
		// right-aligned hit counter keep to their sides, as the WideGuis pack anchors them)
		if ( textOnly && ( r.w < HUD_FULL_WIDTH || align != 1 ) ) {
			if ( align == 1 ) {
				r.x += r.w * 0.5f;
			} else if ( align == 2 ) {
				r.x += r.w;
			}
			r.w = 0.0f;
		}
		if ( simp != NULL ) {
			simp->cstAnchor = HudAnchorFor( r );
		} else {
			win->cstAnchor = HudAnchorFor( r );		// its children follow it
		}
	}
}

/*
================
idWindow::HasCstAnchors
================
*/
bool idWindow::HasCstAnchors( void ) {
	if ( cstAnchor != idDeviceContext::CST_ANCHOR_NONE ) {
		return true;
	}
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		if ( drawWindows[i].simp != NULL ) {
			if ( drawWindows[i].simp->cstAnchor != idDeviceContext::CST_ANCHOR_NONE ) {
				return true;
			}
		} else if ( drawWindows[i].win != NULL && drawWindows[i].win->HasCstAnchors() ) {
			return true;
		}
	}
	return false;
}

/*
================
idWindow::GetCstAnchors, SetCstAnchors
================
*/
void idWindow::GetCstAnchors( idList<cstAnchorState_t> &out ) {
	cstAnchorState_t s;
	s.anchor = cstAnchor;
	s.anchorTo = cstAnchorTo;
	s.factor = cstAnchorFactor;
	out.Append( s );
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		idSimpleWindow *simp = drawWindows[i].simp;
		if ( simp != NULL ) {
			s.anchor = simp->cstAnchor;
			s.anchorTo = simp->cstAnchorTo;
			s.factor = simp->cstAnchorFactor;
			out.Append( s );
		} else if ( drawWindows[i].win != NULL ) {
			drawWindows[i].win->GetCstAnchors( out );
		}
	}
}

void idWindow::SetCstAnchors( const idList<cstAnchorState_t> &in, int &index ) {
	if ( index >= in.Num() ) {
		return;
	}
	cstAnchor = in[index].anchor;
	cstAnchorTo = in[index].anchorTo;
	cstAnchorFactor = in[index].factor;
	index++;
	for ( int i = 0; i < drawWindows.Num() && index < in.Num(); i++ ) {
		idSimpleWindow *simp = drawWindows[i].simp;
		if ( simp != NULL ) {
			simp->cstAnchor = in[index].anchor;
			simp->cstAnchorTo = in[index].anchorTo;
			simp->cstAnchorFactor = in[index].factor;
			index++;
		} else if ( drawWindows[i].win != NULL ) {
			drawWindows[i].win->SetCstAnchors( in, index );
		}
	}
}

/*
================
idWindow::SetChildCstAnchor
================
*/
bool idWindow::SetChildCstAnchor( const char *childName, int anchor ) {
	drawWin_t *dw = FindChildByName( childName );
	if ( dw == NULL ) {
		return false;
	}
	if ( dw->simp != NULL ) {
		dw->simp->cstAnchor = anchor;
	} else if ( dw->win != NULL ) {
		dw->win->cstAnchor = anchor;
	}
	return true;
}

/*
================
idWindow::AutoAnchorMenuFill

DUDE: a full-screen menu composed for 4:3 - a picture over the whole screen, the menu itself on
it (Doom 3's death screen, guis/restart.gui) - laid out for any screen as the community WideGuis
pack lays it out by hand: what paints a backdrop as wide as the screen fills the screen,
stretched; the rest keeps 4:3 proportions at the centre, so it sits where the 4:3 menu sat. Not
scaled to 4:3 as a whole (the backdrop would leave bars at the sides); the mouse then roams the
whole screen, as the anchored windows expect, and the cursor is drawn unstretched. Only with
cst_hudAdjustAspect on (read at load), else the menu is scaled to 4:3 as before.
================
*/
void idWindow::AutoAnchorMenuFill( void ) {
	if ( !cst_hudAdjustAspect.GetBool() ) {
		return;
	}
	flags |= WIN_NO_SCALETO43;
	cstCursorCentered = true;
	for ( int i = 0; i < drawWindows.Num(); i++ ) {
		idWindow *win = drawWindows[i].win;
		idSimpleWindow *simp = drawWindows[i].simp;
		const idRectangle r = HudArea( simp != NULL ? (idRectangle)simp->rect : (idRectangle)win->rect );
		const bool paints = simp != NULL
			? ( simp->background != NULL || simp->backColor.w() > 0.0f )
			: ( win->background != NULL || win->backColor.w() > 0.0f );
		if ( paints && r.w >= HUD_FULL_WIDTH ) {
			continue;		// a backdrop: fills the screen
		}
		if ( simp != NULL ) {
			simp->cstAnchor = idDeviceContext::CST_ANCHOR_CENTER_CENTER;
		} else {
			win->cstAnchor = idDeviceContext::CST_ANCHOR_CENTER_CENTER;		// its children follow it
		}
	}
}

/*
================
idWindow::AutoAnchorHud

The desktop of a HUD (overlay: only its lines of text as wide as the screen)
================
*/
void idWindow::AutoAnchorHud( bool overlay ) {
	AutoAnchorHudChildren( rect.x(), rect.y(), overlay );
}

/*
================
idWindow::IsSimple
================
*/
bool idWindow::IsSimple() {

	// dont do simple windows when in gui editor
	if ( com_editors & EDITOR_GUI ) {
		return false;
	}

	// DUDE: a Prey window type draws more than an idSimpleWindow can (a buttonDef's art, ...)
	if ( preyWindowType != PREY_WIN_NONE ) {
		return false;
	}

	if (ops.Num()) {
		return false;
	}
	if (flags & (WIN_HCENTER | WIN_VCENTER)) {
		return false;
	}
	if (children.Num() || drawWindows.Num()) {
		return false;
	}
	for (int i = 0; i < SCRIPT_COUNT; i++) {
		if (scripts[i]) {
			return false;
		}
	}
	if (timeLineEvents.Num()) {
		return false;
	}

	if ( namedEvents.Num() ) {
		return false;
	}

	return true;
}

/*
================
idWindow::ContainsStateVars
================
*/
bool idWindow::ContainsStateVars() {
	if ( updateVars.Num() ) {
		return true;
	}
	int c = children.Num();
	for (int i = 0; i < c; i++) {
		if ( children[i]->ContainsStateVars() ) {
			return true;
		}
	}
	return false;
}

/*
================
idWindow::Interactive
================
*/
bool idWindow::Interactive() {
	if ( scripts[ ON_ACTION ] ) {
		return true;
	}
	int c = children.Num();
	for (int i = 0; i < c; i++) {
		if (children[i]->Interactive()) {
			return true;
		}
	}
	return false;
}

/*
================
idWindow::SetChildWinVarVal
================
*/
void idWindow::SetChildWinVarVal(const char *name, const char *var, const char *val) {
	drawWin_t *dw = FindChildByName(name);
	idWinVar *wv = NULL;
	if (dw && dw->simp) {
		wv = dw->simp->GetWinVarByName(var);
	} else if (dw && dw->win) {
		wv = dw->win->GetWinVarByName(var);
	}
	if (wv) {
		wv->Set(val);
		wv->SetEval(false);
	}
}


/*
================
idWindow::FindChildByPoint

Finds the window under the given point
================
*/
idWindow* idWindow::FindChildByPoint ( float x, float y, idWindow** below ) {
	int c = children.Num();

	// If we are looking for a window below this one then
	// the next window should be good, but this one wasnt it
	if ( *below == this ) {
		*below = NULL;
		return NULL;
	}

	if ( !Contains ( drawRect, x, y ) ) {
		return NULL;
	}

	for (int i = c - 1; i >= 0 ; i-- ) {
		idWindow* found = children[i]->FindChildByPoint ( x, y, below );
		if ( found ) {
			if ( *below ) {
				continue;
			}

			return found;
		}
	}

	return this;
}

/*
================
idWindow::FindChildByPoint
================
*/
idWindow* idWindow::FindChildByPoint ( float x, float y, idWindow* below )
{
	return FindChildByPoint ( x, y, &below );
}

/*
================
idWindow::GetChildCount

Returns the number of children
================
*/
int idWindow::GetChildCount ( void )
{
	return drawWindows.Num ( );
}

/*
================
idWindow::GetChild

Returns the child window at the given index
================
*/
idWindow* idWindow::GetChild ( int index )
{
	return drawWindows[index].win;
}

/*
================
idWindow::GetChildIndex

Returns the index of the given child window
================
*/
int idWindow::GetChildIndex ( idWindow* window ) {
	int find;
	for ( find = 0; find < drawWindows.Num(); find ++ ) {
		if ( drawWindows[find].win == window ) {
			return find;
		}
	}
	return -1;
}

/*
================
idWindow::RemoveChild

Removes the child from the list of children.   Note that the child window being
removed must still be deallocated by the caller
================
*/
void idWindow::RemoveChild ( idWindow *win ) {
	int find;

	// Remove the child window
	children.Remove ( win );

	for ( find = 0; find < drawWindows.Num(); find ++ )
	{
		if ( drawWindows[find].win == win )
		{
			drawWindows.RemoveIndex ( find );
			break;
		}
	}
}

/*
================
idWindow::InsertChild

Inserts the given window as a child into the given location in the zorder.
================
*/
bool idWindow::InsertChild ( idWindow *win, idWindow* before )
{
	AddChild ( win );

	win->parent = this;

	drawWin_t dwt;
	dwt.simp = NULL;
	dwt.win = win;

	// If not inserting before anything then just add it at the end
	if ( before ) {
		int index;
		index = GetChildIndex ( before );
		if ( index != -1 ) {
			drawWindows.Insert ( dwt, index );
			return true;
		}
	}

	drawWindows.Append ( dwt );
	return true;
}

/*
================
idWindow::ScreenToClient
================
*/
void idWindow::ScreenToClient ( idRectangle* r ) {
	int		  x;
	int		  y;
	idWindow* p;

	for ( p = this, x = 0, y = 0; p; p = p->parent ) {
		x += p->rect.x();
		y += p->rect.y();
	}

	r->x -= x;
	r->y -= y;
}

/*
================
idWindow::ClientToScreen
================
*/
void idWindow::ClientToScreen ( idRectangle* r ) {
	int		  x;
	int		  y;
	idWindow* p;

	for ( p = this, x = 0, y = 0; p; p = p->parent ) {
		x += p->rect.x();
		y += p->rect.y();
	}

	r->x += x;
	r->y += y;
}

/*
================
idWindow::SetDefaults

Set the window do a default window with no text, no background and
default colors, etc..
================
*/
void idWindow::SetDefaults ( void ) {
	forceAspectWidth = 640.0f;
	forceAspectHeight = 480.0f;
	matScalex = 1;
	matScaley = 1;
	borderSize = 0;
	noTime = false;
	visible = true;
	textAlign = 0;
	textAlignx = 0;
	textAligny = 0;
	noEvents = false;
	rotate = 0;
	shear.Zero();
	textScale = 0.35f;
	textSpacing = 0.0f;
	textStyle = 0.0f;
	backColor.Zero();
	foreColor = idVec4(1, 1, 1, 1);
	hoverColor = idVec4(1, 1, 1, 1);
	matColor = idVec4(1, 1, 1, 1);
	borderColor.Zero();
	text = "";

	background = NULL;
	backGroundName = "";
}

/*
================
idWindow::UpdateFromDictionary

The editor only has a dictionary to work with so the easiest way to push the
values of the dictionary onto the window is for the window to interpret the
dictionary as if were a file being parsed.
================
*/
bool idWindow::UpdateFromDictionary ( idDict& dict ) {
	const idKeyValue*	kv;
	int					i;

	SetDefaults ( );

	// Clear all registers since they will get recreated
	regList.Reset ( );
	expressionRegisters.Clear ( );
	ops.Clear ( );

	for ( i = 0; i < dict.GetNumKeyVals(); i ++ ) {
		kv = dict.GetKeyVal ( i );

		// Special case name
		if ( !kv->GetKey().Icmp ( "name" ) ) {
			name = kv->GetValue();
			continue;
		}

		idParser src( kv->GetValue().c_str(), kv->GetValue().Length(), "",
					  LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_ALLOWMULTICHARLITERALS | LEXFL_ALLOWBACKSLASHSTRINGCONCAT );
		if ( !ParseInternalVar ( kv->GetKey(), &src ) ) {
			// Kill the old register since the parse reg entry will add a new one
			if ( !ParseRegEntry ( kv->GetKey(), &src ) ) {
				continue;
			}
		}
	}

	EvalRegs(-1, true);

	SetupFromState();
	PostParse();

	return true;
}
