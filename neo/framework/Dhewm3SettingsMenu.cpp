#ifndef IMGUI_DISABLE

#include <algorithm> // std::sort - TODO: replace with something custom..

#include "sys/sys_sdl.h"

#define IMGUI_DEFINE_MATH_OPERATORS

#include "Common.h"

#include "idlib/LangDict.h"

#include "KeyInput.h"
#include "UsercmdGen.h" // key bindings
#include "FileSystem.h" // DUDE: default gamepad bindings cfg
#include "DeclEntityDef.h"
#include "Session_local.h" // sessLocal.GetActiveMenu()

#include "sys/sys_imgui.h"
#include "../libs/imgui/imgui_internal.h"

#include "renderer/tr_local.h" // render cvars
#include "renderer/rhi/RHI.h" // DLSS availability (the AA list)
#include "framework/DlssDownload.h" // DLSS: fetch NVIDIA's library on consent

// DLSS file names for the AA tooltip, by platform (as NGX_*_LIBRARY_NAME in renderer/rhi/vk/NgxRuntime.h)
#ifdef _WIN32
#define DLSS_MENU_CORE_NAME	"nvngx.dll"
#define DLSS_MENU_DLSS_NAME	"nvngx_dlss.dll"
#else
#define DLSS_MENU_CORE_NAME	"libnvidia-ngx.so.1"
#define DLSS_MENU_DLSS_NAME	"libnvidia-ngx-dlss.so.<version>"
#endif
#include "renderer/Material.h" // idMaterial + pbrCategory_t (PBR material editor)
#include "sound/snd_local.h" // sound cvars

extern const char* D3_GetGamepadStartButtonName();

extern idCVar imgui_style;

extern idCVar r_customWidth;
extern idCVar r_customHeight;
extern idCVar com_maxFPS;
extern idCVar com_interpolate;

extern bool R_GetModeInfo( int *width, int *height, int mode );
extern bool R_IsVidModeOnDisplay( int mode );	// DUDE: RenderSystem_init.cpp

extern const char *Com_BuiltInGamepadBindings( void );	// DUDE: Common.cpp, Prey's built-in gamepad layout

// DLSS Ray Reconstruction (RhiWorld.cpp, docs/dlss-ray-reconstruction.md): the Antialiasing & Upscaling group's entry
extern idCVar r_dlssRR;
extern idCVar r_dlssRRPreset;

// below, outside the anonymous namespace (Common.cpp's config-schema step calls it too)
int Com_DudePresetFlashBounce( int tier, int rtx );

namespace {

const char* GetLocalizedString( const char* id, const char* fallback )
{
	if ( id == nullptr || id[0] == '\0' ) {
		return fallback;
	}
	const char* ret = common->GetLanguageDict()->GetString( id );
	if ( ret == nullptr || ret[0] == '\0'
	    || ( ret[0] == '#' && idStr::Cmpn( ret, STRTABLE_ID, STRTABLE_ID_LENGTH ) == 0 ) ) {
		ret = fallback;
	}
	return ret;
}

// TODO: move the following two functions into sys_imgui.cpp ?
static void AddTooltip( const char* text )
{
	if ( ImGui::BeginItemTooltip() )
	{
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
		ImGui::TextUnformatted( text );
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

// DUDE: reset a cvar we only have by name (no idCVar& in scope) to its registered default.
static void ResetNamedCvar( const char *name )
{
	idCVar *c = cvarSystem->Find( name );
	if ( c ) {
		c->Reset();
	}
}

static void AddDescrTooltip( const char* description )
{
	if ( description != nullptr ) {
		ImGui::SameLine();
		ImGui::TextDisabled( "(?)" );
		AddTooltip( description );
	}
}



/*************************
 *                       *
 *    Keybinding Menu    *
 *                       *
 *************************/

struct BindingEntry;
static BindingEntry* FindBindingEntryForKey( int keyNum );
static idCVar imgui_numBindingColumns( "imgui_numBindingColumns", "3", CVAR_ARCHIVE|CVAR_SYSTEM|CVAR_INTEGER, "Number of columns with bindings in DUDE settings menu's Bindings tab", 1, 10 );

static int rebindKeyNum = -1; // only used for HandleRebindPopup()
static BindingEntry* rebindOtherEntry = nullptr; // ditto

static bool IsKeyPressed( ImGuiKey key ) {
	return ImGui::IsKeyPressed( key, false );
}

// is Enter (or Keypad Enter) or gamepad A (or equivalent on non-xinput-devices) pressed?
// used for confirmation in popup dialogs, and to initiate key binding in the binding tables
static bool IsConfirmKeyPressed() {
	return IsKeyPressed( ImGuiKey_Enter ) || IsKeyPressed( ImGuiKey_KeypadEnter )
	       || IsKeyPressed( ImGuiKey_GamepadFaceDown );
}

// is Delete, Backspace or gamepad Y (or equivalent on non-xinput-devices) pressed?
static bool IsClearKeyPressed() {
	return IsKeyPressed( ImGuiKey_Delete ) || IsKeyPressed( ImGuiKey_Backspace )
	       || IsKeyPressed( ImGuiKey_GamepadFaceUp );
}

// is Escape or gamepad Start or gamepad B (or equivalents on non-xinput-devices) pressed?
static bool IsCancelKeyPressed() {
	// using Escape, gamepad Start and gamepad B for cancel, except in the
	// binding case, there only Esc and Start work (so gamepad B can be bound),
	// but the binding popup doesn't use this function anyway

	// Note: In Doom3, Escape opens/closes the main menu, so in DUDE the gamepad Start button
	//       behaves the same, incl. the specialty that it can't be bound by the user
	return IsKeyPressed( ImGuiKey_Escape ) || IsKeyPressed( ImGuiKey_GamepadFaceRight )
	       || IsKeyPressed( ImGuiKey_GamepadStart );
}

static const char* GetGamepadStartName() {
	return D3_GetGamepadStartButtonName();
}

static const char* GetGamepadCancelButtonNames() {
	static char ret[64];
	// on xbox: "Pad B or Pad Start"
	D3_snprintfC99( ret, sizeof(ret), "%s or %s", Sys_GetLocalizedJoyKeyName( K_JOY_BTN_EAST ), GetGamepadStartName() );
	return ret;
}

static const char* GetGamepadBindNowButtonName() { // TODO: rename to confirm or sth
	return Sys_GetLocalizedJoyKeyName( K_JOY_BTN_SOUTH ); // xbox A
}

static const char* GetGamepadUnbindButtonName() {
	return Sys_GetLocalizedJoyKeyName( K_JOY_BTN_NORTH ); // xbox Y
}


const char* GetKeyName( int keyNum, bool localized = true )
{
	if( keyNum <= 0 )
		return "<none>";

	if ( keyNum >= 'a' && keyNum <= 'z' ) {
		static char oneChar[2] = {};
		oneChar[0] = keyNum - 32; // to uppercase
		return oneChar;
	}
	// handle scancodes separately, because ImGui uses UTF-8, while DUDE uses ISO8859-1
	if ( keyNum >= K_FIRST_SCANCODE && keyNum <= K_LAST_SCANCODE ) {
		const char* scName = NULL;
		if ( localized ) {
			scName = Sys_GetLocalizedScancodeNameUTF8( keyNum );
		} else {
			scName = Sys_GetScancodeName( keyNum );
		}
		if ( scName != NULL ) {
			return scName;
		}
	}

	return idKeyInput::KeyNumToString( keyNum, localized );
}

// background color for the first column of the binding table, that contains the name of the command
static ImU32 displayNameBGColor = 0;

static const ImVec4 RedButtonColor(1.00f, 0.17f, 0.17f, 0.58f);
static const ImVec4 RedButtonHoveredColor(1.00f, 0.17f, 0.17f, 1.00f);
static const ImVec4 RedButtonActiveColor(1.00f, 0.37f, 0.37f, 1.00f);

static float CalcDialogButtonWidth()
{
	// with the standard font, 120px wide Ok/Cancel buttons look good,
	// this text (+default padding) has that width there
	float testTextWidth = ImGui::CalcTextSize( "Ok or Cancel ???" ).x;
	float framePadWidth = ImGui::GetStyle().FramePadding.x;
	return testTextWidth + 2.0f * framePadWidth;
}


enum BindingEntrySelectionState {
	BESS_NotSelected = 0,
	BESS_Selected,
	BESS_WantBind,
	BESS_WantClear,
	BESS_WantRebind // we were in WantBind, but the key is already bound to another command, so show a confirmation popup
};

struct BoundKey {
	int keyNum = -1;
	idStr keyName;
	idStr internalKeyName; // the one used in bind commands in the D3 console and config

	void Set( int _keyNum )
	{
		keyNum = _keyNum;
		keyName = GetKeyName( _keyNum, true );
		internalKeyName = GetKeyName( _keyNum, false );
	}

	void Clear()
	{
		keyNum = -1;
		keyName = "";
		internalKeyName = "";
	}

	BoundKey() = default;

	BoundKey ( int _keyNum ) {
		Set( _keyNum );
	}

};

struct BindingEntryTemplate {
	const char* command;
	const char* name;
	const char* nameLocStr;
	const char* description;
};

struct BindingEntry {
	idStr command; // "_impulse3" or "_forward" or similar - or "" for heading entry
	idStr displayName;
	idList<BoundKey> bindings;

	const char* description = nullptr;

	enum {
		BIND_NONE   = -1, // no binding currently selected
		// all are selected (clicked command name column): clear all,
		//   or add a new binding in some visible column (idx in bindings < numBindingColumns)
		BIND_ALL    = -2,
		// append new binding at the end, or set it in unused bindings entry, if any (used by AllBindingsWindow)
		BIND_APPEND = -3
	};
	// which binding is currently selected in the UI, if any (and only if this
	//   binding entry is currently active according to Draw()'s oldSelState)
	int selectedBinding = BIND_NONE; // index in bindings or one of the enum values

	BindingEntry() = default;

	BindingEntry( const char* _displayName ) : displayName(_displayName) {}

	BindingEntry( const char* _command, const char* _displayName, const char* descr = nullptr )
	: command( _command ), displayName( _displayName ), description( descr ) {}

	BindingEntry( const idStr& _command, const idStr& _displayName, const char* descr = nullptr )
		: command( _command ), displayName( _displayName ), description( descr ) {}

	BindingEntry( const idStr& _command, const char* _displayName, const char* descr = nullptr )
		: command( _command ), displayName( _displayName ), description( descr ) {}

	BindingEntry( const BindingEntryTemplate& bet )
	: command( bet.command ), description( bet.description ) {
		displayName = GetLocalizedString( bet.nameLocStr, bet.name );
		displayName.StripTrailingWhitespace();
	}

	bool IsHeading() const
	{
		return command.Length() == 0;
	}

	// only removes the entry from bindings, does *not* unbind!
	void RemoveBindingEntry( unsigned idx )
	{
		if ( idx < (unsigned)bindings.Num() ) {
			bindings.RemoveIndex( idx );
		}
	}

	// remove all entries from bindings that don't have a key set
	void CompactBindings()
	{
		for ( int i = bindings.Num() - 1; i >= 0; --i ) {
			if ( bindings[i].keyNum == -1 ) {
				RemoveBindingEntry( i );
			}
		}
	}

	// also updates this->selectedColumn
	void UpdateSelectionState( int bindIdx, /* in+out */ BindingEntrySelectionState& selState )
	{
		// if currently a popup is shown for creating a new binding or clearing one (BESS_WantBind
		// or BESS_WantClear), everything is still rendered, but in a disabled (greyed out) state
		// and shouldn't handle any input => then there's not much to do here,
		//  except for highlighting at the end of the function
		if ( selState < BESS_WantBind ) {
			if ( ImGui::IsItemFocused() ) {
				// Note: even when using the mouse, clicking a selectable will make it focused,
				//  so it's possible to select a command (or specific binding of a command)
				//  with the mouse and then press Enter to (re)bind it or Delete to clear it.
				//  So whether something is selected mostly is equivalent to it being focused.
				//  In the initial development of this code that wasn't the case, so there
				//  *might* be some small inconsistencies due to that; but also intentional
				//  special cases, like a binding entry being drawn as selected while
				//  one of the popups is open to modify it
				//  (=> it doesn't have focus then because the popup has focus)
				//  That's not just cosmetical, selState and selectedBinding are
				//  used to configure the popup.

				selectedBinding = bindIdx;

				if ( IsConfirmKeyPressed() ) {
					selState = BESS_WantBind;
				} else if ( IsClearKeyPressed() ) {
					bool nothingToClear = false;
					if ( bindIdx == BIND_ALL ) {
						if ( bindings.Num() == 0 ) {
							D3::ImGuiHooks::ShowWarningOverlay( "No keys are bound to this command, so there's nothing to unbind" );
							nothingToClear = true;
						}
					} else if ( bindIdx < 0 || bindIdx >= bindings.Num() || bindings[bindIdx].keyNum == -1 ) {
						D3::ImGuiHooks::ShowWarningOverlay( "No bound key selected for unbind" );
						nothingToClear = true;
					}

					selState = nothingToClear ? BESS_Selected : BESS_WantClear;
				} else if ( selState == BESS_NotSelected ) {
					selState = BESS_Selected;
				}
			} else if (selectedBinding == bindIdx && selState != BESS_NotSelected) {
				// apparently this was still selected last frame, but is not focused anymore => unselect it
				selState = BESS_NotSelected;
			}

			if ( ImGui::IsItemHovered() ) { // mouse cursor is on this item
				if ( bindIdx == BIND_ALL ) {
					// if the first column (command name, like "Move Left") is hovered, highlight the whole row
					// A normal Selectable would use ImGuiCol_HeaderHovered, but I use that as the "selected"
					// color (in Draw()), so use the next brighter thing (ImGuiCol_HeaderActive) here.
					ImU32 highlightRowColor = ImGui::GetColorU32( ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive) );
					ImGui::TableSetBgColor( ImGuiTableBgTarget_RowBg0, highlightRowColor );
				}

				if ( ImGui::IsMouseDoubleClicked( 0 ) ) {
					selState = BESS_WantBind;
					selectedBinding = bindIdx;
				}
				// Note: single-clicking an item gives it focus, so that's implictly
				//  handled above in `if ( ImGui::IsItemFocused() ) { ...`
			}
		}

		// this column is selected => highlight it
		if ( selState != BESS_NotSelected && selectedBinding == bindIdx ) {
			// ImGuiCol_Header would be the regular "selected cell/row" color that Selectable would use
			// but ImGuiCol_HeaderHovered is more visible, IMO
			ImU32 highlightRowColor = ImGui::GetColorU32( ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered) );
			ImGui::TableSetBgColor( ImGuiTableBgTarget_CellBg, highlightRowColor );

			if ( bindIdx == BIND_ALL ) {
				// the displayName column is selected => highlight the whole row
				ImGui::TableSetBgColor( ImGuiTableBgTarget_RowBg0, highlightRowColor );
				// (yes, still set the highlight color for ImGuiTableBgTarget_CellBg above for extra
				//  highlighting of the column 0 cell, otherwise it'd look darker due to displayNameBGColor)
			}
		}
	}

	bool DrawAllBindingsWindow( /* in+out */ BindingEntrySelectionState& selState, bool newOpen, const ImVec2& btnMin, const ImVec2& btnMax )
	{
		bool showThisMenu = true;
		idStr menuWinTitle = idStr::Format( "All keys bound to %s###allBindingsWindow", displayName.c_str() );
		int numBindings = bindings.Num();

		ImGuiWindowFlags menuWinFlags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;
		const float fontSize = ImGui::GetFontSize();
		ImVec2 winMinSize = ImGui::CalcTextSize( menuWinTitle, nullptr, true );
		winMinSize.x += fontSize * 2.0f;
		const ImGuiViewport& viewPort = *ImGui::GetMainViewport();
		ImVec2 maxWinSize( viewPort.WorkSize.x, viewPort.WorkSize.y * 0.9f );
		// make sure the window is big enough to show the full title (incl. displayName)
		// and that it fits into the screen (it can scroll if it gets too long)
		ImGui::SetNextWindowSizeConstraints( winMinSize, maxWinSize );

		static ImVec2 winPos;
		if ( newOpen ) {
			// position the window right next to the [++] button that opens/closes it
			winPos = btnMin;
			winPos.x = btnMax.x + ImGui::GetStyle().ItemInnerSpacing.x;
			ImGui::OpenPopup( menuWinTitle );
			ImGui::SetNextWindowPos(winPos);
			ImGui::SetNextWindowFocus();
		}

		if ( ImGui::Begin( menuWinTitle, &showThisMenu, menuWinFlags ) )
		{
			ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg;
			if ( numBindings > 0 && ImGui::BeginTable( "AllBindingsForCommand", 2, tableFlags ) ) {
				ImGui::TableSetupColumn("command", ImGuiTableColumnFlags_WidthStretch);
				ImGui::TableSetupColumn("buttons", ImGuiTableColumnFlags_WidthFixed);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex( 0 );

				// turn the next button (Unbind all) red
				ImGui::PushStyleColor( ImGuiCol_Button, RedButtonColor );
				ImGui::PushStyleColor( ImGuiCol_ButtonHovered, RedButtonHoveredColor );
				ImGui::PushStyleColor( ImGuiCol_ButtonActive,  RedButtonActiveColor );

				ImGui::Indent();
				if ( ImGui::Button( idStr::Format( "Unbind all" ) ) ) {
					selState = BESS_WantClear;
					selectedBinding = BIND_ALL;
				} else {
					ImGui::SetItemTooltip( "Remove all keybindings for %s", displayName.c_str() );
				}

				ImGui::Unindent();
				ImGui::PopStyleColor(3); // return to normal button color

				ImGui::TableSetColumnIndex( 1 );

				float helpHoverWidth = ImGui::CalcTextSize("(?)").x;
				float offset = ImGui::GetContentRegionAvail().x - helpHoverWidth;
				ImGui::SetCursorPosX( ImGui::GetCursorPosX() + offset );
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled( "(?)" );
				if ( ImGui::BeginItemTooltip() ) {
					ImGui::PushTextWrapPos( ImGui::GetFontSize() * 35.0f );
					ImGui::Text( "You can close this window with Escape (or %s) or by clicking the little (x) button or by clicking the [++] button again.",
								 GetGamepadCancelButtonNames() );
					ImGui::PopTextWrapPos();
					ImGui::EndTooltip();
				}

				ImGui::Spacing();

				ImU32 highlightRowColor = 0;
				if ( selectedBinding == BIND_ALL ) {
					highlightRowColor = ImGui::GetColorU32( ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered) );
				}

				ImGui::Indent( fontSize * 0.5f );

				for ( int bnd = 0; bnd < numBindings; ++bnd ) {
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex( 0 );

					ImGui::PushID( bnd ); // the buttons have the same names in every row, so push the row number as ID

					bool colHasBinding = bindings[bnd].keyNum != -1;
					const char* keyName = "";

					if ( colHasBinding ) {
						keyName = bindings[bnd].keyName.c_str();
						ImGui::AlignTextToFramePadding();
						ImGui::TextUnformatted( keyName );
						AddTooltip( bindings[bnd].internalKeyName.c_str() );
					}

					if ( selectedBinding == BIND_ALL ) {
						// if all bindings are selected from the binding table (for clear all),
						// mark the whole first row here. otherwise, nothing is marked here,
						// as in this window only the buttons are clickble, not the key cells
						ImGui::TableSetBgColor( ImGuiTableBgTarget_CellBg, highlightRowColor );
					}

					ImGui::TableNextColumn();
					if ( colHasBinding ) {
						if ( ImGui::Button( "Rebind" ) ) {
							selState = BESS_WantBind;
							selectedBinding = bnd;
						} else {
							ImGui::SetItemTooltip( "Unbind '%s' and bind another key to %s", keyName, displayName.c_str() );
						}
						ImGui::SameLine();
						ImGui::SetCursorPosX( ImGui::GetCursorPosX() + fontSize*0.5f );
						if ( ImGui::Button( "Unbind" ) ) {
							selState = BESS_WantClear;
							selectedBinding = bnd;
						} else {
							ImGui::SetItemTooltip( "Unbind key '%s' from %s", keyName, displayName.c_str() );
						}
					} else {
						if ( ImGui::Button( "Bind" ) ) {
							selState = BESS_WantBind;
							selectedBinding = bnd;
						} else {
							ImGui::SetItemTooltip( "Set a keybinding for %s", displayName.c_str() );
						}
					}

					ImGui::PopID(); // bnd
				}

				ImGui::EndTable();
			}

			const char* addBindButtonLabel = (numBindings == 0) ? "Bind a key" : "Bind another key";
			float buttonWidth = ImGui::CalcTextSize(addBindButtonLabel).x + 2.0f * ImGui::GetStyle().FramePadding.x;
			ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - buttonWidth);

			if ( ImGui::Button( addBindButtonLabel ) ) {
				selState = BESS_WantBind;
				selectedBinding = BIND_APPEND;
			} else {
				ImGui::SetItemTooltip( "Add %s keybinding for %s",
									   (numBindings == 0) ? "a" : "another",
									   displayName.c_str() );
			}

			ImVec2 winSize = ImGui::GetWindowSize();
			ImRect winRect;
			winRect.Min = ImGui::GetWindowPos();
			winRect.Max = winRect.Min + winSize;
			ImRect workRect(viewPort.WorkPos, viewPort.WorkPos + viewPort.WorkSize);

			if ( !workRect.Contains(winRect) ) {
				// this window is at least partly outside the visible area of the screen (or SDL window)
				// => move it around so it's completely visible, if possible
				ImRect r_avoid( btnMin, btnMax );
				r_avoid.Expand( ImGui::GetStyle().ItemInnerSpacing );

				ImGuiDir dir = ImGuiDir_Right;
				ImVec2 newWinPos = ImGui::FindBestWindowPosForPopupEx( ImVec2(btnMin.x, btnMax.y),
							winSize, &dir, workRect, r_avoid, ImGuiPopupPositionPolicy_Default );
				ImVec2 posDiff = newWinPos - winPos;
				if ( fabsf(posDiff.x) > 2.0f || fabsf(posDiff.y) > 2.0f ) {
					winPos = newWinPos;
					ImGui::SetWindowPos( newWinPos );
				}
			}

			// allow closing this window with escape
			if ( ImGui::IsWindowFocused() && IsCancelKeyPressed() ) {
				showThisMenu = false;
			}
		}
		ImGui::End();

		return showThisMenu;
	}

	BindingEntrySelectionState Draw( int bindRowNum, const BindingEntrySelectionState oldSelState )
	{
		if ( IsHeading() ) {
			ImGui::SeparatorText( displayName );
			if ( description ) {
				AddDescrTooltip( description );
			}
		} else {
			ImGui::PushID( command );

			ImGui::TableNextRow( 0, ImGui::GetFrameHeightWithSpacing() );
			ImGui::TableSetColumnIndex( 0 );
			ImGui::AlignTextToFramePadding();

			// the first column (with the display name in it) gets a different background color
			ImGui::TableSetBgColor( ImGuiTableBgTarget_CellBg, displayNameBGColor );

			BindingEntrySelectionState newSelState = oldSelState;

			// not really using the selectable feature, mostly making it selectable
			// so keyboard/gamepad navigation works
			ImGui::Selectable( "##cmd", false, 0 );

			UpdateSelectionState( BIND_ALL, newSelState );

			ImGui::SameLine();
			ImGui::TextUnformatted( displayName );

			AddTooltip( command );

			if ( description ) {
				AddDescrTooltip( description );
			}

			const int numBindingColumns = imgui_numBindingColumns.GetInteger();
			int numBindings = bindings.Num();
			for ( int bnd=0; bnd < numBindingColumns ; ++bnd ) {
				ImGui::TableSetColumnIndex( bnd+1 );

				bool colHasBinding = (bnd < numBindings) && bindings[bnd].keyNum != -1;
				char selTxt[128];
				if ( colHasBinding ) {
					D3_snprintfC99( selTxt, sizeof(selTxt), "%s###%d", bindings[bnd].keyName.c_str(), bnd );
				} else {
					D3_snprintfC99( selTxt, sizeof(selTxt), "###%d", bnd );
				}
				ImGui::Selectable( selTxt, false, 0 );
				UpdateSelectionState( bnd, newSelState );

				if ( colHasBinding ) {
					AddTooltip( bindings[bnd].internalKeyName.c_str() );
				}
			}

			ImGui::TableSetColumnIndex( numBindingColumns + 1 );
			// the last column contains a "++" button that opens a window that lists all bindings
			// for this rows command (including ones not listed in the table because of lack of columns)
			// if there actually are more bindings than columns, the button is red, else it has the default color
			// clicking the button again will close the window, and the buttons color depends on whether
			// its window is open or not. only one such window can be open at at time, clicking the
			// button in another row closes the current window and opens a new one
			static int  showAllBindingsMenuRowNum = -1;
			bool allBindWinWasOpen = (showAllBindingsMenuRowNum == bindRowNum);
			int styleColorsToPop = 0;
			if ( numBindings <= numBindingColumns ) {
				if ( allBindWinWasOpen ) {
					// if the all bindings menu/window is showed for this entry,
					// the button is "active" => switch its normal and hovered colors
					ImVec4 btnColor = ImGui::GetStyleColorVec4( ImGuiCol_ButtonHovered );
					ImGui::PushStyleColor( ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_Button) );
					ImGui::PushStyleColor( ImGuiCol_Button, btnColor );
					styleColorsToPop = 2;
				}
			} else { // more bindings than can be shown in the table => make ++ button red
				ImGui::PushStyleColor( ImGuiCol_Button, allBindWinWasOpen ? RedButtonHoveredColor : RedButtonColor );
				ImGui::PushStyleColor( ImGuiCol_ButtonHovered, allBindWinWasOpen ? RedButtonColor : RedButtonHoveredColor );
				ImGui::PushStyleColor( ImGuiCol_ButtonActive, RedButtonActiveColor );
				styleColorsToPop = 3;
			}

			// TODO: close the window if another row has been selected (or used to create/delete a binding or whatever)?
			bool newOpen = false;
			if ( ImGui::Button( "++" ) ) {
				showAllBindingsMenuRowNum = allBindWinWasOpen ? -1 : bindRowNum;
				newOpen = true;
				CompactBindings();
			}
			if ( ImGui::IsItemFocused() && newSelState != BESS_NotSelected ) {
				newSelState = BESS_NotSelected;
			}
			ImVec2 btnMin = ImGui::GetItemRectMin();
			ImVec2 btnMax = ImGui::GetItemRectMax();
			if ( numBindings > numBindingColumns ) {
				ImGui::SetItemTooltip( "There are additional bindings for %s.\nClick here to show all its bindings.", displayName.c_str() );
			} else {
				ImGui::SetItemTooltip( "Show all bindings for %s in a list", displayName.c_str() );
			}

			if ( styleColorsToPop > 0 ) {
				ImGui::PopStyleColor( styleColorsToPop ); // restore button colors
			}

			if ( showAllBindingsMenuRowNum == bindRowNum ) {
				ImGui::SetNextWindowBgAlpha( 1.0f );
				if ( !DrawAllBindingsWindow( newSelState, newOpen, btnMin, btnMax ) ) {
					showAllBindingsMenuRowNum = -1;
					CompactBindings();
				}
			}

			ImGui::PopID();

			if ( newSelState == BESS_NotSelected ) {
				selectedBinding = BIND_NONE;
			}
			return newSelState;
		}
		return BESS_NotSelected;
	}

	void Bind( int keyNum ) {
		if ( keyNum >= 0 ) {
			idKeyInput::SetBinding( keyNum, command );
		}
	}

	void Unbind( int keyNum ) {
		if ( keyNum >= 0 ) {
			idKeyInput::SetBinding( keyNum, "" );
		}
	}

	BindingEntrySelectionState HandleClearPopup( const char* popupName, bool newOpen )
	{
		BindingEntrySelectionState ret = BESS_WantClear;
		const int selectedBinding = this->selectedBinding;

		if ( ImGui::BeginPopupModal( popupName, NULL, ImGuiWindowFlags_AlwaysAutoResize ) )
		{
			if ( selectedBinding == BIND_ALL ) {
				ImGui::Text( "Clear all keybindings for %s ?", displayName.c_str() );
			} else {
				ImGui::Text( "Unbind key '%s' from command %s ?",
							 bindings[selectedBinding].keyName.c_str(), displayName.c_str() );
			}

			ImGui::NewLine();
			ImGui::Text( "Press Enter (or %s) to confirm, or\nEscape (or %s) to cancel.",
						 GetGamepadBindNowButtonName(), GetGamepadCancelButtonNames() );
			ImGui::NewLine();

			// center the Ok and Cancel buttons
			float dialogButtonWidth = CalcDialogButtonWidth();
			float spaceBetweenButtons = ImGui::GetFontSize();
			float buttonOffset = (ImGui::GetWindowWidth() - 2.0f*dialogButtonWidth - spaceBetweenButtons) * 0.5f;
			ImGui::SetCursorPosX( buttonOffset );

			bool confirmedByKey = false;
			if ( !newOpen && !ImGui::IsAnyItemFocused() ) {
				// if no item is focused (=> not using keyboard or gamepad navigation to select
				//  [Ok] or [Cancel] button), check if Enter has been pressed to confirm deletion
				// (otherwise, enter can be used to chose the selected button)
				// also, don't do this when just opened, because then enter might still
				// be pressed from selecting the Unbind button in the AllBindingsWindow
				confirmedByKey = IsConfirmKeyPressed();
			}
			if ( ImGui::Button( "Ok", ImVec2(dialogButtonWidth, 0) ) || confirmedByKey ) {
				if ( selectedBinding == BIND_ALL ) {
					for ( BoundKey& bk : bindings ) {
						Unbind( bk.keyNum );
					}
					bindings.SetNum( 0, false );
					// don't select all columns after they have been cleared,
					// instead only select the first, good point to add a new binding
					this->selectedBinding = 0;
				} else {
					Unbind( bindings[selectedBinding].keyNum );
					if ( selectedBinding == imgui_numBindingColumns.GetInteger() - 1 ) {
						// when removing the binding of the last column visible
						// in the big binding table, remove that entry so
						// the next one not visible there can take its place
						RemoveBindingEntry( selectedBinding );
					} else {
						bindings[selectedBinding].Clear();
					}
				}

				ImGui::CloseCurrentPopup();
				ret = BESS_Selected;
			}
			ImGui::SetItemDefaultFocus();

			ImGui::SameLine( 0.0f, spaceBetweenButtons );
			if ( ImGui::Button( "Cancel", ImVec2(dialogButtonWidth, 0) ) || IsCancelKeyPressed() ) {
				ImGui::CloseCurrentPopup();
				ret = BESS_Selected;
			}

			ImGui::EndPopup();
		}

		return ret;
	}


	void AddKeyBinding( int keyNum )
	{
		assert( selectedBinding != -1 );
		Bind( keyNum );

		const int numBindingColumns = imgui_numBindingColumns.GetInteger();

		int numBindings = bindings.Num();
		if ( selectedBinding == BIND_ALL || selectedBinding == BIND_APPEND ) {
			for ( int i=0; i < numBindings; ++i ) {
				// if there's an empty column, use that
				if ( bindings[i].keyNum == -1 ) {
					bindings[i].Set( keyNum );
					// select the column this was inserted into
					selectedBinding = i;

					return;
				}
			}
			if ( numBindings < numBindingColumns || selectedBinding == BIND_APPEND ) {
				// just append an entry to bindings
				bindings.Append( BoundKey(keyNum) );
				selectedBinding = numBindings;
			} else {
				// insert in last column of table so it's visible
				// (but don't remove any elements from bindings!)
				bindings.Insert( BoundKey(keyNum), numBindingColumns-1 );
				selectedBinding = numBindingColumns-1;
			}
		} else {
			int selectedBinding = this->selectedBinding;
			assert( selectedBinding >= 0 );
			if ( selectedBinding < numBindings ) {
				Unbind( bindings[selectedBinding].keyNum );
				bindings[selectedBinding].Set( keyNum );
			} else  {
				if ( selectedBinding > numBindings ) {
					// apparently a column with other unset columns before it was selected
					// => add enough empty columns
					bindings.SetNum( selectedBinding, false );
				}
				bindings.Append( BoundKey(keyNum) );
			}
		}
	}

	void RemoveKeyBinding( int keyNum )
	{
		int delPos = -1;
		int numBindings = bindings.Num();
		for ( int i = 0; i < numBindings; ++i ) {
			if ( bindings[i].keyNum == keyNum ) {
				delPos = i;
				break;
			}
		}
		if ( delPos != -1 ) {
			Unbind( keyNum );
			RemoveBindingEntry( delPos );
		}
	}


	BindingEntrySelectionState HandleBindPopup( const char* popupName, bool newOpen )
	{
		BindingEntrySelectionState ret = BESS_WantBind;
		const int selectedBinding = this->selectedBinding;
		assert(selectedBinding == BIND_ALL || selectedBinding == BIND_APPEND || selectedBinding >= 0);

		ImGuiIO& io = ImGui::GetIO();

		if ( newOpen ) {
			D3::ImGuiHooks::SetKeyBindMode( true );

			// disable keyboard and gamepad input while the bind popup is open
			// (the mouse can still be used to click the Cancel button, and Escape
			//  and Gamepad Start will be handled specially as well to allow canceling)
			io.ConfigFlags &= ~(ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard);
		}

		if ( ImGui::BeginPopupModal( popupName, NULL, ImGuiWindowFlags_AlwaysAutoResize ) )
		{
			if ( selectedBinding < 0 || selectedBinding >= bindings.Num()
				|| bindings[selectedBinding].keyNum == -1 ) {
				// add a binding
				ImGui::Text( "Press a key or button to bind to %s", displayName.c_str() );
			} else {
				// overwrite a binding
				ImGui::Text( "Press a key or button to replace '%s' binding to %s",
							  bindings[selectedBinding].keyName.c_str(), displayName.c_str() );
			}

			ImGui::NewLine();
			ImGui::TextUnformatted( "To bind a mouse button, click it in the following field" );

			const float windowWidth = ImGui::GetWindowWidth();
			ImVec2 clickFieldSize( windowWidth * 0.8f, ImGui::GetTextLineHeightWithSpacing() * 4.0f );
			ImGui::SetCursorPosX( windowWidth * 0.1f );

			ImGui::Button( "###clickField", clickFieldSize );
			bool clickFieldHovered = ImGui::IsItemHovered();

			ImGui::NewLine();
			ImGui::Text( "... or press Escape (or %s) to cancel.", GetGamepadStartName() );

			ImGui::NewLine();
			// center the Cancel button
			float dialogButtonWidth = CalcDialogButtonWidth();
			float buttonOffset = (windowWidth - dialogButtonWidth) * 0.5f;
			ImGui::SetCursorPosX( buttonOffset );

			// Note: gamepad Start also generates K_ESCAPE in DUDE
			if ( ImGui::Button( "Cancel", ImVec2(dialogButtonWidth, 0) ) || idKeyInput::IsDown( K_ESCAPE ) ) {
				ImGui::CloseCurrentPopup();
				ret = BESS_Selected;
				io.ConfigFlags |= (ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard);
				D3::ImGuiHooks::SetKeyBindMode( false );
			} else if ( !newOpen ) {
				// find out if any key is pressed and bind that (except for Esc which can't be
				// bound and is already handled though IsCancelKeyPressed() above)
				// (but don't run this when the popup has just been opened, because then
				//  the key that opened this, likely Enter, is still registered as pressed)

				int pressedKey = -1;

				for ( int k = 1; k < K_LAST_KEY; ++k ) {
					if ( k == K_ESCAPE || k == K_JOY_BTN_START || k == K_CONSOLE )
						continue; // unbindable keys
					if ( !clickFieldHovered && k >= K_MOUSE1 && k <= K_MOUSE3 )
						continue; // mouse buttons must be clicked within the field to bind them

					if ( idKeyInput::IsDown( k ) ) {
						pressedKey = k;
						break;
					}
				}

				if ( pressedKey != -1 ) {
					// idKeyInput::IsDown() has a special case to return true for
					// K_CTRL also when K_RIGHT_CTRL is pressed, same for K_(RIGHT_)SHIFT
					// (but not the other way around). add extra check for that, because
					// when binding keys the distinction is important.
					if ( pressedKey == K_CTRL && idKeyInput::IsDown( K_RIGHT_CTRL ) ) {
						pressedKey = K_RIGHT_CTRL;
					} else if ( pressedKey == K_SHIFT && idKeyInput::IsDown( K_RIGHT_SHIFT ) ) {
						pressedKey = K_RIGHT_SHIFT;
					}

					D3::ImGuiHooks::SetKeyBindMode( false );

					const char* oldBinding = idKeyInput::GetBinding( pressedKey );
					if ( oldBinding[0] == '\0' ) {
						// that key isn't bound yet, hooray!
						AddKeyBinding( pressedKey );
						ret = BESS_Selected;
					} else {
						// Doom3 says: already bound!
						BindingEntry* oldBE = FindBindingEntryForKey( pressedKey );
						if ( oldBE == this ) {
							// that key is already bound to this command, show warning, otherwise do nothing
							const char* keyName = GetKeyName( pressedKey );
							idStr warning = idStr::Format( "Key '%s' is already bound to this command (%s)!",
									keyName, displayName.c_str() );
							D3::ImGuiHooks::ShowWarningOverlay( warning );
							ret = BESS_Selected;
							// TODO: select column with that specific binding?
						} else {
							// that key is already bound to some other command, show confirmation popup
							rebindKeyNum = pressedKey;
							rebindOtherEntry = oldBE; // NULL for commands this menu doesn't know!

							ret = BESS_WantRebind;
						}
					}

					ImGui::CloseCurrentPopup();
					io.ConfigFlags |= (ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard);
				}
			}
			ImGui::EndPopup();
		}

		return ret;
	}

	BindingEntrySelectionState HandleRebindPopup( const char* popupName, bool newOpen )
	{
		BindingEntrySelectionState ret = BESS_WantRebind;

		if ( ImGui::BeginPopupModal( popupName, NULL, ImGuiWindowFlags_AlwaysAutoResize ) )
		{
			const char* keyName = GetKeyName( rebindKeyNum );

			if ( rebindOtherEntry != nullptr ) {
				ImGui::Text( "Key '%s' is already bound to command %s !\nBind to %s instead?",
				             keyName, rebindOtherEntry->displayName.c_str(), displayName.c_str() );
			} else {
				const char* commandName = idKeyInput::GetBinding( rebindKeyNum );
				ImGui::Text( "Key '%s' is already bound to command '%s'\n (not handled by this menu)!\nBind to %s instead?",
				             keyName, commandName, displayName.c_str() );
			}

			ImGui::NewLine();
			ImGui::Text( "Press Enter (or %s) to confirm,\nor Escape (or %s) to cancel.",
						 GetGamepadBindNowButtonName(), GetGamepadCancelButtonNames() );
			ImGui::NewLine();

			// center the Ok and Cancel buttons
			float dialogButtonWidth = CalcDialogButtonWidth();
			float spaceBetweenButtons = ImGui::GetFontSize();
			float buttonOffset = (ImGui::GetWindowWidth() - 2.0f*dialogButtonWidth - spaceBetweenButtons) * 0.5f;
			ImGui::SetCursorPosX( buttonOffset );

			bool confirmedByKey = false;
			if ( !newOpen && !ImGui::IsAnyItemFocused() ) {
				// if no item is focused (=> not using keyboard or gamepad navigation to select
				//  [Ok] or [Cancel] button), check if Enter has been pressed to confirm deletion
				// (otherwise, enter can be used to chose the selected button)
				// but don't do this when just opened, because then enter might still
				// be pressed from trying to bind Enter in the BindPopup
				confirmedByKey = IsConfirmKeyPressed();
			}

			if ( ImGui::Button( "Ok", ImVec2(dialogButtonWidth, 0) ) || confirmedByKey ) {
				if ( rebindOtherEntry != nullptr ) {
					rebindOtherEntry->RemoveKeyBinding( rebindKeyNum );
				}
				// Note: AddKeyBinding() eventually calls idKeyInput::SetBinding()
				//   which implicitly unbinds the old binding when it sets the new one,
				//   so for the rebindOtherEntry == nullptr case there's nothing else to do
				AddKeyBinding( rebindKeyNum );

				rebindOtherEntry = nullptr;
				rebindKeyNum = -1;

				ImGui::CloseCurrentPopup();
				ret = BESS_Selected;
			}
			ImGui::SetItemDefaultFocus();

			ImGui::SameLine( 0.0f, spaceBetweenButtons );
			if ( ImGui::Button( "Cancel", ImVec2(dialogButtonWidth, 0) ) || IsCancelKeyPressed() ) {
				rebindOtherEntry = nullptr;
				rebindKeyNum = -1;

				ImGui::CloseCurrentPopup();
				ret = BESS_Selected;
			}

			ImGui::EndPopup();
		}

		return ret;
	}

	void HandlePopup( BindingEntrySelectionState& selectionState )
	{
		assert(selectedBinding != BIND_NONE);
		const char* popupName = nullptr;

		if ( selectionState == BESS_WantClear ) {
			if ( bindings.Num() == 0 || selectedBinding >= bindings.Num()
				|| ( selectedBinding < 0 && selectedBinding != BIND_ALL )
				|| ( selectedBinding >= 0 && bindings[selectedBinding].keyNum == -1 ) ) {
				// there are no bindings at all for this command, or at least not in the selected column
				// => don't show popup, but keep the cell selected
				selectionState = BESS_Selected;
				return;
			}
			popupName = (selectedBinding == BIND_ALL) ? "Unbind keys" : "Unbind key";
		} else if ( selectionState == BESS_WantBind ) {
			popupName = "Bind key";
		} else {
			assert( selectionState == BESS_WantRebind );
			popupName = "Confirm rebinding key";
		}

		static bool popupOpened = false;
		bool newOpen = false;
		if ( !popupOpened ) {
			ImGui::OpenPopup( popupName );
			popupOpened = true;
			newOpen = true;
		}
		ImVec2 center = ImGui::GetMainViewport()->GetCenter();
		ImGui::SetNextWindowPos( center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f) );

		// with the default rounding the modal popup edges don't look rounded at all
		ImGui::PushStyleVar( ImGuiStyleVar_WindowRounding, 4.0f );

		BindingEntrySelectionState newSelState = BESS_Selected;
		if ( selectionState == BESS_WantClear ) {
			newSelState = HandleClearPopup( popupName, newOpen );
		} else if ( selectionState == BESS_WantBind ) {
			newSelState = HandleBindPopup( popupName, newOpen );
		} else {
			newSelState = HandleRebindPopup( popupName, newOpen );
		}

		ImGui::PopStyleVar(); // ImGuiStyleVar_WindowRounding

		if ( newSelState != selectionState ) {
			popupOpened = false;
			selectionState = newSelState;
		}
	}

};

const idDict* GetEntityDefDict( const char* name )
{
	const idDecl* decl = declManager->FindType( DECL_ENTITYDEF, name, false );
	const idDeclEntityDef* entDef = static_cast<const idDeclEntityDef*>( decl );
	return (entDef != nullptr) ? &entDef->dict : nullptr;
}

static idList<BindingEntry> bindingEntries;
static int firstObscureEntryIndex = 0;
static bool bindingsMenuAlreadyOpen = false;

// return NULL if not currently bound to anything
static BindingEntry* FindBindingEntryForKey( int keyNum )
{
	for ( BindingEntry& be : bindingEntries ) {
		for ( const BoundKey& bk : be.bindings ) {
			if ( bk.keyNum == keyNum ) {
				return &be;
			}
		}
	}
	return nullptr;
}

static void InitBindingEntries()
{
	bindingsMenuAlreadyOpen = false;

	bindingEntries.Clear();

	const BindingEntryTemplate betsMoveLookAttack[] = {
		{ "_forward",       "Forward"    , "#str_02100" },
		{ "_back",          "Backpedal"  , "#str_02101" },
		{ "_moveLeft",      "Move Left"  , "#str_02102" },
		{ "_moveRight",     "Move Right" , "#str_02103" },
		{ "_moveUp",        "Jump"       , "#str_02104" },
		{ "_moveDown",      "Crouch"     , "#str_02105" },
		{ "_left",          "Turn Left"  , "#str_02106" },
		{ "_right",         "Turn Right" , "#str_02107" },

		{ "_speed",         "Sprint"     , "#str_02109" },

		{ "_strafe",        "Strafe"     , "#str_02108" },

		{ "_lookUp",        "Look Up"    , "#str_02116" },
		{ "_lookDown",      "Look Down"  , "#str_02117" },

		{ "_impulse18",     "Center View", "#str_02119" },

		{ nullptr,          "Attack"     , "#str_02112" },

		{ "_attack",        "Attack"     , "#str_02112" },
		{ "_impulse13",     "Reload"     , "#str_02115" },
		{ "_impulse15",     "Prev. Weapon" , "#str_02113" },
		{ "_impulse14",     "Next Weapon"  , "#str_02114" },
		{ "_zoom",          "Zoom View"    , "#str_02120" },
		{ "clientDropWeapon", "Drop Weapon", "#str_04071" },

		// also the heading for weapons, but the weapons entries are generated below..
		{ nullptr,          "Weapons"    , "#str_01416" },
	};

	const BindingEntryTemplate betsOther[] = {
		{ nullptr,          "Other"          , "#str_04064" }, // TODO: or "#str_02406"	"Misc"

		{ "_impulse19",     "PDA / Score"    , "#str_04066" },
		{ "dudeSettings", "DUDE settings menu", nullptr },
		{ "savegame quick", "Quick Save"     , "#str_04067" },
		{ "loadgame quick", "Quick Load"     , "#str_04068" },
		{ "screenshot",     "Screenshot"     , "#str_04069" },
		{ "clientMessageMode",   "Chat"      , "#str_02068" },
		{ "clientMessageMode 1", "Team Chat" , "#str_02122" },
		{ "_impulse20",     "Toggle Team"    , "#str_04070" },
		{ "_impulse22",     "Spectate"       , "#str_02125" },
		{ "_impulse17",     "Ready"          , "#str_02126" },
		{ "_impulse28",     "Vote Yes"       , "#str_02127" },
		{ "_impulse29",     "Vote No"        , "#str_02128" },
		{ "_impulse40",     "Use Vehicle"    , nullptr },
	};

	int numReserve = IM_ARRAYSIZE(betsMoveLookAttack) + IM_ARRAYSIZE(betsOther);
	numReserve += 16; // up to 14 weapons + weaponheading + moveLookHeading
	numReserve += 43; // the remaining "obscure" impulses
	if(bindingEntries.NumAllocated() < numReserve) {
		bindingEntries.Resize( numReserve );
	}

	idStr moveLookHeading = GetLocalizedString( "#str_02404", "Move" );
	moveLookHeading += " / ";
	moveLookHeading += GetLocalizedString( "#str_02403", "Look" );

	bindingEntries.Append( BindingEntry( moveLookHeading ) );

	for ( const BindingEntryTemplate& bet : betsMoveLookAttack ) {
		bindingEntries.Append( BindingEntry( bet ) );
	}

	// player.def defines, in player_base, used by player_doommarine and player_doommarine_mp (and player_doommarine_ctf),
	// "def_weapon0"  "weapon_fists", "def_weapon1"  "weapon_pistol" etc
	// => get all those definitions (up to MAX_WEAPONS=16) from Player, and then
	//    get the entities for the corresponding keys ("weapon_fists" etc),
	//    which should have an entry like "inv_name"  "Pistol" (could also be #str_00100207 though!)

	// hardcorps uses: idCVar pm_character("pm_character", "0", CVAR_GAME | CVAR_BOOL, "Change Player character. 1 = Scarlet. 0 = Doom Marine");
	// but I guess (hope) they use the same weapons..
	const idDict* playerDict = GetEntityDefDict( "player_doommarine" );
	const idDict* playerDictMP = GetEntityDefDict( "player_doommarine_mp" );
	bool impulse27used = false;
	// DUDE: a title without Doom 3's player def (Quake 4) gets no weapon entries here
	for ( int i = 0; playerDict != nullptr && i <= 13; ++i ) {
		int weapNum = i;
		int impulseNum = i;
		if (i == 13) {
			// Hack: D3XP uses def_weapon18 for (MP-only) weapon_chainsaw
			//  and the corresponding impulse is _impulse27
			// (otherwise def_weaponX corresponds to _impulseX)
			weapNum = 18;
			impulseNum = 27;
		}

		idStr defWeapName = idStr::Format( "def_weapon%d", weapNum );

		const char* weapName = playerDict->GetString( defWeapName, nullptr );
		if ( (weapName == nullptr || weapName[0] == '\0') && playerDictMP != nullptr ) {
			weapName = playerDictMP->GetString( defWeapName, nullptr );
		}

		// TODO: could also handle weapontoggles, in playerDict(MP):
		// "weapontoggle1"		"2,1" // _impulse1 toggles between def_weapon2 and def_weapon1
		// "weapontoggle4"		"5,4" // _impulse4 toggles between def_weapon5 and def_weapon4

		// note: weapon_PDA is skipped, because the generic open PDA action is _impulse19
		if ( weapName != nullptr && weapName[0] != '\0'
			 && idStr::Icmp( weapName, "weapon_pda" ) != 0 ) {
			const idDict* weapDict = GetEntityDefDict( weapName );
			if ( weapDict != nullptr ) {
				const char* displayName = weapDict->GetString( "inv_name", nullptr );
				if ( displayName == nullptr ) {
					displayName = weapName;
				} else if ( idStr::Cmpn( displayName, STRTABLE_ID, STRTABLE_ID_LENGTH ) == 0 ) {
					displayName = GetLocalizedString( displayName, weapName );
				}
				bindingEntries.Append( BindingEntry( idStr::Format("_impulse%d", impulseNum), displayName ) );
				if ( impulseNum == 27 )
					impulse27used = true;
			}
		}
	}

	for ( const BindingEntryTemplate& bet : betsOther ) {
		bindingEntries.Append( BindingEntry( bet ) );
	}

	firstObscureEntryIndex = bindingEntries.Num();

	bindingEntries.Append( BindingEntry( "_impulse16", "_impulse16" ) );
	bindingEntries.Append( BindingEntry( "_impulse21", "_impulse21" ) );
	// _impulse22 is "spectate", handled in "Other" section
	bindingEntries.Append( BindingEntry( "_impulse23", "_impulse23" ) );
	bindingEntries.Append( BindingEntry( "_impulse24", "_impulse24" ) );
	bindingEntries.Append( BindingEntry( "_impulse25", "_impulse25",
			"In RoE's Capture The Flag with si_midnight = 2, this appears to toggle some kind of light" ) );
	bindingEntries.Append( BindingEntry( "_impulse26", "_impulse26" ) );
	if ( !impulse27used ) {
		bindingEntries.Append( BindingEntry( "_impulse27", "_impulse27" ) );
	}
	for ( int i=28; i <= 63; ++i ) {
		if ( i == 40 ) // _impulse40 is "use vehicle", handled above in "Other" section
			continue;

		idStr impName = idStr::Format( "_impulse%d", i );
		bindingEntries.Append( BindingEntry( impName, impName ) );
	}
}

// this initialization should be done every time the bindings tab is opened,
// in case the bindings have been changed in the mean time (through console or classic menu)
static void UpdateKeyBindingsInEntries() {

	for ( BindingEntry& be : bindingEntries ) {
		be.bindings.SetNum( 0, false );
	}

	for ( int k = 1; k < K_LAST_KEY; ++k ) {
		if ( k == K_ESCAPE || k == K_JOY_BTN_START || k == K_CONSOLE ) {
			continue; // unbindable keys
		}

		const char* binding = idKeyInput::GetBinding( k );
		if ( binding[0] != '\0' ) {
			for ( BindingEntry& be : bindingEntries ) {
				if ( be.command.Icmp( binding ) == 0 ) {
					be.bindings.Append( BoundKey( k ) );
					break;
				}
			}
		}
	}
}


// DUDE: reset the gamepad bindings to the default Xbox-style layout that ships in
// base/gamepad.cfg (Doom 3) or base/gamepad-d3xp.cfg (Resurrection of Evil, the Lost
// Mission and mods built on d3xp - their weapon slots differ). The cfg is parsed here
// instead of exec'd so the change is synchronous and the bindings table updates at once;
// only JOY_* keys are touched, keyboard/mouse bindings stay as they are.
static bool IsD3XPBasedGame()
{
	const char* game = cvarSystem->GetCVarString( "fs_game" );
	const char* gameBase = cvarSystem->GetCVarString( "fs_game_base" );
	return idStr::Icmp( game, "d3xp" ) == 0 || idStr::Icmp( game, "d3le" ) == 0
		   || idStr::Icmp( gameBase, "d3xp" ) == 0;
}

static const char* DefaultGamepadCfgName()
{
	if ( Com_BuiltInGamepadBindings() != NULL ) {
		return "Prey's built-in layout";
	}
	return IsD3XPBasedGame() ? "gamepad-d3xp.cfg" : "gamepad.cfg";
}

// returns the number of bindings applied, or -1 if the cfg couldn't be read
static int ApplyDefaultGamepadBindings()
{
	const char* cfgName = DefaultGamepadCfgName();
	char* buf = NULL;
	const char* builtIn = Com_BuiltInGamepadBindings();
	int len = builtIn != NULL ? idStr::Length( builtIn ) : fileSystem->ReadFile( cfgName, (void**)&buf, NULL );
	if ( builtIn == NULL && ( len <= 0 || buf == NULL ) ) {
		return -1;
	}
	const char* text = builtIn != NULL ? builtIn : buf;

	// clean slate, so old custom bindings don't linger on buttons the defaults leave free
	for ( int k = K_FIRST_JOY; k <= K_LAST_JOY; ++k ) {
		if ( k != K_JOY_BTN_START ) {
			idKeyInput::SetBinding( k, "" );
		}
	}

	int numBound = 0;
	idLexer lex( text, len, cfgName, LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
	idToken tok, key, cmd;
	while ( lex.ReadToken( &tok ) ) {
		if ( tok.Icmp( "bind" ) == 0 && lex.ReadTokenOnLine( &key ) && lex.ReadTokenOnLine( &cmd ) ) {
			int keyNum = idKeyInput::StringToKeyNum( key.c_str() );
			if ( keyNum >= K_FIRST_JOY && keyNum <= K_LAST_JOY && keyNum != K_JOY_BTN_START ) {
				idKeyInput::SetBinding( keyNum, cmd.c_str() );
				++numBound;
			}
		}
		lex.SkipRestOfLine();
	}
	if ( buf != NULL ) {
		fileSystem->FreeFile( buf );
	}
	return numBound;
}

static void DrawResetGamepadBindings()
{
	static int lastResult = -2; // -2: not applied yet this session
	static idStr lastCfg;
	static bool justOpened = false;
	const char* popupTitle = "Reset Gamepad Bindings###resetGamepadBinds";

	if ( ImGui::Button( "Reset Gamepad Bindings to Xbox-style Defaults" ) ) {
		ImGui::OpenPopup( popupTitle );
		justOpened = true;
	}
	{
		// names of the face buttons as the current pad calls them (A/X/Back on xbox)
		idStr btnSouth = Sys_GetLocalizedJoyKeyName( K_JOY_BTN_SOUTH );
		idStr btnWest = Sys_GetLocalizedJoyKeyName( K_JOY_BTN_WEST );
		idStr btnBack = Sys_GetLocalizedJoyKeyName( K_JOY_BTN_BACK );
		if ( Com_BuiltInGamepadBindings() != NULL ) {
			idStr btnEast = Sys_GetLocalizedJoyKeyName( K_JOY_BTN_EAST );
			idStr btnNorth = Sys_GetLocalizedJoyKeyName( K_JOY_BTN_NORTH );
			AddTooltip( idStr::Format( "Replaces all gamepad bindings with Prey's built-in layout:\n"
									   "Left Stick: Move (click: Walk/Run)    Right Stick: Look (click: Centre View)\n"
									   "%s: Jump    %s: Crouch    %s: Lighter    %s: Spirit Walk\n"
									   "Shoulders and D-Pad Left/Right: Previous/Next Weapon (zoom while zoomed)    D-Pad Up: Crawler Grenade\n"
									   "Left Trigger: Alt Fire (rifle zoom)    Right Trigger: Fire",
									   btnSouth.c_str(), btnEast.c_str(), btnWest.c_str(), btnNorth.c_str() ).c_str() );
		} else
		AddTooltip( idStr::Format( "Replaces all gamepad bindings with the default layout from %s:\n"
								   "Left Stick: Move (click: Run)    Right Stick: Look (click: Crouch)\n"
								   "%s: Jump    %s: Reload    %s: PDA\n"
								   "Left/Right Shoulder: Previous/Next Weapon    D-Pad: Weapon shortcuts\n"
								   "Left Trigger: Flashlight    Right Trigger: Attack",
								   DefaultGamepadCfgName(), btnSouth.c_str(), btnWest.c_str(), btnBack.c_str() ).c_str() );
	}

	if ( ImGui::BeginPopupModal( popupTitle, NULL, ImGuiWindowFlags_AlwaysAutoResize ) )
	{
		ImGui::Text( "Replace ALL current gamepad bindings with the defaults from %s ?", DefaultGamepadCfgName() );
		ImGui::NewLine();
		ImGui::Text( "Press Enter (or %s) to confirm, or\nEscape (or %s) to cancel.",
					 GetGamepadBindNowButtonName(), GetGamepadCancelButtonNames() );
		ImGui::NewLine();

		// center the Ok and Cancel buttons
		float dialogButtonWidth = CalcDialogButtonWidth();
		float spaceBetweenButtons = ImGui::GetFontSize();
		float buttonOffset = (ImGui::GetWindowWidth() - 2.0f*dialogButtonWidth - spaceBetweenButtons) * 0.5f;
		ImGui::SetCursorPosX( buttonOffset );

		// not on the frame the popup opened: the button press that opened it would confirm at once
		bool confirmedByKey = !justOpened && !ImGui::IsAnyItemFocused() && IsConfirmKeyPressed();
		justOpened = false;
		if ( ImGui::Button( "Ok", ImVec2(dialogButtonWidth, 0) ) || confirmedByKey ) {
			lastCfg = DefaultGamepadCfgName();
			lastResult = ApplyDefaultGamepadBindings();
			UpdateKeyBindingsInEntries();
			ImGui::CloseCurrentPopup();
		}
		ImGui::SetItemDefaultFocus();
		ImGui::SameLine( 0.0f, spaceBetweenButtons );
		if ( ImGui::Button( "Cancel", ImVec2(dialogButtonWidth, 0) ) || IsCancelKeyPressed() ) {
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	if ( lastResult == -1 ) {
		ImGui::SameLine();
		ImGui::TextColored( ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Couldn't read %s!", lastCfg.c_str() );
	} else if ( lastResult >= 0 ) {
		ImGui::SameLine();
		ImGui::TextDisabled( "Applied %d bindings from %s", lastResult, lastCfg.c_str() );
	}
}

static void DrawBindingsMenu()
{
	if ( !bindingsMenuAlreadyOpen ) { // TODO: could go into some init function
		UpdateKeyBindingsInEntries();
		bindingsMenuAlreadyOpen = true;
	}

	ImGui::Spacing();

	int numBindingColumns = imgui_numBindingColumns.GetInteger();

	{
		// the InputInt will look kinda like this:
		// [10] [-] [+] Number of Binding columns...
		// the [-] and [+] buttons have size GetFrameHeight()^2
		// calculate the width it needs (without the "Number of ..." text)
		// for the text input field not too look too big
		const ImGuiStyle& st = ImGui::GetStyle();
		float w = ImGui::CalcTextSize("10").x;
		w += 2.0f * (ImGui::GetFrameHeight() + st.FramePadding.x + st.ItemInnerSpacing.x);
		ImGui::SetNextItemWidth(w);

		if ( ImGui::InputInt( "Number of Binding columns to show", &numBindingColumns ) ) {
			imgui_numBindingColumns.SetInteger( numBindingColumns );
		}

		numBindingColumns = idMath::ClampInt( 1, 10, numBindingColumns );

		// calculate the background color for the first column of the key binding tables
		// (it contains the command, while the other columns contain the keys bound to that command)
		displayNameBGColor = ImGui::GetColorU32( ImGuiCol_TableHeaderBg, 0.5f );


		DrawResetGamepadBindings();

		if ( ImGui::TreeNode("Usage Help") ) {
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);

			ImGui::TextWrapped( "Double click a keybinding entry below to bind a (different) key, or select it by clicking it once or navigating to it with cursor keys or gamepad and pressing Enter (or %s) to (re)bind it.",
			                    GetGamepadBindNowButtonName() );
			ImGui::TextWrapped( "Remove a key binding (unbind) by selecting it and pressing Backspace or Delete (or %s).",
			                    GetGamepadUnbindButtonName() );
			ImGui::TextWrapped( "If you select the first column (with the command name), you can unbind all keybindings for that command, or add another keybinding for it without overwriting an existing one." );
			ImGui::TextWrapped( "You can unselect the currently selected binding by clicking it again or by pressing Escape (or %s).",
			                    GetGamepadCancelButtonNames() );
			ImGui::TextWrapped( "The [++] button on the right opens (or closes) a window that shows all keys bound to the corresponding command (even if it's more than the number of binding columns) and has buttons to configure them. It's red when there actually are more key bound than can be shown in the columns of this window." );

			ImGui::PopStyleColor(); // ImGuiCol_Text
			ImGui::TreePop();
		} else {
			AddTooltip( "Click to show help text" );
		}
	}

	static int selectedRow = -1;
	static BindingEntrySelectionState selectionState = BESS_NotSelected;

	// make the key column entries in the bindings table center-aligned instead of left-aligned
	ImGui::PushStyleVar( ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.0f) );

	ImU32 borderCol = ImGui::GetColorU32( ImGuiCol_TableBorderLight, 0.5f );
	ImGui::PushStyleColor( ImGuiCol_TableBorderLight, borderCol );

	ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV;

	// inTable: are we currently adding elements to a table of bindings?
	//  (we're not when adding a heading from bindingEntries: existing tables are ended
	//   before a heading and a new table is started afterwards)
	bool inTable = false;
	// did the last ImGui::BeginTable() call return true (or is it not currently visible)?
	// (init to true so the first heading before any bindings is shown)
	bool lastBeginTable = true;
	int tableNum = 1;

	const ImVec2 defFramePadding = ImGui::GetStyle().FramePadding;
	const float commandColumnWidth = ImGui::CalcTextSize( "DUDE settings menu" ).x + defFramePadding.x * 2.0f;
	const float overflowColumnWidth = ImGui::CalcTextSize( "++" ).x + defFramePadding.x * 2.0f;

	// this handles the "regular" binding entries, i.e. everything but the "obscure" impulses list
	for ( int i=0, n=firstObscureEntryIndex; i < n; ++i ) {
		BindingEntry& be = bindingEntries[i];
		bool isHeading = be.IsHeading();
		if ( !isHeading && !inTable ) {
			// there is no WIP table (that has been started but not ended yet)
			// and the current element is a regular bind entry that's supposed
			// to go in a table, so start a new one
			inTable = true;
			char tableID[10];
			D3_snprintfC99( tableID, sizeof(tableID), "bindTab%d", tableNum++ );
			lastBeginTable = ImGui::BeginTable( tableID, numBindingColumns + 2, tableFlags );
			if ( lastBeginTable ) {
				ImGui::TableSetupScrollFreeze(1, 0);
				ImGui::TableSetupColumn( "Command", ImGuiTableColumnFlags_WidthFixed, commandColumnWidth );
				for ( int j=0; j < numBindingColumns; ++j ) {
					char colName[16];
					D3_snprintfC99(colName, sizeof(colName), "binding%d", j);
					ImGui::TableSetupColumn( colName );
				}

				ImGui::TableSetupColumn( "ShowAll", ImGuiTableColumnFlags_WidthFixed, overflowColumnWidth );
			}
		} else if ( isHeading && inTable ) {
			// we've been adding elements to a table (unless lastBeginTable = false) that hasn't
			// been closed with EndTable() yet, but now we're at a heading so the table is done
			if ( lastBeginTable ) {
				ImGui::EndTable();
			}
			inTable = false;
		}

		if ( lastBeginTable ) { // if ImGui::BeginTable() returned false, don't draw its elements
			BindingEntrySelectionState bess = (selectedRow == i) ? selectionState : BESS_NotSelected;
			bess = be.Draw( i, bess );
			if ( bess != BESS_NotSelected ) {
				selectedRow = i;
				selectionState = bess;
			} else if ( selectedRow == i ) {
				// this row was selected, but be.Draw() returned BESS_NotSelected, so unselect it
				selectedRow = -1;
			}
		}
	}
	if ( inTable && lastBeginTable ) {
		// end the last binding table, if any
		ImGui::EndTable();
	}

	const int numBindingEntries = bindingEntries.Num();
	// now the obscure impulses, unless they're hidden
	bool showObscImp = ImGui::CollapsingHeader( "Obscure Impulses" );
	AddDescrTooltip( "_impulseXY commands that are usually unused, but might be used by some mods, e.g. for additional weapons" );
	if (showObscImp) {
		if ( ImGui::BeginTable( "bindTabObsc", numBindingColumns + 2, tableFlags ) ) {
			ImGui::TableSetupScrollFreeze(1, 0);
			ImGui::TableSetupColumn( "Command", ImGuiTableColumnFlags_WidthFixed, commandColumnWidth );
			for ( int j=0; j < numBindingColumns; ++j ) {
				char colName[16];
				D3_snprintfC99(colName, sizeof(colName), "binding%d", j);
				ImGui::TableSetupColumn( colName );
			}

			ImGui::TableSetupColumn( "ShowAll", ImGuiTableColumnFlags_WidthFixed, overflowColumnWidth );

			for ( int i=firstObscureEntryIndex; i < numBindingEntries; ++i ) {
				BindingEntry& be = bindingEntries[i];
				BindingEntrySelectionState bess = (selectedRow == i) ? selectionState : BESS_NotSelected;
				bess = be.Draw( i, bess );
				if ( bess != BESS_NotSelected ) {
					selectedRow = i;
					selectionState = bess;
				} else if ( selectedRow == i ) {
					// this row was selected, but be.Draw() returned BESS_NotSelected, so unselect it
					selectedRow = -1;
				}
			}

			ImGui::EndTable();
		}
	}

	if ( ImGui::IsWindowFocused() && IsCancelKeyPressed() ) {
		// pressing Escape unfocuses whatever entry is focused
		selectedRow = -1;
		// FIXME: the following looks dangerous, but for some reason ImGui doesn't
		//        seem to have a function to unfocus o_O
		ImGui::GetCurrentContext()->NavId = 0;
	}

	ImGui::PopStyleColor(); // ImGuiCol_TableBorderLight
	ImGui::PopStyleVar(); // ImGuiStyleVar_SelectableTextAlign

	// WantBind or WantClear or WantRebind => show a popup
	if ( selectionState > BESS_Selected ) {
		assert(selectedRow >= 0 && selectedRow < numBindingEntries);
		bindingEntries[selectedRow].HandlePopup( selectionState );
	}
}



/****************************
 *                          *
 * Other (CVar-based) Menus *
 *                          *
 ****************************/

static void AddCVarOptionTooltips( const idCVar& cvar, const char* desc = nullptr )
{
	AddTooltip( cvar.GetName() );
	AddDescrTooltip( desc ? desc : cvar.GetDescription() );
}

// DUDE: cvar-bound widget helpers. The hand-drawn tuning groups repeated the same
// read / widget / write-on-change / tooltip boilerplate ~180 times; these collapse it to one
// call each. Behaviour is byte-for-byte the longhand: the widget writes the cvar only when it
// reports a change (ImGui's return value), and the tooltip is the same AddTooltip. Reset buttons
// stay as their own lines next to the call (see idCVar::Reset / ResetNamedCvar). Sliders that
// need a value clamp, non-default flags, or discrete stops keep their longhand form.
// DUDE: every cvar control in the hand-drawn groups goes through SettingsRow, which
//  - applies the Debugging tab's search filter (a non-matching row is not drawn; the group's
//    heading is emitted lazily, before its first matching row, so only groups with hits show),
//  - records the row's cvar for the group's Restore defaults button (Debugging tab only), and
//  - remembers its verdict, so the row's trailing reset button (RowResetButton) follows it.
// Labels never carry the cvar name: CvarTip opens every tooltip with it instead.
struct settingsRows_t {
	bool			debugTab = false;		// drawing the Debugging tab: groups get a Restore defaults button
	bool			filtering = false;		// the Debugging search box has text
	ImGuiTextFilter	filter;
	const char *	groupLabel = nullptr;	// the open group (filter mode: heading not yet emitted)
	bool			groupEmitted = false;
	bool			groupMatches = false;	// the search matches the group's own name: all its rows show
	bool			groupFlat = false;		// this group was opened in filter mode (flat, no header)
	bool			rowShown = true;		// the last row's verdict
	bool			collect = false;		// recording the open group's cvars for its Restore defaults button
	const idCVar *	groupMaster = nullptr;	// never reset by Defaults (that is the user's on/off)
	idStrList		groupCvars;
	int				groupMatchCount = 0;	// rows shown under the current search (all groups, this frame)
};
static settingsRows_t s_rows;

// a cvar the menu only knows by name (file-static in a backend, or defined in another module). A backend
// that is not built has none: the stand-in keeps the control drawable and harmless.
static idCVar dude_menuMissingCvar( "dude_menuMissingCvar", "0", CVAR_SYSTEM | CVAR_INTEGER | CVAR_NOCHEAT,
	"settings-menu stand-in for a cvar this build does not have" );
static idCVar &NamedCvar( const char *name )
{
	idCVar *c = cvarSystem->Find( name );
	return c != nullptr ? *c : dude_menuMissingCvar;
}

static void SettingsEmitGroupHeading()
{
	if ( s_rows.filtering && s_rows.groupLabel != nullptr && !s_rows.groupEmitted ) {
		const char *hash = strstr( s_rows.groupLabel, "##" );
		idStr name( s_rows.groupLabel, 0, hash ? (int)( hash - s_rows.groupLabel ) : (int)strlen( s_rows.groupLabel ) );
		ImGui::SeparatorText( name.c_str() );
		s_rows.groupEmitted = true;
	}
}

static bool SettingsFilterPass( const char *text )
{
	if ( text == nullptr || text[0] == '\0' ) {
		return false;
	}
	const char *hash = strstr( text, "##" );
	return s_rows.filter.PassFilter( text, hash );
}

// one cvar row: false = skip drawing it (it does not match the search)
static bool SettingsRow( const char *label, const char *cvarName )
{
	if ( s_rows.collect && cvarName != nullptr && cvarName[0] != '\0'
	     && ( s_rows.groupMaster == nullptr || idStr::Icmp( s_rows.groupMaster->GetName(), cvarName ) != 0 ) ) {
		s_rows.groupCvars.AddUnique( cvarName );
	}
	if ( !s_rows.filtering ) {
		s_rows.rowShown = true;
		return true;
	}
	const bool show = s_rows.groupMatches || SettingsFilterPass( label ) || SettingsFilterPass( cvarName );
	if ( show ) {
		SettingsEmitGroupHeading();
		s_rows.groupMatchCount++;
	}
	s_rows.rowShown = show;
	return show;
}

// the per-knob reset button after a row (SameLine + SmallButton), skipped with its row
static bool RowResetButton( const char *id )
{
	if ( s_rows.filtering && !s_rows.rowShown ) {
		return false;
	}
	ImGui::SameLine();
	return ImGui::SmallButton( id );
}

// the reset button every cvar slider carries (the helpers below add it; custom sliders call it after their tooltip):
// SameLine + "reset", back to the cvar's code default. Skipped with its row while searching.
static void CvarResetButton( idCVar &cv )
{
	if ( s_rows.filtering && !s_rows.rowShown ) {
		return;
	}
	ImGui::SameLine();
	ImGui::PushID( cv.GetName() );
	if ( ImGui::SmallButton( "reset" ) ) {
		cv.Reset();
	}
	ImGui::PopID();
}

// group sub-heading / explanatory text: hidden while searching (the results are a flat list)
static void SettingsHeading( const char *text )
{
	if ( !s_rows.filtering ) {
		ImGui::SeparatorText( text );
	}
}
static void SettingsNoteDisabled( const char *fmt, ... ) IM_FMTARGS( 1 );
static void SettingsNoteDisabled( const char *fmt, ... )
{
	if ( s_rows.filtering ) { return; }
	va_list args; va_start( args, fmt ); ImGui::TextDisabledV( fmt, args ); va_end( args );
}

// tooltip of a cvar control: the cvar name first (dimmed), then the text (the cvar's own description
// when the caller has none)
static void CvarTipNamed( const char *cvarName, const char *tip )
{
	if ( ImGui::BeginItemTooltip() ) {
		ImGui::PushTextWrapPos( ImGui::GetFontSize() * 35.0f );
		if ( cvarName != nullptr && cvarName[0] != '\0' ) {
			ImGui::TextDisabled( "%s", cvarName );
		}
		if ( tip == nullptr ) {
			const idCVar *c = cvarName ? cvarSystem->Find( cvarName ) : nullptr;
			tip = c ? c->GetDescription() : nullptr;
		}
		if ( tip != nullptr && tip[0] != '\0' ) {
			ImGui::TextUnformatted( tip );
		}
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}
static void CvarTip( const idCVar &cv, const char *tip ) { CvarTipNamed( cv.GetName(), tip ); }

// after a control whose change needs a renderer restart (applied from the Graphics tab's restart bar)
static void RestartMark()
{
	ImGui::SameLine();
	ImGui::TextDisabled( "(restart)" );
	AddTooltip( "Takes effect when you press Apply in the restart bar at the top of the Graphics tab "
		"(restarts the renderer, not the game)." );
}

// each returns the cvar's post-edit value, so a caller that gates a following BeginDisabled /
// conditional on the control can capture it (e.g. `bool on = CvarCheckbox( ... );`).
// tip = nullptr shows the cvar's own description.
static bool CvarCheckbox( const char* label, idCVar& cv, const char* tip = nullptr )
{
	bool b = cv.GetBool();
	if ( !SettingsRow( label, cv.GetName() ) ) { return b; }
	if ( ImGui::Checkbox( label, &b ) ) {
		cv.SetBool( b );
	}
	CvarTip( cv, tip );
	return b;
}

static float CvarSliderF( const char* label, idCVar& cv, float mn, float mx, const char* fmt, const char* tip = nullptr )
{
	float f = cv.GetFloat();
	if ( !SettingsRow( label, cv.GetName() ) ) { return f; }
	if ( ImGui::SliderFloat( label, &f, mn, mx, fmt ) ) {
		cv.SetFloat( f );
	}
	CvarTip( cv, tip );
	CvarResetButton( cv );
	return f;
}

static int CvarSliderI( const char* label, idCVar& cv, int mn, int mx, const char* tip = nullptr )
{
	int i = cv.GetInteger();
	if ( !SettingsRow( label, cv.GetName() ) ) { return i; }
	if ( ImGui::SliderInt( label, &i, mn, mx ) ) {
		cv.SetInteger( i );
	}
	CvarTip( cv, tip );
	CvarResetButton( cv );
	return i;
}

// an integer cvar as a combo of its values 0..n-1 (items: "\0"-separated, ImGui::Combo style)
static int CvarCombo( const char* label, idCVar& cv, const char* items, int numItems, const char* tip = nullptr )
{
	int sel = idMath::ClampInt( 0, numItems - 1, cv.GetInteger() );
	if ( !SettingsRow( label, cv.GetName() ) ) { return sel; }
	if ( ImGui::Combo( label, &sel, items ) ) {
		cv.SetInteger( sel );
	}
	CvarTip( cv, tip );
	return sel;
}

// DUDE: a float cvar presented as a discrete "stops" slider (the resolution-scale controls).
// Snaps the current value to the nearest stop for display, and writes the chosen stop on change.
// `labels` is parallel to `stops` (shown as the slider's value text; NoInput so only the stops pick).
static void CvarStopsSliderF( const char* label, idCVar& cv, const float* stops, const char* const* labels, int numStops, const char* tip = nullptr )
{
	if ( !SettingsRow( label, cv.GetName() ) ) { return; }
	const float cur = cv.GetFloat();
	int idx = 0;
	float best = 1e9f;
	for ( int i = 0; i < numStops; i++ ) {
		const float d = idMath::Fabs( cur - stops[i] );
		if ( d < best ) { best = d; idx = i; }
	}
	if ( ImGui::SliderInt( label, &idx, 0, numStops - 1, labels[idx], ImGuiSliderFlags_NoInput ) ) {
		idx = idx < 0 ? 0 : ( idx >= numStops ? numStops - 1 : idx );
		cv.SetFloat( stops[idx] );
	}
	CvarTip( cv, tip );
	CvarResetButton( cv );
}

enum OptionType {
	OT_NONE,
	OT_HEADING, // not an option, just a heading on the page
	OT_BOOL,
	OT_FLOAT,
	OT_INT,
	OT_CUSTOM,  // using a callback in Draw()
	OT_GROUP,   // a collapsible "burger" group that owns a child array of options
};

// forward decls so CVarOption's inline Init()/Draw() can recurse into groups (the free
// functions and the group-chrome helpers below are defined further down)
struct CVarOption;
static void InitOptions( CVarOption options[], int numOptions );
static void DrawOptions( CVarOption options[], int numOptions );
static bool BeginSettingsGroup( const char* label, idCVar* masterCvar, const char* masterTooltip, bool gateBody );
static void EndSettingsGroup();

struct CVarOption {
	typedef void (*DrawCallback)( idCVar& cvar ); // for OT_CUSTOM

	const char* name = nullptr;
	idCVar* cvar = nullptr;
	const char* label = nullptr;
	DrawCallback drawCallback = nullptr;
	OptionType type = OT_NONE;
	// TODO: the following two could be a union, together with drawCallback and possibly others!
	float minVal = 0.0f;
	float maxVal = 0.0f;
	// OT_GROUP only: the child options this group owns, plus an optional tooltip for the
	// group's master switch (name holds the master cvar, or is null for a plain category)
	CVarOption* children = nullptr;
	int numChildren = 0;
	const char* tooltip = nullptr;


	CVarOption() = default;

	CVarOption(const char* _name, const char* _label, OptionType _type, float _minVal = 0.0f, float _maxVal = 0.0f)
	: name(_name), label(_label), type(_type), minVal(_minVal), maxVal(_maxVal)
	{}

	CVarOption(const char* _name, DrawCallback drawCB)
	: name(_name), drawCallback(drawCB), type(OT_CUSTOM)
	{}

	CVarOption(const char* headingLabel) : label(headingLabel), type(OT_HEADING)
	{}

	// collapsible "burger" group. _masterCvar (may be null) draws a switch on the header
	// row that turns the whole group on/off; the body greys out while it's off.
	CVarOption(const char* _label, const char* _masterCvar, CVarOption* _children, int _numChildren, const char* _tip = nullptr)
	: name(_masterCvar), label(_label), type(OT_GROUP), children(_children), numChildren(_numChildren), tooltip(_tip)
	{}

	void Init()
	{
		if (name != NULL) {
			cvar = cvarSystem->Find(name);
		}
		if (type == OT_GROUP && children != nullptr) {
			InitOptions(children, numChildren);
		}
	}

	void Draw()
	{
		if (type == OT_GROUP) {
			DrawGroup();
		} else if (type == OT_HEADING) {
			if (label != NULL) {
				ImGui::SeparatorText( label );
			}
		} else if (cvar != nullptr) {
			switch(type) {
				case OT_BOOL:
				{
					bool b = cvar->GetBool();
					bool bOrig = b;
					ImGui::Checkbox( label, &b );
					AddCVarOptionTooltips( *cvar );
					if (b != bOrig) {
						cvar->SetBool(b);
					}
					break;
				}
				case OT_FLOAT:
				{
					float f = cvar->GetFloat();
					float fOrig = f;
					// TODO: make format configurable?
					ImGui::SliderFloat(label, &f, minVal, maxVal, "%.2f", 0);
					AddCVarOptionTooltips( *cvar );
					CvarResetButton( *cvar );
					if(f != fOrig) {
						cvar->SetFloat(f);
					}
					break;
				}
				case OT_INT:
				{
					int i = cvar->GetInteger();
					int iOrig = i;
					ImGui::SliderInt(label, &i, minVal, maxVal);
					AddCVarOptionTooltips( *cvar );
					CvarResetButton( *cvar );
					if (i != iOrig) {
						cvar->SetInteger(i);
					}
					break;
				}
				case OT_CUSTOM:
					if (drawCallback != nullptr) {
						drawCallback(*cvar);
					}
					break;
			}
		}
	}

	// OT_GROUP is drawn separately: it may have no master cvar, so it can't sit inside the
	// `cvar != nullptr` branch above.
	void DrawGroup()
	{
		if ( BeginSettingsGroup( label, cvar, tooltip, true ) ) {
			DrawOptions( children, numChildren );
			EndSettingsGroup();
		}
	}
};

static void InitOptions(CVarOption options[], int numOptions)
{
	for( int i=0; i < numOptions; ++i ) {
		options[i].Init();
	}
}

static void DrawOptions(CVarOption options[], int numOptions)
{
	for( int i=0; i < numOptions; ++i ) {
		options[i].Draw();
	}
}

// ---- Collapsible "burger" settings groups ------------------------------------------
// A framed, collapsible section header. When masterCvar is non-null a checkbox bound to
// it sits at the right edge of the header row - the whole group's on/off switch. With
// gateBody=true the body is greyed out (but stays visible) while the switch is off, so
// the tuning controls remain discoverable. Returns true when the body is open; the caller
// then draws the child widgets and, ONLY if it returned true, calls EndSettingsGroup().
// Groups start expanded and remember their fold state (keyed by label).
static bool BeginSettingsGroup( const char* label, idCVar* masterCvar = nullptr,
                                const char* masterTooltip = nullptr, bool gateBody = true )
{
	ImGui::PushID( label );

	// Debugging search: no header, the body draws flat and only its matching rows show (the group's
	// name is emitted before the first one). A search that names the group shows the whole group.
	if ( s_rows.filtering ) {
		s_rows.groupLabel   = label;
		s_rows.groupEmitted = false;
		s_rows.groupFlat    = true;
		s_rows.groupMaster  = masterCvar;
		s_rows.groupMatches = SettingsFilterPass( label ) || ( masterCvar != nullptr && SettingsFilterPass( masterCvar->GetName() ) );
		if ( masterCvar != nullptr && s_rows.groupMatches ) {
			SettingsEmitGroupHeading();
			bool on = masterCvar->GetBool();
			if ( ImGui::Checkbox( "Enabled##groupmaster", &on ) ) {
				masterCvar->SetBool( on );
			}
			CvarTip( *masterCvar, masterTooltip );
		}
		ImGui::BeginDisabled( gateBody && masterCvar != nullptr && !masterCvar->GetBool() );
		return true;
	}

	if ( masterCvar != nullptr ) {
		ImGui::SetNextItemAllowOverlap();
	}
	const bool open = ImGui::CollapsingHeader( label, ImGuiTreeNodeFlags_AllowOverlap );

	if ( masterCvar != nullptr ) {
		// right-align the master switch on the header row (over the framed header), with a
		// little breathing room from the right edge / scrollbar.
		const ImGuiStyle& st = ImGui::GetStyle();
		ImGui::SameLine();
		ImGui::SetCursorPosX( ImGui::GetWindowWidth() - ImGui::GetFrameHeight()
			- st.FramePadding.x - st.ItemSpacing.x - st.ScrollbarSize );
		bool on = masterCvar->GetBool();
		if ( ImGui::Checkbox( "##groupmaster", &on ) ) {
			masterCvar->SetBool( on );
		}
		// Attach the description straight to the switch (hover it to read). We deliberately
		// do NOT use the "(?)" marker here: the switch sits at the right edge, so a trailing
		// "(?)" drawn after it via SameLine would bleed off-screen.
		CvarTip( *masterCvar, masterTooltip );
	}

	if ( !open ) {
		ImGui::PopID();
		return false;
	}

	s_rows.groupLabel  = label;
	s_rows.groupFlat   = false;
	s_rows.groupMaster = masterCvar;
	s_rows.collect     = s_rows.debugTab;	// the Debugging tab's Restore defaults button resets what the body draws
	s_rows.groupCvars.Clear();
	ImGui::Indent();
	ImGui::BeginDisabled( gateBody && masterCvar != nullptr && !masterCvar->GetBool() );
	return true;
}

static void EndSettingsGroup()
{
	ImGui::EndDisabled();
	if ( s_rows.groupFlat ) {
		s_rows.groupFlat = false;
	} else {
		if ( s_rows.collect && s_rows.groupCvars.Num() > 0 ) {
			// Restore defaults: every cvar this group's body drew, back to its code default. The group's on/off
			// (its header switch) is left alone - that is a choice, not a tuning value.
			ImGui::Spacing();
			if ( ImGui::SmallButton( "Restore defaults" ) ) {
				for ( int i = 0; i < s_rows.groupCvars.Num(); i++ ) {
					ResetNamedCvar( s_rows.groupCvars[i].c_str() );
				}
			}
			if ( ImGui::BeginItemTooltip() ) {
				ImGui::PushTextWrapPos( ImGui::GetFontSize() * 35.0f );
				ImGui::Text( "Restore this group's %d settings to their code defaults (not a preset's values; a "
					"preset-owned setting then reads as a Custom preset). The group's on/off switch is left alone.",
					s_rows.groupCvars.Num() );
				ImGui::PopTextWrapPos();
				ImGui::EndTooltip();
			}
		}
		ImGui::Unindent();
	}
	s_rows.collect = false;
	s_rows.groupLabel = nullptr;
	s_rows.groupMaster = nullptr;
	s_rows.groupMatches = false;
	ImGui::PopID();
	if ( !s_rows.filtering ) {
		ImGui::Spacing();
	}
}

static CVarOption controlOptions[] = {

	CVarOption("Mouse Settings"),
	CVarOption("sensitivity", "Sensitivity", OT_FLOAT, 0.01f, 30.0f),
	CVarOption("m_smooth", "Smoothing Samples", OT_INT, 1, 8),
	CVarOption("in_nograb", "Don't grab Mouse Cursor (for debugging/testing)", OT_BOOL),
	CVarOption("m_invertLook", [](idCVar& cvar) {
			int val = cvar.GetInteger();
			if ( ImGui::Combo( "Invert Mouse Look", &val, "Don't Invert Mouse\0Invert Up/Down\0Invert Left/Right\0Invert Both Directions\0" ) ) {
				cvar.SetInteger( val );
			}
			AddCVarOptionTooltips( cvar, "If you played too many flight sims.." );
		} ),

	CVarOption("Keyboard Settings"),
	CVarOption("in_grabKeyboard", "Grab Keyboard", OT_BOOL),
	CVarOption("in_ignoreConsoleKey", "Don't open console with key between Esc, Tab and 1", OT_BOOL),

	CVarOption("Gamepad Settings"),
	CVarOption("in_useGamepad", "Enable Gamepad Support", OT_BOOL),
	CVarOption("in_gamepadDevice", [](idCVar& cvar) {
			// DUDE: which connected pad feeds the game and this menu (empty = all merged)
			const char* cur = cvar.GetString();
			const int numPads = Sys_GetNumGamepads();
			int sel = -1; // -1 = all
			idStr preview;
			if ( cur[0] == '\0' ) {
				preview = ( numPads > 1 ) ? idStr::Format( "All connected gamepads (%d)", numPads )
										  : idStr( "All connected gamepads" );
			} else {
				for ( int i = 0; i < numPads; ++i ) {
					if ( idStr::Icmp( Sys_GetGamepadGUID( i ), cur ) == 0 || idStr::Icmp( Sys_GetGamepadName( i ), cur ) == 0 ) {
						sel = i;
						break;
					}
				}
				preview = ( sel >= 0 ) ? idStr( Sys_GetGamepadName( sel ) )
									   : idStr::Format( "Not connected: %s (using all)", cur );
			}
			if ( ImGui::BeginCombo( "Gamepad Device", preview.c_str() ) ) {
				if ( ImGui::Selectable( "All connected gamepads", sel == -1 ) ) {
					cvar.SetString( "" );
				}
				for ( int i = 0; i < numPads; ++i ) {
					const char* path = Sys_GetGamepadPath( i );
					idStr label = idStr::Format( "%s%s%s%s###pad%d", Sys_GetGamepadName( i ),
												 path[0] ? " (" : "", path, path[0] ? ")" : "", i );
					if ( ImGui::Selectable( label.c_str(), sel == i ) ) {
						cvar.SetString( Sys_GetGamepadGUID( i ) );
					}
					AddTooltip( idStr::Format( "GUID: %s", Sys_GetGamepadGUID( i ) ).c_str() );
				}
				if ( numPads == 0 ) {
					ImGui::TextDisabled( "(no gamepad connected)" );
				}
				ImGui::EndCombo();
			}
			AddCVarOptionTooltips( cvar, "Which gamepad drives the game and this menu.\n"
										 "Useful when two show up, e.g. a pad's wireless dongle and its USB cable:\n"
										 "pick the one you actually hold. 'All' merges the input of every connected pad." );
		}),
	CVarOption("joy_gamepadLayout", [](idCVar& cvar) {
			int sel = cvar.GetInteger() + 1; // -1 .. 3 => 0 .. 4
			int selOrig = sel;
			// -1: auto (needs SDL 2.0.12 or newer), 0: XBox-style, 1: Nintendo-style, 2: PS4/5-style, 3: PS2/3-style
			const char* items[] = { "Auto-Detect", "XBox Controller-like",
					"Nintendo-style", "Playstation 4/5 Controller-like",
					"Playstation 2/3 Controller-like" };
			ImGui::Combo("Gamepad Layout", &sel, items, IM_ARRAYSIZE(items));
			AddCVarOptionTooltips( cvar, "Button Layout of Gamepad (esp. for the displayed names of the 4 buttons on the right)" );
			if(sel != selOrig) {
				cvar.SetInteger(sel-1);
			}
		}),
	CVarOption("joy_deadZone", "Axis Deadzone", OT_FLOAT, 0.0f, 0.99f),
	CVarOption("joy_triggerThreshold", "Trigger Threshold/Deadzone", OT_FLOAT, 0.0f, 0.99f),
	CVarOption("joy_pitchSpeed", "Pitch speed (for looking up/down)", OT_INT, 60.0f, 600.0f),
	CVarOption("joy_yawSpeed", "Yaw speed (for looking left/right)", OT_INT, 60.0f, 600.0f),
	// TODO: joy_invertLook? (I don't really see the point, one can just bind move stick up to look down)
	CVarOption("joy_gammaLook", "Use logarithmic gamma curve instead of power curve for axes", OT_BOOL),
	CVarOption("joy_powerScale", "If using power curve, this is the exponent", OT_FLOAT, 0.1f, 10.0f), // TODO: what are sensible min/max values?
	// TODO: joy_dampenlook and joy_deltaPerMSLook ? comment in code says they were "bad idea"
};

struct VidMode {
	idStr label;
	int width;
	int height;
	int mode;

	VidMode() : width(0), height(0), mode(0) {}

	VidMode( int w, int h, int m ) : width(w), height(h), mode(m)  {}

	void Init() {
		if ( mode == -1 ) {
			label = "Custom";
		} else {
			label = idStr::Format( "%4d x %d", width, height );
		}
	}
};

// NOTE: the former Video Options tab (resolution, window mode, VSync, brightness/gamma,
// anisotropic filtering, textures, GUI/layout, screenshots, OpenGL info, ...) has been folded
// into the Graphics tab. Soft Particles / Depth Buffer Capture live in enhancementOptions[].
// The vanilla "Advanced Options" toggles (r_skipNewAmbient, r_shadows, r_skipSpecular,
// r_skipBump) were removed 2026-08-02 - every supported GPU runs them on; still console-reachable.

// Screenshots section — a plain section at the bottom of the Graphics tab.
static CVarOption screenshotOptions[] = {
	CVarOption( "Screenshots" ),
	CVarOption( "r_screenshotFormat", []( idCVar& cvar ) {
		// "Screenshot format. 0 = TGA (default), 1 = BMP, 2 = PNG, 3 = JPG"
		int curFormat = idMath::ClampInt( 0, 3, cvar.GetInteger() );
		if ( ImGui::Combo( "Screenshot Format", &curFormat, "TGA\0BMP\0PNG\0JPG\0" ) ) {
			cvar.SetInteger( curFormat );
		}
		AddTooltip( "r_screenshotFormat" );
	} ),
	CVarOption( "r_screenshotPngCompression", "Compression level for PNG screenshots", OT_INT, 0, 9 ),
	CVarOption( "r_screenshotJpgQuality", "Quality level for JPG screenshots", OT_INT, 1, 100 ),
	CVarOption( "r_screenshotAsSeen", "Capture the frame as displayed (upscaling included)", OT_BOOL ),
};

// Brightness / Gamma (live), shown in the Display group.
static CVarOption displayColorOptions[] = {
	CVarOption( "r_brightness", "Brightness", OT_FLOAT, 0.5f, 2.0f ),
	CVarOption( "r_gamma", "Gamma", OT_FLOAT, 0.5f, 3.0f ),
	CVarOption( "r_gammaInShader", "Apply gamma and brightness in shaders", OT_BOOL ),
};

// Anisotropic filtering (live) — its own collapsible group in the Graphics tab.
static CVarOption anisoOptions[] = {
	CVarOption( "image_anisotropy", []( idCVar& cvar ) {
		const char* descr = "Max Texture Anisotropy";
		if ( glConfig.maxTextureAnisotropy > 1 )
		{
			int texAni = cvar.GetInteger();
			const char* fmtStr = (texAni > 1) ? "%d" : "No Anisotropic Filtering";
			ImGui::SliderInt( "Level", &texAni, 1,
			                  glConfig.maxTextureAnisotropy, fmtStr,
			                  ImGuiSliderFlags_AlwaysClamp );
			if ( texAni != cvar.GetInteger() ) {
				cvar.SetInteger( texAni );
			}
			CvarResetButton( cvar );
		} else {
			ImGui::BeginDisabled();
			int texAni = 0;
			ImGui::SliderInt( "Level", &texAni, 1, 8, "Not supported" );
			ImGui::EndDisabled();
			descr = "Anisotropic filtering is not supported by this system!";
		}
		AddCVarOptionTooltips( cvar, descr );
	} ),
};

// GUI / layout toggles (live). Drawn as a plain section
// (not a burger) near the bottom of the Graphics tab, just above Screenshots.
static CVarOption guiLayoutOptions[] = {
	CVarOption( "GUI and Layout" ),
	CVarOption( "r_scaleMenusTo43", "4:3 fixes for widescreen mode", OT_BOOL ),
	CVarOption( "gui_hiResFonts", "High-resolution GUI fonts (displays taller than 720p)", OT_BOOL ),
};

// Non-vanilla graphical enhancements. This tab (and everything in it) is only
// shown/active on backends that support it (GL3/Vulkan) - see
// R_BackendSupportsEnhancements(). The legacy ARB2 renderer stays faithful to
// vanilla Doom 3, so none of these effects run there.
// The Graphics tab is organised into collapsible "burger" groups (see OT_GROUP /
// BeginSettingsGroup). Each group owns a child array below; the top-level enhancementOptions[]
// wires them together. Groups with a single clean master toggle (Tessellation, Parallax)
// put that switch on the header row and grey their body out while off; the rest are plain
// collapsible categories. The Antialiasing, Ambient Occlusion, Reflections and Shadows
// sections use custom widgets (discrete-stop sliders, backend notes) and are hand-drawn as
// groups directly in DrawGraphicsMenu().

static CVarOption lightingOptions[] = {
	CVarOption( "r_pbr", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "PBR Materials (GGX)", &enable ) ) {
			cvar.SetBool( enable );
		}
		const char* descr = "Physically based specular (GGX) with energy-conserving diffuse. Replaces the\n"
			"specular shading model below while enabled (those settings are kept, just\n"
			"inactive). Currently uses global roughness defaults; per-material values arrive\n"
			"with the material classifier. Pairs well with HDR (recommended, not required).\n"
			"The strongest deviation from the vanilla look in this tab.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	// PBR sidecars (<diffuse>_orm / _rmao, e.g. the Baked PBR packs): per-pixel roughness / metalness / AO.
	// Off falls back to the PBR table's one value per material, live, for A/B.
	CVarOption( "r_pbrTextureMaps", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "Per-Pixel PBR Textures (ORM)", &enable ) ) {
			cvar.SetBool( enable );
		}
		const char* descr = "Use PBR sidecar textures (<diffuse>_orm / _rmao, such as the optional\n"
			"Baked PBR packs) for per-pixel roughness, metalness and ambient occlusion.\n"
			"Off: every material falls back to the one roughness / metalness value the PBR\n"
			"material table gives it (pbr/pbr_materials.cfg), live, to compare the two.\n"
			"Roughness and metalness need PBR Materials on; the AO channel works either way.\n"
			"Inert without sidecar textures.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	// the three specular-model controls below are superseded by the PBR path, so
	// they grey out while r_pbr is on; their values are preserved untouched so
	// toggling PBR back off restores the exact previous look.
	CVarOption( "r_shading", []( idCVar& cvar ) {
		ImGui::BeginDisabled( r_pbr.GetBool() );
		int sel = idMath::ClampInt( 0, 1, cvar.GetInteger() );
		if ( ImGui::Combo( "Specular Shading Model", &sel, "Vanilla (lookup table)\0Blinn-Phong\0" ) ) {
			cvar.SetInteger( sel );
		}
		const char* descr = "Vanilla reproduces the classic Doom 3 specular highlight exactly.\nBlinn-Phong is an analytic model tuned by Specular Exponent.";
		AddCVarOptionTooltips( cvar, descr );
		ImGui::EndDisabled();
	} ),
	CVarOption( "r_specularScale", []( idCVar& cvar ) {
		ImGui::BeginDisabled( r_pbr.GetBool() );
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Specular Scale", &f, 0.0f, 8.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( f );
		}
		AddCVarOptionTooltips( cvar );
		CvarResetButton( cvar );
		ImGui::EndDisabled();
	} ),
	CVarOption( "r_specularExp", []( idCVar& cvar ) {
		ImGui::BeginDisabled( r_pbr.GetBool() );
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Specular Exponent (Blinn-Phong)", &f, 1.0f, 128.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( f );
		}
		AddCVarOptionTooltips( cvar );
		CvarResetButton( cvar );
		ImGui::EndDisabled();
	} ),
	// light flare/glare deform sprites (the "bloom" around some lights). Vanilla
	// value is 1.0; lower to dampen, 0 to switch them off. Works on all backends
	// but lives here as the deviate-from-vanilla knob.
	// DUDE skin / flesh subsurface scattering (docs/skin-shading.md). A wrapped diffuse on the
	// classifier's skin/flesh materials that warms the lighting terminator so faces and Hell flesh
	// stop reading as plastic under the GGX lobe. Diffuse-only, so it works on every shading model
	// (not just PBR). Only the on/off lives here -- strength and reach are live-tuning knobs and
	// sit in the Debugging tab with the rest of them (DrawDbgGroup_SkinSSS).
	CVarOption( "r_skinShading", []( idCVar& cvar ) {
		// r_skinShading doubles as strength AND enable, so the master checkbox toggles between 0 and
		// the last non-zero strength (remembered so an off/on round-trip restores the amount; falls
		// back to 0.6, the preset value).
		static float lastOn = 0.6f;
		float cur = cvar.GetFloat();
		if ( cur > 0.0f ) {
			lastOn = cur;
		}
		bool on = cur > 0.0f;
		if ( ImGui::Checkbox( "Skin Subsurface Scattering (SSS)", &on ) ) {
			cvar.SetFloat( on ? ( lastOn > 0.0f ? lastOn : 0.6f ) : 0.0f );
		}
		const char* descr = "Faces and Hell flesh scatter light under the skin, so their shading terminator glows\n"
			"a soft red instead of cutting off hard and plastic-looking. Keyed off the material\n"
			"classifier's skin/flesh tags (no per-map setup) and works on every tier, not just PBR.\n"
			"Purely a look; strength and reach are tuned in the Debugging tab.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
};

// "New Light Effects": light effects vanilla Doom 3 never had - added light sources (screens, pickups,
// extra dynamic lights), skin subsurface scattering, and Volumetric Lighting (hand-drawn after these in
// DrawEnhGroup_NewLightEffects) - as opposed to the Lighting group above, which changes how the existing
// lights shade. Each one defaults to the classic look.
static CVarOption newLightOptions[] = {
	CVarOption( "r_emissiveSurfaces", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "Emissive Surfaces Cast Light", &enable ) ) {
			cvar.SetBool( enable );
		}
		const char* descr = "GUI screens, monitors and video panels glow but cast no light in vanilla Doom 3,\n"
			"so they read as decals pasted on an unlit wall. This lets them bleed a small,\n"
			"content-tinted fill light onto nearby geometry. Fine-tuning lives in the Debugging tab.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	// the fill light's brightness, moved here from Debugging > Emissive Surfaces (the finer knobs stay there)
	CVarOption( "r_emissiveLightScale", []( idCVar& cvar ) {
		ImGui::BeginDisabled( !r_emissiveSurfaces.GetBool() );
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Emissive Light Intensity", &f, 0.0f, 4.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( idMath::ClampFloat( 0.0f, 4.0f, f ) );
		}
		AddCVarOptionTooltips( cvar, "Brightness of the fill light a glowing screen casts. 0 = off, 0.50 = default, higher = a strong glow." );
		ImGui::SameLine();
		if ( ImGui::SmallButton( "reset##emscale" ) ) { cvar.Reset(); }
		ImGui::EndDisabled();
	} ),
	CVarOption( "r_itemGlow", []( idCVar& cvar ) {
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Self-lit Items Glow", &f, 0.0f, 1.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( idMath::ClampFloat( 0.0f, 1.0f, f ) );
		}
		CvarResetButton( cvar );
		const char* descr = "Pickups with glowing parts (armor, medkits, ammo lights, powerups) give off a very\n"
			"faint light of their glow's colour, so they're findable in pitch-black rooms.\n"
			"0 = vanilla (no light), 1 = full faint glow. Only noticeable in near-total darkness.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	// g_extraLights is a GAME cvar (defined in base/d3xp/d3le game code); found by name at menu init like
	// g_decals. It gates every def tagged "dude_extra_light" / "dude_extra_explode_light".
	CVarOption( "g_extraLights", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "Extra Dynamic Lights", &enable ) ) {
			cvar.SetBool( enable );
		}
		const char* descr = "Lights the classic game left out: the lost souls' burning skulls, and the in-flight\n"
			"and impact lights id wrote but commented out for the plasma gun, the sentry bot's plasma\n"
			"tracer and the Guardian's fireball (the mancubus fireball borrows the imp's light).\n"
			"Projectile lights apply from the next shot; monster lights from the next level load\n"
			"(a loaded savegame keeps the monsters it was saved with).";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	CVarOption( "r_flareSize", "Light Flare / Glare Size", OT_FLOAT, 0.0f, 2.0f ),
};

// NOTE: the Shadows section is hand-drawn in DrawGraphicsMenu() (a burger group under
// its master toggle, with a fine-grained bias control), not listed here.

// Tessellation: the master switch (r_tessellation) rides the group header, so these
// sub-controls no longer gate themselves - the group greys them out while it is off.
static CVarOption tessellationOptions[] = {
	CVarOption( "r_tessLevel", []( idCVar& cvar ) {
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Tessellation Level", &f, 1.0f, 16.0f, "%.0f", 0 ) ) {
			// whole levels, as shown: the deform-once bake subdivides at an integer level, and the decals the
			// fixed-function passes tessellate on top of it (armor badges) must curve at the same one
			cvar.SetFloat( idMath::Floor( f + 0.5f ) );
		}
		AddCVarOptionTooltips( cvar );
		CvarResetButton( cvar );
	} ),
	CVarOption( "r_tessDisplace", []( idCVar& cvar ) {
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Displacement", &f, -4.0f, 4.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( f );
		}
		CvarResetButton( cvar );
		const char* descr = "Normal-map displacement: push surface detail along the normal by this many world\n"
			"units. Doom 3 has no runtime height maps, so height is approximated from the bump\n"
			"map, positive raises detail, negative carves it in. 0 = pure PN silhouette smoothing.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	CVarOption( "r_tessMaxDist", []( idCVar& cvar ) {
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Tessellation Distance", &f, 0.0f, 2048.0f, "%.0f", 0 ) ) {
			cvar.SetFloat( f );
		}
		CvarResetButton( cvar );
		const char* descr = "View distance (world units) beyond which tessellation rolls back toward flat,\n"
			"an LOD/performance guard. 0 = full tessellation at any distance.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
};

// Parallax: master switch (r_parallax) rides the group header.
static CVarOption parallaxOptions[] = {
	CVarOption( "r_parallaxScale", []( idCVar& cvar ) {
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Parallax Depth", &f, 0.0f, 2.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( idMath::ClampFloat( 0.0f, 4.0f, f ) );
		}
		CvarResetButton( cvar );
		const char* descr = "Strength of the parallax relief. 0 = flat, higher exaggerates the apparent depth.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	CVarOption( "r_parallaxShadow", []( idCVar& cvar ) {
		float f = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Parallax Self-Shadow", &f, 0.0f, 1.0f, "%.2f", 0 ) ) {
			cvar.SetFloat( idMath::ClampFloat( 0.0f, 1.0f, f ) );
		}
		CvarResetButton( cvar );
		const char* descr = "The parallax relief casts soft contact shadows from the light direction, which is\n"
			"what makes the fake depth read as real. 0 = off. Adds a second (half-step) march\n"
			"per lit pixel.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
};

// Post-Processing: a plain collapsible category (no single master toggle).
static CVarOption postProcessOptions[] = {
	CVarOption( "HDR & Tonemap" ),
	// HDR rendering: accumulate the scene into a float (RGBA16F) buffer instead of the
	// 8-bit backbuffer, then resolve back. Removes fog/gradient banding.
	CVarOption( "r_hdr", "HDR Rendering", OT_BOOL ),
	// Tonemap curve: needs the float scene buffer, so it greys out while HDR is off.
	// 0 = faithful (straight resolve, the default); the curves are opt-in cinematic looks.
	CVarOption( "r_hdrTonemap", []( idCVar& cvar ) {
		ImGui::BeginDisabled( !r_hdr.GetBool() );
		int sel = idMath::ClampInt( 0, 5, cvar.GetInteger() );
		if ( ImGui::Combo( "Tonemap", &sel, "Off (faithful)\0Reinhard\0ACES\0AgX\0Khronos PBR Neutral\0DUDE\0" ) ) {
			cvar.SetInteger( sel );
		}
		const char* descr = "Compress the HDR scene's bright highlights into the display range with a filmic\n"
			"curve, instead of hard-clipping them to white. Off reproduces the vanilla resolve\n"
			"exactly; ACES is the game-standard look, AgX and PBR Neutral shift colour the least.\n"
			"DUDE is our signature curve: it leaves blacks and midtones exactly as authored and\n"
			"only rolls off the >1.0 highlights (hue-preserving), so it suits Doom 3's LDR art.\n"
			"Exposure (in the Display group) feeds the curve; it does nothing while Tonemap is Off.";
		AddCVarOptionTooltips( cvar, descr );

		// Exposure and HDR Gamma moved to the Display group (they are the HDR counterparts of
		// Brightness / Gamma and now sit right under them). This block stays tonemap-gated: the DUDE
		// dials, emissive overbright and eye-adaptation below only do anything with a curve on.
		ImGui::BeginDisabled( sel == 0 );

		// DUDE-curve dials (r_hdrTonemap 5 only): the knee sets where highlights start rolling
		// off (blacks/midtones below it stay untouched), the desaturation gives bright cores a
		// white-hot centre instead of a saturated blob. Shown only when DUDE is the active curve.
		if ( sel == 5 ) {
			float knee = cvarSystem->GetCVarFloat( "r_hdrDudeKnee" );
			if ( ImGui::SliderFloat( "DUDE Knee", &knee, 0.05f, 0.95f, "%.2f" ) ) {
				cvarSystem->SetCVarFloat( "r_hdrDudeKnee", knee );
			}
			AddTooltip( "r_hdrDudeKnee: where the DUDE curve begins rolling off highlights. Below it the scene\n"
				"is untouched (faithful blacks + midtones); above it highlights compress toward white.\n"
				"Lower = start sooner and keep more highlight range; higher = touch only the very brightest." );
			CvarResetButton( NamedCvar( "r_hdrDudeKnee" ) );
			float ddesat = cvarSystem->GetCVarFloat( "r_hdrDudeDesat" );
			if ( ImGui::SliderFloat( "DUDE Highlight White-Hot", &ddesat, 0.0f, 4.0f, "%.2f" ) ) {
				cvarSystem->SetCVarFloat( "r_hdrDudeDesat", ddesat );
			}
			AddTooltip( "r_hdrDudeDesat: how strongly bright cores (fireballs, lava, muzzle flash) fade toward\n"
				"white as they compress, so they read as detail instead of a flat saturated blob.\n"
				"0 = pure hue-preserving (the red-blob look); raise it to give hot cores a white centre." );
			CvarResetButton( NamedCvar( "r_hdrDudeDesat" ) );
			float dtint = cvarSystem->GetCVarFloat( "r_hdrDudeTint" );
			if ( ImGui::SliderFloat( "DUDE White-Hot Tint", &dtint, 0.0f, 1.0f, "%.2f" ) ) {
				cvarSystem->SetCVarFloat( "r_hdrDudeTint", dtint );
			}
			AddTooltip( "r_hdrDudeTint: what colour the white-hot centre is. 0 = neutral white, which can make a\n"
				"saturated lava/fire core read pink on its way to white; 1 = keep the highlight's own hue.\n"
				"~0.35 keeps molten cores a warm yellow-white. Raise it if bright colours look washed or pink." );
			CvarResetButton( NamedCvar( "r_hdrDudeTint" ) );
		}

		// Emissive overbright, same tonemap-gated block. Pushes additive self-illum
		// surfaces above 1.0 so the curve rolls them off as real highlights; like
		// exposure it only acts with a curve on, so it greys out when Tonemap is Off.
		float overbright = cvarSystem->GetCVarFloat( "r_hdrOverbright" );
		if ( ImGui::SliderFloat( "Emissive Overbright", &overbright, 1.0f, 8.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrOverbright", overbright );
		}
		AddTooltip( "r_hdrOverbright: multiply additive self-illum surfaces (lamps, screens, fire, glares)\n"
			"so they exceed 1.0 and the tonemap curve treats them as real highlights (and eye-adaptation\n"
			"has bright anchors). 1 = off; ~1.60 default (tuned for DUDE). When active it auto-disables the\n"
			"legacy light-flare/glare haze (r_flareSize). No effect while Tonemap is Off." );
		CvarResetButton( NamedCvar( "r_hdrOverbright" ) );
		float obsat = cvarSystem->GetCVarFloat( "r_hdrOverbrightSat" );
		if ( ImGui::SliderFloat( "Overbright Saturation", &obsat, 1.0f, 3.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrOverbrightSat", obsat );
		}
		AddTooltip( "r_hdrOverbrightSat: pre-saturate coloured emissive (fire, lava) before the tonemap so\n"
			"it doesn't wash to white when overbright pushes it very bright. White lights are unaffected.\n"
			"1 = off. Only acts on overbright additive stages." );
		CvarResetButton( NamedCvar( "r_hdrOverbrightSat" ) );

		// Eye adaptation (Phase B1): auto-exposure driven by the scene's average luminance. The
		// Exposure slider (Display group) becomes the mid-gray target; brighter scenes expose down over time.
		ImGui::SeparatorText( "Exposure & Bloom" );
		bool eye = cvarSystem->GetCVarBool( "r_hdrEyeAdaptation" );
		if ( ImGui::Checkbox( "Eye Adaptation (auto-exposure)", &eye ) ) {
			cvarSystem->SetCVarBool( "r_hdrEyeAdaptation", eye );
		}
		AddTooltip( "r_hdrEyeAdaptation: the scene's average luminance drives the tonemap exposure over\n"
			"time (dark rooms brighten, bright scenes dim). Needs a tonemap curve; opengl3 / Vulkan.\n"
			"Fine-tuning knobs are in the Debug tab -> Eye Adaptation. Off = the static Exposure." );
		ImGui::EndDisabled();

		// Bloom (Phase C): glow bled from bright pixels, added before the tonemap. Needs r_hdr and
		// works with any curve, so it sits outside the tonemap-off greying (but inside r_hdr).
		ImGui::Spacing();
		float bloom = cvarSystem->GetCVarFloat( "r_hdrBloom" );
		if ( ImGui::SliderFloat( "Bloom", &bloom, 0.0f, 2.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrBloom", bloom );
		}
		AddTooltip( "r_hdrBloom: glow bled from bright pixels, added before the tonemap — the punch the\n"
			"curve otherwise rolls off. 0 = off. opengl3 / Vulkan." );
		CvarResetButton( NamedCvar( "r_hdrBloom" ) );
		ImGui::BeginDisabled( bloom <= 0.0f );
		float bthr = cvarSystem->GetCVarFloat( "r_hdrBloomThreshold" );
		if ( ImGui::SliderFloat( "Bloom Threshold", &bthr, 0.0f, 8.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrBloomThreshold", bthr );
		}
		AddTooltip( "r_hdrBloomThreshold: brightness a pixel must exceed to bloom. Lower it to catch\n"
			"fire/lava directly (can replace the emissive overbright); raise to bloom only the\n"
			"brightest highlights." );
		CvarResetButton( NamedCvar( "r_hdrBloomThreshold" ) );
		ImGui::EndDisabled();

		ImGui::EndDisabled();
	} ),
	CVarOption( "Lens & Film" ),
	// Film Grain: its own clearly-labelled block. It used to trail the Eye-Adaptation sliders
	// (which live inside the HDR tonemap group just above) with no heading, so it read as part of
	// Eye Adaptation. Now a switch + intensity + size, bound to r_postFilmGrain / r_postFilmGrainSize.
	CVarOption( "r_postFilmGrain", []( idCVar& cvar ) {
		ImGui::SeparatorText( "Film Grain" );
		static float lastOn = 0.05f;					// remember the on-intensity so the switch can restore it
		if ( cvar.GetFloat() > 0.0f ) { lastOn = cvar.GetFloat(); }
		bool on = cvar.GetFloat() > 0.0f;
		if ( ImGui::Checkbox( "Enable Film Grain##on", &on ) ) {
			cvar.SetFloat( on ? ( lastOn > 0.0f ? lastOn : 0.05f ) : 0.0f );
		}
		AddCVarOptionTooltips( cvar, "Animated filmic grain over the finished image. Off = clean; on adds a\n"
			"subtle sensor-like noise that masks colour banding and gives a filmic texture.\n"
			"The switch remembers your last intensity; setting Intensity to 0 is also off." );
		ImGui::BeginDisabled( cvar.GetFloat() <= 0.0f );
		float inten = cvar.GetFloat();
		if ( ImGui::SliderFloat( "Intensity##grain", &inten, 0.0f, 0.25f, "%.2f" ) ) { cvar.SetFloat( inten ); }
		AddCVarOptionTooltips( cvar );
		CvarResetButton( cvar );
		float gsz = r_postFilmGrainSize.GetFloat();
		if ( ImGui::SliderFloat( "Size (px)##grain", &gsz, 1.0f, 4.0f, "%.2f" ) ) { r_postFilmGrainSize.SetFloat( gsz ); }
		AddCVarOptionTooltips( r_postFilmGrainSize );
		CvarResetButton( r_postFilmGrainSize );
		ImGui::EndDisabled();
	} ),
	CVarOption( "r_postChromaticAberration", "Chromatic Aberration", OT_FLOAT, 0.0f, 0.5f ),
	// Motion blur (docs/motion-blur.md): the on/off toggle only; the shutters, radius and taps are in
	// Debugging -> Post & Temporal -> Motion Blur. Vulkan only - it reads the velocity buffer.
	CVarOption( "r_motionBlur", []( idCVar& cvar ) {
		const bool isVulkan = glConfig.rhiBackend && !glConfig.coreProfile;
		ImGui::BeginDisabled( !isVulkan );
		bool on = cvar.GetBool();
		if ( ImGui::Checkbox( "Motion Blur", &on ) ) {
			cvar.SetBool( on );
		}
		AddCVarOptionTooltips( cvar, "Film-style motion blur: whatever moves on screen streaks along its own motion -\n"
			"turning, strafing, monsters, debris; the sky follows the camera. Your weapon stays\n"
			"sharp. Needs the Vulkan renderer. (Tuning: Debugging -> Post & Temporal -> Motion Blur.)" );
		ImGui::EndDisabled();	// !isVulkan
	} ),
	// Weapon-reload depth of field: the on/off toggle (tuning sliders are in Debug -> Depth of Field).
	CVarOption( "r_dof", "Weapon-Reload Depth of Field", OT_BOOL ),
	// VHS tape: the on/off toggle only; the look knobs live in Debugging -> Post & Temporal -> VHS Tape.
	// Listed before the CRT because it runs before it: the tape is the signal, the CRT shows it.
	CVarOption( "r_postVhs", []( idCVar& cvar ) {
		ImGui::SeparatorText( "VHS Tape" );
		bool on = cvar.GetInteger() > 0;
		if ( ImGui::Checkbox( "VHS Tape", &on ) ) {
			cvar.SetInteger( on ? 1 : 0 );
		}
		AddCVarOptionTooltips( cvar, "The whole frame (scene + HUD) as a worn VHS recording: smeared colour lagging\n"
			"behind objects, soft picture with edge halos, jittery lines, the tear along the bottom,\n"
			"a tracking band that rolls through now and then, snow and dropouts. Runs before the\n"
			"CRT Monitor below, so the two combine like a tape played on an old TV. Fine-tuning\n"
			"lives in Debugging -> Post & Temporal -> VHS Tape.\n"
			"opengl3 / Vulkan; off = the frame is unchanged." );
	} ),
	// CRT monitor emulation: the on/off + mask-type selector only. All the look knobs
	// (scanlines, mask, beam bleed, brightness, curvature, vignette) live in Debugging -> CRT Monitor.
	CVarOption( "r_postCrt", []( idCVar& cvar ) {
		ImGui::SeparatorText( "CRT Monitor" );
		int sel = idMath::ClampInt( 0, 3, cvar.GetInteger() );
		if ( ImGui::Combo( "CRT Monitor##crtmode", &sel,
				"Off\0Aperture Grille (Trinitron / PVM)\0Shadow Mask\0Slot Mask\0" ) ) {
			cvar.SetInteger( sel );
		}
		AddCVarOptionTooltips( cvar, "A 1990s colour-CRT look over the whole frame (scene + HUD): phosphor mask,\n"
			"scanlines and horizontal beam bleed. Pick the mask type, or Off. Pairs well with a\n"
			"low internal resolution. Fine-tuning (scanlines, mask, beam bleed, brightness,\n"
			"curvature, vignette) lives in Debugging -> CRT Monitor.\n"
			"opengl3 / Vulkan; off = the frame is unchanged." );
		CvarResetButton( cvar );
	} ),
};

// Particles: a plain collapsible category (soft particles + depth capture + smoke blend
// each have their own toggle / dependency handling).
static CVarOption particleOptions[] = {
	CVarOption( "r_useSoftParticles", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "Use Soft Particles", &enable ) ) {
			cvar.SetBool( enable );
			if ( enable && r_enableDepthCapture.GetInteger() == 0 ) {
				r_enableDepthCapture.SetInteger(-1);
				D3::ImGuiHooks::ShowWarningOverlay( "Capturing the Depth Buffer was disabled.\nEnabled it because soft particles need it!" );
			}
		}
		const char* descr = "! Can slow down rendering !\nRemoves the hard line where smoke, fire and dust cut into walls and floors: particles\n"
			"look exactly as without this, except that they fade out over the last few units before the\n"
			"surface they meet. Needs r_enableDepthCapture. opengl3/Vulkan only.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	// Quake 4 only (the cvar exists only for that title, else this draws nothing): the same softening
	// for its effects (BSE), off by default; it needs soft particles' depth capture, so enabling it
	// turns them on too
	CVarOption( "bse_softParticles", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "Soften Quake 4 Effects", &enable ) ) {
			cvar.SetBool( enable );
			if ( enable && !r_useSoftParticles.GetBool() ) {
				r_useSoftParticles.SetBool( true );
				if ( r_enableDepthCapture.GetInteger() == 0 ) {
					r_enableDepthCapture.SetInteger( -1 );
				}
				D3::ImGuiHooks::ShowWarningOverlay( "Enabled Soft Particles (and depth capture).\nSoftened effects build on them." );
			}
		}
		const char* descr = "Quake 4's effects (smoke, fire, sparks' glow) soften where they cut into walls and floors,\n"
			"like the soft particles above: drawn as without, except for the last few units before the\n"
			"surface they meet. Not in the original game. Builds on Soft Particles (turned on\n"
			"automatically). opengl3/Vulkan only.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
	CVarOption( "r_enableDepthCapture", []( idCVar& cvar ) {
			int sel = idMath::ClampInt( -1, 1, cvar.GetInteger() ) + 1; // +1 for -1..1 to 0..2
			if ( ImGui::Combo( "Capture Depth Buffer to Texture", &sel, "Auto (enable if needed for Soft Particles)\0Disabled\0Always Enabled\0" ) ) {
				--sel; // back to -1..1 from 0..2
				cvar.SetInteger( sel );
				if ( sel == 0 && r_useSoftParticles.GetBool() ) {
					r_useSoftParticles.SetBool( false );
					D3::ImGuiHooks::ShowWarningOverlay( "You disabled capturing the Depth Buffer.\nDisabling Soft Particles because they need the depth buffer texture." );
				}
			}
			AddCVarOptionTooltips( cvar );
		}),
	// Environment-aware smoke & steam (r_smokeDarkBlend, docs/lit-smoke.md): ONE switch for every smoke improvement -
	// fading into darkness, taking the colour of the light around it (lit smoke) and density (what is seen through it
	// blurs). Builds on soft particles (same captured-scene path), so turning it on turns them on too. The tuning knobs
	// live in Debugging > Raster > Smoke & Steam. Preset-owned (Ultra and up).
	CVarOption( "r_smokeDarkBlend", []( idCVar& cvar ) {
		bool enable = cvar.GetBool();
		if ( ImGui::Checkbox( "Environment-Aware Smoke & Steam", &enable ) ) {
			cvar.SetBool( enable );
			if ( enable && !r_useSoftParticles.GetBool() ) {
				r_useSoftParticles.SetBool( true );
				if ( r_enableDepthCapture.GetInteger() == 0 ) {
					r_enableDepthCapture.SetInteger( -1 );
				}
				D3::ImGuiHooks::ShowWarningOverlay( "Enabled Soft Particles (and depth capture).\nEnvironment-aware smoke builds on them." );
			}
		}
		const char* descr = "Smoke, steam and dust react to the scene around them instead of looking the same everywhere:\n"
			"they fade into dark corners, take the colour and brightness of the light around them (steam under\n"
			"a red alarm light turns red), and thick smoke hides and blurs what is behind it instead of only\n"
			"brightening it. Fire, sparks and glares are left as they are. Off = the stock smoke.\n"
			"Fine-tuning: Debugging > Raster > Smoke & Steam. Builds on Soft Particles (turned on automatically).\n"
			"opengl3/Vulkan only.";
		AddCVarOptionTooltips( cvar, descr );
	} ),
};

// Top-level Enhancements groups. A non-null master cvar (2nd arg) draws the group's
// on/off switch on the header row and greys the body while off; nullptr = a plain
// collapsible category. Init()/DrawOptions() recurse into each group's child array.
static CVarOption enhancementOptions[] = {
	CVarOption( "Lighting", nullptr, lightingOptions, IM_ARRAYSIZE( lightingOptions ) ),
	CVarOption( "New Light Effects", nullptr, newLightOptions, IM_ARRAYSIZE( newLightOptions ) ),
	CVarOption( "Tessellation (only Vulkan)", "r_tessellation", tessellationOptions, IM_ARRAYSIZE( tessellationOptions ),
		"GPU PN-triangle tessellation that rounds the low-poly silhouettes of animated\n"
		"characters (enemies, NPCs). Vulkan only - the OpenGL backend's GL 3.3 context has\n"
		"no tessellation stages, so this does nothing there. Static props are left flat on\n"
		"purpose (PN inflates hard-surface geometry). Off = vanilla.\n"
		"(Fine-tuning: Min Triangle Size lives in the Debugging tab.)" ),
	CVarOption( "Parallax Mapping", "r_parallax", parallaxOptions, IM_ARRAYSIZE( parallaxOptions ),
		"Per-pixel surface relief on world walls, floors and panels: a height field is\n"
		"derived from each material's normal map and marched to fake real depth. Opaque\n"
		"world (BSP) geometry only - props and characters are left to Tessellation, where\n"
		"parallax would deform their curved surfaces. Takes effect on the next map load.\n"
		"Off = vanilla." ),
	CVarOption( "Post-Processing", nullptr, postProcessOptions, IM_ARRAYSIZE( postProcessOptions ) ),
	CVarOption( "Particles", nullptr, particleOptions, IM_ARRAYSIZE( particleOptions ) ),
};

idList<VidMode> vidModes;

static bool initialFullscreen = false;
static bool initialFullscreenDesktop = false;
static int initialMode = 0;
static int initialCustomVidRes[2];
static int initialMSAAmode = 0;
static int initialUsePrecomprTextures = 0;
static int initialUseCompression = 0;
static int initialUseNormalCompr = 0;
static int initialFullscreenDisplay = -1;
static idStr initialFullscreenDisplayName;
static int initialVkDevice = -1;

static void CaptureGraphicsBaseline()
{
	const int curMode = r_mode.GetInteger();
	initialMode = curMode;
	int w, h;
	if ( !R_GetModeInfo( &w, &h, curMode ) ) {
		// invalid mode
		initialMode = (curMode < 0) ? -1 : 4; // safe default (800x600)
		r_mode.SetInteger( initialMode );
	}

	initialCustomVidRes[0] = r_customWidth.GetInteger();
	initialCustomVidRes[1] = r_customHeight.GetInteger();

	initialFullscreen = r_fullscreen.GetBool();
	initialFullscreenDesktop = r_fullscreenDesktop.GetBool();

	initialMSAAmode = r_multiSamples.GetInteger();

	initialUsePrecomprTextures = globalImages->image_usePrecompressedTextures.GetInteger();
	initialUseCompression = globalImages->image_useCompression.GetInteger();
	initialUseNormalCompr = globalImages->image_useNormalCompression.GetInteger();

	initialFullscreenDisplay = r_fullscreenDisplay.GetInteger();
	initialFullscreenDisplayName = r_fullscreenDisplayName.GetString();
	initialVkDevice = NamedCvar( "r_vkDevice" ).GetInteger();
}

static bool GraphicsHasResettableChanges()
{
	const int curMode = r_mode.GetInteger();
	if ( curMode != initialMode )
		return true;
	if ( curMode == -1 && ( initialCustomVidRes[0] != r_customWidth.GetInteger()
	                     || initialCustomVidRes[1] != r_customHeight.GetInteger() ) )
	{
		return true;
	}
	if ( r_fullscreen.GetBool() != initialFullscreen
	     || r_fullscreenDesktop.GetBool() != initialFullscreenDesktop )
	{
		return true;
	}
	if ( initialMSAAmode != r_multiSamples.GetInteger() ) {
		return true;
	}
	if ( initialUsePrecomprTextures != globalImages->image_usePrecompressedTextures.GetInteger() ) {
		return true;
	}
	if( initialUseCompression != globalImages->image_useCompression.GetInteger() ) {
		return true;
	}
	if ( initialUseNormalCompr != globalImages->image_useNormalCompression.GetInteger() ) {
		return true;
	}
	if ( ( initialFullscreenDisplay != r_fullscreenDisplay.GetInteger() || initialFullscreenDisplayName != r_fullscreenDisplayName.GetString() ) || initialVkDevice != NamedCvar( "r_vkDevice" ).GetInteger() ) {
		return true;
	}

	return false;
}

static bool GraphicsHasApplyableChanges()
{
	glimpParms_t curState = GLimp_GetCurState();
	int wantedWidth = 0, wantedHeight = 0;
	R_GetModeInfo( &wantedWidth, &wantedHeight, r_mode.GetInteger() );
	if ( wantedWidth != curState.width || wantedHeight != curState.height ) {
		return true;
	}
	if ( r_fullscreen.GetBool() != curState.fullScreen
	    || (curState.fullScreen && r_fullscreenDesktop.GetBool() != curState.fullScreenDesktop) )
	{
		return true;
	}
	if ( r_multiSamples.GetInteger() != curState.multiSamples ) {
		return true;
	}

	if ( initialUsePrecomprTextures != globalImages->image_usePrecompressedTextures.GetInteger() ) {
		return true;
	}
	// Note: value of image_useNormalCompression is only relevant if image_usePrecompressedTextures is enabled
	if ( initialUsePrecomprTextures
	    && (initialUseNormalCompr != globalImages->image_useNormalCompression.GetInteger()
	       || initialUseCompression != globalImages->image_useCompression.GetInteger()) )
	{
		return true;
	}
	// the monitor and the GPU are picked when the window / device is created
	if ( ( initialFullscreenDisplay != r_fullscreenDisplay.GetInteger() || initialFullscreenDisplayName != r_fullscreenDisplayName.GetString() ) || initialVkDevice != NamedCvar( "r_vkDevice" ).GetInteger() ) {
		return true;
	}

	return false;
}


static void ApplyGraphicsSettings()
{
	// a new display or Vulkan device needs a new window: the full restart (which reloads the textures
	// too). A compression / precompressed-file change only needs the textures re-uploaded with the new
	// cvars: "reloadImages reload" is the pass the full restart runs for them, without tearing the
	// window, context and backend down (DUDE; the quality presets do the same). Resolution, fullscreen
	// and MSAA go through the partial restart, which falls back to a full one on its own when it must.
	const bool newWindow = ( initialFullscreenDisplay != r_fullscreenDisplay.GetInteger() || initialFullscreenDisplayName != r_fullscreenDisplayName.GetString() )
	    || initialVkDevice != NamedCvar( "r_vkDevice" ).GetInteger();
	const bool reloadTextures = initialUsePrecomprTextures != globalImages->image_usePrecompressedTextures.GetInteger()
	    || initialUseNormalCompr != globalImages->image_useNormalCompression.GetInteger()
	    || initialUseCompression != globalImages->image_useCompression.GetInteger();
	if ( newWindow ) {
		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "vid_restart\n" );
		return;
	}
	if ( reloadTextures ) {
		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "reloadImages reload\n" );
	}
	cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "vid_restart partial\n" );
}

static void GraphicsResetChanges()
{
	r_mode.SetInteger( initialMode );
	r_customWidth.SetInteger( initialCustomVidRes[0] );
	r_customHeight.SetInteger( initialCustomVidRes[1] );

	r_fullscreen.SetBool( initialFullscreen );
	r_fullscreenDesktop.SetBool( initialFullscreenDesktop );

	r_multiSamples.SetInteger( initialMSAAmode );
	globalImages->image_usePrecompressedTextures.SetInteger( initialUsePrecomprTextures );
	globalImages->image_useCompression.SetInteger( initialUseCompression );
	globalImages->image_useNormalCompression.SetInteger( initialUseNormalCompr );
	r_fullscreenDisplay.SetInteger( initialFullscreenDisplay );
	r_fullscreenDisplayName.SetString( initialFullscreenDisplayName );
	NamedCvar( "r_vkDevice" ).SetInteger( initialVkDevice );
}

static void InitGraphicsMenu()
{
	InitOptions( screenshotOptions, IM_ARRAYSIZE(screenshotOptions) );
	InitOptions( displayColorOptions, IM_ARRAYSIZE(displayColorOptions) );
	InitOptions( anisoOptions, IM_ARRAYSIZE(anisoOptions) );
	InitOptions( guiLayoutOptions, IM_ARRAYSIZE(guiLayoutOptions) );
	InitOptions( enhancementOptions, IM_ARRAYSIZE(enhancementOptions) );

	vidModes.SetNum(0, false);

	// modes 0-2 are not shown in the menu, probably too small
	for( int m=3; ; ++m ) {
		int w=0, h=0;
		if( ! R_GetModeInfo(&w, &h, m) )
			break;
		// DUDE: only the sizes the display can show (and the one in use), as the classic menu does
		if( ! R_IsVidModeOnDisplay(m) )
			continue;
		vidModes.Append( VidMode(w, h, m) );
	}

	std::sort( vidModes.begin(), vidModes.end(), [](const VidMode& v1, const VidMode& v2) -> bool {
		return v1.width < v2.width || (v1.width == v2.width && v1.height < v2.height);
	} );

	vidModes.Insert( VidMode(0, 0, -1), 0 );

	for ( VidMode& vm : vidModes ) {
		vm.Init();
	}

	CaptureGraphicsBaseline();
}

// Renderer backend selector. Lives at the top of the Graphics tab: it works
// on every backend and is how you switch backends to unlock the enhancement settings below.
static void DrawRendererBackend()
{
	// Renderer backend selection (DUDE). Changing this takes effect when DUDE restarts:
	// vid_restart relaunches the game for a different backend (R_VidRestart_f), since a
	// backend switch inside one process left state behind. "opengl" is the legacy, vanilla-faithful ARB2 path; "opengl3"
	// is the GL 3.3 core backend and "vulkan" is the Vulkan backend — both route through
	// the RHI and enable the Graphics tab (Vulkan additionally unlocks Vulkan-only
	// features like GPU tessellation).
	ImGui::SeparatorText( "Renderer Backend" );
	{
		const char* curAPI = r_graphicsAPI.GetString();
		int backendSel = 0; // 0 = legacy opengl, 1 = opengl3, 2 = vulkan
		if ( idStr::Icmp( curAPI, "opengl3" ) == 0 ) {
			backendSel = 1;
		} else if ( idStr::Icmp( curAPI, "vulkan" ) == 0 || idStr::Icmp( curAPI, "vulkan-rt" ) == 0 ) {
			backendSel = 2;
		}
		const int oldSel = backendSel;

		ImGui::RadioButton( "Legacy (OpenGL / ARB2)", &backendSel, 0 );
		AddTooltip( "Faithful to vanilla Doom 3. Graphical enhancements are disabled." );
		ImGui::SameLine();
		ImGui::RadioButton( "OpenGL 3.3 Core", &backendSel, 1 );
		AddTooltip( "Modern GL 3.3 core backend. Enables the graphical enhancements." );
		ImGui::SameLine();
#ifdef DHEWM3_VULKAN
		ImGui::RadioButton( "Vulkan", &backendSel, 2 );
		AddTooltip( "Vulkan backend. Enables the graphical enhancements plus Vulkan-only features (GPU tessellation)." );
#else
		// this build was compiled without the Vulkan backend
		ImGui::BeginDisabled();
		ImGui::RadioButton( "Vulkan (not built)", &backendSel, 2 );
		ImGui::EndDisabled();
		AddTooltip( "This build was compiled without the Vulkan backend (-DDHEWM3_VULKAN=OFF)." );
#endif

		if ( backendSel != oldSel ) {
			const char* apiName = ( backendSel == 2 ) ? "vulkan"
			                    : ( backendSel == 1 ) ? "opengl3" : "opengl";
			r_graphicsAPI.SetString( apiName );
		}

		// If the selected backend differs from the one actually running, offer to apply
		// it. Running backend from glConfig: rhiBackend is true for GL3+Vulkan, coreProfile
		// is GL3-only (Vulkan keeps rhiBackend true with coreProfile false — RenderSystem.h).
		const int runningSel = !glConfig.rhiBackend ? 0 : ( glConfig.coreProfile ? 1 : 2 );
		if ( backendSel != runningSel ) {
			ImGui::TextColored( ImVec4( 1.0f, 0.8f, 0.2f, 1.0f ),
				"Backend change pending - DUDE restarts to apply it." );
			if ( ImGui::Button( "Apply Backend (restart DUDE)" ) ) {
				cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "vid_restart\n" );
			}
			AddTooltip( "Saves your settings, closes DUDE and starts it again with the selected backend. "
				"Unsaved game progress is lost - save first when you are in a level." );
		}
	}

	// GPU (r_vkDevice): listed only when Vulkan sees two or more devices (a laptop's iGPU + dGPU, a second card)
	if ( glConfig.rhiBackend && !glConfig.coreProfile && r_vkDeviceNames.Num() >= 2 ) {
		idCVar &dev = NamedCvar( "r_vkDevice" );
		const int cur = dev.GetInteger();
		const char *preview = ( cur >= 0 && cur < r_vkDeviceNames.Num() ) ? r_vkDeviceNames[cur].c_str() : "Auto (first discrete GPU)";
		ImGui::SetNextItemWidth( 320.0f );
		if ( ImGui::BeginCombo( "GPU", preview ) ) {
			if ( ImGui::Selectable( "Auto (first discrete GPU)", cur < 0 ) ) {
				dev.SetInteger( -1 );
			}
			for ( int i = 0; i < r_vkDeviceNames.Num(); i++ ) {
				if ( ImGui::Selectable( va( "%d: %s", i, r_vkDeviceNames[i].c_str() ), cur == i ) ) {
					dev.SetInteger( i );
				}
			}
			ImGui::EndCombo();
		}
		CvarTip( dev, "Which GPU Vulkan renders on. Auto picks the first discrete GPU that can draw to the window." );
		RestartMark();
	}

}

// Live GPU / OpenGL info. Shown just below the Renderer
// Backend selector at the top of the Graphics tab.
static void DrawOpenGLInfo()
{
	if ( ImGui::TreeNode("OpenGL Info") ) {
		ImGui::BeginDisabled();
		ImGui::Text( "OpenGL vendor: %s", glConfig.vendor_string );
		ImGui::Text( "OpenGL renderer: %s", glConfig.renderer_string );
		ImGui::Text( "OpenGL version: %s", glConfig.version_string );
		if ( glConfig.glDebugOutputAvailable && glConfig.haveDebugContext ) {
			ImGui::Text( "    using an OpenGL debug context to show warnings from the OpenGL driver" );
		}
		ImGui::EndDisabled();
		ImGui::TreePop();
	} else {
		AddTooltip( "Click to show information about the currently used Graphics Card (GPU)" );
	}
}

// Display / windowing settings for the Graphics tab.
// Order matches the request: Resolution, Window Mode, Frame Rate Cap, Fullscreen Desktop,
// Vertical Sync, Low Latency. Resolution / Window Mode / Fullscreen Desktop need the Apply restart drawn
// by the caller; Frame Rate Cap, Vertical Sync and Low Latency take effect live.
static void DrawDisplaySettings()
{
	// Resolution
	static int selModeIdx = -1; // index within our vidModes array
	static int selMode = -3;    // global mode number (as used in r_mode)
	int curMode = r_mode.GetInteger();
	if ( selMode != curMode ) {
		selMode = curMode;
		int w, h;
		if ( !R_GetModeInfo( &w, &h, curMode ) ) {
			selMode = (curMode < 0) ? -1 : 4; // safe default (800x600)
			r_mode.SetInteger( selMode );
		}
		selModeIdx = 0;
		for ( int i=0, n=vidModes.Num(); i < n; ++i ) {
			if ( vidModes[i].mode == selMode ) { selModeIdx = i; break; }
		}
	}

	// Current resolution info, shown above the dropdown.
	if ( (int)glConfig.winWidth != glConfig.vidWidth ) {
		ImGui::TextDisabled( "Current Resolution: %g x %g (Physical: %d x %d)",
		                     glConfig.winWidth, glConfig.winHeight, glConfig.vidWidth, glConfig.vidHeight );
		AddDescrTooltip( "Apparently your system is using a HighDPI mode, where the logical resolution (used to specify"
		                 " window sizes) is lower than the physical resolution (number of pixels actually rendered)." );
	} else {
		ImGui::TextDisabled( "Current Resolution: %d x %d", glConfig.vidWidth, glConfig.vidHeight );
	}

	const char* resLabel = ( r_fullscreen.GetBool() && r_fullscreenDesktop.GetBool() )
		? "Window Resolution (ignored for Fullscreen Desktop Mode!)###resMode" : "Resolution###resMode";
	if ( ImGui::Combo( resLabel, &selModeIdx, [](void* data, int idx) -> const char* {
				const idList<VidMode>& vms = *static_cast< const idList<VidMode>* >(data);
				return vms[idx].label.c_str();
			}, &vidModes, vidModes.Num() ) )
	{
		selMode = vidModes[selModeIdx].mode;
		r_mode.SetInteger( selMode );
	}
	AddTooltip( "r_mode" );
	RestartMark();
	if ( selMode == -1 ) {
		int vidRes[2] = { r_customWidth.GetInteger(), r_customHeight.GetInteger() };
		if ( ImGui::InputInt2( "Custom Resolution (width x height)", vidRes ) ) {
			vidRes[0] = idMath::ClampInt( 1, 128000, vidRes[0] );
			vidRes[1] = idMath::ClampInt( 1, 128000, vidRes[1] );
			r_customWidth.SetInteger( vidRes[0] );
			r_customHeight.SetInteger( vidRes[1] );
		}
		AddTooltip( "r_customWidth / r_customHeight" );
	}

	// Window Mode
	int fullscreenChoice = r_fullscreen.GetBool();
	if ( ImGui::Combo( "Window Mode", &fullscreenChoice, "Windowed\0Fullscreen\0" ) ) {
		r_fullscreen.SetBool( fullscreenChoice != 0 );
	}
	AddTooltip( "r_fullscreen" );
	RestartMark();

	// Monitor (r_fullscreenDisplay + r_fullscreenDisplayName): which display the window opens on;
	// shown with 2+ displays (or a pinned one)
	{
		idStrList displays, names;
#if SDL_VERSION_ATLEAST(3, 0, 0)
		int numDisplays = 0;
		SDL_DisplayID *ids = SDL_GetDisplays( &numDisplays );
		for ( int i = 0; i < numDisplays && ids != NULL; i++ ) {
			const char *n = SDL_GetDisplayName( ids[i] );
			names.Append( GLimp_DisplayKey( n ) );
			displays.Append( va( "%d: %s", i, n ? n : "display" ) );
		}
		SDL_free( ids );
#else
		const int numDisplays = SDL_GetNumVideoDisplays();
		for ( int i = 0; i < numDisplays; i++ ) {
			const char *n = SDL_GetDisplayName( i );
			names.Append( GLimp_DisplayKey( n ) );
			displays.Append( va( "%d: %s", i, n ? n : "display" ) );
		}
#endif
		const int cur = r_fullscreenDisplay.GetInteger();
		const idStr curName = GLimp_DisplayKey( r_fullscreenDisplayName.GetString() );
		// the picked monitor as the window code finds it (GLimp_PinnedDisplay): by name, since
		// the display order can change; by index for a pick made before the name was stored
		int pinned = -1;
		if ( cur >= 0 ) {
			if ( curName.IsEmpty() || ( cur < names.Num() && names[cur] == curName ) ) {
				pinned = ( cur < names.Num() ) ? cur : -1;
			} else {
				for ( int i = 0; i < names.Num() && pinned < 0; i++ ) {
					if ( names[i] == curName ) {
						pinned = i;
					}
				}
			}
		}
		if ( displays.Num() >= 2 || cur >= 0 ) {
			const char *preview = ( pinned >= 0 ) ? displays[pinned].c_str()
				: ( cur >= 0 ? va( "%s (not connected)", curName.IsEmpty() ? va( "%d", cur ) : curName.c_str() )
				             : "Auto (the display the mouse is on)" );
			if ( ImGui::BeginCombo( "Monitor", preview ) ) {
				if ( ImGui::Selectable( "Auto (the display the mouse is on)", cur < 0 ) ) {
					r_fullscreenDisplay.SetInteger( -1 );
					r_fullscreenDisplayName.SetString( "" );
				}
				for ( int i = 0; i < displays.Num(); i++ ) {
					if ( ImGui::Selectable( displays[i].c_str(), pinned == i ) ) {
						r_fullscreenDisplay.SetInteger( i );
						r_fullscreenDisplayName.SetString( names[i] );
					}
				}
				ImGui::EndCombo();
			}
			CvarTip( r_fullscreenDisplay, nullptr );
			RestartMark();
		}
	}

	// Frame Rate Cap (com_maxFPS). Read live by the frame loop, so it applies immediately.
	int maxFps = com_maxFPS.GetInteger();
	if ( ImGui::SliderInt( "Frame Rate Cap", &maxFps, 0, 360,
	                       maxFps <= 0 ? "Uncapped" : "%d FPS", ImGuiSliderFlags_AlwaysClamp ) ) {
		com_maxFPS.SetInteger( idMath::ClampInt( 0, 1000, maxFps ) );
	}
	AddCVarOptionTooltips( com_maxFPS, "0 = uncapped. Paces frames evenly without relying on VSync. "
	                       "Pair it with VSync disabled — especially on a multi-monitor setup where VSync "
	                       "locks to the wrong refresh rate. Set it to your monitor's refresh, or a clean "
	                       "divisor of it (e.g. 72 on a 144 Hz panel). In VRR mode this is managed for you "
	                       "(paced just below refresh); a lower value here still wins." );
	CvarResetButton( com_maxFPS );

	// render interpolation (docs/render-interpolation.md): only the presets set it before; its tuning is in the
	// Debugging tab (Post & Temporal -> Frame Interpolation)
	CvarCheckbox( "Smooth Motion Above 60 fps", com_interpolate, "Render smoothly above 60 fps: the view, entities and the "
		"weapon are interpolated between the fixed 60 Hz game tics, so a high-refresh display shows every frame as real "
		"motion. Mouse look stays zero-latency. Off = vanilla 60 Hz motion. Does nothing with the frame rate capped at 60." );

	// Fullscreen Desktop
	CvarCheckbox( "Fullscreen Desktop (borderless at desktop resolution)", r_fullscreenDesktop,
		"Borderless window at the desktop resolution instead of a real mode switch; avoids desktop icons being rearranged." );
	RestartMark();

	// Make window resizable — only meaningful in windowed mode, so grey it out in fullscreen.
	ImGui::BeginDisabled( r_fullscreen.GetBool() );
	bool windowResizable = r_windowResizable.GetBool();
	if ( ImGui::Checkbox( "Make DUDE window resizable", &windowResizable ) ) {
		r_windowResizable.SetBool( windowResizable );
	}
	AddCVarOptionTooltips( r_windowResizable );
	ImGui::EndDisabled();

	// Vertical Sync (live; applied immediately via GLimp_SetSwapInterval)
	// Combo indices: 0 Disable, 1 Enable, 2 Adaptive, 3 VRR (variable refresh rate).
	// VRR rides on vsync-on (FIFO) plus the frame limiter pacing just below refresh,
	// so selecting it forces r_swapInterval 1 and flips r_vrr on.
	int curVsync;
	if ( r_vrr.GetBool() ) {
		curVsync = 3;
	} else {
		curVsync = idMath::ClampInt( -1, 1, r_swapInterval.GetInteger() );
		if ( curVsync == -1 ) {
			curVsync = 2;
		}
	}
	if ( ImGui::Combo( "Vertical Sync", &curVsync, "Disable VSync\0Enable VSync\0Adaptive VSync\0VRR (G-SYNC / FreeSync)\0" ) ) {
		const bool wantVrr = ( curVsync == 3 );
		const int interval = wantVrr ? 1 : ( curVsync == 2 ? -1 : curVsync );
		if ( GLimp_SetSwapInterval( interval ) ) {
			r_swapInterval.SetInteger( interval );
			// this was just set with GLimp_SetSwapInterval(), no reason to set it again in R_CheckCvars()
			r_swapInterval.ClearModified();
			r_vrr.SetBool( wantVrr );
		} else {
			D3::ImGuiHooks::ShowWarningOverlay( "Setting VSync (GL SwapInterval) failed, maybe try another mode" );
		}
	} else {
		AddTooltip( "r_swapInterval" );
	}
	AddDescrTooltip( "VRR keeps VSync on and auto-paces the frame rate just below your refresh so it stays "
	                 "inside the G-SYNC / FreeSync / Adaptive-Sync window. Enable VRR in your GPU driver or "
	                 "compositor first. Note: Adaptive VSync isn't supported on all GPUs/drivers." );

	// Low Latency (r_lowLatency, docs/low-latency.md): NVIDIA Reflex (VK_NV_low_latency2) or AMD Anti-Lag
	// (VK_AMD_anti_lag), whichever the GPU's driver has. Live; greyed out unless the Vulkan device has one of them.
	const bool isVulkan = glConfig.rhiBackend && !glConfig.coreProfile;
	rhi::RHI *rhiBackend = isVulkan ? rhi::GetRHI() : NULL;
	const bool lowLatencyOk = rhiBackend != NULL && rhiBackend->LowLatencyAvailable();
	const char *lowLatencyName = lowLatencyOk ? rhiBackend->LowLatencyName() : NULL;
	const bool haveBoost = lowLatencyName != NULL && idStr::Cmp( lowLatencyName, "NVIDIA Reflex" ) == 0;
	ImGui::BeginDisabled( !lowLatencyOk );
	int lowLatency = lowLatencyOk ? idMath::ClampInt( 0, haveBoost ? 2 : 1, r_lowLatency.GetInteger() ) : 0;
	const idStr lowLatencyLabel = va( "Low Latency (%s)###lowLatency", lowLatencyName ? lowLatencyName : "NVIDIA Reflex / AMD Anti-Lag" );
	if ( ImGui::Combo( lowLatencyLabel.c_str(), &lowLatency, haveBoost ? "Off\0On\0On + Boost\0" : "Off\0On\0" ) ) {
		r_lowLatency.SetInteger( lowLatency );
	}
	ImGui::EndDisabled();
	AddTooltip( lowLatencyOk
		? ( haveBoost
			? "Cuts input latency when the GPU is the bottleneck: each frame waits until the GPU is about to be free "
			  "and only then reads your mouse and keyboard, instead of building the frame early and letting it queue "
			  "behind the GPU with stale input. Frame rate stays about the same. Helps most uncapped; with a frame "
			  "cap below what the GPU reaches, frames already start late and the gain is smaller. On + Boost also asks "
			  "the driver to keep the GPU clocks up (more power). The image itself never changes. (r_lowLatency)"
			: "Cuts input latency when the GPU is the bottleneck: each frame waits until the GPU is about to be free "
			  "and only then reads your mouse and keyboard, instead of building the frame early and letting it queue "
			  "behind the GPU with stale input. Frame rate stays about the same. Helps most uncapped; with a frame "
			  "cap below what the GPU reaches, frames already start late and the gain is smaller. The image itself "
			  "never changes. (r_lowLatency)" )
		: isVulkan
			? "Needs NVIDIA Reflex for Vulkan (an NVIDIA driver with VK_NV_low_latency2) or AMD Anti-Lag "
			  "(VK_AMD_anti_lag: AMD's driver, or Mesa RADV 26.3 and newer). (r_lowLatency)"
			: "Vulkan renderer only. (r_lowLatency)" );
	if ( lowLatencyOk ) {
		CvarResetButton( r_lowLatency );
	}
}

// Texture memory/quality trade-offs. Kept rather than
// pinned to max quality because texture-heavy mods / hi-res retexture packs benefit from
// compression to fit VRAM. All of these need a renderer restart (the shared Apply below).
static void DrawTextureOptions()
{
	// anisotropic filtering: live, every backend (was its own one-slider group)
	DrawOptions( anisoOptions, IM_ARRAYSIZE( anisoOptions ) );

	int usePreComprTex = globalImages->image_usePrecompressedTextures.GetInteger();
	if ( ImGui::Combo( "Use precompressed (.dds) textures", &usePreComprTex,
	                   "No, only uncompressed\0Yes, no matter which format\0Only if high quality (BPCT/BC7)\0" ) )
	{
		globalImages->image_usePrecompressedTextures.SetInteger(usePreComprTex);
		// by default I guess people also want compressed normal maps when using this
		// (retexturing packs that only ship BC7 DDS files, otherwise lowres TGA normalmaps are used)
		if ( usePreComprTex ) {
			cvarSystem->SetCVarInteger( "image_useNormalCompression", 2 );
		}
	}
	const char* descr = "Off by default: DUDE uses the uncompressed textures. Use precompressed (.dds) textures: faster loading, less VRAM,\n"
			"worse image quality (DXT banding). May also be used by highres retexturing packs that ship only BC7-compressed .dds files\n"
			"(there image quality is not noticeably impaired). Applying a quality preset turns this off again.";
	AddCVarOptionTooltips( globalImages->image_usePrecompressedTextures, descr );
	RestartMark();

	int useCompression = globalImages->image_useCompression.GetInteger();
	if ( ImGui::Combo( "Compress uncompressed textures on load", &useCompression,
	                   "Leave uncompressed (best quality)\0Compress with S3TC (aka DXT aka BC1-3)\0Compress with BPCT (BC7)\0" ) )
	{
		globalImages->image_useCompression.SetInteger(useCompression);
	}
	descr = "Off by default. When loading non-precompressed textures, compress them so they use less VRAM (low-VRAM cards).\n"
			"Uncompressed has best quality. BC7 has better quality than S3TC, but may increase loading times.\n"
			"Applying a quality preset turns this off again.";
	AddCVarOptionTooltips( globalImages->image_useCompression, descr );
	RestartMark();

	ImGui::BeginDisabled( !usePreComprTex && !useCompression );
	bool useNormalCompr = globalImages->image_useNormalCompression.GetBool();
	if ( ImGui::Checkbox( "Use compressed normalmaps", &useNormalCompr ) ) {
		// image_useNormalCompression 1 is not supported by modern GPUs
		globalImages->image_useNormalCompression.SetInteger(useNormalCompr ? 2 : 0);
	}
	if ( usePreComprTex ) {
		const char* descr = "Also use precompressed textures for normalmaps or compress them on load.\n"
		                    "Uncompressed often has better quality, but uses more VRAM.\n"
		                    "When using highres retexturing packs, you should definitely enable this.";
		AddCVarOptionTooltips( globalImages->image_useNormalCompression, descr );
	} else {
		AddTooltip( "Can only be used if (pre)compressed textures are enabled!" );
	}
	RestartMark();
	ImGui::EndDisabled();
}

// ---------------------------------------------------------------------------
// Enhancement quality presets (DUDE Phase 3.5)
//
// One-click tiers that set the whole GL3 enhancement suite as a group instead of
// dialling every slider by hand. This is distinct from the old vanilla image-quality
// preset (com_machineSpec, no longer user-selectable - pinned to Ultra): it only
// touches the non-vanilla enhancement cvars (SSAO, shadow maps, emissive fill,
// soft particles, post-FX).
//
// Anchor: "High" reproduces the shipped tuned defaults (calibrated on a
// GTX-1070-class card, ~12 ms/frame in a busy scene). Tiers below scale the cost
// down for weaker GL 3.3 hardware; tiers above push modern GPUs. "Potato" is the
// faithful floor - every enhancement off, which is both the cheapest and an exact
// vanilla look - so a source-accurate frame is always one click away.
//
// Presets move the *performance* levers only (on/off, resolution, sample counts,
// budgets). The artistic-calibration cvars the user tuned (SSAO intensity/floor,
// emissive reach/tint, shadow biases) are left untouched so every tier shares one
// look, just at different cost. The one exception is SSAO radius, which is
// tier-scaled (32 world units at Medium up to 128 at Nightmare) — the
// occlusion reach is treated as a cost/scope lever, not a fixed look.
enum {
	PRESET_POTATO = 0,
	PRESET_LOW,
	PRESET_MEDIUM,
	PRESET_HIGH,
	PRESET_ULTRA,
	PRESET_NIGHTMARE,
	PRESET_COUNT
};

// Ray tracing is an ORTHOGONAL axis to the raster quality tier above, not the top rung of it.
// Every raster tier (Potato..Nightmare) runs on any GL3.3 card with RTX off; on a Vulkan +
// ray-query GPU the player can switch RTX on, which layers a tier-scaled RT feature set on top
// via rtAugment[] below (High = RT shadows, Ultra = + RTAO, Nightmare = the full ex-"Ultra
// Nightmare" RT set). "Nightmare + RTX On" carries the whole RT feature set the old
// PRESET_ULTRA_NIGHTMARE had, and the status line still shows that name; the two purely-raster
// knobs that tier used to also bump (anisotropy 4->6, SSAO res 0.8->1.0) now stay at Nightmare's
// values, since RTX is orthogonal and must not change the raster look. PATHTRACED is reserved
// for H7 ("Path Tracing", dude_rtx 2; docs/rtx-restir-di.md).
enum RtMode {
	RTX_OFF = 0,
	RTX_ON,				// hybrid: RT augments the chosen raster tier
	RTX_PATHTRACED,		// "Path Tracing" (dude_rtx 2): the tier's RT augment + ReSTIR DI lighting the scene (docs/rtx-restir-di.md)
	RTX_COUNT
};

struct EnhancementPreset {
	const char* name;
	// master toggles
	bool  softParticles;
	bool  smokeDarkBlend;
	bool  emissiveSurfaces;
	bool  ssao;
	bool  shadowMapping;
	// SSAO cost levers
	float ssaoResScale;
	int   ssaoSlices;
	int   ssaoSteps;
	bool  ssaoNormalBuffer;
	bool  ssaoBentNormal;
	// shadow-map cost levers
	int   shadowMapSize;      // 2D / spot-projected map
	int   shadowMapPointSize; // point-light cube, per face
	int   shadowMapCubePcf;
	int   shadowMapPointLimit;
	// misc
	int   emissiveLightLimit;
	float filmGrain;
	float chromaticAberration;
	float reflectionScale;    // 1.0 vanilla / 0.7 dampened for the brighter enhanced scene
	int   shading;            // r_shading: 0 vanilla LUT (Potato only) / 1 Blinn-Phong (enhanced tiers).
	                          // Dormant (still applied, just not read) on the tiers whose pbr flag
	                          // below supersedes the specular model (High and up).
	float specularScale;      // r_specularScale: scales the specular contribution (applies to all models)
	float specularExp;        // r_specularExp: Blinn-Phong/Phong exponent (ignored by the vanilla LUT)
	// shadow-map size scaling (logically part of the shadow levers above; kept here
	// so the table's positional initializers stay append-only). Inert on Potato/Low,
	// which use stencil shadows, but carried for determinism.
	bool  shadowMapSizeScale;       // r_shadowMapSizeScale: scale each light's res with its radius
	float shadowMapSizeScaleRadius; // r_shadowMapSizeScaleRadius: pivot radius that gets the base res.
	                                // A HIGHER pivot pushes more lights down a resolution tier (cheaper,
	                                // slightly softer). Ultra/Nightmare use 480 (vs 380 on Medium/High) on
	                                // purpose, NOT a typo: the trim only bites on their 2048 base, while the
	                                // lower tiers' small bases (512/1200) already floor big lights at 1/2x
	                                // regardless of the pivot, so raising it there would be a no-op.
	// baked ambient-occlusion maps (r_occlusionMaps). Appended (see note above) to keep the
	// table's positional initializers stable. On for every tier except Potato; inert on stock
	// assets and on the legacy backend, so it only shows where baked maps exist (chars, props).
	bool  occlusionMaps;            // r_occlusionMaps
	// rendering-pipeline tiers (appended, see note above): HDR scene buffer from Medium
	// up, PBR materials from High up, screen-space reflections from Ultra up. SSR marches
	// at reduced resolution (docs/ssr.md — the material weighting stays full-res): 1/2 on
	// Ultra, 2/3 on Nightmare. ssrResScale carried as 1.0 on the lower tiers so a
	// hand-enabled SSR there runs at the (full-res) default.
	bool  hdr;                      // r_hdr
	bool  pbr;                      // r_pbr
	bool  ssr;                      // r_ssr
	float ssrResScale;              // r_ssrResScale
	// filmic grain cell size (appended, see note above). Carried as the 1.5
	// default on every tier — inert on Potato, whose grain intensity is 0.
	float filmGrainSize;            // r_postFilmGrainSize
	// post-resolve antialiasing (appended, see note above): SMAA on every tier
	// above Potato. FXAA (1) is reachable by hand only — its niche is the
	// subpixel shimmer damping SMAA doesn't do, moot on the PBR tiers.
	int   rhiAA;                    // r_rhiAA: 0 = off, 1 = FXAA, 2 = SMAA
	// SSAO world-space sampling radius (appended, see note above). Fixed at 48 world
	// units across every tier (user-calibrated) — the contact-crease scale that looks
	// right regardless of preset; only the slice/step budget changes with the tier.
	float ssaoRadius;               // r_ssaoRadius: 48 on every tier
	// SSAO temporal accumulation (appended, see note above). On for Medium only:
	// it denoises the low slice/step march so Medium's cheap AO looks clean, a
	// small frame-time win over brute-forcing samples. Redundant on the higher
	// tiers (their per-frame AO is already clean) and inert on Potato/Low (SSAO
	// off), so it stays off everywhere else.
	bool  ssaoTemporal;             // r_ssaoTemporal
	// DUDE GPU tessellation (appended, see note above; Vulkan-only, inert elsewhere):
	// PN-triangle character smoothing from High up. tessDisplace is 0.12 (authored relief)
	// on every tier except Potato (which stays 0 = pure silhouette smoothing); it is inert
	// on Low/Medium (tessellation off there) and applies from High up, or wherever
	// tessellation is hand-enabled.
	bool  tessellation;             // r_tessellation
	float tessDisplace;             // r_tessDisplace
	// DUDE parallax occlusion mapping (appended, see note above; GL3 + Vulkan): world-surface
	// relief from Medium up. Self-shadowing (the second, half-step march) is the cost swing, so
	// it's off on Medium and full from High up, EXCEPT Path Tracing, which eases it to 0.5:
	// there RTAO already occludes the relief's crevices, so full POM self-shadow double-darkens.
	// parallaxShadow is inert where parallax is off.
	bool  parallax;                 // r_parallax
	float parallaxShadow;           // r_parallaxShadow
	// DUDE GPU MD5 skinning (appended, see note above; Vulkan-only, inert on GL3). ON from Medium up —
	// it offloads the per-frame skin DRAW to the GPU (the CPU position skin still runs, so monster hit
	// surfaces are unaffected), and the seam-weld work made it visually clean under tessellation. Its
	// option-B TBN is a small fidelity divergence from stock's per-frame re-derive, so Potato/Low keep it
	// OFF to stay a faithful id-render (the faithful floor); every preset writing it explicitly keeps that
	// floor bulletproof even if it was hand-toggled before switching presets. The cvar's own default is on
	// (Vulkan), so a fresh boot with no preset applied still gets it.
	bool  gpuSkin;                  // r_gpuSkinning
	// SSAO depth-mip acceleration (appended, see note above). On for every tier that runs SSAO
	// (Medium/High/Ultra/Nightmare) — the ~25% AO speedup for near-invisible halos at the
	// archived bias 0.1 / cap 2 defaults. Inert on Potato/Low (SSAO off). The bias/cap knobs
	// stay at their archived cvar defaults across tiers.
	bool  ssaoDepthMip;             // r_ssaoDepthMip
	// Per-object motion vectors (appended, see note above; Vulkan-only, inert elsewhere).
	// On for Ultra/Nightmare only: their SSR temporal accumulation is the consumer that
	// visibly benefits (moving objects stop dragging reflections), and they already fund
	// the normal prepass (ssaoNormalBuffer) the velocity MRT rides on. Medium's temporal
	// SSAO reconstructs normals from depth (no prepass), so MV there would add a whole
	// opaque pass on the budget tier for a marginal win. FSR2 (r_fsr) implies the
	// velocity buffer regardless of this flag.
	bool  motionVectors;            // r_motionVectors
	// FSR2 Native-AA (appended, see note above; R1/E, Vulkan-only, inert elsewhere).
	// Nightmare only: the temporal resolve that kills D3's specular/normal-map shimmer,
	// ~1.7 ms GPU at 1440p — exactly what the top tier is for. rhiAA deliberately STAYS
	// SMAA in the row (deviation from the plan's rhiAA=0): the HDR resolve already
	// bypasses FXAA/SMAA while FSR2 runs (no stacking), and keeping it gives the GL3
	// backend — where r_fsr is inert — its SMAA fallback on the same preset.
	bool  fsr;                      // r_fsr
	// Split-cache movers' cube resolution drop (appended, see note above). The dynamic
	// (movers-only) layer re-renders every frame, so its resolution is pure recurring
	// fill cost; 1 = half res reads as penumbra on moving shadows (user-verified,
	// docs/shadow-research.md 2026-08 recency check). Nightmare alone keeps full res —
	// the no-compromise tier. Inert on Potato/Low (shadow maps off), carried at 1 there.
	int   splitDynDrop;             // r_shadowMapSplitDynDrop
	// Ray-traced shadows (appended, see note above; Vulkan + RT hardware only, INERT on GL3
	// and on non-RT GPUs — the cvars gate on SupportsRayQuery). Path Tracing only: RT sun
	// shadows (exact at any distance, no map aliasing) + RT shadows for moving point lights
	// (deletes the un-cacheable per-frame cube re-render). Every lower tier carries 0, so a
	// non-RT machine sees Path Tracing == Nightmare visually rather than a broken tier.
	bool  rtSunShadows;             // r_rtSunShadows
	bool  rtMovingLights;           // r_rtMovingLights
	// RT reflections (appended, see note above; VK + RT hardware only, inert on GL3/non-RT). Ultra
	// Nightmare only: trace reflections off the persistent world BLAS + animated-monster BLAS so
	// reflective floors/metal show the real room + monsters (including off-screen), replacing the SSR
	// composite at that tier (docs/rtx-reflections.md RR7). The TLAS comes from rtSunShadows (which
	// auto-builds the per-surface world BLAS); the monster BLAS comes from r_rtAnimBlas, which is now
	// default-ON and inert without a TLAS, so it is NOT preset-controlled (no tier can force it off and
	// silently break monster reflections).
	bool  rtReflections;            // r_rtReflections
	// SSAO temporal-funded sample budget (appended, see note above). When on, the AO pass
	// runs a fixed 4 slices x 6 steps with temporal accumulation forced on (overriding the
	// slice/step/temporal columns) — cheaper than brute-force sampling for a look the user
	// judged only slightly softer (2026-09-16). ON for every SSAO tier except the top two:
	// Nightmare / Path Tracing stay brute-force (5x10, temporal off), the no-compromise
	// look. Potato/Low carry ON per the cheap-sub-params convention (inert, SSAO off).
	bool  ssaoTemporalTrade;        // r_ssaoTemporalTrade
	// Render interpolation (appended, see note above). The engine's fixed 60Hz game sim
	// caps rendering at 60fps unless the view interpolates between tics; every enhanced
	// tier turns it ON so high-refresh displays actually get high fps. Potato keeps the
	// stock 60Hz-locked behaviour — the faithful floor (user decision 2026-09-17).
	bool  interpolate;              // com_interpolate
	// Ray-traced AO (appended, see note above; VK + RT hardware only, inert elsewhere).
	// Path Tracing only: replaces the screen-space GTAO producer with one traced
	// hemisphere ray per pixel + NRD ReBLUR — the tier's "drop screen-space AO for RT"
	// step (docs/rtx-rtao.md). Needs r_ssao (master AO switch, on at this tier) + the
	// velocity buffer for the denoiser (r_fsr, on here). Every lower tier carries 0, so a
	// non-RT machine sees UN == Nightmare AO rather than a broken tier.
	bool  rtao;                     // r_rtao
	// RT shadow blur (appended; VK + RT hardware only, inert elsewhere): softens the two hard
	// ray-traced shadow routes above in screen space (docs/rtx-shadow-blur.md). Path Tracing
	// only - it needs those routes (on at this tier only) and changes the look of shadows.
	// Measured ~+0.9 ms per full-screen ray-served light at 1440p on a 3080 Ti.
	bool  rtShadowBlur;             // r_rtShadowBlur
	// RT shadows for every shadow-casting light (appended; VK + RT hardware only, inert
	// elsewhere): all lights take the inline hard-ray route and no shadow map renders at all
	// (docs/rtx-shadow-blur.md). Path Tracing only. Measured +0.25 ms GPU in a busy Mars City
	// scene on a 3080 Ti @1440p; with rtShadowBlur softening all of them, +5.2 ms (about half of
	// that back with r_rtShadowBlurStagger, which stays a manual opt-in).
	bool  rtAllLights;              // r_rtAllLights
	// Distance-tiered refresh of the blurred shadow masks (appended; only meaningful with
	// rtShadowBlur): lights beyond r_rtShadowBlurStaggerNear / Far refresh every 2nd / 3rd frame,
	// reprojected in between. Path Tracing only - it is what makes blurring EVERY light
	// affordable there (user-measured 15.6 -> 12.8 ms, no visible change). The preset owns the
	// on/off only; the two distances are free tuning knobs (Debugging -> RT Shadows).
	bool  rtBlurStagger;            // r_rtShadowBlurStagger
	// Volumetric lighting (appended; docs/volumetric-lighting.md): the air scatters the scene's real
	// lights - cones, shafts, a visible flashlight beam. Path Tracing only: it needs the RT scene that
	// tier already builds (visibility rays) and HDR. The preset owns the on/off only; which lights
	// scatter, the haze density and the other r_vol* knobs are free tuning (Graphics -> Lighting).
	bool  volumetrics;              // r_volumetrics
	// RTAO resolution (appended; docs/rtx-rtao.md): the fraction of the screen RTAO runs its rays
	// and the NRD denoiser at (the occlusion is upscaled). Only meaningful where rtao is on, so
	// only the Path Tracing tier carries < 1.0; every other tier is 1.0 (full res).
	float rtaoResScale;            // r_rtaoResScale
	// Skin / flesh subsurface scattering (appended, see note above; GL3 + Vulkan, all tiers). A
	// wrapped diffuse that warms the lighting terminator on classifier-tagged skin/flesh so faces
	// and Hell flesh stop reading as plastic. Cheap and diffuse-only, so it rides every shading
	// model; ON from Low up. Potato alone keeps it 0 — the faithful id-render floor (it changes the
	// diffuse falloff, a deliberate deviation from stock Lambert). The reach knob stays the cvar
	// default across tiers; only the strength is preset-owned.
	float skinShading;             // r_skinShading
	// RT Global Illumination (appended; docs/rtx-rtgi.md H6): Path Tracing only - one traced bounce of
	// indirect diffuse, denoised, which REPLACES RTAO there (so the tier also carries rtao=false; the single
	// NRD instance does GI instead, and screen-space GTAO fills the scalar AO reflections use). Needs the RT
	// scene + velocity buffer (r_fsr, on here). Every lower tier carries false. Intensity / ambient-keep /
	// resolution are free tuning knobs (Graphics -> the RT section), like volumetrics.
	bool  rtgi;                     // r_rtgi
	// HDR display gamma (appended, see note above; a live shader uniform, effective wherever the
	// DUDE tonemap curve is on — Medium up). Path Tracing eases it to 1.0 (neutral) because its
	// one traced GI bounce lifts the scene's overall radiance; every other tier carries the cvar
	// default (1.20). Exposure is deliberately NOT tiered — it is a plain cvar default (1.3) across
	// every tier. Inert on Potato/Low (tonemap off), carried at the default there.
	float hdrGamma;                 // r_hdrGamma
	// Max texture anisotropy (appended, see note above; image_anisotropy). Works on every backend —
	// GL/GL3 set it per texture object, VK bakes it into the sampler (RefreshAnisotropySamplers). The
	// requested level is clamped to the device max at apply time, so e.g. 6 on a 4x card becomes 4.
	// Potato/Low 1 (the faithful, stock-Doom3 floor); Medium 2; High 4; Ultra 8; Nightmare 16. Clamped
	// to the device max at apply time, so a level above the card's cap quietly becomes the cap.
	int   anisotropy;               // image_anisotropy
	// Texture compression on load (appended; image_useCompression + image_usePrecompressedTextures).
	// False on every tier: DUDE uploads textures uncompressed, every title, and compression (S3TC/DXT or
	// BC7 at upload, the games' precompressed .dds files) is the player's opt-in in the Graphics settings
	// (user, 2026-11-25 - DXT3's 16-level alpha banded Prey's menu halo on Medium). Uncompressed costs about
	// 5.6x the texture memory (busy maps: Doom 3 ~350 MB, Quake 4 ~1 GB of textures), as vanilla Doom 3's
	// Ultra did. Applying a tier turns compression off again. Not matched in Detect, so a hand change from
	// the Graphics settings never reads "Custom".
	bool  compressTextures;
	// Decal highlights follow the light (appended, see note above; r_decalLitHighlights, GL3 + Vulkan):
	// a decal's painted-on "_add" highlight (Quake 4's map bullet holes) is scaled by the light on the
	// wall instead of glowing in the dark - a fix for an oversight in the material, so ON for every tier
	// except Potato, the faithful floor. Matched in Detect.
	bool  decalLitHighlights;
	// Screen-space contact shadows (appended; r_contactShadows + r_contactShadowSteps, GL3 + Vulkan,
	// docs/contact-shadows.md): off on Potato and Low, on from Medium up, with the march steps - the cost
	// lever - rising 2 / 4 / 6 / 8 from Medium to Nightmare. The on/off is matched in Detect; the steps are
	// NOT (a free tuning knob, so the Debugging slider never reads "Custom"). Under RT shadows for all
	// lights the backend skips the march anyway (they cover it).
	bool  contactShadows;
	int   contactShadowSteps;
};

// Potato/Low keep the enhancements off but carry the cheap Medium sub-params, so
// flipping a feature on by hand from those tiers stays affordable and detection
// stays unambiguous. High == shipped defaults plus the pipeline tiers (HDR + PBR;
// see anchor note above — the pipeline columns deliberately exceed the cvar
// defaults, which keep every enhancement off).
static const EnhancementPreset enhancementPresets[PRESET_COUNT] = {
	//                soft   smoke  emiss  ssao   shadow  aoRes aoSl aoSt aoNB   aoBN   smSz  smPt  pcf ptLim emLim grain  chrom  refl  shd sScl  sExp   szScl szRad   occl   hdr    pbr    ssr    ssrRes  grainSz aa aoRad   aoTmp   tess   tessDsp  parlx  parlxSh gpuSkn dMip   mv     fsr    dynDrop rtSun  rtMov  rtRefl aoTrade interp rtao   rtBlur rtAll  stagger  volum  rtaoRes  skin   rtgi  hdrGam aniso cmpTex decLit
	{ "Potato",       false, false, false, false, false,  0.5f, 3,   1,   false, true,  512,  512,  5,  16,   16,   0.0f,  0.0f,  1.0f, 0,  1.0f, 62.0f, true, 380.0f, false, false, false, false, 1.0f,   1.5f,   0, 48.0f,  false,  false, 0.0f, false, 0.0f, false, false, false, false, 1,     false, false, false, true,  false, false, false, false, false, false, 1.0f, 0.0f, false, 1.20f, 1, false, false, false, 2 },
	{ "Low",          true,  false, false, false, false,  0.5f, 3,   1,   false, true,  512,  512,  5,  16,   16,   0.05f, 0.0f,  1.0f, 1,  1.2f, 42.0f, true, 380.0f, true,  false, false, false, 1.0f,   1.5f,   2, 48.0f,  false,  false, 0.12f, false, 0.0f, false, false, false, false, 1,     false, false, false, true,  true , false, false, false, false, false, 1.0f, 0.6f, false, 1.20f, 1, false, true, false, 2 },
	{ "Medium",       true,  false, true,  true,  true,   0.5f, 2,   4,   false, true,  512,  512,  8,  16,   16,   0.05f, 0.0f,  0.7f, 1,  1.2f, 42.0f, true, 380.0f, true,  true,  false, false, 1.0f,   1.5f,   2, 48.0f,  true,   false, 0.12f, true, 0.0f, true, true,  false, false, 1,     false, false, false, true,  true , false, false, false, false, false, 1.0f, 0.6f, false, 1.20f, 2, false, true, true,  2 },
	{ "High",         true,  false, true,  true,  true,   0.667f, 3,   6,   true,  true,  1024, 1200, 10,  64,   24,   0.05f, 0.0f,  0.7f, 1,  1.2f, 42.0f, true, 380.0f, true,  true,  true,  false, 1.0f,   1.5f,   2, 48.0f,  false,  true,  0.12f, true, 1.0f, true, true,  false, false, 1,     false, false, false, true,  true , false, false, false, false, false, 1.0f, 0.6f, false, 1.20f, 4, false, true, true,  4 },
	{ "Ultra",        true,  true,  true,  true,  true,   0.75f, 4,   8,   true,  true,  2400, 2400, 11,  96,   32,   0.05f, 0.0f,  0.7f, 1,  1.2f, 42.0f, true, 480.0f, true,  true,  true,  true,  0.5f,   1.5f,   2, 48.0f,  false,  true,  0.12f, true, 1.0f, true, true,  true,  false, 1,     false, false, false, true,  true , false, false, false, false, false, 1.0f, 0.6f, false, 1.20f, 8, false, true, true,  6 },
	{ "Nightmare", true, true, true, true,  true,   0.8f, 5,   10,  true,  true,  3600, 3600, 12, 128,  48,   0.05f, 0.0f,  0.7f, 1,  1.2f, 42.0f, true, 480.0f, true,  true,  true,  true,  0.5f, 1.5f,   2, 48.0f, false,  true,  0.12f, true, 1.0f, true, true,  true,  true,  0,     false, false, false, false, true , false, false, false, false, false, 1.0f, 0.6f, false, 1.20f, 16, false, true, true,  8 },
};

// Ray-tracing augmentation layered on top of a raster tier when RTX is on and the device is
// RT-capable (Vulkan + ray-query). Indexed by raster tier. Everything here is VK + RT only;
// with RTX off, or on GL3 / a non-RT GPU, none of it is applied and the raster tier stands as
// the full picture. parallaxShadow / hdrGamma / hdrExposure use -1 = "leave the raster tier's value". The
// Nightmare row carries the retired "Path Tracing" RT feature set.
struct RtAugment {
	bool  rtSunShadows;
	bool  rtMovingLights;
	bool  rtReflections;
	bool  rtao;
	float rtaoResScale;
	bool  rtgi;				// when true, replaces rtao (AO = GI with radiance 0)
	float rtgiResScale;		// r_rtgiResScale when rtgi on (inert otherwise): the GI gather/denoise resolution
	bool  rtShadowBlur;
	bool  rtAllLights;
	bool  rtBlurStagger;
	bool  volumetrics;
	int   volLights;		// r_volLights when volumetrics on (0 = leave the cvar): 2 = all lights (point lights too)
	bool  needVelocity;		// force r_motionVectors on so the NRD denoiser has motion vectors
	float parallaxShadow;	// RT-driven override of the raster value (-1 = keep raster)
	float hdrGamma;			// RT-driven override of the raster value (-1 = keep raster)
	float hdrExposure;		// RT-driven override of r_hdrExposure (-1 = keep the raster value, the cvar default)
	float renderScale;		// r_renderScale when RTX on (the tier's default upscaling; 1 = Native-AA). A free
							// override - the Upscaling menu can still change it without reading "Custom"
	float blurMinPenumbra;	// r_rtShadowBlurMinPenumbra when rtShadowBlur on: skip the blur for lights whose
							// screen penumbra is finer than this (px). Free knob - the debug slider tweaks it
							// without reading "Custom" (not matched in Detect). Inert where rtShadowBlur is off
	bool  rtContactShadows;	// r_rtContactShadows: contact shadows traced through the RT scene (docs/contact-shadows.md),
							// High to Nightmare (user, 2026-11-10). Matched in Detect; the raster block resets it off
};

// RT shadows + AO scale from Medium up (RTAO auto-builds the RT scene via R_RtSceneWanted; RT shadows
// reuse it): Medium = RTAO @ 3/4 + HARD RT shadows on the sun + moving lights. High = + SOFT (blur)
// shadows, AO @ 4/5. Ultra drops RTAO for one-bounce RTGI (GI supersedes AO), keeps reflections, and
// extends RT shadows to ALL lights (staggered to stay affordable). Nightmare = all-light soft shadows
// at FULL rate (no stagger) + volumetrics. needVelocity is on wherever a denoised RT effect runs
// (RTAO or RTGI) so NRD gets motion vectors.
static const RtAugment rtAugment[PRESET_COUNT] = {
// Ultra and Nightmare (RTX and Path Tracing alike) run the HDR look neutral - exposure 1.0, gamma
// 1.0 - for their GI-lit scenes (user, 2026-10-29); Medium / High keep the raster tier's.
//                  sun    mov    refl   rtao   aoRes  rtgi   giRes  blur   all    stag   vol    volL  vel    parlxSh hdrGam hdrExp rendScale penumbra rtCS
/* Potato    */   { false, false, false, false, 1.0f,  false, 0.75f, false, false, false, false, 0,    false, -1.0f, -1.0f, -1.0f, 1.0f,  1.0f, false },
/* Low       */   { false, false, false, false, 1.0f,  false, 0.75f, false, false, false, false, 0,    false, -1.0f, -1.0f, -1.0f, 1.0f,  1.0f, false },
/* Medium    */   { true,  true,  false, true,  0.75f, false, 0.75f, false, false, false, false, 0,    true,  -1.0f, -1.0f, -1.0f, 1.0f,  1.0f, false },
/* High      */   { true,  true,  false, true,  0.8f,  false, 0.75f, true,  false, false, false, 0,    true,  -1.0f, -1.0f, -1.0f, 1.0f,  1.0f, true },
/* Ultra     */   { true,  true,  true,  false, 1.0f,  true,  0.667f,true,  true,  true,  false, 0,    true,  0.5f,  1.0f,  1.0f,  1.0f,  4.0f, true },
/* Nightmare */   { true,  true,  true,  false, 0.75f, true,  0.75f, true,  true,  false, true,  2,    true,  0.5f,  1.0f,  1.0f,  0.75f, 3.0f, true },
};


// the two preset-derived values Apply writes and Detect checks against, in one place: the RT reflection reads brighter
// than the screen-space one at the same intensity, so SSR tiers use 0.8 and the RT tier 0.5; the RT trace runs at half res
static float PresetSsrIntensity( bool ssrOn )    { return ssrOn ? 0.8f : 0.5f; }
static float PresetRtReflResScale( bool rtRefl ) { return rtRefl ? 0.5f : 1.0f; }

static void ApplyEnhancementPreset( int idx, int rtMode )
{
	if ( idx < 0 || idx >= PRESET_COUNT ) {
		return;
	}
	const EnhancementPreset& p = enhancementPresets[idx];

	r_useSoftParticles.SetBool( p.softParticles );
	// soft particles and smoke-darkness blend both need the depth-capture pass;
	// mirror the per-checkbox auto-enable so a preset can't leave them broken.
	if ( ( p.softParticles || p.smokeDarkBlend ) && r_enableDepthCapture.GetInteger() == 0 ) {
		r_enableDepthCapture.SetInteger( -1 );
	}
	r_smokeDarkBlend.SetBool( p.smokeDarkBlend );
	r_emissiveSurfaces.SetBool( p.emissiveSurfaces );
	r_ssao.SetBool( p.ssao );
	r_shadowMapping.SetBool( p.shadowMapping );

	r_ssaoResScale.SetFloat( p.ssaoResScale );
	r_ssaoSlices.SetInteger( p.ssaoSlices );
	r_ssaoSteps.SetInteger( p.ssaoSteps );
	r_ssaoNormalBuffer.SetBool( p.ssaoNormalBuffer );
	r_ssaoBentNormal.SetBool( p.ssaoBentNormal );
	r_ssaoRadius.SetFloat( p.ssaoRadius );
	r_ssaoTemporal.SetBool( p.ssaoTemporal );
	r_ssaoDepthMip.SetBool( p.ssaoDepthMip );

	r_shadowMapSize.SetInteger( p.shadowMapSize );
	r_shadowMapPointSize.SetInteger( p.shadowMapPointSize );
	r_shadowMapCubePcf.SetInteger( p.shadowMapCubePcf );
	r_shadowMapPointLimit.SetInteger( p.shadowMapPointLimit );
	r_shadowMapSizeScale.SetBool( p.shadowMapSizeScale );
	r_shadowMapSizeScaleRadius.SetFloat( p.shadowMapSizeScaleRadius );
	r_occlusionMaps.SetBool( p.occlusionMaps );

	r_emissiveLightLimit.SetInteger( p.emissiveLightLimit );
	r_postFilmGrain.SetFloat( p.filmGrain );
	r_postFilmGrainSize.SetFloat( p.filmGrainSize );
	r_postChromaticAberration.SetFloat( p.chromaticAberration );
	r_rhiAA.SetInteger( p.rhiAA );
	r_gl3ReflectionScale.SetFloat( p.reflectionScale );
	// specular look: model + scale + exponent, as a group. Potato stays vanilla LUT
	// at scale 1.0; enhanced tiers use Blinn-Phong at a punchier scale/exponent.
	r_shading.SetInteger( p.shading );
	r_specularScale.SetFloat( p.specularScale );
	r_specularExp.SetFloat( p.specularExp );

	// rendering-pipeline tiers: HDR (Medium+), PBR (High+), SSR (Ultra+, at
	// reduced march resolution — 1/2 Ultra, 2/3 Nightmare)
	r_hdr.SetBool( p.hdr );
	// Tonemap curve tracks the HDR flag: the HDR tiers (Medium+) get the DUDE signature curve,
	// the faithful floor (Potato/Low, HDR off) stays on straight-resolve mode 0. Written
	// explicitly so a hand-picked curve is reset to the tier's intent on preset switch.
	cvarSystem->SetCVarInteger( "r_hdrTonemap", p.hdr ? 5 : 0 );
	// HDR display gamma and exposure: preset-owned so the RT Ultra / Nightmare tiers can neutralize
	// them (1.0) for their brighter, GI-lit scenes while the raster tiers keep gamma 1.20 and the
	// exposure default (1.3). Live shader uniforms, show immediately; inert on Potato/Low (no curve).
	cvarSystem->SetCVarFloat( "r_hdrGamma", p.hdrGamma );
	NamedCvar( "r_hdrExposure" ).SetFloat( NamedCvar( "r_hdrExposure" ).GetResetFloat() );
	r_pbr.SetBool( p.pbr );
	// Screen-space SSR is turned OFF at any tier that enables RT reflections (only Path Tracing): RT owns
	// every reflective pixel and the SSR march is skipped under it (2026-09-23), so leaving r_ssr on would be
	// dead weight and a confusing "SSR on" readout. The RT reflection toggle lives in its own settings group,
	// so this no longer hides it.
	r_ssr.SetBool( p.ssr && !p.rtReflections );
	r_ssrResScale.SetFloat( p.ssrResScale );
	// SSR vs RT reflection luminance: the ray-traced reflection (Path Tracing, rtReflections) reads
	// brighter than the screen-space one at the same intensity, so the SSR tiers use 0.8 and the RT tier
	// 0.5 to match. Lower/SSR-off tiers carry 0.5 (the cvar default), inert until SSR is hand-enabled.
	r_ssrIntensity.SetFloat( PresetSsrIntensity( p.ssr && !p.rtReflections ) );

	// GPU tessellation (Vulkan-only; inert on GL3): character smoothing from High,
	// normal-map displacement from Ultra.
	r_tessellation.SetBool( p.tessellation );
	r_tessDisplace.SetFloat( p.tessDisplace );

	// parallax occlusion mapping (GL3 + Vulkan): world relief from Medium, self-shadow from High.
	r_parallax.SetBool( p.parallax );
	r_parallaxShadow.SetFloat( p.parallaxShadow );

	// GPU MD5 skinning (Vulkan-only; inert on GL3). ON from Medium up (the DRAW offload; CPU position
	// skin still runs); Potato/Low keep it OFF because option-B TBN is a fidelity divergence and they
	// are the faithful floor. The cvar default is also on (Vulkan), so no-preset boots get it too.
	r_gpuSkinning.SetBool( p.gpuSkin );

	// per-object motion vectors (Vulkan-only; inert on GL3): Ultra/Nightmare, where the
	// SSR temporal accumulation consumes them and the normal prepass is already funded.
	r_motionVectors.SetBool( p.motionVectors );

	// FSR2 Native-AA (R1/E; Vulkan-only, inert on GL3): Nightmare only. The resolve
	// bypasses the row's SMAA while FSR2 runs, so there is no stacked AA. The tier's temporal AA
	// is whichever upscaler the player picked: with DLSS chosen it stays DLSS (FSR2 stays off, the
	// two exclude each other); a tier without temporal AA turns both off.
	if ( p.fsr && r_dlss.GetBool() ) {
		r_fsr.SetBool( false );
	} else {
		r_fsr.SetBool( p.fsr );
		if ( !p.fsr ) {
			r_dlss.SetBool( false );
		}
	}

	// split-cache movers' cube: half res everywhere, full res on Nightmare only.
	r_shadowMapSplitDynDrop.SetInteger( p.splitDynDrop );

	// ray-traced shadows (Path Tracing only; VK + RT hardware, inert on GL3/non-RT):
	// RT sun + RT moving point lights. The cvars auto-build the persistent world scene.
	r_rtSunShadows.SetBool( p.rtSunShadows );
	r_rtMovingLights.SetBool( p.rtMovingLights );

	// RT reflections (Path Tracing only; VK + RT hardware, inert on GL3/non-RT). rtSunShadows above
	// built the persistent world BLAS this traces; the monster BLAS (r_rtAnimBlas) is default-on and inert
	// without a TLAS, so it is left alone here (never preset-forced off — see the struct note).
	r_rtReflections.SetBool( p.rtReflections );
	// RT reflection trace resolution: Half wherever the preset turns RT reflections on (Path Tracing) - a
	// quarter of the rays, temporally upscaled to full res with no visible loss (docs/rtx-reflections.md RR6c).
	// Inert on the other tiers, which get the Full default back.
	r_rtReflResScale.SetFloat( PresetRtReflResScale( p.rtReflections ) );
	r_ssaoTemporalTrade.SetBool( p.ssaoTemporalTrade );
	com_interpolate.SetBool( p.interpolate );
	r_decalLitHighlights.SetBool( p.decalLitHighlights );
	r_contactShadows.SetBool( p.contactShadows );
	r_rtContactShadows.SetBool( false );	// RT axis: the RT overlay below turns it on where the tier has it
	r_contactShadowSteps.SetInteger( p.contactShadowSteps );	// free knob: not matched in Detect
	r_rtao.SetBool( p.rtao );
	r_rtaoResScale.SetFloat( p.rtaoResScale );
	r_rtgi.SetBool( p.rtgi );		// H6e: Path Tracing enables GI (and carries rtao=false — GI replaces it)
	r_rtShadowBlur.SetBool( p.rtShadowBlur );
	r_rtAllLights.SetBool( p.rtAllLights );
	r_rtReStirDI.SetBool( false );			// dude_rtx 2 only (set in the RT overlay below)
	r_rtReStirDIApply.SetBool( false );
	r_rtgiCache.SetBool( false );			// irradiance cache: off at the raster/RTX-off baseline; follows RTGI in the RT overlay below
	r_rtgiCacheTail.SetBool( false );		// cache path-tail mode: off except Path Tracing (dude_rtx 2), set in the RT overlay below
	r_rtLightGrid.SetBool( false );			// RT light grid: Path Tracing (dude_rtx 2) only, set in the RT overlay below
	r_rtFlashBounce.SetBool( false );		// weapon-light bounce: Nightmare + Path Tracing only, set in the RT overlay below
	r_rtShadowBlurStagger.SetBool( p.rtBlurStagger );
	r_volumetrics.SetBool( p.volumetrics );

	// skin / flesh subsurface scattering (GL3 + Vulkan, all tiers): a wrapped diffuse that warms
	// the terminator on classifier-tagged skin/flesh. ON from Low up; Potato keeps it 0 (the
	// faithful floor). Only the strength is preset-owned — the reach (r_skinScatter) stays a free
	// tuning knob (Graphics -> Lighting), since it is pure taste with no cost or fidelity tier.
	r_skinShading.SetFloat( p.skinShading );

	// Max texture anisotropy (image_anisotropy; every backend). Set by name — it is a renderer cvar,
	// not one of the r_* handles this file holds. ChangeTextureFilter reclamps it to the device max,
	// and on VK BeginFrame's live poll rebuilds the samplers, so the preset takes effect without a
	// vid_restart. Potato/Low 1 (the faithful, no-AF floor); Medium 2; High 4; Ultra 8; Nightmare 16.
	cvarSystem->SetCVarInteger( "image_anisotropy", p.anisotropy );

	// Base texture resolution and compression. Every tier loads textures at full size: the legacy
	// image-quality class (com_machineSpec) is pinned to Ultra, so a Low left behind by Quake 4's own
	// Video Quality menu or by "execMachineSpec" (load-time downsizing, ignored high-quality flags)
	// must not survive a preset. Compression is the tier's (see compressTextures). Textures that are
	// already loaded keep their old size/format, so a change that matters on this backend re-uploads
	// them in place ("reloadImages reload": every image re-reads its source with the current cvars -
	// the same pass a vid_restart runs, without tearing the window, context and backend down and
	// building them again); nothing changed, no reload.
	{
		static const char *fullSizeCvars[] = {
			"image_downSize", "image_downSizeBump", "image_downSizeSpecular", "image_forceDownSize",
			"image_ignoreHighQuality"
		};
		bool reloadTextures = false;
		for ( int i = 0; i < (int)( sizeof( fullSizeCvars ) / sizeof( fullSizeCvars[0] ) ); i++ ) {
			if ( cvarSystem->GetCVarInteger( fullSizeCvars[i] ) != 0 ) {
				cvarSystem->SetCVarInteger( fullSizeCvars[i], 0 );
				reloadTextures = true;
			}
		}
		// a compressing tier would keep a compression the player picked (2 = BC7 in the Graphics settings);
		// no tier compresses now (compressTextures), so a tier turns it off
		idCVar *compressionCvars[] = { &globalImages->image_useCompression, &globalImages->image_usePrecompressedTextures };
		for ( int i = 0; i < 2; i++ ) {
			const int cur = compressionCvars[i]->GetInteger();
			const int want = p.compressTextures ? ( cur != 0 ? cur : 1 ) : 0;
			if ( cur != want ) {
				compressionCvars[i]->SetInteger( want );
				// a backend without block-compressed textures uploads uncompressed whatever these
				// say (Vulkan on a device without textureCompressionBC), so nothing to reload there
				reloadTextures |= glConfig.textureCompressionAvailable;
			}
		}
		if ( reloadTextures && glConfig.isInitialized ) {
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "reloadImages reload\n" );
		}
	}

	// --- Ray-tracing axis (orthogonal to the raster tier above) ---
	// The raster block left every RT cvar at its OFF baseline (the rows carry rt* = false). If RTX
	// is requested AND the device is RT-capable (VK + ray-query), overlay the tier-scaled RT set.
	// Everything here is inert on GL3 / non-RT GPUs, so a non-capable machine always sees the pure
	// raster tier even if dude_rtx was somehow left on.
	const bool rtOn = ( rtMode != RTX_OFF ) && R_SupportsRayTracing();
	if ( rtOn ) {
		const RtAugment& a = rtAugment[idx];
		r_rtSunShadows.SetBool( a.rtSunShadows );
		r_rtMovingLights.SetBool( a.rtMovingLights );
		r_rtReflections.SetBool( a.rtReflections );
		r_rtao.SetBool( a.rtao );
		r_rtaoResScale.SetFloat( a.rtaoResScale );
		r_rtgi.SetBool( a.rtgi );
		// GI gather/denoise resolution is a per-tier cost lever (Ultra 2/3, Nightmare 3/4), so the
		// preset owns it where GI runs; where GI is off it stays a free knob (left untouched).
		if ( a.rtgi ) {
			r_rtgiResScale.SetFloat( a.rtgiResScale );
			// Eye adaptation (auto-exposure, r_hdrEyeAdaptation) is left OFF by every preset - it is
			// opt-in (Graphics -> Post process / Debugging -> Eye Adaptation). A free knob, not matched
			// in Detect, so the user can switch it on without the preset reading "Custom".
		}
		r_rtShadowBlur.SetBool( a.rtShadowBlur );
		// sub-pixel-penumbra skip threshold: a per-tier default (Ultra skips harder at 4 px for a
		// cheaper blur, Nightmare softens more lights at 3 px) owned only where the blur runs. It
		// stays a free knob (the debug slider changes it without reading "Custom", and it is not
		// matched in Detect), so leave it untouched on tiers that don't blur.
		if ( a.rtShadowBlur ) {
			r_rtShadowBlurMinPenumbra.SetFloat( a.blurMinPenumbra );
		}
		r_rtAllLights.SetBool( a.rtAllLights );
		r_rtShadowBlurStagger.SetBool( a.rtBlurStagger );
		r_rtContactShadows.SetBool( a.rtContactShadows );
		r_volumetrics.SetBool( a.volumetrics );
		// which lights scatter in the haze: a free tuning knob, but the top tier defaults it to
		// "all lights" (point lights too). 0 = leave the user's value. Only meaningful with volumetrics on.
		if ( a.volLights > 0 ) {
			cvarSystem->SetCVarInteger( "r_volLights", a.volLights );
		}
		// dude_rtx 2 "Path Tracing" (H7, docs/rtx-restir-di.md): ReSTIR direct lighting replaces the per-light
		// forward draws (r_rtAllLights' ray-per-light loop stays for the fast-changing lights DI leaves forward),
		// and where the tier runs RTGI the bounce rides the same gather (always, while r_rtgi is on) and its denoise (or its own: r_rtReStirDIGiSeparate).
		const bool fullRt = ( rtMode == RTX_PATHTRACED );
		r_rtReStirDI.SetBool( fullRt );
		r_rtReStirDIApply.SetBool( fullRt );
		// Irradiance cache (docs/rtx-irradiance-cache.md): the multi-bounce GI fill + a smoother bounce signal.
		// Enabled wherever RTGI runs (Ultra / Nightmare and the Path Tracing tier) - those high-end RT tiers can
		// afford the cache's VRAM + fill cost, and it helps GI quality/stability. Off where GI is off (inert anyway).
		r_rtgiCache.SetBool( a.rtgi );
		// Path-tail mode: a converged cell SERVES the bounce hit (skips its light loop + shadow ray) for steadier
		// frame pacing. It needs ReSTIR DI lighting the scene, so it is Path-Tracing-only - on at PT, off on every
		// other tier (and inert without the cache / DI there anyway).
		r_rtgiCacheTail.SetBool( fullRt );
		// RT light grid (docs/rtx-light-grid.md): per-cell importance-sampled light candidates replace the DI gather's
		// exhaustive per-pixel RIS over every light - a measured perf win (gather -29% at 40 lights, more with more
		// lights) with no visible cost. Needs DI, so it rides the Path Tracing tier; on there, off below.
		r_rtLightGrid.SetBool( fullRt );
		// Weapon-light bounce (r_rtFlashBounce, docs/rtx-restir-di.md "Weapon-light bounce"): the top Path Tracing tier only,
		// with or without Ray Reconstruction (both are this mode) - Com_DudePresetFlashBounce. A free knob: not matched in
		// Detect, so the Weapon Light Bounce tickbox stays tunable without the preset reading "Custom".
		r_rtFlashBounce.SetBool( Com_DudePresetFlashBounce( idx, rtMode ) != 0 );

		// Path Tracing quality tiers: the DI gather (and the folded-in GI) resolution + checkerboard scale with
		// the raster tier - Medium cheapest, Nightmare the quality cap (3/4 res, full-rate, no checkerboard). Only
		// meaningful at the PT tier (DI is off below it). Free knobs: set here but NOT matched in Detect, so the
		// Gather Resolution slider / Checkerboard toggle stay tunable without the preset reading "Custom".
		if ( fullRt ) {
			float diRes = 0.5f; bool diCb = true;                                  // Potato / Low / Medium: Half + checkerboard
			if      ( idx == PRESET_HIGH )      { diRes = 0.667f; diCb = true; }    // High: Two-thirds + checkerboard
			else if ( idx == PRESET_ULTRA )     { diRes = 0.75f;  diCb = true; }    // Ultra: Three-quarter + checkerboard
			else if ( idx >= PRESET_NIGHTMARE ) { diRes = 0.75f;  diCb = false; }   // Nightmare: Three-quarter, full-rate (no checkerboard)
			r_rtReStirDIResScale.SetFloat( diRes );
			r_rtReStirDICheckerboard.SetBool( diCb );
		}

		// RT reflections own every reflective pixel, so SSR is turned off under them and the
		// RT-vs-SSR luminance match + half-res reflection trace follow (mirrors the raster
		// derivation above, but against the augment's rtReflections instead of the row's).
		r_ssr.SetBool( p.ssr && !a.rtReflections );
		r_ssrIntensity.SetFloat( PresetSsrIntensity( p.ssr && !a.rtReflections ) );
		r_rtReflResScale.SetFloat( PresetRtReflResScale( a.rtReflections ) );

		// The NRD denoiser (RTAO / RTGI) needs motion vectors; force the velocity producer on
		// where the raster tier didn't already fund it (e.g. Ultra, which carries mv/fsr off).
		if ( a.needVelocity ) {
			r_motionVectors.SetBool( true );
		}

		// RT-driven overrides of raster look cvars (-1 = keep the tier's value): ease POM
		// self-shadow where RTAO/GI already occludes crevices, and neutralize HDR display gamma
		// where the GI bounce lifts overall radiance.
		if ( a.parallaxShadow >= 0.0f ) {
			r_parallaxShadow.SetFloat( a.parallaxShadow );
		}
		if ( a.hdrGamma >= 0.0f ) {
			cvarSystem->SetCVarFloat( "r_hdrGamma", a.hdrGamma );
		}
		if ( a.hdrExposure >= 0.0f ) {
			NamedCvar( "r_hdrExposure" ).SetFloat( a.hdrExposure );
		}
		// The tier's default FSR2 upscaling (Nightmare+RTX = 75%). Inert where the tier's r_fsr is off
		// (Medium/High/Ultra+RTX). Not in Detect, so the Upscaling menu can still override it freely
		// without the preset reading "Custom".
		r_renderScale.SetFloat( a.renderScale );
	}
}

// Return the raster tier whose cvar vector the live cvars currently match, or -1 for "Custom"
// (any hand-tweak since a preset was last applied), and, through outRtMode, the detected RT axis
// state (RTX_OFF / RTX_ON). The two axes are detected independently: the raster columns are
// compared against the tier row, and the RT-overlay columns against either their OFF baseline or
// the tier's rtAugment row, depending on whether any RT feature is live. Every (tier, mode)
// combination is a unique vector, so a match is unambiguous.
static int DetectEnhancementPreset( int* outRtMode = NULL )
{
	// Classify the live RT axis first. Any augment-driven RT cvar being on means RTX is on
	// (PATHTRACED / H7 is not built yet, so today the axis is only OFF or ON). On a non-RT device
	// none of these can be on, so this reads OFF there.
	const bool diLive = r_rtReStirDI.GetBool() && r_rtReStirDIApply.GetBool();	// dude_rtx 2: DI lights the scene
	const bool rtLive =
		r_rtSunShadows.GetBool() || r_rtMovingLights.GetBool() || r_rtReflections.GetBool() ||
		r_rtao.GetBool() || r_rtgi.GetBool() || r_rtShadowBlur.GetBool() ||
		r_rtAllLights.GetBool() || r_volumetrics.GetBool() || r_rtReStirDI.GetBool();
	const int rtMode = diLive ? RTX_PATHTRACED : ( rtLive ? RTX_ON : RTX_OFF );
	if ( outRtMode ) {
		*outRtMode = rtMode;
	}

	for ( int i = 0; i < PRESET_COUNT; i++ ) {
		const EnhancementPreset& p = enhancementPresets[i];

		// Pure raster columns - everything the RT overlay never touches.
		const bool rasterMatch =
			r_useSoftParticles.GetBool()       == p.softParticles &&
			r_smokeDarkBlend.GetBool()         == p.smokeDarkBlend &&
			r_emissiveSurfaces.GetBool()       == p.emissiveSurfaces &&
			r_ssao.GetBool()                   == p.ssao &&
			r_shadowMapping.GetBool()          == p.shadowMapping &&
			idMath::Fabs( r_ssaoResScale.GetFloat() - p.ssaoResScale ) < 0.01f &&
			r_ssaoSlices.GetInteger()          == p.ssaoSlices &&
			r_ssaoSteps.GetInteger()           == p.ssaoSteps &&
			r_ssaoNormalBuffer.GetBool()       == p.ssaoNormalBuffer &&
			r_ssaoBentNormal.GetBool()         == p.ssaoBentNormal &&
			idMath::Fabs( r_ssaoRadius.GetFloat() - p.ssaoRadius ) < 0.5f &&
			r_ssaoTemporal.GetBool()           == p.ssaoTemporal &&
			r_ssaoDepthMip.GetBool()           == p.ssaoDepthMip &&
			r_shadowMapSize.GetInteger()       == p.shadowMapSize &&
			r_shadowMapPointSize.GetInteger()  == p.shadowMapPointSize &&
			r_shadowMapCubePcf.GetInteger()    == p.shadowMapCubePcf &&
			r_shadowMapPointLimit.GetInteger() == p.shadowMapPointLimit &&
			r_shadowMapSizeScale.GetBool()     == p.shadowMapSizeScale &&
			idMath::Fabs( r_shadowMapSizeScaleRadius.GetFloat() - p.shadowMapSizeScaleRadius ) < 0.5f &&
			r_occlusionMaps.GetBool()          == p.occlusionMaps &&
			r_emissiveLightLimit.GetInteger()  == p.emissiveLightLimit &&
			idMath::Fabs( r_postFilmGrain.GetFloat() - p.filmGrain ) < 0.005f &&
			idMath::Fabs( r_postFilmGrainSize.GetFloat() - p.filmGrainSize ) < 0.005f &&
			idMath::Fabs( r_postChromaticAberration.GetFloat() - p.chromaticAberration ) < 0.005f &&
			r_rhiAA.GetInteger()               == p.rhiAA &&
			idMath::Fabs( r_gl3ReflectionScale.GetFloat() - p.reflectionScale ) < 0.01f &&
			r_shading.GetInteger()             == p.shading &&
			idMath::Fabs( r_specularScale.GetFloat() - p.specularScale ) < 0.01f &&
			idMath::Fabs( r_specularExp.GetFloat() - p.specularExp ) < 0.5f &&
			r_hdr.GetBool()                    == p.hdr &&
			cvarSystem->GetCVarInteger( "r_hdrTonemap" ) == ( p.hdr ? 5 : 0 ) &&
			r_pbr.GetBool()                    == p.pbr &&
			idMath::Fabs( r_ssrResScale.GetFloat() - p.ssrResScale ) < 0.01f &&
			r_tessellation.GetBool()           == p.tessellation &&
			idMath::Fabs( r_tessDisplace.GetFloat() - p.tessDisplace ) < 0.01f &&
			r_parallax.GetBool()               == p.parallax &&
			// r_gpuSkinning (p.gpuSkin) is applied but NOT matched: it is deliberately not saved
			// (back on at every launch), so matching it read Potato / Low as "Custom" after a restart
			// - and the quality combo then fell back to High
			( r_fsr.GetBool() || r_dlss.GetBool() ) == p.fsr &&	// either temporal upscaler counts
			r_shadowMapSplitDynDrop.GetInteger() == p.splitDynDrop &&
			r_ssaoTemporalTrade.GetBool()      == p.ssaoTemporalTrade &&
			com_interpolate.GetBool()          == p.interpolate &&
			r_decalLitHighlights.GetBool()     == p.decalLitHighlights &&
			r_contactShadows.GetBool()         == p.contactShadows &&
			cvarSystem->GetCVarInteger( "image_anisotropy" ) == p.anisotropy &&
			idMath::Fabs( r_skinShading.GetFloat() - p.skinShading ) < 0.01f;
		if ( !rasterMatch ) {
			continue;
		}

		// RT-overlay columns - expected values depend on the RT axis state.
		bool overlayMatch;
		if ( rtMode == RTX_OFF ) {
			// Pure raster tier: every RT cvar off, and the overlay-driven look cvars at their
			// raster-row values.
			overlayMatch =
				!r_rtSunShadows.GetBool() && !r_rtMovingLights.GetBool() &&
				!r_rtReflections.GetBool() && !r_rtao.GetBool() && !r_rtgi.GetBool() &&
				!r_rtShadowBlur.GetBool() && !r_rtAllLights.GetBool() &&
				!r_rtShadowBlurStagger.GetBool() && !r_volumetrics.GetBool() && !r_rtContactShadows.GetBool() &&
				!r_rtReStirDI.GetBool() && !r_rtReStirDIApply.GetBool() && !r_rtgiCache.GetBool() && !r_rtLightGrid.GetBool() &&
				r_ssr.GetBool()                    == p.ssr &&
				idMath::Fabs( r_ssrIntensity.GetFloat() - PresetSsrIntensity( p.ssr ) ) < 0.01f &&
				idMath::Fabs( r_rtReflResScale.GetFloat() - 1.0f ) < 0.01f &&
				r_motionVectors.GetBool()          == p.motionVectors &&
				idMath::Fabs( cvarSystem->GetCVarFloat( "r_hdrGamma" ) - p.hdrGamma ) < 0.01f &&
				idMath::Fabs( NamedCvar( "r_hdrExposure" ).GetFloat() - NamedCvar( "r_hdrExposure" ).GetResetFloat() ) < 0.01f &&
				idMath::Fabs( r_parallaxShadow.GetFloat() - p.parallaxShadow ) < 0.01f;
		} else {
			// RTX on: the RT cvars must match this tier's augment, and the overridden look cvars
			// the augment value where it sets one (>= 0), else the raster-row value.
			const RtAugment& a = rtAugment[i];
			const bool  expSsr   = p.ssr && !a.rtReflections;
			const bool  expMv    = a.needVelocity ? true : p.motionVectors;
			const float expParlx = ( a.parallaxShadow >= 0.0f ) ? a.parallaxShadow : p.parallaxShadow;
			const float expGamma = ( a.hdrGamma      >= 0.0f ) ? a.hdrGamma      : p.hdrGamma;
			const float expExpo  = ( a.hdrExposure   >= 0.0f ) ? a.hdrExposure   : NamedCvar( "r_hdrExposure" ).GetResetFloat();
			overlayMatch =
				r_rtSunShadows.GetBool()           == a.rtSunShadows &&
				r_rtMovingLights.GetBool()         == a.rtMovingLights &&
				r_rtReflections.GetBool()          == a.rtReflections &&
				idMath::Fabs( r_rtReflResScale.GetFloat() - PresetRtReflResScale( a.rtReflections ) ) < 0.01f &&
				r_rtao.GetBool()                   == a.rtao &&
				( !a.rtao || idMath::Fabs( r_rtaoResScale.GetFloat() - a.rtaoResScale ) < 0.01f ) &&
				r_rtgi.GetBool()                   == a.rtgi &&
				( !a.rtgi || idMath::Fabs( r_rtgiResScale.GetFloat() - a.rtgiResScale ) < 0.01f ) &&
				r_rtShadowBlur.GetBool()           == a.rtShadowBlur &&
				r_rtAllLights.GetBool()            == a.rtAllLights &&
				r_rtShadowBlurStagger.GetBool()    == a.rtBlurStagger &&
				r_volumetrics.GetBool()            == a.volumetrics &&
				r_rtContactShadows.GetBool()       == a.rtContactShadows &&
				r_rtReStirDI.GetBool()             == ( rtMode == RTX_PATHTRACED ) &&
				r_rtReStirDIApply.GetBool()        == ( rtMode == RTX_PATHTRACED ) &&
				r_rtgiCache.GetBool()              == a.rtgi &&
				r_rtLightGrid.GetBool()            == ( rtMode == RTX_PATHTRACED ) &&
				r_ssr.GetBool()                    == expSsr &&
				idMath::Fabs( r_ssrIntensity.GetFloat() - PresetSsrIntensity( expSsr ) ) < 0.01f &&
				r_motionVectors.GetBool()          == expMv &&
				idMath::Fabs( cvarSystem->GetCVarFloat( "r_hdrGamma" ) - expGamma ) < 0.01f &&
				idMath::Fabs( NamedCvar( "r_hdrExposure" ).GetFloat() - expExpo ) < 0.01f &&
				idMath::Fabs( r_parallaxShadow.GetFloat() - expParlx ) < 0.01f;
		}

		if ( overlayMatch ) {
			return i;
		}
	}
	return -1;
}

// --- Enhancements groups. Each collapsible "burger" section lives in its own helper so
// DrawGraphicsMenu() can order them freely (just reorder the calls). The five that
// wrap a CVarOption child array hoist their master switch, where they have one, onto the
// group header. ---

static void DrawEnhGroup_Lighting()
{
	// "Materials & Surfaces": how surfaces respond to light (PBR / specular / skin) and their relief (parallax; was its
	// own Surface Relief group)
	if ( BeginSettingsGroup( "Materials & Surfaces" ) ) {
		DrawOptions( lightingOptions, IM_ARRAYSIZE( lightingOptions ) );
		ImGui::SeparatorText( "Parallax" );
		CvarCheckbox( "Surface Relief (Parallax)", r_parallax,
			"Per-pixel surface relief on world walls, floors and panels: a height field is\n"
			"taken from each material's authored height map, or built from its normal map\n"
			"when the normal carries the detail, then marched to fake real depth. Opaque\n"
			"world (BSP) geometry only - props and characters are left to Tessellation,\n"
			"where parallax would deform their curved surfaces. Takes effect on the next\n"
			"map load. Off = vanilla." );
		ImGui::BeginDisabled( !r_parallax.GetBool() );
		DrawOptions( parallaxOptions, IM_ARRAYSIZE( parallaxOptions ) );
		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_Tessellation()
{
	if ( BeginSettingsGroup( "Tessellation (only Vulkan)", &r_tessellation,
			"GPU PN-triangle tessellation that rounds the low-poly silhouettes of animated\n"
			"characters (enemies, NPCs). Vulkan only - the OpenGL backend's GL 3.3 context has\n"
			"no tessellation stages, so this does nothing there. Static props are left flat on\n"
			"purpose (PN inflates hard-surface geometry). Off = vanilla.\n"
			"(Fine-tuning: Min Triangle Size lives in the Debugging tab.)" ) ) {
		DrawOptions( tessellationOptions, IM_ARRAYSIZE( tessellationOptions ) );
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_NewLightEffects()
{
	if ( BeginSettingsGroup( "Lights & Atmosphere" ) ) {
		DrawOptions( newLightOptions, IM_ARRAYSIZE( newLightOptions ) );

		// Volumetric lighting (docs/volumetric-lighting.md). Same idiom as the Shadows / Ambient Occlusion /
		// Reflections groups' RT sections: greyed on the legacy/GL3 backend and non-RT GPUs, where the cvars
		// are inert. Preset-owned on/off (on at Path Tracing only), so flipping it by hand reads "Custom".
		{
			const bool rtCapable = R_SupportsRayTracing();
			ImGui::SeparatorText( rtCapable ? "Ray Tracing (RTX)" : "Ray Tracing (RTX) - needs Vulkan + RT GPU" );
			ImGui::BeginDisabled( !rtCapable );

			bool vol = CvarCheckbox( "Volumetric Lighting", r_volumetrics, "The air scatters the scene's real lights toward you: visible cones under spot lights, "
				"shafts through grates, monsters and railings cutting dark wedges out of the lit haze, a "
				"flashlight beam you can see. Changes the look of the game - the stock game has no lit air, and "
				"haze lifts the blacks inside lit volumes; only the Path Tracing preset turns it on. Costs about "
				"0.5 ms with spot lights only, ~1.2 ms with all lights (1440p). Needs the Vulkan backend, "
				"ray-query (RT) hardware and HDR; shadows in the haze need the RT scene (RT Sun Shadows on)." );
			if ( rtCapable && vol && !r_rtSunShadows.GetBool() && !r_rtAllLights.GetBool() && !r_rtao.GetBool() ) {
				ImGui::TextDisabled( "  (no RT scene: the haze is unshadowed - enable RT Sun Shadows)" );
			}

			ImGui::BeginDisabled( !vol );
			// discrete-stop slider (the Resolution sliders' idiom): r_volLights 1 / 2
			const char *volLightLabels[] = { "Spot lights only", "All lights" };
			int volLights = r_volLights.GetInteger() >= 2 ? 1 : 0;
			if ( ImGui::SliderInt( "Lights In The Haze", &volLights, 0, 1, volLightLabels[volLights], ImGuiSliderFlags_NoInput ) ) {
				volLights = volLights < 0 ? 0 : ( volLights > 1 ? 1 : volLights );
				r_volLights.SetInteger( volLights + 1 );
			}
			AddTooltip( "Spot lights only: just the projected lights (and sun-style parallel lights) - the "
				"authored feature lights whose cones read as shafts; cheapest, but the stock maps have few of "
				"them. All lights: point lights too, as a fainter ambience (Point Light Haze below) - far more "
				"presence, about twice the cost." );
			CvarResetButton( r_volLights );

			CvarSliderF( "Haze Density", r_volDensity, 0.0f, 4.0f, "%.2f", "How much haze is in the air. Low = a hint of light in the cones; high = a smoke machine." );

			ImGui::BeginDisabled( r_volLights.GetInteger() < 2 );
			CvarSliderF( "Point Light Haze", r_volPointLightScale, 0.0f, 1.0f, "%.2f", "Brightness of point lights in the haze relative to spot lights. Rooms hold many large "
				"fill lights; kept low they are a faint ambience under the spot-light cones instead of drowning them." );
			CvarSliderF( "Point Light Haze In Fog", r_volFogPointLightScale, 0.0f, 1.0f, "%.2f", "What Point Light Haze rises to inside the game's own fog volumes: foggy rooms hold more "
				"haze, so their lights glow more in the air. Follows each fog's thickness and fades in at its edges." );
			// r_volEmitterSamples (docs/volumetric-lighting.md): only Emissive Mode puts emitter rows in the haze
			ImGui::BeginDisabled( !r_rtEmissiveLighting.GetBool() );
			CvarSliderI( "Emitter Haze Samples", r_volEmitterSamples, 0, 16, "Emissive Mode: samples per glowing fixture per pixel for its glow in the haze. "
				"Each fixture is sampled on its own, where its glow is brightest, so the air around a strong lamp stays "
				"smooth instead of boiling. Higher = smoother, each step costs one more ray per fixture; 4 is clean and "
				"cheaper than 0. 0 = the old way (fixtures share the march steps - the air around them fries)." );
			ImGui::EndDisabled();
			ImGui::EndDisabled();

			CvarSliderF( "Flashlight Beam", r_volFlashlightScale, 0.0f, 2.0f, "%.2f", "Brightness of your own flashlight beam (and muzzle flashes) in the haze. The beam starts "
				"at your eyes, so it fogs the view more than any other light; 0 = the flashlight lights surfaces "
				"but never the air." );
			CvarSliderF( "AO Intensity With Haze", r_volAoIntensity, 0.0f, 3.0f, "%.2f", "Ambient-occlusion intensity used while Volumetric Lighting is on (when higher than the "
				"Ambient Occlusion group's own intensity). The haze adds light inside lit volumes and flattens "
				"contact shading; stronger AO puts the grounding back. Your AO settings are not changed - turn "
				"the haze off and they apply again. 0 = leave AO alone." );
			ImGui::EndDisabled();	// volumetrics off

			// Emissive lights (emissive mode, r_rtEmissiveLighting; docs/rtx-light-editor.md): a map's authored setup
			// (emissive/<map>.cfg) turns its glowing fixtures into real area lights and drops the placed lights they replace.
			// The campaign maps up to Enpro Plant ship a setup (mars_city1/2, mc_underground, admin, alphalabs1-4, enpro);
			// later maps are unchanged. The mode lights through ReSTIR DI, so it acts in the Path Tracing preset; not
			// preset-owned, the full tuning is in Debugging > Ray Tracing > RT Emitters.
			ImGui::Spacing();
			CvarCheckbox( "Emissive Lights - maps up to Enpro (EXPERIMENTAL)", r_rtEmissiveLighting, "The light fixtures' glowing "
				"surfaces (ceiling panels, tubes, screens) light the room themselves, as real area lights with soft shadows, "
				"replacing the invisible point lights the map placed under them. The campaign maps up to Enpro Plant have this "
				"set up so far (Mars City through Alpha Labs and Enpro); later maps are unchanged. Experimental: the look "
				"differs from the stock game. Takes effect with the Path Tracing preset (Vulkan + ray-tracing GPU)." );
			if ( rtCapable && r_rtEmissiveLighting.GetBool() && !( r_rtReStirDI.GetBool() && r_rtReStirDIApply.GetBool() ) ) {
				ImGui::TextDisabled( "  (takes effect with the Path Tracing preset)" );
			}

			ImGui::EndDisabled();	// !rtCapable
		}
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_PostProcess()
{
	if ( BeginSettingsGroup( "Post-Processing" ) ) {
		DrawOptions( postProcessOptions, IM_ARRAYSIZE( postProcessOptions ) );
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_Particles()
{
	if ( BeginSettingsGroup( "Particles & Smoke" ) ) {
		DrawOptions( particleOptions, IM_ARRAYSIZE( particleOptions ) );
		EndSettingsGroup();
	}
}

// Antialiasing group: hardware MSAA + one effective post-AA selector under one
// "Antialiasing" header. Drawn OUTSIDE the enhancement-gated block so hardware MSAA stays
// usable on the legacy backend; the post part is opengl3/Vulkan-only and greys out on the
// legacy renderer. The selector mirrors the classic System-menu AA row: ONE choice —
// Off / FXAA / SMAA / FSR2 / DLSS (VK) — even though three cvars sit underneath (a temporal
// upscaler wins at the resolve; r_rhiAA is kept as the GL3 / dispatch-failure fallback).
// Apply one effective AA selection to the archived truth. Shared by the classic menu's
// dudeAA command and the ImGui Antialiasing dropdown: 0-2 = r_rhiAA (both upscalers off),
// 3 = FSR2, 4 = DLSS (docs/dlss.md). FSR2 and DLSS exclude each other: picking one turns the
// other off. r_rhiAA is left untouched by 3 / 4 — it is bypassed while an upscaler runs and is
// the GL3 / dispatch-failure fallback, so switching back restores the previous post AA.
static void Com_ApplyDudeAA( int v )
{
	if ( v >= 4 ) {
		r_fsr.SetBool( false );
		r_dlss.SetBool( true );
		return;
	}
	r_dlss.SetBool( false );
	if ( v == 3 ) {
		r_fsr.SetBool( true );
		return;
	}
	r_fsr.SetBool( false );
	r_rhiAA.SetInteger( idMath::ClampInt( 0, 2, v ) );
}

// DLSS: true once the AA list asked NVIDIA's runtime this session (opening the list, or DLSS chosen). The DLSS
// section offers the library download only then, so opening the menu alone never starts NVIDIA's runtime.
static bool s_dlssAskedInMenu = false;

static void DrawGroup_Antialiasing()
{
	if ( BeginSettingsGroup( "Antialiasing & Upscaling" ) ) {
		// Hardware MSAA (r_multiSamples) — works on every backend, needs a renderer restart
		// (Apply in the restart bar at the top of the tab).
		static const char* msaaLevels[] = { "No Antialiasing", "2x", "4x", "8x", "16x" };
		int msaa = r_multiSamples.GetInteger();
		int msaaModeIndex = Min( 4, ( msaa > 1 ) ? idMath::ILog2( msaa ) : 0 );
		ImGui::SetNextItemWidth( 220.0f );
		if ( ImGui::SliderInt( "Hardware MSAA", &msaaModeIndex, 0, 4, msaaLevels[msaaModeIndex], ImGuiSliderFlags_NoInput ) ) {
			msaa = ( msaaModeIndex > 0 ) ? ( 1 << msaaModeIndex ) : 0;
			r_multiSamples.SetInteger( msaa );
		}
		AddCVarOptionTooltips( r_multiSamples, "Hardware multisample antialiasing applied across the whole 3D "
			"scene (the entire framebuffer), which makes it by far the most GPU-expensive antialiasing option "
			"here - much heavier than the post-process FXAA/SMAA below. It smooths geometry edges only, not "
			"specular/normal-map shimmer. Needs a renderer restart to change (Apply in the restart bar at the top of the tab); "
			"not all GPUs/drivers support every mode, especially 16x." );
		CvarResetButton( r_multiSamples );
		RestartMark();

		// Post AA — ONE effective selection (mirrors the classic System-menu AA row, which
		// lists Off / FXAA / SMAA / FSR2). opengl3/Vulkan only, so it greys out on the legacy
		// backend; the FSR2 and DLSS entries only exist on Vulkan. Underneath, FSR2 is r_fsr and
		// DLSS r_dlss - never both (Com_ApplyDudeAA) - with r_rhiAA kept as the GL3 / fallback
		// post AA (bypassed while an upscaler runs, restored when switching back).
		const bool isVulkan = glConfig.rhiBackend && !glConfig.coreProfile;
		ImGui::BeginDisabled( !R_BackendSupportsEnhancements() );
		int aa = idMath::ClampInt( 0, 2, r_rhiAA.GetInteger() );
		if ( isVulkan && r_dlss.GetBool() ) {
			aa = 4;
		} else if ( isVulkan && r_fsr.GetBool() ) {
			aa = 3;
		}
		static const char *aaNames[5] = {
			"Off", "FXAA (fast, damps shimmer)", "SMAA (sharpest edges)",
			"FSR2 (AMD temporal AA + upscaling)", "DLSS (NVIDIA temporal AA + upscaling)"
		};
		ImGui::SetNextItemWidth( 220.0f );
		if ( ImGui::BeginCombo( "Post Antialiasing", aaNames[aa] ) ) {
			// DLSS availability is asked only while the list is open (or DLSS is already chosen): the
			// first ask starts NVIDIA's runtime, and on other GPUs answers no at once
			// DLSS here is Super Resolution: greyed without NVIDIA's library. Ray Reconstruction (the driver's built-in
			// library) has its own switch below and needs no entry here
			rhi::RHI *rhiBackend = isVulkan ? rhi::GetRHI() : NULL;
			const bool dlssOk = rhiBackend != NULL && rhiBackend->DlssAvailable();
			s_dlssAskedInMenu = isVulkan;		// NVIDIA's runtime has been asked: the DLSS section may offer the download
			const bool dlssFetchable = !dlssOk && DlssDownload_CanOffer();
			const int count = isVulkan ? 5 : 3;
			for ( int i = 0; i < count; i++ ) {
				const bool unavailable = ( i == 4 && !dlssOk );
				const char *label = unavailable ? ( dlssFetchable ? "DLSS (needs NVIDIA's library - Download button below)"
					: "DLSS (not available on this system)" ) : aaNames[i];
				if ( ImGui::Selectable( label, aa == i, unavailable ? ImGuiSelectableFlags_Disabled : 0 ) ) {
					aa = i;
					Com_ApplyDudeAA( aa );
				}
				if ( unavailable ) {
					AddTooltip( "DLSS needs an NVIDIA RTX GPU on Vulkan, the NVIDIA driver's NGX runtime "
						"(" DLSS_MENU_CORE_NAME "), and NVIDIA's DLSS library (" DLSS_MENU_DLSS_NAME ", from "
						"NVIDIA's DLSS SDK) placed next to the dude executable. DUDE does not ship it. The console "
						"says which part is missing. Ray Reconstruction (Path Tracing tier) is built into the NVIDIA "
						"driver and has its own switch below. (docs/dlss.md)" );
				}
				if ( aa == i ) {
					ImGui::SetItemDefaultFocus();
				}
			}
			ImGui::EndCombo();
		}
		AddTooltip( "Post antialiasing over the finished 3D view, on top of (and independent from) "
			"the hardware MSAA above; one effective choice. FXAA is one cheap pass whose subpixel "
			"smoothing also damps the specular/normal-map shimmer MSAA can't touch, at a slight "
			"overall softening. SMAA reconstructs edges much more precisely and leaves texture detail "
			"sharp, but does not treat shimmer. FSR2 and DLSS (Vulkan only, non-vanilla) are temporal: "
			"they accumulate jittered frames, which resolves the shimmer structurally, and can render "
			"the 3D scene below display resolution and upscale it. FSR2 is AMD's and runs on any GPU "
			"(~1.7 ms at 1440p native); DLSS is NVIDIA's, RTX only (~1.3 ms at 1440p native on a "
			"3080 Ti). Only one runs at a time. Both auto-enable motion vectors + sub-pixel jitter and "
			"keep your SMAA/FXAA choice as the fallback where they can't run. HUD and menus are never "
			"affected. (docs/fsr-temporal-pipeline.md, docs/dlss.md)" );
		// what actually resolves the 3D view this frame (the fallbacks and Ray Reconstruction can differ from the list)
		if ( isVulkan ) {
			const temporalUpscaler_t tu = R_TemporalUpscaler();
			static const char *postNames[3] = { "no antialiasing", "FXAA", "SMAA" };
			const char *running = ( tu == TU_DLSS ) ? ( R_DlssRRFrame() ? "DLSS Ray Reconstruction" : "DLSS Super Resolution" )
				: ( tu == TU_FSR2 ) ? "FSR2" : postNames[ idMath::ClampInt( 0, 2, r_rhiAA.GetInteger() ) ];
			int rw = 0, rh = 0;
			R_FsrWorldSize( rw, rh );
			if ( tu == TU_NONE || ( rw == glConfig.vidWidth && rh == glConfig.vidHeight ) ) {
				ImGui::TextDisabled( "Now running: %s, at %d x %d", running, glConfig.vidWidth, glConfig.vidHeight );
			} else {
				ImGui::TextDisabled( "Now running: %s, %d x %d upscaled to %d x %d", running, rw, rh, glConfig.vidWidth, glConfig.vidHeight );
			}
		}

		// Strength drives FXAA's subpixel term (the part that actually chases shimmer): 0 =
		// edge-only FXAA (sharpest), higher = more subpixel smoothing at some texture softening.
		ImGui::BeginDisabled( aa != 1 );
		float fxaaStrength = r_fxaaStrength.GetFloat();
		ImGui::SetNextItemWidth( 220.0f );
		if ( ImGui::SliderFloat( "FXAA Strength", &fxaaStrength, 0.0f, 1.0f, "%.2f" ) ) {
			r_fxaaStrength.SetFloat( fxaaStrength );
		}
		AddTooltip( "How aggressively FXAA smooths subpixel detail. 0 antialiases edges only (sharpest, "
			"least shimmer reduction); higher values blend fine subpixel detail toward its neighbourhood, "
			"cutting more of the specular/normal-map crawl but softening textures slightly. ~0.75 is a "
			"good balance." );
		CvarResetButton( r_fxaaStrength );
		ImGui::EndDisabled();	// FXAA strength gate

		// FSR2 sub-options — only meaningful while FSR2 TAA is the selection above.
		{
			ImGui::SeparatorText( "FSR2" );
			ImGui::BeginDisabled( aa != 3 );
			// upscaling (was its own Upscaling group above the preset row): the 3D scene renders at a fraction of the
			// display size and FSR2 upscales it (docs/fsr-temporal-pipeline.md); live, the targets rebuild next frame
			const float scale = r_renderScale.GetFloat();
			// The quality levels are render scales (the AMD naming, plus Ultra Quality at 75%); any
			// other value reads back as Custom, and picking Custom keeps the current scale and frees
			// the slider. Detection is per frame from the live cvar, so console changes show up too.
			static const char* qualityItems =
				"Native AA (100%)\0Ultra Quality (75%)\0Quality (67%)\0Balanced (59%)\0Performance (50%)\0Custom\0";
			static const float qualityScales[] = { 1.0f, 0.75f, 0.67f, 0.59f, 0.5f };
			static bool customMode = false;
			int detected = 5;		// Custom
			for ( int i = 0; i < 5; i++ ) {
				if ( idMath::Fabs( scale - qualityScales[i] ) < 0.005f ) {
					detected = i;
					break;
				}
			}
			int sel = customMode ? 5 : detected;
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::Combo( "FSR2 Quality", &sel, qualityItems ) ) {
				if ( sel < 5 ) {
					customMode = false;
					r_renderScale.SetFloat( qualityScales[sel] );
				} else {
					customMode = true;
				}
			}
			AddTooltip( "How much of the display resolution the 3D scene is rendered at before FSR2 "
				"upscales it. Native AA renders every pixel (FSR2 acts as temporal antialiasing only). "
				"Ultra Quality 75%, Quality 67%, Balanced 59% and Performance 50% render fewer pixels - "
				"at 67% roughly 45% of them - and every screen-space and ray-traced pass (reflections, "
				"GI, ambient occlusion, volumetrics, soft shadows) gets cheaper by about that much, so "
				"this is the biggest single frame-rate lever on the Path Tracing tier. The HUD, "
				"menus, film grain and chromatic aberration always stay at full display resolution. "
				"Custom keeps whatever scale is set and unlocks the slider below. (r_renderScale)" );

			ImGui::BeginDisabled( !( customMode || detected == 5 ) );
			float custom = scale;
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::SliderFloat( "Render Scale", &custom, 0.5f, 1.0f, "%.2f" ) ) {
				r_renderScale.SetFloat( custom );
			}
			AddTooltip( "The render scale directly, 0.50 - 1.00 of the display size per axis. "
				"Only editable with Custom selected above. (r_renderScale)" );
			CvarResetButton( r_renderScale );
			ImGui::EndDisabled();	// custom slider gate

			// what the scene actually renders at, for the current window
			{
				const int dw = glConfig.vidWidth, dh = glConfig.vidHeight;
				const float s = idMath::ClampFloat( 0.5f, 1.0f, scale );
				const int rw = ( s < 0.999f ) ? Max( 1, (int)floorf( (float)dw * s + 0.5f ) ) : dw;
				const int rh = ( s < 0.999f ) ? Max( 1, (int)floorf( (float)dh * s + 0.5f ) ) : dh;
				if ( rw == dw && rh == dh ) {
					ImGui::TextDisabled( "Renders at %d x %d (native)", dw, dh );
				} else {
					ImGui::TextDisabled( "Renders at %d x %d, upscaled to %d x %d", rw, rh, dw, dh );
				}
			}

			// The sharpening knob mirrored here for convenience: it is the SAME setting as under
			// Antialiasing (both read and write r_fsrSharpness), because FSR2's RCAS pass runs on the
			// upscaled image in every mode -- a lower render scale softens more, so this is the knob
			// to reach for right after picking a quality level.

			float sharp = r_fsrSharpness.GetFloat();
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::SliderFloat( "RCAS Sharpness", &sharp, 0.0f, 1.0f, "%.2f" ) ) {
				r_fsrSharpness.SetFloat( sharp );
			}
			AddTooltip( "FSR2's built-in sharpening pass, countering the slight softening of any "
				"temporal accumulation. 0 disables the pass. (r_fsrSharpness)" );
			CvarResetButton( r_fsrSharpness );
			CvarCheckbox( "Reactive Mask", r_fsrReactive, "Deghosts additive/translucent content (particles, muzzle flashes, GUI "
				"screens): an opaque-only snapshot is compared against the final frame, and where "
				"they diverge FSR2 trusts its history less. Leave on. (r_fsrReactive)" );
			{
				ImGui::BeginDisabled( !r_fsrReactive.GetBool() );
				float rs = r_fsrReactiveScale.GetFloat();
				ImGui::SetNextItemWidth( 220.0f );
				if ( ImGui::SliderFloat( "Reactive Strength", &rs, 0.0f, 2.0f, "%.2f" ) ) {
					r_fsrReactiveScale.SetFloat( rs );
				}
				AddTooltip( "Higher = less ghosting on particles but more shimmer on them. "
					"(r_fsrReactiveScale)" );
				CvarResetButton( r_fsrReactiveScale );
				ImGui::EndDisabled();
			}
			ImGui::EndDisabled();	// aa != 3 (FSR2 not selected)
		}

		// DLSS sub-options (docs/dlss.md) — only meaningful while DLSS is the selection above.
		if ( isVulkan ) {
			ImGui::SeparatorText( "DLSS" );
			// DLSS Super Resolution: everything here needs NVIDIA's library (asked only while DLSS is the selection, so the
			// menu never starts NVIDIA's runtime just by opening)
			rhi::RHI *srBackend = ( aa == 4 ) ? rhi::GetRHI() : NULL;
			const bool srOk = srBackend != NULL && srBackend->DlssAvailable();
			if ( aa == 4 && !srOk ) {
				// an older config (or the console) can leave r_dlss 1 without the library: say what actually runs
				ImGui::TextColored( ImVec4( 1.0f, 0.6f, 0.3f, 1.0f ), r_fsr.GetBool()
					? "DLSS is not available on this system - FSR2 runs instead (see the console)."
					: "DLSS is not available on this system - pick another option above (see the console)." );
			}
			// NVIDIA's model library, fetched on the player's click (docs/dlss.md, "Downloading the library"); offered only
			// once the runtime was asked (the AA list opened or DLSS chosen) and it reports the library as the only gap
			const dlssDownloadState_t dlState = DlssDownload_State();
			if ( dlState != DLSSDL_IDLE ) {
				const bool bad = ( dlState == DLSSDL_FAILED );
				ImGui::TextColored( bad ? ImVec4( 1.0f, 0.6f, 0.3f, 1.0f ) : ImVec4( 0.6f, 0.9f, 0.6f, 1.0f ), "%s", DlssDownload_StatusText() );
			}
			if ( ( s_dlssAskedInMenu || aa == 4 ) && !srOk && dlState != DLSSDL_RUNNING && DlssDownload_CanOffer() ) {
				ImGui::TextWrapped( "DLSS needs NVIDIA's DLSS library (%s), which DUDE cannot include.", DlssDownload_FileName() );
				if ( ImGui::Button( "Download NVIDIA's DLSS library (59 MB)" ) ) {
					DlssDownload_Start();
				}
				AddTooltip( va( "Downloads %s from NVIDIA's official DLSS repository (github.com/NVIDIA/DLSS, release "
					"v310.9.16 = DLSS 4.5), checks it against a known SHA-256 checksum and places it next to the executable "
					"(%s). DLSS then becomes available without restarting. The file is NVIDIA's, under the NVIDIA RTX SDKs "
					"licence (LICENSE.txt in that repository). Clicking is your consent to the download. "
					"(dlssDownload in the console does the same; com_allowModDownload 0 turns downloads off)",
					DlssDownload_FileName(), DlssDownload_TargetDir() ) );
			}
			ImGui::BeginDisabled( aa != 4 || !srOk );
			int mode = idMath::ClampInt( 0, 5, r_dlssMode.GetInteger() );
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::Combo( "DLSS Mode", &mode, "DLAA (native)\0Quality (67%)\0Balanced (58%)\0Performance (50%)\0"
					"Ultra Performance (33%)\0Custom (Render Scale)\0" ) ) {
				r_dlssMode.SetInteger( mode );
			}
			AddTooltip( "How much of the display resolution the 3D scene is rendered at before DLSS "
				"upscales it. DLAA renders every pixel (DLSS acts as temporal antialiasing only). Quality, "
				"Balanced, Performance and Ultra Performance render at the size NVIDIA's library recommends "
				"for the mode. Custom renders at the Render Scale below (0.50 - 1.00; 0.75 = 1080p at 1440p), "
				"the same setting FSR2 uses. Every screen-space and ray-traced pass gets cheaper with fewer "
				"pixels; the HUD, menus, film grain and chromatic aberration stay at full resolution. "
				"(r_dlssMode)" );
			CvarResetButton( r_dlssMode );

			ImGui::BeginDisabled( mode != 5 );
			float dlssScale = r_renderScale.GetFloat();
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::SliderFloat( "Render Scale##dlss", &dlssScale, 0.5f, 1.0f, "%.2f" ) ) {
				r_renderScale.SetFloat( dlssScale );
			}
			AddTooltip( "The render scale for DLSS Custom, 0.50 - 1.00 of the display size per axis. "
				"Shared with FSR2's Render Scale. Only editable with Custom selected above. (r_renderScale)" );
			CvarResetButton( r_renderScale );
			ImGui::EndDisabled();	// custom slider gate

			int model = idMath::ClampInt( 0, 3, r_dlssPreset.GetInteger() );
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::Combo( "DLSS Model", &model, "Auto\0K (transformer)\0L (DLSS 4.5, sharpest)\0M (DLSS 4.5)\0" ) ) {
				r_dlssPreset.SetInteger( model );
			}
			AddTooltip( "Which of NVIDIA's DLSS models resolves the image. Auto picks K for every mode on RTX "
				"20 and 30 cards, where the DLSS 4.5 models cost about twice as much; on RTX 40 and newer it "
				"lets NVIDIA's library choose per mode (K for DLAA / Quality / Balanced, M for Performance, L "
				"for Ultra Performance). L and M keep more detail and ghost less at low render scales. "
				"(r_dlssPreset)" );
			CvarResetButton( r_dlssPreset );

			ImGui::EndDisabled();	// DLSS Super Resolution not selected / unavailable

			// DLSS Ray Reconstruction (docs/dlss-ray-reconstruction.md): its own switch, independent of the list above. On
			// the Path Tracing tier it replaces NRD and whichever upscaler is selected; the driver ships it, so it needs no
			// player file. It greys out (with the reason) wherever it cannot run, and the frame then uses the selection
			// above (the same checks r_dlssRR reports in the console). The presets never set it
			ImGui::SeparatorText( "Ray Reconstruction (Path Tracing)" );
			{
				const char *rrWhy = NULL;
				rhi::RHI *rrBackend = rhi::GetRHI();
				if ( !r_rtReStirDI.GetBool() || !r_rtReStirDIApply.GetBool() ) {
					rrWhy = "needs the Path Tracing lighting tier";
				} else if ( rrBackend == NULL || !rrBackend->RayReconstructionAvailable() ) {
					rrWhy = "not available on this GPU / driver (see the console)";
				}
				bool rrOn = r_dlssRR.GetBool();
				ImGui::BeginDisabled( rrWhy != NULL );	// greyed (ticked or not, with its mode / model) wherever it cannot run: it is inert there
				if ( ImGui::Checkbox( "Ray Reconstruction", &rrOn ) ) {
					r_dlssRR.SetBool( rrOn );
				}
				AddTooltip( "NVIDIA's Ray Reconstruction denoises and upscales the path-traced lighting in one pass, "
					"instead of DUDE's denoiser (NRD) followed by the upscaler selected above. Steadier, sharper lighting: "
					"less noise on moving objects and less lag behind the flashlight. It costs more GPU time: about 6 ms "
					"at 1440p Quality on an RTX 3080 Ti with the default model, replacing about 3 ms. Path Tracing tier "
					"only; built into the NVIDIA driver (620 and newer), no extra file needed. Other tiers keep the "
					"selection above. (r_dlssRR)" );
				CvarResetButton( r_dlssRR );
				if ( rrOn ) {
					// the render size: DLSS's own Mode while DLSS Super Resolution is the selection, else this one (the same cvar)
					if ( aa == 4 && srOk ) {
						ImGui::TextDisabled( "Render size: the DLSS Mode above" );
					} else {
						int rrMode = idMath::ClampInt( 0, 5, r_dlssMode.GetInteger() );
						ImGui::SetNextItemWidth( 220.0f );
						if ( ImGui::Combo( "Ray Reconstruction Mode", &rrMode, "DLAA (native)\0Quality\0Balanced\0Performance\0"
								"Ultra Performance\0Custom (Render Scale)\0" ) ) {
							r_dlssMode.SetInteger( rrMode );
						}
						AddTooltip( "How much of the display resolution the 3D scene is rendered at before Ray Reconstruction "
							"upscales it. DLAA renders every pixel; the others render at the size NVIDIA's library recommends "
							"for the mode; Custom uses the Render Scale (shared with FSR2 and DLSS). Shared with DLSS Mode. "
							"(r_dlssMode)" );
						CvarResetButton( r_dlssMode );
						if ( rrMode == 5 ) {
							float rrScale = r_renderScale.GetFloat();
							ImGui::SetNextItemWidth( 220.0f );
							if ( ImGui::SliderFloat( "Render Scale##rr", &rrScale, 0.5f, 1.0f, "%.2f" ) ) {
								r_renderScale.SetFloat( rrScale );
							}
							AddTooltip( "The render scale for Custom, 0.50 - 1.00 of the display size per axis. Shared with "
								"FSR2 and DLSS. (r_renderScale)" );
							CvarResetButton( r_renderScale );
						}
					}
					int rrModel = idMath::ClampInt( 0, 3, r_dlssRRPreset.GetInteger() );
					ImGui::SetNextItemWidth( 220.0f );
					if ( ImGui::Combo( "Ray Reconstruction Model", &rrModel, "Default\0D\0E\0F\0" ) ) {
						r_dlssRRPreset.SetInteger( rrModel );
					}
					AddTooltip( "Which of NVIDIA's Ray Reconstruction models runs. Default lets NVIDIA's library choose. "
						"The models differ in cost and detail; r_vkGpuTime 2 shows the cost on the dlss.rr line. "
						"(r_dlssRRPreset)" );
					CvarResetButton( r_dlssRRPreset );
				}
				ImGui::EndDisabled();	// Ray Reconstruction cannot run here
				if ( rrWhy != NULL ) {
					if ( r_dlssRR.GetBool() ) {
						ImGui::TextColored( ImVec4( 1.0f, 0.6f, 0.3f, 1.0f ), "Ray Reconstruction is on but inactive: %s.", rrWhy );
					} else {
						ImGui::TextDisabled( "Ray Reconstruction %s.", rrWhy );
					}
				}
			}

			// Texture mip bias, shared by both upscalers (docs/upscale-mip-bias.md)
			ImGui::SeparatorText( "Upscaler Texture Detail" );
			ImGui::BeginDisabled( aa != 3 && aa != 4 );
			bool mipBias = r_upscaleMipBias.GetBool();
			if ( ImGui::Checkbox( "Sharper Textures (Mip Bias)", &mipBias ) ) {
				r_upscaleMipBias.SetBool( mipBias );
			}
			AddTooltip( "While FSR2 or DLSS resolves the 3D view, world textures pick a more detailed mipmap "
				"level: log2(render / display width) - 1, the bias AMD and NVIDIA recommend (-1.0 at native, "
				"-1.42 at Render Scale 0.75, -2.0 at 0.5). Without it, textures keep the detail of the lower "
				"render resolution, so they look soft after upscaling. It adds real texture detail, unlike "
				"FSR2's RCAS sharpening, which only raises contrast - you may want less RCAS with it on. Very "
				"fine, high-contrast patterns (grates, text) can shimmer more; raise the offset below to ease "
				"it. The HUD and menus are never affected. (r_upscaleMipBias)" );
			CvarResetButton( r_upscaleMipBias );

			ImGui::BeginDisabled( !mipBias );
			float biasOffset = r_upscaleMipBiasOffset.GetFloat();
			ImGui::SetNextItemWidth( 220.0f );
			if ( ImGui::SliderFloat( "Mip Bias Offset", &biasOffset, -1.0f, 1.0f, "%+.2f" ) ) {
				r_upscaleMipBiasOffset.SetFloat( biasOffset );
			}
			AddTooltip( "Added to the recommended bias. Positive = softer (eases shimmer on fine patterns), "
				"negative = sharper. The total stays between -3 and 0. (r_upscaleMipBiasOffset)" );
			CvarResetButton( r_upscaleMipBiasOffset );
			ImGui::EndDisabled();	// !mipBias

			// the bias the upscaled view actually uses this frame (same formula as R_SetupProjection)
			if ( mipBias && R_TemporalUpscaler() != TU_NONE && glConfig.vidWidth > 0 ) {
				int rw = 0, rh = 0;
				R_FsrWorldSize( rw, rh );
				if ( rw > 0 ) {
					const float bias = idMath::ClampFloat( -3.0f, 0.0f,
						log2f( (float)rw / (float)glConfig.vidWidth ) - 1.0f + r_upscaleMipBiasOffset.GetFloat() );
					ImGui::TextDisabled( "Texture mip bias now: %.2f", bias );
				}
			}
			ImGui::EndDisabled();	// neither upscaler selected
		}
		ImGui::EndDisabled();	// post-process supported gate
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_AmbientOcclusion()
{
	// Ambient Occlusion & GI (DUDE Phase 3.5 + docs/rtx-rtao.md H4 + docs/rtx-rtgi.md H6). One technique at a time:
	// RT AO replaces the screen-space GTAO, RT GI replaces both (one NRD denoiser; GI grounds the scene itself). The
	// picker sets r_ssao / r_rtao / r_rtgi the way the presets do; only the chosen technique's knobs show below it.
	// The fine tuning lives in the Debugging tab. Read live by the renderer (no restart).
	if ( BeginSettingsGroup( "Ambient Occlusion & GI" ) ) {
		const bool rtCapable = R_SupportsRayTracing();
		enum { AO_OFF, AO_SSAO, AO_RTAO, AO_RTGI };
		const int tech = r_rtgi.GetBool() ? AO_RTGI
			: ( r_ssao.GetBool() && r_rtao.GetBool() ) ? AO_RTAO
			: r_ssao.GetBool() ? AO_SSAO : AO_OFF;
		static const char *techNames[] = { "Off", "SSAO (GTAO)", "RT Ambient Occlusion", "RT Global Illumination" };
		static const char *techTips[] = {
			"No ambient occlusion and no global illumination: Doom 3's flat ambient (vanilla).",
			"Screen-space ambient occlusion (GTAO): darkens creases, corners and contact "
			"points in the ambient light only, so models look grounded instead of flat/plastic. It "
			"never touches direct/dynamic lights, so it stays correct as lighting changes. Tuning "
			"sliders are in the Debugging tab. Non-vanilla; opengl3 only.",
			"Replace the screen-space occlusion above with one traced hemisphere ray per "
				"pixel against the real scene, denoised across frames: contact shading from geometry "
				"that is off-screen or behind the camera, no screen-edge artifacts, and cheaper than "
				"the full-resolution march at the top tiers. Has its OWN Intensity below (neutral "
				"1.0 — the traced result needs no boost); the sampling controls above "
				"(Directions/Steps/Resolution, Depth-Mip) are screen-space-only and stop mattering. "
				"Needs Motion Vectors or FSR on for the denoiser; enabling it builds the ray-tracing "
				"scene for the map. Vulkan + RT hardware only.",
			"One traced bounce of indirect light, denoised: surfaces are lit by the colour "
				"bouncing off everything around them (a red panel tints the nearby grey wall), and dark "
				"corners fill in softly the way real light does - which Doom 3 never computed. REPLACES both "
				"RT Ambient Occlusion AND screen-space SSAO while on - it grounds the scene with real "
				"one-bounce occlusion + bounce light, so no separate AO pass runs. Needs Motion Vectors or "
				"FSR on for the denoiser, and builds the ray-tracing scene. NON-VANILLA look - lifts blacks "
				"in lit rooms. Vulkan + RT only.",
		};
		ImGui::SetNextItemWidth( 260.0f );
		if ( ImGui::BeginCombo( "Technique##aogi", techNames[tech] ) ) {
			for ( int t = AO_OFF; t <= AO_RTGI; t++ ) {
				const bool needsRt = ( t == AO_RTAO || t == AO_RTGI );
				const ImGuiSelectableFlags fl = ( needsRt && !rtCapable ) ? ImGuiSelectableFlags_Disabled : 0;
				if ( ImGui::Selectable( needsRt && !rtCapable ? va( "%s (needs Vulkan + RT GPU)", techNames[t] ) : techNames[t], t == tech, fl ) ) {
					r_ssao.SetBool( t != AO_OFF );
					r_rtao.SetBool( t == AO_RTAO );
					r_rtgi.SetBool( t == AO_RTGI );
				}
				AddTooltip( techTips[t] );
			}
			ImGui::EndCombo();
		}
		CvarTipNamed( "r_ssao / r_rtao / r_rtgi", techTips[tech] );

		if ( tech == AO_SSAO ) {
			const float ssaoResStops[]  = { 0.5f, 0.667f, 0.75f, 0.8f, 1.0f };
			const char *ssaoResLabels[] = { "Half (1/2)", "Two-thirds (2/3)", "Three-quarter (3/4)", "Four-fifths (4/5)", "Full" };
			CvarStopsSliderF( "Resolution", r_ssaoResScale, ssaoResStops, ssaoResLabels, IM_ARRAYSIZE( ssaoResStops ),
				"Resolution the AO buffer is computed at, as a fraction of the screen. Half is "
			"~4x cheaper and a little softer; Full is sharpest and most expensive; 3/4 and 4/5 sit "
			"between. Lower this first if SSAO costs too much." );

			CvarCheckbox( "Temporal Accumulation", r_ssaoTemporal, "Blend AO across frames (reprojected as the camera moves) instead of recomputing "
			"it fresh each frame. Smooths the AO and lets the Directions/Steps run lower for the same "
			"look, so it's cheaper on weaker GPUs. Ghosting on fast motion is clamped automatically; "
			"the Feedback strength lives in the Debugging tab. Non-vanilla; opengl3 only." );

			CvarCheckbox( "Depth-Mip Acceleration", r_ssaoDepthMip, "Speed up the AO horizon search by reading a prefiltered depth mip chain: far "
			"samples read a coarser, cache-friendly copy of the depth buffer instead of scattering "
			"across full-resolution depth. Big win at a wide radius (~40% cheaper AO here). "
			"Trade-off: a faint dark halo can appear around object silhouettes, since one coarse "
			"depth texel can't represent both surfaces at an edge. Off = the exact full-resolution "
			"depth march (most accurate, most expensive). Recommended on. Non-vanilla; opengl3/Vulkan." );
		} else if ( tech == AO_RTAO ) {
			CvarSliderF( "Intensity##rtao", r_rtaoIntensity, 0.0f, 4.0f, "%.2f", "RTAO strength. The traced occlusion is already physically grounded, so the "
			"neutral 1.00 default shows it as-is — unlike the screen-space Intensity (1.2), "
			"which compensates for the march and applies only when RTAO is off. Raise for "
			"deeper creases, lower to soften." );

			const float rtaoResStops[]  = { 0.5f, 0.667f, 0.75f, 0.8f, 1.0f };
			const char *rtaoResLabels[] = { "Half (1/2)", "Two-thirds (2/3)", "Three-quarter (3/4)", "Four-fifths (4/5)", "Full" };
			CvarStopsSliderF( "Resolution##rtao", r_rtaoResScale, rtaoResStops, rtaoResLabels, IM_ARRAYSIZE( rtaoResStops ),
				"Resolution RTAO runs its rays AND the NRD denoiser at, as a fraction of the "
			"screen; the occlusion is upscaled to full res. The denoiser is the bulk of RTAO's "
			"cost, so Three-quarter is ~a third cheaper and Half ~two-thirds cheaper for little "
			"visible change (AO is low-frequency). Lower this first if RTAO costs too much. "
			"Default Full; Path Tracing uses Three-quarter." );
		} else if ( tech == AO_RTGI ) {
			CvarSliderF( "Intensity##rtgi", r_rtgiIntensity, 0.0f, 4.0f, "%.2f", "Strength of the bounced light added to the scene. 1.00 is the physical one-bounce "
			"result; raise for punchier colour bleed, lower for a subtle fill." );

			// r_rtgiAmbient: what Doom 3's ambient lights (the mappers' fill - hell's walls) do once GI is on
			{
				int sel = idMath::ClampInt( 0, 3, r_rtgiAmbient.GetInteger() );
				if ( ImGui::Combo( "Ambient Lights##rtgi", &sel, "Replace (GI only)\0Floor (vanilla fill where GI is dark)\0Fold into GI bounce\0Floor + Fold\0" ) ) {
					r_rtgiAmbient.SetInteger( sel );
				}
				AddTooltip( "What Doom 3's ambient lights - the flat fill mappers use to keep areas readable, like hell's walls - "
					"do once GI is on.\n"
					"Replace: they draw nothing and GI stands in for them; dark where few real lights bounce.\n"
					"Floor: each adds only what the ray-traced lighting falls short of it - vanilla fill where GI is dark, "
					"nothing extra where GI is bright (no double-counting).\n"
					"Fold: they become sources of the GI bounce instead (no shadows) - their fill arrives bounced and "
					"ray-occluded, dimmer than vanilla.\n"
					"Floor + Fold: the floor, measured against a GI that already includes the folded fill. (r_rtgiAmbient)" );
			}

			CvarSliderF( "Fog Awareness##rtgi", r_rtgiFogAttenuate, 0.0f, 4.0f, "%.2f", "Fades the bounced light out with distance through fog, so GI stops washing out "
			"Doom 3's distance fog (the far haze reads thin without it). 1.00 is the physical amount; "
			"raise toward 4 for a stronger foggy look (needed where a map's fog distance is huge and "
			"1.00 is too subtle); 0.00 lets GI ignore fog (the old look). Only matters in foggy areas." );

			CvarCheckbox( "GI Shadows", r_rtgiShadow, "Trace one shadow ray at each bounce point toward the brightest light reaching it, so a "
			"light behind a thin wall stops leaking bounced light through it. One extra ray per pixel; off "
			"is a little cheaper but lets light bleed through walls." );
		}
		// explain the cases the picker itself can't
		if ( rtCapable && ( tech == AO_RTAO || tech == AO_RTGI ) && !( r_motionVectors.GetBool() || R_TemporalUpscaler() != TU_NONE ) ) {
			ImGui::TextDisabled( tech == AO_RTGI ? "  (GI needs Motion Vectors, FSR2 or DLSS on for the denoiser - showing raw grainy GI)"
			                                     : "  (needs Motion Vectors, FSR2 or DLSS on for the denoiser - using screen-space AO)" );
		}

		ImGui::Spacing();
		// Baked occlusion maps: independent of the technique above (works with it off). Inert unless a material ships
		// an occlusionmap stage, which no stock Doom 3 asset does. Strength sliders live in the Debugging tab.
		CvarCheckbox( "Baked Occlusion Maps", r_occlusionMaps, "Use per-material baked ambient-occlusion textures (the `occlusionmap` material "
			"stage) to darken creases in the ambient and direct-light diffuse, the same way SSAO "
			"does but from art-authored maps. Only affects materials that ship an occlusion map "
			"(no stock Doom 3 asset does, so this is inert on the base game and aimed at mods / "
			"custom art). Complements SSAO; strength sliders are in the Debugging tab. Non-vanilla; "
			"opengl3 only." );
		// a model's own baked AO (generated/aomaps) over its PBR sidecar's AO channel (RB_RHI_ModelAoOverSidecar);
		// inert without AO maps, and without sidecars (Graphics > Lighting > Per-Pixel PBR Textures) to override
		ImGui::BeginDisabled( !r_occlusionMaps.GetBool() || !r_pbrTextureMaps.GetBool() );
		CvarCheckbox( "Accurate Model Baked AO", r_pbrModelBakedAO, "On models (characters, monsters, props) that have both a PBR "
			"texture and their own baked AO map, take the ambient occlusion from the baked map, made from that exact "
			"model. The PBR texture's AO belongs to the texture: it is averaged over every model that shares it, or "
			"missing. Roughness and metalness still come from the PBR texture. Off: the PBR texture's AO everywhere. "
			"Needs Baked Occlusion Maps and Per-Pixel PBR Textures (Graphics > Lighting) on. (r_pbrModelBakedAO)" );
		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_Reflections()
{
	// Reflections (DUDE PBR Phase C.2, docs/ssr.md + docs/rtx-reflections.md). ONE group, no header master:
	// screen-space SSR and ray-traced reflections are independent techniques with their own switch inside (RT
	// owns every reflective pixel and the SSR march is skipped when it renders). Quality/perf stops here; the
	// fine tuning lives in the Debugging tab next to the PBR knobs.
	if ( BeginSettingsGroup( "Reflections" ) ) {
		// Screen-space SSR on/off (was the group-header master); its sub-controls below gray out with it.
		CvarCheckbox( "Screen Space Reflections", r_ssr, "Glossy and metallic surfaces (polished floors, bare metal - per the PBR material table) "
			"mirror the on-screen scene: fixtures, screens, characters. Being screen-space, off-screen objects "
			"can't appear and rays fade at the screen edges. Superseded by Ray-Traced Reflections below when "
			"that is on - it owns every reflective pixel and this march is skipped. Works with PBR shading on "
			"or off; tuning sliders are in the Debugging tab. Non-vanilla; opengl3 only." );
		ImGui::BeginDisabled( !r_ssr.GetBool() );
		// Resolution: discrete INTEGER-DIVISOR stops for the reflection buffer. Only 1/4, 1/2, Full —
		// fractional ratios (2/3, 3/4) make the reflection upscale beat into strobing/stripes (the
		// renderer snaps to these divisors regardless, docs/rtx-reflections.md RR7).
		const float ssrResStops[]  = { 0.25f, 0.5f, 1.0f };
		const char *ssrResLabels[] = { "Quarter (1/4)", "Half (1/2)", "Full" };
		CvarStopsSliderF( "Resolution##ssr", r_ssrResScale, ssrResStops, ssrResLabels, IM_ARRAYSIZE( ssrResStops ),
			"Resolution the reflection rays are marched at, as a fraction of the screen. "
			"The material response (Fresnel, gloss) always applies at full resolution, so lower "
			"stops only soften the reflected image — Half is ~4x cheaper and pairs well with "
			"Temporal Accumulation. Lower this first if reflections cost too much." );

		// Temporal accumulation: rotate the march jitter per frame and average the
		// results (reprojected by camera motion) so the grain resolves.
		CvarCheckbox( "Temporal Accumulation##ssr", r_ssrTemporal, "Blend reflections across frames (reprojected as the camera moves) instead of "
			"recomputing them fresh each frame. The march's grainy sparkle settles into a clean "
			"image; ghosting on fast motion is clamped automatically. The Feedback strength lives "
			"in the Debugging tab. Non-vanilla; opengl3 only." );

		// Hi-Z acceleration (docs/ssao-perf-optimization.md, r_ssrHiZ). A min-Z depth pyramid
		// lets the march leap provably-empty span instead of stepping it. Pure perf option —
		// reflections are pixel-identical. Marginal + scene-dependent, so default-off + opt-in;
		// leap aggressiveness is the dev cvar r_ssrHiZLevel.
		CvarCheckbox( "Hi-Z Acceleration##ssr", r_ssrHiZ, "Speed up the reflection ray-march by leaping over empty space with a depth "
			"pyramid instead of stepping through it. Reflections look identical — this is a pure "
			"performance option, no visual change. The gain is scene-dependent: a few percent on "
			"open / distant reflections, and essentially nothing on grazing reflective floors "
			"(where the rays hug the surface). Best left off on older GPUs. Non-vanilla; opengl3/Vulkan." );

		// Glass: baked room probes replace the generic env/gen* cubemap (docs/ssr.md).
		CvarCheckbox( "Glass Reflections##ssr", r_ssrGlassProbes, "Glass reflects a snapshot of the actual room (captured automatically the "
			"first time you enter an area, cached to disk) instead of Doom 3's generic blurry "
			"cubemap - panes mirror the real room at any viewing angle. Re-capture an area with "
			"the bakeGlassProbe console command; brightness slider in the Debugging tab. "
			"Non-vanilla; opengl3 only." );
		ImGui::EndDisabled();	// end SSR sub-controls (grayed with Screen Space Reflections)

		// Ray Tracing (RTX): ray-traced reflections in the SAME group, their own switch. RT is decoupled from
		// r_ssr (owns every reflective pixel; the SSR march is skipped when it renders), so its switch + knobs
		// stay live even with Screen Space Reflections off - Path Tracing runs RT with SSR off.
		// Gray out unless the prerequisites are met: VK + ray-query hardware and a built RT scene / TLAS
		// (r_rtSunShadows builds it; no longer needs r_ssr). Only Path Tracing turns the RT scene on, so
		// lower tiers read as unavailable.
		const bool rtCapable  = R_SupportsRayTracing();
		ImGui::SeparatorText( rtCapable ? "Ray Tracing (RTX)" : "Ray Tracing (RTX) - needs Vulkan + RT GPU" );
		const bool rtIsVulkan = rtCapable && glConfig.rhiBackend && !glConfig.coreProfile;
		const bool rtSceneOn  = r_rtSunShadows.GetBool();
		ImGui::BeginDisabled( !rtIsVulkan || !rtSceneOn );
		CvarCheckbox( "Ray-Traced Reflections", r_rtReflections, "Trace the scene to reflect the real room + monsters, including geometry off-screen "
			"or hidden from the camera that screen-space reflections can't show, and replace the glass "
			"cube reflections with the same. When on it OWNS every reflective pixel and the screen-space "
			"Reflections above are skipped entirely - no need to keep them on (Path Tracing turns them off). "
			"Needs the Vulkan backend + ray-query (RT) hardware. The Path Tracing tier; detailed tuning "
			"(temporal, jitter, blur, reflect monsters) is in the Debug tab's Ray-Traced Reflections group." );
		ImGui::EndDisabled();
		// explain the gray-out when the RT scene is the only thing missing (VK is already there)
		if ( rtIsVulkan && !rtSceneOn ) {
			ImGui::TextDisabled( "  (needs Ray-Traced Sun Shadows on to build the RT scene)" );
		}

		// RT reflection resolution (r_rtReflResScale): the RT trace runs at this fraction of the screen and is
		// temporally upscaled back to full. Discrete INTEGER-DIVISOR stops (Full/Half/Quarter) - fractional
		// ratios strobe the reflection. Sits under the RT toggle; the biggest single saving on the RT
		// reflection pass.
		const float rtResStops[]  = { 0.25f, 0.5f, 1.0f };
		const char *rtResLabels[] = { "Quarter (1/4)", "Half (1/2)", "Full" };
		ImGui::BeginDisabled( !rtIsVulkan || !rtSceneOn || !r_rtReflections.GetBool() );
		CvarStopsSliderF( "RT Reflection Resolution", r_rtReflResScale, rtResStops, rtResLabels, IM_ARRAYSIZE( rtResStops ),
			"Resolution the ray-traced reflection is traced at, then temporally upscaled to full. "
			"Half is ~4x cheaper on the reflection pass with a modest softening; Quarter cheaper still. "
			"The biggest single lever on RT reflection cost." );
		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

static void DrawEnhGroup_Shadows()
{
	// Shadows (DUDE Phase 3.5). The master switch on the group header greys the whole
	// group out when off, making it clear the sub-settings all take effect together.
	// Every value is read live by the renderer (no restart).
	if ( BeginSettingsGroup( "Shadows", &r_shadowMapping,
			"Soft shadow maps for projected/spot and point lights instead of hard "
			"stencil shadow volumes. While on, stencil shadows are fully off: lights without "
			"a shadow map (parallel, or out-of-budget point) render unshadowed. This isolates "
			"shadow-map cost for profiling. Off = vanilla stencil shadows everywhere." ) ) {

		CvarSliderI( "Spot / Projected Map Resolution", r_shadowMapSize, 256, 4096, "Resolution of the 2D depth map used only by projected / spot lights. "
			"Point (omni) lights are the bulk of Doom 3's shadows and use the separate Point / "
			"Cube Map Resolution slider below instead — so on maps with no shadow-casting "
			"spotlight this has no visible effect (r_shadowMapDebug 1 shows the '2D-mapped' "
			"count). Higher = sharper spot-shadow edges, more memory." );

		CvarSliderI( "Point / Cube Map Resolution", r_shadowMapPointSize, 128, 4096, "Per-face resolution of the point-light cube map — this is the one that "
			"affects most Doom 3 shadows. Six faces cover the whole sphere, so it can be lower "
			"than the spot/projected map for similar quality. Higher = sharper, more memory and "
			"fill (6 faces). Pair with Cube Edge Softness (Debugging tab) to smooth edges without "
			"raising resolution." );

		CvarCheckbox( "Adaptive Shadow Resolution", r_shadowMapBudgetDownscale, "When the point lights in view "
			"don't fit the shadow-cache VRAM budget, halve the cube resolution of the farthest ones "
			"(down to a quarter) until they fit, instead of re-rendering the overflow at full "
			"resolution every frame. Faster in light-heavy views at high cube resolutions; distant "
			"shadows get softer while it is active. Off = full resolution always (default). Also on "
			"the main menu's System > Advanced page." );

		CvarCheckbox( "Perforated Casters (grates/fences)", r_shadowMapPerforated, "Let alpha-tested grates, fences and foliage cast real punched-out "
			"shadows. In vanilla these are flagged noShadows because stencil volumes can't "
			"perforate, so they cast nothing (or a hand-faked shadow). Shadow maps can cut "
			"the holes, so this enables their true shadow. Turn off to keep vanilla behaviour." );

		CvarCheckbox( "View Weapon Casts Shadows", r_shadowMapViewWeapon, "Let the first-person weapon (and the player's arms) cast shadow-map "
			"shadows. Off (default) keeps the weapon out of the map, so it never throws a "
			"gun-shaped shadow onto nearby floors/walls (a few weapons — chainsaw chain, "
			"plasmagun canister — would otherwise cast because id didn't flag them noShadows). "
			"On lets it cast: the gun self-shadows but also shadows the world, since one "
			"shadow map can't separate the two." );

		// D6 (settings-layout proposal): screen-space contact shadows get an on/off here; the tuning stays in the
		// Debugging tab (Raster -> Contact Shadows). Inactive under RT shadows for all lights, which covers it.
		ImGui::BeginDisabled( r_rtAllLights.GetBool() );
		CvarCheckbox( "Contact Shadows", r_contactShadows, "A short per-light march through the depth buffer that grounds the "
			"small things shadow maps miss: dropped pickups, thin props, weapon detail, feet. Inactive while RT Shadows for "
			"All Lights is on (it covers them). Off = vanilla." );
		ImGui::EndDisabled();

		// Point (omni) lights use a 6-face cube map — the bulk of Doom 3's shadows.
		// Budgeting how many get one keeps the cost bounded in busy rooms; the rest
		// keep their vanilla stencil shadows, so there is no fidelity loss.
		ImGui::SeparatorText( "Point Lights" );

		CvarSliderI( "Point Light Budget", r_shadowMapPointLimit, 0, 128, "How many point lights get a soft cube shadow map per view, chosen by "
			"on-screen importance. While shadow mapping is on, out-of-budget point lights "
			"render unshadowed (stencil shadows are fully off). Lower = faster in crowded "
			"scenes. 0 = all point lights (default; most consistent, slowest)." );

		// Ray-traced shadows (Vulkan + RT hardware). Greyed out on the legacy/GL3 backend
		// and on non-RT GPUs, where the cvars are inert — a checkbox you can't toggle there
		// reads clearer than one that silently does nothing. This is the Path Tracing tier.
		const bool rtCapable = R_SupportsRayTracing();
		ImGui::SeparatorText( rtCapable ? "Ray Tracing (RTX)" : "Ray Tracing (RTX) - needs Vulkan + RT GPU" );
		ImGui::BeginDisabled( !rtCapable );

		CvarCheckbox( "RT Sun Shadows", r_rtSunShadows, "Trace the sun's shadow with one ray per pixel instead of sampling the "
			"fitted sun shadow map: pixel-exact at any distance, with no range cap and no "
			"map-resolution aliasing. Serves parallel suns and the big oversize omnis the "
			"sun-map fit declines. Vulkan + RT hardware only. Enabling it builds the persistent "
			"ray-tracing scene for the map." );

		CvarCheckbox( "RT Moving-Light Shadows", r_rtMovingLights, "Trace shadows for point lights that are moving (muzzle flashes, projectiles, "
			"monster-carried lights) instead of re-rendering their 6-face cube map every frame - "
			"the one case the shadow cache can never help, since a moving light must re-render "
			"each frame. Still lights keep the cached cube map; a light that stops re-caches after "
			"a moment. Vulkan + RT hardware only." );

		// r_rtAllLights: preset-owned (on at Path Tracing), so flipping it by hand reads "Custom"
		CvarCheckbox( "RT Shadows for All Lights", r_rtAllLights, "Every shadow-casting light gets ray-traced shadows - one hard ray per lit pixel "
			"toward the light, like the two options above - and no shadow maps are rendered at all. "
			"Pixel-exact shadows from every light, no map resolution or bias artefacts. Heavier in "
			"rooms with many lights: a still light's cached shadow map is nearly free, a ray is paid "
			"every frame. Changes "
			"the look of shadows: hard-edged unless Soften RT Shadows is on, which then softens all "
			"of them. Vulkan + RT hardware only." );

		// r_rtContactShadows (docs/contact-shadows.md): the contact term traced through the RT scene; on/off here, the
		// tuning in Debugging -> Ray Tracing -> RT Contact Shadows. Preset-owned: on from High up with RTX / Path Tracing.
		CvarCheckbox( "RT Contact Shadows", r_rtContactShadows, "Contact shadows traced through the ray-traced scene: from each lit "
			"pixel one short ray toward the light, darkening where something is in the way - the small things a shadow "
			"misses or blurs away (dropped pickups, thin props, feet). Unlike the screen-space Contact Shadows it also sees "
			"occluders that are off screen or hidden behind other surfaces. Works while ray tracing is on and replaces the "
			"screen-space version there. Under Path Tracing it only reaches the few lights still drawn one by one (ReSTIR "
			"lights the rest). Skipped for lights whose hard RT shadow ray already covers it. On from High up when the "
			"preset's ray tracing is on. Off = vanilla. Vulkan + RT hardware only." );

		// r_rtPerforatedShadows: not preset-owned (default on; it only matters while a light is ray-traced)
		ImGui::BeginDisabled( !( r_rtSunShadows.GetBool() || r_rtMovingLights.GetBool() || r_rtAllLights.GetBool() ) );
		bool rtPerf = r_rtPerforatedShadows.GetBool();
		if ( ImGui::Checkbox( "RT Grate & Fence Shadows", &rtPerf ) ) {
			r_rtPerforatedShadows.SetBool( rtPerf );
		}
		ImGui::EndDisabled();
		AddTooltip( "Grates, fences and other see-through surfaces cast shadows under ray-traced lights "
			"too: the shadow ray reads the grate's texture where it crosses one, so light passes through "
			"the holes. How dark these shadows get follows the Perforated Shadow Strength setting of the "
			"shadow maps. Off = grates cast nothing under ray-traced lights (slightly cheaper)." );

		// r_rtShadowBlur (docs/rtx-shadow-blur.md): a toggle ON TOP of the two ray-traced shadow
		// routes above; preset-owned (on at Path Tracing), so flipping it by hand reads "Custom"
		ImGui::BeginDisabled( !( r_rtSunShadows.GetBool() || r_rtMovingLights.GetBool() || r_rtAllLights.GetBool() ) );
		CvarCheckbox( "Soften RT Shadows", r_rtShadowBlur, "Blurs the ray-traced shadows above (RT Sun / RT Moving-Light / All Lights) in screen space: "
			"the edge stays sharp where an object touches the surface it shadows and softens as "
			"the gap grows, by up to 24 pixels. Same rays, no noise and nothing accumulated over "
			"frames - off gives back exactly the hard ray-traced shadows. Changes the look of "
			"shadows (the stock game's are hard-edged). Needs SSAO, RTAO or Motion Vectors on "
			"(their depth/normal prepass). Other lights are not affected. Blur Intensity and the "
			"falloff curve are tuned in Debugging -> RT Shadows." );

		// r_rtShadowBlurStagger: preset-owned (on at Path Tracing), so flipping it by hand reads "Custom"
		ImGui::BeginDisabled( !r_rtShadowBlur.GetBool() );
		CvarCheckbox( "Refresh Distant Soft Shadows Less Often", r_rtShadowBlurStagger, "Performance option for Soften RT Shadows: lights close to you still refresh their "
			"soft shadows every frame, farther ones every 2nd frame, the farthest every 3rd - set "
			"the two distances in Debugging -> RT Shadows. Reused shadows are re-projected to the current camera, and "
			"pixels they cannot cover get a hard-edged ray for that frame - so watch for brief hard "
			"edges or slightly late shadows from moving things. Stands down automatically during "
			"scripted cutscenes (every light refreshes each frame), where camera cuts would otherwise "
			"make reused shadows flicker. Uses ~15 MB of VRAM per staggered light at 1440p." );
		ImGui::EndDisabled();	// blur off
		ImGui::EndDisabled();

		ImGui::EndDisabled();

		EndSettingsGroup();
	}
}

// Display colour controls: Brightness / Gamma and their HDR counterparts (Exposure / HDR Gamma).
// An active HDR tonemap curve (r_hdr + r_hdrTonemap>=1) is the frame's display transform, so
// RB_RHI_GammaBrightness / the VK resolve skip r_gamma/r_brightness then - grey the LDR pair out
// in that case and enable the HDR pair instead (they only shape the image with a curve on).
static void DrawDisplayColorControls()
{
	const bool hdrCurve = r_hdr.GetBool() && cvarSystem->GetCVarInteger( "r_hdrTonemap" ) >= 1;

	// LDR Brightness + Gamma (displayColorOptions[0..1]) - live; bypassed under an active HDR curve.
	ImGui::BeginDisabled( hdrCurve );
	DrawOptions( &displayColorOptions[0], 2 );
	ImGui::EndDisabled();

	// HDR Exposure + Gamma (moved here from Post-Processing): the HDR equivalents of the two sliders
	// above. They only shape the image with a tonemap curve on, so they enable exactly when the LDR
	// pair greys out.
	ImGui::BeginDisabled( !hdrCurve );
	float exposure = cvarSystem->GetCVarFloat( "r_hdrExposure" );
	if ( ImGui::SliderFloat( "Exposure", &exposure, 0.1f, 8.0f, "%.2f" ) ) {
		cvarSystem->SetCVarFloat( "r_hdrExposure", exposure );
	}
	AddTooltip( "r_hdrExposure: linear exposure multiplier applied before the tonemap curve.\n"
		"Raises or lowers the scene brightness feeding the curve; default 1.5 (tuned for DUDE). "
		"Needs HDR + a tonemap curve (see Post-Processing)." );
	CvarResetButton( NamedCvar( "r_hdrExposure" ) );
	float hgamma = cvarSystem->GetCVarFloat( "r_hdrGamma" );
	if ( ImGui::SliderFloat( "HDR Gamma", &hgamma, 0.5f, 2.5f, "%.2f" ) ) {
		cvarSystem->SetCVarFloat( "r_hdrGamma", hgamma );
	}
	AddTooltip( "r_hdrGamma: display gamma applied on top of the tonemap curve (the normal Gamma\n"
		"above is bypassed while a curve is active). >1 lifts shadows/midtones for a softer image;\n"
		"<1 deepens contrast; 1 = off. Needs HDR + a tonemap curve (see Post-Processing)." );
	CvarResetButton( NamedCvar( "r_hdrGamma" ) );
	ImGui::EndDisabled();

	// r_gammaInShader (displayColorOptions[2]) - technical toggle, always available.
	DrawOptions( &displayColorOptions[2], 1 );
}

static void DrawGraphicsMenu()
{
	ImGui::Spacing();

	// --- Display / renderer settings (work on every backend). These stay above and
	// outside the enhancement-only block below. ---
	DrawRendererBackend();
	DrawOpenGLInfo();

	// one restart bar for every setting that needs a renderer restart (display mode, monitor, GPU, MSAA, texture
	// compression): shown only while one of them is pending; each such control carries a "(restart)" mark
	if ( GraphicsHasApplyableChanges() || GraphicsHasResettableChanges() ) {
		ImGui::Spacing();
		ImGui::TextColored( ImVec4( 1.0f, 0.8f, 0.2f, 1.0f ), "Some changes below need a renderer restart:" );
		ImGui::SameLine();
		ImGui::BeginDisabled( !GraphicsHasApplyableChanges() );
		if ( ImGui::Button( "Apply" ) ) {
			ApplyGraphicsSettings();
		}
		AddTooltip( "Apply the settings marked (restart); restarts the renderer (but not the game)." );
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled( !GraphicsHasResettableChanges() );
		if ( ImGui::Button( "Reset" ) ) {
			GraphicsResetChanges();
		}
		AddTooltip( "Put the settings marked (restart) back to what they were when this menu was opened." );
		ImGui::EndDisabled();
	}

	// Display / windowing / output settings - a collapsible "burger" group like the enhancement
	// groups below. Renderer Backend stays pinned above it.
	if ( BeginSettingsGroup( "Display" ) ) {
		DrawDisplaySettings();
		// Brightness / Gamma plus their HDR counterparts (Exposure / HDR Gamma); the LDR pair greys
		// out under an active HDR tonemap curve and the HDR pair takes over (DrawDisplayColorControls).
		DrawDisplayColorControls();
		EndSettingsGroup();
	}

	const bool supported = R_BackendSupportsEnhancements();
	if ( !supported ) {
		ImGui::TextColored( ImVec4( 1.0f, 0.8f, 0.2f, 1.0f ),
			"These settings don't apply on the current (legacy) backend." );
		ImGui::TextColored( ImVec4( 1.0f, 0.8f, 0.2f, 1.0f ),
			"Choose OpenGL 3.3 as the Renderer Backend at the top of this tab to enable them." );
		ImGui::Spacing();
	}

	// One-click quality presets for the whole enhancement suite. Gated to the RHI backends (the
	// presets only touch enhancement cvars). The combo is the target; the status line reflects the
	// live cvars, so hand-tweaking any slider below reads back as "Custom".
	ImGui::BeginDisabled( !supported );
	ImGui::SeparatorText( "Quality Preset" );
	{
		static int selPreset = -1;
		static int selRtx    = -1;    // pending RTX axis (RtMode); synced from detection
		static int lastDetected = -2; // -2 = "not seen yet" -> forces a first-frame sync
		static int lastDetectedRt = -2;

		int detectedRt = RTX_OFF;
		const int detected = DetectEnhancementPreset( &detectedRt );
		// First draw: the live tier, or for hand-tuned (Custom) settings the tier the player last
		// applied (dude_preset / dude_rtx, saved in the config) - not a fixed High, which made a
		// tweaked Ultra or Nightmare look reset to High after every restart. High only when no
		// preset was ever applied.
		if ( selPreset < 0 ) {
			if ( detected >= 0 ) {
				selPreset = detected;
			} else if ( dude_preset.GetInteger() >= 0 && dude_preset.GetInteger() < PRESET_COUNT ) {
				selPreset = dude_preset.GetInteger();
			} else {
				selPreset = PRESET_HIGH;
			}
		}
		if ( selRtx < 0 ) {
			selRtx = ( detected >= 0 || dude_preset.GetInteger() < 0 )
				? detectedRt : idMath::ClampInt( RTX_OFF, RTX_PATHTRACED, dude_rtx.GetInteger() );
		}
		// Re-sync the pending selectors to the live state whenever detection moves on either axis
		// (a preset Apply, or a hand-toggle of a tier/RT cvar), so the combo + RTX tickbox keep
		// showing reality. A hand-tweak to Custom (detected -1) leaves the last choice in place.
		if ( detected >= 0 && ( detected != lastDetected || detectedRt != lastDetectedRt ) ) {
			selPreset = detected;
			selRtx    = detectedRt;
		}
		lastDetected   = detected;
		lastDetectedRt = detectedRt;

		// Axis 1: the raster quality tier (every GL3.3 card).
		ImGui::SetNextItemWidth( 220.0f );
		ImGui::Combo( "##enhPreset", &selPreset,
			"Potato\0Low\0Medium\0High\0Ultra\0Nightmare\0" );

		// Axis 2: ray tracing, orthogonal to the tier. The tickbox sits immediately to the right of
		// the dropdown; it is greyed (and forced off) unless the device is RT-capable (VK + ray-query)
		// and the chosen tier actually gains RT features (Medium and up - see rtAugment[]).
		const bool rtCapable = R_SupportsRayTracing();
		const bool rtTierHasRT = ( selPreset >= PRESET_MEDIUM );
		ImGui::SameLine();
		ImGui::BeginDisabled( !rtCapable || !rtTierHasRT );
		int rtSel = idMath::ClampInt( RTX_OFF, RTX_PATHTRACED, selRtx );
		ImGui::SetNextItemWidth( 160.0f );
		if ( ImGui::Combo( "##enhRtx", &rtSel, "RTX Off\0RTX On\0Path Tracing\0" ) ) {
			selRtx = rtSel;
		}
		ImGui::EndDisabled();
		AddTooltip( rtCapable
			? "Ray tracing, layered on top of the quality tier at left: Medium and High add ray-traced "
			  "ambient occlusion (at rising resolution; High also adds ray-traced shadows), Ultra swaps "
			  "the AO for one-bounce ray-traced global illumination plus RT reflections, and Nightmare "
			  "adds soft RT shadows on every light and volumetric lighting. 'Path Tracing' (dude_rtx 2) "
			  "goes further: ReSTIR direct lighting lights the whole scene with one resampled light and one "
			  "shadow ray per pixel (the per-light forward draws are skipped), with the GI bounce folded into "
			  "the same denoise and a world-space irradiance cache serving the bounce for steadier frame pacing. "
			  "Independent of the tier, so it never changes the raster look. Needs the "
			  "Vulkan backend and ray-query (RTX) hardware."
			: "Ray tracing needs the Vulkan backend and ray-query (RTX) hardware - unavailable on this "
			  "GPU / backend, so the quality tiers run raster-only." );

		ImGui::SameLine();
		if ( ImGui::Button( "Apply Preset" ) ) {
			const int applyRtx = ( rtCapable && rtTierHasRT ) ? selRtx : RTX_OFF;
			ApplyEnhancementPreset( selPreset, applyRtx );
			dude_preset.SetInteger( selPreset );
			dude_rtx.SetInteger( applyRtx );
			selRtx       = applyRtx;
			lastDetected = selPreset;
		}
		AddTooltip( "One-click tiers for the whole enhancement suite (SSAO, shadow maps, emissive "
			"fill light, soft particles, post-FX, specular look) plus the rendering pipeline: HDR "
			"from Medium up, PBR materials from High up, screen-space reflections from Ultra up "
			"(at half march resolution; two-thirds on Nightmare). 'Potato' is the "
			"vanilla-faithful floor (everything off, vanilla specular) and the fastest. Presets set "
			"the shading look and the performance levers; your fine-tuning (SSAO radii, emissive "
			"reach/tint, shadow biases, PBR category sliders) is left alone. Tweaking any slider "
			"afterwards shows 'Custom'." );

		// Status line: raster tier + whether RTX is live. "Nightmare + RTX" is the old Path Tracing.
		if ( detected < 0 ) {
			ImGui::TextColored( ImVec4( 1.0f, 0.8f, 0.2f, 1.0f ), "Current: Custom (hand-tuned)" );
		} else if ( detectedRt != RTX_OFF ) {
			ImGui::TextDisabled( "Current: %s + RTX", enhancementPresets[detected].name );
		} else {
			ImGui::TextDisabled( "Current: %s", enhancementPresets[detected].name );
		}
	}
	ImGui::EndDisabled();
	ImGui::Spacing();

	// Groups below the preset, in the user-set on-screen order. Anisotropic Filtering and Antialiasing
	// work on every backend (legacy included), so they stay OUTSIDE the enhancement gate; the rest are
	// enhancement-only and grey out on the legacy backend.
	// image quality (every backend)
	DrawGroup_Antialiasing();
	if ( BeginSettingsGroup( "Textures" ) ) {
		DrawTextureOptions();
		EndSettingsGroup();
	}

	// Shared Apply / Reset for the video settings that need a renderer restart (resolution, window
	// mode, fullscreen-desktop, textures, MSAA). Frame Rate Cap and Vertical Sync take effect live.

	// the lighting stack, effects and post (opengl3 / Vulkan)
	ImGui::BeginDisabled( !supported );
	DrawEnhGroup_Shadows();
	DrawEnhGroup_AmbientOcclusion();
	DrawEnhGroup_Lighting();			// "Materials & Surfaces" (PBR, specular, skin SSS, parallax)
	DrawEnhGroup_Tessellation();
	DrawEnhGroup_NewLightEffects();		// "Lights & Atmosphere"
	DrawEnhGroup_Reflections();
	DrawEnhGroup_Particles();
	DrawEnhGroup_PostProcess();
	ImGui::EndDisabled();

	if ( BeginSettingsGroup( "Interface & Screenshots" ) ) {
		DrawOptions( guiLayoutOptions, IM_ARRAYSIZE( guiLayoutOptions ) );
		ImGui::Spacing();
		DrawOptions( screenshotOptions, IM_ARRAYSIZE( screenshotOptions ) );
		EndSettingsGroup();
	}
}

// Developer tab: live render-debug toggles, shadow-map tuning and emissive-surface
// controls. Not a "faithful" tab — purely for dialling values in-game during development.
// DUDE PBR per-category defaults grid (docs/pbr-materials.md): one row per class (Quake 4's
// materialType names + DUDE's additions, grouped) of the {metalness, roughness, wetness,
// env} preset each category drives. Edits the live
// defaults table (R_PbrSetCategoryDefault); category-tagged materials pick it up next
// frame, no reload. Returns true if any value changed. Shared by the Developer tab and
// the material editor's Categories tab. Env glow only does anything on metals; wetness
// and (on organics) metalness are available for uniformity even where near-inert.
static bool PbrCategoryGrid()
{
	bool changed = false;
	const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_RowBg;
	if ( ImGui::BeginTable( "pbr_categories", 5, flags ) ) {
		ImGui::TableSetupColumn( "Category", ImGuiTableColumnFlags_WidthFixed, 150.0f );
		ImGui::TableSetupColumn( "Metalness" );
		ImGui::TableSetupColumn( "Roughness" );
		ImGui::TableSetupColumn( "Wetness" );
		ImGui::TableSetupColumn( "Env glow" );
		ImGui::TableHeadersRow();
		const char *group = NULL;
		for ( int i = 0; i < R_PbrNumCategoryInfos(); i++ ) {
			const pbrCategoryInfo_t &info = R_PbrCategoryInfo( i );
			if ( group == NULL || idStr::Cmp( group, info.group ) != 0 ) {
				group = info.group;		// group heading row
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextDisabled( "%s", group );
			}
			float m, r, w, e;
			R_PbrCategoryDefaults( info.cat, m, r, w, e );
			ImGui::TableNextRow();
			ImGui::PushID( info.cat );
			ImGui::TableNextColumn();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted( info.label );
			if ( ImGui::IsItemHovered() ) {
				ImGui::SetTooltip( "table token: %s", info.token );
			}
			bool c = false;
			ImGui::TableNextColumn(); ImGui::SetNextItemWidth( -FLT_MIN ); c |= ImGui::SliderFloat( "##m", &m, 0.0f,  1.0f, "%.2f" );
			ImGui::TableNextColumn(); ImGui::SetNextItemWidth( -FLT_MIN ); c |= ImGui::SliderFloat( "##r", &r, 0.03f, 1.0f, "%.2f" );
			ImGui::TableNextColumn(); ImGui::SetNextItemWidth( -FLT_MIN ); c |= ImGui::SliderFloat( "##w", &w, 0.0f,  4.0f, "%.2f" );
			ImGui::TableNextColumn(); ImGui::SetNextItemWidth( -FLT_MIN ); c |= ImGui::SliderFloat( "##e", &e, 0.0f,  4.0f, "%.2f" );
			if ( c ) { R_PbrSetCategoryDefault( info.cat, m, r, w, e ); changed = true; }
			ImGui::PopID();
		}
		ImGui::EndTable();
	}
	return changed;
}

// --- Debugging groups. Each collapsible section is its own helper so DrawShadowDebugMenu()
// can order them freely (just reorder the calls). The backend-gated sections (shadow maps,
// emissive, glass, SSAO, occlusion maps) grey their own body out on the legacy renderer; the
// general / PBR / SSR sections stay live on every backend. Section bodies are left at their
// original indentation to keep the diff readable. ---

static void DrawDbgGroup_DebugViews()
{
	// General render-debug views: core cvars that work on every backend (not enhancement-gated).
	if ( BeginSettingsGroup( "Debug Views" ) ) {

	if ( SettingsRow( "White World", "r_whiteWorld" ) ) {
		int whiteWorld = r_whiteWorld.GetInteger();
		const char *whiteWorldModes[] = { "Off", "White (lighting + colour)", "Clay (occlusion only)" };
		if ( ImGui::Combo( "White World", &whiteWorld, whiteWorldModes, IM_ARRAYSIZE( whiteWorldModes ) ) ) {
			r_whiteWorld.SetInteger( whiteWorld );
		}
		CvarTip( r_whiteWorld, "Render diffuse as white to read lighting/occlusion in isolation. Clay also neutralises "
		            "light + material colour and forces metalness 0, so only the SSAO + POM occlusion/relief "
		            "shows, in grey." );
	}

	if ( SettingsRow( "PBR Material View", "r_pbrDebugView" ) ) {
		int view = idMath::ClampInt( 0, 4, r_pbrDebugView.GetInteger() );
		const char *views[] = { "Off (normal view)", "Ambient occlusion", "Roughness", "Metalness", "ORM texture (R AO, G rough, B metal)" };
		if ( ImGui::Combo( "PBR Material View", &view, views, IM_ARRAYSIZE( views ) ) ) {
			r_pbrDebugView.SetInteger( view );
		}
		CvarTip( r_pbrDebugView, "Show one PBR material channel over the frame instead of the lit scene: the per-texel "
			"values of a material's ORM / RMAO sidecar texture where it has one, the PBR table's flat values elsewhere. "
			"AO is the sidecar's AO channel, else the baked occlusion map (with Material AO on); white = none. "
			"Bind pbrDebugViewNext to a key to cycle the views in game. Vulkan and OpenGL 3 only." );
	}

	if ( SettingsRow( "RT Shadow View", "r_rtShadowDebug" ) ) {
		int view = idMath::ClampInt( 0, 4, r_rtShadowDebug.GetInteger() );
		const char *views[] = { "Off (normal view)", "Console readout only", "Shadow term", "Contact shadow term", "Shadow mode (colour)" };
		if ( ImGui::Combo( "RT Shadow View", &view, views, IM_ARRAYSIZE( views ) ) ) {
			r_rtShadowDebug.SetInteger( view );
		}
		CvarTip( r_rtShadowDebug, "Diagnostics for ray-traced shadows. Any setting but Off prints a console line once a second: "
			"softened masks made, reused and skipped, and how many lit draws used each shadow mode, world and characters apart. "
			"The three views replace every light's shading with one term on a white surface: the shadow alone, the contact "
			"shadow alone, or the shadow mode as a colour (red hard ray, green softened mask, yellow reused mask, "
			"white shadow map, grey unshadowed). GI, reflections and glowing surfaces still "
			"draw; turn RT GI off for a clean picture. Vulkan only." );
	}

	CvarSliderI( "Wireframe", r_showTris, 0, 3, "0 = off, 1 = visible triangles, 2 = all front-facing, 3 = all." );

	if ( SettingsRow( "Lights (dynamic lighting)", "r_skipInteractions" ) ) {
		bool lights = !r_skipInteractions.GetBool();
		if ( ImGui::Checkbox( "Lights (dynamic lighting)", &lights ) ) {
			r_skipInteractions.SetBool( !lights );
		}
		CvarTip( r_skipInteractions, "Off skips all light/surface interaction drawing; the scene keeps "
			"only its ambient/emissive passes." );
	}

	CvarCheckbox( "Stencil Shadows", r_shadows, "Toggles stencil shadow volumes (the vanilla technique) and self-shadowing. "
		"On opengl3/Vulkan with Shadow Mapping enabled, shadows come from the shadow maps instead, "
		"so this only affects the stencil path." );

	// moved from Shadow Maps: it isolates the light for every pass, not only shadows
	if ( SettingsRow( "Isolate One Light", "r_singleLight" ) ) {
		int single = r_singleLight.GetInteger();
		if ( ImGui::InputInt( "Isolate One Light", &single ) ) {
			r_singleLight.SetInteger( Max( -1, single ) );
		}
		CvarTip( r_singleLight, "Draw only this light (its index in the r_shadowMapDebug / r_showLights listing); "
			"-1 = all lights." );
	}

	CvarSliderI( "Light Count Heat Map", r_showLightCount, 0, 3, "Colour surfaces by how many lights hit them: 1 = visible, "
		"2 = also through walls, 3 = also print the overdraw." );
	CvarSliderI( "Overdraw", r_showOverDraw, 0, 3, "1 = geometry overdraw, 2 = light interaction overdraw, 3 = both." );
	CvarCheckbox( "Material Under the Crosshair", r_showSurfaceInfo, "Print the material name of the surface under the crosshair." );
	CvarSliderI( "Light Volumes", r_showLights, 0, 3, nullptr );
	CvarCheckbox( "Portals", r_showPortals, "Draw portal outlines, coloured by whether they passed the visibility test." );

	if ( !s_rows.filtering ) {
		ImGui::Spacing();
		if ( ImGui::Button( "Turn Every Debug View Off" ) ) {
			static const char *views[] = {
				"r_whiteWorld", "r_showTris", "r_showLightCount", "r_showOverDraw", "r_showSurfaceInfo", "r_showLights",
				"r_showPortals", "r_ssaoDebug", "r_rtaoDebug", "r_rtgiDebug", "r_rtgiCacheDebug", "r_rtReStirDIDebug",
				"r_rtLightGridDebug", "r_rtEmissiveTableDebug", "r_mvDebug", "r_hdrEyeAdaptDebug", "r_pbrDebugView",
				"r_rtShadowDebug",
			};
			for ( int i = 0; i < IM_ARRAYSIZE( views ); i++ ) {
				ResetNamedCvar( views[i] );
			}
			r_skipInteractions.SetBool( false );
			r_singleLight.SetInteger( -1 );
		}
		AddTooltip( "Switch off every debug view and overlay in every group (white world, wireframe, the AO / GI / DI / "
			"light grid / cache / emitter / motion-vector buffers...), bring the lights back and stop isolating a light." );
	}

	EndSettingsGroup();
	}
}

static void DrawDbgGroup_Performance()
{
	if ( BeginSettingsGroup( "Performance" ) ) {

	CvarCombo( "GPU Frame Time", NamedCvar( "r_vkGpuTime" ), "Off\0Total\0Per pass\0Per pass, every stage\0", 4,
		"Vulkan: print the GPU frame time once a second. Per pass adds the named per-pass scopes (nested); "
		"every stage adds full frame-stage coverage." );
	CvarCheckbox( "GPU Frame Time (OpenGL 3)", NamedCvar( "r_gl3GpuTime" ), nullptr );

	CvarCheckbox( "Vulkan Deep-Dive HUD (GPU clock / temp / VRAM / errors)", NamedCvar( "r_vkDebugHud" ),
		"Always-on overlay with live GPU clock/temp/power (NVIDIA), VRAM usage and validation-error count. "
		"The clock turns amber/red as it climbs toward the boost range - useful for telling a hardware/driver reset apart from a code fault." );

	CvarSliderI( "Shadow-Map Coverage Print", r_shadowMapDebug, 0, 2, "Print once a second how many lights got a shadow map, stencil "
		"shadows or none, and why lit lights stay on the forward path. 2 = per light." );
	CvarCheckbox( "Shadow Cache Statistics", r_shadowMapCacheDebug, nullptr );

	EndSettingsGroup();
	}
}

static void DrawDbgGroup_Diagnostics()
{
	if ( BeginSettingsGroup( "Diagnostics" ) ) {

	// Vulkan crash logging (opt-in) - writes a dudelog-crash-YYYYMMDD-HHMMSS.txt next to dudelog.txt
	// when a VK_ERROR_DEVICE_LOST is detected by the backend. Default OFF.
	CvarCheckbox( "Vulkan Crash Logging (write crash dumps)", NamedCvar( "r_vkCrashLogging" ),
		"When enabled, writes a dudelog-crash-YYYYMMDD-HHMMSS.txt on device-lost events, with the last "
		"GPU pass markers. Enable only when debugging driver resets." );
	CvarCheckbox( "Vulkan Validation Layer (restart)", NamedCvar( "r_vkValidation" ), "Enable the Khronos validation layer if installed. Takes effect "
		"on the next renderer restart; costs a lot of FPS." );
	CvarCheckbox( "Dump the Next Frame (vkdump.tga)", NamedCvar( "r_vkDumpNextFrame" ), nullptr );

	if ( !s_rows.filtering ) {
		// Manual renderer restart: explicit user-driven restart is safer than an automatic in-process device re-create.
		if ( ImGui::Button( "Restart Renderer" ) ) {
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "vid_restart\n" );
		}
		AddTooltip( "vid_restart: explicitly restart the renderer. Use this to recover after a device-lost or to apply "
			"settings that need a restart." );
	}

	EndSettingsGroup();
	}
}

static void DrawDbgGroup_LoadingCaches()
{
	if ( BeginSettingsGroup( "Loading & Caches" ) ) {
	CvarCheckbox( "Parallel Image Loading", NamedCvar( "r_parallelImageLoad" ), nullptr );
	CvarSliderI( "Image Loading Threads", NamedCvar( "r_parallelImageLoadThreads" ), 0, 32, "Worker threads for parallel image loading (0 = all hardware threads)." );
	CvarCheckbox( "Binary Model Cache", NamedCvar( "r_binaryModelCache" ), nullptr );
	CvarCheckbox( "Preload Occlusion Maps at Level Load", NamedCvar( "r_occlusionMapPrecache" ), nullptr );
	CvarCheckbox( "Preload PBR Textures at Level Load", NamedCvar( "r_pbrTextureMapPrecache" ), nullptr );
	CvarCheckbox( "Auto-Bake Glass Probes", r_ssrGlassProbeBake, nullptr );
	CvarSliderI( "Glass Probe Size", r_ssrGlassProbeSize, 64, 1024, "Face resolution of baked glass probes; re-bake with "
		"'bakeGlassProbe force' after changing." );
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_Materials()
{
	// DUDE PBR materials (docs/pbr-materials.md): every live tuning knob for the
	// GGX interaction path in one place, so the look can be dialled in-game.
	// All values apply instantly (per-draw uniforms, no reloadShaders needed).
	// header switch = r_pbr, not gating the body: the skin section below works without PBR
	if ( BeginSettingsGroup( "Materials", &r_pbr, nullptr, false ) ) {

	SettingsHeading( "PBR (GGX)" );
	ImGui::BeginDisabled( !r_pbr.GetBool() );

	CvarSliderF( "Fallback Roughness", r_pbrRoughness, 0.03f, 1.0f, "%.2f", "roughness for materials without a pbr-table entry (0.03 = mirror, 1 = matte). "
		"0.58 matches the Blinn-Phong exponent-16 highlight width. Per-material values come from "
		"pbr/pbr_materials.cfg and override this." );

	CvarSliderF( "Specular Energy (dielectrics)", r_pbrSpecScale, 0.0f, 8.0f, "%.2f", "artistic boost on the GGX lobe for dielectrics/painted surfaces (fades to 1 "
		"on bare metal, whose albedo-derived reflectance is already bright). The physical 4% dielectric "
		"reflectance reads dim in Doom 3's display-space shading; this compensates." );

	CvarSliderF( "Highlight Tightness (Toksvig base)", r_pbrToksvigBase, 0.0f, 0.6f, "%.2f", "how much normal-map variance is ignored before it widens (softens) the "
		"highlight. LOWER = softer highlights but strong anti-firefly filtering; HIGHER = tighter, punchier "
		"highlights but white pixel spikes creep back on panel seams. 0.2 = calibrated split." );

	CvarSliderF( "Highlight Ceiling (firefly clamp)", r_pbrFireflyClamp, 1.0f, 16.0f, "%.1f", "upper bound on the specular lobe. Stops isolated texels clipping to pure "
		"white; also the ceiling that skin/tight highlights ride at. Raise for hotter cores (pairs well "
		"with HDR), lower to flatten everything." );

	CvarSliderF( "Metal Color Retention", r_pbrMetalDiffuse, 0.0f, 1.0f, "%.2f", "how much of a metal's painted albedo color survives. Physical PBR kills "
		"diffuse on metals (0) and pushes the color into reflections Doom 3 can't supply, so metals read dark "
		"and off-color; raise this to keep the asset look while the metallic specular still rides on top "
		"(1 = keep all, 0 = physical). Weighted by metalness, so it mainly affects bare metal." );

	CvarSliderF( "Metal Environment Glow", r_pbrEnvScale, 0.0f, 2.0f, "%.2f", "metals reflect their surroundings, but Doom 3 has no environment probes — "
		"this stands in by letting metal reflect a tinted share of each light's own energy, so it stops "
		"going black where the highlight misses. Scales with light and shadow (metals stay dark in "
		"darkness). With this up, the Metalness Cap can rise toward 1." );

	CvarSliderF( "Raster Metal Environment", r_pbrRasterEnv, 0.0f, 1.0f, "%.2f", "without ray-traced reflections a metal has "
		"nothing to reflect, so painted metal (Quake 4's walls and doors with the PBR sidecars) went patchy and dark. "
		"This lets each light's energy stand in for the surroundings a metal reflects (the split-sum environment term, "
		"tinted by the metal's colour and roughness), so metal reads about as bright as the paint around it. Raster "
		"only (RTX and Path Tracing shade metal as before); 0 = the old look (Metal Color Retention + Metal "
		"Environment Glow)." );

	// per-category presets: the 8x4 grid every tagged material tracks live. A pinned
	// (none) or per-material override still keeps its own values (edit those in the
	// in-game material editor). Metalness/roughness = surface response; wetness = a
	// specular-energy film; env glow = metal reflection floor (inert on non-metals).
	if ( !s_rows.filtering ) {
	ImGui::Spacing();
	SettingsNoteDisabled( "Material category presets (live; a pinned/override material keeps its own):" );
	PbrCategoryGrid();
	if ( ImGui::Button( "Save Category Defaults" ) ) {
		R_PbrWriteCategoryDefaults();
	}
	AddTooltip( "Writes the 8 category rows above as @cat lines in pbr/pbr_overrides.cfg (the dude folder) "
		"so they persist across launches. Per-material pins go through Save in the in-game material editor." );

	ImGui::Spacing();
	if ( ImGui::Button( "Reload PBR Table" ) ) {
		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "reloadPbrTable\n" );
	}
	AddTooltip( "Re-reads pbr/pbr_materials.cfg, pbr/pbr_game.cfg and pbr/pbr_overrides.cfg and re-applies them to all loaded "
		"materials. Workflow for a single surface: r_showSurfaceInfo 1 to read its material name, add a "
		"\"<material> <metalness> <roughness>\" line to base/pbr/pbr_overrides.cfg, then press this." );
	}	// !filtering

	ImGui::EndDisabled();	// r_pbr

	SettingsHeading( "Skin" );
	ImGui::BeginDisabled( r_skinShading.GetFloat() <= 0.0f );
	CvarSliderF( "Skin SSS Strength", r_skinShading, 0.0f, 1.0f, "%.2f",
		"how strongly skin and flesh scatter light under the surface, warming and "
		"softening the lighting terminator so faces stop reading as plastic. Doubles as the on/off, so "
		"dragging this to 0 also unticks it in the Graphics tab. Default 0.6. Preset-owned (Potato 0 = "
		"faithful floor, Low+ 0.6), so moving it reads as a Custom preset." );

	CvarSliderF( "Skin Scatter Reach", r_skinScatter, 0.0f, 1.0f, "%.2f",
		"how far light wraps around the terminator - higher = a softer, redder, "
		"wider glow, lower = tighter. The red channel's reach; green and blue derive shorter, which is "
		"what makes the falloff warm. Flesh scatters ~30% deeper than face skin. Default 0.32. NOT "
		"preset-owned, so it survives a preset change." );

	CvarSliderF( "Skin Shadow Scatter", r_skinShadowScatter, 0.0f, 1.0f, "%.2f",
		"a soft shadow edge on skin bleeds warm: red reaches furthest into the shadow, as it already does "
		"at the terminator. Only shows where the shadow has a soft edge (softened RT shadows, filtered shadow "
		"maps, contact shadows). Uses the Scatter Reach above. Default 1 (on whenever skin shading is on). NOT preset-owned." );
	ImGui::EndDisabled();
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_SSR()
{
	// SSR tuning (docs/ssr.md). Deliberately outside the r_pbr-disabled block: SSR
	// reads the same material table but works with PBR shading off. The on/off switch
	// lives in the Graphics tab (Reflections); this is tuning only.
	if ( BeginSettingsGroup( "Screen-Space Reflections", &r_ssr ) ) {

	CvarSliderF( "Reflection Intensity", r_ssrIntensity, 0.0f, 4.0f, "%.2f", "overall reflection strength on top of the physical Fresnel weight. "
		"1 = physical; below dampens, above exaggerates the mirror look." );

	CvarSliderF( "Roughness Cutoff", r_ssrMaxRoughness, 0.02f, 1.0f, "%.2f", "surfaces rougher than this reflect nothing (fade starts at 70% of it). "
		"Reflections are currently sharp-only, so keep this low — rough painted walls showing crisp mirror "
		"images reads wrong. Raise it to let more of the world reflect." );
	CvarSliderF( "Roughness Fade", r_ssrRoughnessFade, 0.0f, 1.0f, "%.2f", nullptr );

	// RR14: shared by SSR + RT reflections (like Intensity / Roughness Cutoff above), so it lives in this
	// group rather than duplicated in the RT group. Needs an AO buffer this view or it's inert.
	CvarSliderF( "Specular Occlusion", r_specOcclusion, 0.0f, 1.0f, "%.2f", "dim reflections by ambient occlusion, roughness-aware — a polished floor "
		"or metal stops glowing in creases and under props/at contact, while a near-mirror is barely "
		"touched. Applies to both SSR and RT reflections. Needs Ambient Occlusion on (Graphics tab, or RTAO "
		"at Path Tracing); does nothing without it. Direct specular from lights is never occluded. "
		"0 = off, 0.7 = default." );

	CvarSliderI( "March Steps", r_ssrSteps, 4, 64, "ray-march samples per pixel. More = longer, more complete reflections at "
		"higher GPU cost (watch r_gl3GpuTime). Fewer = cheaper, reflections cut off sooner." );

	CvarSliderF( "Max Distance", r_ssrMaxDistance, 64.0f, 4096.0f, "%.0f", "how far (world units) a reflection ray reaches. Rooms are ~256 units; "
		"1000 covers a large hall. Longer rays spread the same March Steps thinner." );

	CvarSliderF( "Hit Thickness", r_ssrThickness, 1.0f, 128.0f, "%.0f", "assumed depth of surfaces when testing ray hits. Too low leaves gaps "
		"in reflections (rays slip behind geometry); too high smears streaks under railings and edges." );
	CvarSliderI( "Hi-Z Leap Level", r_ssrHiZLevel, 1, 8, nullptr );

	CvarSliderF( "Temporal Feedback##ssr", r_ssrTemporalFeedback, 0.0f, 0.97f, "%.2f", "fraction of reflection history kept per frame while Temporal "
		"Accumulation is on (Graphics tab). Higher = smoother, converges slower and can trail "
		"on fast motion; lower = grainier but snappier." );
	CvarSliderF( "Firefly Clamp", r_ssrFireflyClamp, 0.0f, 16.0f, "%.1f", nullptr );
	CvarCheckbox( "Glossy Reflections", r_ssrGlossy, nullptr );
	ImGui::BeginDisabled( !r_ssrGlossy.GetBool() );
	CvarSliderF( "Glossy Blur Scale", r_ssrGlossyScale, 0.0f, 2.0f, "%.2f", nullptr );
	ImGui::EndDisabled();

	CvarSliderF( "Glass Probe Intensity", r_ssrGlassProbeScale, 0.0f, 4.0f, "%.2f", "brightness of the baked room cubemap on glass only "
		"(Graphics > Glass Reflections). Applied on top of the material's own reflection "
		"colour and the global Reflection Brightness; other reflective surfaces are unaffected." );

	EndSettingsGroup();
	}
}

static void DrawDbgGroup_RTReflections()
{
	// Ray-traced reflections (docs/rtx-reflections.md). Traces the scene acceleration structure so
	// reflective floors/metal show the real room + monsters, including geometry off-screen or hidden from
	// the camera that screen-space SSR can't reach — the RT tier's reflection layer, which REPLACES the SSR
	// composite on reflective surfaces when it renders. Vulkan + ray-query (RT) hardware only. The RT
	// reflection has its OWN trace resolution (r_rtReflResScale, in the Graphics tab's Ray-Traced Reflections
	// group), unsnapped and temporally upscaled, separate from SSR's r_ssrResScale. Prerequisites (r_rtSunShadows
	// for the TLAS, r_pbr) live in their own groups; RT reflections no longer need r_ssr. This is the tuning.
	const bool isVulkan = glConfig.rhiBackend && !glConfig.coreProfile;
	if ( BeginSettingsGroup( "RT Reflections", &r_rtReflections ) ) {

	if ( !isVulkan ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	ImGui::BeginDisabled( !isVulkan );

	// prerequisite hints (only meaningful once RT reflections are switched on). RT no longer needs r_ssr.
	if ( r_rtReflections.GetBool() ) {
		if ( !r_rtSunShadows.GetBool() ) {
			SettingsNoteDisabled( "  (!) No RT scene - enable Ray-Traced Sun Shadows so the world/monster BLAS is built." );
		}
	}


	// (Trace resolution lives in the Graphics tab's Reflections group, Ray Tracing (RTX) section, with the
	// RT toggle - the user-facing quality control. This group is the fine tuning.)

	CvarCheckbox( "Temporal Upscale", r_rtReflTemporal, "accumulate the reflection across frames and reconstruct it at full "
		"resolution (the ray-query trace itself stays at the SSR resolution for speed). Resolves the "
		"single-ray grain and the fractional-resolution shimmer. Leave on." );

	CvarSliderF( "Normal-Map Warp", r_rtReflBump, 0.0f, 1.0f, "%.2f", "how much the reflection follows the surface normal map. 1 = full bump, "
		"warping over tile/grout relief exactly like SSR; 0 = a flat, glassy mirror. Lower it if a rougher "
		"surface sparkles." );

	CvarSliderF( "Ray Jitter", r_rtReflJitter, 0.0f, 4.0f, "%.2f", "per-frame sub-pixel jitter of the reflection sample grid so the temporal "
		"upscale can reconstruct detail and the fractional-resolution beat averages out. Needs Temporal "
		"Upscale. 1 = one sample cell; higher = softer, lower = sharper but more residual shimmer." );

	CvarSliderF( "Blur", r_rtReflBlur, 0.0f, 1.0f, "%.2f", "a small box blur of the reflection before compositing, to soften any "
		"residual single-pixel speckle. 0 = sharp." );

	CvarSliderF( "Glass Intensity", r_rtReflGlassScale, 0.0f, 4.0f, "%.2f", "brightness of the RT reflection on GLASS panes only - goggles/visors, "
		"the dropship cockpit. Those reflect a nearly-black cube in vanilla (that darkness is their authored "
		"glass reflectivity), scaled by its perceptual brightness so the pane reads as subtle glass rather than "
		"a mirror (windows stay shinier than goggles). Default 2 = the calibrated glass look, 1 = subtler, "
		"higher = shinier toward a mirror, 0 = clear pane. Other reflective surfaces (floors, metal) are unaffected." );

	SettingsHeading( "Lighting at the Hit" );
	CvarCheckbox( "Real Scene Lights", r_rtReflRealLights, nullptr );
	ImGui::BeginDisabled( !r_rtReflRealLights.GetBool() );
	CvarCheckbox( "Clip to the Light Volume", r_rtReflLightFrustum, nullptr );
	CvarSliderF( "Hit Light Brightness", r_rtReflLightScale, 0.0f, 8.0f, "%.2f", nullptr );
	ImGui::EndDisabled();
	CvarSliderF( "Light-Fixture Glow", r_rtReflEmissive, 0.0f, 8.0f, "%.2f", nullptr );

	ImGui::EndDisabled();	// isVulkan
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_RTShadows()
{
	// Live tuning for r_rtShadowBlur (docs/rtx-shadow-blur.md). The on/off toggle lives in
	// Graphics -> Shadows -> Ray Tracing ("Soften RT Shadows"); these shape the blur.
	const bool rtCapable = R_SupportsRayTracing();
	if ( BeginSettingsGroup( "RT Shadows", &r_rtShadowBlur ) ) {

	if ( !rtCapable ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	ImGui::BeginDisabled( !rtCapable );

	CvarSliderF( "Blur Intensity", r_rtShadowBlurIntensity, 0.0f, 4.0f, "%.2f", "How strongly the ray-traced shadows are blurred. The blur still follows the "
		"scene - none where an object touches the surface, more as the gap grows - this scales "
		"all of it. It tops out at 24 pixels, so high values mostly soften the edges near "
		"contact further. 0 = hard shadows. Default 0.33." );

	CvarSliderF( "Blur Falloff Curve", r_rtShadowBlurCurve, 0.25f, 4.0f, "%.2f", "How quickly a shadow softens as it gets further from the object casting it. "
		"1 = the natural growth of a real light. Lower = soft almost straight away, then "
		"levelling off (a more even blur). Higher = crisp for longer near the object, then "
		"widening fast. Blur Intensity sets how much; this sets where. Default 0.75." );

	CvarSliderF( "Skip Below Penumbra", r_rtShadowBlurMinPenumbra, 0.0f, 8.0f, "%.1f px", "Performance: a distant or small light casts a shadow edge finer than this many "
		"screen pixels, so softening it would be invisible - skip its blur entirely and keep the "
		"crisp hard ray (the whole per-light ray + blur chain is saved). Higher skips more lights "
		"for more FPS; parallel suns are never skipped. 0 = blur every ray-served light. Default 3.0. "
		"Preset defaults: 1 at High (RTX), 4 at Ultra (RTX), 3 at Nightmare (RTX). Watch rtblur.ray's calls/frame in r_vkGpuTime 2." );

	ImGui::BeginDisabled( !r_rtShadowBlurStagger.GetBool() );
	if ( !r_rtShadowBlurStagger.GetBool() ) {
		SettingsNoteDisabled( "Refresh Distant Soft Shadows Less Often is off (Graphics -> Shadows)." );
	}
	CvarSliderF( "Half Rate Beyond", r_rtShadowBlurStaggerNear, 0.0f, 2048.0f, "%.0f units", "Lights whose centre is farther from you than this refresh their soft shadows every "
		"2nd frame (nearer ones every frame). For scale: the player is ~74 units tall, a typical "
		"room 300-600 across. 0 = every light at half rate or less. Default 192." );
	CvarSliderF( "Third Rate Beyond", r_rtShadowBlurStaggerFar, 0.0f, 4096.0f, "%.0f units", "Lights whose centre is farther from you than this refresh every 3rd frame. "
		"0 = every light at a third of the rate. Default 380." );
	ImGui::EndDisabled();	// r_rtShadowBlurStagger

	SettingsHeading( "Performance" );
	CvarCheckbox( "Checkerboard Shadow Rays", r_rtShadowBlurCheckerboard, nullptr );
	CvarCheckbox( "Outside Hits Only", r_rtShadowOutsideHits, "Near its start, a shadow ray ignores hits on the inside of a mesh: the softening ray always, the hard ray on tessellated characters. Removes the black wedges and patches RT shadows left on tessellated characters (eye corners, collar, neck). A little slower; 0 = every hit counts, as before." );
	ImGui::BeginDisabled( !r_rtShadowOutsideHits.GetBool() );
	CvarSliderF( "Inside-Hit Skip Distance", r_rtShadowInsideSkip, 0.0f, 16.0f, "%.1f units", "Outside Hits Only ignores inside hits only "
		"this close to the shadow ray's start: enough to clear a start point buried in a character's coarse ray-traced copy or "
		"pushed across a crease, while a real occluder farther away (the jaw over the neck) still casts. Default 3." );
	// r_rtShadowNearStart (docs/rtx-shadow-blur.md "Near ray start", default 1 since 2026-11-20): needs the outside-hits rule
	if ( SettingsRow( "Near Ray Start", "r_rtShadowNearStart" ) ) {
		int nearStart = idMath::ClampInt( 0, 2, r_rtShadowNearStart.GetInteger() );
		const char *nearStarts[] = { "Off", "On", "On, no contact ray on softened lights" };
		if ( ImGui::Combo( "Near Ray Start", &nearStart, nearStarts, IM_ARRAYSIZE( nearStarts ) ) ) {
			r_rtShadowNearStart.SetInteger( nearStart );
		}
		CvarTip( r_rtShadowNearStart, "The softening ray starts 0.05 units off the surface instead of the Sun Ray Offset "
			"(1 unit), so the main shadow itself catches the occluders closer than that: a nose over a lip, a panel's edge on a "
			"wall. They come out at full strength with the softening's own edge, where the contact shadow drew them at 40%. "
			"The third setting also stops tracing the RT contact ray on surfaces that read a softened light's shadow, which "
			"then only repeats it: about a ray per pixel per light saved. Lights that cast no shadow and the view weapon keep "
			"their contact shadows. Default On (acts only on softened RT shadows)." );
	}
	ImGui::EndDisabled();
	ImGui::EndDisabled();	// rtCapable
	EndSettingsGroup();
	}
}

// r_rtFlashBounce: shown in ONE group at a time (the same labels twice would share ImGui ids) - the ReSTIR DI group on Path
// Tracing (r_rtReStirDI), the RT GI group on the RT tier, matching where the engine runs it
static void DrawFlashBounceControls() {
	CvarCheckbox( "Weapon Light Bounce", r_rtFlashBounce, "Give the flashlight and muzzle flashes a GI bounce with no lag: "
		"rebuilt every frame from a fixed grid of rays from the light (virtual point lights), with no random sampling and "
		"so no denoiser to trail behind the beam. The direct light stays as it was. Needs RT GI and 'Weapon Lights "
		"Forward' (ReSTIR group, on by default). Light can reach round a corner (no visibility test yet). (r_rtFlashBounce)" );
	if ( r_rtFlashBounce.GetBool() ) {
		CvarSliderI( "Bounce Grid", r_rtFlashBounceGrid, 4, 32, "Rays per weapon light, per side (N x N virtual lights). "
			"More = smoother as the beam crosses edges; the cost grows with N x N at every pixel. (r_rtFlashBounceGrid)" );
		CvarSliderF( "Bounce Strength", r_rtFlashBounceScale, 0.0f, 4.0f, "%.2f", "The weapon-light bounce relative to the "
			"GI's own light units. (r_rtFlashBounceScale)" );
		CvarSliderI( "Bounce Resolution", r_rtFlashBounceRes, 1, 4, "Gather the bounce at 1/N of the GI resolution per axis, then "
			"rebuild it with a depth + normal aware upsample. The bounce is very soft, so little is lost; the gather costs 1/N^2. "
			"1 = every pixel (the most expensive). (r_rtFlashBounceRes)" );
		CvarSliderF( "Beam Haze Glow", r_rtFlashBounceHaze, 0.0f, 4.0f, "%.2f", "The glow the flashlight beam casts "
			"through the volumetric haze onto nearby surfaces (the light the haze scatters out of the beam). Follows the haze "
			"settings so it matches the visible beam; needs Volumetric Lighting. 1 = physical, 0 = off. (r_rtFlashBounceHaze)" );
		if ( !r_rtReStirDIDynamicForward.GetBool() && !s_rows.filtering ) {
			SettingsNoteDisabled( "Inactive: needs 'Weapon Lights Forward' (r_rtReStirDIDynamicForward 1)." );
		}
	}
}

static void DrawDbgGroup_RTGI()
{
	// Live tuning + debug view for ray-traced one-bounce GI (docs/rtx-rtgi.md). The on/off toggle is
	// preset-driven (Graphics -> Ambient Occlusion -> Ray Tracing); every r_rtgi* knob is gathered here
	// for A/B. Several also appear in the Graphics tab RTGI section - same live cvars, edited either place.
	const bool rtCapable = R_SupportsRayTracing();
	if ( BeginSettingsGroup( "RT Global Illumination", &r_rtgi ) ) {

	if ( !rtCapable ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	ImGui::BeginDisabled( !rtCapable );

	// While ReSTIR DI runs, the bounce rides DI's gather (RB_RHI_ReStirDIBounceParms) and RB_RHI_RtgiPass stands down:
	// RTGI's own resolution, denoise and debug view are inert; the bounce-shading knobs (Appearance, Emissive Clamp, the
	// cache) still apply. Grey the inert ones so the panel matches the engine.
	const bool giRidesDI = r_rtReStirDI.GetBool();
	if ( giRidesDI && !s_rows.filtering ) {
		SettingsNoteDisabled( "ReSTIR Direct Lighting carries the bounce: it follows DI's resolution + debug view and is "
			"denoised by the DI Denoiser group (its Separate GI Denoise, or with DI). Greyed knobs are inactive." );
	}

	// --- Debug view (the RTGI buffer blitted over the scene) ---
	SettingsHeading( "Debug View" );
	ImGui::BeginDisabled( giRidesDI );
	{
		if ( SettingsRow( "Buffer", "r_rtgiDebug" ) ) {
		int dbg = idMath::ClampInt( 0, 2, r_rtgiDebug.GetInteger() );
		ImGui::SetNextItemWidth( 240.0f );
		if ( ImGui::Combo( "Buffer##rtgiDebug", &dbg, "Off (composited into scene)\0Raw radiance gather\0NRD-denoised\0" ) ) {
			r_rtgiDebug.SetInteger( dbg );
		}
		CvarTip( r_rtgiDebug,  "Blit the RTGI buffer over the finished frame instead of compositing it into the scene "
			"(the composite is suppressed while this is on). 'Raw radiance gather' = the noisy 1-ray/px "
			"input before denoising; 'NRD-denoised' = what actually lights the scene (falls back to raw if "
			"the denoise did not run). YCoCg-decoded; HDR above 1 clips on the overlay, so read structure "
			"and noise, not absolute brightness. Inactive while ReSTIR DI runs (use its Debug View). (r_rtgiDebug)" );
		}
	}

	// --- Resolution ---
	SettingsHeading( "Resolution" );
	{
		const float rtgiResStops[]  = { 0.25f, 0.5f, 0.667f, 0.75f, 1.0f };
		const char *rtgiResLabels[] = { "Quarter (1/4)", "Half (1/2)", "Two-thirds (2/3)", "Three-quarter (3/4)", "Full" };
		CvarStopsSliderF( "Gather Resolution", r_rtgiResScale, rtgiResStops, rtgiResLabels, IM_ARRAYSIZE( rtgiResStops ),
			"Fraction of the screen the GI gather (and its NRD denoise) runs at, bilinearly upscaled. Bounce "
			"light is very low-frequency so this is nearly free of visible quality but the single biggest cost "
			"lever (~1/scale^2). Default 3/4. Inactive while ReSTIR DI runs (the bounce is traced at DI's Gather Resolution). "
			"(r_rtgiResScale)" );
		CvarCheckbox( "Checkerboard Gather", r_rtgiCheckerboard, "Trace a full-res horizontal checkerboard (half the pixels, "
			"alternating each frame) and let NRD reconstruct the rest, instead of a uniform downscale - keeps silhouette edges "
			"sharper at ~half the rays. Composes with Gather Resolution (traces half of those pixels); sharpest at Full. "
			"(r_rtgiCheckerboard)" );
		CvarCheckbox( "Bilateral Upscale", r_rtgiBilateralUpscale, "Upscale the reduced-res GI with a depth+normal-aware filter "
			"instead of plain bilinear, so bounce light stops bleeding across silhouettes and creases - sharper GI at edges for "
			"a few extra taps. Off = the old bilinear look. (r_rtgiBilateralUpscale)" );
	}

	// --- Noise suppression ---
	SettingsHeading( "Noise Suppression" );
	{
		CvarSliderI( "History Length", r_rtgiHistory, 2, 63, "Max frames NRD's ReBLUR accumulates for the GI radiance, used "
			"only while History (ms) is 0 (the default 192 ms overrides it). Too short and single pixels 'fry' (noise/flicker), "
			"too long and a switched-off light or stale bounce lingers. NRD's own default is 30. (r_rtgiHistory)" );
		CvarSliderF( "History (ms)", r_rtgiHistoryMs, 0.0f, 2000.0f, "%.0f", "The GI history length in MILLISECONDS instead of "
			"frames: > 0 converts to frames from a 0.2 s low-passed frame rate, so the accumulation window is the same TIME at "
			"any frame rate (the fast history scales with it). Overrides History Length while > 0. 0 = use History Length in "
			"frames. Default 192. (r_rtgiHistoryMs)" );
		CvarSliderF( "Fast-History Clamp", r_rtgiFastClamp, 1.0f, 3.0f, "%.1f", "NRD ReBLUR fastHistoryClampingSigmaScale - how "
			"tightly the slow (smooth) history is clamped to the fast (responsive) one. 2.0 = NRD default; the NRD sample ships "
			"1.5 ('works well even for dirty signals'). Lower = less ghosting / lag but more flicker on the 1-spp bounce, higher "
			"= smoother but laggier on a change. Default 1.5. (r_rtgiFastClamp)" );
		CvarSliderF( "History Confidence", r_rtgiConfidence, 0.0f, 16.0f, "%.1f", "Per-pixel history rejection where this frame's "
			"bounce disagrees with last frame's reprojected result (a lit edge moving, a light toggling) - kills edge ghosting/"
			"trailing without the flat-area dimming a global antilag causes. Higher = more aggressive (sharper edges, more noise "
			"on them); 0 = off (NRD's built-in antilag only). Default 0.3. (r_rtgiConfidence)" );
		ImGui::EndDisabled();	// giRidesDI (Debug View .. History Confidence)
		CvarSliderF( "Emissive Clamp", r_rtgiEmissiveClamp, 0.0f, 16.0f, "%.2f", "Ceiling on a single bounce ray's emissive "
			"contribution before denoising. Small bright emitters are the worst 1-spp input (hit = big spike, miss = zero), and "
			"that variance denoises into grain/colour blotches; clamping the peak cuts it. Lower = cleaner/dimmer glow bleed, "
			"higher = brighter/noisier; ~16 effectively disables it. Default 0.15 (lowered from 0.38 to tame strobing light "
			"fixtures scattering the bounce into 'raindrops'). Also applies to the bounce ReSTIR DI carries. (r_rtgiEmissiveClamp)" );
	}

	// --- Appearance / strength ---
	SettingsHeading( "Appearance" );
	{
		CvarSliderF( "Light Scale", r_rtgiLightScale, 0.0f, 8.0f, "%.2f", "Brightness of the diffuse lighting evaluated at a bounce "
			"hit. Raise for stronger colour bleed, lower if bounced light overpowers the direct lighting. (r_rtgiLightScale)" );
		CvarSliderF( "Emissive", r_rtgiEmissive, 0.0f, 16.0f, "%.2f", "How brightly a self-illuminated surface (neon, light tile) "
			"contributes when a bounce ray hits it, so glowing sources bleed their colour into the room. 0 = emitters bounce "
			"nothing. (r_rtgiEmissive)" );
		CvarSliderF( "Ray Length", r_rtgiRadius, 8.0f, 4096.0f, "%.0f units", "How far a bounce ray looks for the surface whose "
			"light it gathers. Longer = broader colour bleed and more distant bounce; shorter concentrates GI nearby and is "
			"cheaper on traversal. Default 1440. (r_rtgiRadius)" );
		if ( !giRidesDI ) {
			DrawFlashBounceControls();				// RT tier: the RT GI pass runs it (Path Tracing: the ReSTIR DI group)
		}
	}

	// --- Irradiance cache: multi-bounce (docs/rtx-irradiance-cache.md) ---
	SettingsHeading( "Irradiance Cache (multi-bounce)" );
	{
		CvarCheckbox( "Irradiance Cache", r_rtgiCache, "A world-space, camera-adaptive hashed cache of the INDIRECT light every "
			"surface receives, learned from the GI bounce at each pixel and read back where a bounce ray lands - so a bounce hit "
			"is lit by the light bouncing onto IT too. Over a few frames the one bounce becomes all orders of diffuse bounce "
			"(corridor side walls, undersides and ceilings lit from below stop being black) and the bounce the denoiser sees is "
			"smoother. Off = the one-bounce GI as before. (r_rtgiCache)" );
		ImGui::BeginDisabled( !r_rtgiCache.GetBool() );
		CvarCheckbox( "Path Tail (serve the bounce)", r_rtgiCacheTail, "Tail mode, only while DI lights the scene (dude_rtx 2): a "
			"converged cell stores the surface's whole OUTGOING light and SERVES the bounce hit - the hit reads the cached value "
			"(plus its own emissive) and skips its light loop and shadow ray, so the gather is cheaper and the bounce the denoiser "
			"sees is cell + frame averaged (far less 1-spp noise) instead of a single direct shade. Off = indirect-only: the cell "
			"holds only the second-and-later-bounce light added on top of the hit's full live shade (the original behaviour). A "
			"change clears and re-learns the cache. (r_rtgiCacheTail)" );
		CvarSliderF( "Serve Error", r_rtgiCacheServeError, 0.0f, 1.0f, "%.2f", "Tail mode: how a cell decides it is converged "
			"enough to serve a bounce hit. > 0 = by variance: serve only once the mean's relative standard error is within this "
			"fraction, so a cell that has aged in but is still noisy keeps shading live until it settles - softens the pop as a "
			"cell converges, for a few more live-shaded hits (~0.2 ms gather). 0.33 (default) is the tuned sweet spot; lower = "
			"stricter / cleaner, higher = looser. 0 = by age instead (serve once the cell has >= 4 frames; the original C6 A/B). "
			"The Servable cache view shows which cells pass. (r_rtgiCacheServeError)" );
		CvarSliderF( "Cache Weight", r_rtgiCacheScale, 0.0f, 2.0f, "%.2f", "Weight of the cached (second and later bounce) light "
			"added at a bounce hit. 1 = physical; lower for a subtler multi-bounce fill. Default 1.5. (r_rtgiCacheScale)" );
		CvarSliderF( "Cache History (ms)", r_rtgiCacheHistoryMs, 0.0f, 2000.0f, "%.0f ms", "How long a cell remembers, in "
			"milliseconds (the same TIME at 60 or 144 Hz): how long a switched or swinging light's OLD indirect contribution "
			"can linger against how smooth the cached term is. Default 420. 0 = use the frame count below. (r_rtgiCacheHistoryMs)" );
		ImGui::BeginDisabled( r_rtgiCacheHistoryMs.GetFloat() > 0.0f );
		CvarSliderI( "Cache History (frames)", r_rtgiCacheHistory, 1, 255, "Frames of memory per cell (Nmax), used only while "
			"Cache History (ms) is 0. (r_rtgiCacheHistory)" );
		ImGui::EndDisabled();
		CvarSliderF( "Cell Angle", r_rtgiCacheCellAngle, 0.001f, 0.02f, "%.4f", "Cache cell width per unit of eye distance "
			"(tan of half the cell's screen angle; 0.004 is ~10 pixels at 1440p). Smaller = sharper indirect light, fewer "
			"thin-wall leaks, slower convergence; larger = smoother, blurrier, leaks sooner. Default 0.0027. (r_rtgiCacheCellAngle)" );
		{
			if ( SettingsRow( "Cells", "r_rtgiCacheSlotsLog2" ) ) {
			int slotsIdx = idMath::ClampInt( 0, 3, r_rtgiCacheSlotsLog2.GetInteger() - 19 );
			ImGui::SetNextItemWidth( 240.0f );
			if ( ImGui::Combo( "Cells##rtgiCacheSlots", &slotsIdx, "512K cells (2 x 10 MB)\0" "1M cells (2 x 20 MB)\0" "2M cells (2 x 40 MB)\0" "4M cells (2 x 80 MB)\0" ) ) {
				r_rtgiCacheSlotsLog2.SetInteger( 19 + slotsIdx );
			}
			CvarTip( r_rtgiCacheSlotsLog2,  "Cache size. More cells = fewer collisions and dropped updates in large open areas; a change re-allocates "
				"and clears the cache. Default 2M. (r_rtgiCacheSlotsLog2)" );
			}
		}
		CvarCheckbox( "Gradient Reset", r_rtgiCacheReset, "Let the DI gradient restart a cell's history where the direct light "
			"changed by more than 35% (a switched or swinging light), so the cached indirect term follows at the DI's own speed. "
			"Diagnostic A/B: if the activity view keeps flashing red in a static scene, compare off and on. (r_rtgiCacheReset)" );
		{
			if ( SettingsRow( "Cache View", "r_rtgiCacheDebug" ) ) {
			int dbg = idMath::ClampInt( 0, 6, r_rtgiCacheDebug.GetInteger() );
			ImGui::SetNextItemWidth( 240.0f );
			if ( ImGui::Combo( "Cache View##rtgiCacheDebug", &dbg, "Off\0Cell colouring\0Cached value\0Cell age\0Cell history (N)\0Cell activity (reset / fresh)\0Servable (tail mode)\0" ) ) {
				r_rtgiCacheDebug.SetInteger( dbg );
			}
			CvarTip( r_rtgiCacheDebug,  "Overlay the cache over the view: 'Cell colouring' tints every cell (dim = not in the cache yet) and "
				"proves the keying - cells must stay the same size on screen as you move and split at normal-bin faces; "
				"'Cached value' shows the learned indirect light per cell; 'Cell age' frames since a cell's last update (white "
				"= evictable, dark red = absent); 'Cell history' N over Nmax (black = absent, 15% grey = just created, white = "
				"converged); 'Cell activity' red = reset this frame, green = created / seeded this frame, grey = steady - a "
				"static scene must settle to all grey; 'Servable' (tail mode) white where a cell is converged + fresh enough "
				"to serve the bounce hit, so a static view goes white in ~1 s. (r_rtgiCacheDebug)" );
			}
		}
		ImGui::EndDisabled();	// r_rtgiCache
	}

	ImGui::EndDisabled();	// rtCapable
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_RTEmitters()
{
	// EMISSIVE LIGHTS (docs/rtx-experimental-lighting.md E2 v3): every knob of the mode in one place, for tuning. The
	// map's self-illuminated surfaces are rows of the scene-light buffer next to the placed lights; the placed lights whose
	// fixture they are get dropped. Keep this in step with the r_rtEmissive* cvars (RenderSystem_init.cpp).
	const bool rtCapable = R_SupportsRayTracing();
	// header switch = emissive mode; not gating the body (the emitters can light the GI bounce alone, below)
	if ( BeginSettingsGroup( "RT Emitters", &r_rtEmissiveLighting, nullptr, false ) ) {

	if ( !rtCapable ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	SettingsNoteDisabled( "The map's self-illuminated surfaces as real area lights (Path Tracing tier)." );
	ImGui::Spacing();
	ImGui::BeginDisabled( !rtCapable );

	// ===== Mode =====
	SettingsHeading( "Mode" );
	SettingsNoteDisabled( "The header switch is Emissive Mode: the surfaces the map's Light Editor setup makes emit light the scene, and the lights it deletes go." );
	CvarCheckbox( "Emitters at the GI Bounce", r_rtEmissiveBounce, "The emitting surfaces light the GI bounce's hit points like "
		"any light. Works in BOTH modes: with Emissive Mode off the placed lights keep the direct term and the emitters only add "
		"to the GI (needs the Emitter Table on); with it on, walls lit only by emitters bounce. (r_rtEmissiveBounce)" );
	ImGui::BeginDisabled( !r_rtEmissiveLighting.GetBool() && !r_rtEmissiveBounce.GetBool() );

	// ===== Brightness =====
	SettingsHeading( "Brightness" );
	CvarSliderF( "Emitter Intensity", r_rtEmissiveIntensity, 0.0f, 8.0f, "%.2f", "A trim on every emitter's radiance; 1 = as "
		"authored in the Light Editor. (r_rtEmissiveIntensity)" );
	CvarSliderF( "Max Matched Radiance", r_rtEmissiveMaxRadiance, 1.0f, 512.0f, "%.0f", "The brightest radiance the power match "
		"may give a surface without an authored radiance (a small patch matched to a big light would otherwise blaze). "
		"(r_rtEmissiveMaxRadiance)" );

	// ===== Physical =====
	SettingsHeading( "Physical" );
	ImGui::TextDisabled( "Every emitter is physical: its radiance and the inverse square, no reach." );
	CvarSliderF( "Cull Irradiance", r_rtEmissiveCullIrradiance, 0.0005f, 0.05f, "%.4f", "The irradiance (radiance x area / "
		"distance^2) below which an emitter no longer counts: where each emitter's light ends. Lower = lights farther, more "
		"candidates per grid cell. (r_rtEmissiveCullIrradiance)" );
	CvarCheckbox( "Auto Exposure (eye adaptation)", r_rtEmissiveAutoExposure, "Run the HDR eye adaptation while physical "
		"emitters light the scene - its own range / speed / key / metering knobs (HDR section) apply. Physical light has far more "
		"dynamic range than the placed lights the maps were lit for. (r_rtEmissiveAutoExposure)" );

	// ===== Light Editor (emissive/<map>.cfg; replaced the Emitter Editor and emitters.cfg, 2026-10-31) =====
	SettingsHeading( "Light Editor" );
	if ( !s_rows.filtering ) {
	if ( ImGui::Button( "Enter look mode" ) ) {
		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "editLights 1\n" );
	}
	AddTooltip( "The Light Editor (docs/rtx-light-editor.md): lights and glowing surfaces drawn by their authored state; right-click "
		"what you point at for its menu - delete lights, make surfaces emit, radiance, tint, emission profile, two-sided. "
		"Per map, in emissive/<map>.cfg. Bind `editLights` to a key to toggle it in game." );
	}

	// ===== Sampling =====
	SettingsHeading( "Sampling" );
	CvarSliderI( "Emitter Samples / pixel", r_rtEmissiveSamples, 1, 16, "Area-light samples averaged per emitter per pixel. A "
		"placed light is a point the reservoir picks reliably; an emitter spreads its energy, so at distance a single sample is "
		"rarely the winner and the denoiser clamps the sparse spikes - the fixture reads far dimmer than the placed light it "
		"replaced. More = the emitter survives the denoiser at range, dearer gather. (r_rtEmissiveSamples)" );
	CvarSliderI( "Grid Candidates / Cell (emissive)", r_rtEmissiveGridSlots, 1, 32, "Light-grid candidates per cell while the "
		"emitters light the scene (the larger of this and the grid's own count). Emissive mode puts more lights in range of a "
		"cell than the placed lights did - a fixture with two emitting surfaces is two rows, an uncovered emitter reaches the "
		"default reach - and a cell that cannot hold them drops the dimmest: a fixture's own room goes dark in cell-shaped "
		"patches. More = dearer gather. A change re-allocates. (r_rtEmissiveGridSlots)" );
	{
		if ( SettingsRow( "Emitter Rows / view", "r_rtEmissiveMaxRows" ) ) {
		int rows = idMath::ClampInt( 0, 4096, r_rtEmissiveMaxRows.GetInteger() );
		ImGui::SetNextItemWidth( 240.0f );
		if ( ImGui::SliderInt( "Emitter Rows / view##rtEmissiveMaxRows", &rows, 0, 4096 ) ) {
			r_rtEmissiveMaxRows.SetInteger( rows );
		}
		CvarTip( r_rtEmissiveMaxRows,  "How many emitting SURFACES a view's scene-light buffer may carry as light rows (the strongest at the eye "
			"win; the light grid then ranks them per cell against the placed lights, so a row costs the same as a placed "
			"light). The buffer holds 4096 fixture rows; the console line 'emissive mode: ...' says how many entered and whether the "
			"cap bit. 0 = no emitter lights. (r_rtEmissiveMaxRows)" );
		CvarResetButton( r_rtEmissiveMaxRows );
		}
	}
	CvarCheckbox( "Analytic Emitter Target", r_rtEmissiveCheapTarget, nullptr );
	ImGui::EndDisabled();	// r_rtEmissiveLighting || r_rtEmissiveBounce

	// ===== Table =====
	SettingsHeading( "Emitter Table" );
	CvarCheckbox( "Emissive Triangle Table", r_rtEmissiveTable, "Gather every self-illuminated triangle of the map (additive "
		"glow stages: neon tubes, light tiles, LED panels, lava - world and static props, including the pure light-source "
		"surfaces that cast no shadow and are not in the ray-tracing scene) into a GPU table with its position, glow "
		"texture and flux, plus a flux CDF for area-light sampling. Built once per level; the console prints a census "
		"(triangle counts, the strongest materials). Use the view below to inspect it. "
		"GUI / video screens are excluded (they keep the Emissive Surfaces fill lights). (r_rtEmissiveTable)" );
	ImGui::BeginDisabled( !r_rtEmissiveTable.GetBool() && !r_rtEmissiveLighting.GetBool() );
	CvarSliderF( "Emissive Scale", r_rtEmissiveScale, 0.0f, 16.0f, "%.2f", "Global multiplier on every emitter's flux and "
		"emitted colour (the stand-in for a per-material intensity table). A change rebuilds the table. (r_rtEmissiveScale)" );
	CvarCheckbox( "Hide Fixture Flares", r_rtEmissiveHideFlares, "Do not draw the flare sprites that sit on light fixtures "
		"which are emitters in the table (Emissive Mode always hides them). (r_rtEmissiveHideFlares)" );

	// ===== Debug =====
	SettingsHeading( "Debug" );
	{
		if ( SettingsRow( "Table View", "r_rtEmissiveTableDebug" ) ) {
		int dbg = idMath::ClampInt( 0, 3, r_rtEmissiveTableDebug.GetInteger() );
		ImGui::SetNextItemWidth( 240.0f );
		if ( ImGui::Combo( "Table View##rtEmissiveTableDebug", &dbg, "Off\0Emitters by texture\0Flux (vs mean)\0Emitted colour\0" ) ) {
			r_rtEmissiveTableDebug.SetInteger( dbg );
		}
		CvarTip( r_rtEmissiveTableDebug,  "Draw the table's triangles over the view, depth-tested against the scene, with their material names. "
			"'Emitters by texture' tints each glow texture its own colour (striped = a pulsing stage colour); 'Flux' shows each triangle's power relative to the table's mean (blue faint, green average, red "
			"4x, white 16x+); 'Emitted colour' is the flat mean radiance the mode lights with. The Light Editor's look mode "
			"(editLights) shows the placed lights and each surface's authored state. (r_rtEmissiveTableDebug)" );
		}
	}
	SettingsNoteDisabled( "Console: rtEmissiveProbe names the surface under the crosshair and the table's verdict on it." );
	ImGui::EndDisabled();	// table

	ImGui::EndDisabled();	// rtCapable
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_ReStirDI()
{
	// Live tuning + debug view for ReSTIR direct lighting (docs/rtx-restir-di.md, H7 'Path Tracing'). A
	// fresh 1-spp direct-lighting gather of the scene lights, denoised by the shared NRD RELAX_DIFFUSE slot.
	// Scene Lighting / Debug View / Sampling / Resolution / Material Detail here; the light grid and the
	// ReLAX denoiser have their own groups (DrawDbgGroup_LightGrid / _DIDenoiser).
	const bool rtCapable = R_SupportsRayTracing();
	if ( BeginSettingsGroup( "ReSTIR Direct Lighting", &r_rtReStirDI ) ) {

	if ( !rtCapable ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	ImGui::BeginDisabled( !rtCapable );



	// ===== Scene Lighting: how DI feeds / composes into the frame =====
	SettingsHeading( "Scene Lighting" );
	CvarCheckbox( "Light the Scene with DI", r_rtReStirDIApply, "The denoised DI, shaded with the G-buffer material "
		"(albedo + GGX roughness/metalness + spec map), becomes the direct lighting of every opaque world surface, "
		"and the forward per-light interaction draws + their shadow work are skipped for every light DI covers. "
		"The view weapon, translucents, blood films, fog/blend + ambient lights and sub-views stay forward. "
		"Off = DI is debug-only and the forward path is untouched. A/B: same look, cheaper in light-dense rooms. "
		"The debug view below overrides this. (r_rtReStirDIApply)" );
	CvarCheckbox( "Weapon Lights Forward", r_rtReStirDIDynamicForward, "Keep the first-person weapon lights "
		"(flashlight, muzzle flash) on the forward per-light path instead of DI - they are masked out of DI's field "
		"anyway. Every other light (including moving, flickering and (re)appearing lights) rides DI + the gradient "
		"confidence, which resets NRD history exactly where the lighting changes. 0 = every light through DI "
		"(laggy flashlight; A/B only). (r_rtReStirDIDynamicForward)" );
	if ( r_rtReStirDI.GetBool() && r_rtReStirDIDynamicForward.GetBool() ) {
		CvarCheckbox( "Weapon Lights Shaded by DI", r_rtReStirDIFlashDirect, "Shade the flashlight and muzzle flashes per pixel "
			"with the same material and ray-traced shadow as every other light, instead of the forward draw. Every pixel traces "
			"them (no random light pick), so there is no noise, no denoiser and no lag, and they show in the DI debug views. "
			"Their shadows are hard (one ray), like Doom 3's. Needs PBR. (r_rtReStirDIFlashDirect)" );
	}
	if ( r_rtReStirDI.GetBool() ) {
		DrawFlashBounceControls();					// Path Tracing: the bounce rides the DI apply (the RT GI group shows it otherwise)
	}

	// ===== Debug View: the DI buffer blitted over the scene =====
	SettingsHeading( "Debug View" );
	{
		if ( SettingsRow( "Debug View", "r_rtReStirDIDebug" ) ) {
		int dbg = idMath::ClampInt( 0, 8, r_rtReStirDIDebug.GetInteger() );
		ImGui::SetNextItemWidth( 240.0f );
		if ( ImGui::Combo( "View##restirDiDebug", &dbg, "Off (lights the scene / hidden)\0Raw 1-spp gather\0NRD-denoised\0"
				"NRD validation overlay\0History length\0Gradient confidence\0Raw gradient\0Disocclusion boost\0Chosen light per pixel\0" ) ) {
			r_rtReStirDIDebug.SetInteger( dbg );
		}
		CvarTip( r_rtReStirDIDebug,  "Blit the DI buffer / a diagnostic over the finished frame ('Light the Scene with DI' is suppressed "
			"while this is on). 'Raw 1-spp gather' = the noisy input before denoising (with Checkerboard on, the traced "
			"half is packed into the buffer's LEFT half - the proof it is live); 'NRD-denoised' = the denoised result "
			"(falls back to raw if it did not run) - both YCoCg-decoded + LINEAR, so read structure/noise not absolute "
			"brightness, and the weapon reads as no-DI. Diagnostics: 'NRD validation overlay' = accumulated frames / "
			"history resets / anti-lag per pixel; 'History length' = accumulated frames (black = fresh, white = full); "
			"'Gradient confidence' = what the gradient feeds NRD (white = trust history, dark = a lighting change here); "
			"'Raw gradient' = red |change| / green magnitude; 'Disocclusion boost' = which pixels got the R3a boost and "
			"why (red = short history at the previous position, green = no previous pixel is this surface, blue = "
			"hysteresis / entered the screen); 'Chosen light per pixel' = each light-buffer row (placed light or emitter row) in "
			"its own colour, black = no light reached the pixel. (r_rtReStirDIDebug)" );
		}
	}

	// ===== Sampling: how the scene lights are picked =====
	SettingsHeading( "Sampling" );
	CvarSliderI( "Candidates", r_rtReStirDICandidates, 0, 128, "Light candidates per pixel before the weighted-reservoir "
		"pick. 0 = every light in the buffer is weighed (exhaustive: no candidate noise, a far dominant light stays at full "
		"strength). N > 0 = N uniform random draws: cheaper in light-dense views, but a rarely-drawn light arrives as "
		"sparse spikes the denoiser clips and reads dimmer. (r_rtReStirDICandidates)" );
	CvarCheckbox( "Cheap RIS Target", r_rtReStirDICheapTarget, "Weigh the gather's candidate lights with a CHEAP target "
		"(unshadowed irradiance - colour x cookie/falloff x N.L - without the GGX material response) and compute the full "
		"PBR shade only ONCE, for the winning light: ~38 cheap evals + 1 full instead of ~38 full, the gather's biggest "
		"cost, at a tiny variance increase on glossy surfaces. Only meaningful with 'Light the Scene'. 0 = full GGX target "
		"per candidate (the A/B). (r_rtReStirDICheapTarget)" );

	// ===== Resolution =====
	SettingsHeading( "Resolution" );
	{
		const float diResStops[]  = { 0.25f, 0.5f, 0.667f, 0.75f, 1.0f };
		const char *diResLabels[] = { "Quarter (1/4)", "Half (1/2)", "Two-thirds (2/3)", "Three-quarter (3/4)", "Full" };
		CvarStopsSliderF( "Gather Resolution", r_rtReStirDIResScale, diResStops, diResLabels, IM_ARRAYSIZE( diResStops ),
			"Fraction of the screen the DI gather (and its NRD denoise) runs at, upscaled back to full res. Direct "
			"lighting is higher-frequency than GI, so dropping below full softens shadow/contact detail more than it "
			"does for RTGI - but it is the single biggest cost lever (~1/scale^2). With RT GI on, the bounce is traced at this "
			"resolution too. Default 3/4. (r_rtReStirDIResScale)" );
	}
	CvarCheckbox( "Checkerboard Gather", r_rtReStirDICheckerboard, "Trace a horizontal checkerboard - half the pixels "
		"(packed into the buffer's left half, the traced parity alternating each frame) - and let NRD reconstruct the "
		"rest from a full-res guide pass + motion vectors, instead of shading every pixel. ~half the gather + "
		"visibility rays, keeping edges sharp (unlike a reduced-res scale). Composes with Gather Resolution (traces "
		"half of those pixels); sharpest at Full. Needs the velocity prepass. (r_rtReStirDICheckerboard)" );
	CvarCheckbox( "Bilateral Upscale", r_rtReStirDIBilateralUpscale, "Upscale a reduced-res gather with a depth+normal-"
		"aware filter instead of plain bilinear, so DI stops bleeding across silhouettes and creases - sharper at edges "
		"for a few extra taps. Inert at Full resolution. Off = the old bilinear look. (r_rtReStirDIBilateralUpscale)" );

	// ===== Material Detail: bump + specular fidelity the denoiser would otherwise blur away =====
	SettingsHeading( "Material Detail" );
	CvarCheckbox( "SH Bump Detail", r_rtReStirDISH, "Denoise as spherical harmonics (RELAX_DIFFUSE_SH): the gather records "
		"the incoming light DIRECTION and the apply re-resolves the FULL-resolution bump normal's cosine per pixel, so "
		"bump-mapped detail (skin pores, wrinkles, cloth weave) survives the denoiser's spatial blur. Brightness-neutral - "
		"a smooth / native surface reads identical to the plain path (the detail appears only where the bump diverges). "
		"0 = plain radiance denoise (no bump detail; the DI Denoiser's Separate GI Denoise also needs this on). (r_rtReStirDISH)" );
	ImGui::BeginDisabled( !r_rtReStirDISH.GetBool() );
	CvarCheckbox( "Specular Reshade", r_rtReStirDISpecReshade, "Needs SH Bump Detail + Light the Scene. Denoise DIFFUSE-only, "
		"then rebuild the specular highlight at FULL resolution in the apply from the SH light direction + the full-res bump "
		"normal + material (a GGX lobe exactly as the forward path's), restoring the sharp glint on skin pores / wet surfaces "
		"/ metal that the soft diffuse-denoised highlight loses. 0 = plain SH (specular folded into the diffuse denoise, "
		"softer). (r_rtReStirDISpecReshade)" );
	ImGui::EndDisabled();

	ImGui::EndDisabled();	// rtCapable
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_LightGrid()
{
	// The RT light grid (docs/rtx-light-grid.md): a world-space ReGIR candidate grid. ReSTIR DI's gather, the GI bounce
	// and the emitters all pick from a point's cell's short list of importance-sampled lights instead of every light.
	const bool rtCapable = R_SupportsRayTracing();
	if ( BeginSettingsGroup( "Light Grid", &r_rtLightGrid ) ) {
	SettingsNoteDisabled( "Shared by ReSTIR DI, the GI bounce and the emitters." );
	// Light grid (docs/rtx-light-grid.md): a world-space ReGIR candidate grid - the gather (and the GI bounce) pick
	// from each point's cell's short list of importance-sampled lights instead of weighing EVERY light.
	{
		ImGui::BeginDisabled( !rtCapable );
		CvarSliderI( "Candidates / Cell", r_rtLightGridSlots, 1, 32, "Lights stored per cell. More = less candidate "
			"noise, closer to exhaustive (a cell with more lights that matter than slots drops the dimmest), but a bigger grid "
			"buffer and a dearer gather. Default 9; emissive mode uses its own count (Emissive Lights group). A change "
			"re-allocates. (r_rtLightGridSlots)" );
		ImGui::BeginDisabled( r_rtEmissiveLighting.GetBool() );
		CvarCheckbox( "Rank by Light Falloff", r_rtLightGridRankLinear, "Rank a cell's candidates by what a light actually "
			"delivers there (colour x (1 - distance / radius), a Doom light's own falloff) instead of the inverse-square proxy. "
			"Always OFF while Emissive Mode is on: with the emitter rows in the buffer the inverse-square rank is what keeps "
			"a room's fixtures in their cells. (r_rtLightGridRankLinear)" );
		ImGui::EndDisabled();
		if ( r_rtEmissiveLighting.GetBool() && !s_rows.filtering ) { ImGui::SameLine(); SettingsNoteDisabled( "(off in Emissive Mode)" ); }
		CvarCheckbox( "Jitter Cell Lookup", r_rtLightGridJitter, "Each pixel (and GI bounce hit) looks its candidates up at a "
			"position jittered by up to half a cell, so neighbouring pixels read neighbouring cells: a light one cell keeps and "
			"the next drops becomes per-pixel noise the denoiser averages instead of a cell-shaped step. (r_rtLightGridJitter)" );
		CvarSliderF( "Cell Size", r_rtLightGridCellBase, 8.0f, 128.0f, "%.0f u", "Cascade-0 cell size in world units "
			"(each further cascade doubles it). Smaller = finer candidate sets near you but the grid re-centres in smaller "
			"steps as you move. Default 24. (r_rtLightGridCellBase)" );
		CvarSliderI( "Resolution", r_rtLightGridRes, 8, 64, "Cells per axis in each cascade (the grid is res^3 x cascades). "
			"Higher = finer candidate sets but more cells to fill and store. Default 32. A change re-allocates. (r_rtLightGridRes)" );
		CvarSliderI( "Cascades", r_rtLightGridCascades, 1, 4, "Camera-centred cascades (each twice the reach of the last). "
			"At the default 16-unit cell size, 4 cascades reach ~+-256/512/1024/2048 u. Default 4. A change re-allocates. (r_rtLightGridCascades)" );
		{
			if ( SettingsRow( "Grid View", "r_rtLightGridDebug" ) ) {
			int gdbg = idMath::ClampInt( 0, 4, r_rtLightGridDebug.GetInteger() );
			ImGui::SetNextItemWidth( 240.0f );
			if ( ImGui::Combo( "Grid View##rtLightGridDebug", &gdbg, "Off\0Cascade\0Candidate count\0Dominant light\0Importance\0" ) ) {
				r_rtLightGridDebug.SetInteger( gdbg );
			}
			CvarTip( r_rtLightGridDebug,  "Debug overlay: 'Cascade' tints each cascade (red near, then green/blue/yellow out); 'Candidate "
				"count' per cell (black = empty / fell back); 'Dominant light' a stable tint of the cell's strongest light "
				"(flicker where two lights are near-equal is just the single-winner view, harmless); 'Importance' the cell's "
				"summed importance. (r_rtLightGridDebug)" );
			}
		}
		ImGui::EndDisabled();
	}

	EndSettingsGroup();
	}
}

static void DrawDbgGroup_DIDenoiser()
{
	// ReSTIR DI's ReLAX denoise (shared NRD slot): spatial A-trous, temporal history and the anti-lag / R1 gradient
	// confidence. Only meaningful while ReSTIR DI runs.
	if ( BeginSettingsGroup( "DI Denoiser (ReLAX)" ) ) {
	if ( !r_rtReStirDI.GetBool() ) {
		SettingsNoteDisabled( "ReSTIR Direct Lighting is off." );
	}
	ImGui::BeginDisabled( !r_rtReStirDI.GetBool() );
	// ===== Spatial Denoise (ReLAX A-trous): the spatial cleanup of the 1-spp signal =====
	// DI is ReLAX-only since R6. These map 1:1 to the NRD ReLAX A-trous settings the DI denoise sets
	// (VulkanBackend::RtaoDenoise); 0 generally means "keep NRD's own default".
	SettingsHeading( "Spatial Denoise (ReLAX A-trous)" );
	CvarSliderI( "History Fix", r_rtReStirDIHistoryFix, 0, 8, "ReLAX historyFixFrameNum - frames of strong SPATIAL "
		"reconstruction where temporal history is thin (a fresh disocclusion or a moving limb): the lever for noise on "
		"MOVING parts. Clamped below the fast-history window. 0 = NRD default (3). (r_rtReStirDIHistoryFix)" );
	CvarSliderF( "Prepass Blur", r_rtReStirDIRelaxPrepass, 0.0f, 100.0f, "%.0f px", "ReLAX diffusePrepassBlurRadius - a "
		"pre-accumulation spatial blur for the 1-spp input. Remix direct light ships 0; NRD default 30. A few px can help "
		"the no-spatial-reuse gather, but too large blobs sparse bright samples. (r_rtReStirDIRelaxPrepass)" );
	CvarSliderF( "Phi Luminance", r_rtReStirDIRelaxPhi, 0.1f, 8.0f, "%.1f", "ReLAX diffusePhiLuminance - the A-trous "
		"luminance edge-stopping sensitivity. Lower = sharper shadow edges, more residual noise. RTXDI sample 1.0, NRD "
		"default 2.0. (r_rtReStirDIRelaxPhi)" );
	CvarSliderI( "A-trous Iterations", r_rtReStirDIRelaxAtrous, 2, 8, "ReLAX atrousIterationNum [2;8] - the spatial filter "
		"passes. More = cleaner but softer + costlier (this is the biggest ReLAX cost lever). NRD default 5; we ship 4. "
		"(r_rtReStirDIRelaxAtrous)" );
	CvarSliderI( "Variance History", r_rtReStirDIRelaxVarianceHist, 0, 10, "ReLAX spatialVarianceEstimationHistoryThreshold "
		"- below this history length the variance is estimated spatially. RTXDI sample 1, NRD default 3. (r_rtReStirDIRelaxVarianceHist)" );
	CvarSliderF( "Confidence Relax", r_rtReStirDIRelaxConfRelax, 0.0f, 2.0f, "%.2f", "ReLAX confidenceDrivenRelaxationMultiplier "
		"- where the gradient confidence is low, relax the A-trous luminance / normal edge-stopping. Remix direct: 0.7. 0 = off. "
		"(r_rtReStirDIRelaxConfRelax)" );
	CvarSliderF( "Edge-Stop Relax", r_rtReStirDIEdgeStop, 0.0f, 16.0f, "%.1f", "Scales ReLAX's normal edge-stopping "
		"(lobeAngleFraction). >1 lets the spatial passes blur ACROSS depth/normal edges - the only lever that reaches "
		"sub-pixel GRATE noise the others can't, at the cost of softening that fine detail. 1 / 0 = no scaling. (r_rtReStirDIEdgeStop)" );
	CvarCheckbox( "Anti-Firefly", r_rtReStirDIRelaxFirefly, "ReLAX enableAntiFirefly - clamps lone bright fireflies (+7-10% "
		"ReLAX cost). NRD default off; Remix / the RTXDI sample ship it on. (r_rtReStirDIRelaxFirefly)" );

	// ===== Temporal History: how long the denoiser accumulates + disocclusion handling =====
	SettingsHeading( "Temporal History" );
	CvarSliderF( "History (ms)", r_rtReStirDIHistoryMs, 0.0f, 2000.0f, "%.0f ms", "History window in MILLISECONDS instead "
		"of frames (converted per frame from a 0.2 s low-passed FPS), so the window is the same wall-clock time at 60 or "
		"144 Hz. Short on purpose so flickering / switched lights respond; with RT GI on and the bounce combined, the bounce "
		"shares it (see Separate GI Denoise). Default 450. 0 = use History Length in frames. (r_rtReStirDIHistoryMs)" );
	ImGui::BeginDisabled( r_rtReStirDIHistoryMs.GetFloat() > 0.0f );
	CvarSliderI( "History Length", r_rtReStirDIHistory, 2, 63, "Max frames NRD accumulates for the DI radiance "
		"(ReLAX diffuseMaxAccumulatedFrameNum), used only while History (ms) is 0. Too short and single pixels 'fry', too "
		"long and a switched-off/occluded light lingers. NRD default 30. (r_rtReStirDIHistory)" );
	ImGui::EndDisabled();
	CvarSliderF( "Disocclusion", r_rtReStirDIDisocclusion, 0.005f, 0.05f, "%.3f", "NRD disocclusionThreshold - relative "
		"(slope-scaled) depth difference above which reprojected history is rejected as a different surface. Looser = fewer "
		"FALSE resets on movers / the weapon, at some bleed across real depth edges. NRD range 0.01..0.02. (r_rtReStirDIDisocclusion)" );
	CvarSliderI( "Disocclusion Boost", r_rtReStirDIBoost, 0, 4, "R3a: K independent light picks + K visibility rays on YOUNG "
		"pixels (just revealed - a mover's wake, a screen edge while turning, a camera cut), averaging to 1/K the variance so "
		"the denoiser does not widen its filter and smear the neighbouring shadow across the refill (the dark trail behind a "
		"walking NPC, the look-away wash). 0 / 1 = off, 2..4 = K (default 3, ~1 ms while moving). (r_rtReStirDIBoost)" );
	CvarSliderF( "Boost History", r_rtReStirDIBoostHistory, 0.0f, 63.0f, "%.0f", "NRD history length (frames) below which a "
		"pixel ALSO gets the boosted picks; held until 2x this. 0 = history trigger OFF (only true disocclusions + pixels "
		"entering the screen are boosted - boosting the short-history footprints of flickering lights cost ~1.4 ms standing "
		"still). Default 2. (r_rtReStirDIBoostHistory)" );

	// ===== Separate GI Denoise (docs/rtx-restir-di.md): the RT GI bounce on its own ReLAX with a long history =====
	SettingsHeading( "Separate GI Denoise" );
	{
		const bool giSepPossible = r_rtgi.GetBool() && r_rtReStirDISH.GetBool();
		ImGui::BeginDisabled( !giSepPossible );
		CvarCheckbox( "Separate GI Denoise", r_rtReStirDIGiSeparate, "Denoise the RT GI bounce APART from the direct light, "
			"on its own ReLAX with a long history, instead of inside DI's short, flicker-tuned history. The bounce is sparse (a "
			"ray lands on the bright patch beside a strong light on some frames, misses it on others), so on DI's history it "
			"BOILS under strong lights, worst in Emissive Mode. Same look otherwise (added back before the bump-detail resolve "
			"and the specular reshade); DI's own response is unchanged; the bounce lags a light change a little more. Costs a "
			"second ReLAX dispatch (r_vkGpuTime: restir.di.denoise.gi + restir.di.gicopy). Needs RT GI + SH Bump Detail. "
			"Toggling rebuilds the denoiser (a short hitch). Default on. (r_rtReStirDIGiSeparate)" );
		ImGui::EndDisabled();
		if ( !giSepPossible && !s_rows.filtering ) { ImGui::SameLine(); SettingsNoteDisabled( "(needs RT GI + SH Bump Detail)" ); }
		ImGui::BeginDisabled( !giSepPossible || !r_rtReStirDIGiSeparate.GetBool() );
		CvarSliderF( "  GI History (ms)", r_rtReStirDIGiHistoryMs, 50.0f, 4000.0f, "%.0f ms", "The separate bounce's ReLAX "
			"history in milliseconds. Longer = calmer bounce, slower to follow a light change. Default 2000. (r_rtReStirDIGiHistoryMs)" );
		CvarSliderF( "  GI Fast History (ms)", r_rtReStirDIGiFastMs, 0.0f, 2000.0f, "%.0f ms", "Its fast history: bounds how "
			"long the bounce of a switched light can trail. Lower if a light's bounce lingers, raise if it boils. Default 500. "
			"(r_rtReStirDIGiFastMs)" );
		CvarSliderF( "  GI Fast Clamp", r_rtReStirDIGiFastClamp, 1.0f, 3.0f, "%.1f", "Its fastHistoryClampingSigmaScale [1;3]: how "
			"tightly the long history is clamped to the fast one. Higher = calmer, laggier. DI uses Fast Clamp. Default 2.5. "
			"(r_rtReStirDIGiFastClamp)" );
		CvarSliderF( "  GI Prepass Blur", r_rtReStirDIGiPrepass, 0.0f, 100.0f, "%.0f px", "Its diffusePrepassBlurRadius: spreads "
			"the sparse bounce hits before they enter history. NRD default 30 (DI uses 12). (r_rtReStirDIGiPrepass)" );
		CvarSliderF( "  GI Phi Luminance", r_rtReStirDIGiPhi, 0.1f, 10.0f, "%.1f", "Its A-trous luminance edge stopping. Alone the "
			"bounce is far noisier for its brightness than direct light, so DI's tight value stops the filter at the noise "
			"(blotches = boiling). Higher = smoother, may bleed bounce light across edges. NRD default 2.0. (r_rtReStirDIGiPhi)" );
		CvarSliderI( "  GI A-trous Iterations", r_rtReStirDIGiAtrous, 2, 8, "Its spatial passes - the cost lever of this "
			"dispatch (3 or 2 to trim). Default 4. (r_rtReStirDIGiAtrous)" );
		CvarCheckbox( "  GI Anti-Firefly", r_rtReStirDIGiFirefly, "Clip isolated bright bounce samples (a ray that found the hot "
			"patch by a strong light). DI keeps it off (it clipped flicker transients); off here if bright bounce spots look "
			"dimmed. Default on. (r_rtReStirDIGiFirefly)" );
		ImGui::EndDisabled();
	}

	// ===== Anti-lag & Gradient Confidence: the two INTERLOCKED lag-mitigation mechanisms (one replaces the other) =====
	// collapsed by default: 14 interlocked knobs (flat while searching)
	const bool antilagOpen = s_rows.filtering || ImGui::TreeNode( "Anti-lag & Gradient Confidence" );
	if ( antilagOpen ) {
	SettingsNoteDisabled( "NRD built-in fast-history anti-lag" );
	CvarSliderF( "Fast History (ms)", r_rtReStirDIRelaxFastMs, 0.0f, 250.0f, "%.0f ms", "The short 'fast' history in TIME "
		"(converted through the frame rate every frame, like the main history): ReLAX clamps the long history to it, so it "
		"bounds how long any change can trail. RTXDI: main / 6 (360 -> 60 ms); Remix direct: 1 frame. 0 = use the frame "
		"count below. (r_rtReStirDIRelaxFastMs)" );
	ImGui::BeginDisabled( r_rtReStirDIRelaxFastMs.GetFloat() > 0.0f );
	CvarSliderI( "Fast History (frames)", r_rtReStirDIRelaxFast, 1, 63, "ReLAX diffuseMaxFastAccumulatedFrameNum as a frame "
		"count - used only while Fast History (ms) is 0 (8 frames are 200 ms of trail at 40 fps but 55 ms at 144). Remix "
		"direct light ships 1 ('to reduce trail'); NRD default 6. (r_rtReStirDIRelaxFast)" );
	ImGui::EndDisabled();
	CvarSliderF( "Fast Clamp", r_rtReStirDIFastClamp, 1.0f, 3.0f, "%.1f", "ReLAX fastHistoryClampingSigmaScale [1;3] - how "
		"tightly the slow history is clamped to the fast one. Lower = less lag, more flicker. NRD default 2.0; the NRD sample "
		"uses 1.5. (r_rtReStirDIFastClamp)" );
	// Interlock: Gradient Confidence (below) REPLACES NRD's built-in anti-lag - running both double-rejects
	// history on every lighting change. So anti-lag is forced inert while the gradient is on (RhiWorld.cpp's
	// da.antilagOff); grey it out here to match the engine.
	ImGui::BeginDisabled( r_rtReStirDIGradient.GetBool() );
	CvarCheckbox( "Anti-lag", r_rtReStirDIAntilag, "NRD's built-in luminance anti-lag. On = NRD defaults; off = inert (the "
		"baseline NRD recommends for an initial integration and for the gradient confidence). Forced OFF while "
		"Gradient Confidence is on - the gradient is its targeted replacement. (r_rtReStirDIAntilag)" );
	if ( r_rtReStirDIGradient.GetBool() ) {
		SettingsNoteDisabled( "  (off - Gradient Confidence replaces it)" );
	}
	ImGui::EndDisabled();
	ImGui::Spacing();
	SettingsNoteDisabled( "R1 temporal gradient (the anti-lag replacement)" );
	CvarCheckbox( "Gradient Confidence", r_rtReStirDIGradient, "Re-shade last frame's chosen light at the reprojected "
		"surface under this frame's lights, A-trous filter the change, and feed NRD IN_DIFF_CONFIDENCE so history is dropped "
		"ONLY where the lighting really changed (RTXDI / Q2RTX recipe). The DI anti-lag; default on. (r_rtReStirDIGradient)" );
	ImGui::BeginDisabled( !r_rtReStirDIGradient.GetBool() );
	CvarSliderF( "  Power", r_rtReStirDIGradientPower, 1.0f, 32.0f, "%.0f", "Sharpening power of (1 - relative change) -> "
		"confidence. Higher = a smaller change already rejects history. RTXDI / Remix 8. (r_rtReStirDIGradientPower)" );
	CvarSliderF( "  Rise Smoothing", r_rtReStirDIGradientHistory, 0.0f, 32.0f, "%.0f", "Hold (frames): confidence drops at "
		"once after a change and recovers over this many frames, so a spot a shadow just left keeps a short history while it "
		"refills instead of snapping back to the stale one. Remix holds 8; default 14; 0 = none. (r_rtReStirDIGradientHistory)" );
	CvarSliderF( "  Floor", r_rtReStirDIGradientFloor, 0.0f, 1.0f, "%.2f", "Minimum confidence (ReLAX applies it directly). "
		"Remix 0.1. (r_rtReStirDIGradientFloor)" );
	CvarSliderF( "  Darkness Bias", r_rtReStirDIGradientBias, 0.0f, 1.0f, "%.3f", "Darkness bias added to the change's "
		"denominator (RTXDI darknessBias) so dark-on-dark flicker does not read as a 100% change. (r_rtReStirDIGradientBias)" );
	CvarSliderF( "  Deadzone", r_rtReStirDIGradientDeadzone, 0.0f, 0.9f, "%.2f", "Relative per-light change below which "
		"nothing counts as a lighting change - keeps Doom's authored subtle flicker from resetting history; a light switching "
		"off is still a 100% change. Default 0.12. (r_rtReStirDIGradientDeadzone)" );
	CvarSliderF( "  Static Threshold", r_rtReStirDIGradientStatic, 0.0f, 16.0f, "%.1f", "Tolerance (full-res px) for treating "
		"a surface point as static and re-shading it at its exact stored previous position, so a static world under a static "
		"light compares bit-identical (no jitter frying). It measures the motion the CAMERA does not explain, so it holds "
		"while turning. 0 = never static. (r_rtReStirDIGradientStatic)" );
	CvarSliderI( "  Stratum", r_rtReStirDIGradientStratum, 2, 6, "One re-shade + one ray per NxN block of the gather res. "
		"3 = RTXDI (1/9 of pixels); 5 = NRD's 1/5 res (~1/3 the cost). The A-trous reach scales with it. (r_rtReStirDIGradientStratum)" );
	CvarSliderI( "  Filter Passes", r_rtReStirDIGradientFilterPasses, 0, 4, "A-trous passes over the gradient (strides "
		"1/2/4/8). 4 = RTXDI (wide, smooth reset); 2 hugs a change tighter (a walking NPC's shadow edge); 0 = unfiltered. "
		"EXACT detections are max-spread by one stratum on the first pass instead of averaged, so thin trailing bands and "
		"small shadows keep their full strength. (r_rtReStirDIGradientFilterPasses)" );
	CvarSliderF( "  Reset Threshold", r_rtReStirDIGradientReset, 0.0f, 1.0f, "%.2f", "Where an EXACT detected change (past "
		"the Deadzone) reaches this, the pixel's ReLAX history is RESET as a true disocclusion and rebuilt cleanly from the "
		"current frame (NRD disocclusion-threshold mix), instead of merely trusted less - low confidence alone leaves a "
		"stale shadow fading out. Lower = more resets (crisper moving shadows, a little more noise where they pass); "
		"0 = off (confidence only). (r_rtReStirDIGradientReset)" );
	ImGui::EndDisabled();	// r_rtReStirDIGradient
	if ( !s_rows.filtering ) {
		ImGui::TreePop();
	}
	}	// antilagOpen
	ImGui::EndDisabled();	// r_rtReStirDI
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_ContactShadows()
{
	// Screen-space contact shadows (docs/contact-shadows.md): a short per-light depth march that
	// grounds the small geometry shadow maps miss - dropped pickups, thin props, weapon detail,
	// feet. Raster tiers (opengl3 + Vulkan); at Path Tracing r_rtAllLights covers it, so leave
	// this off there. Not preset-wired - a look change, tuned live here.
	const bool backendOk = R_BackendSupportsEnhancements();
	if ( BeginSettingsGroup( "Contact Shadows", &r_contactShadows,
			"r_contactShadows: march the depth buffer from each lit pixel toward the light and darken where a "
			"nearer occluder is found. Grounds small props/pickups/weapon detail/feet that shadow maps are too "
			"coarse to catch. opengl3/Vulkan only. Automatically disabled while RT all-lights is on "
			"(Path Tracing's per-light RT rays supersede it)." ) ) {

		const bool rtAll = r_rtAllLights.GetBool();
		if ( !backendOk ) {
			SettingsNoteDisabled( "Needs the opengl3 or Vulkan backend." );
		} else if ( rtAll ) {
			SettingsNoteDisabled( "Superseded by RT all-lights (Path Tracing) - inactive while that is on." );
		}
		ImGui::BeginDisabled( !backendOk || rtAll );

		CvarSliderF( "Strength", r_contactShadowStrength, 0.0f, 1.0f, "%.2f", "how much a found occluder dims the light (0 = none, 1 = full black "
			"at the contact). Faded by march distance so a nearer occluder darkens more. Default 0.5." );

		CvarSliderF( "March Length", r_contactShadowLength, 1.0f, 128.0f, "%.0f", "how far toward the light the depth march reaches, world units. Short "
			"= tight contact grounding; long = broader but coarser and dearer. Clamped to the distance to the "
			"light. Default 4." );

		CvarSliderF( "Occluder Thickness", r_contactShadowThickness, 0.5f, 128.0f, "%.0f", "a depth sample nearer than the ray by more than this is treated as "
			"background, not an occluder. Too low = shadows drop out behind thin geometry; too high = haloing / "
			"over-occlusion. Default 23." );

		CvarSliderI( "March Steps", r_contactShadowSteps, 2, 32, "depth-march samples per lit pixel. More = smoother/further-reaching, "
			"dearer. Runs per light, so keep it low (watch r_gl3GpuTime / r_vkGpuTime). Set by the quality preset: "
			"Medium 2, High 4, Ultra 6, Nightmare 8 (Potato and Low have contact shadows off)." );

		CvarSliderF( "Softness", r_contactShadowSoftness, 0.0f, 45.0f, "%.0f deg", "edge softness: half-angle of the cone the march "
			"spreads over toward the light (each 2x2 pixel block marches four directions and averages them), so the "
			"shadow edge widens with distance from its occluder like a real penumbra. 0 = hard edge. No extra cost. "
			"Default 8." );

		CvarSliderF( "Max Distance", r_contactShadowMaxDist, 0.0f, 4096.0f, "%.0f", "distance fade (world units), shared with RT contact "
			"shadows: contact shadows are a near-field grounding effect, but on distant terrain they only crawl as the view moves (issue #25). "
			"Fades the term out from 0.7x this to this, so far mountains get none while near objects keep their grounding. 0 = no fade. "
			"Default 512; raise if near objects lose their contact shadow too soon." );

		CvarSliderF( "Grazing Bias", r_contactShadowGrazeBias, 0.0f, 16.0f, "%.1f", "optional: pushes the march start off the surface the "
			"more the light grazes it (quadratic in 1-NdotL). Removes grazing self-shadow on near flat ground, but a high value drops the "
			"start into a partial-occlusion zone that shimmers, so the terrain flicker is handled by Max Distance instead. 0 = off. Default 0." );

		ImGui::EndDisabled();	// backendOk
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_RtContactShadows()
{
	// RT contact shadows (r_rtContactShadows, docs/contact-shadows.md): the contact term with the occluder found by a
	// short ray query through the RT scene instead of the depth march. Vulkan + RT hardware, live while RTX builds the
	// scene. The on/off also sits in Graphics -> Shadows -> Ray Tracing (RTX).
	const bool rtCapable = R_SupportsRayTracing();
	if ( BeginSettingsGroup( "RT Contact Shadows", &r_rtContactShadows,
			"r_rtContactShadows: trace one short ray from each lit pixel toward the light through the ray-traced scene and "
			"darken where something is in the way. Vulkan + RT hardware, while ray tracing is on; replaces the screen-space "
			"contact shadows on those lights. Skipped for lights that trace a hard RT shadow ray anyway." ) ) {
		if ( !rtCapable ) {
			SettingsNoteDisabled( "Needs the Vulkan backend and a ray-tracing GPU." );
		}
		ImGui::BeginDisabled( !rtCapable );

		CvarSliderF( "Strength", r_rtContactShadowStrength, 0.0f, 1.0f, "%.2f", "how much an occluder dims the light (0 = none, 1 = full "
			"black at the contact). Faded by the hit distance so a nearer occluder darkens more. Default 0.4." );

		CvarSliderF( "Ray Length", r_rtContactShadowLength, 1.0f, 128.0f, "%.0f", "how far toward the light the ray looks, world units. "
			"Short = tight contact grounding; long = broader. Clamped to the distance to the light. Default 14." );

		CvarSliderF( "Softness", r_rtContactShadowSoftness, 0.0f, 45.0f, "%.0f", "how soft the edge is: the half-angle in degrees "
			"of the cone the rays spread over toward the light (each 2x2 pixel block averages its rays, and every block "
			"points them differently). 0 = hard edge. Default 12." );

		CvarSliderI( "Rays per Pixel", r_rtContactShadowRays, 1, 8, "how many directions each pixel traces inside the softness cone. "
			"With FSR on, 1 is enough: the directions change every frame and FSR averages them into a smooth edge. Without FSR "
			"the edge is fine grain at 1; raise this to smooth it, at that many times the contact-shadow cost. Default 1." );

		CvarSliderF( "Max Distance", r_contactShadowMaxDist, 0.0f, 4096.0f, "%.0f", "distance fade (world units), shared with the "
			"screen-space contact shadows: the rays' screen-locked directions make far terrain crawl as the view moves (issue #25). "
			"Fades the term out from 0.7x this to this. 0 = no fade. Default 512." );

		ImGui::EndDisabled();	// rtCapable
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_DepthOfField()
{
	// Weapon-reload depth-of-field (r_dof): as a weapon reloads, the world beyond it
	// blurs so the view pulls focus onto the gun. Eases in on reload start, holds across
	// multi-shell reloads, eases out at the end. RHI backends only. The on/off toggle now
	// lives in Graphics -> Post-Processing; these are the live tuning sliders.
	if ( BeginSettingsGroup( "Depth of Field", &r_dof ) ) {

		const bool backendOk = R_BackendSupportsEnhancements();
		if ( !backendOk ) {
			SettingsNoteDisabled( "Needs the opengl3 or Vulkan backend." );
		}
		ImGui::BeginDisabled( !backendOk );

		if ( SettingsRow( "Blur Radius", "r_dofBlurRadius" ) ) {
		float radius = r_dofBlurRadius.GetFloat();
		if ( ImGui::SliderFloat( "Blur Radius", &radius, 0.0f, 64.0f, "%.0f" ) ) {
			r_dofBlurRadius.SetFloat( radius );
		}
		CvarTipNamed( "r_dofBlurRadius", "maximum world blur radius in pixels at full focus. "
			"Higher = stronger, dreamier blur; ~6 is a subtle default." );
		if ( RowResetButton( "reset##dofradius" ) ) { r_dofBlurRadius.Reset(); }
		}

		if ( SettingsRow( "Focus Start", "r_dofFocusStart" ) ) {
		float focusStart = r_dofFocusStart.GetFloat();
		if ( ImGui::SliderFloat( "Focus Start", &focusStart, 0.0f, 1.0f, "%.2f" ) ) {
			r_dofFocusStart.SetFloat( focusStart );
		}
		CvarTipNamed( "r_dofFocusStart", "scene depth (0..1, hyperbolic) where the blur starts ramping. "
			"The weapon sits below this and stays sharp - raise it if the gun itself softens." );
		if ( RowResetButton( "reset##dofstart" ) ) { r_dofFocusStart.Reset(); }
		}

		if ( SettingsRow( "Focus End", "r_dofFocusEnd" ) ) {
		float focusEnd = r_dofFocusEnd.GetFloat();
		if ( ImGui::SliderFloat( "Focus End", &focusEnd, 0.0f, 1.0f, "%.2f" ) ) {
			r_dofFocusEnd.SetFloat( focusEnd );
		}
		CvarTipNamed( "r_dofFocusEnd", "scene depth where the blur reaches full strength. "
			"Lower it if the near world stays too sharp." );
		if ( RowResetButton( "reset##dofend" ) ) { r_dofFocusEnd.Reset(); }
		}

		ImGui::Spacing();
		if ( !s_rows.filtering ) { ImGui::Text( "Live reload focus: %.2f", r_weaponReloadFocus.GetFloat() ); }
		AddTooltip( "r_weaponReloadFocus: the current 0..1 envelope the game drives during a reload "
			"(read-only). Watch it rise to 1 while you reload and fall back to 0 after." );

		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

// one VHS look slider (all 0..max floats, read live)
static void VhsSlider( const char *label, const char *cvarName, float maxV, const char *fmt, const char *tip, const char *resetId )
{
	if ( SettingsRow( label, cvarName ) ) {
		float v = cvarSystem->GetCVarFloat( cvarName );
		if ( ImGui::SliderFloat( label, &v, 0.0f, maxV, fmt ) ) { cvarSystem->SetCVarFloat( cvarName, v ); }
		CvarTipNamed( cvarName, tip );
		if ( RowResetButton( resetId ) ) { NamedCvar( cvarName ).Reset(); }
	}
}

static void DrawDbgGroup_Vhs()
{
	// VHS tape (r_postVhs, docs/vhs-post.md) fine-tuning. The on/off toggle lives in Graphics ->
	// Post-Processing; these are the look knobs. Read live (no restart). opengl3 / Vulkan.
	if ( BeginSettingsGroup( "VHS Tape", &NamedCvar( "r_postVhs" ) ) ) {

		const bool backendOk = R_BackendSupportsEnhancements();
		if ( !backendOk ) {
			SettingsNoteDisabled( "Needs the opengl3 or Vulkan backend." );
		}
		ImGui::BeginDisabled( !backendOk );

		if ( SettingsRow( "VHS Tape", "r_postVhs" ) ) {
			bool on = cvarSystem->GetCVarInteger( "r_postVhs" ) > 0;
			if ( ImGui::Checkbox( "VHS Tape##vhsdbg", &on ) ) { cvarSystem->SetCVarInteger( "r_postVhs", on ? 1 : 0 ); }
			CvarTipNamed( "r_postVhs", "the finished frame as a worn VHS recording, before the CRT Monitor." );
		}

		ImGui::BeginDisabled( cvarSystem->GetCVarInteger( "r_postVhs" ) <= 0 );

		if ( SettingsRow( "Vertical Lines", "r_postVhsLines" ) ) {
			int v = idMath::Ftoi( cvarSystem->GetCVarFloat( "r_postVhsLines" ) );
			if ( ImGui::SliderInt( "Vertical Lines", &v, 0, 1080, v > 0 ? "%d" : "display" ) ) { cvarSystem->SetCVarFloat( "r_postVhsLines", (float)v ); }
			CvarTipNamed( "r_postVhsLines", "vertical resolution of the tape picture: 480 = an NTSC frame, 240 = one field "
				"(chunkier). 0 = the display's own rows." );
			if ( RowResetButton( "reset##vhslines" ) ) { NamedCvar( "r_postVhsLines" ).Reset(); }
		}
		VhsSlider( "Colour Bleed", "r_postVhsBleed", 1.0f, "%.2f", "how wide colour smears sideways and how far it lags to "
			"the right of its object. 0 = the least the format allows.", "reset##vhsbleed" );
		VhsSlider( "Edge Sharpening", "r_postVhsSharpen", 1.0f, "%.2f", "the deck's detail enhancer: light / dark halos "
			"ringing beside edges. 0 = off.", "reset##vhssharp" );
		VhsSlider( "Saturation", "r_postVhsSaturation", 1.5f, "%.2f", "colour saturation; worn tape loses colour. "
			"1 = unchanged, 0 = black and white.", "reset##vhssat" );
		VhsSlider( "Tape Noise", "r_postVhsNoise", 1.0f, "%.2f", "snow along the lines plus colour noise (hue wobble, "
			"blotches). 0 = clean.", "reset##vhsnoise" );
		VhsSlider( "Tracking Errors", "r_postVhsTracking", 1.0f, "%.2f", "line jitter, a slow skew, the head-switching "
			"tear along the bottom and a noisy band rolling down the picture now and then. 0 = a perfectly locked deck.",
			"reset##vhstrack" );
		VhsSlider( "Dropouts", "r_postVhsDropouts", 1.0f, "%.2f", "short white streaks where oxide has shed from the tape. "
			"0 = none.", "reset##vhsdrop" );

		ImGui::EndDisabled();	// r_postVhs off
		ImGui::EndDisabled();	// !backendOk
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_Crt()
{
	// CRT monitor emulation (r_postCrt) fine-tuning. The on/off + mask-type selector lives in
	// Graphics -> Post-Processing; these are the look knobs. Read live (no restart). opengl3 / Vulkan.
	if ( BeginSettingsGroup( "CRT Monitor", &NamedCvar( "r_postCrt" ) ) ) {

		const bool backendOk = R_BackendSupportsEnhancements();
		if ( !backendOk ) {
			SettingsNoteDisabled( "Needs the opengl3 or Vulkan backend." );
		}
		ImGui::BeginDisabled( !backendOk );

		if ( SettingsRow( "Scanline Strength", "r_postCrtScanline" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtScanline" );
			if ( ImGui::SliderFloat( "Scanline Strength", &v, 0.0f, 1.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtScanline", v ); }
			CvarTipNamed( "r_postCrtScanline", "how dark the gaps between scanlines get. 0 = none, 1 = full." );
			if ( RowResetButton( "reset##crtscan" ) ) { NamedCvar( "r_postCrtScanline" ).Reset(); }
		}

		if ( SettingsRow( "Scanline Spacing (px)", "r_postCrtScanlinePixels" ) ) {
			int v = idMath::Ftoi( cvarSystem->GetCVarFloat( "r_postCrtScanlinePixels" ) );
			if ( ImGui::SliderInt( "Scanline Spacing (px)", &v, 1, 16 ) ) { cvarSystem->SetCVarFloat( "r_postCrtScanlinePixels", (float)v ); }
			CvarTipNamed( "r_postCrtScanlinePixels", "scanline spacing in WHOLE physical display pixels - snapped to the pixel grid so "
				"lines never beat / bleed against the panel. 2-3 = dense, 4-6 = chunky." );
			if ( RowResetButton( "reset##crtscanpx" ) ) { NamedCvar( "r_postCrtScanlinePixels" ).Reset(); }
		}

		if ( SettingsRow( "Mask Strength", "r_postCrtMask" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtMask" );
			if ( ImGui::SliderFloat( "Mask Strength", &v, 0.0f, 1.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtMask", v ); }
			CvarTipNamed( "r_postCrtMask", "phosphor-mask strength. 0 = none, 1 = full." );
			if ( RowResetButton( "reset##crtmask" ) ) { NamedCvar( "r_postCrtMask" ).Reset(); }
		}

		if ( SettingsRow( "Mask Sharpness", "r_postCrtMaskSharp" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtMaskSharp" );
			if ( ImGui::SliderFloat( "Mask Sharpness", &v, 0.0f, 1.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtMaskSharp", v ); }
			CvarTipNamed( "r_postCrtMaskSharp", "aperture-grille stripe sharpness. 0 = soft, 1 = crisp." );
			if ( RowResetButton( "reset##crtsharp" ) ) { NamedCvar( "r_postCrtMaskSharp" ).Reset(); }
		}

		if ( SettingsRow( "Beam Bleed", "r_postCrtGlow" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtGlow" );
			if ( ImGui::SliderFloat( "Beam Bleed", &v, 0.0f, 1.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtGlow", v ); }
			CvarTipNamed( "r_postCrtGlow", "horizontal beam bleed: bright colours smear sideways into their neighbours like a real "
				"electron beam. 0 = off. On Vulkan the smear is in HDR before the tonemap (highlights bloom then roll off)." );
			if ( RowResetButton( "reset##crtglow" ) ) { NamedCvar( "r_postCrtGlow" ).Reset(); }
		}

		if ( SettingsRow( "Beam Bleed Width", "r_postCrtGlowWidth" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtGlowWidth" );
			if ( ImGui::SliderFloat( "Beam Bleed Width", &v, 0.5f, 6.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtGlowWidth", v ); }
			CvarTipNamed( "r_postCrtGlowWidth", "how far the beam bleed reaches, in display pixels." );
			if ( RowResetButton( "reset##crtglowwidth" ) ) { NamedCvar( "r_postCrtGlowWidth" ).Reset(); }
		}

		if ( SettingsRow( "Brightness Boost", "r_postCrtBrightness" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtBrightness" );
			if ( ImGui::SliderFloat( "Brightness Boost", &v, 0.5f, 3.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtBrightness", v ); }
			CvarTipNamed( "r_postCrtBrightness", "boost to counter the light the mask and scanlines remove. 1 = none." );
			if ( RowResetButton( "reset##crtbright" ) ) { NamedCvar( "r_postCrtBrightness" ).Reset(); }
		}

		if ( SettingsRow( "Curvature", "r_postCrtCurvature" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtCurvature" );
			if ( ImGui::SliderFloat( "Curvature", &v, 0.0f, 0.5f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtCurvature", v ); }
			CvarTipNamed( "r_postCrtCurvature", "barrel curvature of the glass. 0 = flat; the edges bow out to a black bezel." );
			if ( RowResetButton( "reset##crtcurve" ) ) { NamedCvar( "r_postCrtCurvature" ).Reset(); }
		}

		if ( SettingsRow( "Vignette", "r_postCrtVignette" ) ) {
			float v = cvarSystem->GetCVarFloat( "r_postCrtVignette" );
			if ( ImGui::SliderFloat( "Vignette", &v, 0.0f, 1.0f, "%.2f" ) ) { cvarSystem->SetCVarFloat( "r_postCrtVignette", v ); }
			CvarTipNamed( "r_postCrtVignette", "corner darkening. 0 = off." );
			if ( RowResetButton( "reset##crtvig" ) ) { NamedCvar( "r_postCrtVignette" ).Reset(); }
		}

		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_EyeAdaptation()
{
	// HDR eye adaptation (Phase B1) fine-tuning. The on/off toggle lives in
	// Graphics -> Post-Processing (needs r_hdr + a tonemap curve); these are the knobs.
	if ( BeginSettingsGroup( "Eye Adaptation", &NamedCvar( "r_hdrEyeAdaptation" ) ) ) {

		const bool backendOk = R_BackendSupportsEnhancements();
		if ( !backendOk ) {
			SettingsNoteDisabled( "Needs the opengl3 or Vulkan backend." );
		}
		ImGui::BeginDisabled( !backendOk );

		if ( SettingsRow( "Adapt Speed", "r_hdrAdaptSpeed" ) ) {
		float aspeed = cvarSystem->GetCVarFloat( "r_hdrAdaptSpeed" );
		if ( ImGui::SliderFloat( "Adapt Speed", &aspeed, 0.1f, 10.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptSpeed", aspeed );
		}
		CvarTipNamed( "r_hdrAdaptSpeed", "adaptation rate; higher = faster (time constant ~1/speed seconds)." );
		if ( RowResetButton( "reset##eaSpeed" ) ) { ResetNamedCvar( "r_hdrAdaptSpeed" ); }
		}

		if ( SettingsRow( "Brighten in Dark", "r_hdrAdaptBrighten" ) ) {
		float ebri = cvarSystem->GetCVarFloat( "r_hdrAdaptBrighten" );
		if ( ImGui::SliderFloat( "Brighten in Dark", &ebri, 0.0f, 4.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptBrighten", ebri );
		}
		CvarTipNamed( "r_hdrAdaptBrighten", "exposure ADDED to the base Exposure as the scene darkens (dark\n"
			"areas open up). Eases smoothly to this cap, never pins." );
		if ( RowResetButton( "reset##eaBri" ) ) { ResetNamedCvar( "r_hdrAdaptBrighten" ); }
		}

		if ( SettingsRow( "Darken in Light", "r_hdrAdaptDarken" ) ) {
		float edar = cvarSystem->GetCVarFloat( "r_hdrAdaptDarken" );
		if ( ImGui::SliderFloat( "Darken in Light", &edar, 0.0f, 4.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptDarken", edar );
		}
		CvarTipNamed( "r_hdrAdaptDarken", "exposure REMOVED from the base Exposure as the scene brightens\n"
			"(bright scenes dim). Keep small for a mild pull-down." );
		if ( RowResetButton( "reset##eaDar" ) ) { ResetNamedCvar( "r_hdrAdaptDarken" ); }
		}

		if ( SettingsRow( "Reference Luminance", "r_hdrAdaptKey" ) ) {
		float ekey = cvarSystem->GetCVarFloat( "r_hdrAdaptKey" );
		if ( ImGui::SliderFloat( "Reference Luminance", &ekey, 0.005f, 0.08f, "%.3f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptKey", ekey );
		}
		CvarTipNamed( "r_hdrAdaptKey", "the scene luminance treated as neutral (mapped to the base Exposure).\n"
			"Sit it in the middle of the scene's range so both directions engage; too high and every\n"
			"scene reads as 'dark' so it only ever brightens." );
		if ( RowResetButton( "reset##eaKey" ) ) { ResetNamedCvar( "r_hdrAdaptKey" ); }
		}

		if ( SettingsRow( "Metering Region", "r_hdrAdaptCenter" ) ) {
		float ecen = cvarSystem->GetCVarFloat( "r_hdrAdaptCenter" );
		if ( ImGui::SliderFloat( "Metering Region", &ecen, 0.15f, 1.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptCenter", ecen );
		}
		CvarTipNamed( "r_hdrAdaptCenter", "central fraction of the view measured. 1 = whole screen (the dark\n"
			"periphery washes out what you look at); lower = center-weighted, so aiming at a light or a\n"
			"dark corner actually moves the exposure." );
		if ( RowResetButton( "reset##eaCen" ) ) { ResetNamedCvar( "r_hdrAdaptCenter" ); }
		}

		if ( SettingsRow( "Low-light Grain Boost", "r_hdrAdaptGrain" ) ) {
		float egrain = cvarSystem->GetCVarFloat( "r_hdrAdaptGrain" );
		if ( ImGui::SliderFloat( "Low-light Grain Boost", &egrain, 0.0f, 5.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptGrain", egrain );
		}
		CvarTipNamed( "r_hdrAdaptGrain", "raise film grain as the dark-scene brightening ramps up (high-gain\n"
			"sensor/eye noise). 1 = grain ~doubles at full brightening; 0 = off. Needs Film Grain > 0." );
		if ( RowResetButton( "reset##eaGrain" ) ) { ResetNamedCvar( "r_hdrAdaptGrain" ); }
		}

		if ( SettingsRow( "Low-light Desaturation", "r_hdrAdaptDesat" ) ) {
		float edesat = cvarSystem->GetCVarFloat( "r_hdrAdaptDesat" );
		if ( ImGui::SliderFloat( "Low-light Desaturation", &edesat, 0.0f, 1.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptDesat", edesat );
		}
		CvarTipNamed( "r_hdrAdaptDesat", "wash colours toward gray as the dark-scene brightening ramps up\n"
			"(scotopic vision — rods take over in the dark). 0.33 = colours drop to ~67% at full\n"
			"brightening; 0 = off." );
		if ( RowResetButton( "reset##eaDesat" ) ) { ResetNamedCvar( "r_hdrAdaptDesat" ); }
		}

		if ( SettingsRow( "DUDE Adaptive White Point (exp.)", "r_hdrAdaptWhitePoint" ) ) {
		float ewp = cvarSystem->GetCVarFloat( "r_hdrAdaptWhitePoint" );
		if ( ImGui::SliderFloat( "DUDE Adaptive White Point (exp.)", &ewp, 0.0f, 1.0f, "%.2f" ) ) {
			cvarSystem->SetCVarFloat( "r_hdrAdaptWhitePoint", ewp );
		}
		CvarTipNamed( "r_hdrAdaptWhitePoint", "EXPERIMENTAL, DUDE tonemap only: the DUDE shoulder's white point\n"
			"tracks the scene's smoothed brightest metered spot, so a bright lamp/fire core keeps its\n"
			"internal gradient instead of flattening to a white disc when auto-exposure ramps up in the\n"
			"dark. 0 = off (static shoulder); 1 = full tracking. Extend-only — never rolls off harder\n"
			"than the static curve, so turning it up can't crush highlights vs the default." );
		if ( RowResetButton( "reset##eaWP" ) ) { ResetNamedCvar( "r_hdrAdaptWhitePoint" ); }
		}

		ImGui::Spacing();
		if ( SettingsRow( "Debug boxes (exposure / luminance)", "r_hdrEyeAdaptDebug" ) ) {
		bool dbg = cvarSystem->GetCVarBool( "r_hdrEyeAdaptDebug" );
		if ( ImGui::Checkbox( "Debug boxes (exposure / luminance)", &dbg ) ) {
			cvarSystem->SetCVarBool( "r_hdrEyeAdaptDebug", dbg );
		}
		CvarTipNamed( "r_hdrEyeAdaptDebug", "overlay two boxes low on screen — left = adapted exposure,\n"
			"right = measured scene luminance — to see the metering while you tune." );
		}

		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_Geometry()
{
	// Vulkan GPU-offload experiments. All opt-in, off by default: they free CPU front-end
	// time (only a win when CPU-bound), and are groundwork for the RTX pivot (GPU-resident
	// skinned geometry so ray-tracing acceleration structures can be built/refit on-GPU).
	if ( BeginSettingsGroup( "Geometry & Skinning" ) ) {

		// tessellation fine-grain tuning (docs/tessellation.md); the on/off + level live in Graphics -> Tessellation
		SettingsHeading( "Tessellation" );
		ImGui::BeginDisabled( !r_tessellation.GetBool() );
		CvarSliderF( "Min Triangle Size", r_tessMinEdge, 0.0f, 8.0f, "%.2f", "triangles with edges finer than this (world units) stay flat, so dense "
			"detail (eye-sockets, faces) doesn't over-inflate under PN while larger silhouette triangles still "
			"smooth. Raise if faces/fine features distort; lower to smooth more aggressively. Vulkan only." );

		CvarCheckbox( "Log Tessellated Materials", r_tessDebug, "print each material name accepted for tessellation once (with model type and "
			"entity index) to the console, so a mis-tessellated surface can be identified. Vulkan only." );

		CvarSliderF( "Eye Lift (iris offset)", r_tessEyeOffset, 0.0f, 0.2f, "%.3f", nullptr );
		CvarCheckbox( "Deform Once in Compute", r_tessDeform, nullptr );
		ImGui::EndDisabled();	// r_tessellation

		SettingsHeading( "Parallax" );
		ImGui::BeginDisabled( !r_parallax.GetBool() );
		CvarSliderI( "Fewest March Steps", r_parallaxMinSteps, 1, 32, nullptr );
		CvarSliderI( "Most March Steps", r_parallaxMaxSteps, 1, 128, nullptr );
		CvarSliderF( "Grazing Limit", r_parallaxMinAngle, 6.0f, 45.0f, "%.0f deg", "the flattest view angle the relief honours: "
			"surfaces seen flatter than this shift as if seen from it, so floors and walls seen edge-on stop smearing. 6 = the old behaviour." );
		ImGui::EndDisabled();	// r_parallax

		SettingsHeading( "GPU Skinning & Offload (Vulkan)" );

		const bool vk = glConfig.rhiBackend && !glConfig.coreProfile;
		if ( !vk ) {
			SettingsNoteDisabled( "Vulkan backend only — switch to Vulkan in the Graphics tab (needs a renderer restart)." );
		}
		ImGui::BeginDisabled( !vk );

		CvarCheckbox( "GPU skinning", r_gpuSkinning, "skin animated meshes on the GPU. ON by default on Vulkan (and from the "
			"Medium preset up); Potato/Low keep the exact CPU skin as the faithful floor. Offloads the DRAW; the CPU "
			"position skin still runs (it is the monster hit surface). Prerequisite for ray-tracing animated geometry "
			"later. Next map load." );

		CvarCheckbox( "GPU skin seam weld", r_gpuSkinWeld, "weld GPU-derived seam normals for "
			"crack-free PN tessellation, DECOUPLED from lighting (default ON). The geometry normal is welded (seams "
			"do not tear under tessellation) while the shading rebuilds the UN-welded normal from the tangents -- so "
			"there is no hard-edge shading 'cut' either. OFF: bit-identical to the CPU skinner (faithful shading) but "
			"tessellated characters can reopen the seam slits. Needs GPU skinning + r_gpuSkinDerive. Live (refreshes "
			"NPCs on toggle)." );

		ImGui::Separator();

		if ( SettingsRow( "Z-fill offload", "r_vkBdaZfill" ) ) {
		int zfill = cvarSystem->GetCVarInteger( "r_vkBdaZfill" );
		if ( ImGui::Combo( "Z-fill offload", &zfill, "Off\0BDA vertex-fetch\0Batched indirect\0" ) ) {
			cvarSystem->SetCVarInteger( "r_vkBdaZfill", zfill );
		}
		CvarTipNamed( "r_vkBdaZfill", "GPU-driven z-prepass via buffer-device-address vertex fetch (1) and batched "
			"indirect draws (2). Pixel-identical. Currently a wash / slight loss at typical geometry (batch "
			"overhead >= the draw-call savings) — kept as GPU-driven-rendering groundwork for RTX." );
		}

		if ( SettingsRow( "Verbose z-fill log", "r_vkBdaVerbose" ) ) {
		bool bdaVerbose = cvarSystem->GetCVarBool( "r_vkBdaVerbose" );
		if ( ImGui::Checkbox( "Verbose z-fill log", &bdaVerbose ) ) {
			cvarSystem->SetCVarBool( "r_vkBdaVerbose", bdaVerbose );
		}
		CvarTipNamed( "r_vkBdaVerbose", "print the z-fill offload firing counter once/sec (per-draw / batched / "
			"fell-back). Off by default; a diagnostic to confirm the BDA path is active." );
		}

		if ( SettingsRow( "BDA self-test", "r_vkBdaTest" ) ) {
		bool bdaTest = cvarSystem->GetCVarBool( "r_vkBdaTest" );
		if ( ImGui::Checkbox( "BDA self-test", &bdaTest ) ) {
			cvarSystem->SetCVarBool( "r_vkBdaTest", bdaTest );
		}
		CvarTipNamed( "r_vkBdaTest", "one-shot buffer-device-address primitive self-test; prints PASS/FAIL to the console." );
		}

		ImGui::EndDisabled();
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_MotionBlur()
{
	// Motion blur (r_motionBlur, docs/motion-blur.md). The on/off switch also sits in Graphics ->
	// Post-Processing; every tuning slider lives only here. None of them reallocates anything (the tile
	// grid is sized by the radius ceiling), so they drag without a hitch. Vulkan only.
	const bool isVulkan = glConfig.rhiBackend && !glConfig.coreProfile;
	if ( BeginSettingsGroup( "Motion Blur", &r_motionBlur ) ) {
		if ( !isVulkan ) {
			SettingsNoteDisabled( "Requires the Vulkan backend (the blur reads the velocity buffer)." );
		}
		ImGui::BeginDisabled( !isVulkan );

		CvarSliderF( "Camera Shutter (fps)", r_motionBlurCameraFps, 0.0f, 240.0f, "%.0f", "blur from camera motion (turning, "
			"strafing, the sky) = a 180-degree shutter at this frame rate, an exposure of 1 / (2 x this) s. Fixed in time, so the "
			"streaks look the same at any game frame rate. Lower = longer. 0 = no camera blur. Default 90." );

		CvarSliderF( "Object Shutter (fps)", r_motionBlurObjectFps, 0.0f, 240.0f, "%.0f", "blur from objects' own motion "
			"(monsters, debris, animated limbs), on top of the camera's, at this 180-degree shutter frame rate. Lower = longer. "
			"0 = no object blur. Default 48." );

		CvarSliderF( "Max Radius", r_motionBlurMaxRadius, 0.005f, 0.05f, "%.3f", "the longest streak reaches this far each "
			"way from a pixel, as a share of the screen height (0.03 = 32 px at 1080p). Caps very fast turns and low frame "
			"rates. Default 0.03." );

		CvarSliderI( "Taps per Pixel", r_motionBlurSamples, 4, 32, "colour samples along each streak. More = smoother long "
			"streaks (less visible stepping), more GPU time (the 'mblur' scope in r_vkGpuTime). Default 16." );

		ImGui::EndDisabled();	// !isVulkan
		EndSettingsGroup();
	}
}

static void DrawDbgGroup_MotionVectors()
{
	// FSR temporal pipeline (docs/fsr-temporal-pipeline.md). Motion vectors + jitter are the
	// inputs FSR2 (R1) consumes; the debug views expose the velocity buffer. Vulkan only — the
	// velocity MRT needs a float-colour render target the GL 3.3 backend doesn't have. VK is
	// rhiBackend && !coreProfile (RenderSystem.h; see the running-backend combo above).
	const bool isVulkan = glConfig.rhiBackend && !glConfig.coreProfile;
	if ( BeginSettingsGroup( "Motion Vectors", &r_motionVectors ) ) {
	SettingsNoteDisabled( "Inputs of FSR2 and the RT denoisers. The FSR2 switch is in Graphics -> Antialiasing & Upscaling." );

	if ( !isVulkan ) {
		SettingsNoteDisabled( "Requires the Vulkan backend (velocity needs a float-colour render target)." );
	}
	ImGui::BeginDisabled( !isVulkan );

	// The user-facing FSR2 switch (+ sharpness/reactive) lives in Graphics -> Antialiasing;
	// this group keeps the motion-vector infrastructure + debug views only.


	if ( SettingsRow( "Debug View", "r_mvDebug" ) ) {
	int mvDbg = r_mvDebug.GetInteger();
	const char *mvDbgItems[] = { "off (feed consumers)", "direction (R=+x, G=+y)", "magnitude" };
	if ( ImGui::Combo( "Debug View##mv", &mvDbg, mvDbgItems, IM_ARRAYSIZE( mvDbgItems ) ) ) {
		r_mvDebug.SetInteger( mvDbg );
	}
	CvarTip( r_mvDebug,  "Visualize the velocity buffer over the scene. 1 = direction (static = flat grey, the "
		"tint flips with motion); 2 = magnitude (black = no motion). Strafe / walk to see the geometry "
		"light up by depth; a camera pan concentrates velocity at the screen edges. 0 to feed the consumers." );
	}

	CvarSliderF( "Debug Gain", r_mvDebugScale, 1.0f, 40.0f, "%.0f", "Amplifies the debug overlay only — per-frame screen velocities are tiny, so crank this "
		"up to see slow motion. Does not affect the velocity fed to the consumers." );

	SettingsHeading( "Sources" );
	CvarCheckbox( "Per-Bone Motion on Skinned Characters", r_skinnedMotionVectors, nullptr );
	CvarCheckbox( "View Weapon Motion Vectors", r_weaponMotionVectors, nullptr );
	CvarSliderF( "History Reset on Teleport", r_temporalResetDist, 0.0f, 1024.0f, "%.0f units", nullptr );


	ImGui::EndDisabled();	// !isVulkan
	EndSettingsGroup();
	}
}

// Shadow Maps, Emissive, Glass, SSAO and Occlusion Maps are enhancement-backend features:
// each greys its OWN body out on the legacy renderer (BeginDisabled inside the group body,
// so the collapsible header itself stays usable and the sections can be reordered freely).
static void DrawDbgGroup_ShadowMaps()
{
	const bool supported = R_BackendSupportsEnhancements();
	if ( BeginSettingsGroup( "Shadow Maps", &r_shadowMapping ) ) {

	if ( !supported ) {
		SettingsNoteDisabled( "Shadow mapping needs the GL 3.3 (opengl3) backend. Switch to it in the Graphics tab." );
	}
	SettingsNoteDisabled( "Per-light tuning for the shadow-map system (2D and cube maps)." );
	ImGui::Spacing();

	ImGui::BeginDisabled( !supported );



	SettingsHeading( "Depth bias (acne vs peter-panning)" );

	if ( SettingsRow( "Shadow Bias", "r_shadowMapBias" ) ) {
	float bias = r_shadowMapBias.GetFloat();
	if ( ImGui::SliderFloat( "Shadow Bias", &bias, 0.0f, 0.05f, "%.4f" ) ) {
		r_shadowMapBias.SetFloat( idMath::ClampFloat( 0.0f, 0.5f, bias ) );
	}
	CvarTipNamed( "r_shadowMapBias", "Depth-compare bias (normalized by range). Raise to kill acne (stipple on lit "
		"surfaces); lower if shadows detach or vanish near contact (peter-panning). Slider caps "
		"at 0.05 for fine control; the cvar allows up to 0.5." );
	}
	if ( RowResetButton( "reset##bias" ) ) {
		r_shadowMapBias.Reset();
	}

	if ( SettingsRow( "Model Bias", "r_shadowMapModelBias" ) ) {
	float modelBias = r_shadowMapModelBias.GetFloat();
	if ( ImGui::SliderFloat( "Model Bias", &modelBias, 0.0f, 0.05f, "%.4f" ) ) {
		r_shadowMapModelBias.SetFloat( idMath::ClampFloat( 0.0f, 0.5f, modelBias ) );
	}
	CvarTipNamed( "r_shadowMapModelBias", "Separate bias for model (non-world) receivers. Curved model geometry "
		"self-shadows more, so it usually needs a larger bias than world surfaces." );
	if ( RowResetButton( "reset##modelbias" ) ) {
		r_shadowMapModelBias.Reset();
	}
	}
	CvarSliderF( "Slope Bias", r_shadowMapSlopeBias, 0.0f, 8.0f, "%.2f", nullptr );
	CvarSliderF( "Normal Offset", r_shadowMapNormalOffset, 0.0f, 4.0f, "%.2f texels", nullptr );
	CvarSliderF( "Flashlight Bias", r_shadowMapFlashlightBias, 0.0f, 0.005f, "%.4f", nullptr );


	if ( SettingsRow( "Caster Faces", "r_shadowMapCull" ) ) {
	int cull = r_shadowMapCull.GetInteger();
	const char *cullItems[] = { "front faces", "back faces (second-depth)", "two-sided" };
	if ( ImGui::Combo( "Caster Faces", &cull, cullItems, IM_ARRAYSIZE( cullItems ) ) ) {
		r_shadowMapCull.SetInteger( cull );
	}
	CvarTip( r_shadowMapCull,  "Which faces of occluders are rendered into the map. Back/second-depth (1) "
		"usually reduces acne; front (0) or two-sided (2) can fix light-leaks or thin-wall "
		"artifacts. Try these if shadows are missing/leaking on certain geometry." );
	}

	const bool perf = r_shadowMapPerforated.GetBool();	// the on/off is on Graphics -> Shadows

	ImGui::BeginDisabled( !perf );
	CvarSliderF( "Perforated Shadow Strength", r_shadowMapPerforatedStrength, 0.0f, 1.0f, "%.2f", "How dark grate/fence shadows get. 1 = fully dark like solid geometry; "
		"lower lets some light through, so a fence dims a room instead of blacking it "
		"out — closer to how vanilla faked these with soft light textures. Only affects "
		"perforated casters; solid-geometry shadows stay fully dark." );
	ImGui::EndDisabled();

	SettingsHeading( "Adaptive resolution (radius-scaled)" );

	bool sizeScale = CvarCheckbox( "Scale Resolution With Light Size", r_shadowMapSizeScale, "Give bigger lights more shadow resolution and smaller lights less, so a "
		"shadow texel maps to roughly the same world distance for every light. Cuts jagged "
		"edges on large/far lights. Tiers step in powers of two around the base resolutions "
		"on the main Shadows page (-1x to +4x), clamped to each map's own range." );

	ImGui::BeginDisabled( !sizeScale );
	CvarSliderF( "Reference Radius", r_shadowMapSizeScaleRadius, 16.0f, 2048.0f, "%.0f", "The light radius that maps to the base resolution. Lights larger than this "
		"get more resolution; smaller ones get less. Lower it to push more lights into the "
		"higher-resolution tiers." );
	ImGui::EndDisabled();
	CvarSliderI( "Budget Stickiness", r_shadowMapBudgetHysteresis, 0, 100, nullptr );

	SettingsHeading( "Cube map (point / omni lights)" );

	// Base 2D/cube resolutions and the point-light budget are owned by the main Shadows
	// page (one canonical control each) — only the dev-only cube tuning lives here.
	SettingsNoteDisabled( "Map resolutions and the point-light budget are on the main Shadows page." );
	ImGui::Spacing();

	CvarSliderI( "Cube Edge Softness (PCF taps)", r_shadowMapCubePcf, 1, 16, "Point-light cube shadows soften their edge by averaging this many disc-offset "
		"depth taps. 1 = a single hardware tap (hardest, blockiest, cheapest); 4 matches the "
		"2D/spot path; 6 (default) is a soft, well-filtered edge; higher smooths stair-stepping "
		"at low resolution but costs more per lit point-light fragment. Free on VRAM (filtering "
		"only)." );

	CvarCheckbox( "Cull Off-Screen Faces", r_shadowMapFaceCull, "Skip rasterizing occluders into cube faces whose 90-degree cone can't reach "
		"the view frustum — those faces are never sampled by anything on screen. Big win at high "
		"resolution when a light is partly behind you. r_shadowMapDebug 1 shows faces drawn/culled." );

	CvarSliderF( "Cube Range Scale", r_shadowMapPointRangeScale, 0.1f, 32.0f, "%.2fx", "Scales the cube shadow's far plane + depth normalizer. If distant/floor "
		"shadows under a light are missing, this controls how far the map reaches. 1.0 = the "
		"light's own radius." );

	SettingsHeading( "Sun & large lights" );

	CvarCheckbox( "Sun Shadow Maps", r_shadowMapSun, nullptr );
	ImGui::BeginDisabled( !r_shadowMapSun.GetBool() );
	CvarSliderF( "Sun Bias", r_shadowMapSunBias, 0.0f, 0.005f, "%.4f", nullptr );
	CvarSliderF( "Sun Range", r_shadowMapSunRange, 256.0f, 16384.0f, "%.0f units", nullptr );
	ImGui::EndDisabled();

	if ( SettingsRow( "Stencil Fallback Radius", "r_shadowMapStencilRadius" ) ) {
	float stencilRadius = r_shadowMapStencilRadius.GetFloat();
	if ( ImGui::SliderFloat( "Stencil Fallback Radius", &stencilRadius, 0.0f, 512.0f,
			stencilRadius <= 0.0f ? "off" : "%.0f" ) ) {
		r_shadowMapStencilRadius.SetFloat( stencilRadius );
	}
	CvarTipNamed( "r_shadowMapStencilRadius", "Lights whose largest radius axis exceeds this (world units) skip the shadow map and "
		"cast Carmack stencil shadows instead. Large 'sun' lights (Phobos fakes its sky with omni lights "
		"up to radius 5000) pixelate badly as one cube map and waste VRAM; stencil is pixel-exact at any "
		"distance and free of map memory. 0 = every light uses shadow maps. r_shadowMapDebug 1 shows the "
		"stencil-big count. (Console can set values above the slider max if you ever need them.)" );
	if ( RowResetButton( "reset##stencilradius" ) ) {
		r_shadowMapStencilRadius.Reset();
	}
	}

	SettingsHeading( "Static cache (skip regenerating unchanged lights)" );

	bool cache = CvarCheckbox( "Cache Static Point Lights", r_shadowMapCache, "Keep each point light's cube map across frames and only re-render it when the "
		"light or one of its shadow casters moves. In mostly-static scenes this is the single "
		"biggest shadow-map speedup. r_shadowMapDebug 1 shows cache hit/rendered and MB used." );

	ImGui::BeginDisabled( !cache );
	const int vram = glConfig.vidMemMB;					// 0 if the vendor query failed
	const int cacheCvar = r_shadowMapCacheMB.GetInteger();
	bool autoBudget = ( cacheCvar < 0 );
	const int manualSeed = ( vram > 0 ? vram / 2 : 1024 );	// starting value when switching auto -> manual
	const int sliderMax = ( vram > 0 ? vram : 16384 );

	if ( SettingsRow( "Auto Budget", "r_shadowMapCacheMB" ) && ImGui::Checkbox( "Auto Budget (free VRAM - reserve)", &autoBudget ) ) {
		r_shadowMapCacheMB.SetInteger( autoBudget ? -1 : ( cacheCvar < 0 ? manualSeed : cacheCvar ) );
	}
	if ( s_rows.rowShown ) CvarTip( r_shadowMapCacheMB,  "Auto sizes the cache to the VRAM actually free right now (measured) minus a safety "
		"reserve of 20% of the card's VRAM (at least 768 MB), so static cubes rarely evict and "
		"re-render (the frame-time cost) yet VRAM never fills to the brim. Scales to the card. "
		"Uncheck to cap it manually." );

	ImGui::BeginDisabled( autoBudget );
	int budget = ( cacheCvar < 0 ) ? manualSeed : cacheCvar;
	if ( SettingsRow( "Cache Budget", "r_shadowMapCacheMB" ) && ImGui::SliderInt( "Cache Budget", &budget, 0, sliderMax, budget == 0 ? "unlimited" : "%d MB" ) ) {
		r_shadowMapCacheMB.SetInteger( budget );
	}
	if ( s_rows.rowShown ) CvarTip( r_shadowMapCacheMB,  "VRAM the shadow cache may use. 0 = unlimited (cache every static light). Lights "
		"that don't fit fall back to per-frame regeneration, so lowering this never breaks shadows, "
		"it just caches fewer of them." );
	CvarResetButton( r_shadowMapCacheMB );
	ImGui::EndDisabled();	// auto budget

	if ( vram > 0 ) {
		SettingsNoteDisabled( "Detected VRAM: %d MB   (effective budget: %s)",
			vram, autoBudget ? "adaptive (free VRAM - reserve; see the VRAM HUD, r_vkDebugHud)"
			                 : ( budget == 0 ? "unlimited" : va( "%d MB", budget ) ) );
	}

	if ( SettingsRow( "Movers' Layer Resolution", "r_shadowMapSplitDynDrop" ) ) {
	int dynDrop = idMath::ClampInt( 0, 2, r_shadowMapSplitDynDrop.GetInteger() );
	if ( ImGui::Combo( "Movers' Layer Resolution", &dynDrop, "Same as static\0Half\0Quarter\0" ) ) {
		r_shadowMapSplitDynDrop.SetInteger( dynDrop );
	}
	CvarTipNamed( "r_shadowMapSplitDynDrop", "when a monster/mover shares a cached static light, its "
		"shadow renders into a separate cube that regenerates every frame. Rendering that cube at "
		"a lower resolution cuts the recurring per-frame cost; the moving shadow gets proportionally "
		"softer (filter and bias scale to match) while the cached static shadows stay full-res. "
		"Default: Half." );
	}
	CvarCheckbox( "Split Movers into Their Own Layer", r_shadowMapCacheSplit, nullptr );
	CvarSliderI( "Max Re-renders per View", r_shadowMapMaxUpdates, 0, 64, "Cached cube maps re-rendered per view when a light or a moving "
		"rigid caster (door, lift, fan) changes; the rest reuse their stale map for a frame. 0 = unlimited." );

	ImGui::EndDisabled();	// cache on

	ImGui::EndDisabled();	// backend supported
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_EmissiveFill()
{
	const bool supported = R_BackendSupportsEnhancements();
	// --- Emissive surfaces (independent of shadow mapping; master toggle + intensity are in Graphics > New Light Effects) ---
	if ( BeginSettingsGroup( "Emissive Fill Lights", &r_emissiveSurfaces ) ) {
	SettingsNoteDisabled( "Fill lights cast by glowing screens and monitors (the intensity is in Graphics > Lights & Atmosphere)." );
	ImGui::Spacing();

	ImGui::BeginDisabled( !supported );

	CvarSliderF( "Reach (distance)", r_emissiveLightRadius, 0.25f, 16.0f, "%.2f", "How far the fill light reaches, as a multiple of the screen's own size. Small/medium screens "
		"scale linearly; large ones roll off toward the Max Reach cap below. Default 1.80." );

	CvarSliderF( "Max Reach (big signs)", r_emissiveLightMaxReach, 32.0f, 512.0f, "%.0f", "Soft cap (world units) that reach saturates toward, so a big hanging sign doesn't cast across "
		"the whole room. Lower = big signs reined in harder; raise toward 512 for near-linear scaling. Default 120." );

	CvarSliderF( "Fade-off", r_emissiveLightFalloff, 0.0f, 1.0f, "%.2f", "How far the glow reaches and how gently it fades. 0 = a tight, bright pool with a sharp edge; "
		"1 = a soft glow that reaches further out. Default 0.5." );

	CvarSliderF( "Beam Spread", r_emissiveLightSpread, 0.5f, 3.5f, "%.2f", "Width of the fill cone. 0.5 = a tight beam, 1.60 = default, 3.5 = a wide near-hemisphere "
		"that wraps around the screen (but still clipped behind the mount)." );

	CvarSliderF( "Colour saturation", r_emissiveLightSaturation, 0.0f, 1.0f, "%.2f", "How much of the screen's own colour the bleed keeps. 0 = white, 0.75 = default tint, "
		"1 = full screen hue (a coloured spotlight)." );

	ImGui::Spacing();

	CvarCheckbox( "Specular Highlights", r_emissiveLightSpecular, "On: fill lights add a specular glint (more visible on your weapon). "
		"Off: diffuse-only, a calmer soft fill." );

	CvarSliderI( "Max Fill Lights per View", r_emissiveLightLimit, 0, 64, "The nearest / biggest fill lights kept per view; "
		"the rest fade out on the normal timeout. 0 = unlimited. The quality presets set it." );
	ImGui::EndDisabled();	// backend supported
	EndSettingsGroup();
	}
}

// Environment-aware smoke & steam (docs/lit-smoke.md): the tuning knobs behind the Graphics tab's single switch
// (r_smokeDarkBlend, the header toggle here too). Each part can be dialled out on its own: Darkness Floor 100% = no fade,
// Lit Smoke 0, Smoke Density 0.
static void DrawDbgGroup_Smoke()
{
	if ( BeginSettingsGroup( "Smoke & Steam", &r_smokeDarkBlend ) ) {
	if ( !r_useSoftParticles.GetBool() ) {
		SettingsNoteDisabled( "Needs Soft Particles (Graphics > Particles & Smoke)." );
	}
	ImGui::BeginDisabled( !r_smokeDarkBlend.GetBool() );

	SettingsHeading( "Fade into darkness" );
	float floorPct = r_smokeDarkBlendFloor.GetFloat() * 100.0f;
	if ( ImGui::SliderFloat( "Darkness Floor", &floorPct, 0.0f, 100.0f, "%.0f%%" ) ) {
		r_smokeDarkBlendFloor.SetFloat( idMath::ClampFloat( 0.0f, 1.0f, floorPct / 100.0f ) );
	}
	AddTooltip( "How visible smoke stays over a fully black background, as a percentage of its normal opacity. "
		"15% is barely visible; 100% = no fading. (r_smokeDarkBlendFloor)" );
	CvarResetButton( r_smokeDarkBlendFloor );
	float kneePct = r_smokeDarkBlendKnee.GetFloat() * 100.0f;
	if ( ImGui::SliderFloat( "Full-opacity Light Level", &kneePct, 5.0f, 100.0f, "%.0f%%" ) ) {
		r_smokeDarkBlendKnee.SetFloat( idMath::ClampFloat( 0.05f, 1.0f, kneePct / 100.0f ) );
	}
	AddTooltip( "Background brightness at which smoke returns to full opacity. Lower = smoke recovers quickly with "
		"just a little light; higher = stays dim except in bright areas. (r_smokeDarkBlendKnee)" );
	CvarResetButton( r_smokeDarkBlendKnee );

	SettingsHeading( "Lit smoke" );
	CvarSliderF( "Lit Smoke", r_smokeLit, 0.0f, 1.0f, "%.2f", "How much smoke takes the colour and brightness of the light "
		"around it. Path Tracing reads the ray-traced light itself, other presets the lit scene behind the puff. "
		"0 = its fixed stock look. (r_smokeLit)" );
	ImGui::BeginDisabled( r_smokeLit.GetFloat() <= 0.0f );
	CvarSliderF( "Reference Light", r_smokeLitRef, 0.05f, 2.0f, "%.2f", "The light level at which smoke keeps its normal "
		"brightness. Brighter light lifts it (up to 2x), darker light dims it. Lower = smoke reads brighter "
		"everywhere. (r_smokeLitRef)" );
	ImGui::EndDisabled();

	SettingsHeading( "Density" );
	CvarSliderF( "Smoke Density", r_smokeDensity, 0.0f, 1.0f, "%.2f", "Thick smoke hides and blurs what is behind it: "
		"steam stops only brightening the scene behind it, and what shows through the dark smoke over fires goes "
		"soft. Thin wisps barely change anything. 0 = off. (r_smokeDensity)" );
	ImGui::BeginDisabled( r_smokeDensity.GetFloat() <= 0.0f );
	CvarSliderF( "Smoke Scatter", r_smokeScatter, 0.0f, 1.0f, "%.2f", "How dark, sooty smoke (fire, exhaust, barrels) treats "
		"the scene behind it. Real soot absorbs light rather than scattering a blurred copy of the background through it "
		"like steam, so it should obscure and darken instead. 0.2 = the realistic default (keeps a fifth of the steam blur); "
		"0 = pure absorption, nothing shows through; 1 = smoke blurs the background exactly like steam (the old uniform "
		"look). Steam, fog, mist and dust are never affected. (r_smokeScatter)" );
	ImGui::EndDisabled();

	ImGui::EndDisabled();	// master off
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_DecalsGlass()
{
	const bool supported = R_BackendSupportsEnhancements();
	// --- Glass reflections (opengl3/Vulkan only) ---
	if ( BeginSettingsGroup( "Decals & Glass" ) ) {

	ImGui::BeginDisabled( !supported );

	CvarSliderF( "Glass Reflection Brightness", r_gl3ReflectionScale, 0.0f, 1.5f, "%.2f", "Brightness of the environment-map reflection on glass. 1.00 = the untouched cube; "
		"0.70 = default, dampened 30% so the sheen matches legacy against the brighter enhanced scene." );

	SettingsHeading( "Decals" );
	SettingsNoteDisabled( "Decal sheen: texture mod packs make blood and dirt decals shiny. No effect on the stock assets." );

	CvarSliderF( "Blood decal sheen", r_decalBloodSheen, 0.0f, 1.0f, "%.2f", "Specular highlight + cube reflection on blood splats, smears and pools. "
		"0.00 = matte, 1.00 = as authored by the mod pack; 0.35 = default." );

	CvarCheckbox( "Matte dirt decals", r_decalMatte, "Dirt, stain and drip decals get no specular highlight and no cube reflection. "
		"Off = as authored by the mod pack." );

	CvarSliderF( "Decals dull metal", r_decalMetalMask, 0.0f, 1.0f, "%.2f", "Dirt on metal is not metal: a decal removes the metalness of the surface under it by its "
		"coverage, so stains read matte against the clean plate around them. Stock and mod decals alike. "
		"0.00 = off, 1.00 = default. Needs PBR materials (High preset and up)." );

	CvarSliderF( "Decals roughen surfaces", r_decalRoughen, 0.0f, 1.0f, "%.2f", "Dirt scatters light: a decal roughens the surface under it by its coverage, so highlights and "
		"reflections break up across stains - on metal and on glossy non-metals alike. "
		"0.00 = off, 1.00 = default. Needs PBR materials (High preset and up)." );

	CvarCheckbox( "Decal highlights follow the light", r_decalLitHighlights, "Some decals paint a highlight on with an additive texture - Quake 4's bullet holes in the "
		"map walls, whose rims shine. As authored that highlight glows even on a wall in total darkness. On: it is scaled by "
		"the light already on the wall, so it shows only where the wall is lit. Real glows (embers, sparks, burns, symbols) "
		"keep glowing. On by default and on every preset except Potato; off = as the game drew it." );

	CvarSliderF( "Wet blood", r_decalWetBlood, 0.0f, 0.5f, "%.3f", "Blood decals glint off the lights around them as a wet film with its own relief - every blood decal, "
		"stock or mod, map-placed or splattered during play. Strength of the highlight; 0 = off (matte, "
		"stock-faithful blood), 0.057 = default. "
		"With a texture pack, it replaces the pack's own blood highlight "
		"(the pack's environment sheen still follows Blood decal sheen). Needs PBR materials." );

	ImGui::BeginDisabled( r_decalWetBlood.GetFloat() <= 0.0f );
	CvarSliderF( "Wet blood relief", r_decalWetBloodRelief, 0.0f, 1.0f, "%.2f", "How strongly the film follows the blood's own height - bulging edges, ripples inside. Higher = the glint "
		"breaks into more sparkles, visible from more angles; 0.00 = a flat film that only glints at a light's exact "
		"mirror angle. 0.17 = default." );

	CvarSliderF( "Wet blood threshold", r_decalWetBloodThreshold, 0.0f, 0.95f, "%.2f", "How much blood there must be before it glints at all. Splat textures trail off into a mist too faint "
		"to see; raise this until the bare floor around a splat stops looking wet. The film feathers in just above "
		"the threshold. 0.30 = default." );

	CvarSliderF( "Wet blood roughness", r_decalWetBloodRough, 0.05f, 0.8f, "%.2f", "Lower = tight, sharp glints (fresh blood); higher = a broad soft sheen (drying blood). 0.18 = default." );
	ImGui::EndDisabled();

	ImGui::EndDisabled();	// glass reflections (backend supported)
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_GTAO()
{
	const bool supported = R_BackendSupportsEnhancements();
	// --- Ambient Occlusion. Master toggle is in Enhancements; the full tuning surface lives here,
	// split into the shared composite knobs, the screen-space (GTAO) producer, and the ray-traced
	// (RTAO) producer + its NRD denoiser. One producer runs at a time: RTAO (or RTGI) REPLACES GTAO. ---
	if ( BeginSettingsGroup( "Ambient Occlusion (GTAO)", &r_ssao ) ) {

	ImGui::BeginDisabled( !supported );

	// ---- Common: the master switch + the composite knobs that apply to whichever producer runs. ----
	SettingsHeading( "Common" );


	if ( SettingsRow( "Debug View", "r_ssaoDebug" ) ) {
	int ssaoDbg = r_ssaoDebug.GetInteger();
	const char *ssaoDbgItems[] = { "off (feed lighting)", "show AO buffer", "show bent normals", "show normal G-buffer" };
	if ( ImGui::Combo( "Debug View##ssao", &ssaoDbg, ssaoDbgItems, IM_ARRAYSIZE( ssaoDbgItems ) ) ) {
		r_ssaoDebug.SetInteger( ssaoDbg );
	}
	CvarTip( r_ssaoDebug,  "Visualize the FINAL composited AO (either producer) over the scene. 1 = the occlusion "
		"buffer (white = lit, dark = occluded); 2 = the bent normals as RGB (GTAO); 3 = the raw normal "
		"G-buffer (GTAO, needs Normal Buffer on). Set back to 0 to feed lighting. For the raw/denoised "
		"RTAO stages use the RTAO Debug View below." );
	}

	ImGui::BeginDisabled( !r_ssao.GetBool() );

	CvarSliderF( "Direct Light AO", r_ssaoDirectLight, 0.0f, 1.0f, "%.2f", "How strongly AO darkens direct (dynamic) light's diffuse. Doom 3 has almost no "
		"ambient, so THIS is what makes AO visible in normal gameplay. 1 = full, 0.75 = default, 0 = "
		"ambient-only (most faithful, but usually invisible here). Applies to whichever producer runs." );

	CvarSliderF( "Floor (min visibility)", r_ssaoFloor, 0.0f, 1.0f, "%.2f", "Anti-crush floor: how dark a fully-occluded spot may get. 0 = can reach black, "
		"0.03 = default, 1 = no darkening. Raise it if AO makes dark areas too murky to read." );

	CvarCheckbox( "Specular Occlusion", r_ssaoSpecular, "Also dim specular highlights in occluded areas on direct lights (stronger "
		"anti-plastic look; a mild deviation from vanilla). Scaled by Direct Light AO. Off by default." );

	ImGui::EndDisabled();	// !ssao (common sub-knobs)

	CvarSliderF( "Light-Aware AO", r_aoLightAware, 0.0f, 1.0f, "%.2f", "Lets a light that shines INTO a groove lift that groove's "
		"AO, instead of AO darkening every direct light by the same amount. 0 = off, 0.5 = default, 1 = full. Screen-space AO uses "
		"its bent normal (the open direction), baked / texture AO uses the parallax self-shadow march (needs Parallax and its "
		"Self-Shadow), Path Tracing uses the dominant light direction. A groove lit from the side stays dark." );
	CvarCheckbox( "AO Micro-Shadows", r_aoMicroShadows, "Baked / texture AO shadows a direct light (its diffuse and its highlight) "
		"only where the light comes in at a grazing angle (Uncharted 4's micro-shadows), using the surface's own normal - no "
		"parallax or screen-space AO needed, and it also works in Path Tracing. Replaces Light-Aware AO's texture-AO part (its "
		"screen-space part stays). Applies to texture (PBR sidecar) AO and the world, not to a model's own baked AO map, "
		"which keeps the plain AO share: traced against the real model, most of it would vanish under direct light. "
		"On by default." );

	// ---- Screen-space GTAO: the horizon-march producer. Inert while RTAO or RTGI replaces it. ----
	SettingsHeading( "Screen-space (GTAO)" );
	if ( r_ssao.GetBool() && ( r_rtao.GetBool() || r_rtgi.GetBool() ) ) {
		SettingsNoteDisabled( r_rtgi.GetBool() ? "  (replaced by RT Global Illumination)" : "  (replaced by RT Ambient Occlusion)" );
	}
	ImGui::BeginDisabled( !r_ssao.GetBool() || r_rtao.GetBool() || r_rtgi.GetBool() );

	CvarSliderF( "Intensity (GTAO)", r_ssaoIntensity, 0.0f, 4.0f, "%.2f", "Strength of the screen-space darkening. 0 = none, 1.2 = default (compensates for the "
		"march), higher pushes the occlusion deeper. GTAO only - RTAO has its own Intensity below." );

	CvarSliderF( "Radius (world units)", r_ssaoRadius, 1.0f, 256.0f, "%.0f", "How far the occlusion samples reach, in world units. Small = tight contact creases "
		"only; large = broad, softer occlusion (and more expensive). Default 48." );

	// (Resolution, Depth-Mip Acceleration and Temporal Accumulation are on Graphics > Ambient Occlusion & GI.)

	CvarSliderI( "Directions (slices)", r_ssaoSlices, 1, 8, "How many horizon-search directions per pixel. More = smoother, less directional "
		"noise. A big cost knob. Default 3. Check the cost with r_vkGpuTime 2 (the 'ao' scope)." );

	CvarSliderI( "Steps per direction", r_ssaoSteps, 1, 12, "How many samples are marched along each direction (how finely each horizon is "
		"found). More = more accurate occlusion at range. Default 3." );

	CvarCheckbox( "Temporal-Funded Budget", r_ssaoTemporalTrade, "Preset lever: force 4 directions x 6 steps with Temporal Accumulation ON (overriding "
		"the sliders above) - cheaper than brute-force sampling for the same look, slightly softer. "
		"Preset-wired on for Medium/High/Ultra, off for Nightmare/Path Tracing (brute force)." );

	// Depth-mip acceleration + its two quality/speed knobs (docs/ssao-perf-optimization.md).

	ImGui::BeginDisabled( !r_ssaoDepthMip.GetBool() );
	CvarSliderF( "Mip Bias", r_ssaoDepthMipBias, 0.05f, 1.0f, "%.2f", "How eagerly the march drops to coarser mips: LOD = log2(stepPixels * this). Higher = "
		"coarser sooner (faster, but coarse depth smears occlusion across silhouettes into halos); "
		"lower = stays on finer mips (sharper, keeps most of the speedup). Default 0.1." );

	CvarSliderI( "Mip Coarseness Cap", r_ssaoDepthMipMaxLod, 1, 5, "Caps how coarse the march may ever go. The coarsest mips (box-averaged depth) are "
		"where occlusion smears across silhouettes into halos, so a lower cap kills halos at a small "
		"speed cost; 5 = uncapped (old behaviour). Default 2." );
	ImGui::EndDisabled();


	ImGui::BeginDisabled( !r_ssaoTemporal.GetBool() );
	CvarSliderF( "Temporal Feedback", r_ssaoTemporalFeedback, 0.0f, 0.97f, "%.2f", "Fraction of the reprojected previous-frame AO kept each frame. Higher = smoother "
		"and steadier (and effectively cheaper) but more latency/ghosting; 0 = no accumulation. "
		"Default 0.90." );
	ImGui::EndDisabled();

	CvarCheckbox( "Normal Buffer (bump-mapped)", r_ssaoNormalBuffer, "Feed GTAO from a real bump-mapped normal G-buffer (an extra opaque geometry pass) "
		"instead of normals reconstructed from depth. Picks up normal-map surface detail and removes "
		"faceting (see Debug View 3), at the cost of one geometry pass. Off = reconstruct from depth "
		"(cheaper)." );

	ImGui::BeginDisabled( !r_ssaoNormalBuffer.GetBool() );
	CvarCheckbox( "Merge Normal into Prepass (VK)", r_ssaoMergeNormal, "Vulkan: produce the GTAO normal G-buffer (+ SSR rough/metal and velocity MRTs when "
		"wanted) INSIDE the depth prepass - one opaque geometry pass instead of two. Default on; off = "
		"the standalone normal prepass, kept as the A/B + the GL3 path. No visual change, pure cost." );
	ImGui::EndDisabled();

	CvarCheckbox( "Bent Normals", r_ssaoBentNormal, "Shade the AMBIENT light along the bent normal (average unoccluded direction) so it "
		"responds to macro occlusion, not just the surface normal. Visible in Debug View 2. Note: "
		"only bites where there IS ambient light, which is sparse in Doom 3, so the effect is subtle." );

	ImGui::BeginDisabled( !r_ssaoBentNormal.GetBool() );
	CvarSliderF( "Bent Strength", r_ssaoBentStrength, 0.0f, 1.0f, "%.2f", "How far the ambient lookup bends from the surface normal toward the bent normal. "
		"0 = surface normal (no effect), 1 = fully bent. Default 0.5." );
	ImGui::EndDisabled();

	ImGui::EndDisabled();	// GTAO (ssao on && !rtao && !rtgi)


	// occlusion maps (docs/occlusion-maps.md): independent of SSAO; the on/off is on Graphics (Baked Occlusion Maps).
	// Two sources, each with its own strength: the AO channel of PBR sidecar textures, and a model's own baked map (or
	// an authored occlusionmap stage); the direct-light share is common to both.
	SettingsHeading( "Baked and Texture Occlusion Maps" );
	ImGui::BeginDisabled( !r_occlusionMaps.GetBool() );
	CvarSliderF( "Texture AO Strength", r_occlusionTextureScale, 0.0f, 1.0f, "%.2f", "How strongly the AO channel of PBR textures "
		"(<diffuse>_orm / _rmao sidecars, such as the Baked PBR packs) darkens the ambient term. 0 = off, 1 = full darkening. "
		"Default 1.0. (r_occlusionTextureScale)" );
	CvarSliderF( "Model Baked AO Strength", r_occlusionMapScale, 0.0f, 1.0f, "%.2f", "How strongly a model's own baked AO map "
		"(the Baked AO packs, or a mod's occlusionmap stage) darkens the ambient term. 0 = off, 1 = full darkening. "
		"Default 0.9. (r_occlusionMapScale)" );

	CvarSliderF( "Direct Light AO (map)", r_occlusionMapDirect, 0.0f, 1.0f, "%.2f", "How strongly both kinds of AO map darken direct "
		"(dynamic) light's diffuse, as a fraction of each one's strength above. Doom 3 is mostly dynamic light, so this is "
		"what makes the maps visible; lower it if AO looks baked-in under moving lights. 0 = ambient-only. Default 0.45. "
		"(r_occlusionMapDirect)" );
	ImGui::EndDisabled();	// r_occlusionMaps

	ImGui::EndDisabled();	// backend supported
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_RTAO()
{
	// Ray-traced AO (docs/rtx-rtao.md): the traced producer + its NRD ReBLUR denoiser. Replaces GTAO; needs the AO master
	// (r_ssao) and stands down under RT GI. The on/off, intensity and resolution are on Graphics -> Ambient Occlusion & GI.
	if ( BeginSettingsGroup( "RT Ambient Occlusion", &r_rtao ) ) {
	// ---- Ray-traced RTAO: the traced producer + its NRD ReBLUR denoiser. VK + RT hardware only. ----
	const bool rtCapable = R_SupportsRayTracing();
	if ( !rtCapable ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	if ( rtCapable && r_ssao.GetBool() && r_rtgi.GetBool() ) {
		SettingsNoteDisabled( "  (RT Global Illumination supersedes RTAO - GI grounds the scene itself)" );
	}
	ImGui::BeginDisabled( !rtCapable || !r_ssao.GetBool() || r_rtgi.GetBool() );



	CvarSliderF( "Ray Length", r_rtaoRadius, 8.0f, 512.0f, "%.0f", "How far each occlusion ray reaches, in world units. Longer rays gather broader, more "
		"grounded darkening from distant geometry than GTAO's screen-space radius can. Default 80." );



	if ( SettingsRow( "Debug View", "r_rtaoDebug" ) ) {
	int rtaoDbg = r_rtaoDebug.GetInteger();
	const char *rtaoDbgItems[] = { "off", "raw ray output", "denoised (pre-composite)" };
	if ( ImGui::Combo( "Debug View##rtao", &rtaoDbg, rtaoDbgItems, IM_ARRAYSIZE( rtaoDbgItems ) ) ) {
		r_rtaoDebug.SetInteger( rtaoDbg );
	}
	CvarTip( r_rtaoDebug,  "Visualize the RTAO producer: 1 = the raw noisy 1-ray/px output (before NRD), 2 = the "
		"NRD-denoised occlusion (pre-composite). The final composited AO still shows in the Common "
		"Debug View above (1)." );
	}

	// NRD ReBLUR denoiser knobs - the bulk of RTAO's cost and its temporal behaviour.
	SettingsNoteDisabled( "NRD ReBLUR denoiser" );

	CvarSliderI( "History Length", r_rtaoHistory, 0, 63, "Max frames NRD's ReBLUR accumulates for the 1-ray/px occlusion. 45 = the tuned default "
		"(clean with the least blur). 0 = NRD's own default (~30). Raise for smoother/less noise at "
		"the cost of more lag/trailing on moving occluders; lower (12-20) for snappier-but-noisier." );
	CvarSliderF( "History (ms)", r_rtaoHistoryMs, 0.0f, 2000.0f, "%.0f ms", nullptr );

	CvarSliderF( "Fast-History Clamp", r_rtaoFastClamp, 1.0f, 3.0f, "%.2f", "ReBLUR fastHistoryClampingSigmaScale: how tightly the slow main history is clamped to "
		"the responsive fast history. 2.0 = NRD default; NRD notes '1.1 is a safe value for occlusion' "
		"- the A/B for AO trailing behind moving occluders (NPCs, doors). Lower = snappier, noisier." );

	CvarSliderI( "History-Fix Frames", r_rtaoHistoryFix, 0, 5, "ReBLUR historyFixFrameNum: frames of strong spatial reconstruction after a history "
		"reset (disocclusion). 3 = NRD default; the NRD sample uses 2 for occlusion. Must stay below "
		"the fast-history window (6)." );

	ImGui::EndDisabled();	// RTAO section (rtCapable && ssao && !rtgi)
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_Volumetrics()
{
	// Volumetric lighting (docs/volumetric-lighting.md) tuning. The on/off and the look knobs (lights in the haze, density,
	// point-light / fog / flashlight haze, AO with haze) are on Graphics -> Lights & Atmosphere; these shape the march.
	if ( BeginSettingsGroup( "Volumetric Lighting", &r_volumetrics ) ) {
	if ( !R_SupportsRayTracing() ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	SettingsHeading( "Look" );
	CvarSliderF( "Intensity", r_volIntensity, 0.0f, 16.0f, "%.2f", nullptr );
	CvarSliderF( "Anisotropy (forward scattering)", r_volAnisotropy, -0.9f, 0.9f, "%.2f", nullptr );
	CvarSliderF( "Extinction (haze dims the scene)", r_volExtinction, 0.0f, 4.0f, "%.2f", nullptr );
	CvarSliderF( "Max Distance", r_volMaxDist, 128.0f, 16384.0f, "%.0f units", nullptr );
	CvarSliderF( "Large-Light Fade Radius", r_volLargeLightRadius, 0.0f, 16384.0f, "%.0f units", nullptr );
	SettingsHeading( "Shadows" );
	CvarCheckbox( "Shadows in the Haze", r_volShadows, nullptr );
	ImGui::BeginDisabled( !r_volShadows.GetBool() );
	CvarCheckbox( "Point-Light Shadows in the Haze", r_volPointShadows, nullptr );
	ImGui::EndDisabled();
	SettingsHeading( "Quality" );
	CvarSliderI( "March Steps", r_volSteps, 4, 64, nullptr );
	{
		const float volResStops[]  = { 0.25f, 0.5f };
		const char *volResLabels[] = { "Quarter (1/4)", "Half (1/2)" };
		CvarStopsSliderF( "Resolution", r_volResScale, volResStops, volResLabels, IM_ARRAYSIZE( volResStops ), nullptr );
	}
	CvarSliderI( "Blur Radius", r_volBlur, 0, 3, nullptr );
	CvarCheckbox( "Temporal Accumulation", r_volTemporal, nullptr );
	ImGui::BeginDisabled( !r_volTemporal.GetBool() );
	CvarSliderF( "Temporal Feedback", r_volTemporalFeedback, 0.0f, 0.97f, "%.2f", nullptr );
	ImGui::EndDisabled();
	CvarCheckbox( "Fast Resolve", r_volFastResolve, nullptr );
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_RTScene()
{
	// switches every ray-traced pass shares: what the RT scene holds and how the scene-light buffer is built
	const bool rtCapable = R_SupportsRayTracing();
	if ( BeginSettingsGroup( "RT Scene" ) ) {
	if ( !rtCapable ) {
		SettingsNoteDisabled( "Requires the Vulkan backend + ray-query (RT) hardware." );
	}
	ImGui::BeginDisabled( !rtCapable );
	if ( SettingsRow( "Animated Characters in the RT Scene", "r_rtAnimBlas" ) ) {
	bool animBlas = cvarSystem->GetCVarBool( "r_rtAnimBlas" );
	if ( ImGui::Checkbox( "Animated Characters in the RT Scene", &animBlas ) ) {
		cvarSystem->SetCVarBool( "r_rtAnimBlas", animBlas );
	}
	CvarTipNamed( "r_rtAnimBlas", "put animated monsters into the ray-tracing acceleration structure so they "
		"appear in reflections (and RT shadows). On by default - without it a monster shows as a black "
		"silhouette in reflections. Turning it off saves the per-frame monster BLAS build." );
	}
	CvarCheckbox( "Characters Cast RT Sun Shadows", r_rtMonsterShadows, nullptr );
	CvarSliderF( "Sun Ray Offset", r_rtSunShadowOffset, 0.0f, 16.0f, "%.2f units", nullptr );
	CvarCheckbox( "Lights Use Their Real Textures", r_rtLightTextures, nullptr );
	CvarCheckbox( "Skip Unchanged TLAS Rebuilds", r_rtTlasDirty, nullptr );
	CvarCheckbox( "Keep the SIGMA Shadow Denoiser", r_nrdSigma, "Keep NRD's SIGMA_SHADOW denoiser in the instance. Nothing "
		"dispatches it today (the H3 soft shadows were abandoned); exposed to revisit it. Rebuilds the NRD instance." );
	ImGui::EndDisabled();	// rtCapable
	EndSettingsGroup();
	}
}

// DUDE: the playable third-person view's camera framing (Configuration.md "Third-person view"), moved here from
// Game -> Camera, which keeps the on/off. Game cvars, so the menu reaches them by name.
static void DrawDbgGroup_ThirdPersonCamera()
{
	if ( BeginSettingsGroup( "Third-Person Camera", &NamedCvar( "pm_thirdPerson" ) ) ) {
	CvarSliderF( "Shoulder Offset", NamedCvar( "pm_thirdPersonSide" ), -64.0f, 64.0f, "%.0f",
		"Slides the camera this far to the right of the player (negative: left shoulder), so the body no longer "
		"covers what is ahead. 0 = stock, centred." );
	CvarSliderF( "Camera Distance", NamedCvar( "pm_thirdPersonRange" ), 32.0f, 200.0f, "%.0f",
		"Distance from the player." );
	CvarSliderF( "Camera Height", NamedCvar( "pm_thirdPersonHeight" ), -32.0f, 64.0f, "%.0f",
		"Height above the normal eye height." );
	CvarCheckbox( "Keep the Camera Out of Walls", NamedCvar( "pm_thirdPersonClip" ),
		"Pull the camera in front of walls between it and the player." );
	EndSettingsGroup();
	}
}

// DUDE g_showPlayerBody (Player.cpp UpdateFirstPersonBody / ApplyFirstPersonHeadCamera): the head-mounted camera's
// tuning. Game cvars, so the menu reaches them by name; the on/off is also on Game -> Camera.
static void DrawDbgGroup_FirstPersonBody()
{
	if ( BeginSettingsGroup( "First-Person Body", &NamedCvar( "g_showPlayerBody" ) ) ) {
	CvarSliderF( "Head Camera Follow", NamedCvar( "g_showPlayerBodyCamFollow" ), 0.0f, 1.0f, "%.2f",
		"How far the camera follows the body's head: 0 = the stock fixed eye height, 1 = on the head. "
		"Replaces the stock up/down view bob by the same share." );
	CvarSliderF( "Head Camera Forward", NamedCvar( "g_showPlayerBodyCamForward" ), -8.0f, 16.0f, "%.1f",
		"Units ahead of the Head joint: puts the eye on the face instead of inside the head." );
	CvarSliderF( "Head Camera Up", NamedCvar( "g_showPlayerBodyCamUp" ), -8.0f, 12.0f, "%.1f",
		"Units above the Head joint." );
	CvarSliderF( "Head Camera Smoothing", NamedCvar( "g_showPlayerBodyCamSmooth" ), 0.0f, 0.95f, "%.2f",
		"Per-tic smoothing of the head motion: 0 = raw, higher = softer." );
	CvarSliderF( "Head Camera Min Forward", NamedCvar( "g_showPlayerBodyCamMinForward" ), -4.0f, 16.0f, "%.1f",
		"The camera never sits closer than this ahead of the body's centre, so torso animations such as the "
		"weapon swap can't pull it back into the neck. Looking down still moves it further forward." );
	EndSettingsGroup();
	}
}

static void DrawDbgGroup_FrameInterpolation()
{
	// render interpolation (docs/render-interpolation.md): the on/off is also on Graphics -> Display ("Smooth motion")
	if ( BeginSettingsGroup( "Frame Interpolation", &com_interpolate ) ) {
	CvarCheckbox( "Zero-Latency Aim Overlay", NamedCvar( "com_interpolateAim" ), nullptr );
	CvarCheckbox( "Cubic Camera Path", NamedCvar( "com_interpolateCubic" ), nullptr );
	CvarCheckbox( "Interpolate Animated Entities", NamedCvar( "com_interpolateAnim" ), nullptr );
	EndSettingsGroup();
	}
}

// The Debugging tab: four sub-tabs of tuning groups, mirroring how the Graphics tab is organised, plus a search box
// that flattens all four into one list of matching settings. Reorder the calls to change the on-screen order.
static void DrawDbgTab_ViewsTools()
{
	DrawDbgGroup_DebugViews();
	DrawDbgGroup_Performance();
	DrawDbgGroup_Diagnostics();
	DrawDbgGroup_LoadingCaches();
}

static void DrawDbgTab_Raster()
{
	DrawDbgGroup_ShadowMaps();
	DrawDbgGroup_ContactShadows();
	DrawDbgGroup_GTAO();
	DrawDbgGroup_SSR();
	DrawDbgGroup_Volumetrics();
	DrawDbgGroup_EmissiveFill();
	DrawDbgGroup_Materials();
	DrawDbgGroup_DecalsGlass();
	DrawDbgGroup_Smoke();
	DrawDbgGroup_Geometry();
}

static void DrawDbgTab_RayTracing()
{
	DrawDbgGroup_RTScene();
	DrawDbgGroup_RTShadows();
	DrawDbgGroup_RtContactShadows();
	DrawDbgGroup_RTAO();
	DrawDbgGroup_RTGI();
	DrawDbgGroup_ReStirDI();
	DrawDbgGroup_LightGrid();
	DrawDbgGroup_DIDenoiser();
	DrawDbgGroup_RTEmitters();
	DrawDbgGroup_RTReflections();
}

static void DrawDbgTab_PostTemporal()
{
	DrawDbgGroup_EyeAdaptation();
	DrawDbgGroup_DepthOfField();
	DrawDbgGroup_MotionBlur();
	DrawDbgGroup_Vhs();		// before the CRT, as in the frame
	DrawDbgGroup_Crt();
	DrawDbgGroup_MotionVectors();
	DrawDbgGroup_FrameInterpolation();
	DrawDbgGroup_FirstPersonBody();
	DrawDbgGroup_ThirdPersonCamera();
}

static void DrawShadowDebugMenu()
{
	static char search[128] = "";
	ImGui::TextDisabled( "Developer tools for inspecting and tuning the renderer live. Dial values in, then report the good ones back." );
	ImGui::Spacing();

	ImGui::SetNextItemWidth( -ImGui::GetFrameHeight() * 3.0f );
	if ( ImGui::InputTextWithHint( "##dbgsearch", "Search every setting by name or cvar (e.g. bias, r_vol, history)", search, sizeof( search ) ) ) {
		idStr::Copynz( s_rows.filter.InputBuf, search, sizeof( s_rows.filter.InputBuf ) );
		s_rows.filter.Build();
	}
	AddTooltip( "Type part of a setting's name or its cvar: only the matching settings show, under their group's name, across "
		"all four sub-tabs. A group's name shows the whole group. Separate several terms with commas; -term excludes." );
	ImGui::SameLine();
	ImGui::BeginDisabled( search[0] == '\0' );
	if ( ImGui::Button( "Clear##dbgsearch" ) ) {
		search[0] = '\0';
		s_rows.filter.Clear();
	}
	ImGui::EndDisabled();
	ImGui::Spacing();

	s_rows.debugTab  = true;
	s_rows.filtering = s_rows.filter.IsActive();
	if ( s_rows.filtering ) {
		s_rows.groupMatchCount = 0;
		DrawDbgTab_ViewsTools();
		DrawDbgTab_Raster();
		DrawDbgTab_RayTracing();
		DrawDbgTab_PostTemporal();
		if ( s_rows.groupMatchCount == 0 ) {
			ImGui::TextDisabled( "No setting matches \"%s\".", search );
		}
	} else if ( ImGui::BeginTabBar( "dbgsubtabs" ) ) {
		if ( ImGui::BeginTabItem( "Views & Tools" ) ) {
			DrawDbgTab_ViewsTools();
			ImGui::EndTabItem();
		}
		if ( ImGui::BeginTabItem( "Raster" ) ) {
			DrawDbgTab_Raster();
			ImGui::EndTabItem();
		}
		if ( ImGui::BeginTabItem( "Ray Tracing" ) ) {
			if ( !R_SupportsRayTracing() ) {
				ImGui::TextColored( ImVec4( 1.0f, 0.8f, 0.2f, 1.0f ), "Needs the Vulkan backend and ray-query (RTX) hardware." );
			}
			DrawDbgTab_RayTracing();
			ImGui::EndTabItem();
		}
		if ( ImGui::BeginTabItem( "Post & Temporal" ) ) {
			DrawDbgTab_PostTemporal();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
	s_rows.filtering = false;
	s_rows.debugTab  = false;
	s_rows.rowShown  = true;
}

static idStrList alDevices;
static int selAlDevice = 0;
static float audioMenuItemOffset = 0.0f;

static void InitAudioOptionsMenu()
{
	alDevices.SetNum( 0, false );
	selAlDevice = 0; // default device (another one might be set in loop below)

	const char* device = idSoundSystemLocal::s_device.GetString();
	if ( *device == '\0' || idStr::Cmp( device, "default" ) == 0 ) {
		device = nullptr;
	}

	alDevices.Append( idStr( "(System's default sound device)" ) );

	if ( idSoundSystemLocal::alEnumerateAllAvailable ) {
		const char *devs = alcGetString( NULL, ALC_ALL_DEVICES_SPECIFIER );

		while (devs && *devs) {
			if ( device && !idStr::Icmp(devs, device) ) {
				selAlDevice = alDevices.Num();
			}

			alDevices.Append( idStr( devs ) );

			devs += strlen(devs) + 1;
		}
	}

	audioMenuItemOffset = ImGui::CalcTextSize( "Strength of EFX Reverb Effects (?)" ).x;
	audioMenuItemOffset += ImGui::GetStyle().ItemSpacing.x;
}

static void DrawAudioOptionsMenu()
{
	float itemWidth = ImGui::GetContentRegionAvail().x - audioMenuItemOffset;
	ImGui::PushItemWidth( itemWidth );

	ALCdevice* alDevice = soundSystemLocal.openalDevice;

	if ( alDevice == nullptr ) {
		if ( soundSystemLocal.s_noSound.GetBool() ) {
			ImGui::TextDisabled( "Sound is disabled with s_noSound, so there's nothing to show here!" );
		} else {
			ImGui::TextDisabled( "!!! No OpenAL device is opened, so there is no sound !!!" );
		}
		return;
	}

	ImGui::SeparatorText( "Settings that require restarting DUDE" );

	if ( ImGui::Combo( "Sound Device", &selAlDevice, [](void* data, int idx) -> const char* {
			const idStrList& devs = *static_cast< const idStrList* >(data);
			return devs[idx].c_str();
		}, &alDevices, alDevices.Num() ) )
	{
		if ( selAlDevice == 0 ) {
			idSoundSystemLocal::s_device.SetString( "default" );
		} else {
			idSoundSystemLocal::s_device.SetString( alDevices[selAlDevice] );
		}
		D3::ImGuiHooks::ShowWarningOverlay( "Changing the sound device only takes effect after restarting DUDE!" );
	}
	AddTooltip( "s_device" );

	if ( !idSoundSystemLocal::EFXAvailable ) {
		ImGui::BeginDisabled();
		bool b = false;
		ImGui::Checkbox( "Use EAX/EFX Reverb Effects", &b );
		AddTooltip( "EFX effects are not available in your OpenAL implementation.\nConsider using OpenAL-Soft." );
		ImGui::EndDisabled();
	} else {
		bool useReverb = idSoundSystemLocal::s_useEAXReverb.GetBool();
		if ( ImGui::Checkbox( "Use EAX/EFX Reverb Effects", &useReverb ) ) {
			idSoundSystemLocal::s_useEAXReverb.SetBool( useReverb );
			if ( useReverb != idSoundSystemLocal::useEFXReverb ) {
				D3::ImGuiHooks::ShowWarningOverlay( "Enabling/disabling EFX only takes effect after restarting DUDE!" );
			}
		}
		AddTooltip( "s_useEAXReverb" );
	}

	ImGui::SeparatorText( "Settings that take effect immediately" );

	float vol = idSoundSystemLocal::s_volume.GetFloat(); // cvar is called s_volume_dB
	if ( vol == 0.0f && signbit(vol) != 0 ) {
		vol = 0.0f; // turn -0.0 into 0.0
	}
	if ( ImGui::SliderFloat( "Volume", &vol, -40, 10, "%.1f" ) ) {
		idSoundSystemLocal::s_volume.SetFloat( vol );
	}
	AddTooltip( "s_volume_dB" );
	AddDescrTooltip( "The game's main volume in dB. 0 is the regular maximum volume" );

	bool scaleDownAndClamp = idSoundSystemLocal::s_scaleDownAndClamp.GetBool();
	if ( ImGui::Checkbox( "Scale down and clamp all sound volumes", &scaleDownAndClamp ) ) {
		idSoundSystemLocal::s_scaleDownAndClamp.SetBool( scaleDownAndClamp );
	}
	AddCVarOptionTooltips( idSoundSystemLocal::s_scaleDownAndClamp );

	if ( idSoundSystemLocal::alOutputLimiterAvailable ) {
		int outLimSel = 1 + idMath::ClampInt( -1, 1, idSoundSystemLocal::s_alOutputLimiter.GetInteger() );
		if ( ImGui::Combo( "OpenAL output limiter", &outLimSel, "Auto (let OpenAL decide)\0Disabled\0Enabled\0" ) ) {
			idSoundSystemLocal::s_alOutputLimiter.SetInteger( outLimSel - 1 );
		}
		AddCVarOptionTooltips( idSoundSystemLocal::s_alOutputLimiter );
	} else {
		ImGui::BeginDisabled();
		int c = 0;
		ImGui::Combo( "OpenAL output limiter", &c, "Auto (let OpenAL decide)\0" );
		AddTooltip( "Your OpenAL version doesn't support configuring output-limiter (needs ALC_SOFT_output_limiter extension)" );
		ImGui::EndDisabled();
	}

	if ( idSoundSystemLocal::alHRTFavailable ) {
		int hrtfSel = 1 + idMath::ClampInt( -1, 1, idSoundSystemLocal::s_alHRTF.GetInteger() );
		if ( ImGui::Combo( "Use HRTF", &hrtfSel, "Auto (let OpenAL decide)\0Disabled\0Enabled\0" ) ) {
			idSoundSystemLocal::s_alHRTF.SetInteger( hrtfSel - 1 );
		}
		AddCVarOptionTooltips( idSoundSystemLocal::s_alHRTF );
	} else {
		ImGui::BeginDisabled();
		int c = 0;
		ImGui::Combo( "Use HRTF", &c, "Auto (let OpenAL decide)\0" );
		AddTooltip( "Your OpenAL version doesn't support configuring HRTF (needs ALC_SOFT_HRTF extension)" );
		ImGui::EndDisabled();
	}

	if ( idSoundSystemLocal::useEFXReverb ) {
		float reverbGain = idSoundSystemLocal::s_alReverbGain.GetFloat();
		if ( ImGui::SliderFloat( "Strength of EFX Reverb Effects", &reverbGain, 0, 1,
				"%.2f", ImGuiSliderFlags_AlwaysClamp ) )
		{
			idSoundSystemLocal::s_alReverbGain.SetFloat( reverbGain );
		}
		AddTooltip( "s_alReverbGain" );
		AddDescrTooltip( "the default value is 0.5" );
	} else {
		ImGui::BeginDisabled();
		float f = 0.0f;
		ImGui::SliderFloat( "Strength of EFX Reverb Effects", &f, 0, 1, "Disabled" );
		if ( !idSoundSystemLocal::EFXAvailable ) {
			AddTooltip( "Your OpenAL version doesn't support EFX" );
		} else {
			AddTooltip( "EFX reverb effects are currently disabled" );
		}
		ImGui::EndDisabled();
	}

	bool playDefaultSound = idSoundSystemLocal::s_playDefaultSound.GetBool();
	if ( ImGui::Checkbox( "Play default beep for missing sounds", &playDefaultSound ) ) {
		idSoundSystemLocal::s_playDefaultSound.SetBool( playDefaultSound );
	}
	AddCVarOptionTooltips( idSoundSystemLocal::s_playDefaultSound );

	ImGui::Separator();

	if ( ImGui::TreeNode("OpenAL Info") ) {
		ImGui::BeginDisabled();

		ImGui::Text( "OpenAL vendor: %s", alGetString(AL_VENDOR) );
		ImGui::Text( "OpenAL renderer: %s", alGetString(AL_RENDERER) );
		ImGui::Text( "OpenAL version: %s", alGetString(AL_VERSION) );

		if ( idSoundSystemLocal::alEnumerateAllAvailable ) {
			ImGui::Text( "Current playback device: %s", alcGetString( alDevice, ALC_ALL_DEVICES_SPECIFIER ) );
			ImGui::Text( "Default playback device: %s", alcGetString( nullptr, ALC_DEFAULT_ALL_DEVICES_SPECIFIER ) );
		} else {
			ImGui::Text( "Current playback device: %s", alcGetString( alDevice, ALC_DEVICE_SPECIFIER ) );
			ImGui::Text( "Default playback device: %s", alcGetString( nullptr, ALC_DEFAULT_DEVICE_SPECIFIER) );
		}

		if ( idSoundSystemLocal::alIsDisconnectAvailable ) {
			ALCint connected;
			alcGetIntegerv( alDevice, ALC_CONNECTED, 1, &connected );
			ImGui::Text( "The device is %s", connected ? "Connected" : "! Disconnected !" );
		}

		ALCint sampleRate = 0;
		alcGetIntegerv( alDevice, ALC_FREQUENCY, 1, &sampleRate );

		if ( idSoundSystemLocal::alOutputModeAvailable ) {
			const char* modeName = "Unknown / Unspecified Mode";
			ALCint mode = 0;
			alcGetIntegerv(alDevice, ALC_OUTPUT_MODE_SOFT, 1, &mode);

			switch ( mode ) {
				//case ALC_ANY_SOFT : break; // Unknown is already the default string
				case ALC_MONO_SOFT         : modeName = "Mono (1 channel)"; break;
				case ALC_STEREO_SOFT       : modeName = "Stereo (2 channels)"; break;
				case ALC_STEREO_BASIC_SOFT : modeName = "Basic Stereo"; break;
				case ALC_STEREO_UHJ_SOFT   :
					modeName = "Stereo-compatible 2-channel UHJ surround encoding";
					break;
				case ALC_STEREO_HRTF_SOFT  : modeName = "Stereo with HRTF"; break;
				case ALC_QUAD_SOFT         : modeName = "Quadraphonic (4 channels)"; break;
				case ALC_SURROUND_5_1_SOFT : modeName = "5.1 Surround"; break;
				case ALC_SURROUND_6_1_SOFT : modeName = "6.1 Surround"; break;
				case ALC_SURROUND_7_1_SOFT : modeName = "7.1 Surround"; break;
			}

			ImGui::Text( "Device's Playback Mode: %s with samplerate %dHz", modeName, sampleRate );
		} else {
			ImGui::Text( "Devices's Samplerate: %dHz", sampleRate );
		}

		if ( idSoundSystemLocal::alOutputLimiterAvailable ) {
			ALCint limiterState = 0;
			alcGetIntegerv( alDevice, ALC_OUTPUT_LIMITER_SOFT, 1, &limiterState );
			ImGui::Text( "Output-Limiter: %s", limiterState ? "Enabled" : "Disabled" );
		} else {
			ImGui::TextUnformatted( "(Output-Limiter extension ALC_SOFT_output_limiter not available)" );
		}

		if ( idSoundSystemLocal::alHRTFavailable ) {
			ALCint hrtfEnabled = 0;
			alcGetIntegerv( alDevice, ALC_HRTF_SOFT, 1, &hrtfEnabled );
			ImGui::Text( "HRTF is: %s", hrtfEnabled ? "Enabled" : "Disabled" );

			ImGui::Indent();
			ALCint status = 0;
			alcGetIntegerv( alDevice, ALC_HRTF_STATUS_SOFT, 1, &status );
			switch ( status ) {
				case ALC_HRTF_DISABLED_SOFT:
				case ALC_HRTF_ENABLED_SOFT:
					break;
				case ALC_HRTF_DENIED_SOFT:
					ImGui::TextWrapped( "HRTF is disabled because it's not allowed on the device, or disabled in the config (alsoft.conf/alsoftrc/alsoft.ini - ALC_HRTF_DENIED_SOFT)" );
					break;
				case ALC_HRTF_REQUIRED_SOFT:
					ImGui::TextWrapped( "HRTF is enabled because it's required, either by the hardware or by the config (alsoft.conf/alsoftrc/alsoft.ini - ALC_HRTF_REQUIRED_SOFT)" );
					break;
				case ALC_HRTF_HEADPHONES_DETECTED_SOFT:
					ImGui::TextWrapped( "HRTF is enabled because the device was detected as headphones (ALC_HRTF_HEADPHONES_DETECTED_SOFT)" );
					break;
				case ALC_HRTF_UNSUPPORTED_FORMAT_SOFT:
					ImGui::TextWrapped( "HRTF is disabled because it's unsupported with the current format, e.g. not stereo (ALC_HRTF_UNSUPPORTED_FORMAT_SOFT)" );
					break;
				default:
					ImGui::Text( "Not sure why HRTF is %s, unknown status value %d!", hrtfEnabled ? "enabled" : "disabled ", status );
			}
			ImGui::Unindent();
		}

		ImGui::EndDisabled();
		ImGui::TreePop();
	} else {
		AddTooltip( "Click to show information about the current OpenAL device" );
	}
}

// DUDE: a first-person-only Game -> Camera toggle: greyed out (value kept) while Third-Person View is on
static void DrawFirstPersonOnlyCheckbox( idCVar& cvar, const char* label, const char* descr )
{
	const bool thirdPerson = NamedCvar( "pm_thirdPerson" ).GetBool();
	ImGui::BeginDisabled( thirdPerson );
	bool enable = cvar.GetBool();
	if ( ImGui::Checkbox( label, &enable ) ) {
		cvar.SetBool( enable );
	}
	ImGui::EndDisabled();
	AddCVarOptionTooltips( cvar, thirdPerson
		? "First person only: in third person the whole body shows and casts its shadow. Turn Third-Person View off to change this."
		: descr );
}

static CVarOption gameOptions[] = {
	CVarOption( "Movement and Weapons" ),
	CVarOption( "in_alwaysRun", "Always Run (Multiplayer-only by default)", OT_BOOL ),
	CVarOption( "in_allowAlwaysRunInSP", "Allow Always Run and Toggle Run in Singleplayer\n(Stamina is still limited!)", OT_BOOL ),
	CVarOption( "in_toggleRun", "Toggle Run (Multiplayer-only by default)", OT_BOOL ),
	CVarOption( "in_toggleCrouch", "Toggle Crouch", OT_BOOL ),
	CVarOption( "in_toggleZoom", "Toggle Zoom", OT_BOOL ),
	CVarOption( "ui_autoReload", "Auto Weapon Reload", OT_BOOL ),
	CVarOption( "ui_autoSwitch", "Auto Weapon Switch", OT_BOOL ),
	// DUDE: the playable third-person view (Configuration.md "Third-person view"): the HUD stays up,
	// the crosshair follows the aim and the body is shadowed; the knobs frame the camera
	CVarOption( "Camera" ),
	CVarOption( "pm_thirdPerson", "Third-Person View (over the shoulder)", OT_BOOL ),
	// DUDE: first-person body awareness (Player.cpp UpdateFirstPersonBody) and the stock player shadow. Both are
	// first-person-only (third person shows the whole body and always casts its shadow), so Third-Person View greys
	// them out; their saved values stay for the way back to first person.
	CVarOption( "g_showPlayerBody", []( idCVar& cvar ) {
		DrawFirstPersonOnlyCheckbox( cvar, "Show Player Body (legs and torso when you look down)",
			"See your own legs and torso when you look down; the camera rides the body's head. "
			"Single player only. Head camera tuning: Debugging -> Post & Temporal -> First-Person Body." );
	} ),
	CVarOption( "g_showPlayerShadow", []( idCVar& cvar ) {
		DrawFirstPersonOnlyCheckbox( cvar, "Show Player Shadow",
			"Your body casts its shadow in first person (raster, RT and Path Tracing)." );
	} ),
	// (the third-person camera framing lives in Debugging -> Post & Temporal -> Third-Person Camera)
	CVarOption( "Timing" ),
	// DUDE: Doom 3's original 16 msec game tic; also on the main menu's Options > Game page
	CVarOption( "com_classicTics", "Classic 62.5 Hz Game Tics (applies at the next map load)", OT_BOOL ),
	CVarOption( "Visual" ),
	CVarOption( "g_showHud", "Show HUD", OT_BOOL ),
	CVarOption( "com_showFPS", []( idCVar& cvar ) {
		int curFormat = idMath::ClampInt( 0, 2, cvar.GetInteger() );
		const char* choices = "Don't show framerate\0Show only framerate\0Show framerate and frame times (avg/min/max)\0";
		if ( ImGui::Combo( "Show Framerate (FPS)", &curFormat, choices ) ) {
			cvar.SetInteger( curFormat );
		}
		AddTooltip( "com_showFPS" );
		AddDescrTooltip( cvar.GetDescription() );
	} ),
	CVarOption( "ui_showGun", "Show Gun Model", OT_BOOL ),
	CVarOption( "g_decals", "Show Decals", OT_BOOL ),
	CVarOption( "g_bloodEffects", "Show Blood and Gibs", OT_BOOL ),
	CVarOption( "g_doubleVision", "Show Double Vision when Taking Damage", OT_BOOL ),
	CVarOption( "g_hitEffect", "Mess Up Player Camera when Taking Damage", OT_BOOL ),
	CVarOption( "con_noPrint", "Print console output only to console, don't show when it's closed", OT_BOOL ),
};

static char playerNameBuf[128] = {};
static idCVar* ui_nameVar = nullptr;

void InitGameOptionsMenu()
{
	ui_nameVar = cvarSystem->Find( "ui_name" );

	// Note: ImGui uses UTF-8 for strings, Doom3 uses ISO8859-1, so we need to translate
	if ( D3_ISO8859_1toUTF8( ui_nameVar->GetString(), playerNameBuf, sizeof(playerNameBuf) ) == nullptr ) {
		// returning NULL means playerNameBuf wasn't big enough - that shouldn't happen,
		// at least the player name input in the original menu only allowed 40 chars
		playerNameBuf[sizeof(playerNameBuf)-1] = '\0';
	}

	InitOptions( gameOptions, IM_ARRAYSIZE(gameOptions) );
}

static int PlayerNameInputTextCallback(ImGuiInputTextCallbackData* data)
{
	if ( data->EventChar > 0xFF ) { // some unicode char that ISO8859-1 can't represent
		data->EventChar = 0;
		return 1;
	}

	if ( data->Buf ) {
		// we want at most 40 codepoints
		int newLen = D3_UTF8CutOffAfterNCodepoints( data->Buf, 40 );
		if ( newLen != data->BufTextLen ) {
			data->BufTextLen = newLen;
			data->BufDirty = true;
		}
	}

	return 0;
}

void DrawGameOptionsMenu()
{
	ImGui::Spacing();

	ImGuiInputTextFlags flags = ImGuiInputTextFlags_CallbackEdit | ImGuiInputTextFlags_CallbackCharFilter;
	if ( ImGui::InputText( "Player Name", playerNameBuf, sizeof(playerNameBuf), flags, PlayerNameInputTextCallback )
	     && playerNameBuf[0] != '\0' )
	{
		char playerNameIso[128] = {};
		if ( D3_UTF8toISO8859_1( playerNameBuf, playerNameIso, sizeof(playerNameIso), '!' ) != NULL ) {
			playerNameIso[40] = '\0'; // limit to 40 chars, like the original menu
			ui_nameVar->SetString( playerNameIso );
			// update the playerNameBuf to reflect the name as it is now: limited to 40 chars
			// and possibly containing '!' from non-translatable unicode chars
			D3_ISO8859_1toUTF8( ui_nameVar->GetString(), playerNameBuf, sizeof(playerNameBuf) );
		} else {
			D3::ImGuiHooks::ShowWarningOverlay( "Player Name way too long (max 40 chars) or contains invalid UTF-8 encoding!" );
			playerNameBuf[0] = '\0';
		}
	}
	AddTooltip( "ui_name" );

	DrawOptions( gameOptions, IM_ARRAYSIZE(gameOptions) );
}


static bool showStyleEditor = false;

static void DrawOtherOptionsMenu()
{
	ImGui::Spacing();
	float scale = D3::ImGuiHooks::GetScale();
	if ( ImGui::DragFloat("ImGui scale", &scale, 0.005f, 0.25f, 8.0f, "%.3f") ) {
		D3::ImGuiHooks::SetScale( scale );
	}
	ImGui::SameLine();
	if ( ImGui::Button("Reset") ) {
		D3::ImGuiHooks::SetScale( -1.0f );
	}

	int style_idx = imgui_style.GetInteger();
	if ( ImGui::Combo( "ImGui Style", &style_idx, "DUDE\0ImGui Default\0Userstyle\0") )
	{
		switch( style_idx )
		{
			case 0: D3::ImGuiHooks::SetImGuiStyle( D3::ImGuiHooks::Style::Dhewm3 ); break;
			case 1: D3::ImGuiHooks::SetImGuiStyle( D3::ImGuiHooks::Style::ImGui_Default ); break;
			case 2: D3::ImGuiHooks::SetImGuiStyle( D3::ImGuiHooks::Style::User ); break;
		}
		imgui_style.SetInteger( style_idx );
	}

	ImGui::Spacing();

	ImGui::Checkbox( "Show Dear ImGui Style Editor", &showStyleEditor );

	ImGui::SameLine();

	if ( ImGui::Button( "Write Userstyle" ) ) {
		D3::ImGuiHooks::WriteUserStyle();
		imgui_style.SetInteger( 2 );
	}
	AddTooltip( "Writes the current style settings (incl. colors) as userstyle" );

	static bool onlyChanges = false;
	if ( ImGui::Button( "Copy style code to clipboard" ) ) {
		D3::ImGuiHooks::CopyCurrentStyle( onlyChanges );
	}
	AddTooltip( "Generates C++ code for the current style settings (incl. colors) and copies it into the clipboard" );

	ImGui::SameLine();

	ImGui::Checkbox( "Only changed settings", &onlyChanges );
	AddTooltip( "Only generate C++ code for attributes/colors that are changed compared to the default (dark) ImGui theme" );

	ImGui::Spacing();

	if ( ImGui::Button( "Show ImGui Demo" ) ) {
		D3::ImGuiHooks::OpenWindow( D3::ImGuiHooks::D3_ImGuiWin_Demo );
	}
}

} //anon namespace

// DUDE: bridge so the classic Doom 3 quality selector (base/guis/mainmenu.gui) and
// the console can drive the enhancement presets. Defined outside the anonymous
// namespace above so it has external linkage (Common.cpp registers the command);
// ApplyEnhancementPreset stays visible from here.
//
//   dudePreset <n>   set the dude_preset cvar to raster tier n and apply it
//   dudePreset       apply whatever tier dude_preset currently holds
//
// The no-arg form is what the in-game selectors use: a choiceDef writes dude_preset (or dude_rtx)
// live, then fires "exec dudePreset" so we apply the just-written values. The ray-tracing axis is
// always read from dude_rtx (its own classic-menu selector / the ImGui tickbox write it); it is
// forced off when the device is not RT-capable, so a stale dude_rtx can never enable RT on a
// non-RT machine. Applying pins com_machineSpec to Ultra (3) - the legacy image-quality
// classification is no longer user-selectable (every GPU we support handles Ultra), so base
// texture/image quality stays maxed rather than leaving a stale low value behind.
void Com_DudePreset_f( const idCmdArgs &args )
{
	int idx;
	if ( args.Argc() >= 2 ) {
		idx = atoi( args.Argv( 1 ) );
		if ( idx < 0 || idx >= PRESET_COUNT ) {
			common->Printf( "dudePreset: index %d out of range (0..%d)\n", idx, PRESET_COUNT - 1 );
			return;
		}
		dude_preset.SetInteger( idx );
	} else {
		idx = dude_preset.GetInteger();
		if ( idx < 0 || idx >= PRESET_COUNT ) {
			// -1 = Custom / unset: nothing to apply
			return;
		}
	}
	// Ray-tracing axis: dude_rtx, clamped off on a non-RT-capable device (Apply re-checks too). dude_rtx 3 (the classic
	// menu's "PT + Ray Reconstruction") is Path Tracing with DLSS Ray Reconstruction (r_dlssRR); the row owns r_dlssRR, so
	// every other value turns it off. Without RR here (not NVIDIA / no driver support) 3 becomes plain Path Tracing.
	int rtMode = dude_rtx.GetInteger();
	if ( rtMode != RTX_OFF && !R_SupportsRayTracing() ) {
		rtMode = RTX_OFF;
	}
	bool wantRR = false;
	if ( rtMode >= RTX_COUNT ) {
		rhi::RHI *rrBackend = rhi::GetRHI();
		wantRR = rrBackend != NULL && rhi::GetActiveBackendType() == rhi::BT_VULKAN && rrBackend->RayReconstructionAvailable();
		if ( !wantRR ) {
			common->Printf( "dudePreset: DLSS Ray Reconstruction is not available here - Path Tracing without it\n" );
			dude_rtx.SetInteger( RTX_PATHTRACED );
		}
		rtMode = RTX_PATHTRACED;
	}
	ApplyEnhancementPreset( idx, rtMode );
	r_dlssRR.SetBool( wantRR );
	// decision A: keep the base image-quality classification pinned at Ultra.
	com_machineSpec.SetInteger( 3 );
}

// DUDE: which preset the live cvars currently match, or -1 for "Custom". Exposed so
// the menu code (Session*.cpp) can push it into the GUI as "dude_preset" to drive
// the classic selector's highlight.
int Com_DetectDudePreset( void )
{
	return DetectEnhancementPreset();
}

// DUDE: a raster tier's contact shadows - returns r_contactShadows (0 / 1) and fills *steps with
// r_contactShadowSteps - or -1 for no such tier. For the config-schema step that moves an old config
// onto its tier's values (Common.cpp).
// DUDE: whether a raster tier's RT overlay turns RT contact shadows on (0 / 1), or -1 for no such tier.
// For the config-schema step that moves an old config onto its tier's value (Common.cpp).
int Com_DudePresetRtContactShadows( int tier )
{
	return ( tier >= 0 && tier < PRESET_COUNT ) ? ( rtAugment[tier].rtContactShadows ? 1 : 0 ) : -1;
}

// DUDE: a tier's RT skip-below-penumbra threshold where its RT overlay blurs, or -1 (no blur there, or no such tier). For the
// config-schema step that moves a config on the tier's old value (Common.cpp).
float Com_DudePresetBlurMinPenumbra( int tier )
{
	return ( tier >= 0 && tier < PRESET_COUNT && rtAugment[tier].rtShadowBlur ) ? rtAugment[tier].blurMinPenumbra : -1.0f;
}

// DUDE: whether a raster tier + ray-tracing axis (dude_rtx: 2 = Path Tracing, 3 = Path Tracing + Ray Reconstruction) gets the
// weapon-light bounce (r_rtFlashBounce): 1 on Nightmare with Path Tracing, 0 elsewhere, -1 for no such tier. The preset apply
// and the config-schema step (Common.cpp) share it.
int Com_DudePresetFlashBounce( int tier, int rtx )
{
	if ( tier < 0 || tier >= PRESET_COUNT ) {
		return -1;
	}
	return ( tier >= PRESET_NIGHTMARE && rtx >= RTX_PATHTRACED ) ? 1 : 0;
}

int Com_DudePresetContactShadows( int tier, int *steps )
{
	if ( tier < 0 || tier >= PRESET_COUNT ) {
		return -1;
	}
	*steps = enhancementPresets[tier].contactShadowSteps;
	return enhancementPresets[tier].contactShadows ? 1 : 0;
}

// DUDE: the live ray-tracing axis state (RtMode: 0 = off, 1 = on), for the classic menu's
// Ray Tracing selector highlight (Session*.cpp pushes it into dude_rtx). Detected from the live
// RT cvars, same as the preset above.
int Com_DetectDudeRtx( void )
{
	int rtMode = RTX_OFF;
	DetectEnhancementPreset( &rtMode );
	// 3 = Path Tracing + DLSS Ray Reconstruction (the classic menu's own entry; ImGui has RR as a checkbox)
	if ( rtMode == RTX_PATHTRACED && R_DlssRRFrame() ) {
		return RTX_COUNT;
	}
	return rtMode;
}

// DUDE: whether this device can run the ray-tracing axis at all (Vulkan + ray-query). The
// classic menu shows / hides its Ray Tracing row on this (gui::rtCapable).
bool Com_RtCapable( void )
{
	return R_SupportsRayTracing();
}

// DUDE: the in-game AA selector (mainmenu.gui) on the RHI backends. Three backend
// variants of the row are visibility-switched on "gui::dudeBackend" (0 = legacy ARB,
// keeps the MSAA r_multisamples row; 1 = opengl3, None/FXAA/SMAA; 2 = Vulkan, adds
// FSR2). The choiceDef binds the dude_aa bridge cvar; onAction runs "dudeAA", which
// applies it to the real archived cvars here.
int Com_DudeAABackend( void )
{
	if ( !glConfig.rhiBackend ) {
		return 0;						// legacy ARB: hardware MSAA is the only AA
	}
	return glConfig.coreProfile ? 1 : 2;	// GL core context = opengl3; RHI without one = Vulkan
}

// What the AA selector should currently show: on Vulkan DLSS (Super Resolution, when its library is
// here) then FSR2 (both bypass the post AA), otherwise the r_rhiAA mode.
int Com_DetectDudeAA( void )
{
	if ( Com_DudeAABackend() == 2 && r_dlss.GetBool() ) {
		rhi::RHI *srBackend = rhi::GetRHI();
		if ( srBackend != NULL && srBackend->DlssAvailable() ) {
			return 4;
		}
	}
	if ( Com_DudeAABackend() == 2 && r_fsr.GetBool() ) {
		return 3;
	}
	return idMath::ClampInt( 0, 2, r_rhiAA.GetInteger() );
}

void Com_DudeAA_f( const idCmdArgs &args )
{
	int v;
	if ( args.Argc() >= 2 ) {
		v = atoi( args.Argv( 1 ) );
		dude_aa.SetInteger( v );
	} else {
		v = dude_aa.GetInteger();		// written live by the menu choiceDef
	}
	// DLSS (Super Resolution) needs Vulkan and NVIDIA's library next to the executable. The classic row cannot grey an
	// entry, so without them it is SKIPPED in the direction the player cycles: the live cvars still hold the previous
	// selection, so coming from FSR2 (forward) wraps to None and anything else (backward from None) lands on FSR2.
	// Snapping always to FSR2 trapped the row there (FSR2 -> DLSS -> FSR2). Ray Reconstruction needs no library and
	// sits on the Ray Tracing row.
	if ( v >= 4 ) {
		rhi::RHI *srBackend = ( Com_DudeAABackend() == 2 ) ? rhi::GetRHI() : NULL;
		if ( srBackend == NULL || !srBackend->DlssAvailable() ) {
			v = ( Com_DetectDudeAA() == 3 ) ? 0 : 3;
			common->Printf( "dudeAA: DLSS skipped - not available on this system (Vulkan + NVIDIA's DLSS library next to the executable, docs/dlss.md)\n" );
			dude_aa.SetInteger( v );
			// the library is the only gap: ask once per session whether to fetch it (a dialog; on yes it downloads in the
			// background and DLSS joins the row once it is in place). The row still skips DLSS this time
			DlssDownload_Offer( true );
		}
	}
	Com_ApplyDudeAA( v );
}

static bool BeginTabChild( const char* name )
{
	bool ret = ImGui::BeginChild( name, ImVec2(0, 0), 0, ImGuiChildFlags_NavFlattened );
	float itemWidth = fminf( ImGui::GetWindowWidth() * 0.5f, ImGui::GetFontSize() * 20.0f );
	ImGui::PushItemWidth( itemWidth );
	return ret;
}

static ImVec2 settingsMenuDefaultSize;
static ImVec2 settingsMenuDefaultPos;

static bool d3settingsWinInitialized = false;

static void InitDhewm3SettingsMenu()
{
	InitBindingEntries();
	InitOptions( controlOptions, IM_ARRAYSIZE(controlOptions) );

	InitGraphicsMenu();
	InitAudioOptionsMenu();
	InitGameOptionsMenu();

	const ImGuiStyle& style = ImGui::GetStyle();
	float defaultWidth = ImGui::CalcTextSize( "Control BindingsControl OptionsGraphicsDebuggingAudio OptionsGame OptionsOther Options" ).x;
	defaultWidth += 2.0f * style.WindowPadding.x + 12.0f * style.FramePadding.x + 5.0f * style.ItemInnerSpacing.x;
	ImVec2 displaySize = ImGui::GetIO().DisplaySize;
	settingsMenuDefaultSize.x = fminf( defaultWidth, displaySize.x * 0.8f );
	settingsMenuDefaultSize.y = displaySize.y * 0.95f;

	settingsMenuDefaultPos = displaySize * 0.025f;
	d3settingsWinInitialized = true;
}

// called from D3::ImGuiHooks::NewFrame() (if this window is enabled)
void Com_DrawDhewm3SettingsMenu()
{
	bool showSettingsWindow = true;

	if ( !d3settingsWinInitialized ) {
		// NOTE: InitDhewm3SettingsMenu() must be called after/by NewFrame(), because it calls
		//       ImGui::CalcTextSize() which needs a valid font texture. Especially after
		//       switching between windowed and fullscreen mode with Alt-Enter, calling it from
		//       Com_OpenCloseDhewm3SettingsMenu() caused problems (crashes)
		InitDhewm3SettingsMenu();
	}

	// to avoid people being too confused by the collapse window feature,
	// uncollapse it when it's being opened (so pressing F10 twice will restore your window)
	ImGui::SetNextWindowCollapsed( false, ImGuiCond_Appearing );
	// for some reason ImGui doesn't calculate a sane default window size when using
	// childwindows in the tabs and on first use the window is just the icons in the taskbar
	// so set a sane default size the first time it's opened (afterwards the size set by the
	// user is respected)
	ImGui::SetNextWindowSize( settingsMenuDefaultSize, ImGuiCond_FirstUseEver );
	// set a sane default pos first time each session (if the window somehow gets "lost" after
	// switching to a lower resolution, restarting DUDE will fix it)
	ImGui::SetNextWindowPos( settingsMenuDefaultPos, ImGuiCond_Once );

	ImGui::Begin("DUDE Settings", &showSettingsWindow);

	ImGuiTabBarFlags tab_bar_flags = ImGuiTabBarFlags_None;
	if (ImGui::BeginTabBar("SettingsTabBar", tab_bar_flags))
	{
		if ( ImGui::BeginTabItem("Control Bindings") ) {
			BeginTabChild("bindchild");
			DrawBindingsMenu();
			ImGui::EndChild();
			ImGui::EndTabItem();
		} else {
			bindingsMenuAlreadyOpen = false;
		}
		if ( ImGui::BeginTabItem("Control Options") ) {
			BeginTabChild( "ctrlchild" );
			DrawOptions( controlOptions, IM_ARRAYSIZE(controlOptions) );
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		// Display / renderer / enhancement settings (the former "Video Options" tab was
		// folded in here). Always visible, but the non-vanilla enhancement controls are
		// greyed out unless the running backend supports them (see DrawGraphicsMenu).
		// The legacy ARB2 renderer stays faithful to vanilla Doom 3, so those effects
		// don't apply there.
		if ( ImGui::BeginTabItem("Graphics") )
		{
			BeginTabChild( "graphicschild" );
			DrawGraphicsMenu();
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		// developer live-tuning surface for shadow maps + emissive surfaces
		if ( ImGui::BeginTabItem("Debugging") )
		{
			BeginTabChild( "shadowdbgchild" );
			DrawShadowDebugMenu();
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Audio Options"))
		{
			ImGui::BeginChild( "audiochild" );
			DrawAudioOptionsMenu();
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Game Options"))
		{
			BeginTabChild( "gamechild" );
			DrawGameOptionsMenu();
			ImGui::EndChild();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Other Options"))
		{
			BeginTabChild( "otherchild" );
			DrawOtherOptionsMenu();
			ImGui::EndChild();
			ImGui::EndTabItem();
		}

		ImGui::EndTabBar();
	}

	if ( showStyleEditor ) {
		ImGui::Begin( "Dear ImGui Style Editor", &showStyleEditor );
		ImGui::ShowStyleEditor();
		ImGui::End();
	}

	ImGui::End();
	if (!showSettingsWindow) {
		D3::ImGuiHooks::CloseWindow( D3::ImGuiHooks::D3_ImGuiWin_Settings );
	}
}


// !! Don't call this function directly, always use                          !!
// !! D3::ImGuiHooks::OpenWindow( D3::ImGuiHooks::D3_ImGuiWin_Settings )     !!
// !! or D3::ImGuiHooks::CloseWindow( D3::ImGuiHooks::D3_ImGuiWin_Settings ) !!
// (unless you're implementing those two functions, they call this..)
void Com_OpenCloseDhewm3SettingsMenu( bool open )
{
	if ( open ) {
		if ( !sessLocal.IsMultiplayer() ) {
			// if we're in a SP game, pause the game.
			// g_stopTime is the best we have for this..
			// advantage of this, compared to the main menu with its settings menu:
			// gamma and brightness can be modified and the effect is visible in realtime,
			// but (at least in SP..) the player is still safe from monsters while doing this
			idCVar* stopTime = cvarSystem->Find( "g_stoptime" );
			if ( stopTime != nullptr ) {
				stopTime->SetBool( true );
			}
		}

		d3settingsWinInitialized = false; // make sure it's initialized in first frame
	} else {
		// unset g_stopTime (no matter if we're in MP now, maybe we weren't
		// when the menu was opened, just set it to false now to be sure)
		idCVar* stopTime = cvarSystem->Find( "g_stoptime" );
		if ( stopTime != nullptr ) {
			stopTime->SetBool( false );
		}
	}
}

void Com_Dhewm3Settings_f( const idCmdArgs &args )
{
	bool menuOpen = (D3::ImGuiHooks::GetOpenWindowsMask() & D3::ImGuiHooks::D3_ImGuiWin_Settings) != 0;
	if ( !menuOpen ) {
		D3::ImGuiHooks::OpenWindow( D3::ImGuiHooks::D3_ImGuiWin_Settings );
	} else {
		if ( ImGui::IsWindowFocused( ImGuiFocusedFlags_AnyWindow ) ) {
			// if the settings window is open and an ImGui window has focus,
			// close the settings window when "dudeSettings" (or its legacy alias) is executed
			D3::ImGuiHooks::CloseWindow( D3::ImGuiHooks::D3_ImGuiWin_Settings );
		} else {
			// if the settings window is open but no ImGui window has focus,
			// give focus to one of the ImGui windows.
			// useful to get the cursor back when ingame..
			ImGui::SetNextWindowFocus();
		}
	}
}

// ===========================================================================
// PBR material editor (docs/pbr-materials.md) — a floating ImGui window that
// edits the surface under the crosshair live and writes an override line.
// ===========================================================================

// combo entry i: 0 = "none (pinned)", i > 0 = the class at display position i - 1
// (R_PbrCategoryInfo), shown by its table token
static int PbrEditor_CatForCombo( int i )
{
	return i <= 0 ? PBR_CAT_NONE : R_PbrCategoryInfo( i - 1 ).cat;
}

static const char *PbrEditor_ComboName( int i )
{
	return i <= 0 ? "none (pinned)" : R_PbrCategoryInfo( i - 1 ).token;
}

static const idMaterial *pbrEditMat = NULL;	// material under edit (NULL = none picked)
static idStr pbrEditName;
static int   pbrEditCat = 0;
static float pbrEditMetal = 0.0f, pbrEditRough = 0.58f, pbrEditWet = 1.0f, pbrEditEnv = 1.0f;
// the material's own columns as its table row gave them (-1 = '*'), and its class then: kept while the editor
// only tracks that class, so a classed row's overrides survive the live preview and a save
static float pbrEditOwnMetal = -1.0f, pbrEditOwnRough = -1.0f, pbrEditOwnWet = -1.0f, pbrEditOwnEnv = -1.0f;
static int pbrEditOwnCat = 0;
static idStr pbrEditTexFile;					// Phase D sidecar texture found for it ("" = none), probed at pick
static int   pbrEditTexLayout = PBR_MAP_NONE;

// "All sidecars" tab: brightness / contrast / gamma per channel for every sidecar (r_pbrSidecarAO / Rough / Metal),
// previewed live RELATIVE to what the textures were baked with (pbr/pbr_sidecar_baked.cfg); "Save for next bake"
// writes them to pbr/pbr_sidecar_adjust.cfg, the baker's defaults, so they are the starting point after a re-bake
static void PbrEditor_DrawGlobalTab()
{
	static idStr status;
	ImGui::TextWrapped( "Brightness, contrast and gamma for every sidecar texture at once, live (a per-texture edit in "
		"the Material tab applies on top). The sliders are the baker's settings: equal to the last bake, you see the "
		"textures as baked; moved, you see what a re-bake with them would give. Save them for the next bake, then "
		"re-bake (tools/bake_pbr_sidecars.sh, with the game closed)." );
	static const char *chanNames[3] = { "Ambient occlusion", "Roughness", "Metalness" };
	idCVar *cvars[3] = { &r_pbrSidecarAO, &r_pbrSidecarRough, &r_pbrSidecarMetal };
	for ( int c = 0; c < 3; c++ ) {
		float b, k, g, bb, bk, bg;
		R_PbrSidecarGlobal( c, b, k, g );
		R_PbrSidecarBaked( c, bb, bk, bg );
		ImGui::PushID( 100 + c );
		ImGui::SeparatorText( chanNames[c] );
		bool changed = ImGui::SliderFloat( "Brightness", &b, -1.0f, 1.0f, "%+.2f" );
		ImGui::SetItemTooltip( "Adds to every texel (after contrast). 0 = unchanged." );
		changed |= ImGui::SliderFloat( "Contrast", &k, 0.0f, 4.0f, "%.2f" );
		ImGui::SetItemTooltip( "Spreads values away from (above 1) or towards (below 1) mid grey. 1 = unchanged." );
		changed |= ImGui::SliderFloat( "Gamma", &g, 0.2f, 5.0f, "%.2f", ImGuiSliderFlags_Logarithmic );
		ImGui::SetItemTooltip( "Above 1 lifts the darker values, below 1 pushes them down; black and white stay. 1 = unchanged." );
		ImGui::TextDisabled( "last bake: %+.2f / %.2f / %.2f", bb, bk, bg );
		if ( changed ) {
			cvars[c]->SetString( va( "%.3f %.3f %.3f", b, k, g ) );
			status.Clear();
		}
		ImGui::PopID();
	}
	ImGui::Separator();
	if ( ImGui::Button( "Back to last bake" ) ) {
		for ( int c = 0; c < 3; c++ ) {
			float bb, bk, bg;
			R_PbrSidecarBaked( c, bb, bk, bg );
			cvars[c]->SetString( va( "%.3f %.3f %.3f", bb, bk, bg ) );
		}
		status.Clear();
	}
	ImGui::SetItemTooltip( "The sliders back to what the textures were baked with: the textures as they are." );
	ImGui::SameLine();
	if ( ImGui::Button( "Neutral" ) ) {
		for ( int c = 0; c < 3; c++ ) {
			cvars[c]->SetString( "0 1 1" );
		}
		status.Clear();
	}
	ImGui::SetItemTooltip( "0 / 1 / 1 on every channel: the baker's own output, without any channel adjust." );
	ImGui::SameLine();
	if ( ImGui::Button( "Save for next bake" ) ) {
		idStr written;
		status = R_PbrSidecarSaveBakeSettings( written )
			? va( "Saved %s: the next bake uses these values.", written.c_str() )
			: idStr( "Could not write pbr/pbr_sidecar_adjust.cfg." );
	}
	ImGui::SetItemTooltip( "Writes these values to pbr/pbr_sidecar_adjust.cfg in your save folder. The baker "
		"(tools/pbr_extract_maps.py) reads it as its defaults, and the sliders start from it next time." );
	if ( status.Length() ) {
		ImGui::TextColored( ImVec4( 0.45f, 1.0f, 0.55f, 1.0f ), "%s", status.c_str() );
	}
	// the same values as command-line flags (override the file)
	static const char *flags[3] = { "--ao-adjust", "--rough-adjust", "--metal-adjust" };
	idStr line;
	for ( int c = 0; c < 3; c++ ) {
		float b, k, g;
		R_PbrSidecarGlobal( c, b, k, g );
		line += va( "%s%s %.3f %.3f %.3f", line.Length() ? " " : "", flags[c], b, k, g );
	}
	if ( ImGui::SmallButton( "Copy as baker flags" ) ) {
		ImGui::SetClipboardText( line.c_str() );
		common->Printf( "PBR sidecar baker flags: %s\n", line.c_str() );
	}
	ImGui::SetItemTooltip( "%s", line.c_str() );
}

static idStr pbrEditTexStatus;					// last "Save to texture" result line
static bool  pbrEditTexStatusOk = false;

// live brightness / contrast / gamma edit of the sidecar's channels (rPbrSidecarAdjust), then "Save for next bake"
// (a step in pbr/edits/<game>.cfg the baker applies, previewed until then) or "Save to texture" (the pixels, locally)
static void PbrEditor_DrawChannelEdit()
{
	if ( !ImGui::CollapsingHeader( "Edit texture channels", ImGuiTreeNodeFlags_DefaultOpen ) ) {
		return;
	}
	ImGui::TextWrapped( "Brightness, contrast and gamma per channel, previewed live on every surface that uses this "
		"texture (also in the PBR Material View debug view). Save for next bake records them for this texture; the "
		"next bake applies them." );
	static const char *chanNames[3] = { "Ambient occlusion", "Roughness", "Metalness" };
	pbrSidecarAdjust_t &adj = rPbrSidecarAdjust;
	int sidecarLayout;
	idImage *sidecar = R_PbrTextureMap( pbrEditMat, sidecarLayout );
	bool changed = false;
	for ( int c = 0; c < 3; c++ ) {
		ImGui::PushID( c );
		ImGui::SeparatorText( chanNames[c] );
		changed |= ImGui::SliderFloat( "Brightness", &adj.brightness[c], -1.0f, 1.0f, "%+.2f" );
		ImGui::SetItemTooltip( "Adds to every texel (after contrast). 0 = unchanged." );
		changed |= ImGui::SliderFloat( "Contrast", &adj.contrast[c], 0.0f, 4.0f, "%.2f" );
		ImGui::SetItemTooltip( "Spreads values away from (above 1) or towards (below 1) mid grey. 1 = unchanged." );
		changed |= ImGui::SliderFloat( "Gamma", &adj.gamma[c], 0.2f, 5.0f, "%.2f", ImGuiSliderFlags_Logarithmic );
		ImGui::SetItemTooltip( "Above 1 lifts the darker values, below 1 pushes them down; black and white stay. 1 = unchanged." );
		ImGui::PopID();
	}
	if ( changed ) {
		adj.img = sidecar;	// preview on every draw that uses this image
		pbrEditTexStatus.Clear();
	}
	const bool identity = R_PbrSidecarAdjustIsIdentity();
	// what this texture has saved for the next bake: the sliders started there (PbrEditor_LoadFrom)
	float saved[3][3];
	const bool hasSaved = R_PbrSidecarEditGet( sidecar, saved );
	bool sameAsSaved = true;
	for ( int c = 0; c < 3; c++ ) {
		sameAsSaved = sameAsSaved && idMath::Fabs( adj.brightness[c] - saved[c][0] ) < 0.0005f
			&& idMath::Fabs( adj.contrast[c] - saved[c][1] ) < 0.0005f && idMath::Fabs( adj.gamma[c] - saved[c][2] ) < 0.0005f;
	}
	ImGui::BeginDisabled( identity );
	if ( ImGui::Button( "Reset channels" ) ) {
		R_PbrSidecarAdjustReset();
		adj.img = sidecar;	// keep previewing THIS state: without it the saved step would show under neutral sliders
		pbrEditTexStatus.Clear();
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::BeginDisabled( sameAsSaved || sidecar == NULL );
	if ( ImGui::Button( "Save for next bake" ) ) {
		idStr written;
		pbrEditTexStatusOk = R_PbrSidecarEditSave( sidecar, written );
		pbrEditTexStatus = !pbrEditTexStatusOk ? idStr( "Not saved: could not write the edit list." )
			: identity ? idStr( va( "Removed this texture's edit from %s.", written.c_str() ) )
			           : idStr( va( "Saved to %s. It shows until a pack baked with it is installed.", written.c_str() ) );
	}
	ImGui::EndDisabled();
	ImGui::SetItemTooltip( "Records these values for this texture in pbr/edits/<game>.cfg. The game keeps showing them on "
		"top of the installed texture, and the next bake (tools/pbr_extract_maps.py) applies them after its global and "
		"per-class adjust, so they end up in the pack. Works whatever the All sidecars tab is set to. With all sliders "
		"neutral it removes this texture's saved edit. %s", hasSaved ? "This texture has a saved edit." : "This texture has no saved edit." );
	ImGui::SameLine();
	// the saved texture holds only this edit; with the global adjust also on, the preview shows both, so what is
	// written would not match what is seen (and would be adjusted twice once the global values are baked)
	const bool globalOn = !R_PbrSidecarGlobalIsIdentity();
	ImGui::BeginDisabled( identity || globalOn );
	if ( ImGui::Button( "Save to texture" ) ) {
		idStr written, error;
		pbrEditTexStatusOk = R_PbrSaveSidecarEdit( pbrEditMat, written, error );
		pbrEditTexStatus = pbrEditTexStatusOk ? va( "Saved %s (fs_savepath). It now overrides the packed copy.", written.c_str() )
		                                      : va( "Not saved: %s", error.c_str() );
		if ( pbrEditTexStatusOk ) {
			R_PbrTextureMapInfo( pbrEditMat, pbrEditTexFile, pbrEditTexLayout );	// now the loose .tga
			if ( hasSaved ) {
				// the edit is in the pixels now (the save reset the sliders): drop its step, or it would apply on top
				idStr list;
				R_PbrSidecarEditSave( sidecar, list );
			}
		}
	}
	ImGui::EndDisabled();
	ImGui::SetItemTooltip( globalOn
		? "Not while the All sidecars tab differs from the last bake: what you see includes its change, a saved texture "
		  "would not. Use Save for next bake, which works either way."
		: "Writes the edited channels into <name>.tga in your save folder (fs_savepath), next to where the game looks "
		  "first, so it replaces the texture from the .pk4 for every material that uses it, on this machine only: "
		  "tools/bake_pbr_sidecars.sh keeps loose sidecars like this one out of its packs. For a pack, use Save for next bake." );
	if ( pbrEditTexStatus.Length() ) {
		ImGui::TextColored( pbrEditTexStatusOk ? ImVec4( 0.45f, 1.0f, 0.55f, 1.0f ) : ImVec4( 1.0f, 0.5f, 0.4f, 1.0f ),
			"%s", pbrEditTexStatus.c_str() );
	}
}

static void PbrEditor_LoadFrom( const idMaterial *mat )
{
	const bool newPick = mat != pbrEditMat;
	if ( newPick ) {
		R_PbrSidecarAdjustReset();		// an unsaved channel edit belongs to the previous pick
		pbrEditTexStatus.Clear();
	}
	pbrEditMat = mat;
	pbrEditName = mat ? mat->GetName() : "";
	pbrEditTexFile.Clear();
	pbrEditTexLayout = PBR_MAP_NONE;
	if ( !mat ) {
		return;
	}
	R_PbrTextureMapInfo( mat, pbrEditTexFile, pbrEditTexLayout );
	if ( newPick && pbrEditTexFile.Length() ) {
		// the channel sliders start from what this texture has saved for the next bake, and take over its preview
		int layout;
		idImage *sidecar = R_PbrTextureMap( mat, layout );
		float saved[3][3];
		if ( sidecar && R_PbrSidecarEditGet( sidecar, saved ) ) {
			for ( int c = 0; c < 3; c++ ) {
				rPbrSidecarAdjust.brightness[c] = saved[c][0];
				rPbrSidecarAdjust.contrast[c] = saved[c][1];
				rPbrSidecarAdjust.gamma[c] = saved[c][2];
			}
			rPbrSidecarAdjust.img = sidecar;
		}
	}
	pbrEditCat = mat->GetPbrCategory();
	pbrEditOwnMetal = mat->GetPbrMetalness();
	pbrEditOwnRough = mat->GetPbrRoughness();
	pbrEditOwnWet = mat->GetPbrWetness();
	pbrEditOwnEnv = mat->GetPbrEnv();
	pbrEditOwnCat = pbrEditCat;
	if ( pbrEditCat > PBR_CAT_NONE && pbrEditCat < PBR_CAT_COUNT ) {
		// tracking a category: pre-fill all 4 sliders from that category's live preset,
		// so the editor shows the real current values (not the material's -1 placeholders),
		// then the columns the material's own row sets, as the renderer resolves them
		R_PbrCategoryDefaults( pbrEditCat, pbrEditMetal, pbrEditRough, pbrEditWet, pbrEditEnv );
		if ( pbrEditOwnMetal >= 0.0f ) pbrEditMetal = pbrEditOwnMetal;
		if ( pbrEditOwnRough >= 0.0f ) pbrEditRough = pbrEditOwnRough;
		if ( pbrEditOwnWet >= 0.0f ) pbrEditWet = pbrEditOwnWet;
		if ( pbrEditOwnEnv >= 0.0f ) pbrEditEnv = pbrEditOwnEnv;
	} else {
		// pinned / long-tail: the material's own explicit values, global roughness fallback
		pbrEditMetal = mat->GetPbrMetalness() >= 0.0f ? mat->GetPbrMetalness() : 0.0f;
		pbrEditRough = mat->GetPbrRoughness() >= 0.0f ? mat->GetPbrRoughness() : r_pbrRoughness.GetFloat();
		pbrEditWet   = mat->GetPbrWetness()   >= 0.0f ? mat->GetPbrWetness()   : 1.0f;
		pbrEditEnv   = mat->GetPbrEnv()       >= 0.0f ? mat->GetPbrEnv()       : 1.0f;
	}
}

// called by the editPbrMaterial command once it has traced a material
void Com_OpenPbrMaterialEditor( const idMaterial *mat )
{
	if ( mat ) {
		PbrEditor_LoadFrom( mat );
	}
	D3::ImGuiHooks::OpenWindow( D3::ImGuiHooks::D3_ImGuiWin_PbrEditor );
}

// one line: get/slider/set for a category cvar (live; archived so it persists)
static void PbrCvarSlider( const char *label, idCVar &cv, float mn, float mx )
{
	float v = cv.GetFloat();
	if ( ImGui::SliderFloat( label, &v, mn, mx, "%.2f" ) ) {
		cv.SetFloat( v );
	}
}

// "Material" tab: edit the surface under the crosshair (per-material override line)
static void PbrEditor_DrawMaterialTab()
{
	if ( pbrEditMat == NULL ) {
		ImGui::TextWrapped( "Aim at a surface and run \"editPbrMaterial\" (bind it, e.g. `bind p editPbrMaterial`) to load the material under the crosshair." );
		return;
	}
	ImGui::TextColored( ImVec4( 0.6f, 0.8f, 1.0f, 1.0f ), "%s", pbrEditName.c_str() );
	if ( !r_pbr.GetBool() ) {
		ImGui::TextColored( ImVec4( 1.0f, 0.7f, 0.3f, 1.0f ),
			"r_pbr is 0 — enable PBR (Graphics tab) to see edits." );
	}
	// Phase D PBR sidecar (docs/pbr-materials.md sec. 7): a <diffuse>_orm / _rmao texture overrides this
	// material's metalness/roughness per texel, so say so - the two sliders would otherwise look broken
	const idStr &texFile = pbrEditTexFile;
	const int texLayout = pbrEditTexLayout;
	const bool hasTexMap = texFile.Length() > 0;
	const bool texMapLive = hasTexMap && r_pbrTextureMaps.GetBool();
	if ( hasTexMap ) {
		ImGui::Separator();
		ImGui::TextColored( ImVec4( 0.45f, 1.0f, 0.55f, 1.0f ), "Material set by texture:" );
		ImGui::TextWrapped( "%s", texFile.c_str() );
		ImGui::TextDisabled( "%s", texLayout == PBR_MAP_RMAO
			? "RMAO: R = roughness, G = metalness, B = ambient occlusion"
			: "ORM: R = ambient occlusion, G = roughness, B = metalness" );
		if ( texMapLive ) {
			ImGui::TextWrapped( "The texture sets metalness and roughness per texel, so those two sliders do nothing here. "
				"Wetness and env glow still apply, and its AO channel replaces this surface's occlusion map (with Material AO on)." );
			// the sidecar's alpha height (docs/pbr-texture-maps.md): parallax marches it in place of the runtime field
			float heightDepth = 0.0f, heightPlane = 0.5f;
			const int heightInfo = R_PbrTextureMapHeightInfo( pbrEditMat, heightDepth, heightPlane );
			if ( heightInfo > 0 ) {
				if ( heightDepth > 0.0f ) {
					ImGui::TextDisabled( "A = height (baked depth %.4f, face at %.2f): parallax uses it on world surfaces",
						heightDepth, heightPlane );
				} else {
					ImGui::TextDisabled( "A = height (hand-made, no baked depth, face at %.2f): parallax uses it on world surfaces",
						heightPlane );
				}
			} else if ( heightInfo == 0 ) {
				ImGui::TextDisabled( "No height in the alpha: parallax uses the runtime height field" );
			}
			PbrEditor_DrawChannelEdit();
		} else {
			ImGui::TextColored( ImVec4( 1.0f, 0.7f, 0.3f, 1.0f ),
				"r_pbrTextureMaps is 0 — the texture is ignored and the sliders below apply." );
		}
	}
	ImGui::Separator();

	const int comboCount = R_PbrNumCategoryInfos() + 1;
	int comboIdx = 0;
	for ( int i = 0; i < comboCount; i++ ) {
		if ( PbrEditor_CatForCombo( i ) == pbrEditCat ) { comboIdx = i; }
	}
	bool comboChanged = false;
	if ( ImGui::BeginCombo( "Category", PbrEditor_ComboName( comboIdx ) ) ) {
		const char *group = NULL;
		for ( int i = 0; i < comboCount; i++ ) {
			if ( i > 0 && ( group == NULL || idStr::Cmp( group, R_PbrCategoryInfo( i - 1 ).group ) != 0 ) ) {
				group = R_PbrCategoryInfo( i - 1 ).group;
				ImGui::SeparatorText( group );
			}
			if ( ImGui::Selectable( PbrEditor_ComboName( i ), i == comboIdx ) && i != comboIdx ) {
				comboIdx = i;
				comboChanged = true;
			}
		}
		ImGui::EndCombo();
	}
	if ( comboChanged ) {
		pbrEditCat = PbrEditor_CatForCombo( comboIdx );
		// re-attaching to a category re-fills the sliders from its preset (so you see and
		// start from its live values); selecting "none" keeps the current numbers as a pin
		if ( pbrEditCat > PBR_CAT_NONE && pbrEditCat < PBR_CAT_COUNT ) {
			R_PbrCategoryDefaults( pbrEditCat, pbrEditMetal, pbrEditRough, pbrEditWet, pbrEditEnv );
		}
	}

	// all four sliders are always live — no greying. Pre-filled from the category preset
	// when tracking; touching ANY of them forks this one material to a pinned custom.
	bool edited = false;
	ImGui::BeginDisabled( texMapLive );		// set per texel by the sidecar texture (see above)
	edited |= ImGui::SliderFloat( "Metalness", &pbrEditMetal, 0.0f, 1.0f, texMapLive ? "from texture" : "%.2f" );
	edited |= ImGui::SliderFloat( "Roughness", &pbrEditRough, 0.03f, 1.0f, texMapLive ? "from texture" : "%.2f" );
	ImGui::EndDisabled();
	edited |= ImGui::SliderFloat( "Wetness (spec energy)", &pbrEditWet, 0.0f, 4.0f, "%.2f" );
	edited |= ImGui::SliderFloat( "Env glow (metal)", &pbrEditEnv, 0.0f, 4.0f, "%.2f" );

	// fork-on-edit: editing a category-tracked material detaches it to "none (pinned)".
	// The current values are already in the sliders, so the look is preserved — only this
	// material forks; the rest of the category is untouched. Re-attach via the dropdown.
	if ( edited && pbrEditCat != PBR_CAT_NONE ) {
		pbrEditCat = PBR_CAT_NONE;
	}
	const bool pinned = ( pbrEditCat == PBR_CAT_NONE );
	if ( pinned ) {
		ImGui::TextDisabled( "pinned (custom values) — pick a category above to re-attach and track it" );
	} else {
		ImGui::TextDisabled( "tracking '%s' — move any slider to fork this material to a custom pin", PbrEditor_ComboName( comboIdx ) );
	}

	// tracking -> inherit (-1) so the material follows its category live, keeping the columns its own
	// row sets while it still tracks the class it came with; pinned -> all four explicit (the fork snapshot)
	const bool ownClass = !pinned && pbrEditCat == pbrEditOwnCat;
	const float liveMetal = pinned ? pbrEditMetal : ( ownClass ? pbrEditOwnMetal : -1.0f );
	const float liveRough = pinned ? pbrEditRough : ( ownClass ? pbrEditOwnRough : -1.0f );
	const float liveWet   = pinned ? pbrEditWet   : ( ownClass ? pbrEditOwnWet   : -1.0f );
	const float liveEnv   = pinned ? pbrEditEnv   : ( ownClass ? pbrEditOwnEnv   : -1.0f );

	// live preview: push the current values straight onto the material
	const_cast<idMaterial *>( pbrEditMat )->SetPbrLive( liveMetal, liveRough, liveWet, liveEnv, pbrEditCat );

	ImGui::Separator();
	if ( ImGui::Button( "Save to pbr_overrides.cfg" ) ) {
		R_PbrWriteOverrideLine( pbrEditMat, liveMetal, liveRough, liveWet, liveEnv, pbrEditCat );
	}
	ImGui::SameLine();
	if ( ImGui::Button( "Re-pick" ) ) {
		const idMaterial *m = R_PbrPickCrosshairMaterial();
		if ( m ) {
			PbrEditor_LoadFrom( m );
		} else {
			D3::ImGuiHooks::ShowWarningOverlay( "No surface under the crosshair" );
		}
	}
	ImGui::SameLine();
	if ( ImGui::Button( "Revert" ) ) {
		const_cast<idMaterial *>( pbrEditMat )->ApplyPbrTable();	// restore file values
		PbrEditor_LoadFrom( pbrEditMat );
	}
}

// "Categories" tab: the shared per-category defaults. Every material tagged with a
// category reads these live at draw time, so a change moves the whole class at once;
// pinned 'none'/custom materials are unaffected. These are the same archived cvars
// as the Developer tab, so edits persist to the config.
static void PbrEditor_DrawCategoriesTab()
{
	ImGui::TextWrapped( "Shared defaults per category — change one and every material tagged with that category updates live. Pinned 'none'/custom materials keep their own values." );
	if ( !r_pbr.GetBool() ) {
		ImGui::TextColored( ImVec4( 1.0f, 0.7f, 0.3f, 1.0f ), "r_pbr is 0 — enable PBR to see changes." );
	}

	ImGui::Spacing();
	PbrCategoryGrid();
	ImGui::Spacing();
	if ( ImGui::Button( "Save Category Defaults" ) ) {
		R_PbrWriteCategoryDefaults();
	}
	ImGui::SameLine();
	ImGui::TextDisabled( "-> pbr_overrides.cfg (@cat rows)" );

	ImGui::Spacing();
	PbrCvarSlider( "Metal Color Retention", r_pbrMetalDiffuse, 0.0f, 1.0f );
	ImGui::TextDisabled( "keeps the asset's painted color on metals (0 = physical kill, 1 = full)" );
}

// Copy / paste mode: copy one texture's channel edit (right click, the texture under the crosshair) and paste it onto
// others (left click), with the game's mouse look free; middle click returns to the editor. A paste is that texture's
// "Save for next bake", so it is previewed at once and the next bake applies it. The copied texture shows green.
static bool  pbrClipValid = false;
static float pbrClip[3][3];				// per channel (AO, rough, metal): brightness, contrast, gamma
static idImage *pbrClipImg = NULL;
static idStr pbrClipName;
static idStr pbrPickStatus;
static bool  pbrPickStatusOk = true;
static bool  pbrPickRefocus = false;		// the editor comes back from the mode: focus it as it reappears

// neutral copied values: nothing to match (every texture without an edit would light up)
static bool PbrEditor_ClipIsNeutral()
{
	for ( int c = 0; c < 3; c++ ) {
		if ( idMath::Fabs( pbrClip[c][0] ) > 0.0005f || idMath::Fabs( pbrClip[c][1] - 1.0f ) > 0.0005f
		     || idMath::Fabs( pbrClip[c][2] - 1.0f ) > 0.0005f ) {
			return false;
		}
	}
	return true;
}

// the renderer's highlight: the copied texture green, the textures whose saved edit matches it orange
static void PbrEditor_UpdateHighlight()
{
	const bool on = D3::ImGuiHooks::GetPbrPickMode() && pbrClipValid;
	rPbrHighlightImg = on ? pbrClipImg : NULL;
	rPbrMatchActive = on && !PbrEditor_ClipIsNeutral();
	memcpy( rPbrMatchBcg, pbrClip, sizeof( rPbrMatchBcg ) );
}

static void PbrEditor_SetPickMode( bool on )
{
	D3::ImGuiHooks::SetPbrPickMode( on );
	PbrEditor_UpdateHighlight();
	pbrPickStatus.Clear();
}

// the sidecar texture of the surface under the crosshair, or NULL with the reason in pbrPickStatus
static idImage *PbrEditor_PickSidecar( const idMaterial *&mat )
{
	mat = R_PbrPickCrosshairMaterial();
	if ( mat == NULL ) {
		pbrPickStatus = "No surface under the crosshair.";
		pbrPickStatusOk = false;
		return NULL;
	}
	int layout;
	idImage *img = R_PbrTextureMap( mat, layout );
	if ( img == NULL ) {
		pbrPickStatus = va( "%s has no PBR texture (sidecar).", mat->GetName() );
		pbrPickStatusOk = false;
	}
	return img;
}

static void PbrEditor_HandlePickClick()
{
	const int click = D3::ImGuiHooks::TakePbrPickClick();
	if ( click == D3::ImGuiHooks::PBR_PICK_EXIT ) {
		PbrEditor_SetPickMode( false );
		pbrPickRefocus = true;			// drawn again this frame, focused (the cursor comes back with it)
		return;
	}
	if ( click == D3::ImGuiHooks::PBR_PICK_COPY ) {
		const idMaterial *mat;
		idImage *img = PbrEditor_PickSidecar( mat );
		if ( img == NULL ) {
			return;
		}
		if ( img == rPbrSidecarAdjust.img ) {
			// the texture under edit: what its sliders show now, saved or not
			for ( int c = 0; c < 3; c++ ) {
				pbrClip[c][0] = rPbrSidecarAdjust.brightness[c];
				pbrClip[c][1] = rPbrSidecarAdjust.contrast[c];
				pbrClip[c][2] = rPbrSidecarAdjust.gamma[c];
			}
		} else {
			R_PbrSidecarEditGet( img, pbrClip );	// its saved edit, or neutral values when it has none
		}
		pbrClipValid = true;
		pbrClipImg = img;
		pbrClipName = img->imgName;
		PbrEditor_UpdateHighlight();
		pbrPickStatus = va( "Copied %s.", pbrClipName.c_str() );
		pbrPickStatusOk = true;
	} else if ( click == D3::ImGuiHooks::PBR_PICK_PASTE ) {
		if ( !pbrClipValid ) {
			pbrPickStatus = "Nothing copied yet: right click a texture first.";
			pbrPickStatusOk = false;
			return;
		}
		const idMaterial *mat;
		idImage *img = PbrEditor_PickSidecar( mat );
		if ( img == NULL ) {
			return;
		}
		if ( img == pbrClipImg ) {
			pbrPickStatus = "That is the copied texture itself.";
			pbrPickStatusOk = false;
			return;
		}
		// the copied values as this texture's edit, saved for the next bake (previewed from the edit list)
		for ( int c = 0; c < 3; c++ ) {
			rPbrSidecarAdjust.brightness[c] = pbrClip[c][0];
			rPbrSidecarAdjust.contrast[c] = pbrClip[c][1];
			rPbrSidecarAdjust.gamma[c] = pbrClip[c][2];
		}
		rPbrSidecarAdjust.img = img;
		idStr written;
		if ( R_PbrSidecarEditSave( img, written ) ) {
			pbrPickStatus = va( "Pasted onto %s (saved for the next bake).", img->imgName.c_str() );
			pbrPickStatusOk = true;
		} else {
			pbrPickStatus = "Not pasted: could not write the edit list.";
			pbrPickStatusOk = false;
		}
		PbrEditor_LoadFrom( mat );	// the editor now shows the texture pasted onto
	}
}

// the mode's instructions, over the game view while it runs
static void PbrEditor_DrawPickOverlay()
{
	if ( !D3::ImGuiHooks::GetPbrPickMode() ) {
		return;
	}
	const ImVec2 size = ImGui::GetIO().DisplaySize;
	ImDrawList *dl = ImGui::GetForegroundDrawList();
	idStr lines[3];
	lines[0] = "PBR copy / paste:  right click = copy   left click = paste   press the wheel = back to the editor";
	lines[1] = !pbrClipValid ? idStr( "nothing copied yet" )
		: PbrEditor_ClipIsNeutral() ? idStr( va( "copied (green): %s - no edit, so nothing to match in orange", pbrClipName.c_str() ) )
		: idStr( va( "copied (green): %s   orange = textures saved with exactly these values", pbrClipName.c_str() ) );
	lines[2] = pbrPickStatus;
	const ImU32 colors[3] = { IM_COL32( 255, 255, 255, 255 ), IM_COL32( 110, 255, 140, 255 ),
		pbrPickStatusOk ? IM_COL32( 200, 220, 255, 255 ) : IM_COL32( 255, 140, 110, 255 ) };
	float y = size.y * 0.62f;
	for ( int i = 0; i < 3; i++ ) {
		if ( lines[i].Length() == 0 ) {
			continue;
		}
		const ImVec2 ts = ImGui::CalcTextSize( lines[i].c_str() );
		const ImVec2 pos( ( size.x - ts.x ) * 0.5f, y );
		dl->AddRectFilled( ImVec2( pos.x - 6.0f, pos.y - 2.0f ), ImVec2( pos.x + ts.x + 6.0f, pos.y + ts.y + 2.0f ), IM_COL32( 0, 0, 0, 150 ) );
		dl->AddText( pos, colors[i], lines[i].c_str() );
		y += ts.y + 6.0f;
	}
}

// called from D3::ImGuiHooks::NewFrame() (if this window is enabled)
void Com_DrawPbrMaterialEditor()
{
	bool show = true;
	PbrEditor_HandlePickClick();
	PbrEditor_DrawPickOverlay();
	if ( D3::ImGuiHooks::GetPbrPickMode() ) {
		// the window is not drawn while picking: under the hidden pointer it took the mouse and stopped mouse look.
		// The window stays open (this keeps running for the clicks and the hint); pressing the wheel brings it back
		return;
	}
	if ( pbrPickRefocus ) {
		ImGui::SetNextWindowFocus();
		pbrPickRefocus = false;
	}
	ImGui::SetNextWindowSize( ImVec2( 470.0f, 0.0f ), ImGuiCond_FirstUseEver );
	if ( ImGui::Begin( "PBR Material Editor", &show ) ) {
		// the same selector as Debug Views > PBR Material View (r_pbrDebugView), here so a channel can be
		// isolated while editing it; the legend says what black and white mean for the channel shown
		{
			int view = idMath::ClampInt( 0, 4, r_pbrDebugView.GetInteger() );
			const char *views[] = { "Off (normal view)", "Ambient occlusion", "Roughness", "Metalness", "ORM texture (R AO, G rough, B metal)" };
			if ( ImGui::Combo( "Debug view", &view, views, IM_ARRAYSIZE( views ) ) ) {
				r_pbrDebugView.SetInteger( view );
			}
			ImGui::SetItemTooltip( "Show one PBR channel over the frame instead of the lit scene, as exact values "
				"(black 0, mid grey 0.5, white 1). Same as Debug Views > PBR Material View, or pbrDebugViewNext. (r_pbrDebugView)" );
			static const char *legend[] = { NULL, "black = buried crease, white = open (no occlusion)",
				"black = smooth / glossy, white = rough / matte", "black = not metal, white = bare metal",
				"red = AO, green = roughness, blue = metalness" };
			if ( view > 0 ) {
				ImGui::TextDisabled( "%s", legend[view] );
			}
		}
		// A/B the sidecars against the table: off = every material shows its table values (r_pbrTextureMaps)
		{
			bool texMaps = r_pbrTextureMaps.GetBool();
			if ( ImGui::Checkbox( "Per-pixel textures (ORM sidecars)", &texMaps ) ) {
				r_pbrTextureMaps.SetBool( texMaps );
			}
			ImGui::SetItemTooltip( "Use the <diffuse>_orm / _rmao sidecar textures for per-pixel roughness, metalness "
				"and AO. Off: every material falls back to its PBR table values, live, to compare the two. Same as "
				"Graphics > Lighting > Per-Pixel PBR Textures. (r_pbrTextureMaps)" );
		}
		// copy / paste mode: the game gets the mouse back (this window loses focus) and its buttons pick
		{
			const bool picking = D3::ImGuiHooks::GetPbrPickMode();
			if ( ImGui::Button( "Copy / paste mode" ) && !picking ) {
				PbrEditor_SetPickMode( true );
				ImGui::SetWindowFocus( NULL );	// look around at once: the game has the mouse, this window hides
			}
			ImGui::SetItemTooltip( "Copy one texture's channel edit to others. In the game (mouse look on): right click "
				"copies the texture under the crosshair (it turns green), left click pastes onto the texture under the "
				"crosshair and saves it for the next bake (as Save for next bake), pressing the wheel brings this window "
				"back (it hides meanwhile, so it never blocks the view). Textures "
				"whose saved edit has exactly the copied values turn orange, so a paste shows at once. The mouse buttons "
				"do not shoot while this is on." );
			if ( pbrClipValid ) {
				ImGui::SameLine();
				ImGui::TextDisabled( "copied: %s", pbrClipName.c_str() );
			}
		}
		ImGui::Separator();
		if ( ImGui::BeginTabBar( "PbrEditorTabs" ) ) {
			if ( ImGui::BeginTabItem( "Material" ) ) {
				PbrEditor_DrawMaterialTab();
				ImGui::EndTabItem();
			}
			if ( ImGui::BeginTabItem( "Categories" ) ) {
				PbrEditor_DrawCategoriesTab();
				ImGui::EndTabItem();
			}
			if ( ImGui::BeginTabItem( "All sidecars" ) ) {
				PbrEditor_DrawGlobalTab();
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
	}
	ImGui::End();
	if ( !show ) {
		if ( D3::ImGuiHooks::GetPbrPickMode() ) {
			PbrEditor_SetPickMode( false );		// no mouse buttons left captured, no green left behind
		}
		if ( pbrEditMat ) {
			// discard unsaved live per-material edits on close (category cvars persist)
			const_cast<idMaterial *>( pbrEditMat )->ApplyPbrTable();
		}
		D3::ImGuiHooks::CloseWindow( D3::ImGuiHooks::D3_ImGuiWin_PbrEditor );
	}
}

void Com_EditPbrMaterial_f( const idCmdArgs &args )
{
	const idMaterial *m = R_PbrPickCrosshairMaterial();
	if ( m == NULL ) {
		common->Printf( "editPbrMaterial: no surface under the crosshair (aim at one and retry)\n" );
	}
	Com_OpenPbrMaterialEditor( m );
}

#else // IMGUI_DISABLE - just a stub function

#include "Common.h"

void Com_Dhewm3Settings_f( const idCmdArgs &args )
{
	common->Warning( "Dear ImGui is disabled in this build, so the DUDE settings menu is not available!" );
}

void Com_EditPbrMaterial_f( const idCmdArgs &args )
{
	common->Warning( "Dear ImGui is disabled in this build, so the PBR material editor is not available!" );
}

// DUDE: the enhancement presets live in the ImGui section; without it there is no
// preset table to apply. Stubs keep Common.cpp's command registration and the
// Session menu-var sync linking (e.g. the dedicated server, which always builds
// with IMGUI_DISABLE).
void Com_DudePreset_f( const idCmdArgs &args )
{
	common->Warning( "Dear ImGui is disabled in this build, so DUDE quality presets are not available!" );
}

int Com_DetectDudePreset( void )
{
	return -1;
}

int Com_DudePresetContactShadows( int tier, int *steps )
{
	return -1;
}

int Com_DudePresetRtContactShadows( int tier )
{
	return -1;
}

int Com_DudePresetFlashBounce( int tier, int rtx )
{
	return -1;
}

float Com_DudePresetBlurMinPenumbra( int tier )
{
	return -1.0f;
}

int Com_DetectDudeRtx( void )
{
	return 0;
}

bool Com_RtCapable( void )
{
	return false;
}

#endif
