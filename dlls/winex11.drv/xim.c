/*
 * Functions for further XIM control
 *
 * Copyright 2003 CodeWeavers, Aric Stewart
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "winternl.h"
#include "x11drv.h"
#include "imm.h"
#include "wine/debug.h"
#include "wine/ime.h"

WINE_DEFAULT_DEBUG_CHANNEL(xim);

#ifndef HAVE_XICCALLBACK_CALLBACK
#define XICCallback XIMCallback
#define XICProc XIMProc
#endif

static XIMStyle input_style_req = XIMPreeditCallbacks | XIMStatusCallbacks;

static const char *debugstr_xim_style( XIMStyle style )
{
    char buffer[1024], *buf = buffer;

    buf += sprintf( buf, "preedit" );
    if (style & XIMPreeditArea) buf += sprintf( buf, " area" );
    if (style & XIMPreeditCallbacks) buf += sprintf( buf, " callbacks" );
    if (style & XIMPreeditPosition) buf += sprintf( buf, " position" );
    if (style & XIMPreeditNothing) buf += sprintf( buf, " nothing" );
    if (style & XIMPreeditNone) buf += sprintf( buf, " none" );

    buf += sprintf( buf, ", status" );
    if (style & XIMStatusArea) buf += sprintf( buf, " area" );
    if (style & XIMStatusCallbacks) buf += sprintf( buf, " callbacks" );
    if (style & XIMStatusNothing) buf += sprintf( buf, " nothing" );
    if (style & XIMStatusNone) buf += sprintf( buf, " none" );

    return wine_dbg_sprintf( "%s", buffer );
}

static struct x11drv_win_data *get_ic_data( HWND hwnd, XIC xic )
{
    struct x11drv_win_data *data;

    if (!(data = get_win_data( hwnd ))) return NULL;
    if (data->xic == xic && data->whole_window && data->display == thread_display()) return data;
    release_win_data( data );
    return NULL;
}

static BOOL is_ic_owner( struct x11drv_win_data *data )
{
    HWND focus = data->xim_focus;

    if (!focus || !data->xim_himc) return FALSE;
    if (data->display == thread_display())
    {
        if (focus != get_focus() || !NtUserGetThreadState( UserThreadStateDefaultImeWindow )) return FALSE;
    }
    else
    {
        /* A visual change can destroy the IC from a rendering thread. */
        GUITHREADINFO info = { sizeof(info) };
        DWORD tid = NtUserGetWindowThread( focus, NULL );
        if (!tid || !NtUserGetGUIThreadInfo( tid, &info ) || info.hwndFocus != focus) return FALSE;
    }
    return NtUserGetAncestor( focus, GA_ROOT ) == data->hwnd && NtUserGetWindowInputContext( focus ) == data->xim_himc;
}

BOOL xim_in_compose_mode( HWND hwnd )
{
    struct x11drv_win_data *data;
    BOOL composing;

    if (!(data = get_win_data( hwnd ))) return FALSE;
    composing = data->preedit_text && is_ic_owner( data );
    release_win_data( data );
    return composing;
}

static void post_ime_status( struct x11drv_win_data *data, UINT code, BOOL status )
{
    NtUserMessageCall( data->xim_focus, WINE_IME_POST_STATUS, MAKELONG( code, status ),
                       HandleToUlong( data->xim_himc ), NULL, NtUserImeDriverCall, FALSE );
}

static void activate_ime_layout( struct x11drv_win_data *data )
{
    /* WM_INPUTLANGCHANGE can destroy the IC. Never send it from an Xlib callback. */
    if (!wine_get_ime_layout( NtUserGetKeyboardLayout( 0 ) ))
        post_ime_status( data, IMN_WINE_ACTIVATE_LAYOUT, TRUE );
}

static struct x11drv_win_data *get_active_ic( HWND hwnd, XIC xic )
{
    struct x11drv_win_data *data;
    HWND focus;

    if (!(data = get_ic_data( hwnd, xic ))) return NULL;
    if (!data->xim_focus)
    {
        /* An input method may notify us before the first key press. */
        focus = get_focus();
        if (focus && NtUserGetAncestor( focus, GA_ROOT ) == hwnd &&
            (data->xim_himc = NtUserGetWindowInputContext( focus ))) data->xim_focus = focus;
    }
    if (is_ic_owner( data )) return data;
    release_win_data( data );
    return NULL;
}

static void post_ime_update( HWND hwnd, UINT cursor_pos, WCHAR *comp_str, WCHAR *result_str )
{
    const WCHAR *strings[] = { comp_str, result_str };
    NtUserMessageCall( hwnd, WINE_IME_POST_UPDATE, cursor_pos, (LPARAM)strings,
                       NULL, NtUserImeDriverCall, FALSE );
}

static void xim_update_comp_string( struct x11drv_win_data *data, UINT offset, UINT old_len,
                                    const WCHAR *text, UINT new_len )
{
    UINT len = data->preedit_text ? wcslen( data->preedit_text ) : 0;
    int diff = new_len - old_len;
    WCHAR *ptr;

    TRACE( "offset %u, old_len %u, text %s\n", offset, old_len, debugstr_wn(text, new_len) );

    /* A draw may have been skipped while the input context was inactive. */
    if (offset > len || old_len > len - offset) return;

    if (!(ptr = realloc( data->preedit_text, (len + max(0, diff) + 1) * sizeof(WCHAR) )))
    {
        ERR( "Failed to reallocate composition string buffer\n" );
        return;
    }

    data->preedit_text = ptr;
    ptr += offset;
    memmove( ptr + new_len, ptr + old_len, (len - offset - old_len) * sizeof(WCHAR) );
    if (text) memcpy( ptr, text, new_len * sizeof(WCHAR) );
    data->preedit_text[len + diff] = 0;
}

static void clear_reset( struct x11drv_win_data *data )
{
    free( data->xim_reset_text );
    data->xim_reset_text = NULL;
}

static WCHAR *get_result_string( const char *str, UINT count )
{
    WCHAR *output;
    DWORD len;

    if (!(output = malloc( (count + 1) * sizeof(WCHAR) ))) return NULL;
    len = ntdll_umbstowcs( str, count, output, count );
    output[len] = 0;
    return output;
}

void xim_set_result_string( HWND hwnd, XIC xic, const char *str, UINT count )
{
    struct x11drv_win_data *data;
    WCHAR *output;

    TRACE( "hwnd %p, string %s\n", hwnd, debugstr_an(str, count) );

    if (!(data = get_active_ic( hwnd, xic ))) return;
    if (!(output = get_result_string( str, count ))) goto done;

    /* XmbResetIC normally returns pending text to the caller. Some XIM
     * servers instead deliver it as a separate commit after the reset. */
    if (data->xim_reset_text)
    {
        BOOL handled = !wcscmp( data->xim_reset_text, output );
        clear_reset( data );
        if (handled)
        {
            TRACE( "Ignoring commit from reset of hwnd %p\n", hwnd );
            free( output );
            goto done;
        }
    }

    activate_ime_layout( data );
    post_ime_update( data->xim_focus, 0, NULL, output );
    free( output );
done:
    release_win_data( data );
}

static void end_preedit( struct x11drv_win_data *data )
{
    if (!data->preedit_text) return; /* already ended by IMM or the input method */
    free( data->preedit_text );
    data->preedit_text = NULL;

    if (!is_ic_owner( data )) return;
    post_ime_update( data->xim_focus, 0, NULL, NULL );
    post_ime_status( data, IMN_WINE_SET_PREEDIT_STATE, FALSE );
}

static BOOL xic_preedit_state_notify( XIC xic, XPointer user, XPointer arg )
{
    XIMPreeditStateNotifyCallbackStruct *params = (void *)arg;
    const XIMPreeditState state = params->state;
    struct x11drv_win_data *data;
    HWND hwnd = (HWND)user;

    TRACE( "xic %p, hwnd %p, state %lu\n", xic, hwnd, state );

    if (state != XIMPreeditEnable && state != XIMPreeditDisable) return TRUE;
    if (!(data = get_active_ic( hwnd, xic ))) return TRUE;
    if (state == XIMPreeditEnable) activate_ime_layout( data );
    else end_preedit( data ); /* The commit may arrive separately after disable. */
    post_ime_status( data, IMN_WINE_SET_OPEN_STATUS, state == XIMPreeditEnable );
    release_win_data( data );

    return TRUE;
}

static int xic_preedit_start( XIC xic, XPointer user, XPointer arg )
{
    struct x11drv_win_data *data;
    HWND hwnd = (HWND)user;

    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );

    if (!(data = get_active_ic( hwnd, xic ))) return 0;
    clear_reset( data );
    if (!data->preedit_text && !(data->preedit_text = malloc( sizeof(WCHAR) )))
    {
        release_win_data( data );
        return 0;
    }
    data->preedit_text[0] = 0;
    data->preedit_cursor = 0;

    activate_ime_layout( data );
    post_ime_status( data, IMN_WINE_SET_PREEDIT_STATE, TRUE );
    post_ime_update( data->xim_focus, 0, data->preedit_text, NULL );
    release_win_data( data );

    return -1;
}

static int xic_preedit_done( XIC xic, XPointer user, XPointer arg )
{
    struct x11drv_win_data *data;
    HWND hwnd = (HWND)user;

    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );

    if (!(data = get_ic_data( hwnd, xic ))) return 0;
    end_preedit( data );
    release_win_data( data );

    return 0;
}

static DWORD get_comp_cursor_pos( XIMPreeditDrawCallbackStruct *params )
{
    int i, cursor_begin = -1, cursor_end = -1;
    XIMText *text = params->text;

    if (text && text->feedback)
    {
        for (i = 0; i < text->length; i++)
        {
            if (text->feedback[i] & XIMReverse)
            {
                if (cursor_begin == -1) cursor_begin = i;
                cursor_end = i + 1;
            }
        }
        if (cursor_begin != -1) cursor_begin += params->chg_first;
        if (cursor_end   != -1) cursor_end   += params->chg_first;
    }

    if (cursor_begin == cursor_end)
        cursor_begin = cursor_end = params->caret; /* ATTR_INPUT */

    TRACE( "caret %d, cursor_begin %d, cursor_end %d\n", params->caret, cursor_begin, cursor_end );

    return MAKELONG( cursor_begin, cursor_end );
}

static int xic_preedit_draw( XIC xic, XPointer user, XPointer arg )
{
    XIMPreeditDrawCallbackStruct *params = (void *)arg;
    struct x11drv_win_data *data;
    HWND hwnd = (HWND)user;
    size_t text_len;
    XIMText *text;
    WCHAR *output;
    char *str;
    int len;

    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );

    if (!params || !(data = get_active_ic( hwnd, xic ))) return 0;
    if (!data->preedit_text) goto done;

    if (!(text = params->text)) str = NULL;
    else if (!text->encoding_is_wchar) str = text->string.multi_byte;
    else if ((len = wcstombs( NULL, text->string.wide_char, text->length )) < 0) str = NULL;
    else if ((str = malloc( len + 1 )))
    {
        wcstombs( str, text->string.wide_char, len );
        str[len] = 0;
    }

    if (!str || !(text_len = strlen( str )) || !(output = malloc( text_len * sizeof(WCHAR) )))
        xim_update_comp_string( data, params->chg_first, params->chg_length, NULL, 0 );
    else
    {
        text_len = ntdll_umbstowcs( str, text_len, output, text_len );
        xim_update_comp_string( data, params->chg_first, params->chg_length, output, text_len );
        free( output );
    }

    if (text && str != text->string.multi_byte) free( str );

    data->preedit_cursor = get_comp_cursor_pos( params );
    post_ime_update( data->xim_focus, data->preedit_cursor, data->preedit_text, NULL );

done:
    release_win_data( data );
    return 0;
}

static int xic_preedit_caret( XIC xic, XPointer user, XPointer arg )
{
    XIMPreeditCaretCallbackStruct *params = (void *)arg;
    struct x11drv_win_data *data;
    HWND hwnd = (HWND)user;
    int pos;

    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );

    if (!params || !(data = get_active_ic( hwnd, xic ))) return 0;
    if (!data->preedit_text) goto done;

    pos = LOWORD( data->preedit_cursor );
    switch (params->direction)
    {
    case XIMForwardChar:
    case XIMForwardWord:
        pos++;
        break;
    case XIMBackwardChar:
    case XIMBackwardWord:
        pos--;
        break;
    case XIMLineStart:
        pos = 0;
        break;
    case XIMAbsolutePosition:
        pos = params->position;
        break;
    case XIMDontChange:
        params->position = pos;
        goto done;
    case XIMCaretUp:
    case XIMCaretDown:
    case XIMPreviousLine:
    case XIMNextLine:
    case XIMLineEnd:
        FIXME( "Not implemented\n" );
        break;
    }
    params->position = pos;

    /* uim implements the preedit_caret callback. This callback is only
       valid when the xim is in non-converted state (ATTR_INPUT).
     */
    if (LOWORD( data->preedit_cursor ) == HIWORD( data->preedit_cursor ) &&
        LOWORD( data->preedit_cursor ) != pos)
    {
        data->preedit_cursor = MAKELONG( pos, pos );
        post_ime_update( data->xim_focus, data->preedit_cursor, data->preedit_text, NULL );
    }

done:
    release_win_data( data );
    return 0;
}

static int xic_status_start( XIC xic, XPointer user, XPointer arg )
{
    HWND hwnd = (HWND)user;
    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );
    return 0;
}

static int xic_status_done( XIC xic, XPointer user, XPointer arg )
{
    HWND hwnd = (HWND)user;
    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );
    return 0;
}

static int xic_status_draw( XIC xic, XPointer user, XPointer arg )
{
    HWND hwnd = (HWND)user;
    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );
    return 0;
}

/***********************************************************************
 *           xim_init
 */
BOOL xim_init( const WCHAR *input_style )
{
    static const WCHAR offthespotW[] = {'o','f','f','t','h','e','s','p','o','t',0};
    static const WCHAR overthespotW[] = {'o','v','e','r','t','h','e','s','p','o','t',0};
    static const WCHAR rootW[] = {'r','o','o','t',0};

    if (!XSupportsLocale())
    {
        WARN("X does not support locale.\n");
        return FALSE;
    }
    if (XSetLocaleModifiers("") == NULL)
    {
        WARN("Could not set locale modifiers.\n");
        return FALSE;
    }

    if (!wcsicmp( input_style, offthespotW ))
        input_style_req = XIMPreeditArea | XIMStatusArea;
    else if (!wcsicmp( input_style, overthespotW ))
        input_style_req = XIMPreeditPosition | XIMStatusNothing;
    else if (!wcsicmp( input_style, rootW ))
        input_style_req = XIMPreeditNothing | XIMStatusNothing;

    TRACE( "requesting %s style %#lx %s\n", debugstr_w(input_style), input_style_req,
           debugstr_xim_style( input_style_req ) );

    return TRUE;
}

static void xim_open( Display *display, XPointer user, XPointer arg );
static void xim_destroy( XIM xim, XPointer user, XPointer arg );

static XIM xim_create( struct x11drv_thread_data *data )
{
    XIMCallback destroy = {.callback = xim_destroy, .client_data = (XPointer)data};
    XIMStyle input_style, input_style_fallback = XIMPreeditNone | XIMStatusNone;
    XIMStyles *styles = NULL;
    INT i;
    XIM xim;

    if (!(xim = XOpenIM( data->display, NULL, NULL, NULL )))
    {
        WARN("Could not open input method.\n");
        return NULL;
    }

    if (XSetIMValues( xim, XNDestroyCallback, &destroy, NULL ))
        WARN( "Could not set destroy callback.\n" );

    TRACE( "xim %p, XDisplayOfIM %p, XLocaleOfIM %s\n", xim, XDisplayOfIM( xim ),
           debugstr_a(XLocaleOfIM( xim )) );

    XGetIMValues( xim, XNQueryInputStyle, &styles, NULL );
    if (!styles)
    {
        WARN( "Could not find supported input style.\n" );
        XCloseIM( xim );
        return NULL;
    }

    TRACE( "input styles count %u\n", styles->count_styles );
    for (i = 0, input_style = 0; i < styles->count_styles; ++i)
    {
        XIMStyle style = styles->supported_styles[i];
        TRACE( "  %u: %#lx %s\n", i, style, debugstr_xim_style( style ) );

        if (style == input_style_req) input_style = style;
        if (!input_style && (style & input_style_req)) input_style = style;
        if (input_style_fallback > style) input_style_fallback = style;
    }
    XFree(styles);

    if (!input_style) input_style = input_style_fallback;
    data->xim_style = input_style;
    TRACE( "selected style %#lx %s\n", input_style, debugstr_xim_style( input_style ) );

    return xim;
}

static void xim_open( Display *display, XPointer user, XPointer arg )
{
    struct x11drv_thread_data *data = (void *)user;
    TRACE( "display %p, data %p, arg %p\n", display, user, arg );
    if (!(data->xim = xim_create( data ))) return;
    XUnregisterIMInstantiateCallback( display, NULL, NULL, NULL, xim_open, user );
}

static void xim_destroy( XIM xim, XPointer user, XPointer arg )
{
    struct x11drv_thread_data *data = (void *)user;
    TRACE( "xim %p, user %p, arg %p\n", xim, user, arg );
    if (data->xim != xim) return;
    data->xim = NULL;
    XRegisterIMInstantiateCallback( data->display, NULL, NULL, NULL, xim_open, user );
}

void xim_thread_attach( struct x11drv_thread_data *data )
{
    Display *display = data->display;
    int i, count;
    char **list;

    data->font_set = XCreateFontSet( display, "fixed", &list, &count, NULL );
    TRACE( "created XFontSet %p, list %p, count %d\n", data->font_set, list, count );
    for (i = 0; list && i < count; ++i) TRACE( "  %d: %s\n", i, list[i] );
    if (list) XFreeStringList( list );

    if ((data->xim = xim_create( data ))) return;
    XRegisterIMInstantiateCallback( display, NULL, NULL, NULL, xim_open, (XPointer)data );
}

static void clear_ic( struct x11drv_win_data *data )
{
    end_preedit( data );
    clear_reset( data );
    data->xim_focus = NULL;
    data->xim_himc = NULL;
    data->xic_focused = FALSE;
    data->xic = NULL;
}

void xim_destroy_ic( struct x11drv_win_data *data )
{
    if (!data->xic) return;
    XUnsetICFocus( data->xic );
    if (data->xic) XDestroyIC( data->xic );
    clear_ic( data );
}

static BOOL xic_destroy( XIC xic, XPointer user, XPointer arg )
{
    struct x11drv_win_data *data;
    HWND hwnd = (HWND)user;

    TRACE( "xic %p, hwnd %p, arg %p\n", xic, hwnd, arg );

    if ((data = get_win_data( hwnd )))
    {
        if (data->xic == xic) clear_ic( data );
        release_win_data( data );
    }

    return TRUE;
}

static XIC xic_create( XIM xim, HWND hwnd, Window win )
{
    XICCallback destroy = {.callback = xic_destroy, .client_data = (XPointer)hwnd};
    XICCallback preedit_caret = {.callback = xic_preedit_caret, .client_data = (XPointer)hwnd};
    XICCallback preedit_done = {.callback = xic_preedit_done, .client_data = (XPointer)hwnd};
    XICCallback preedit_draw = {.callback = xic_preedit_draw, .client_data = (XPointer)hwnd};
    XICCallback preedit_start = {.callback = xic_preedit_start, .client_data = (XPointer)hwnd};
    XICCallback preedit_state_notify = {.callback = xic_preedit_state_notify, .client_data = (XPointer)hwnd};
    XICCallback status_done = {.callback = xic_status_done, .client_data = (XPointer)hwnd};
    XICCallback status_draw = {.callback = xic_status_draw, .client_data = (XPointer)hwnd};
    XICCallback status_start = {.callback = xic_status_start, .client_data = (XPointer)hwnd};
    XPoint spot = {0};
    XVaNestedList preedit, status;
    XIC xic;
    struct x11drv_thread_data *thread = x11drv_thread_data();

    TRACE( "xim %p, hwnd %p/%lx\n", xim, hwnd, win );

    preedit = XVaCreateNestedList( 0, XNFontSet, thread->font_set,
                                   XNPreeditCaretCallback, &preedit_caret,
                                   XNPreeditDoneCallback, &preedit_done,
                                   XNPreeditDrawCallback, &preedit_draw,
                                   XNPreeditStartCallback, &preedit_start,
                                   XNPreeditStateNotifyCallback, &preedit_state_notify,
                                   XNSpotLocation, &spot, NULL );
    status = XVaCreateNestedList( 0, XNFontSet, thread->font_set,
                                  XNStatusStartCallback, &status_start,
                                  XNStatusDoneCallback, &status_done,
                                  XNStatusDrawCallback, &status_draw,
                                  NULL );
    xic = XCreateIC( xim, XNInputStyle, thread->xim_style, XNPreeditAttributes, preedit, XNStatusAttributes, status,
                     XNClientWindow, win, XNFocusWindow, win, XNDestroyCallback, &destroy, NULL );
    TRACE( "created XIC %p\n", xic );

    XFree( preedit );
    XFree( status );

    return xic;
}

/* The caller must keep the window locked while using the IC. */
XIC X11DRV_get_ic( struct x11drv_win_data *data )
{
    struct x11drv_thread_data *thread = x11drv_thread_data();

    if (!data || !data->whole_window || !thread || data->display != thread->display) return NULL;
    thread->last_xic_hwnd = data->hwnd;
    if (!data->xic && thread->xim) data->xic = xic_create( thread->xim, data->hwnd, data->whole_window );
    return data->xic;
}

static void focus_ic( struct x11drv_win_data *data )
{
    XIC xic;

    if (!data->xic_focused && (xic = X11DRV_get_ic( data )))
    {
        data->xic_focused = TRUE;
        XSetICFocus( xic );
    }
}

static void reset_ic( struct x11drv_win_data *data, BOOL complete )
{
    BOOL callbacks = x11drv_thread_data()->xim_style & XIMPreeditCallbacks;
    HIMC himc = data->xim_himc;
    XIC xic = data->xic;
    char *result;

    /* Remember the old focus so late callbacks cannot bind to another
     * child, even if focus moves back before the next key. */
    data->xim_himc = NULL;
    if (!complete && !data->preedit_text && callbacks) return;
    if (data->preedit_text)
    {
        /* IMM completes or cancels the text it already knows about. */
        free( data->xim_reset_text );
        data->xim_reset_text = data->preedit_text;
        data->preedit_text = NULL;
    }

    /* The recursive window lock protects the IC against a visual change
     * on another thread. Xlib can still run the IC destroy callback. */
    result = XmbResetIC( xic );
    if (data->xic == xic && complete)
    {
        data->xim_himc = himc;
        /* With server-side preedit there may be no composition in IMM. */
        if (result && *result && !callbacks && !data->xim_reset_text &&
            (data->xim_reset_text = get_result_string( result, strlen( result ) )))
        {
            activate_ime_layout( data );
            post_ime_update( data->xim_focus, 0, NULL, data->xim_reset_text );
        }
    }
    if (result) XFree( result );
}

BOOL xim_filter_event( struct x11drv_thread_data *thread, XEvent *event )
{
    struct x11drv_win_data *data;
    HWND focus;
    HIMC himc;

    /* Keycode zero is an XIM commit, not a new keystroke. Always let
     * Xlib process it and the XIM protocol messages. */
    if (!thread->xim || (event->type != KeyPress && event->type != KeyRelease) || !event->xkey.keycode)
        return XFilterEvent( event, None );

    if (!(focus = get_focus())) return FALSE;
    if (!(data = get_win_data( NtUserGetAncestor( focus, GA_ROOT ) ))) return FALSE;
    if (data->display != thread->display || data->whole_window != event->xkey.window)
    {
        release_win_data( data );
        return FALSE;
    }

    himc = NtUserGetThreadState( UserThreadStateDefaultImeWindow ) ? NtUserGetWindowInputContext( focus ) : NULL;
    if (event->type == KeyPress)
    {
        /* FocusIn can be ignored while a WM_STATE change is pending,
         * or the input method may have connected after FocusIn. */
        if (himc) focus_ic( data );
        /* Children share the top-level XIC, but not their compositions. */
        if (data->xim_himc && (focus != data->xim_focus || himc != data->xim_himc))
            reset_ic( data, FALSE );
        if (data->xic)
        {
            if (data->xim_reset_text) clear_reset( data );
            data->xim_focus = focus;
            data->xim_himc = himc;
        }
    }
    if (data->xim_focus != focus || data->xim_himc != himc) himc = NULL;
    release_win_data( data );
    return himc && XFilterEvent( event, None );
}

/***********************************************************************
 *      NotifyIMEStatus (X11DRV.@)
 */
void X11DRV_NotifyIMEStatus( HWND hwnd, UINT status )
{
    XIMPreeditState state = status ? XIMPreeditEnable : XIMPreeditDisable;
    struct x11drv_win_data *data;
    XVaNestedList attr;
    HWND root;
    HIMC himc;
    XIC xic;

    TRACE( "hwnd %p, status %#x\n", hwnd, status );

    if (!hwnd || !(root = NtUserGetAncestor( hwnd, GA_ROOT ))) return;
    if (status == WINE_IME_STATUS_DEACTIVATE)
    {
        /* Focus or the association has already changed. Only reset the old
         * owner, without creating an IC or disabling the input method. */
        if (!(data = get_win_data( root ))) return;
        if (data->display == thread_display() && data->xic && data->xim_focus == hwnd && data->xim_himc)
            reset_ic( data, FALSE );
        release_win_data( data );
        return;
    }

    if (hwnd != get_focus() || !NtUserGetThreadState( UserThreadStateDefaultImeWindow ) ||
        !(himc = NtUserGetWindowInputContext( hwnd ))) return;
    if (!(data = get_win_data( root ))) return;
    if (!(xic = X11DRV_get_ic( data ))) goto done;
    if (data->xim_himc && (hwnd != data->xim_focus || himc != data->xim_himc))
        reset_ic( data, FALSE );
    else if (!status && data->xim_himc)
        reset_ic( data, TRUE );
    if (!data->xic) goto done;
    data->xim_focus = hwnd;
    data->xim_himc = himc;

    if ((attr = XVaCreateNestedList( 0, XNPreeditState, state, NULL )))
    {
        XSetICValues( xic, XNPreeditAttributes, attr, NULL );
        XFree( attr );
    }

    XFlush( data->display );
done:
    release_win_data( data );
}

void xim_set_focus( HWND hwnd, BOOL focus )
{
    struct x11drv_win_data *data;

    if (!(data = get_win_data( hwnd ))) return;
    if (focus) focus_ic( data );
    else if (data->display == thread_display() && data->xic_focused)
    {
        data->xic_focused = FALSE;
        XUnsetICFocus( data->xic );
    }
    release_win_data( data );
}

/***********************************************************************
 *      SetIMECompositionRect (X11DRV.@)
 */
BOOL X11DRV_SetIMECompositionRect( HWND hwnd, RECT rect )
{
    struct x11drv_thread_data *thread = x11drv_thread_data();
    struct x11drv_win_data *data;
    XVaNestedList attr;
    XPoint xpoint;

    if (!thread || !(thread->xim_style & XIMPreeditPosition)) return FALSE;

    if (!(data = get_win_data( hwnd )) || data->display != thread->display || !data->xic)
    {
        if (data) release_win_data( data );
        return FALSE;
    }

    xpoint.x = rect.left - data->rects.visible.left;
    xpoint.y = rect.top - data->rects.visible.top;
    attr = XVaCreateNestedList( 0, XNSpotLocation, &xpoint, NULL );
    if (attr)
    {
        XSetICValues( data->xic, XNPreeditAttributes, attr, NULL );
        XFree( attr );
    }

    XFlush( data->display );
    release_win_data( data );
    return TRUE;
}
