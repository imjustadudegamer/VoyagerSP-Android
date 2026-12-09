/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

#ifdef USE_LOCAL_HEADERS
#	include "SDL.h"
#else
#	include <SDL.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "../client/client.h"
#include "../../sp/sp_ui.h"   // EF1 SP native UI: guard direct VM_Call(uivm,...) (uivm==NULL in SP mode)
#include "../client/touch_controls.h"
#include "../sys/sys_local.h"
#ifdef __ANDROID__
#include <android/log.h>
#endif

#if !SDL_VERSION_ATLEAST(2, 0, 17)
#define KMOD_SCROLL KMOD_RESERVED
#endif

static cvar_t *in_keyboardDebug     = NULL;
static cvar_t *in_utf8              = NULL;

static SDL_GameController *gamepad = NULL;
static int gamepadSentKey[SDL_CONTROLLER_BUTTON_MAX];   // menu-key translation memory (see IN_GamepadMenuKey)

#ifdef __ANDROID__
/* Synchronous Android lifecycle handling. SDL posts APP_* events from the
   activity thread; waiting for the queued copy can mean rendering one more
   frame into a destroyed surface. The filter only flips a flag (no cvar /
   engine calls — those are not thread-safe); IN_Frame applies it. */
static volatile int in_androidBackgrounded;

static int SDLCALL IN_AndroidLifecycleFilter( void *userdata, SDL_Event *e )
{
	switch ( e->type )
	{
		case SDL_APP_WILLENTERBACKGROUND:
		case SDL_APP_DIDENTERBACKGROUND:
			in_androidBackgrounded = 1;
			break;
		case SDL_APP_WILLENTERFOREGROUND:
		case SDL_APP_DIDENTERFOREGROUND:
			in_androidBackgrounded = 0;
			break;
	}
	return 1;   // keep the event queued for the normal handler too
}

/* Read by CL_IsMinimized (renderervk polls it every frame) so the renderer
   sees the background transition immediately, not a frame later. */
qboolean Sys_AndroidBackgrounded( void )
{
	return in_androidBackgrounded ? qtrue : qfalse;
}
#endif
static SDL_Joystick *stick = NULL;

static qboolean mouseAvailable = qfalse;
static qboolean mouseActive = qfalse;

#ifdef USE_FLEXIBLE_DISPLAY
static int mouseLastX = 0;
static int mouseLastY = 0;
static float mouse640X = 0.0f;
static float mouse640Y = 0.0f;
static qboolean in_showUICursor = qfalse;
#endif

static cvar_t *in_mouse             = NULL;
static cvar_t *in_nograb;

static cvar_t *in_joystick          = NULL;
static cvar_t *in_joystickThreshold = NULL;
static cvar_t *in_joystickNo        = NULL;
static cvar_t *in_joystickUseAnalog = NULL;
// PORT-ONLY pad poll throttle (EF2's in_padPollUsec). 1000us is one poll per
// millisecond; 0 restores the per-pass poll for an A/B.
static cvar_t *in_padPollUsec       = NULL;
static int     in_lastPadPoll       = 0;
/* Force feedback (desktop): weapon-fire and damage pulses.  in_rumble
   defaults to 0 on Android so that build's behaviour is unchanged. */
static cvar_t *in_rumble            = NULL;
static cvar_t *in_rumbleStrength    = NULL;
static int     in_lastDamageEvent   = -1;
#ifndef __ANDROID__
/* Last desktop fullscreen state applied to the window (-1 = not seeded).
   Reset in IN_Init so a vid_restart re-seeds it from r_fullscreen instead of
   queuing a second restart for a change the menu already applied. */
static int     in_lastFullscreen    = -1;
#endif
// CROUCH-as-toggle (default on) for BOTH the touch CROUCH button and the gamepad B button (K_PAD0_B).
// Declared up here (not by the touch statics) so the gamepad button handler above can see them too.
static cvar_t *cl_crouchToggle      = NULL;   // 1 (default) = CROUCH is a tap-toggle, not hold-to-crouch
static qboolean tc_crouchToggled    = qfalse; // sticky crouch state, shared by touch + gamepad

static int vidRestartTime = 0;

static int in_eventTime = 0;

static SDL_Window *SDL_window = NULL;

#define CTRL(a) ((a)-'a'+1)

/*
===============
IN_PrintKey
===============
*/
static void IN_PrintKey( const SDL_Keysym *keysym, keyNum_t key, qboolean down )
{
	if( down )
		Com_Printf( "+ " );
	else
		Com_Printf( "  " );

	Com_Printf( "Scancode: 0x%02x(%s) Sym: 0x%02x(%s)",
			keysym->scancode, SDL_GetScancodeName( keysym->scancode ),
			keysym->sym, SDL_GetKeyName( keysym->sym ) );

	if( keysym->mod & KMOD_LSHIFT )   Com_Printf( " KMOD_LSHIFT" );
	if( keysym->mod & KMOD_RSHIFT )   Com_Printf( " KMOD_RSHIFT" );
	if( keysym->mod & KMOD_LCTRL )    Com_Printf( " KMOD_LCTRL" );
	if( keysym->mod & KMOD_RCTRL )    Com_Printf( " KMOD_RCTRL" );
	if( keysym->mod & KMOD_LALT )     Com_Printf( " KMOD_LALT" );
	if( keysym->mod & KMOD_RALT )     Com_Printf( " KMOD_RALT" );
	if( keysym->mod & KMOD_LGUI )     Com_Printf( " KMOD_LGUI" );
	if( keysym->mod & KMOD_RGUI )     Com_Printf( " KMOD_RGUI" );
	if( keysym->mod & KMOD_NUM )      Com_Printf( " KMOD_NUM" );
	if( keysym->mod & KMOD_CAPS )     Com_Printf( " KMOD_CAPS" );
	if( keysym->mod & KMOD_MODE )     Com_Printf( " KMOD_MODE" );
	if( keysym->mod & KMOD_SCROLL )   Com_Printf( " KMOD_SCROLL" );

	Com_Printf( " Q:0x%02x(%s)\n", key, Key_KeynumToString( key ) );
}

#define MAX_CONSOLE_KEYS 16

/*
===============
IN_IsConsoleKey

TODO: If the SDL_Scancode situation improves, use it instead of
      both of these methods
===============
*/
static qboolean IN_IsConsoleKey( keyNum_t key, int character )
{
	typedef struct consoleKey_s
	{
		enum
		{
			QUAKE_KEY,
			CHARACTER
		} type;

		union
		{
			keyNum_t key;
			int character;
		} u;
	} consoleKey_t;

	static consoleKey_t consoleKeys[ MAX_CONSOLE_KEYS ];
	static int numConsoleKeys = 0;
	int i;

	// Only parse the variable when it changes
	if( cl_consoleKeys->modified )
	{
		char *text_p, *token;

		cl_consoleKeys->modified = qfalse;
		text_p = cl_consoleKeys->string;
		numConsoleKeys = 0;

		while( numConsoleKeys < MAX_CONSOLE_KEYS )
		{
			consoleKey_t *c = &consoleKeys[ numConsoleKeys ];
			int charCode = 0;

			token = COM_Parse( &text_p );
			if( !token[ 0 ] )
				break;

			charCode = Com_HexStrToInt( token );

			if( charCode > 0 )
			{
				c->type = CHARACTER;
				c->u.character = charCode;
			}
			else
			{
				c->type = QUAKE_KEY;
				c->u.key = Key_StringToKeynum( token );

				// 0 isn't a key
				if( c->u.key <= 0 )
					continue;
			}

			numConsoleKeys++;
		}
	}

	// If the character is the same as the key, prefer the character
	if( key == character )
		key = 0;

	for( i = 0; i < numConsoleKeys; i++ )
	{
		consoleKey_t *c = &consoleKeys[ i ];

		switch( c->type )
		{
			case QUAKE_KEY:
				if( key && c->u.key == key )
					return qtrue;
				break;

			case CHARACTER:
				if( c->u.character == character )
					return qtrue;
				break;
		}
	}

	return qfalse;
}

/*
===============
IN_TranslateSDLToQ3Key
===============
*/
static keyNum_t IN_TranslateSDLToQ3Key( SDL_Keysym *keysym, qboolean down )
{
	keyNum_t key = 0;

	if( keysym->scancode >= SDL_SCANCODE_1 && keysym->scancode <= SDL_SCANCODE_0 )
	{
		// Always map the number keys as such even if they actually map
		// to other characters (eg, "1" is "&" on an AZERTY keyboard).
		// This is required for SDL before 2.0.6, except on Windows
		// which already had this behavior.
		if( keysym->scancode == SDL_SCANCODE_0 )
			key = '0';
		else
			key = '1' + keysym->scancode - SDL_SCANCODE_1;
	}
	else if( keysym->sym >= SDLK_SPACE && keysym->sym < SDLK_DELETE )
	{
		// These happen to match the ASCII chars
		key = (int)keysym->sym;
	}
	else
	{
		switch( keysym->sym )
		{
			case SDLK_PAGEUP:       key = K_PGUP;          break;
			case SDLK_KP_9:         key = K_KP_PGUP;       break;
			case SDLK_PAGEDOWN:     key = K_PGDN;          break;
			case SDLK_KP_3:         key = K_KP_PGDN;       break;
			case SDLK_KP_7:         key = K_KP_HOME;       break;
			case SDLK_HOME:         key = K_HOME;          break;
			case SDLK_KP_1:         key = K_KP_END;        break;
			case SDLK_END:          key = K_END;           break;
			case SDLK_KP_4:         key = K_KP_LEFTARROW;  break;
			case SDLK_LEFT:         key = K_LEFTARROW;     break;
			case SDLK_KP_6:         key = K_KP_RIGHTARROW; break;
			case SDLK_RIGHT:        key = K_RIGHTARROW;    break;
			case SDLK_KP_2:         key = K_KP_DOWNARROW;  break;
			case SDLK_DOWN:         key = K_DOWNARROW;     break;
			case SDLK_KP_8:         key = K_KP_UPARROW;    break;
			case SDLK_UP:           key = K_UPARROW;       break;
			case SDLK_ESCAPE:       key = K_ESCAPE;        break;
#ifdef __ANDROID__
			case SDLK_AC_BACK:      key = K_ESCAPE;        break;  // Android back = ESC/menu
#endif
			case SDLK_KP_ENTER:     key = K_KP_ENTER;      break;
			case SDLK_RETURN:       key = K_ENTER;         break;
			case SDLK_TAB:          key = K_TAB;           break;
			case SDLK_F1:           key = K_F1;            break;
			case SDLK_F2:           key = K_F2;            break;
			case SDLK_F3:           key = K_F3;            break;
			case SDLK_F4:           key = K_F4;            break;
			case SDLK_F5:           key = K_F5;            break;
			case SDLK_F6:           key = K_F6;            break;
			case SDLK_F7:           key = K_F7;            break;
			case SDLK_F8:           key = K_F8;            break;
			case SDLK_F9:           key = K_F9;            break;
			case SDLK_F10:          key = K_F10;           break;
			case SDLK_F11:          key = K_F11;           break;
			case SDLK_F12:          key = K_F12;           break;
			case SDLK_F13:          key = K_F13;           break;
			case SDLK_F14:          key = K_F14;           break;
			case SDLK_F15:          key = K_F15;           break;

			case SDLK_BACKSPACE:    key = K_BACKSPACE;     break;
			case SDLK_KP_PERIOD:    key = K_KP_DEL;        break;
			case SDLK_DELETE:       key = K_DEL;           break;
			case SDLK_PAUSE:        key = K_PAUSE;         break;

			case SDLK_LSHIFT:
			case SDLK_RSHIFT:       key = K_SHIFT;         break;

			case SDLK_LCTRL:
			case SDLK_RCTRL:        key = K_CTRL;          break;

#ifdef __APPLE__
			case SDLK_RGUI:
			case SDLK_LGUI:         key = K_COMMAND;       break;
#else
			case SDLK_RGUI:
			case SDLK_LGUI:         key = K_SUPER;         break;
#endif

			case SDLK_RALT:
			case SDLK_LALT:         key = K_ALT;           break;

			case SDLK_KP_5:         key = K_KP_5;          break;
			case SDLK_INSERT:       key = K_INS;           break;
			case SDLK_KP_0:         key = K_KP_INS;        break;
			case SDLK_KP_MULTIPLY:  key = K_KP_STAR;       break;
			case SDLK_KP_PLUS:      key = K_KP_PLUS;       break;
			case SDLK_KP_MINUS:     key = K_KP_MINUS;      break;
			case SDLK_KP_DIVIDE:    key = K_KP_SLASH;      break;

			case SDLK_MODE:         key = K_MODE;          break;
			case SDLK_HELP:         key = K_HELP;          break;
			case SDLK_PRINTSCREEN:  key = K_PRINT;         break;
			case SDLK_SYSREQ:       key = K_SYSREQ;        break;
			case SDLK_MENU:         key = K_MENU;          break;
			case SDLK_APPLICATION:	key = K_MENU;          break;
			case SDLK_POWER:        key = K_POWER;         break;
			case SDLK_UNDO:         key = K_UNDO;          break;
			case SDLK_SCROLLLOCK:   key = K_SCROLLOCK;     break;
			case SDLK_NUMLOCKCLEAR: key = K_KP_NUMLOCK;    break;
			case SDLK_CAPSLOCK:     key = K_CAPSLOCK;      break;

			default:
				if( !( keysym->sym & SDLK_SCANCODE_MASK ) && keysym->scancode <= 95 )
				{
					// Map Unicode characters to 95 world keys using the key's scan code.
					// FIXME: There aren't enough world keys to cover all the scancodes.
					// Maybe create a map of scancode to quake key at start up and on
					// key map change; allocate world key numbers as needed similar
					// to SDL 1.2.
					key = K_WORLD_0 + (int)keysym->scancode;
				}
				break;
		}
	}

	if( in_keyboardDebug->integer )
		IN_PrintKey( keysym, key, down );

	if( IN_IsConsoleKey( key, 0 ) )
	{
		// Console keys can't be bound or generate characters
		key = K_CONSOLE;
	}

	return key;
}

/*
===============
IN_GobbleMotionEvents
===============
*/
static void IN_GobbleMotionEvents( void )
{
	SDL_Event dummy[ 1 ];
	int val = 0;

	// Gobble any mouse motion events
	SDL_PumpEvents( );
	while( ( val = SDL_PeepEvents( dummy, 1, SDL_GETEVENT,
		SDL_MOUSEMOTION, SDL_MOUSEMOTION ) ) > 0 ) { }

	if ( val < 0 )
		Com_Printf( "IN_GobbleMotionEvents failed: %s\n", SDL_GetError( ) );
}

/*
===============
IN_ActivateMouse
===============
*/
static void IN_ActivateMouse( qboolean isFullscreen )
{
	if (!mouseAvailable || !SDL_WasInit( SDL_INIT_VIDEO ) )
		return;

	if( !mouseActive )
	{
		SDL_SetRelativeMouseMode( SDL_TRUE );
		SDL_SetWindowGrab( SDL_window, SDL_TRUE );

		IN_GobbleMotionEvents( );
	}

	// in_nograb makes no sense in fullscreen mode
	if( !isFullscreen )
	{
		if( in_nograb->modified || !mouseActive )
		{
			if( in_nograb->integer ) {
				SDL_SetRelativeMouseMode( SDL_FALSE );
				SDL_SetWindowGrab( SDL_window, SDL_FALSE );
			} else {
				SDL_SetRelativeMouseMode( SDL_TRUE );
				SDL_SetWindowGrab( SDL_window, SDL_TRUE );
			}

			in_nograb->modified = qfalse;
		}
	}

	mouseActive = qtrue;
}

/*
===============
IN_DeactivateMouse
===============
*/
static void IN_DeactivateMouse( qboolean isFullscreen, qboolean showSystemCursor )
{
	if( !SDL_WasInit( SDL_INIT_VIDEO ) )
		return;

#ifdef USE_FLEXIBLE_DISPLAY
	if( isFullscreen )
		SDL_ShowCursor( SDL_FALSE );
	else
		SDL_ShowCursor( showSystemCursor );
#else
	// Always show the cursor when the mouse is disabled,
	// but not when fullscreen
	if( !isFullscreen )
		SDL_ShowCursor( SDL_TRUE );
#endif

	if( !mouseAvailable )
		return;

	if( mouseActive )
	{
		IN_GobbleMotionEvents( );

		SDL_SetWindowGrab( SDL_window, SDL_FALSE );
		SDL_SetRelativeMouseMode( SDL_FALSE );

		// Don't warp the mouse unless the cursor is within the window
		if( SDL_GetWindowFlags( SDL_window ) & SDL_WINDOW_MOUSE_FOCUS ) {
#ifdef USE_FLEXIBLE_DISPLAY
			if ( cl_flexibleDisplay->integer ) {
				SDL_WarpMouseInWindow( SDL_window, mouseLastX, mouseLastY );
			} else
#endif
			{
				SDL_WarpMouseInWindow( SDL_window, cls.glconfig.vidWidth / 2, cls.glconfig.vidHeight / 2 );
			}
		}

		mouseActive = qfalse;
	}
}

#ifdef USE_FLEXIBLE_DISPLAY
/*
===============
IN_UpdateMouseMenuPosition

This is only used by cl_flexibleDisplay.
===============
*/
void IN_UpdateMouseMenuPosition( int xabs, int yabs, int *xrelp, int *yrelp ) {
	float x = xabs;
	float y = yabs;
	float fx, fy;
	int xrel, yrel;

	mouseLastX = xabs;
	mouseLastY = yabs;

	CL_AdjustToUI( &x, &y, NULL, NULL );

	// show system cursor when it's outside the game area
	if ( x < 0 || y < 0 || x >= SCREEN_WIDTH || y >= SCREEN_HEIGHT ) {
		in_showUICursor = qtrue;
	} else {
		in_showUICursor = qfalse;
	}

	if ( x < 0 ) {
		x = 0;
	}
	if ( y < 0 ) {
		y = 0;
	}
	if ( x >= SCREEN_WIDTH ) {
		x = SCREEN_WIDTH-1;
	}
	if ( y >= SCREEN_HEIGHT ) {
		y = SCREEN_HEIGHT-1;
	}

	xrel = floorf( x - mouse640X );
	yrel = floorf( y - mouse640Y );

	// lost fraction
	fx = ( x - mouse640X ) - xrel;
	fy = ( y - mouse640Y ) - yrel;

	mouse640X = x - fx;
	mouse640Y = y - fy;

	*xrelp = xrel;
	*yrelp = yrel;
}

/*
===============
IN_SyncMousePosition

cl_flexibleDisplay tells the UI that it's 640x480. This results in
well defined behavior for cursor clamping and it's possible to use
absolute mouse input for the menu.
===============
*/
void IN_SyncMousePosition( void ) {
	int x, y, xrel, yrel;

	if ( !cl_flexibleDisplay->integer ) {
		return;
	}

	// set UI's menu cursor position to 0,0
	// (this is only reliable when the UI's vidWidth/vidHeight is 4:3 aspect)
	if ( SPUI_IsActive() ) SPUI_MouseEvent( -10000, -10000 );
	else VM_Call( uivm, UI_MOUSE_EVENT, -10000, -10000 );

	mouse640X = 0;
	mouse640Y = 0;

	if ( mouseActive ) {
		// ignore the real mouse position if in relative mode
		x = mouseLastX;
		y = mouseLastY;
	} else {
		SDL_GetMouseState( &x, &y );
		mouseLastX = x;
		mouseLastY = y;
	}

	IN_UpdateMouseMenuPosition( x, y, &xrel, &yrel );
	if ( xrel != 0 || yrel != 0 ) {
		if ( SPUI_IsActive() ) SPUI_MouseEvent( xrel, yrel );
		else VM_Call( uivm, UI_MOUSE_EVENT, xrel, yrel );
	}
}
#endif

// We translate axes movement into keypresses
static int joy_keys[16] = {
	K_LEFTARROW, K_RIGHTARROW,
	K_UPARROW, K_DOWNARROW,
	K_JOY17, K_JOY18,
	K_JOY19, K_JOY20,
	K_JOY21, K_JOY22,
	K_JOY23, K_JOY24,
	K_JOY25, K_JOY26,
	K_JOY27, K_JOY28
};

// translate hat events into keypresses
// the 4 highest buttons are used for the first hat ...
static int hat_keys[16] = {
	K_JOY29, K_JOY30,
	K_JOY31, K_JOY32,
	K_JOY25, K_JOY26,
	K_JOY27, K_JOY28,
	K_JOY21, K_JOY22,
	K_JOY23, K_JOY24,
	K_JOY17, K_JOY18,
	K_JOY19, K_JOY20
};


struct
{
	qboolean buttons[SDL_CONTROLLER_BUTTON_MAX + 1]; // +1 because old max was 16, current SDL_CONTROLLER_BUTTON_MAX is 15
	unsigned int oldaxes;
	int oldaaxes[MAX_JOYSTICK_AXIS];
	unsigned int oldhats;
} stick_state;


/*
===============
IN_Rumble

Fire a short force-feedback pulse on the open game controller.  A harmless
no-op when no pad is open, the pad reports no rumble motors, or in_rumble is
0.  Called from CL_KeyDownEvent on +attack and from IN_Frame on damage.
===============
*/
void IN_Rumble( float low, float high, int ms )
{
	float scale;
	int lo, hi;

	if ( !gamepad || !in_rumble || !in_rumble->integer )
		return;
#if SDL_VERSION_ATLEAST( 2, 0, 18 )
	if ( !SDL_GameControllerHasRumble( gamepad ) )
		return;
#endif
	scale = in_rumbleStrength ? in_rumbleStrength->value : 1.0f;
	if ( scale < 0.0f ) scale = 0.0f;
	if ( scale > 1.0f ) scale = 1.0f;
	if ( low  < 0.0f ) low  = 0.0f;
	if ( low  > 1.0f ) low  = 1.0f;
	if ( high < 0.0f ) high = 0.0f;
	if ( high > 1.0f ) high = 1.0f;
	lo = (int)( 65535.0f * low  * scale );
	hi = (int)( 65535.0f * high * scale );
	if ( lo <= 0 && hi <= 0 )
		return;
#if SDL_VERSION_ATLEAST( 2, 0, 9 )
	SDL_GameControllerRumble( gamepad, (Uint16)lo, (Uint16)hi, (Uint32)ms );
#else
	(void)ms;
#endif
}

/*
===============
IN_InitJoystick
===============
*/
// Release every key/axis the controller was holding. Without this a hot
// unplug (BT pad battery dies, cable out) leaves movement keys latched and
// cl.joystickAxis[] nonzero — the character runs forever. Key_ClearStates
// alone does NOT clear the joystick-axis latch.
static void IN_FlushGamepadState( void )
{
	// axis-direction keys that may be held via the non-analog path
	static const int negMap[SDL_CONTROLLER_AXIS_MAX] = { K_PAD0_LEFTSTICK_LEFT,  K_PAD0_LEFTSTICK_UP,   K_PAD0_RIGHTSTICK_LEFT,  K_PAD0_RIGHTSTICK_UP, 0, 0 };
	static const int posMap[SDL_CONTROLLER_AXIS_MAX] = { K_PAD0_LEFTSTICK_RIGHT, K_PAD0_LEFTSTICK_DOWN, K_PAD0_RIGHTSTICK_RIGHT, K_PAD0_RIGHTSTICK_DOWN, K_PAD0_LEFTTRIGGER, K_PAD0_RIGHTTRIGGER };
	int i;

	for ( i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++ )
	{
		if ( stick_state.buttons[i] )
		{
			int key = gamepadSentKey[i] ? gamepadSentKey[i] : K_PAD0_A + i;
			Com_QueueEvent( in_eventTime, SE_KEY, key, qfalse, 0, NULL );
		}
	}

	for ( i = 0; i < SDL_CONTROLLER_AXIS_MAX; i++ )
	{
		if ( stick_state.oldaaxes[i] > 0 && posMap[i] )
			Com_QueueEvent( in_eventTime, SE_KEY, posMap[i], qfalse, 0, NULL );
		else if ( stick_state.oldaaxes[i] < 0 && negMap[i] )
			Com_QueueEvent( in_eventTime, SE_KEY, negMap[i], qfalse, 0, NULL );
	}

	// zero the analog axis latch (cl.joystickAxis[]) for every engine axis
	for ( i = 0; i < MAX_JOYSTICK_AXIS; i++ )
		Com_QueueEvent( in_eventTime, SE_JOYSTICK_AXIS, i, 0, 0, NULL );
}

static void IN_InitJoystick( void )
{
	int i = 0;
	int total = 0;
	char buf[16384] = "";

	if (gamepad || stick)
		IN_FlushGamepadState();

	if (gamepad)
		SDL_GameControllerClose(gamepad);

	if (stick != NULL)
		SDL_JoystickClose(stick);

	stick = NULL;
	gamepad = NULL;
	memset(&stick_state, '\0', sizeof (stick_state));
	memset(&gamepadSentKey, '\0', sizeof (gamepadSentKey));
	in_lastPadPoll = 0;	// poll immediately after (re)open

	// EF2: SDL must not update every joystick on every event-pump pass. The
	// engine polls explicitly through SDL_GameControllerUpdate/SDL_JoystickUpdate
	// at in_padPollUsec, so the automatic pass is pure lock churn.
	SDL_SetHint( SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0" );

#ifdef __ANDROID__
	/* Don't expose the phone's accelerometer/gyro as joystick 0 — otherwise
	   tilting the device spins the view. A real gamepad becomes joystick 0. */
	SDL_SetHint( SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0" );
	/* Deliver the Android Back button as an SDLK_AC_BACK key event (mapped to
	   ESC) instead of quitting the app. */
	SDL_SetHint( SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1" );
#endif

	// SDL 2.0.4 requires SDL_INIT_JOYSTICK to be initialized separately from
	// SDL_INIT_GAMECONTROLLER for SDL_JoystickOpen() to work correctly,
	// despite https://wiki.libsdl.org/SDL_Init (retrieved 2016-08-16)
	// indicating SDL_INIT_JOYSTICK should be initialized automatically.
	if (!SDL_WasInit(SDL_INIT_JOYSTICK))
	{
		Com_DPrintf("Calling SDL_Init(SDL_INIT_JOYSTICK)...\n");
		if (SDL_Init(SDL_INIT_JOYSTICK) != 0)
		{
			Com_DPrintf("SDL_Init(SDL_INIT_JOYSTICK) failed: %s\n", SDL_GetError());
			return;
		}
		Com_DPrintf("SDL_Init(SDL_INIT_JOYSTICK) passed.\n");
	}

	if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
	{
		Com_DPrintf("Calling SDL_Init(SDL_INIT_GAMECONTROLLER)...\n");
		if (SDL_Init(SDL_INIT_GAMECONTROLLER) != 0)
		{
			Com_DPrintf("SDL_Init(SDL_INIT_GAMECONTROLLER) failed: %s\n", SDL_GetError());
			return;
		}
		Com_DPrintf("SDL_Init(SDL_INIT_GAMECONTROLLER) passed.\n");
	}

	/*
	 * Optional user-supplied SDL controller mapping database, read from the
	 * data root (fs_basepath) so a pad SDL 2.30 does not know yet can be
	 * mapped without rebuilding the port.  SDL's built-in mapping DB is
	 * always consulted as well.  Loaded after SDL_INIT_GAMECONTROLLER.
	 */
#if !defined( __ANDROID__ )
	{
		const char *base = Cvar_VariableString( "fs_basepath" );
		if ( base && *base )
		{
			char dbPath[ MAX_OSPATH ];
			Com_sprintf( dbPath, sizeof( dbPath ), "%s/gamecontrollerdb.txt", base );
			if ( SDL_GameControllerAddMappingsFromFile( dbPath ) > 0 )
				Com_Printf( "Loaded controller mappings from %s\n", dbPath );
		}
	}
#endif

	total = SDL_NumJoysticks();
	Com_DPrintf("%d possible joysticks\n", total);

	// Print list and build cvar to allow ui to select joystick.
	for (i = 0; i < total; i++)
	{
		Q_strcat(buf, sizeof(buf), SDL_JoystickNameForIndex(i));
		Q_strcat(buf, sizeof(buf), "\n");
	}

	Cvar_Get( "in_availableJoysticks", "", CVAR_ROM );

	// Update cvar on in_restart or controller add/remove.
	Cvar_Set( "in_availableJoysticks", buf );

	if( !in_joystick->integer ) {
		Com_DPrintf( "Joystick is not active.\n" );
		SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
		return;
	}

	in_joystickNo = Cvar_Get( "in_joystickNo", "0", CVAR_ARCHIVE );
	if( in_joystickNo->integer < 0 || in_joystickNo->integer >= total )
		Cvar_Set( "in_joystickNo", "0" );

#if defined( __ANDROID__ ) || defined( __linux__ )
	in_joystickUseAnalog = Cvar_Get( "in_joystickUseAnalog", "1", CVAR_ARCHIVE );
#else
	in_joystickUseAnalog = Cvar_Get( "in_joystickUseAnalog", "0", CVAR_ARCHIVE );
#endif

	stick = SDL_JoystickOpen( in_joystickNo->integer );

	if (stick == NULL) {
		Com_DPrintf( "No joystick opened: %s\n", SDL_GetError() );
#ifdef __ANDROID__
		/* no controller -> let touch act as mouse for menu navigation */
		SDL_SetHint( SDL_HINT_TOUCH_MOUSE_EVENTS, "1" );
#endif
		return;
	}

	if (SDL_IsGameController(in_joystickNo->integer))
		gamepad = SDL_GameControllerOpen(in_joystickNo->integer);

#ifdef __ANDROID__
	/* Touch and gamepad coexist: keep synthesizing mouse from touch so menu
	   taps still click with a controller connected. Gameplay is safe — the
	   event loop drops touch-synthesized motion/clicks (SDL_TOUCH_MOUSEID)
	   while no menu is up and IN_TouchFinger handles fingers directly. */
	SDL_SetHint( SDL_HINT_TOUCH_MOUSE_EVENTS, "1" );
	touchControl.controllerConnected = ( gamepad != NULL );
#endif

	Com_DPrintf( "Joystick %d opened\n", in_joystickNo->integer );
	Com_DPrintf( "Name:       %s\n", SDL_JoystickNameForIndex(in_joystickNo->integer) );
	Com_DPrintf( "Axes:       %d\n", SDL_JoystickNumAxes(stick) );
	Com_DPrintf( "Hats:       %d\n", SDL_JoystickNumHats(stick) );
	Com_DPrintf( "Buttons:    %d\n", SDL_JoystickNumButtons(stick) );
	Com_DPrintf( "Balls:      %d\n", SDL_JoystickNumBalls(stick) );
	Com_DPrintf( "Use Analog: %s\n", in_joystickUseAnalog->integer ? "Yes" : "No" );
	Com_DPrintf( "Is gamepad: %s\n", gamepad ? "Yes" : "No" );

	SDL_JoystickEventState(SDL_QUERY);
	SDL_GameControllerEventState(SDL_QUERY);
}

/*
===============
IN_ShutdownJoystick
===============
*/
static void IN_ShutdownJoystick( void )
{
	if ( !SDL_WasInit( SDL_INIT_GAMECONTROLLER ) )
		return;

	if ( !SDL_WasInit( SDL_INIT_JOYSTICK ) )
		return;

#if SDL_VERSION_ATLEAST( 2, 0, 9 )
	if ( gamepad )
		SDL_GameControllerRumble( gamepad, 0, 0, 0 );   /* never leave a motor buzzing */
#endif

	if (gamepad || stick)
		IN_FlushGamepadState();

	if (gamepad)
	{
		SDL_GameControllerClose(gamepad);
		gamepad = NULL;
	}

	if (stick)
	{
		SDL_JoystickClose(stick);
		stick = NULL;
	}

	SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
	SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
}


static qboolean KeyToAxisAndSign(int keynum, int *outAxis, int *outSign)
{
	char *bind;

	if (!keynum)
		return qfalse;

	bind = Key_GetBinding(keynum);

	if (!bind || *bind != '+')
		return qfalse;

	*outSign = 0;

	if (Q_stricmp(bind, "+forward") == 0)
	{
		*outAxis = j_forward_axis->integer;
		*outSign = j_forward->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+back") == 0)
	{
		*outAxis = j_forward_axis->integer;
		*outSign = j_forward->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+moveleft") == 0)
	{
		*outAxis = j_side_axis->integer;
		*outSign = j_side->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+moveright") == 0)
	{
		*outAxis = j_side_axis->integer;
		*outSign = j_side->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+lookup") == 0)
	{
		*outAxis = j_pitch_axis->integer;
		*outSign = j_pitch->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+lookdown") == 0)
	{
		*outAxis = j_pitch_axis->integer;
		*outSign = j_pitch->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+left") == 0)
	{
		*outAxis = j_yaw_axis->integer;
		*outSign = j_yaw->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+right") == 0)
	{
		*outAxis = j_yaw_axis->integer;
		*outSign = j_yaw->value > 0.0f ? -1 : 1;
	}
	else if (Q_stricmp(bind, "+moveup") == 0)
	{
		*outAxis = j_up_axis->integer;
		*outSign = j_up->value > 0.0f ? 1 : -1;
	}
	else if (Q_stricmp(bind, "+movedown") == 0)
	{
		*outAxis = j_up_axis->integer;
		*outSign = j_up->value > 0.0f ? -1 : 1;
	}

	return *outSign != 0;
}

/*
===============
IN_GamepadMove
===============
*/
// The EF ui.qvm (2000 GDK) predates the K_PAD0_* keycodes, so raw pad keys do
// nothing in menus. While a menu is up, translate the common buttons to the
// menu keys the ui understands. The key actually sent on press is remembered
// per button (gamepadSentKey, declared with the other input statics) and
// re-sent on release, so a menu opening/closing mid-press can never leave a
// key stuck down.
static int IN_GamepadMenuKey( int button, int defaultKey )
{
	if ( !( Key_GetCatcher( ) & KEYCATCH_UI ) )
		return defaultKey;

	// the controls menu is capturing a key to bind — deliver the raw pad key
	// so every gamepad button is rebindable (ui sets ui_bindGrab around it)
	if ( Cvar_VariableIntegerValue( "ui_bindGrab" ) )
		return defaultKey;

	switch ( button )
	{
		case SDL_CONTROLLER_BUTTON_A:          return K_ENTER;
		case SDL_CONTROLLER_BUTTON_B:          return K_ESCAPE;
		case SDL_CONTROLLER_BUTTON_START:      return K_ENTER;
		case SDL_CONTROLLER_BUTTON_BACK:       return K_ESCAPE;
		case SDL_CONTROLLER_BUTTON_DPAD_UP:    return K_UPARROW;
		case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  return K_DOWNARROW;
		case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  return K_LEFTARROW;
		case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return K_RIGHTARROW;
	}
	return defaultKey;
}

static void IN_GamepadMove( void )
{
	int i;
	int translatedAxes[MAX_JOYSTICK_AXIS];
	qboolean translatedAxesSet[MAX_JOYSTICK_AXIS];

	SDL_GameControllerUpdate();

	// check buttons
	for (i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++)
	{
		qboolean pressed = SDL_GameControllerGetButton(gamepad, SDL_CONTROLLER_BUTTON_A + i);
		if (pressed != stick_state.buttons[i])
		{
			int key;
#if SDL_VERSION_ATLEAST( 2, 0, 14 )
			if ( i >= SDL_CONTROLLER_BUTTON_MISC1 ) {
				key = K_PAD0_MISC1 + i - SDL_CONTROLLER_BUTTON_MISC1;
			} else
#endif
			{
				key = K_PAD0_A + i;
			}

			if ( pressed ) {
				key = IN_GamepadMenuKey( SDL_CONTROLLER_BUTTON_A + i, key );
				gamepadSentKey[i] = key;
			} else if ( gamepadSentKey[i] ) {
				key = gamepadSentKey[i];   // release exactly what was pressed
				gamepadSentKey[i] = 0;
			}

			// CROUCH toggle on the gamepad B button (cl_crouchToggle, default on) -- same sticky state
			// as the touch CROUCH button. A PRESS flips the crouch; the release is suppressed so
			// +movedown stays held until the next press. key is still K_PAD0_B only during gameplay
			// (IN_GamepadMenuKey remaps B in menus), so this never hijacks the menu Back button.
			// IN_TouchReset releases the toggle on transition/disconnect/menu (never stuck crouched).
			if ( key == K_PAD0_B && cl_crouchToggle && cl_crouchToggle->integer ) {
				if ( pressed ) {
					tc_crouchToggled = !tc_crouchToggled;
					Com_QueueEvent( in_eventTime, SE_KEY, K_PAD0_B, tc_crouchToggled ? qtrue : qfalse, 0, NULL );
				}
				stick_state.buttons[i] = pressed;
				continue;
			}

			Com_QueueEvent(in_eventTime, SE_KEY, key, pressed, 0, NULL);
			stick_state.buttons[i] = pressed;
		}
	}

	// must defer translated axes until all real axes are processed
	// must be done this way to prevent a later mapped axis from zeroing out a previous one
	if (in_joystickUseAnalog->integer)
	{
		for (i = 0; i < MAX_JOYSTICK_AXIS; i++)
		{
			translatedAxes[i] = 0;
			translatedAxesSet[i] = qfalse;
		}
	}

	// check axes
	for (i = 0; i < SDL_CONTROLLER_AXIS_MAX; i++)
	{
		int axis = SDL_GameControllerGetAxis(gamepad, SDL_CONTROLLER_AXIS_LEFTX + i);
		int oldAxis = stick_state.oldaaxes[i];

		// Smoothly ramp from dead zone to maximum value
		float f = ((float)abs(axis) / 32767.0f - in_joystickThreshold->value) / (1.0f - in_joystickThreshold->value);

		if (f < 0.0f)
			f = 0.0f;

		axis = (int)(32767 * ((axis < 0) ? -f : f));

		if (axis != oldAxis)
		{
			const int negMap[SDL_CONTROLLER_AXIS_MAX] = { K_PAD0_LEFTSTICK_LEFT,  K_PAD0_LEFTSTICK_UP,   K_PAD0_RIGHTSTICK_LEFT,  K_PAD0_RIGHTSTICK_UP, 0, 0 };
			const int posMap[SDL_CONTROLLER_AXIS_MAX] = { K_PAD0_LEFTSTICK_RIGHT, K_PAD0_LEFTSTICK_DOWN, K_PAD0_RIGHTSTICK_RIGHT, K_PAD0_RIGHTSTICK_DOWN, K_PAD0_LEFTTRIGGER, K_PAD0_RIGHTTRIGGER };

			qboolean posAnalog = qfalse, negAnalog = qfalse;
			int negKey = negMap[i];
			int posKey = posMap[i];

			if (in_joystickUseAnalog->integer)
			{
				int posAxis = 0, posSign = 0, negAxis = 0, negSign = 0;

				// get axes and axes signs for keys if available
				posAnalog = KeyToAxisAndSign(posKey, &posAxis, &posSign);
				negAnalog = KeyToAxisAndSign(negKey, &negAxis, &negSign);

				// positive to negative/neutral -> keyup if axis hasn't yet been set
				if (posAnalog && !translatedAxesSet[posAxis] && oldAxis > 0 && axis <= 0)
				{
					translatedAxes[posAxis] = 0;
					translatedAxesSet[posAxis] = qtrue;
				}

				// negative to positive/neutral -> keyup if axis hasn't yet been set
				if (negAnalog && !translatedAxesSet[negAxis] && oldAxis < 0 && axis >= 0)
				{
					translatedAxes[negAxis] = 0;
					translatedAxesSet[negAxis] = qtrue;
				}

				// negative/neutral to positive -> keydown
				if (posAnalog && axis > 0)
				{
					translatedAxes[posAxis] = axis * posSign;
					translatedAxesSet[posAxis] = qtrue;
				}

				// positive/neutral to negative -> keydown
				if (negAnalog && axis < 0)
				{
					translatedAxes[negAxis] = -axis * negSign;
					translatedAxesSet[negAxis] = qtrue;
				}
			}

			// keyups first so they get overridden by keydowns later

			// positive to negative/neutral -> keyup
			if (!posAnalog && posKey && oldAxis > 0 && axis <= 0)
				Com_QueueEvent(in_eventTime, SE_KEY, posKey, qfalse, 0, NULL);

			// negative to positive/neutral -> keyup
			if (!negAnalog && negKey && oldAxis < 0 && axis >= 0)
				Com_QueueEvent(in_eventTime, SE_KEY, negKey, qfalse, 0, NULL);

			// negative/neutral to positive -> keydown
			if (!posAnalog && posKey && oldAxis <= 0 && axis > 0)
				Com_QueueEvent(in_eventTime, SE_KEY, posKey, qtrue, 0, NULL);

			// positive/neutral to negative -> keydown
			if (!negAnalog && negKey && oldAxis >= 0 && axis < 0)
				Com_QueueEvent(in_eventTime, SE_KEY, negKey, qtrue, 0, NULL);

			stick_state.oldaaxes[i] = axis;
		}
	}

	// set translated axes
	if (in_joystickUseAnalog->integer)
	{
		for (i = 0; i < MAX_JOYSTICK_AXIS; i++)
		{
			if (translatedAxesSet[i])
				Com_QueueEvent(in_eventTime, SE_JOYSTICK_AXIS, i, translatedAxes[i], 0, NULL);
		}
	}
}


/*
===============
IN_JoyMove
===============
*/
static void IN_JoyMove( void )
{
	unsigned int axes = 0;
	unsigned int hats = 0;
	int total = 0;
	int i = 0;

	// EF2's pad-poll throttle: SDL's controller accessors take the joystick
	// lock (and on Android walk the input device list) on every call, and the
	// engine calls this once per pass. 1 kHz is above the pad's own report rate,
	// so sampling less often loses nothing and removes that per-pass lock
	// churn. 0 = the old once-per-pass behaviour (A/B).
	if ( in_padPollUsec && in_padPollUsec->integer > 0 ) {
		int now = Sys_Milliseconds();
		int interval_ms = ( in_padPollUsec->integer + 999 ) / 1000;	// ceil, so 1..999us is still 1ms

		if ( (unsigned int)( now - in_lastPadPoll ) < (unsigned int)interval_ms )
			return;
		in_lastPadPoll = now;
	}

	if (gamepad)
	{
		IN_GamepadMove();
		return;
	}

	if (!stick)
		return;

	SDL_JoystickUpdate();

	// update the ball state.
	total = SDL_JoystickNumBalls(stick);
	if (total > 0)
	{
		int balldx = 0;
		int balldy = 0;
		for (i = 0; i < total; i++)
		{
			int dx = 0;
			int dy = 0;
			SDL_JoystickGetBall(stick, i, &dx, &dy);
			balldx += dx;
			balldy += dy;
		}
		if (balldx || balldy)
		{
			// !!! FIXME: is this good for stick balls, or just mice?
			// Scale like the mouse input...
			if (abs(balldx) > 1)
				balldx *= 2;
			if (abs(balldy) > 1)
				balldy *= 2;
			Com_QueueEvent( in_eventTime, SE_MOUSE, balldx, balldy, 0, NULL );
		}
	}

	// now query the stick buttons...
	total = SDL_JoystickNumButtons(stick);
	if (total > 0)
	{
		if (total > ARRAY_LEN(stick_state.buttons))
			total = ARRAY_LEN(stick_state.buttons);
		for (i = 0; i < total; i++)
		{
			qboolean pressed = (SDL_JoystickGetButton(stick, i) != 0);
			if (pressed != stick_state.buttons[i])
			{
				Com_QueueEvent( in_eventTime, SE_KEY, K_JOY1 + i, pressed, 0, NULL );
				stick_state.buttons[i] = pressed;
			}
		}
	}

	// look at the hats...
	total = SDL_JoystickNumHats(stick);
	if (total > 0)
	{
		if (total > 4) total = 4;
		for (i = 0; i < total; i++)
		{
			((Uint8 *)&hats)[i] = SDL_JoystickGetHat(stick, i);
		}
	}

	// update hat state
	if (hats != stick_state.oldhats)
	{
		for( i = 0; i < 4; i++ ) {
			if( ((Uint8 *)&hats)[i] != ((Uint8 *)&stick_state.oldhats)[i] ) {
				// release event
				switch( ((Uint8 *)&stick_state.oldhats)[i] ) {
					case SDL_HAT_UP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qfalse, 0, NULL );
						break;
					case SDL_HAT_RIGHT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qfalse, 0, NULL );
						break;
					case SDL_HAT_DOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qfalse, 0, NULL );
						break;
					case SDL_HAT_LEFT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qfalse, 0, NULL );
						break;
					case SDL_HAT_RIGHTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qfalse, 0, NULL );
						break;
					case SDL_HAT_RIGHTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qfalse, 0, NULL );
						break;
					case SDL_HAT_LEFTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qfalse, 0, NULL );
						break;
					case SDL_HAT_LEFTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qfalse, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qfalse, 0, NULL );
						break;
					default:
						break;
				}
				// press event
				switch( ((Uint8 *)&hats)[i] ) {
					case SDL_HAT_UP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qtrue, 0, NULL );
						break;
					case SDL_HAT_RIGHT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qtrue, 0, NULL );
						break;
					case SDL_HAT_DOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qtrue, 0, NULL );
						break;
					case SDL_HAT_LEFT:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qtrue, 0, NULL );
						break;
					case SDL_HAT_RIGHTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qtrue, 0, NULL );
						break;
					case SDL_HAT_RIGHTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 1], qtrue, 0, NULL );
						break;
					case SDL_HAT_LEFTUP:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 0], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qtrue, 0, NULL );
						break;
					case SDL_HAT_LEFTDOWN:
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 2], qtrue, 0, NULL );
						Com_QueueEvent( in_eventTime, SE_KEY, hat_keys[4*i + 3], qtrue, 0, NULL );
						break;
					default:
						break;
				}
			}
		}
	}

	// save hat state
	stick_state.oldhats = hats;

	// finally, look at the axes...
	total = SDL_JoystickNumAxes(stick);
	if (total > 0)
	{
		if (in_joystickUseAnalog->integer)
		{
			if (total > MAX_JOYSTICK_AXIS) total = MAX_JOYSTICK_AXIS;
			for (i = 0; i < total; i++)
			{
				Sint16 axis = SDL_JoystickGetAxis(stick, i);
				float f = ( (float) abs(axis) ) / 32767.0f;
				
				if( f < in_joystickThreshold->value ) axis = 0;

				if ( axis != stick_state.oldaaxes[i] )
				{
					Com_QueueEvent( in_eventTime, SE_JOYSTICK_AXIS, i, axis, 0, NULL );
					stick_state.oldaaxes[i] = axis;
				}
			}
		}
		else
		{
			if (total > 16) total = 16;
			for (i = 0; i < total; i++)
			{
				Sint16 axis = SDL_JoystickGetAxis(stick, i);
				float f = ( (float) axis ) / 32767.0f;
				if( f < -in_joystickThreshold->value ) {
					axes |= ( 1 << ( i * 2 ) );
				} else if( f > in_joystickThreshold->value ) {
					axes |= ( 1 << ( ( i * 2 ) + 1 ) );
				}
			}
		}
	}

	/* Time to update axes state based on old vs. new. */
	if (axes != stick_state.oldaxes)
	{
		for( i = 0; i < 16; i++ ) {
			if( ( axes & ( 1 << i ) ) && !( stick_state.oldaxes & ( 1 << i ) ) ) {
				Com_QueueEvent( in_eventTime, SE_KEY, joy_keys[i], qtrue, 0, NULL );
			}

			if( !( axes & ( 1 << i ) ) && ( stick_state.oldaxes & ( 1 << i ) ) ) {
				Com_QueueEvent( in_eventTime, SE_KEY, joy_keys[i], qfalse, 0, NULL );
			}
		}
	}

	/* Save for future generations. */
	stick_state.oldaxes = axes;
}

#ifdef __ANDROID__
/*
===============================================================================
On-screen touch controls (active only when no game controller is connected and
a game is in progress). Left side = virtual movement stick, right side = look +
tap-to-fire, bottom-right corner = jump. Movement reuses the gamepad
PAD0_LEFTSTICK binds; jump reuses PAD0_A; fire uses MOUSE1 (+attack).
===============================================================================
*/
touchControlState_t touchControl;

static SDL_FingerID tc_moveId = (SDL_FingerID)-1;
static SDL_FingerID tc_lookId = (SDL_FingerID)-1;
static SDL_FingerID tc_actionFinger[TC_NUM_ACTION];   // finger holding each action button
static float        tc_actionLastX[TC_NUM_ACTION], tc_actionLastY[TC_NUM_ACTION]; // for drag-to-aim
static float        tc_moveOx, tc_moveOy;
static int          tc_moveState;
static float        tc_lookLx, tc_lookLy;
static cvar_t       *cl_touchLook;

// Look/aim finger down -> pitch, not forwardmove.
static void IN_TouchUpdateLookGate( void )
{
	int i;

	if ( tc_lookId != (SDL_FingerID)-1 ) {
		IN_SetTouchLook( qtrue );
		return;
	}
	for ( i = 0; i < TC_NUM_ACTION; i++ ) {
		if ( tc_actionFinger[i] != (SDL_FingerID)-1 && tcActionButtons[i].aim ) {
			IN_SetTouchLook( qtrue );
			return;
		}
	}
	IN_SetTouchLook( qfalse );
}

static float IN_TouchAspect( void )
{
	// device (physical) aspect — touch input is normalized to the physical screen,
	// so hit-testing must use the device aspect, not the render resolution.
	if ( touchControl.deviceW > 0 && touchControl.deviceH > 0 )
		return touchControl.deviceW / touchControl.deviceH;
	return ( cls.glconfig.vidHeight > 0 )
		? (float)cls.glconfig.vidWidth / (float)cls.glconfig.vidHeight : 2.0f;
}

// round on-screen hit test (y scaled by aspect so the button is circular)
static qboolean IN_TouchInButton( float x, float y, float cx, float cy, float r )
{
	float dx = x - cx;
	float dy = ( y - cy ) / IN_TouchAspect( );
	return ( dx * dx + dy * dy ) <= ( r * r );
}

// rectangular (pill) hit test, normalized half-extents
static qboolean IN_TouchInRect( float x, float y, float cx, float cy, float hw, float hh )
{
	return ( x > cx - hw && x < cx + hw && y > cy - hh && y < cy + hh );
}

static qboolean IN_TouchNavHit( const tcNavButton_t *b, float x, float y )
{
	if ( b->shape == TC_SHAPE_PILL )
		return IN_TouchInRect( x, y, b->cx, b->cy, b->hw, b->hh );
	return IN_TouchInButton( x, y, b->cx, b->cy, b->hw );
}

static qboolean IN_TouchControlsActive( void )
{
	// NOTE: a connected gamepad no longer disables the touch controls — both
	// input methods work at the same time (user request).
	// Gate must stay IDENTICAL to the draw gate in SCR_DrawScreenField so the
	// overlay can never be active-but-invisible (or drawn-but-dead): only the
	// console and full menus suppress it; transient cgame catcher bits do not.
	if ( Key_GetCatcher( ) & ( KEYCATCH_CONSOLE | KEYCATCH_UI ) ) return qfalse;
	if ( clc.state != CA_ACTIVE ) return qfalse;  // not in a live game
	// EF1 SP: an in-game cinematic overlay stays CA_ACTIVE but covers the HUD — suppress the
	// touch controls under it (a tap skips the FMV instead, see IN_TouchFinger below). This
	// gate must stay IDENTICAL to the draw gate in SCR_DrawScreenField (cl_scrn.c).
	if ( CL_InGameCinematicActive( ) ) return qfalse;
	// EF1 SP: hide the touch overlay during a scripted CGCam cutscene (the camera owns the view and the
	// player is frozen, so the controls would do nothing). The cgame publishes `cg_cameraActive`
	// (in_camera || dialog-cam latch) from cg_view.cpp. Keep IDENTICAL to the draw gate in cl_scrn.c.
	if ( Cvar_VariableIntegerValue( "cg_cameraActive" ) ) return qfalse;
	return qtrue;
}

static void IN_TouchSetMove( int newState )
{
	static const int keys[4] = { K_PAD0_LEFTSTICK_UP, K_PAD0_LEFTSTICK_DOWN,
	                             K_PAD0_LEFTSTICK_LEFT, K_PAD0_LEFTSTICK_RIGHT };
	int i;
	for ( i = 0; i < 4; i++ )
	{
		int bit = 1 << i;
		if ( ( newState & bit ) && !( tc_moveState & bit ) )
			Com_QueueEvent( in_eventTime, SE_KEY, keys[i], qtrue, 0, NULL );
		else if ( !( newState & bit ) && ( tc_moveState & bit ) )
			Com_QueueEvent( in_eventTime, SE_KEY, keys[i], qfalse, 0, NULL );
	}
	tc_moveState = newState;
}

static void IN_TouchReset( void )
{
	int i;
	if ( tc_moveState )
		IN_TouchSetMove( 0 );
	for ( i = 0; i < TC_NUM_ACTION; i++ ) {
		if ( tc_actionFinger[i] != (SDL_FingerID)-1 ) {
			if ( !tcActionButtons[i].tap )
				Com_QueueEvent( in_eventTime, SE_KEY, tcActionButtons[i].key, qfalse, 0, NULL );
			tc_actionFinger[i] = (SDL_FingerID)-1;
		}
	}
	touchControl.actionFingerHeld = qfalse;   // no fingers held after a reset (auto-hide can proceed)
	// Crouch-toggle holds K_PAD0_B "down" with no tracked finger, so the loop above can't release it.
	// Release it here so a transition / disconnect / menu / cinematic never leaves the player stuck crouched.
	if ( tc_crouchToggled ) {
		Com_QueueEvent( in_eventTime, SE_KEY, K_PAD0_B, qfalse, 0, NULL );
		tc_crouchToggled = qfalse;
	}
	tc_moveId = tc_lookId = (SDL_FingerID)-1;
	touchControl.moveActive = qfalse;
	touchControl.actionPressed = 0;
	IN_SetTouchLook( qfalse );   // reset cleared the fingers
}

// Release ONLY the sticky crouch-toggle (without disturbing live touch fingers). Called from the SP
// load/transition activation (SP_DropHM_Activate) so a level entered while crouch-toggled doesn't invert the
// first CROUCH tap on the new map. tc_crouchToggled is a libmain static the engine's key-clear never touches.
void IN_ClearCrouchToggle( void )
{
	if ( tc_crouchToggled ) {
		Com_QueueEvent( in_eventTime, SE_KEY, K_PAD0_B, qfalse, 0, NULL );
		tc_crouchToggled = qfalse;
	}
}

static SDL_FingerID tc_navId  = (SDL_FingerID)-1;
static int          tc_navIdx = -1;

static qboolean IN_TouchMenuActive( void )
{
	// gamepad no longer disables touch menu nav (touch + gamepad coexist)
	return ( Key_GetCatcher( ) & KEYCATCH_UI ) != 0;    // a menu is open
}

// In-menu: D-pad + Select + Back buttons send key events (nav-buttons only).
// DISABLED (user request 2026-06-06): the on-screen menu nav buttons are
// removed — menus are driven by direct tap (touch-as-mouse) and/or gamepad.
// Kept compiled (dead branch below) for possible revival.
static void IN_TouchMenuFinger( SDL_TouchFingerEvent *f, int phase )
{
	// defensively release any held nav key, then ignore menu-phase touches
	if ( tc_navId != (SDL_FingerID)-1 && tc_navIdx >= 0 )
		Com_QueueEvent( in_eventTime, SE_KEY, tcNavButtons[tc_navIdx].key, qfalse, 0, NULL );
	tc_navId = (SDL_FingerID)-1; tc_navIdx = -1;
	touchControl.menuNavPressed = -1;
	return;

	if ( !IN_TouchMenuActive( ) )
	{
		if ( tc_navId != (SDL_FingerID)-1 && tc_navIdx >= 0 )
			Com_QueueEvent( in_eventTime, SE_KEY, tcNavButtons[tc_navIdx].key, qfalse, 0, NULL );
		tc_navId = (SDL_FingerID)-1; tc_navIdx = -1;
		touchControl.menuNavPressed = -1;
		return;
	}

	if ( phase == 0 && tc_navId == (SDL_FingerID)-1 )
	{
		int i;
		for ( i = 0; i < TC_NUM_NAV; i++ )
		{
			if ( IN_TouchNavHit( &tcNavButtons[i], f->x, f->y ) )
			{
				tc_navId = f->fingerId;
				tc_navIdx = i;
				touchControl.menuNavPressed = i;
				Com_QueueEvent( in_eventTime, SE_KEY, tcNavButtons[i].key, qtrue, 0, NULL );
				break;
			}
		}
	}
	else if ( phase == 2 && f->fingerId == tc_navId && tc_navIdx >= 0 )
	{
		Com_QueueEvent( in_eventTime, SE_KEY, tcNavButtons[tc_navIdx].key, qfalse, 0, NULL );
		tc_navId = (SDL_FingerID)-1; tc_navIdx = -1;
		touchControl.menuNavPressed = -1;
	}
}

// phase: 0 = down, 1 = motion, 2 = up
static void IN_TouchFinger( SDL_TouchFingerEvent *f, int phase )
{
	touchControl.lastTouchMs = Sys_Milliseconds();   // for the 3s touch-UI auto-hide

	// EF1 SP: tap anywhere to skip a cinematic movie. Two kinds: the fullscreen path
	// (eflogo.bik every boot + the New-Game intro) runs as CA_CINEMATIC; mission cutscenes
	// (inGameCinematic) run as a CA_ACTIVE overlay (CL_InGameCinematicActive). On touch there's
	// no keyboard/controller, so inject the same K_MOUSE1 a desktop click would: CL_KeyDownEvent
	// then skips it — the fullscreen path via its CA_CINEMATIC handler, the overlay via the
	// 1.2s-guarded CL_SkipInGameCinematic (which resumes the mission, never disconnects).
	if ( clc.state == CA_CINEMATIC || CL_InGameCinematicActive( ) ) {
		if ( phase == 0 ) {
			Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qtrue,  0, NULL );
			Com_QueueEvent( in_eventTime, SE_KEY, K_MOUSE1, qfalse, 0, NULL );
		}
		return;
	}

	if ( !IN_TouchControlsActive( ) )
	{
		IN_TouchReset( );
		IN_TouchMenuFinger( f, phase );   // route to menu-nav buttons if a menu is open
		return;
	}

	if ( phase == 0 )
	{
		int bi;
		for ( bi = 0; bi < TC_NUM_ACTION; bi++ )
		{
			const tcActionButton_t *ab = &tcActionButtons[bi];
			if ( tc_actionFinger[bi] == (SDL_FingerID)-1
			     && IN_TouchInRect( f->x, f->y, ab->cx, ab->cy, ab->hw, ab->hh ) )
			{
				// CROUCH toggle (cl_crouchToggle, default on): a tap FLIPS the crouch state.
				// +movedown is a hold command, so we keep the key "down" (queue down once) and it
				// stays active until the next tap queues it up -> tap to crouch, tap again to stand.
				// The finger is NOT tracked, so finger-up is a no-op and the toggle persists.
				// IN_TouchReset releases it on transition/disconnect/menu so you never stay stuck crouched.
				if ( ab->key == K_PAD0_B && cl_crouchToggle && cl_crouchToggle->integer )
				{
					tc_crouchToggled = !tc_crouchToggled;
					Com_QueueEvent( in_eventTime, SE_KEY, ab->key, tc_crouchToggled ? qtrue : qfalse, 0, NULL );
					if ( tc_crouchToggled ) touchControl.actionPressed |=  ( 1 << bi );
					else                    touchControl.actionPressed &= ~( 1 << bi );
					return;
				}
				tc_actionFinger[bi] = f->fingerId;
				tc_actionLastX[bi] = f->x; tc_actionLastY[bi] = f->y;
				touchControl.actionPressed |= ( 1 << bi );
				touchControl.actionFingerHeld = qtrue;   // a REAL finger holds this button (drives auto-hide)
				Com_QueueEvent( in_eventTime, SE_KEY, ab->key, qtrue, 0, NULL );
				if ( ab->tap )   // momentary (weapon switch): release immediately
					Com_QueueEvent( in_eventTime, SE_KEY, ab->key, qfalse, 0, NULL );
				IN_TouchUpdateLookGate();
				return;
			}
		}

		if ( f->x < 0.5f && tc_moveId == (SDL_FingerID)-1 )
		{
			tc_moveId = f->fingerId;
			tc_moveOx = f->x; tc_moveOy = f->y;
			touchControl.moveActive = qtrue;
			touchControl.padCx = f->x; touchControl.padCy = f->y;
			touchControl.thumbX = f->x; touchControl.thumbY = f->y;
			IN_TouchSetMove( 0 );
		}
		else if ( tc_lookId == (SDL_FingerID)-1 )
		{
			tc_lookId = f->fingerId;
			tc_lookLx = f->x; tc_lookLy = f->y;
		}
		IN_TouchUpdateLookGate();
	}
	else if ( phase == 1 )
	{
		int bi;
		// drag-to-aim: moving a finger that's holding FIRE/ALT also looks
		for ( bi = 0; bi < TC_NUM_ACTION; bi++ )
		{
			if ( f->fingerId == tc_actionFinger[bi] && tcActionButtons[bi].aim )
			{
				float scale = ( cl_touchLook ? cl_touchLook->value : 1.0f );
				int mx = (int)( ( f->x - tc_actionLastX[bi] ) * cls.glconfig.vidWidth  * scale );
				int my = (int)( ( f->y - tc_actionLastY[bi] ) * cls.glconfig.vidHeight * scale );
				tc_actionLastX[bi] = f->x; tc_actionLastY[bi] = f->y;
				if ( mx || my )
					Com_QueueEvent( in_eventTime, SE_MOUSE, mx, my, 0, NULL );
				return;
			}
		}

		if ( f->fingerId == tc_moveId )
		{
			float a  = IN_TouchAspect( );
			float dx = f->x - tc_moveOx;
			float dy = ( f->y - tc_moveOy ) / a;          // aspect-corrected
			float dz = 0.035f;
			float len = sqrtf( dx * dx + dy * dy );
			int st = 0;
			if ( dy < -dz ) st |= 1;  // up    -> forward
			if ( dy >  dz ) st |= 2;  // down  -> back
			if ( dx < -dz ) st |= 4;  // left  -> strafe left
			if ( dx >  dz ) st |= 8;  // right -> strafe right
			IN_TouchSetMove( st );
			// clamp thumb to the pad radius for the on-screen drawing
			if ( len > TC_PAD_R && len > 0 )
			{
				dx *= TC_PAD_R / len;
				dy *= TC_PAD_R / len;
			}
			touchControl.thumbX = tc_moveOx + dx;
			touchControl.thumbY = tc_moveOy + dy * a;
		}
		else if ( f->fingerId == tc_lookId )
		{
			float scale = ( cl_touchLook ? cl_touchLook->value : 1.0f );
			int mx = (int)( ( f->x - tc_lookLx ) * cls.glconfig.vidWidth  * scale );
			int my = (int)( ( f->y - tc_lookLy ) * cls.glconfig.vidHeight * scale );
			tc_lookLx = f->x; tc_lookLy = f->y;
			if ( mx || my )
				Com_QueueEvent( in_eventTime, SE_MOUSE, mx, my, 0, NULL );
		}
	}
	else
	{
		int bi;
		for ( bi = 0; bi < TC_NUM_ACTION; bi++ )
		{
			if ( f->fingerId == tc_actionFinger[bi] )
			{
				if ( !tcActionButtons[bi].tap )
					Com_QueueEvent( in_eventTime, SE_KEY, tcActionButtons[bi].key, qfalse, 0, NULL );
				tc_actionFinger[bi] = (SDL_FingerID)-1;
				touchControl.actionPressed &= ~( 1 << bi );
				// recompute "held by a real finger" — another action finger may still be down. (Does NOT
				// count the sticky crouch-toggle, which never set a tc_actionFinger.) Drives auto-hide.
				{ int k; touchControl.actionFingerHeld = qfalse;
				  for ( k = 0; k < TC_NUM_ACTION; k++ )
				    if ( tc_actionFinger[k] != (SDL_FingerID)-1 ) { touchControl.actionFingerHeld = qtrue; break; } }
				IN_TouchUpdateLookGate();
				return;
			}
		}
		if ( f->fingerId == tc_moveId )
		{
			IN_TouchSetMove( 0 );
			tc_moveId = (SDL_FingerID)-1;
			touchControl.moveActive = qfalse;
		}
		else if ( f->fingerId == tc_lookId )
		{
			tc_lookId = (SDL_FingerID)-1;
			IN_TouchUpdateLookGate();
		}
	}
}
#endif

/*
===============
IN_ProcessEvents
===============
*/
static void IN_ProcessEvents( void )
{
	SDL_Event e;
	keyNum_t key = 0;
	static keyNum_t lastKeyDown = 0;

	if( !SDL_WasInit( SDL_INIT_VIDEO ) )
			return;

	while( SDL_PollEvent( &e ) )
	{
		switch( e.type )
		{
			case SDL_KEYDOWN:
				if ( e.key.repeat && Key_GetCatcher( ) == 0 )
					break;

				if( ( key = IN_TranslateSDLToQ3Key( &e.key.keysym, qtrue ) ) )
					Com_QueueEvent( in_eventTime, SE_KEY, key, qtrue, 0, NULL );

				if( key == K_BACKSPACE )
					Com_QueueEvent( in_eventTime, SE_CHAR, CTRL('h'), 0, 0, NULL );
				else if( keys[K_CTRL].down && key >= 'a' && key <= 'z' )
					Com_QueueEvent( in_eventTime, SE_CHAR, CTRL(key), 0, 0, NULL );

				lastKeyDown = key;
				break;

			case SDL_KEYUP:
				if( ( key = IN_TranslateSDLToQ3Key( &e.key.keysym, qfalse ) ) )
					Com_QueueEvent( in_eventTime, SE_KEY, key, qfalse, 0, NULL );

				lastKeyDown = 0;
				break;

			case SDL_TEXTINPUT:
				if( lastKeyDown != K_CONSOLE )
				{
					char *c = e.text.text;

					// Quick and dirty UTF-8 to UTF-32 conversion
					while( *c )
					{
						int utf32 = 0;
						char utf8[5];

						Q_strncpyz( utf8, c, sizeof( utf8 ) );

						if( ( *c & 0x80 ) == 0 )
						{
							utf32 = *c++;
							utf8[1] = '\0';
						}
						else if( ( *c & 0xE0 ) == 0xC0 ) // 110x xxxx
						{
							utf32 |= ( *c++ & 0x1F ) << 6;
							utf32 |= ( *c++ & 0x3F );
							utf8[2] = '\0';
						}
						else if( ( *c & 0xF0 ) == 0xE0 ) // 1110 xxxx
						{
							utf32 |= ( *c++ & 0x0F ) << 12;
							utf32 |= ( *c++ & 0x3F ) << 6;
							utf32 |= ( *c++ & 0x3F );
							utf8[3] = '\0';
						}
						else if( ( *c & 0xF8 ) == 0xF0 ) // 1111 0xxx
						{
							utf32 |= ( *c++ & 0x07 ) << 18;
							utf32 |= ( *c++ & 0x3F ) << 12;
							utf32 |= ( *c++ & 0x3F ) << 6;
							utf32 |= ( *c++ & 0x3F );
							utf8[4] = '\0';
						}
						else
						{
							Com_DPrintf( "Unrecognised UTF-8 lead byte: 0x%x\n", (unsigned int)*c );
							c++;
						}

						if( utf32 != 0 )
						{
							if( IN_IsConsoleKey( 0, utf32 ) )
							{
								Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, qtrue, 0, NULL );
								Com_QueueEvent( in_eventTime, SE_KEY, K_CONSOLE, qfalse, 0, NULL );
							}
							// Convert Latin-1 to ASCII
							else if ( !in_utf8->integer && utf32 >= 0xA0 && utf32 <= 0xFF )
							{
								static char *latin1[96] = {
									" ", // U+00A0 	  	Non-breaking space 	NBSP
									"!", // U+00A1 	¡ 	Inverted exclamation mark
									"c", // U+00A2 	¢ 	Cent sign
									"P", // U+00A3 	£ 	Pound sign
									"$", // U+00A4 	¤ 	Currency sign
									"Y", // U+00A5 	¥ 	Yen sign
									"|", // U+00A6 	¦ 	Broken bar
									"S", // U+00A7 	§ 	Section sign
									"..", // U+00A8 	¨ 	Diaeresis
									"(C)", // U+00A9 	© 	Copyright sign
									"a", // U+00AA 	ª 	Feminine ordinal indicator
									"<<", // U+00AB 	« 	Left-pointing double angle quotation mark
									"~", // U+00AC 	¬ 	Not sign
									"", // U+00AD 		Soft hyphen
									"(R)", // U+00AE 	® 	Registered sign
									"-", // U+00AF 	¯ 	Macron
									"o", //U+00B0 	° 	Degree symbol
									"+/-", // U+00B1 	± 	Plus-minus sign
									"2", // U+00B2 	² 	Superscript two
									"3", // U+00B3 	³ 	Superscript three
									"'", // U+00B4 	´ 	Acute accent
									"u", // U+00B5 	µ 	Micro sign
									"|P", // U+00B6 	¶ 	Pilcrow sign
									"-", // U+00B7 	· 	Middle dot
									",", // U+00B8 	¸ 	Cedilla
									"1", // U+00B9 	¹ 	Superscript one
									"o", // U+00BA 	º 	Masculine ordinal indicator
									">>", // U+00BB 	» 	Right-pointing double angle quotation mark
									"1/4", // U+00BC 	¼ 	Vulgar fraction one quarter
									"1/2", // U+00BD 	½ 	Vulgar fraction one half
									"3/4", // U+00BE 	¾ 	Vulgar fraction three quarters
									"?", // U+00BF 	¿ 	Inverted question mark
									"A", // U+00C0 	À 	Latin Capital Letter A with grave
									"A", // U+00C1 	Á 	Latin Capital letter A with acute
									"A", // U+00C2 	Â 	Latin Capital letter A with circumflex
									"A", // U+00C3 	Ã 	Latin Capital letter A with tilde
									"A", // U+00C4 	Ä 	Latin Capital letter A with diaeresis
									"A", // U+00C5 	Å 	Latin Capital letter A with ring above
									"AE", // U+00C6 	Æ 	Latin Capital letter AE
									"C", // U+00C7 	Ç 	Latin Capital letter C with cedilla
									"E", // U+00C8 	È 	Latin Capital letter E with grave
									"E", // U+00C9 	É 	Latin Capital letter E with acute
									"E", // U+00CA 	Ê 	Latin Capital letter E with circumflex
									"E", // U+00CB 	Ë 	Latin Capital letter E with diaeresis
									"I", // U+00CC 	Ì 	Latin Capital letter I with grave
									"I", // U+00CD 	Í 	Latin Capital letter I with acute
									"I", // U+00CE 	Î 	Latin Capital letter I with circumflex
									"I", // U+00CF 	Ï 	Latin Capital letter I with diaeresis
									"D", // U+00D0 	Ð 	Latin Capital letter Eth
									"N", // U+00D1 	Ñ 	Latin Capital letter N with tilde
									"O", // U+00D2 	Ò 	Latin Capital letter O with grave
									"O", // U+00D3 	Ó 	Latin Capital letter O with acute
									"O", // U+00D4 	Ô 	Latin Capital letter O with circumflex
									"O", // U+00D5 	Õ 	Latin Capital letter O with tilde
									"O", // U+00D6 	Ö 	Latin Capital letter O with diaeresis
									"*", // U+00D7 	× 	Multiplication sign
									"O", // U+00D8 	Ø 	Latin Capital letter O with stroke
									"U", // U+00D9 	Ù 	Latin Capital letter U with grave
									"U", // U+00DA 	Ú 	Latin Capital letter U with acute
									"U", // U+00DB 	Û 	Latin Capital Letter U with circumflex
									"U", // U+00DC 	Ü 	Latin Capital Letter U with diaeresis
									"Y", // U+00DD 	Ý 	Latin Capital Letter Y with acute
									"Th", // U+00DE 	Þ 	Latin Capital Letter Thorn
									"ss", // U+00DF 	ß 	Latin Small Letter sharp S
									"a", // U+00E0 	à 	Latin Small Letter A with grave
									"a", // U+00E1 	á 	Latin Small Letter A with acute
									"a", // U+00E2 	â 	Latin Small Letter A with circumflex
									"a", // U+00E3 	ã 	Latin Small Letter A with tilde
									"a", // U+00E4 	ä 	Latin Small Letter A with diaeresis
									"a", // U+00E5 	å 	Latin Small Letter A with ring above
									"ae", // U+00E6 	æ 	Latin Small Letter AE
									"c", // U+00E7 	ç 	Latin Small Letter C with cedilla
									"e", // U+00E8 	è 	Latin Small Letter E with grave
									"e", // U+00E9 	é 	Latin Small Letter E with acute
									"e", // U+00EA 	ê 	Latin Small Letter E with circumflex
									"e", // U+00EB 	ë 	Latin Small Letter E with diaeresis
									"i", // U+00EC 	ì 	Latin Small Letter I with grave
									"i", // U+00ED 	í 	Latin Small Letter I with acute
									"i", // U+00EE 	î 	Latin Small Letter I with circumflex
									"i", // U+00EF 	ï 	Latin Small Letter I with diaeresis
									"d", // U+00F0 	ð 	Latin Small Letter Eth
									"n", // U+00F1 	ñ 	Latin Small Letter N with tilde
									"o", // U+00F2 	ò 	Latin Small Letter O with grave
									"o", // U+00F3 	ó 	Latin Small Letter O with acute
									"o", // U+00F4 	ô 	Latin Small Letter O with circumflex
									"o", // U+00F5 	õ 	Latin Small Letter O with tilde
									"o", // U+00F6 	ö 	Latin Small Letter O with diaeresis
									"/", // U+00F7 	÷ 	Division sign
									"o", // U+00F8 	ø 	Latin Small Letter O with stroke
									"u", // U+00F9 	ù 	Latin Small Letter U with grave
									"u", // U+00FA 	ú 	Latin Small Letter U with acute
									"u", // U+00FB 	û 	Latin Small Letter U with circumflex
									"u", // U+00FC 	ü 	Latin Small Letter U with diaeresis
									"y", // U+00FD 	ý 	Latin Small Letter Y with acute
									"th", // U+00FE 	þ 	Latin Small Letter Thorn
									"y" // U+00FF 	ÿ 	Latin Small Letter Y with diaeresis
								};

								const char *p = latin1[utf32 - 0xA0];

								while ( *p ) {
									Com_QueueEvent( in_eventTime, SE_CHAR, *p, 0, 0, NULL );
									p++;
								}
							}
							else if ( !in_utf8->integer && utf32 >= 0x80 )
							{
								Com_QueueEvent( in_eventTime, SE_CHAR, '.', 0, 0, NULL );
							}
							else
							{
								const char *p = utf8;

								while ( *p ) {
									Com_QueueEvent( in_eventTime, SE_CHAR, *p & 255, 0, 0, NULL );
									p++;
								}
							}
						}
          }
        }
				break;

			case SDL_MOUSEMOTION:
#ifdef __ANDROID__
				/* Ignore touch-synthesized mouse motion during gameplay: a tap
				   warps the cursor, producing a huge delta that spins the view.
				   (Touch still drives the menu cursor via the branch below.) */
				if( mouseActive && e.motion.which == SDL_TOUCH_MOUSEID )
					break;
#endif
				if( mouseActive )
				{
					if( !e.motion.xrel && !e.motion.yrel )
						break;
					Com_QueueEvent( in_eventTime, SE_MOUSE, e.motion.xrel, e.motion.yrel, 0, NULL );
				}
#ifdef USE_FLEXIBLE_DISPLAY
				else if ( cl_flexibleDisplay->integer )
				{
					int xrel;
					int yrel;

					IN_UpdateMouseMenuPosition( e.motion.x, e.motion.y, &xrel, &yrel );

					if( !xrel && !yrel )
						break;
					if ( Key_GetCatcher( ) & KEYCATCH_UI ) {
						Com_QueueEvent( in_eventTime, SE_MOUSE, xrel, yrel, 0, NULL );
					}
					break;
				}
#endif
				break;

#ifdef __ANDROID__
			case SDL_FINGERDOWN:   IN_TouchFinger( &e.tfinger, 0 ); break;
			case SDL_FINGERMOTION: IN_TouchFinger( &e.tfinger, 1 ); break;
			case SDL_FINGERUP:     IN_TouchFinger( &e.tfinger, 2 ); break;
#endif

			case SDL_MOUSEBUTTONDOWN:
			case SDL_MOUSEBUTTONUP:
				{
					int b;
#ifdef __ANDROID__
					/* Ignore touch-synthesized clicks during gameplay — the
					   touch-control tap-to-fire handles that; otherwise it
					   double-fires. (Menus still use touch clicks.) */
					if ( e.button.which == SDL_TOUCH_MOUSEID && Key_GetCatcher( ) == 0 )
						break;
#endif
					switch( e.button.button )
					{
						case SDL_BUTTON_LEFT:   b = K_MOUSE1;     break;
						case SDL_BUTTON_MIDDLE: b = K_MOUSE3;     break;
						case SDL_BUTTON_RIGHT:  b = K_MOUSE2;     break;
						case SDL_BUTTON_X1:     b = K_MOUSE4;     break;
						case SDL_BUTTON_X2:     b = K_MOUSE5;     break;
						default:                b = K_AUX1 + ( e.button.button - SDL_BUTTON_X2 + 1 ) % 16; break;
					}
					Com_QueueEvent( in_eventTime, SE_KEY, b,
						( e.type == SDL_MOUSEBUTTONDOWN ? qtrue : qfalse ), 0, NULL );
				}
				break;

			case SDL_MOUSEWHEEL:
				if( e.wheel.y > 0 )
				{
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELUP, qtrue, 0, NULL );
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELUP, qfalse, 0, NULL );
				}
				else if( e.wheel.y < 0 )
				{
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELDOWN, qtrue, 0, NULL );
					Com_QueueEvent( in_eventTime, SE_KEY, K_MWHEELDOWN, qfalse, 0, NULL );
				}
				break;

			case SDL_CONTROLLERDEVICEADDED:
				/* Hot-plug. If no pad is open yet, adopt the one that was
				   just added (the index SDL reports); otherwise keep the pad
				   the player already selected. IN_InitJoystick() reopens and
				   rebuilds in_availableJoysticks either way. */
				if (in_joystick->integer)
				{
					if (!gamepad && e.cdevice.which >= 0 &&
					    SDL_IsGameController(e.cdevice.which))
						Cvar_SetValue("in_joystickNo", e.cdevice.which);
					IN_InitJoystick();
				}
				break;

			case SDL_CONTROLLERDEVICEREMOVED:
				/* Hot-unplug: IN_InitJoystick() flushes every latched button
				   and axis first (IN_FlushGamepadState), then reopens the
				   first remaining pad so movement never sticks. */
				if (in_joystick->integer)
					IN_InitJoystick();
				break;

			case SDL_QUIT:
				Cbuf_ExecuteText(EXEC_NOW, "quit Closed window\n");
				break;

#ifdef __ANDROID__
			// Android lifecycle: when backgrounded (sleep / app switch) the ANativeWindow is
			// destroyed, so stop rendering (minimized) to avoid touching a dead Vulkan surface.
			// On resume the renderer recreates the surface + swapchain on the next frame.
			// NOTE: the authoritative handling is the synchronous event FILTER
			// (IN_AndroidLifecycleFilter) — SDL delivers these events on the
			// activity thread and queued delivery can arrive after the surface
			// is already gone. These queue cases remain as a fallback.
			case SDL_APP_WILLENTERBACKGROUND:
			case SDL_APP_DIDENTERBACKGROUND:
				Cvar_SetValue( "com_minimized", 1 );
				break;
			case SDL_APP_DIDENTERFOREGROUND:
				Cvar_SetValue( "com_minimized", 0 );
				break;
#endif

			case SDL_WINDOWEVENT:
				switch( e.window.event )
				{
					case SDL_WINDOWEVENT_RESIZED:
						{
							int width, height;

							width = e.window.data1;
							height = e.window.data2;

							// check if size actually changed
							if( cls.glconfig.vidWidth == width && cls.glconfig.vidHeight == height )
							{
								break;
							}

							Cvar_SetValue( "r_customwidth", width );
							Cvar_SetValue( "r_customheight", height );
							Cvar_Set( "r_mode", "-1" );

#ifdef USE_FLEXIBLE_DISPLAY
							if ( cl_flexibleDisplay->integer && re.ResizeWindow && re.ResizeWindow( width, height ) )
							{
								CL_WindowResized( width, height );
							}
							else
#endif
							{
								// Wait until user stops dragging for 1 second, so
								// we aren't constantly recreating the GL context while
								// he tries to drag...
								vidRestartTime = Sys_Milliseconds( ) + 1000;
							}
						}
						break;

					case SDL_WINDOWEVENT_MINIMIZED:    Cvar_SetValue( "com_minimized", 1 ); break;
					case SDL_WINDOWEVENT_RESTORED:
					case SDL_WINDOWEVENT_MAXIMIZED:    Cvar_SetValue( "com_minimized", 0 ); break;
					case SDL_WINDOWEVENT_FOCUS_LOST:   Cvar_SetValue( "com_unfocused", 1 ); break;
					case SDL_WINDOWEVENT_FOCUS_GAINED: Cvar_SetValue( "com_unfocused", 0 ); break;
				}
				break;

#if defined(PROTOCOL_HANDLER) && defined(__APPLE__)
			case SDL_DROPFILE:
				{
					char *filename = e.drop.file;

					// Handle macOS open URL event. URL protocol scheme must be set in Info.plist.
					if( !Q_strncmp( filename, PROTOCOL_HANDLER ":", strlen( PROTOCOL_HANDLER ":" ) ) )
					{
						char *protocolCommand = Sys_ParseProtocolUri( filename );

						if( protocolCommand )
						{
							Cbuf_ExecuteText( EXEC_APPEND, va( "%s\n", protocolCommand ) );
							free( protocolCommand );
						}
					}

					SDL_free( filename );
				}
				break;
#endif

			default:
				break;
		}
	}
}

/*
===============
IN_Frame
===============
*/
void IN_Frame( void )
{
	qboolean loading;

#ifdef __ANDROID__
	// apply the synchronous lifecycle flag to the engine cvar (the filter
	// itself must not call engine functions from the activity thread)
	if ( Cvar_VariableIntegerValue( "com_minimized" ) != in_androidBackgrounded )
		Cvar_SetValue( "com_minimized", in_androidBackgrounded );

	{
		/* Pop the soft keyboard (IME) while a menu text field has focus.
		   The rebuilt ui.qvm reports field focus through the ui_textfield
		   cvar (set in MenuField_Draw, cleared each frame in Menu_Draw). */
		qboolean want = ( Key_GetCatcher( ) & KEYCATCH_UI )
			&& Cvar_VariableIntegerValue( "ui_textfield" );
		if ( want && !SDL_IsTextInputActive( ) )
		{
			// anchor the IME to the focused field (ui publishes its 640-space
			// rect; convert to real screen pixels) so the keyboard doesn't
			// pop misaligned
			char  buf[64];
			float x, y, w, h;
			Cvar_VariableStringBuffer( "ui_textfieldRect", buf, sizeof( buf ) );
			if ( sscanf( buf, "%f %f %f %f", &x, &y, &w, &h ) == 4 && w > 0 )
			{
				SDL_Rect r;
#ifdef USE_FLEXIBLE_DISPLAY
				if ( cl_flexibleDisplay->integer )
					CL_AdjustFromUI( &x, &y, &w, &h );
#endif
				r.x = (int)x; r.y = (int)y; r.w = (int)w; r.h = (int)h;
				SDL_SetTextInputRect( &r );
			}
			SDL_StartTextInput( );
		}
		else if ( !want && SDL_IsTextInputActive( ) )
		{
			SDL_StopTextInput( );
		}
	}
#endif

	IN_JoyMove( );

#ifndef __ANDROID__
	/*
	 * Damage force-feedback (desktop).  playerState.damageEvent changes when
	 * the server registers a hit on the local player; scale the pulse with
	 * the damage taken.  Weapon fire is pulsed from CL_KeyDownEvent instead.
	 */
	if ( gamepad && in_rumble && in_rumble->integer &&
	     clc.state == CA_ACTIVE && cl.snap.valid )
	{
		int ev = cl.snap.ps.damageEvent;

		if ( in_lastDamageEvent < 0 )
			in_lastDamageEvent = ev;
		else if ( ev != in_lastDamageEvent )
		{
			int dmg = cl.snap.ps.damageCount;
#ifdef ELITEFORCE
			if ( dmg <= 0 )
				dmg = cl.snap.ps.damageShieldCount;
#endif
			in_lastDamageEvent = ev;
			if ( dmg > 0 )
			{
				float s = 0.30f + (float)dmg / 50.0f;
				if ( s > 1.0f )
					s = 1.0f;
				IN_Rumble( s, s * 0.5f, 220 );
			}
		}
	}
#endif

	// If not DISCONNECTED (main menu) or ACTIVE (in game), we're loading
	loading = ( clc.state != CA_DISCONNECTED && clc.state != CA_ACTIVE );

	// update isFullscreen since it might of changed since the last vid_restart
	cls.glconfig.isFullscreen = Cvar_VariableIntegerValue( "r_fullscreen" ) != 0;

#ifdef __ANDROID__
	if( !cls.glconfig.isFullscreen && ( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) )
#else
	/* Desktop: release the pointer for the console in fullscreen too — a
	   grabbed pointer with the console down is exactly the trap retail
	   players do not expect.  (Android keeps its windowed-only rule.) */
	if( Key_GetCatcher( ) & KEYCATCH_CONSOLE )
#endif
	{
		// Console is down
		IN_DeactivateMouse( cls.glconfig.isFullscreen, qtrue );
	}
	else if( !cls.glconfig.isFullscreen && loading )
	{
		// Loading in windowed mode
		IN_DeactivateMouse( cls.glconfig.isFullscreen, qtrue );
	}
	else if( !( SDL_GetWindowFlags( SDL_window ) & SDL_WINDOW_INPUT_FOCUS ) )
	{
		// Window not got focus
		IN_DeactivateMouse( cls.glconfig.isFullscreen, qtrue );
	}
#ifdef USE_FLEXIBLE_DISPLAY
	else if ( cl_flexibleDisplay->integer && ( Key_GetCatcher( ) & KEYCATCH_UI ) )
	{
		IN_DeactivateMouse( cls.glconfig.isFullscreen, in_showUICursor );
	}
#endif
	else
		IN_ActivateMouse( cls.glconfig.isFullscreen );

	IN_ProcessEvents( );

	// Set event time for next frame to earliest possible time an event could happen
	in_eventTime = Sys_Milliseconds( );

#ifndef __ANDROID__
	/*
	 * Desktop fullscreen: r_fullscreen / vid_fullscreen recreate the window
	 * and the Vulkan swapchain through the same vid_restart path the Video
	 * menu uses (the swapchain extent is fixed when it is created).  Android
	 * remains fullscreen-only and never reaches this block.
	 */
	{
		int wantR = Cvar_VariableIntegerValue( "r_fullscreen" ) != 0;
		int wantV = Cvar_VariableIntegerValue( "vid_fullscreen" ) != 0;
		int want;

		if ( in_lastFullscreen < 0 )
			in_lastFullscreen = wantR;      /* seed from the boot value */

		if ( wantR != in_lastFullscreen )
			want = wantR;
		else if ( wantV != in_lastFullscreen )
			want = wantV;                   /* vid_fullscreen alias changed */
		else
			want = in_lastFullscreen;

		if ( want != in_lastFullscreen )
		{
			in_lastFullscreen = want;
			Cvar_SetValue( "r_fullscreen", want );
			Cvar_SetValue( "vid_fullscreen", want );
			Cbuf_AddText( "vid_restart\n" );
		}
		else if ( wantV != wantR )
		{
			/* the Video menu only writes r_fullscreen: keep the alias synced */
			Cvar_SetValue( "vid_fullscreen", wantR );
		}
	}
#endif

	// In case we had to delay actual restart of video system
	if( ( vidRestartTime != 0 ) && ( vidRestartTime < Sys_Milliseconds( ) ) )
	{
		vidRestartTime = 0;
		Cbuf_AddText( "vid_restart\n" );
	}
}

/*
===============
IN_Init
===============
*/
void IN_Init( void *windowData )
{
	int appState;

	if( !SDL_WasInit( SDL_INIT_VIDEO ) )
	{
		Com_Error( ERR_FATAL, "IN_Init called before SDL_Init( SDL_INIT_VIDEO )" );
		return;
	}

	SDL_window = (SDL_Window *)windowData;

#ifndef __ANDROID__
	/* Re-seed the fullscreen tracker after a vid_restart so IN_Frame does not
	   queue a duplicate restart for a change VKimp_Init already applied. */
	in_lastFullscreen = -1;
#endif

	Com_DPrintf( "\n------- Input Initialization -------\n" );

	in_keyboardDebug = Cvar_Get( "in_keyboardDebug", "0", CVAR_ARCHIVE );
	in_utf8 = Cvar_Get( "in_utf8", "0", CVAR_ARCHIVE );

	// mouse variables
	in_mouse = Cvar_Get( "in_mouse", "1", CVAR_ARCHIVE );
	in_nograb = Cvar_Get( "in_nograb", "0", CVAR_ARCHIVE );

#ifndef __ANDROID__
	/*
	 * Retail mouse parity on the desktop: relative mode must hand us RAW
	 * deltas.  Disable SDL's warping implementation and its DPI / renderer /
	 * system speed scaling so the only thing shaping the view is the engine
	 * chain: sensitivity -> cl_mouseAccel -> cgameSensitivity (fov/75) ->
	 * m_yaw/m_pitch.  The hints are read by SDL when relative mode is
	 * enabled, so setting them here (before the first grab) is early enough.
	 */
#ifdef SDL_HINT_MOUSE_RELATIVE_MODE_WARP
	SDL_SetHint( SDL_HINT_MOUSE_RELATIVE_MODE_WARP, "0" );
#endif
#ifdef SDL_HINT_MOUSE_RELATIVE_SCALING
	SDL_SetHint( SDL_HINT_MOUSE_RELATIVE_SCALING, "0" );
#endif
#ifdef SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE
	SDL_SetHint( SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1.0" );
#endif
#ifdef SDL_HINT_MOUSE_RELATIVE_WARP_MOTION
	SDL_SetHint( SDL_HINT_MOUSE_RELATIVE_WARP_MOTION, "0" );
#endif
#endif

	/* Force feedback: enabled by default on the desktop build, opt-in on
	   Android so that APK behaviour is untouched. */
#ifdef __ANDROID__
	in_rumble = Cvar_Get( "in_rumble", "0", CVAR_ARCHIVE );
#else
	in_rumble = Cvar_Get( "in_rumble", "1", CVAR_ARCHIVE );
#endif
	in_rumbleStrength = Cvar_Get( "in_rumbleStrength", "1.0", CVAR_ARCHIVE );

#if defined( __ANDROID__ ) || defined( __linux__ )
	/* Android and the Linux desktop: the controller is active out of the box
	   (keyboard+mouse stay fully live at the same time). */
	in_joystick = Cvar_Get( "in_joystick", "1", CVAR_ARCHIVE|CVAR_LATCH );
#else
	in_joystick = Cvar_Get( "in_joystick", "0", CVAR_ARCHIVE|CVAR_LATCH );
#endif
	in_joystickThreshold = Cvar_Get( "joy_threshold", "0.15", CVAR_ARCHIVE );
	in_padPollUsec = Cvar_Get( "in_padPollUsec", "1000", 0 );
	Cvar_SetDescription( in_padPollUsec, "Minimum microseconds between gamepad polls (default 1000). "
		"0 restores the unthrottled once-per-frame poll." );
#ifdef __ANDROID__
	cl_touchLook = Cvar_Get( "cl_touchLook", "2.2", CVAR_ARCHIVE );  // touch look sensitivity
	cl_crouchToggle = Cvar_Get( "cl_crouchToggle", "1", CVAR_ARCHIVE );  // touch CROUCH = tap-toggle (default on)
	tc_crouchToggled = qfalse;
	touchControl.menuNavPressed = -1;
	{
		int i, dw = 0, dh = 0;
		for ( i = 0; i < TC_NUM_ACTION; i++ )
			tc_actionFinger[i] = (SDL_FingerID)-1;
		/* Physical screen size — the touch UI anchors to this so it doesn't move
		   or distort when the in-game render resolution changes. */
		if ( SDL_window )
			SDL_GetWindowSize( SDL_window, &dw, &dh );
		touchControl.deviceW = ( dw > 0 ) ? (float)dw : 0.0f;
		touchControl.deviceH = ( dh > 0 ) ? (float)dh : 0.0f;
	}
#endif

#if defined(PROTOCOL_HANDLER) && defined(__APPLE__)
	SDL_EventState( SDL_DROPFILE, SDL_ENABLE );
#endif

#ifdef __ANDROID__
	/* Starting text input pops the on-screen soft keyboard on Android, which we
	   never want at launch (no console/chat on touch). Keep it suppressed. */
	SDL_StopTextInput( );
	/* Synchronous lifecycle handling — see IN_AndroidLifecycleFilter. */
	SDL_SetEventFilter( IN_AndroidLifecycleFilter, NULL );
#else
	SDL_StartTextInput( );
#endif

	mouseAvailable = ( in_mouse->value != 0 );
	IN_DeactivateMouse( Cvar_VariableIntegerValue( "r_fullscreen" ) != 0, qtrue );

#ifdef USE_FLEXIBLE_DISPLAY
	SDL_GetMouseState( &mouseLastX, &mouseLastY );
#endif

	appState = SDL_GetWindowFlags( SDL_window );
	Cvar_SetValue( "com_unfocused",	!( appState & SDL_WINDOW_INPUT_FOCUS ) );
	Cvar_SetValue( "com_minimized", appState & SDL_WINDOW_MINIMIZED );

	IN_InitJoystick( );
	Com_DPrintf( "------------------------------------\n" );
}

/*
===============
IN_Shutdown
===============
*/
void IN_Shutdown( void )
{
	SDL_StopTextInput( );

	IN_DeactivateMouse( Cvar_VariableIntegerValue( "r_fullscreen" ) != 0, qtrue );
	mouseAvailable = qfalse;

	IN_ShutdownJoystick( );

	SDL_window = NULL;
}

/*
===============
IN_Restart
===============
*/
void IN_Restart( void )
{
	IN_ShutdownJoystick( );
	IN_Init( SDL_window );
}
