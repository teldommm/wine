/*
 * Copyright (C) 2004 Mike Hearn, for CodeWeavers
 * Copyright (C) 2005 Robert Shearman
 * Copyright (C) 2008 Alexandre Julliard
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

#include <assert.h>
#include <math.h>
#include <stdlib.h>

#include <windows.h>
#include <ntuser.h>
#include <commctrl.h>
#include <shellapi.h>

#include <wine/debug.h>
#include <wine/list.h>

#include "explorer_private.h"
#include "resource.h"

WINE_DEFAULT_DEBUG_CHANNEL(systray);

#define TRAY_MINIMIZE_ALL 419
#define TRAY_MINIMIZE_ALL_UNDO 416

struct notify_data_icon
{
    /* data for the icon bitmap */
    UINT width;
    UINT height;
    UINT planes;
    UINT bpp;
};

struct notify_data  /* platform-independent format for NOTIFYICONDATA */
{
    LONG  hWnd;
    UINT  uID;
    UINT  uFlags;
    UINT  uCallbackMessage;
    struct notify_data_icon icon_info; /* systray icon bitmap info */
    WCHAR szTip[128];
    DWORD dwState;
    DWORD dwStateMask;
    WCHAR szInfo[256];
    union {
        UINT uTimeout;
        UINT uVersion;
    } u;
    WCHAR szInfoTitle[64];
    DWORD dwInfoFlags;
    GUID  guidItem;
    struct notify_data_icon balloon_icon_info; /* balloon icon bitmap info */
    BYTE icon_data[];
};

#define ICON_DISPLAY_HIDDEN -1
#define ICON_DISPLAY_DOCKED -2

/* an individual systray icon, unpacked from the NOTIFYICONDATA and always in unicode */
struct icon
{
    struct list    entry;
    HICON          image;    /* the image to render */
    HWND           owner;    /* the HWND passed in to the Shell_NotifyIcon call */
    HWND           window;   /* the adaptor window */
    BOOL           layered;  /* whether we are using a layered window */
    HWND           tooltip;  /* Icon tooltip */
    UINT           state;    /* state flags */
    UINT           id;       /* the unique id given by the app */
    UINT           callback_message;
    int            display;  /* index in display list, or -1 if hidden */
    WCHAR          tiptext[128]; /* Tooltip text. If empty => tooltip disabled */
    WCHAR          info_text[256];  /* info balloon text */
    WCHAR          info_title[64];  /* info balloon title */
    UINT           info_flags;      /* flags for info balloon */
    UINT           info_timeout;    /* timeout for info balloon */
    HICON          info_icon;       /* info balloon icon */
    UINT           version;         /* notify icon api version */
};

static struct list icon_list = LIST_INIT( icon_list );

struct taskbar_button
{
    struct list entry;
    HWND        hwnd;
    HWND        button;
    BOOL        active;
    BOOL        visible;
    HICON       icon;         /* small icon of the owning executable */
    HICON       big_icon;     /* its large icon, for the Windows 10 style */
    HICON       window_icon;  /* the window's own icon (not ours to destroy), when the program file has none */
    BOOL        window_icon_loaded;
    BOOL        console_checked;
    BOOL        fallback_loaded;
    HICON       console_icon; /* the command prompt's icon for a console window */
    BOOL        icon_loaded;  /* whether we tried to load the icon */
};

static struct list taskbar_buttons = LIST_INIT( taskbar_buttons );

static HWND tray_window;

static unsigned int nb_displayed;

static BOOL enable_taskbar; /* show full taskbar, with dedicated systray area */
static BOOL show_systray; /* show a standalone systray window */
static BOOL enable_dock; /* allow systray icons to be docked in the host systray */
static BOOL no_tray_items; /* hide the systray and all systray icons */

static int icon_cx, icon_cy, tray_width, tray_height;
static int start_button_width, taskbar_button_width;
static WCHAR start_label[50];

/* Windows 10 taskbar (shared drawing code from The412Banner) style */

#define TASKBAR_MAX_ROWS  3
#define CLOCK_TIMER       0x100
#define SYNC_TIMER        0x101
#define SIZE_TIMER        0x102
#define FRAMES_TIMER      0x103
#define HOVER_TIMER       0x104   /* Windows 10 style: follows the pointer over the taskbar */
#define FRAMES_DELAY      1200  /* win32u reads the frame settings at most once a second */
#define SYNC_DELAY        40
#define SIZE_POLL_DELAY   15

#define IDM_TASKBAR_LOCK  0x7001
#define IDM_TASK_MANAGER  0x7002
#define IDM_TASKBAR_ROWS  0x7010  /* + number of rows */

static BOOL  shell_initialized;     /* clock timer, tooltip and event hooks are set up */
static BOOL  show_clock = TRUE;  /* show the clock in the notification area */
static BOOL  shell_frames = TRUE;   /* Windows 10 window frames, drawn by win32u in every process */
static BOOL  shell_wallpaper = TRUE; /* Windows 10 desktop background */
static BOOL  taskbar_locked;     /* taskbar height can't be changed */
static int   taskbar_rows = 1;   /* number of rows of task buttons */
static UINT  taskbar_dpi = USER_DEFAULT_SCREEN_DPI;
static int   row_height = 30;    /* height of a single taskbar row */
static int   clock_width;        /* width of the clock text area */
static int   notify_left;        /* left edge of the notification area */
static HFONT shell_font;
static HICON default_task_icon;
static HWND  clock_tooltip;
static BOOL  start_pressed;      /* the start menu is open */
static BOOL  sizing_taskbar;     /* the taskbar height is being dragged */
static int   sizing_start_y, sizing_start_rows;
static WCHAR clock_time[32], clock_day[32], clock_date[32], clock_tip[128];

/* Windows 10 style ("win10"): the same hand painted taskbar with a flat, dark look */
#define SHELL_TEXT (shell_dark() ? RGB(255,255,255) : RGB(24,24,24))
#define WIN10_SEARCH   1
#define WIN10_DESKTOP  2
#define WIN10_BAR      (shell_dark() ? RGB(0x10,0x10,0x10) : RGB(0xf3,0xf3,0xf3))
#define WIN10_HOT      (shell_dark() ? RGB(0x33,0x33,0x33) : RGB(0xd0,0xd0,0xd0))
#define WIN10_MAX_MINIMIZED 64

static BOOL  win10_style;        /* Style "win10", otherwise Classic */
static int   win10_pressed;      /* WIN10_SEARCH or WIN10_DESKTOP while held down */
static HWND  win10_hot_button;   /* the start or task button under the pointer */
static int   win10_hot_part;     /* WIN10_SEARCH or WIN10_DESKTOP under the pointer */
static BOOL  win10_hover_timer;
#define WIN10_HOVER     (shell_dark() ? RGB(0x2a,0x2a,0x2a) : RGB(0xe0,0xe0,0xe0))
#define WIN10_HOT_HOVER (shell_dark() ? RGB(0x3d,0x3d,0x3d) : RGB(0xc0,0xc0,0xc0))
static HWND  win10_task_tooltip; /* window titles of the icon only task buttons */
static HWND  win10_minimized[WIN10_MAX_MINIMIZED];  /* minimized by Show desktop, restored next time */
static unsigned int win10_minimized_count;
static BYTE *start_glyph;        /* coverage of the Wine glass on the start button */
static int   start_glyph_size;

static POINT shell_get_icon_pos( int display );
static void shell_draw_background( HDC hdc, int dst_x, int dst_y, int x, int y, int width, int height );
static void shell_sync_taskbar_buttons(void);

static struct icon *balloon_icon;
static HWND balloon_window;
static POINT balloon_pos;

#define MIN_DISPLAYED 8
#define ICON_BORDER  2

#define BALLOON_CREATE_TIMER 1
#define BALLOON_SHOW_TIMER   2

#define BALLOON_CREATE_TIMEOUT   2000
#define BALLOON_SHOW_MIN_TIMEOUT 10000
#define BALLOON_SHOW_MAX_TIMEOUT 30000

#define WM_POPUPSYSTEMMENU  0x0313

static LRESULT WINAPI shell_traywnd_proc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam );
static LRESULT WINAPI tray_icon_wndproc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam );

static void show_icon( struct icon *icon );
static void hide_icon( struct icon *icon );
static BOOL delete_icon( struct icon *icon );

static WNDCLASSEXW shell_traywnd_class =
{
    .cbSize = sizeof(WNDCLASSEXW),
    .style = CS_DBLCLKS | CS_HREDRAW,
    .lpfnWndProc = shell_traywnd_proc,
    .hbrBackground = (HBRUSH)COLOR_WINDOW,
    .lpszClassName = L"Shell_TrayWnd",
};
static WNDCLASSEXW tray_icon_class =
{
    .cbSize = sizeof(WNDCLASSEXW),
    .style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS,
    .lpfnWndProc = tray_icon_wndproc,
    .lpszClassName = L"__wine_tray_icon",
};

static void do_hide_systray(void);
static void do_show_systray(void);

/* Retrieves icon record by owner window and ID */
static struct icon *get_icon(HWND owner, UINT id)
{
    struct icon *this;

    /* search for the icon */
    LIST_FOR_EACH_ENTRY( this, &icon_list, struct icon, entry )
        if ((this->id == id) && (this->owner == owner)) return this;

    return NULL;
}

static void init_common_controls(void)
{
    static BOOL initialized = FALSE;

    if (!initialized)
    {
        INITCOMMONCONTROLSEX init_tooltip;

        init_tooltip.dwSize = sizeof(INITCOMMONCONTROLSEX);
        init_tooltip.dwICC = ICC_TAB_CLASSES|ICC_STANDARD_CLASSES;

        InitCommonControlsEx(&init_tooltip);
        initialized = TRUE;
    }
}

/* Creates tooltip window for icon. */
static void create_tooltip(struct icon *icon)
{
    TTTOOLINFOW ti;

    init_common_controls();
    icon->tooltip = CreateWindowExW( WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_ALWAYSTIP,
                                     CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                     icon->window, NULL, NULL, NULL );

    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.lpszText = icon->tiptext;
    SendMessageW(icon->tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

static void set_balloon_position( struct icon *icon )
{
    RECT rect;
    POINT pos;

    GetWindowRect( icon->window, &rect );
    pos.x = (rect.left + rect.right) / 2;
    pos.y = (rect.top + rect.bottom) / 2;
    SendMessageW( balloon_window, TTM_TRACKPOSITION, 0, MAKELONG( pos.x, pos.y ));
}

static void update_systray_balloon_position(void)
{
    RECT rect;
    POINT pos;

    if (!balloon_icon) return;
    GetWindowRect( balloon_icon->window, &rect );
    pos.x = (rect.left + rect.right) / 2;
    pos.y = (rect.top + rect.bottom) / 2;
    if (pos.x == balloon_pos.x && pos.y == balloon_pos.y) return; /* nothing changed */
    balloon_pos = pos;
    SendMessageW( balloon_window, TTM_TRACKPOSITION, 0, MAKELONG( pos.x, pos.y ));
}

static void balloon_create_timer( struct icon *icon )
{
    TTTOOLINFOW ti;

    init_common_controls();
    balloon_window = CreateWindowExW( WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                      WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX | TTS_BALLOON | TTS_CLOSE,
                                      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                      icon->window, NULL, NULL, NULL );

    memset( &ti, 0, sizeof(ti) );
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.uFlags = TTF_TRACK | TTF_IDISHWND;
    ti.lpszText = icon->info_text;
    SendMessageW( balloon_window, TTM_ADDTOOLW, 0, (LPARAM)&ti );
    if ((icon->info_flags & NIIF_ICONMASK) == NIIF_USER)
    {
        SendMessageW( balloon_window, TTM_SETTITLEW, (WPARAM)icon->info_icon, (LPARAM)icon->info_title );
    }
    else
    {
        UINT info_flags_wparam = icon->info_flags & NIIF_ERROR;

        if (icon->info_flags & NIIF_LARGEICON)
            info_flags_wparam += TTI_ERROR;
        SendMessageW( balloon_window, TTM_SETTITLEW, info_flags_wparam, (LPARAM)icon->info_title );
    }
    balloon_icon = icon;
    balloon_pos.x = balloon_pos.y = MAXLONG;
    update_systray_balloon_position();
    SendMessageW( balloon_window, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti );
    KillTimer( icon->window, BALLOON_CREATE_TIMER );
    SetTimer( icon->window, BALLOON_SHOW_TIMER, icon->info_timeout, NULL );
}

static BOOL show_balloon( struct icon *icon )
{
    if (!show_systray) return FALSE;  /* systray has been hidden */
    if (icon->display == ICON_DISPLAY_HIDDEN) return FALSE;  /* not displayed */
    if (!icon->info_text[0]) return FALSE;  /* no balloon */
    balloon_icon = icon;
    SetTimer( icon->window, BALLOON_CREATE_TIMER, BALLOON_CREATE_TIMEOUT, NULL );
    return TRUE;
}

static void hide_balloon( struct icon *icon )
{
    if (!balloon_icon) return;
    if (balloon_window)
    {
        KillTimer( balloon_icon->window, BALLOON_SHOW_TIMER );
        DestroyWindow( balloon_window );
        balloon_window = 0;
    }
    else KillTimer( balloon_icon->window, BALLOON_CREATE_TIMER );
    balloon_icon = NULL;
}

static void show_next_balloon(void)
{
    struct icon *icon;

    LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
        if (show_balloon( icon )) break;
}

static void update_balloon( struct icon *icon )
{
    if (balloon_icon == icon)
    {
        hide_balloon( icon );
        show_balloon( icon );
    }
    else if (!balloon_icon)
    {
        show_balloon( icon );
    }
}

static void balloon_timer( struct icon *icon )
{
    icon->info_text[0] = 0;  /* clear text now that balloon has been shown */
    hide_balloon( icon );
    show_next_balloon();
}

/* Synchronize tooltip text with tooltip window */
static void update_tooltip_text(struct icon *icon)
{
    TTTOOLINFOW ti;

    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.lpszText = icon->tiptext;

    SendMessageW(icon->tooltip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

/* get the position of an icon in the stand-alone tray */
static POINT get_icon_pos( struct icon *icon )
{
    POINT pos;

    if (enable_taskbar && win10_style) return shell_get_icon_pos( icon->display );

    if (enable_taskbar)
    {
        pos.x = tray_width - icon_cx * (icon->display + 1);
        pos.y = (tray_height - icon_cy) / 2;
    }
    else
    {
        pos.x = icon_cx * icon->display;
        pos.y = 0;
    }

    return pos;
}

/* get the size of the stand-alone tray window */
static SIZE get_window_size(void)
{
    SIZE size;
    RECT rect;

    rect.left = 0;
    rect.top = 0;
    rect.right = icon_cx * max( nb_displayed, MIN_DISPLAYED );
    rect.bottom = icon_cy;
    AdjustWindowRect( &rect, WS_CAPTION, FALSE );
    size.cx = rect.right - rect.left;
    size.cy = rect.bottom - rect.top;
    return size;
}

/* synchronize tooltip position with tooltip window */
static void update_tooltip_position( struct icon *icon )
{
    TTTOOLINFOW ti;

    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.lpszText = icon->tiptext;
    SendMessageW( icon->tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti );
    if (balloon_icon == icon) set_balloon_position( icon );
}

static void paint_layered_icon( struct icon *icon )
{
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    int width = GetSystemMetrics( SM_CXSMICON );
    int height = GetSystemMetrics( SM_CYSMICON );
    BITMAPINFO *info;
    HBITMAP dib, mask;
    HDC hdc;
    RECT rc;
    SIZE size;
    POINT pos;
    int i, x, y;
    void *color_bits, *mask_bits;
    DWORD *ptr;
    BOOL has_alpha = FALSE;

    GetWindowRect( icon->window, &rc );
    size.cx = rc.right - rc.left;
    size.cy = rc.bottom - rc.top;
    pos.x = (size.cx - width) / 2;
    pos.y = (size.cy - height) / 2;

    if (!(info = calloc( 1, FIELD_OFFSET( BITMAPINFO, bmiColors[2] ) ))) return;
    info->bmiHeader.biSize = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth = size.cx;
    info->bmiHeader.biHeight = size.cy;
    info->bmiHeader.biBitCount = 32;
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biCompression = BI_RGB;

    hdc = CreateCompatibleDC( 0 );
    if (!(dib = CreateDIBSection( 0, info, DIB_RGB_COLORS, &color_bits, NULL, 0 ))) goto done;
    SelectObject( hdc, dib );
    DrawIconEx( hdc, pos.x, pos.y, icon->image, width, height, 0, 0, DI_DEFAULTSIZE | DI_NORMAL );

    /* check if the icon was drawn with an alpha channel */
    for (i = 0, ptr = color_bits; i < size.cx * size.cy; i++)
        if ((has_alpha = (ptr[i] & 0xff000000) != 0)) break;

    if (!has_alpha)
    {
        unsigned int width_bytes = (size.cx + 31) / 32 * 4;

        info->bmiHeader.biBitCount = 1;
        info->bmiColors[0].rgbRed = 0;
        info->bmiColors[0].rgbGreen = 0;
        info->bmiColors[0].rgbBlue = 0;
        info->bmiColors[0].rgbReserved = 0;
        info->bmiColors[1].rgbRed = 0xff;
        info->bmiColors[1].rgbGreen = 0xff;
        info->bmiColors[1].rgbBlue = 0xff;
        info->bmiColors[1].rgbReserved = 0;

        if (!(mask = CreateDIBSection( 0, info, DIB_RGB_COLORS, &mask_bits, NULL, 0 ))) goto done;
        memset( mask_bits, 0xff, width_bytes * size.cy );
        SelectObject( hdc, mask );
        DrawIconEx( hdc, pos.x, pos.y, icon->image, width, height, 0, 0, DI_DEFAULTSIZE | DI_MASK );

        for (y = 0, ptr = color_bits; y < size.cy; y++)
            for (x = 0; x < size.cx; x++, ptr++)
                if (!((((BYTE *)mask_bits)[y * width_bytes + x / 8] << (x % 8)) & 0x80))
                    *ptr |= 0xff000000;

        SelectObject( hdc, dib );
        DeleteObject( mask );
    }

    UpdateLayeredWindow( icon->window, 0, NULL, NULL, hdc, NULL, 0, &blend, ULW_ALPHA );
done:
    free( info );
    if (hdc) DeleteDC( hdc );
    if (dib) DeleteObject( dib );
}

static BOOL notify_owner( struct icon *icon, UINT msg, LPARAM lparam )
{
    WPARAM wp = icon->id;
    LPARAM lp = msg;

    if (icon->version >= NOTIFYICON_VERSION_4)
    {
        POINT pt = {.x = (short)LOWORD(lparam), .y = (short)HIWORD(lparam)};
        ClientToScreen( icon->window, &pt );
        wp = MAKEWPARAM( pt.x, pt.y );
        lp = MAKELPARAM( msg, icon->id );
    }

    TRACE( "relaying 0x%x\n", msg );
    if (!SendNotifyMessageW( icon->owner, icon->callback_message, wp, lp ) &&
        (GetLastError() == ERROR_INVALID_WINDOW_HANDLE))
    {
        WARN( "application window was destroyed, removing icon %u\n", icon->id );
        delete_icon( icon );
        return FALSE;
    }
    return TRUE;
}

/* window procedure for the individual tray icon window */
static LRESULT WINAPI tray_icon_wndproc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    struct icon *icon = (struct icon *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );

    TRACE( "hwnd %p, msg %#x, wparam %#Ix, lparam %#Ix\n", hwnd, msg, wparam, lparam );

    switch (msg)
    {
    case WM_NCCREATE:
    {
        /* set the icon data for the window from the data passed into CreateWindow */
        const CREATESTRUCTW *info = (const CREATESTRUCTW *)lparam;
        icon = info->lpCreateParams;
        SetWindowLongPtrW( hwnd, GWLP_USERDATA, (LONG_PTR)icon );
        break;
    }

    case WM_CLOSE:
        if (icon->display == ICON_DISPLAY_DOCKED)
        {
            TRACE( "icon %u no longer embedded\n", icon->id );
            hide_icon( icon );
            show_icon( icon );
        }
        return 0;

    case WM_CREATE:
        icon->window = hwnd;
        create_tooltip( icon );
        break;

    case WM_SIZE:
    case WM_MOVE:
        if (icon->layered) paint_layered_icon( icon );
        break;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        RECT rc;
        HDC hdc;
        int cx, cy;

        if (icon->layered) break;

        cx = GetSystemMetrics( SM_CXSMICON );
        cy = GetSystemMetrics( SM_CYSMICON );
        hdc = BeginPaint( hwnd, &ps );
        GetClientRect( hwnd, &rc );
        TRACE( "painting rect %s\n", wine_dbgstr_rect( &rc ) );
        if (win10_style && icon->display >= 0)
        {
            /* the tray window clips its children, paint the taskbar under the icon */
            POINT pt = { 0, 0 };

            MapWindowPoints( hwnd, tray_window, &pt, 1 );
            shell_draw_background( hdc, 0, 0, pt.x, pt.y, rc.right, rc.bottom );
        }
        DrawIconEx( hdc, (rc.left + rc.right - cx) / 2, (rc.top + rc.bottom - cy) / 2,
                    icon->image, cx, cy, 0, 0, DI_DEFAULTSIZE | DI_NORMAL );
        EndPaint( hwnd, &ps );
        return 0;
    }

    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    {
        MSG message = {.hwnd = hwnd, .message = msg, .wParam = wparam, .lParam = lparam};
        SendMessageW( icon->tooltip, TTM_RELAYEVENT, 0, (LPARAM)&message );
        if (!notify_owner( icon, msg, lparam )) break;
        if (icon->version > 0)
        {
            if (msg == WM_LBUTTONUP) notify_owner( icon, NIN_SELECT, lparam );
            if (msg == WM_RBUTTONUP) notify_owner( icon, WM_CONTEXTMENU, lparam );
        }
        break;
    }

    case WM_WINDOWPOSCHANGING:
        if (icon->display == ICON_DISPLAY_HIDDEN)
        {
            /* Changing the icon's parent via SetParent would activate it, stealing the focus. */
            WINDOWPOS *wp = (WINDOWPOS*)lparam;
            wp->flags |= SWP_NOACTIVATE;
        }
        break;

    case WM_WINDOWPOSCHANGED:
        update_systray_balloon_position();
        break;

    case WM_TIMER:
        switch (wparam)
        {
        case BALLOON_CREATE_TIMER: balloon_create_timer( icon ); break;
        case BALLOON_SHOW_TIMER: balloon_timer( icon ); break;
        }
        return 0;
    }

    return DefWindowProcW( hwnd, msg, wparam, lparam );
}

/* add an icon to the system tray window */
static void systray_add_icon( struct icon *icon )
{
    POINT pos;

    if (icon->display != ICON_DISPLAY_HIDDEN) return;  /* already added */

    SetWindowLongW( icon->window, GWL_STYLE, GetWindowLongW( icon->window, GWL_STYLE ) | WS_CHILD );
    SetParent( icon->window, tray_window );
    icon->display = nb_displayed++;
    pos = get_icon_pos( icon );
    SetWindowPos( icon->window, 0, pos.x, pos.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW );

    if (nb_displayed == 1 && show_systray) do_show_systray();
    TRACE( "added %u now %d icons\n", icon->id, nb_displayed );
}

/* remove an icon from the stand-alone tray */
static void systray_remove_icon( struct icon *icon )
{
    struct icon *ptr;
    POINT pos;

    if (icon->display == ICON_DISPLAY_HIDDEN) return;  /* already removed */

    assert( nb_displayed );
    LIST_FOR_EACH_ENTRY( ptr, &icon_list, struct icon, entry )
    {
        if (ptr == icon) continue;
        if (ptr->display < icon->display) continue;
        ptr->display--;
        update_tooltip_position( ptr );
        pos = get_icon_pos( ptr );
        SetWindowPos( ptr->window, 0, pos.x, pos.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER );
    }

    if (!--nb_displayed && !enable_taskbar) do_hide_systray();
    TRACE( "removed %u now %d icons\n", icon->id, nb_displayed );

    icon->display = ICON_DISPLAY_HIDDEN;
    SetParent( icon->window, GetDesktopWindow() );
    SetWindowLongW( icon->window, GWL_STYLE, GetWindowLongW( icon->window, GWL_STYLE ) & ~WS_CHILD );
}

/* make an icon visible */
static void show_icon(struct icon *icon)
{
    TRACE( "id=0x%x, hwnd=%p\n", icon->id, icon->owner );

    if (no_tray_items) return;

    if (icon->display != ICON_DISPLAY_HIDDEN) return;  /* already displayed */

    if (enable_dock)
    {
        DWORD old_exstyle = GetWindowLongW( icon->window, GWL_EXSTYLE );

        /* make sure it is layered before calling into the driver */
        SetWindowLongW( icon->window, GWL_EXSTYLE, old_exstyle | WS_EX_LAYERED );
        paint_layered_icon( icon );

        if (!NtUserMessageCall( icon->window, WINE_SYSTRAY_DOCK_INSERT, icon_cx, icon_cy,
                                icon, NtUserSystemTrayCall, FALSE ))
            SetWindowLongW( icon->window, GWL_EXSTYLE, old_exstyle );
        else
        {
            icon->display = ICON_DISPLAY_DOCKED;
            icon->layered = TRUE;
            SendMessageW( icon->window, WM_SIZE, SIZE_RESTORED, MAKELONG( icon_cx, icon_cy ) );
        }
    }
    systray_add_icon( icon );

    update_tooltip_position( icon );
    update_balloon( icon );
}

/* make an icon invisible */
static void hide_icon(struct icon *icon)
{
    TRACE( "id=0x%x, hwnd=%p\n", icon->id, icon->owner );

    if (icon->display == ICON_DISPLAY_HIDDEN) return;  /* already hidden */

    if (enable_dock && NtUserMessageCall( icon->window, WINE_SYSTRAY_DOCK_REMOVE, 0, 0,
                                          NULL, NtUserSystemTrayCall, FALSE ))
    {
        icon->display = ICON_DISPLAY_HIDDEN;
        icon->layered = FALSE;
        SetWindowLongW( icon->window, GWL_EXSTYLE, GetWindowLongW( icon->window, GWL_EXSTYLE ) & ~WS_EX_LAYERED );
    }
    ShowWindow( icon->window, SW_HIDE );
    systray_remove_icon( icon );

    update_balloon( icon );
    update_tooltip_position( icon );
}

/* Modifies an existing icon record */
static BOOL modify_icon( struct icon *icon, NOTIFYICONDATAW *nid )
{
    TRACE( "id=0x%x, hwnd=%p\n", nid->uID, nid->hWnd );

    /* demarshal the request from the NID */
    if (!icon)
    {
        WARN( "Invalid icon ID (0x%x) for HWND %p\n", nid->uID, nid->hWnd );
        return FALSE;
    }

    if (nid->uFlags & NIF_STATE)
    {
        icon->state = (icon->state & ~nid->dwStateMask) | (nid->dwState & nid->dwStateMask);
    }

    if (nid->uFlags & NIF_ICON)
    {
        if (icon->image) DestroyIcon(icon->image);
        icon->image = CopyIcon(nid->hIcon);

        if (icon->display >= 0)
            InvalidateRect( icon->window, NULL, TRUE );
        else if (icon->layered)
            paint_layered_icon( icon );
        else if (enable_dock)
            NtUserMessageCall( icon->window, WINE_SYSTRAY_DOCK_CLEAR, 0, 0,
                               NULL, NtUserSystemTrayCall, FALSE );
    }

    if (nid->uFlags & NIF_MESSAGE)
    {
        icon->callback_message = nid->uCallbackMessage;
    }
    if (nid->uFlags & NIF_TIP)
    {
        lstrcpynW( icon->tiptext, nid->szTip, ARRAY_SIZE( icon->tiptext ));
        update_tooltip_text( icon );
    }
    if (nid->uFlags & NIF_INFO && nid->cbSize >= NOTIFYICONDATAA_V2_SIZE)
    {
        lstrcpynW( icon->info_text, nid->szInfo, ARRAY_SIZE( icon->info_text ));
        lstrcpynW( icon->info_title, nid->szInfoTitle, ARRAY_SIZE( icon->info_title ));
        icon->info_flags = nid->dwInfoFlags;
        icon->info_timeout = max(min(nid->uTimeout, BALLOON_SHOW_MAX_TIMEOUT), BALLOON_SHOW_MIN_TIMEOUT);

        if (icon->info_icon) DestroyIcon( icon->info_icon );
        icon->info_icon = CopyIcon( nid->hBalloonIcon );

        update_balloon( icon );
    }
    if (icon->state & NIS_HIDDEN) hide_icon( icon );
    else show_icon( icon );
    return TRUE;
}

/* Adds a new icon record to the list */
static BOOL add_icon(NOTIFYICONDATAW *nid)
{
    struct icon  *icon;

    TRACE( "id=0x%x, hwnd=%p\n", nid->uID, nid->hWnd );

    if ((icon = get_icon(nid->hWnd, nid->uID)))
    {
        WARN( "duplicate tray icon add, buggy app?\n" );
        return FALSE;
    }

    if (!(icon = calloc( 1, sizeof(*icon) )))
    {
        ERR( "out of memory\n" );
        return FALSE;
    }

    ZeroMemory(icon, sizeof(struct icon));
    icon->id     = nid->uID;
    icon->owner  = nid->hWnd;
    icon->display = ICON_DISPLAY_HIDDEN;

    CreateWindowExW( 0, tray_icon_class.lpszClassName, NULL, WS_CLIPSIBLINGS | WS_POPUP,
                     0, 0, icon_cx, icon_cy, 0, NULL, NULL, icon );
    if (!icon->window) ERR( "Failed to create systray icon window\n" );

    list_add_tail(&icon_list, &icon->entry);

    return modify_icon( icon, nid );
}

/* Deletes tray icon window and icon record */
static BOOL delete_icon( struct icon *icon )
{
    hide_icon( icon );
    list_remove( &icon->entry );
    DestroyWindow( icon->tooltip );
    DestroyWindow( icon->window );
    DestroyIcon( icon->image );
    free( icon );
    return TRUE;
}

/* cleanup icons belonging to a window that has been destroyed */
static void cleanup_systray_window( HWND hwnd )
{
    NOTIFYICONDATAW nid = {.cbSize = sizeof(nid), .hWnd = hwnd};
    struct icon *icon, *next;

    LIST_FOR_EACH_ENTRY_SAFE( icon, next, &icon_list, struct icon, entry )
        if (icon->owner == hwnd) delete_icon( icon );

    NtUserMessageCall( hwnd, WINE_SYSTRAY_CLEANUP_ICONS, 0, 0, NULL, NtUserSystemTrayCall, FALSE );
}

/* update the taskbar buttons when something changed */
static void sync_taskbar_buttons(void)
{
    struct taskbar_button *win;
    int pos = 0, count = 0;
    int width = taskbar_button_width;
    int right = tray_width - nb_displayed * icon_cx;
    HWND foreground = GetAncestor( GetForegroundWindow(), GA_ROOTOWNER );

    if (!enable_taskbar) return;
    if (!IsWindowVisible( tray_window )) return;
    if (win10_style)
    {
        shell_sync_taskbar_buttons();
        return;
    }

    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
    {
        if (!win->hwnd)  /* start button */
        {
            SetWindowPos( win->button, 0, pos, 0, start_button_width, tray_height,
                          SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
            pos += start_button_width;
            continue;
        }
        if (win->active != (win->hwnd == foreground))
        {
            win->active = win->hwnd == foreground;
            InvalidateRect( win->button, NULL, FALSE );
        }
        win->visible = IsWindowVisible( win->hwnd ) && !GetWindow( win->hwnd, GW_OWNER );
        if (win->visible) count++;
    }

    /* shrink buttons if space is tight */
    if (count && (count * width > right - pos))
        width = max( taskbar_button_width / 4, (right - pos) / count );

    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
    {
        if (!win->hwnd) continue;  /* start button */
        if (win->visible && right - pos >= width)
        {
            SetWindowPos( win->button, 0, pos, 0, width, tray_height,
                          SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
            InvalidateRect( win->button, NULL, TRUE );
            pos += width;
        }
        else SetWindowPos( win->button, 0, 0, 0, 0, 0, SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW );
    }
}

static BOOL handle_incoming(HWND hwndSource, COPYDATASTRUCT *cds)
{
    struct icon *icon = NULL;
    const struct notify_data *data;
    const BYTE *icon_data;
    NOTIFYICONDATAW nid;
    int ret = FALSE;

    if (cds->cbData < sizeof(*data)) return FALSE;
    data = cds->lpData;
    icon_data = data->icon_data;

    nid.cbSize           = sizeof(nid);
    nid.hWnd             = LongToHandle( data->hWnd );
    nid.uID              = data->uID;
    nid.uFlags           = data->uFlags;
    nid.uCallbackMessage = data->uCallbackMessage;
    nid.hIcon            = 0;
    nid.dwState          = data->dwState;
    nid.dwStateMask      = data->dwStateMask;
    nid.uTimeout         = data->u.uTimeout;
    nid.dwInfoFlags      = data->dwInfoFlags;
    nid.guidItem         = data->guidItem;
    lstrcpyW( nid.szTip, data->szTip );
    lstrcpyW( nid.szInfo, data->szInfo );
    lstrcpyW( nid.szInfoTitle, data->szInfoTitle );
    nid.hBalloonIcon     = 0;

    /* FIXME: if statement only needed because we don't support interprocess
     * icon handles */
    if (nid.uFlags & NIF_ICON)
    {
        LONG cbMaskBits;
        LONG cbColourBits;

        cbMaskBits = (data->icon_info.width * data->icon_info.height + 15) / 16 * 2;
        cbColourBits = (data->icon_info.planes * data->icon_info.width * data->icon_info.height * data->icon_info.bpp + 15) / 16 * 2;

        if (cds->cbData < sizeof(*data) + cbMaskBits + cbColourBits)
        {
            ERR( "buffer underflow\n" );
            return FALSE;
        }
        nid.hIcon = CreateIcon(NULL, data->icon_info.width, data->icon_info.height, data->icon_info.planes, data->icon_info.bpp,
                               icon_data, icon_data + cbMaskBits);
        icon_data += cbMaskBits + cbColourBits;
    }

    if ((nid.uFlags & NIF_INFO) && (nid.dwInfoFlags & NIIF_ICONMASK) == NIIF_USER)
    {
        /* Balloon icon */
        LONG cbMaskBits;
        LONG cbColourBits;

        cbMaskBits = (data->balloon_icon_info.width * data->balloon_icon_info.height + 15) / 16 * 2;
        cbColourBits = (data->balloon_icon_info.planes * data->balloon_icon_info.width * data->balloon_icon_info.height * data->balloon_icon_info.bpp + 15) / 16 * 2;

        if (cds->cbData < ((char*)icon_data - (char*)data) + cbMaskBits + cbColourBits)
        {
            ERR( "buffer underflow\n" );
            return FALSE;
        }
        nid.hBalloonIcon = CreateIcon(NULL, data->balloon_icon_info.width, data->balloon_icon_info.height, data->balloon_icon_info.planes, data->balloon_icon_info.bpp,
                                      icon_data, icon_data + cbMaskBits);
    }
    /* try forwarding to the display driver first */
    if (cds->dwData == NIM_ADD || !(icon = get_icon( nid.hWnd, nid.uID )))
    {
        if ((ret = NtUserMessageCall( hwndSource, WINE_SYSTRAY_NOTIFY_ICON, cds->dwData, 0,
                                      &nid, NtUserSystemTrayCall, FALSE )) != -1)
            goto done;
        ret = FALSE;
    }

    switch (cds->dwData)
    {
    case NIM_ADD:
        ret = add_icon(&nid);
        break;
    case NIM_DELETE:
        if (icon) ret = delete_icon( icon );
        break;
    case NIM_MODIFY:
        if (icon) ret = modify_icon( icon, &nid );
        break;
    case NIM_SETVERSION:
        if (icon)
        {
            icon->version = nid.uVersion;
            ret = TRUE;
        }
        break;
    default:
        FIXME( "unhandled tray message: %Id\n", cds->dwData );
        break;
    }

done:
    if (nid.hIcon) DestroyIcon( nid.hIcon );
    if (nid.hBalloonIcon) DestroyIcon( nid.hBalloonIcon );
    sync_taskbar_buttons();
    return ret;
}

/* the Windows 10 style task buttons show only an icon, the title comes as a tooltip */
static void win10_add_task_tool( struct taskbar_button *win )
{
    TTTOOLINFOW ti;

    if (!win10_task_tooltip || !win->hwnd) return;
    memset( &ti, 0, sizeof(ti) );
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = tray_window;
    ti.uId = (UINT_PTR)win->button;
    ti.lpszText = LPSTR_TEXTCALLBACKW;
    SendMessageW( win10_task_tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti );
}

static void add_taskbar_button( HWND hwnd )
{
    struct taskbar_button *win;

    if (!enable_taskbar) return;

    /* ignore our own windows */
    if (hwnd)
    {
        DWORD process;
        if (!GetWindowThreadProcessId( hwnd, &process ) || process == GetCurrentProcessId()) return;
    }

    if (!(win = calloc( 1, sizeof(*win) ))) return;
    win->hwnd = hwnd;
    win->button = CreateWindowW( WC_BUTTONW, NULL, WS_CHILD | BS_OWNERDRAW,
                                 0, 0, 0, 0, tray_window, (HMENU)hwnd, 0, 0 );
    list_add_tail( &taskbar_buttons, &win->entry );
    win10_add_task_tool( win );
}

static struct taskbar_button *find_taskbar_button( HWND hwnd )
{
    struct taskbar_button *win;

    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
        if (win->hwnd == hwnd) return win;

    return NULL;
}

static void remove_taskbar_button( HWND hwnd )
{
    struct taskbar_button *win = find_taskbar_button( hwnd );

    if (!win) return;
    list_remove( &win->entry );
    if (win10_task_tooltip)
    {
        TTTOOLINFOW ti;

        memset( &ti, 0, sizeof(ti) );
        ti.cbSize = sizeof(ti);
        ti.hwnd = tray_window;
        ti.uId = (UINT_PTR)win->button;
        SendMessageW( win10_task_tooltip, TTM_DELTOOLW, 0, (LPARAM)&ti );
    }
    DestroyWindow( win->button );
    if (win->icon) DestroyIcon( win->icon );
    if (win->big_icon) DestroyIcon( win->big_icon );
    if (win->console_icon) DestroyIcon( win->console_icon );
    free( win );
}

static void shell_paint_taskbar_button( const DRAWITEMSTRUCT *dis, struct taskbar_button *win );

static void paint_taskbar_button( const DRAWITEMSTRUCT *dis )
{
    RECT rect;
    UINT flags = DC_TEXT;
    struct taskbar_button *win = find_taskbar_button( LongToHandle( dis->CtlID ));

    if (!win) return;
    if (win10_style)
    {
        shell_paint_taskbar_button( dis, win );
        return;
    }
    GetClientRect( dis->hwndItem, &rect );
    DrawFrameControl( dis->hDC, &rect, DFC_BUTTON, DFCS_BUTTONPUSH | DFCS_ADJUSTRECT |
                      ((dis->itemState & ODS_SELECTED) ? DFCS_PUSHED : 0 ));
    if (win->hwnd)
    {
        flags |= win->active ? DC_ACTIVE : DC_INBUTTON;
        DrawCaptionTempW( win->hwnd, dis->hDC, &rect, 0, 0, NULL, flags );
    }
    else  /* start button */
        DrawCaptionTempW( 0, dis->hDC, &rect, 0, 0, start_label, flags | DC_INBUTTON | DC_ICON );
}

static void click_taskbar_button( HWND button )
{
    LONG_PTR id = GetWindowLongPtrW( button, GWLP_ID );
    HWND hwnd = (HWND)id;

    if (!hwnd)  /* start button */
    {
        if (win10_style)
        {
            /* keep the button pushed while the menu is open */
            start_pressed = TRUE;
            InvalidateRect( button, NULL, FALSE );
            UpdateWindow( button );
            do_win10_startmenu( tray_window );
        }
        else do_startmenu( tray_window );
        if (win10_style)
        {
            start_pressed = FALSE;
            InvalidateRect( button, NULL, FALSE );
        }
        return;
    }

    if (IsIconic( hwnd ))
    {
        SendMessageW( hwnd, WM_SYSCOMMAND, SC_RESTORE, 0 );
        return;
    }

    if (IsWindowEnabled( hwnd ))
    {
        if (hwnd == GetForegroundWindow())
        {
            SendMessageW( hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0 );
            return;
        }
    }
    else  /* look for an enabled window owned by this one */
    {
        HWND owned = GetWindow( GetDesktopWindow(), GW_CHILD );
        while (owned && owned != hwnd)
        {
            if (IsWindowVisible( owned ) &&
                IsWindowEnabled( owned ) &&
                (GetWindow( owned, GW_OWNER ) == hwnd))
                break;
            owned = GetWindow( owned, GW_HWNDNEXT );
        }
        hwnd = owned;
    }
    if (win10_style)
    {
        /* as the Windows taskbar: the window comes up, not only active; activation alone
         * leaves it under the others on the Wayland desktop */
        HWND top = (HWND)id;

        SetWindowPos( top, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
        if (hwnd && hwnd != top)
            SetWindowPos( hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
    }
    SetForegroundWindow( hwnd );
}

static void show_taskbar_contextmenu( HWND button, LPARAM lparam )
{
    ULONG_PTR id = GetWindowLongPtrW( button, GWLP_ID );

    if (id) SendNotifyMessageW( (HWND)id, WM_POPUPSYSTEMMENU, 0, lparam );
}

/*
 * Windows 10 taskbar (shared drawing code from The412Banner)
 *
 * The taskbar, the start button, the task buttons and the notification area
 * are painted by hand so that the look doesn't depend on the current theme.
 * HKCU\Software\Wine\Explorer\Taskbar: Style ("win10" or "classic"), Rows, Locked.
 */

#define WIN10_DEFAULT_ACCENT RGB(0x33,0x33,0x33)
static COLORREF win10_accent = WIN10_DEFAULT_ACCENT;
/* ColorMode: system, light, dark. Density: compact, normal, large. */
static UINT color_mode, density = 1;
static BOOL is_app_default_wallpaper(void);

static BOOL dark_for_mode( UINT mode )
{
    COLORREF color;
    if (mode) return mode == 2;
    color = GetSysColor( COLOR_WINDOW );
    return GetRValue(color)*299 + GetGValue(color)*587 + GetBValue(color)*114 < 128000;
}

BOOL shell_dark(void)
{
    return dark_for_mode( color_mode );
}

static int CALLBACK found_font( const LOGFONTW *font, const TEXTMETRICW *tm, DWORD type, LPARAM data )
{
    *(BOOL *)data = TRUE;
    return 0;
}

const WCHAR *shell_font_face(void)
{
    static const WCHAR *face;
    if (!face)
    {
        LOGFONTW lf = {0};
        HDC dc = GetDC( NULL );
        BOOL found = FALSE;

        lf.lfCharSet = DEFAULT_CHARSET;
        lstrcpyW( lf.lfFaceName, L"Segoe UI" );
        if (dc)
        {
            EnumFontFamiliesExW( dc, &lf, found_font, (LPARAM)&found, 0 );
            ReleaseDC( NULL, dc );
        }
        face = found ? L"Segoe UI" : L"Tahoma";
    }
    return face;
}

/* the 48 accent colors of Windows 10 and a row of greys, the default first */
static const COLORREF win10_palette[56] =
{
    RGB(0xff,0xb9,0x00), RGB(0xff,0x8c,0x00), RGB(0xf7,0x63,0x0c), RGB(0xca,0x50,0x10),
    RGB(0xda,0x3b,0x01), RGB(0xef,0x69,0x50), RGB(0xd1,0x34,0x38), RGB(0xff,0x43,0x43),
    RGB(0xe7,0x48,0x56), RGB(0xe8,0x11,0x23), RGB(0xea,0x00,0x5e), RGB(0xc3,0x00,0x52),
    RGB(0xe3,0x00,0x8c), RGB(0xbf,0x00,0x77), RGB(0xc2,0x39,0xb3), RGB(0x9a,0x00,0x89),
    RGB(0x00,0x78,0xd7), RGB(0x00,0x63,0xb1), RGB(0x8e,0x8c,0xd8), RGB(0x6b,0x69,0xd6),
    RGB(0x87,0x64,0xb8), RGB(0x74,0x4d,0xa9), RGB(0xb1,0x46,0xc2), RGB(0x88,0x17,0x98),
    RGB(0x00,0x99,0xbc), RGB(0x2d,0x7d,0x9a), RGB(0x00,0xb7,0xc3), RGB(0x03,0x83,0x87),
    RGB(0x00,0xb2,0x94), RGB(0x01,0x85,0x74), RGB(0x00,0xcc,0x6a), RGB(0x10,0x89,0x3e),
    RGB(0x7a,0x75,0x74), RGB(0x5d,0x5a,0x58), RGB(0x68,0x76,0x8a), RGB(0x51,0x5c,0x6b),
    RGB(0x56,0x7c,0x73), RGB(0x48,0x68,0x60), RGB(0x49,0x82,0x05), RGB(0x10,0x7c,0x10),
    RGB(0x76,0x76,0x76), RGB(0x4c,0x4a,0x48), RGB(0x69,0x79,0x7e), RGB(0x4a,0x54,0x59),
    RGB(0x64,0x7c,0x64), RGB(0x52,0x5e,0x54), RGB(0x84,0x75,0x45), RGB(0x7e,0x73,0x5f),
    WIN10_DEFAULT_ACCENT, RGB(0x2b,0x2b,0x2b), RGB(0x3c,0x3c,0x3c), RGB(0x46,0x46,0x46),
    RGB(0x55,0x55,0x55), RGB(0x60,0x60,0x60), RGB(0x80,0x80,0x80), RGB(0x9a,0x9a,0x9a),
};

COLORREF get_accent_color(void)
{
    return win10_accent;
}

BOOL is_win10_style(void)
{
    return enable_taskbar && win10_style;
}

static int shell_scale( int size )
{
    return MulDiv( size, taskbar_dpi, USER_DEFAULT_SCREEN_DPI );
}

static int shell_band_left(void)
{
    return 2 * start_button_width;
}

static COLORREF blend_color( COLORREF c1, COLORREF c2, int num, int den )
{
    if (den <= 0) return c1;
    num = max( 0, min( num, den ));
    return RGB( GetRValue(c1) + (GetRValue(c2) - GetRValue(c1)) * num / den,
                GetGValue(c1) + (GetGValue(c2) - GetGValue(c1)) * num / den,
                GetBValue(c1) + (GetBValue(c2) - GetBValue(c1)) * num / den );
}

static void fill_solid( HDC hdc, int x, int y, int width, int height, COLORREF color )
{
    HGDIOBJ old_brush = SelectObject( hdc, GetStockObject( DC_BRUSH ));

    SetDCBrushColor( hdc, color );
    PatBlt( hdc, x, y, width, height, PATCOPY );
    SelectObject( hdc, old_brush );
}

static void fill_gradient2( HDC hdc, int x, int y, int width, int height, COLORREF top, COLORREF bottom )
{
    HGDIOBJ old_brush = SelectObject( hdc, GetStockObject( DC_BRUSH ));
    int i;

    for (i = 0; i < height; i++)
    {
        SetDCBrushColor( hdc, blend_color( top, bottom, i, max( height - 1, 1 )));
        PatBlt( hdc, x, y + i, width, 1, PATCOPY );
    }
    SelectObject( hdc, old_brush );
}

/* paint the taskbar background of the tray window area (x, y, width, height) at (dst_x, dst_y) */
static void shell_draw_background( HDC hdc, int dst_x, int dst_y, int x, int y, int width, int height )
{
    if (width > 0 && height > 0) fill_solid( hdc, dst_x, dst_y, width, height, WIN10_BAR );
}

static unsigned int shell_clock_lines( const WCHAR **lines )
{
    lines[0] = clock_time;
    if (!density && taskbar_rows == 1) return 1;
    if (taskbar_rows < 2)
    {
        /* time and date, as on Windows 10 */
        lines[1] = clock_date;
        return 2;
    }
    lines[1] = clock_day;
    lines[2] = clock_date;
    return 3;
}

static void get_clock_rect( RECT *rect )
{
    rect->right = tray_width - shell_scale( 6 );
    rect->left = rect->right - clock_width;
    rect->top = 0;
    rect->bottom = tray_height;
}

static void shell_draw_clock( HDC hdc )
{
    const WCHAR *lines[3];
    unsigned int i, count = shell_clock_lines( lines );
    HGDIOBJ old_font = SelectObject( hdc, shell_font );
    TEXTMETRICW tm;
    RECT rect, line;
    int top;

    if (!show_clock)
    {
        SelectObject( hdc, old_font );
        return;
    }
    GetTextMetricsW( hdc, &tm );
    get_clock_rect( &rect );
    top = (tray_height - (int)count * tm.tmHeight) / 2;
    SetBkMode( hdc, TRANSPARENT );
    SetTextColor( hdc, SHELL_TEXT );
    for (i = 0; i < count; i++)
    {
        SetRect( &line, rect.left, top + i * tm.tmHeight, rect.right, top + (i + 1) * tm.tmHeight );
        DrawTextW( hdc, lines[i], -1, &line, DT_SINGLELINE | DT_CENTER | DT_NOPREFIX );
    }
    SelectObject( hdc, old_font );
}

/* refresh the clock strings, returns TRUE if the width of the clock changed */
static BOOL shell_update_clock(void)
{
    const WCHAR *lines[3];
    unsigned int i, count;
    int width = 0;
    SYSTEMTIME st;
    HGDIOBJ old_font;
    SIZE size;
    HDC hdc;

    GetLocalTime( &st );
    if (!GetTimeFormatW( LOCALE_USER_DEFAULT, TIME_NOSECONDS, &st, NULL, clock_time, ARRAY_SIZE(clock_time) ))
        clock_time[0] = 0;
    if (!GetDateFormatW( LOCALE_USER_DEFAULT, 0, &st, L"dddd", clock_day, ARRAY_SIZE(clock_day) ))
        clock_day[0] = 0;
    if (!GetDateFormatW( LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, NULL, clock_date, ARRAY_SIZE(clock_date) ))
        clock_date[0] = 0;
    if (!GetDateFormatW( LOCALE_USER_DEFAULT, DATE_LONGDATE, &st, NULL, clock_tip, ARRAY_SIZE(clock_tip) ))
        clock_tip[0] = 0;

    hdc = GetDC( 0 );
    old_font = SelectObject( hdc, shell_font );
    count = shell_clock_lines( lines );
    for (i = 0; i < count; i++)
        if (GetTextExtentPoint32W( hdc, lines[i], lstrlenW( lines[i] ), &size )) width = max( width, size.cx );
    SelectObject( hdc, old_font );
    ReleaseDC( 0, hdc );

    width = show_clock ? width + shell_scale( 8 ) : 0;
    if (width == clock_width) return FALSE;
    clock_width = width;
    return TRUE;
}

static void shell_set_clock_timer(void)
{
    SYSTEMTIME st;

    GetLocalTime( &st );
    if (!show_clock || !win10_style)
    {
        KillTimer( tray_window, CLOCK_TIMER );
        return;
    }
    /* fire right after the next minute starts */
    SetTimer( tray_window, CLOCK_TIMER, (60 - st.wSecond) * 1000 - st.wMilliseconds + 50, NULL );
}

static void shell_update_clock_tooltip(void)
{
    TTTOOLINFOW ti;

    if (!clock_tooltip) return;
    memset( &ti, 0, sizeof(ti) );
    ti.cbSize = sizeof(ti);
    ti.hwnd = tray_window;
    ti.uId = 1;
    ti.lpszText = clock_tip;
    get_clock_rect( &ti.rect );
    SendMessageW( clock_tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti );
    SendMessageW( clock_tooltip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti );
}

static void shell_create_clock_tooltip(void)
{
    TTTOOLINFOW ti;

    init_common_controls();
    clock_tooltip = CreateWindowExW( WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                     CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                     tray_window, NULL, NULL, NULL );
    if (!clock_tooltip) return;
    memset( &ti, 0, sizeof(ti) );
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_SUBCLASS;
    ti.hwnd = tray_window;
    ti.uId = 1;
    ti.lpszText = clock_tip;
    get_clock_rect( &ti.rect );
    SendMessageW( clock_tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti );
}

static POINT shell_get_icon_pos( int display )
{
    int col = display / taskbar_rows, row = display % taskbar_rows;
    POINT pos;

    pos.x = tray_width - shell_scale( 6 ) - clock_width - shell_scale( 2 ) - (col + 1) * icon_cx;
    pos.y = row * row_height + (row_height - icon_cy) / 2;
    return pos;
}

/* width of the notification area, with one row of icons per taskbar row */
static int shell_notify_width(void)
{
    int cols = (nb_displayed + taskbar_rows - 1) / taskbar_rows;

    return shell_scale( 8 ) + cols * icon_cx + shell_scale( 2 ) + clock_width + shell_scale( 6 );
}

static void shell_reposition_icons(void)
{
    struct icon *icon;
    POINT pos;

    LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
    {
        if (icon->display < 0) continue;
        pos = shell_get_icon_pos( icon->display );
        SetWindowPos( icon->window, 0, pos.x, pos.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER );
        InvalidateRect( icon->window, NULL, FALSE );
        update_tooltip_position( icon );
    }
}

/* same rules as Windows: visible, and either unowned or with WS_EX_APPWINDOW */
static BOOL shell_is_task_window( HWND hwnd )
{
    DWORD ex_style;

    if (!IsWindowVisible( hwnd )) return FALSE;
    ex_style = GetWindowLongW( hwnd, GWL_EXSTYLE );
    if (ex_style & WS_EX_APPWINDOW) return TRUE;
    if (ex_style & WS_EX_TOOLWINDOW) return FALSE;
    return !GetWindow( hwnd, GW_OWNER );
}

static void shell_sync_taskbar_buttons(void)
{
    struct taskbar_button *win;
    HWND foreground = GetAncestor( GetForegroundWindow(), GA_ROOTOWNER );
    int max_width = start_button_width, min_width = shell_scale( 32 );
    int band_left, band_width, per_row, width, count = 0, index = 0, left;

    left = tray_width - shell_notify_width();
    if (left != notify_left)
    {
        notify_left = left;
        InvalidateRect( tray_window, NULL, TRUE );
    }

    band_left = shell_band_left();
    band_width = max( 0, notify_left - shell_scale( 4 ) - band_left );

    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
    {
        if (!win->hwnd)  /* start button */
        {
            SetWindowPos( win->button, 0, 0, 0, start_button_width, row_height,
                          SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
            continue;
        }
        if (win->active != (win->hwnd == foreground))
        {
            win->active = win->hwnd == foreground;
            InvalidateRect( win->button, NULL, FALSE );
        }
        win->visible = shell_is_task_window( win->hwnd );
        if (win->visible) count++;
    }

    per_row = max( 1, band_width / max_width );
    if (count > per_row * taskbar_rows)
        per_row = min( (count + taskbar_rows - 1) / taskbar_rows, max( 1, band_width / min_width ));
    width = min( max_width, band_width / per_row );

    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
    {
        if (!win->hwnd) continue;
        if (win->visible && width > 0 && index < per_row * taskbar_rows)
        {
            RECT old;
            int x = band_left + (index % per_row) * width, y = (index / per_row) * row_height;

            GetWindowRect( win->button, &old );
            MapWindowPoints( NULL, tray_window, (POINT *)&old, 2 );
            if (!IsWindowVisible( win->button ) || old.left != x || old.top != y ||
                old.right != x + width || old.bottom != y + row_height)
                SetWindowPos( win->button, 0, x, y, width, row_height,
                              SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
            index++;
        }
        else if (IsWindowVisible( win->button )) ShowWindow( win->button, SW_HIDE );
    }
    shell_update_clock_tooltip();
}

/* Wine can't draw icon handles of other processes, so use the icon of the executable */
static HICON shell_get_task_icon( struct taskbar_button *win )
{
    if (!win->icon_loaded)
    {
        WCHAR path[MAX_PATH];
        DWORD pid = 0, len = ARRAY_SIZE(path);
        HANDLE process;

        win->icon_loaded = TRUE;
        GetWindowThreadProcessId( win->hwnd, &pid );
        if ((process = OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid )))
        {
            if (QueryFullProcessImageNameW( process, 0, path, &len ) &&
                !ExtractIconExW( path, 0, &win->big_icon, &win->icon, 1 ) && win10_style)
            {
                /* no icon in the file, but blank handles came back anyway: the Windows 10 style
                 * looks further (window icon, then a fallback) instead of showing them */
                if (win->big_icon) DestroyIcon( win->big_icon );
                if (win->icon) DestroyIcon( win->icon );
                win->big_icon = win->icon = NULL;
            }
            CloseHandle( process );
        }
    }
    if (win->icon) return win->icon;
    if (!default_task_icon)
        default_task_icon = LoadImageW( 0, (const WCHAR *)IDI_APPLICATION, IMAGE_ICON,
                                        GetSystemMetrics( SM_CXSMICON ), GetSystemMetrics( SM_CYSMICON ), LR_SHARED );
    return default_task_icon;
}

/*
 * The Wine glass of the Windows 10 style start button and desktop background: drawn four times
 * larger with GDI and averaged down, so that it has smooth edges at any size. The glass, its stem
 * and its foot are solid, the wine is translucent.
 */

static void glass_point( POINT *pts, int *count, double k, double x, double y )
{
    pts[*count].x = (LONG)(x * k + 0.5);
    pts[*count].y = (LONG)(y * k + 0.5);
    (*count)++;
}

static void glass_curve( POINT *pts, int *count, double k, double x0, double y0, double x1, double y1,
                         double x2, double y2, double x3, double y3 )
{
    int i;

    for (i = 1; i <= 12; i++)
    {
        double t = i / 12.0, u = 1.0 - t;

        glass_point( pts, count, k, u * u * u * x0 + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x3,
                     u * u * u * y0 + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y3 );
    }
}

/* coverage of the glass in a size x size square, 0 to 255, free() it after use; bold draws
 * thicker lines and solid wine, for small sizes such as the start button */
static BYTE *render_wine_glass( int size, BOOL bold )
{
    BITMAPINFO info;
    int big = size * 4, count, x, y, sx, sy;
    double k = big / 64.0;
    HGDIOBJ old_bitmap, old_pen, old_brush;
    HBITMAP bitmap;
    HBRUSH brush;
    LOGBRUSH lb;
    POINT pts[40];
    DWORD *bits;
    BYTE *alpha;
    HPEN pen;
    HDC hdc;

    if (size <= 0 || !(alpha = calloc( size, size ))) return NULL;
    memset( &info, 0, sizeof(info) );
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = big;
    info.bmiHeader.biHeight = -big;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    if (!(hdc = CreateCompatibleDC( 0 )))
    {
        free( alpha );
        return NULL;
    }
    if (!(bitmap = CreateDIBSection( hdc, &info, DIB_RGB_COLORS, (void **)&bits, NULL, 0 )))
    {
        DeleteDC( hdc );
        free( alpha );
        return NULL;
    }
    old_bitmap = SelectObject( hdc, bitmap );
    memset( bits, 0, big * big * sizeof(*bits) );

    /* the wine, in the green channel */
    brush = CreateSolidBrush( RGB(0x00,0xff,0x00) );
    old_brush = SelectObject( hdc, brush );
    old_pen = SelectObject( hdc, GetStockObject( NULL_PEN ));
    count = 0;
    glass_point( pts, &count, k, 21.6, 17.5 );
    glass_point( pts, &count, k, 42.4, 17.5 );
    glass_curve( pts, &count, k, 42.4, 17.5, 41.5, 26.0, 37.2, 32.9, 32.0, 34.0 );
    glass_curve( pts, &count, k, 32.0, 34.0, 26.8, 32.9, 22.5, 26.0, 21.6, 17.5 );
    Polygon( hdc, pts, count );
    SelectObject( hdc, GetStockObject( NULL_BRUSH ));
    DeleteObject( brush );

    /* the glass, its stem and foot, in the red channel */
    lb.lbStyle = BS_SOLID;
    lb.lbColor = RGB(0xff,0x00,0x00);
    lb.lbHatch = 0;
    pen = ExtCreatePen( PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, (DWORD)((bold ? 5.6 : 3.2) * k + 0.5), &lb, 0, NULL );
    SelectObject( hdc, pen );
    count = 0;
    glass_point( pts, &count, k, 19.0, 5.0 );
    glass_point( pts, &count, k, 45.0, 5.0 );
    glass_point( pts, &count, k, 42.8, 22.0 );
    glass_curve( pts, &count, k, 42.8, 22.0, 41.5, 32.0, 36.5, 37.5, 32.0, 38.5 );
    glass_curve( pts, &count, k, 32.0, 38.5, 27.5, 37.5, 22.5, 32.0, 21.2, 22.0 );
    Polygon( hdc, pts, count );
    MoveToEx( hdc, (int)(32.0 * k), (int)(38.5 * k), NULL );
    LineTo( hdc, (int)(32.0 * k), (int)(54.0 * k) );
    MoveToEx( hdc, (int)(21.0 * k), (int)(58.5 * k), NULL );
    LineTo( hdc, (int)(43.0 * k), (int)(58.5 * k) );
    SelectObject( hdc, old_pen );
    SelectObject( hdc, old_brush );
    DeleteObject( pen );
    GdiFlush();

    for (y = 0; y < size; y++)
    {
        for (x = 0; x < size; x++)
        {
            unsigned int solid = 0, wine = 0;

            for (sy = 0; sy < 4; sy++)
            {
                const DWORD *row = bits + (y * 4 + sy) * big + x * 4;

                for (sx = 0; sx < 4; sx++)
                {
                    solid += (row[sx] >> 16) & 0xff;
                    wine += (row[sx] >> 8) & 0xff;
                }
            }
            solid /= 16;
            wine = bold ? wine / 16 : wine / 16 * 55 / 100;
            alpha[y * size + x] = max( solid, wine );
        }
    }

    SelectObject( hdc, old_bitmap );
    DeleteObject( bitmap );
    DeleteDC( hdc );
    return alpha;
}

static COLORREF blend_pixel( COLORREF dst, COLORREF src, unsigned int alpha )
{
    return RGB( GetRValue(dst) + ((int)GetRValue(src) - (int)GetRValue(dst)) * (int)alpha / 255,
                GetGValue(dst) + ((int)GetGValue(src) - (int)GetGValue(dst)) * (int)alpha / 255,
                GetBValue(dst) + ((int)GetBValue(src) - (int)GetBValue(dst)) * (int)alpha / 255 );
}

/* paint 'color' with the given coverage over what is already in the size x size square at x,y */
static void draw_coverage( HDC hdc, int x, int y, int size, const BYTE *alpha, COLORREF color )
{
    BITMAPINFO info;
    HGDIOBJ old_bitmap;
    HBITMAP bitmap;
    DWORD *bits;
    HDC mem;
    int i;

    if (!alpha || size <= 0 || !(mem = CreateCompatibleDC( hdc ))) return;
    memset( &info, 0, sizeof(info) );
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    if (!(bitmap = CreateDIBSection( mem, &info, DIB_RGB_COLORS, (void **)&bits, NULL, 0 )))
    {
        DeleteDC( mem );
        return;
    }
    old_bitmap = SelectObject( mem, bitmap );
    BitBlt( mem, 0, 0, size, size, hdc, x, y, SRCCOPY );
    GdiFlush();
    for (i = 0; i < size * size; i++)
    {
        /* DIB pixels are 0x00RRGGBB, a COLORREF is 0x00BBGGRR */
        COLORREF dst = RGB( (bits[i] >> 16) & 0xff, (bits[i] >> 8) & 0xff, bits[i] & 0xff );

        if (!alpha[i]) continue;
        dst = blend_pixel( dst, color, alpha[i] );
        bits[i] = (GetRValue(dst) << 16) | (GetGValue(dst) << 8) | GetBValue(dst);
    }
    BitBlt( hdc, x, y, size, size, mem, 0, 0, SRCCOPY );
    SelectObject( mem, old_bitmap );
    DeleteObject( bitmap );
    DeleteDC( mem );
}

/* the background of a taskbar part: lighter under the pointer, as on Windows 10 */
static COLORREF win10_part_color( BOOL down, BOOL hot )
{
    if (down) return hot ? WIN10_HOT_HOVER : WIN10_HOT;
    return hot ? WIN10_HOVER : WIN10_BAR;
}

static void win10_draw_start_button( HDC hdc, int width, int height, BOOL down, BOOL hot )
{
    int size = shell_scale( 18 + 4 * density );

    fill_solid( hdc, 0, 0, width, height, win10_part_color( down, hot ));
    if (!start_glyph || start_glyph_size != size)
    {
        free( start_glyph );
        start_glyph = render_wine_glass( size, TRUE );
        start_glyph_size = size;
    }
    draw_coverage( hdc, (width - size) / 2, (height - size) / 2, size, start_glyph, SHELL_TEXT );
}

static HICON win10_get_task_icon( struct taskbar_button *win )
{
    HICON small_icon = shell_get_task_icon( win );

    /* a console window: the command prompt's icon, as Windows shows it (the window itself
     * belongs to conhost.exe, which has none) */
    if (!win->console_checked)
    {
        WCHAR name[32], path[MAX_PATH];

        win->console_checked = TRUE;
        if (GetClassNameW( win->hwnd, name, ARRAY_SIZE(name) ) && !lstrcmpW( name, L"WineConsoleClass" ) &&
            GetSystemDirectoryW( path, MAX_PATH - 8 ))
        {
            HICON big = NULL;

            lstrcatW( path, L"\\cmd.exe" );
            if (ExtractIconExW( path, 0, &big, NULL, 1 ) && big)
            {
                if (win->console_icon) DestroyIcon( win->console_icon );
                win->console_icon = big;
            }
        }
    }
    if (win->console_icon) return win->console_icon;

    /* as the Windows taskbar: the window's own icon first, then its class icon, then the icon
     * of its program file */
    if (!win->window_icon_loaded)
    {
        DWORD_PTR icon = 0;

        win->window_icon_loaded = TRUE;
        if (!SendMessageTimeoutW( win->hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 200, &icon ) || !icon)
            SendMessageTimeoutW( win->hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 200, &icon );
        if (!icon) icon = GetClassLongPtrW( win->hwnd, GCLP_HICON );
        if (!icon) icon = GetClassLongPtrW( win->hwnd, GCLP_HICONSM );
        win->window_icon = (HICON)icon;
    }
    if (win->window_icon) return win->window_icon;
    if (win->big_icon) return win->big_icon;
    if (win->icon) return small_icon;

    /* nothing at all: the Control Panel icon for control.exe, a plain window icon for the rest,
     * never an empty button */
    if (!win->fallback_loaded)
    {
        WCHAR path[MAX_PATH];
        DWORD pid = 0, len = ARRAY_SIZE(path);
        HANDLE process;
        int id = -3;   /* IDI_SHELL_WINDOW */
        HICON big = NULL;

        win->fallback_loaded = TRUE;
        GetWindowThreadProcessId( win->hwnd, &pid );
        if ((process = OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid )))
        {
            if (QueryFullProcessImageNameW( process, 0, path, &len ))
            {
                const WCHAR *name = wcsrchr( path, '\\' );

                if (!lstrcmpiW( name ? name + 1 : path, L"control.exe" )) id = -36;  /* IDI_SHELL_CONTROL_PANEL */
            }
            CloseHandle( process );
        }
        if (ExtractIconExW( L"shell32.dll", id, &big, NULL, 1 ) && big) win->big_icon = big;
    }
    return win->big_icon ? win->big_icon : small_icon;
}

/* icon only, with a line in the accent color under it, the active window also lighter */
static void win10_draw_task_button( HDC hdc, struct taskbar_button *win, int width, int height, BOOL down,
                                    BOOL hot )
{
    COLORREF accent = blend_color( get_accent_color(), SHELL_TEXT, 4, 10 );
    int size = min( width, shell_scale( 20 + 4 * density )), bar = max( 2, shell_scale( 2 )), inset = win->active ? 0 : shell_scale( 8 );

    fill_solid( hdc, 0, 0, width, height, win10_part_color( down, hot ));
    DrawIconEx( hdc, (width - size) / 2, (height - size) / 2 - shell_scale( 1 ), win10_get_task_icon( win ),
                size, size, 0, NULL, DI_NORMAL );
    fill_solid( hdc, inset, height - bar, width - 2 * inset, bar, accent );
}

static void win10_get_search_rect( RECT *rect )
{
    SetRect( rect, start_button_width, 0, 2 * start_button_width, row_height );
}

static void win10_get_desktop_rect( RECT *rect )
{
    SetRect( rect, tray_width - shell_scale( 6 ), 0, tray_width, tray_height );
}

/* a magnifier, the search button opens the Run dialog */
static void win10_draw_search( HDC hdc )
{
    int d = shell_scale( 14 ), r = d * 3 / 8, cx, cy, ccx, ccy;
    HGDIOBJ old_pen, old_brush;
    HPEN pen;
    RECT rect;

    win10_get_search_rect( &rect );
    fill_solid( hdc, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                win10_part_color( win10_pressed == WIN10_SEARCH, win10_hot_part == WIN10_SEARCH ));
    cx = (rect.left + rect.right) / 2;
    cy = (rect.top + rect.bottom) / 2;
    ccx = cx + d / 8;
    ccy = cy - d / 8;
    pen = CreatePen( PS_SOLID, max( 1, shell_scale( 1 )), SHELL_TEXT );
    old_pen = SelectObject( hdc, pen );
    old_brush = SelectObject( hdc, GetStockObject( NULL_BRUSH ));
    Ellipse( hdc, ccx - r, ccy - r, ccx + r + 1, ccy + r + 1 );
    MoveToEx( hdc, ccx - r * 7 / 10, ccy + r * 7 / 10, NULL );
    LineTo( hdc, cx - d / 2, cy + d / 2 );
    SelectObject( hdc, old_brush );
    SelectObject( hdc, old_pen );
    DeleteObject( pen );
}

/* the thin Show desktop strip at the right end, with a line on its left */
static void win10_draw_desktop_edge( HDC hdc )
{
    RECT rect;

    win10_get_desktop_rect( &rect );
    fill_solid( hdc, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                win10_part_color( win10_pressed == WIN10_DESKTOP, win10_hot_part == WIN10_DESKTOP ));
    fill_solid( hdc, rect.left, rect.top, 1, rect.bottom - rect.top, RGB(0x5a,0x5a,0x5a) );
}

/* minimize the task windows, or restore the ones minimized by the previous click */
static void win10_show_desktop(void)
{
    struct taskbar_button *win;
    unsigned int i;

    if (win10_minimized_count)
    {
        for (i = 0; i < win10_minimized_count; i++)
            if (IsWindow( win10_minimized[i] ) && IsIconic( win10_minimized[i] ))
                PostMessageW( win10_minimized[i], WM_SYSCOMMAND, SC_RESTORE, 0 );
        win10_minimized_count = 0;
        return;
    }
    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
    {
        if (!win->hwnd || !win->visible || IsIconic( win->hwnd )) continue;
        if (win10_minimized_count < ARRAY_SIZE(win10_minimized)) win10_minimized[win10_minimized_count++] = win->hwnd;
        PostMessageW( win->hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0 );
    }
}

static int win10_hit_test( LPARAM lparam )
{
    POINT pt = { (short)LOWORD( lparam ), (short)HIWORD( lparam ) };
    RECT rect;

    if (!win10_style) return 0;
    win10_get_search_rect( &rect );
    if (PtInRect( &rect, pt )) return WIN10_SEARCH;
    win10_get_desktop_rect( &rect );
    if (PtInRect( &rect, pt )) return WIN10_DESKTOP;
    return 0;
}

static void win10_invalidate_part( int part )
{
    RECT rect;

    if (part == WIN10_SEARCH) win10_get_search_rect( &rect );
    else if (part == WIN10_DESKTOP) win10_get_desktop_rect( &rect );
    else return;
    InvalidateRect( tray_window, &rect, FALSE );
}

/* HOVER_TIMER: which taskbar part is under the pointer; the timer stops when it leaves */
static void win10_update_hover(void)
{
    HWND hot_button = 0, under;
    int hot_part = 0;
    POINT pt;

    if (win10_style && GetCursorPos( &pt ) && (under = WindowFromPoint( pt )))
    {
        if (GetParent( under ) == tray_window && under != tray_window) hot_button = under;
        else if (under == tray_window)
        {
            ScreenToClient( tray_window, &pt );
            hot_part = win10_hit_test( MAKELPARAM( pt.x, pt.y ));
        }
    }
    if (hot_button != win10_hot_button)
    {
        if (win10_hot_button) InvalidateRect( win10_hot_button, NULL, FALSE );
        if (hot_button) InvalidateRect( hot_button, NULL, FALSE );
        win10_hot_button = hot_button;
    }
    if (hot_part != win10_hot_part)
    {
        int old = win10_hot_part;

        win10_hot_part = hot_part;
        win10_invalidate_part( old );
        win10_invalidate_part( hot_part );
    }
    if (!hot_button && !hot_part && !win10_pressed)
    {
        KillTimer( tray_window, HOVER_TIMER );
        win10_hover_timer = FALSE;
    }
}

static void shell_paint_taskbar_button( const DRAWITEMSTRUCT *dis, struct taskbar_button *win )
{
    BOOL down = (dis->itemState & ODS_SELECTED) != 0;
    HGDIOBJ old_bitmap;
    HBITMAP bitmap;
    RECT rect;
    HDC hdc;

    GetClientRect( dis->hwndItem, &rect );
    if (rect.right <= 0 || rect.bottom <= 0) return;
    if (!(hdc = CreateCompatibleDC( dis->hDC ))) return;
    bitmap = CreateCompatibleBitmap( dis->hDC, rect.right, rect.bottom );
    old_bitmap = SelectObject( hdc, bitmap );

    {
        BOOL hot = dis->hwndItem == win10_hot_button;

        if (!win->hwnd) win10_draw_start_button( hdc, rect.right, rect.bottom, down || start_pressed, hot );
        else win10_draw_task_button( hdc, win, rect.right, rect.bottom, down || win->active, hot );
    }

    BitBlt( dis->hDC, 0, 0, rect.right, rect.bottom, hdc, 0, 0, SRCCOPY );
    SelectObject( hdc, old_bitmap );
    DeleteObject( bitmap );
    DeleteDC( hdc );
}

static void shell_paint_tray( HWND hwnd )
{
    PAINTSTRUCT ps;
    HGDIOBJ old_bitmap;
    HBITMAP bitmap;
    int width, height;
    HDC hdc, mem;

    hdc = BeginPaint( hwnd, &ps );
    width = ps.rcPaint.right - ps.rcPaint.left;
    height = ps.rcPaint.bottom - ps.rcPaint.top;
    if (width > 0 && height > 0 && (mem = CreateCompatibleDC( hdc )))
    {
        bitmap = CreateCompatibleBitmap( hdc, width, height );
        old_bitmap = SelectObject( mem, bitmap );
        SetWindowOrgEx( mem, ps.rcPaint.left, ps.rcPaint.top, NULL );
        shell_draw_background( mem, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.left, ps.rcPaint.top, width, height );
        if (win10_style)
        {
            win10_draw_search( mem );
            win10_draw_desktop_edge( mem );
        }
        shell_draw_clock( mem );
        BitBlt( hdc, ps.rcPaint.left, ps.rcPaint.top, width, height, mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY );
        SelectObject( mem, old_bitmap );
        DeleteObject( bitmap );
        DeleteDC( mem );
    }
    EndPaint( hwnd, &ps );
}


static void shell_update_metrics(void)
{
    static const int heights[] = {32, 40, 52};
    static const int widths[] = {40, 48, 60};
    static UINT last_density = ~0u;
    UINT dpi = GetDpiForWindow( tray_window );
    TEXTMETRICW tm = {0};
    LOGFONTW lf = {0};
    HGDIOBJ old;
    HDC dc;
    int lines;

    if (!dpi) dpi = USER_DEFAULT_SCREEN_DPI;
    if (!shell_font || dpi != taskbar_dpi || density != last_density)
    {
        HFONT font;
        taskbar_dpi = dpi;
        lf.lfHeight = -shell_scale( 11 + density );
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfWeight = FW_NORMAL;
        lstrcpyW( lf.lfFaceName, shell_font_face() );
        if ((font = CreateFontIndirectW( &lf )))
        {
            if (shell_font) DeleteObject( shell_font );
            shell_font = font;
            last_density = density;
        }
    }
    dc = GetDC( NULL );
    old = SelectObject( dc, shell_font );
    GetTextMetricsW( dc, &tm );
    SelectObject( dc, old );
    ReleaseDC( NULL, dc );
    lines = density && show_clock ? 2 : 1;
    row_height = max( shell_scale( heights[density] ), max( icon_cy + shell_scale( 6 ), lines * tm.tmHeight + shell_scale( 4 )));
    start_button_width = shell_scale( widths[density] );
    shell_update_clock();
}

static void shell_set_taskbar_rows( int rows )
{
    rows = max( 1, min( rows, TASKBAR_MAX_ROWS ));
    if (rows == taskbar_rows) return;
    taskbar_rows = rows;
    do_show_systray();
}

static void shell_save_setting( const WCHAR *name, DWORD value )
{
    HKEY hkey;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Taskbar", 0, NULL, 0,
                         KEY_SET_VALUE, NULL, &hkey, NULL )) return;
    RegSetValueExW( hkey, name, 0, REG_DWORD, (const BYTE *)&value, sizeof(value) );
    RegCloseKey( hkey );
}

static void shell_load_settings(void)
{
    WCHAR style[16];
    DWORD value, size;
    HKEY hkey;

    shell_wallpaper = is_app_default_wallpaper();
    win10_style = TRUE;  /* the Windows 10 style unless the user picked Classic */
    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Taskbar */
    if (!RegOpenKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Taskbar", 0, KEY_QUERY_VALUE, &hkey ))
    {
        size = sizeof(style);
        if (!RegGetValueW( hkey, NULL, L"Style", RRF_RT_REG_SZ, NULL, style, &size ))
        {
            if (!lstrcmpiW( style, L"classic" )) win10_style = FALSE;
        }
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"Rows", RRF_RT_REG_DWORD, NULL, &value, &size ))
            taskbar_rows = max( 1, min( (int)value, TASKBAR_MAX_ROWS ));
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"Locked", RRF_RT_REG_DWORD, NULL, &value, &size ))
            taskbar_locked = value != 0;
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"ShowClock", RRF_RT_REG_DWORD, NULL, &value, &size ))
            show_clock = value != 0;
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"Frames", RRF_RT_REG_DWORD, NULL, &value, &size ))
            shell_frames = value != 0;
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"Wallpaper", RRF_RT_REG_DWORD, NULL, &value, &size ))
            shell_wallpaper = value != 0;
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"Accent", RRF_RT_REG_DWORD, NULL, &value, &size ))
            win10_accent = value & 0xffffff;
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"ColorMode", RRF_RT_REG_DWORD, NULL, &value, &size ) && value <= 2)
            color_mode = value;
        size = sizeof(value);
        if (!RegGetValueW( hkey, NULL, L"Density", RRF_RT_REG_DWORD, NULL, &value, &size ) && value <= 2)
            density = value;
        RegCloseKey( hkey );
    }
    TRACE( "style %s rows %d locked %d\n", win10_style ? "win10" : "classic",
           taskbar_rows, taskbar_locked );
}

/*
 * Windows 10 visual style for buttons and controls.
 *
 * Only the theme settings in the registry are changed, the theme is never applied: applying it
 * would also set the system colors and metrics, which belong to the desktop theme of the host.
 * Every process loads the new theme on its next OpenThemeData(), after the WM_THEMECHANGED
 * sent here. The theme in use before is saved, to be restored for the classic style.
 */

static const WCHAR theme_manager_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\ThemeManager";
static const WCHAR * const saved_theme_values[] = { L"ThemeActive", L"DllName", L"ColorName", L"SizeName", L"LoadedBefore" };

static BOOL get_win10_theme_path( WCHAR *path, DWORD size )
{
    static const WCHAR * const locations[] =
    {
        L"%SystemRoot%\\resources\\themes\\win10\\win10.msstyles",
        L"%SystemRoot%\\system32\\win10.msstyles"
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(locations); i++)
    {
        DWORD len = ExpandEnvironmentStringsW( locations[i], path, size );
        if (len && len <= size && GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES) return TRUE;
    }
    return FALSE;
}

static BOOL get_theme_value( HKEY hkey, const WCHAR *name, WCHAR *buffer, DWORD size )
{
    size *= sizeof(WCHAR);
    return !RegGetValueW( hkey, NULL, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, NULL, buffer, &size );
}

static void set_theme_value( HKEY hkey, const WCHAR *name, const WCHAR *value )
{
    RegSetValueExW( hkey, name, 0, REG_SZ, (const BYTE *)value, (lstrlenW( value ) + 1) * sizeof(WCHAR) );
}

/* copy a value as it is, or delete it in the destination when the source has none */
static void copy_theme_value( HKEY from, HKEY to, const WCHAR *name )
{
    BYTE data[MAX_PATH * sizeof(WCHAR)];
    DWORD type, size = sizeof(data);

    if (!RegQueryValueExW( from, name, NULL, &type, data, &size ))
        RegSetValueExW( to, name, 0, type, data, size );
    else
        RegDeleteValueW( to, name );
}

/* one of our two visual styles */
static BOOL is_win10_theme( const WCHAR *dll )
{
    static const WCHAR * const names[] = { L"\\win10.msstyles" };
    int len = lstrlenW( dll );
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(names); i++)
    {
        int suffix = lstrlenW( names[i] );
        if (len >= suffix && !lstrcmpiW( dll + len - suffix, names[i] )) return TRUE;
    }
    return FALSE;
}

static BOOL CALLBACK post_theme_changed_child( HWND hwnd, LPARAM lparam )
{
    PostMessageW( hwnd, WM_THEMECHANGED, 0, 0 );
    return TRUE;
}

static BOOL CALLBACK post_theme_changed( HWND hwnd, LPARAM lparam )
{
    PostMessageW( hwnd, WM_THEMECHANGED, 0, 0 );
    EnumChildWindows( hwnd, post_theme_changed_child, 0 );
    return TRUE;
}

/* point the theme settings at the Windows 10 theme, or back at the theme used before */
static void apply_win10_controls( BOOL win10 )
{
    WCHAR dll[MAX_PATH], color[64], value[MAX_PATH], shell_path[MAX_PATH];
    BOOL active, changed = FALSE;
    HKEY theme, saved;
    unsigned int i;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, theme_manager_key, 0, NULL, 0, KEY_QUERY_VALUE | KEY_SET_VALUE,
                         NULL, &theme, NULL )) return;
    if (RegCreateKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Taskbar\\ClassicTheme", 0, NULL, 0,
                         KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &saved, NULL ))
    {
        RegCloseKey( theme );
        return;
    }

    if (!get_theme_value( theme, L"DllName", dll, ARRAY_SIZE(dll) )) dll[0] = 0;
    if (!get_theme_value( theme, L"ColorName", color, ARRAY_SIZE(color) )) color[0] = 0;
    active = get_theme_value( theme, L"ThemeActive", value, ARRAY_SIZE(value) ) && value[0] != '0';

    if (win10 && get_win10_theme_path( shell_path, ARRAY_SIZE(shell_path) ))
    {
        const WCHAR *shell_color = shell_dark() ? L"Dark" : L"Light";

        if (!active || !is_win10_theme( dll ))
        {
            /* remember the current theme, missing values included */
            for (i = 0; i < ARRAY_SIZE(saved_theme_values); i++) copy_theme_value( theme, saved, saved_theme_values[i] );
            set_theme_value( saved, L"Saved", L"1" );
            set_theme_value( theme, L"ColorName", shell_color );
            set_theme_value( theme, L"SizeName", L"NormalSize" );
            set_theme_value( theme, L"DllName", shell_path );
            /* the theme counts as loaded before, so that loading it never touches the system metrics */
            set_theme_value( theme, L"LoadedBefore", L"1" );
            set_theme_value( theme, L"ThemeActive", L"1" );
            changed = TRUE;
        }
        else if (lstrcmpiW( color, shell_color ) || lstrcmpiW( dll, shell_path ))
        {
            /* update the selected palette */
            set_theme_value( theme, L"ColorName", shell_color );
            set_theme_value( theme, L"DllName", shell_path );
            changed = TRUE;
        }
    }
    else if (!win10 && active && is_win10_theme( dll ))
    {
        if (get_theme_value( saved, L"Saved", value, ARRAY_SIZE(value) ))
        {
            /* ThemeActive (the first one) goes last */
            for (i = 1; i < ARRAY_SIZE(saved_theme_values); i++) copy_theme_value( saved, theme, saved_theme_values[i] );
            if (!get_theme_value( saved, L"ThemeActive", value, ARRAY_SIZE(value) )) lstrcpyW( value, L"0" );
        }
        else
        {
            /* nothing saved: the default Wine theme */
            ExpandEnvironmentStringsW( L"%SystemRoot%\\resources\\themes\\light\\light.msstyles", dll, ARRAY_SIZE(dll) );
            set_theme_value( theme, L"ColorName", L"Blue" );
            set_theme_value( theme, L"SizeName", L"NormalSize" );
            set_theme_value( theme, L"DllName", dll );
            lstrcpyW( value, GetFileAttributesW( dll ) != INVALID_FILE_ATTRIBUTES ? L"1" : L"0" );
            if (value[0] != '0') set_theme_value( theme, L"LoadedBefore", L"1" );
        }
        set_theme_value( theme, L"ThemeActive", value );
        changed = TRUE;
    }

    RegCloseKey( saved );
    RegCloseKey( theme );
    TRACE( "Windows 10 controls %d changed %d\n", win10, changed );
    if (changed) EnumWindows( post_theme_changed, 0 );
}

static void shell_launch_task_manager(void)
{
    WCHAR cmdline[] = L"taskmgr.exe";
    PROCESS_INFORMATION pi;
    STARTUPINFOW si;

    memset( &si, 0, sizeof(si) );
    si.cb = sizeof(si);
    if (!CreateProcessW( NULL, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi )) return;
    CloseHandle( pi.hThread );
    CloseHandle( pi.hProcess );
}

static void shell_show_taskbar_menu( HWND hwnd, LPARAM lparam )
{
    HMENU menu, size_menu;
    WCHAR str[64];
    POINT pt;
    int i, cmd;

    if (lparam == -1) GetCursorPos( &pt );
    else
    {
        pt.x = (short)LOWORD( lparam );
        pt.y = (short)HIWORD( lparam );
    }
    if (!(menu = CreatePopupMenu())) return;
    if ((size_menu = CreatePopupMenu()))
    {
        for (i = 1; i <= TASKBAR_MAX_ROWS; i++)
        {
            LoadStringW( NULL, IDS_TASKBAR_ROWS1 + i - 1, str, ARRAY_SIZE(str) );
            AppendMenuW( size_menu, MF_STRING | (i == taskbar_rows ? MF_CHECKED : 0) |
                         (taskbar_locked ? MF_GRAYED : 0), IDM_TASKBAR_ROWS + i, str );
        }
        LoadStringW( NULL, IDS_TASKBAR_SIZE, str, ARRAY_SIZE(str) );
        AppendMenuW( menu, MF_POPUP, (UINT_PTR)size_menu, str );
    }
    LoadStringW( NULL, IDS_TASK_MANAGER, str, ARRAY_SIZE(str) );
    AppendMenuW( menu, MF_STRING, IDM_TASK_MANAGER, str );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    LoadStringW( NULL, IDS_TASKBAR_LOCK, str, ARRAY_SIZE(str) );
    AppendMenuW( menu, MF_STRING | (taskbar_locked ? MF_CHECKED : 0), IDM_TASKBAR_LOCK, str );

    cmd = TrackPopupMenuEx( menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                            pt.x, pt.y, hwnd, NULL );
    DestroyMenu( menu );

    if (cmd == IDM_TASK_MANAGER) shell_launch_task_manager();
    else if (cmd == IDM_TASKBAR_LOCK)
    {
        taskbar_locked = !taskbar_locked;
        shell_save_setting( L"Locked", taskbar_locked );
        sync_taskbar_buttons();
        InvalidateRect( tray_window, NULL, TRUE );
    }
    else if (cmd > IDM_TASKBAR_ROWS && cmd <= IDM_TASKBAR_ROWS + TASKBAR_MAX_ROWS)
    {
        shell_set_taskbar_rows( cmd - IDM_TASKBAR_ROWS );
        shell_save_setting( L"Rows", taskbar_rows );
    }
}

/* dragging the taskbar up or down snaps it to a whole number of rows */
static void shell_update_sizing(void)
{
    POINT pt;
    int delta;

    GetCursorPos( &pt );
    delta = sizing_start_y - pt.y;
    if (delta >= 0) shell_set_taskbar_rows( sizing_start_rows + (delta + row_height / 2) / row_height );
    else shell_set_taskbar_rows( sizing_start_rows - (row_height / 2 - delta) / row_height );
}

static void shell_end_sizing(void)
{
    if (!sizing_taskbar) return;
    sizing_taskbar = FALSE;
    KillTimer( tray_window, SIZE_TIMER );
    shell_save_setting( L"Rows", taskbar_rows );
}

/* keep the task buttons in sync with window state and title changes */
static void CALLBACK shell_winevent_proc( HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG object_id,
                                       LONG child_id, DWORD thread, DWORD time )
{
    struct taskbar_button *button;

    if (!win10_style || !hwnd || object_id != OBJID_WINDOW || child_id != CHILDID_SELF) return;
    button = find_taskbar_button( hwnd );
    if (event != EVENT_SYSTEM_FOREGROUND && !button) return;
    if (event == EVENT_OBJECT_NAMECHANGE)
    {
        InvalidateRect( button->button, NULL, FALSE );
        return;
    }
    SetTimer( tray_window, SYNC_TIMER, SYNC_DELAY, NULL );
}

static void win10_init_tooltip(void)
{
    struct taskbar_button *win;

    if (win10_task_tooltip)
    {
        SendMessageW( win10_task_tooltip, TTM_ACTIVATE, win10_style, 0 );
        return;
    }
    if (!win10_style) return;
    init_common_controls();
    win10_task_tooltip = CreateWindowExW( WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                          CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                          tray_window, NULL, NULL, NULL );
    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry ) win10_add_task_tool( win );
}

static void shell_init_taskbar(void)
{
    const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;

    win10_init_tooltip();
    if (shell_initialized)
    {
        /* switching back from the classic style */
        if (clock_tooltip) SendMessageW( clock_tooltip, TTM_ACTIVATE, TRUE, 0 );
        shell_update_clock_tooltip();
        shell_set_clock_timer();
        return;
    }
    shell_initialized = TRUE;
    shell_create_clock_tooltip();
    shell_update_clock_tooltip();
    shell_set_clock_timer();
    SetWinEventHook( EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, shell_winevent_proc,
                     0, 0, WINEVENT_OUTOFCONTEXT );
    SetWinEventHook( EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, NULL, shell_winevent_proc, 0, 0, flags );
    SetWinEventHook( EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, NULL, shell_winevent_proc, 0, 0, flags );
    SetWinEventHook( EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, NULL, shell_winevent_proc, 0, 0, flags );
}

static int     app_default_wallpaper = -1;  /* -1: not checked yet */
static HBITMAP wallpaper_cache;
static int     wallpaper_cache_width, wallpaper_cache_height, wallpaper_cache_dark = -1;

static BOOL color_close( COLORREF c1, COLORREF c2 )
{
    return abs( GetRValue(c1) - GetRValue(c2) ) <= 3 && abs( GetGValue(c1) - GetGValue(c2) ) <= 3 &&
           abs( GetBValue(c1) - GetBValue(c2) ) <= 3;
}

/* the default wallpaper of the apps is a blue #01579b top half and #0277bd bottom half */
static BOOL is_app_default_wallpaper(void)
{
    WCHAR path[MAX_PATH];
    HBITMAP bitmap;
    BITMAP bm;
    HDC hdc;

    if (app_default_wallpaper != -1) return app_default_wallpaper;
    app_default_wallpaper = FALSE;
    if (!SystemParametersInfoW( SPI_GETDESKWALLPAPER, ARRAY_SIZE(path), path, 0 )) return FALSE;
    if (!path[0]) return TRUE;
    if (!(bitmap = LoadImageW( 0, path, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION | LR_LOADFROMFILE ))) return FALSE;
    if (GetObjectW( bitmap, sizeof(bm), &bm ) && bm.bmHeight > 4 && (hdc = CreateCompatibleDC( 0 )))
    {
        HGDIOBJ old = SelectObject( hdc, bitmap );

        app_default_wallpaper = color_close( GetPixel( hdc, 2, 2 ), RGB(0x01,0x57,0x9b) ) &&
                                color_close( GetPixel( hdc, 2, bm.bmHeight - 3 ), RGB(0x02,0x77,0xbd) );
        SelectObject( hdc, old );
        DeleteDC( hdc );
    }
    DeleteObject( bitmap );
    TRACE( "wallpaper %s is the default: %d\n", debugstr_w(path), app_default_wallpaper );
    return app_default_wallpaper;
}

static BOOL use_shell_wallpaper( BOOL win10, BOOL setting )
{
    return enable_taskbar && win10 && setting;
}

/*
 * Wine Windows 10 desktop background: a deep blue glow with light beams and the Wine glass
 * in the middle, all drawn here (no picture from Windows). Darker with dark theme colors.
 */
static COLORREF win10_wallpaper_base( double d )
{
    static const struct { double pos; COLORREF color; } stops[] =
    {
        { 0.00, RGB(0x0e,0x55,0xb3) }, { 0.38, RGB(0x08,0x33,0x7a) }, { 0.72, RGB(0x04,0x1b,0x45) },
        { 1.00, RGB(0x02,0x0c,0x22) },
    };
    unsigned int i;

    for (i = 1; i < ARRAY_SIZE(stops); i++)
        if (d <= stops[i].pos)
            return blend_color( stops[i - 1].color, stops[i].color, (int)((d - stops[i - 1].pos) * 1000),
                                (int)((stops[i].pos - stops[i - 1].pos) * 1000) );
    return stops[ARRAY_SIZE(stops) - 1].color;
}

static HBITMAP build_win10_wallpaper( HDC ref, int width, int height, BOOL dark )
{
    static const struct { double angle, center, half, strength; } beams[] =
    {
        { 64.0, 0.66, 0.065, 0.08 }, { 82.0, 0.60, 0.065, 0.11 }, { 101.0, 0.52, 0.055, 0.13 }, { 118.0, 0.41, 0.055, 0.16 },
    };
    const COLORREF beam_color = RGB(0x96,0xcd,0xff), glow_color = RGB(0x78,0xc3,0xff), glass_color = RGB(0xd8,0xec,0xff);
    double sn[ARRAY_SIZE(beams)], cs[ARRAY_SIZE(beams)], len[ARRAY_SIZE(beams)];
    int x, y, glass, gx, gy;
    BITMAPINFO info;
    HBITMAP bitmap;
    unsigned int i;
    DWORD *bits;
    BYTE *alpha;

    if (width <= 0 || height <= 0) return 0;
    memset( &info, 0, sizeof(info) );
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    if (!(bitmap = CreateDIBSection( ref, &info, DIB_RGB_COLORS, (void **)&bits, NULL, 0 ))) return 0;

    for (i = 0; i < ARRAY_SIZE(beams); i++)
    {
        /* like a CSS linear gradient: 0 degrees points up, 90 to the right */
        sn[i] = sin( beams[i].angle * 3.14159265358979 / 180.0 );
        cs[i] = cos( beams[i].angle * 3.14159265358979 / 180.0 );
        len[i] = fabs( width * sn[i] ) + fabs( height * cs[i] );
    }

    for (y = 0; y < height; y++)
    {
        for (x = 0; x < width; x++)
        {
            double dx = (x - width * 0.5) / (width * 0.5), dy = (y - height * 0.42) / (height * 0.58);
            double d = sqrt( dx * dx + dy * dy ) / sqrt( 2.0 ), gdx, gdy, g;
            COLORREF color = win10_wallpaper_base( min( d, 1.0 ));

            for (i = 0; i < ARRAY_SIZE(beams); i++)
            {
                double p = ((x - width * 0.5) * sn[i] - (y - height * 0.5) * cs[i]) / len[i] + 0.5;
                double v = 1.0 - fabs( p - beams[i].center ) / beams[i].half;

                if (v > 0) color = blend_pixel( color, beam_color, (unsigned int)(v * beams[i].strength * 255) );
            }
            gdx = (x - width * 0.5) / (width * 0.55);
            gdy = (y - height * 0.44) / (height * 0.65);
            g = 1.0 - sqrt( gdx * gdx + gdy * gdy ) / 0.62;
            if (g > 0) color = blend_pixel( color, glow_color, (unsigned int)(g * 0.5 * 255) );
            if (dark) color = blend_color( color, RGB(0,0,0), 3, 10 );
            bits[y * width + x] = (GetRValue(color) << 16) | (GetGValue(color) << 8) | GetBValue(color);
        }
    }

    glass = height * 24 / 100;
    gx = (width - glass) / 2;
    gy = height * 44 / 100 - glass / 2;
    if (glass > 0 && (alpha = render_wine_glass( glass, FALSE )))
    {
        for (y = 0; y < glass; y++)
        {
            if (gy + y < 0 || gy + y >= height) continue;
            for (x = 0; x < glass; x++)
            {
                DWORD *pixel;
                COLORREF color;

                if (gx + x < 0 || gx + x >= width || !alpha[y * glass + x]) continue;
                pixel = &bits[(gy + y) * width + gx + x];
                color = RGB( (*pixel >> 16) & 0xff, (*pixel >> 8) & 0xff, *pixel & 0xff );
                color = blend_pixel( color, glass_color, alpha[y * glass + x] * 92 / 100 );
                *pixel = (GetRValue(color) << 16) | (GetGValue(color) << 8) | GetBValue(color);
            }
        }
        free( alpha );
    }
    return bitmap;
}

/* called by the desktop window instead of PaintDesktop */
BOOL paint_shell_wallpaper( HWND hwnd, HDC hdc )
{
    BOOL dark = shell_dark();
    HGDIOBJ old;
    RECT rect;
    HDC mem;

    if (!use_shell_wallpaper( win10_style, shell_wallpaper )) return FALSE;
    GetClientRect( hwnd, &rect );
    if (!wallpaper_cache || rect.right != wallpaper_cache_width || rect.bottom != wallpaper_cache_height ||
        dark != wallpaper_cache_dark)
    {
        if (wallpaper_cache) DeleteObject( wallpaper_cache );
        wallpaper_cache = build_win10_wallpaper( hdc, rect.right, rect.bottom, dark );
        wallpaper_cache_width = rect.right;
        wallpaper_cache_height = rect.bottom;
        wallpaper_cache_dark = dark;
    }
    if (!wallpaper_cache || !(mem = CreateCompatibleDC( hdc ))) return FALSE;
    old = SelectObject( mem, wallpaper_cache );
    BitBlt( hdc, 0, 0, rect.right, rect.bottom, mem, 0, 0, SRCCOPY );
    SelectObject( mem, old );
    DeleteDC( mem );
    return TRUE;
}

/* the wallpaper setting of the desktop changed */
void reset_shell_wallpaper(void)
{
    app_default_wallpaper = -1;
    if (wallpaper_cache) DeleteObject( wallpaper_cache );
    wallpaper_cache = 0;
}

/*
 * Display Properties, opened from the desktop context menu
 */

#define IDM_DESKTOP_REFRESH     0x7101
#define IDM_DESKTOP_PROPERTIES  0x7102

struct display_settings
{
    BOOL win10;
    UINT mode, density;
    int  rows;
    BOOL locked;
    BOOL clock;
    BOOL frames;
    BOOL wallpaper;
    COLORREF accent;  /* Windows 10 style */
};

static HWND display_dialog;
static COLORREF dialog_accent;  /* the accent picked in the dialog, not applied yet */

/* only the frame is invalidated, the windows are not moved or resized */
static BOOL CALLBACK refresh_frame_proc( HWND hwnd, LPARAM lparam )
{
    if ((GetWindowLongW( hwnd, GWL_STYLE ) & (WS_CAPTION | WS_VISIBLE)) == (WS_CAPTION | WS_VISIBLE))
        RedrawWindow( hwnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE );
    return TRUE;
}

static void invalidate_taskbar(void)
{
    struct taskbar_button *win;
    struct icon *icon;

    InvalidateRect( tray_window, NULL, TRUE );
    LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
        InvalidateRect( win->button, NULL, TRUE );
    LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
    {
        POINT pos;

        if (icon->display < 0) continue;
        pos = get_icon_pos( icon );
        SetWindowPos( icon->window, 0, pos.x, pos.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER );
        InvalidateRect( icon->window, NULL, TRUE );
        update_tooltip_position( icon );
    }
}

/* switch between the Windows 10 and the classic Wine taskbar while running */
static void set_taskbar_style( BOOL win10 )
{
    DWORD style = GetWindowLongW( tray_window, GWL_STYLE );

    win10_style = win10;
    SetWindowLongW( tray_window, GWL_STYLE, win10 ? style | WS_CLIPCHILDREN : style & ~WS_CLIPCHILDREN );
    if (win10) shell_init_taskbar();
    else
    {
        KillTimer( tray_window, CLOCK_TIMER );
        KillTimer( tray_window, SYNC_TIMER );
        KillTimer( tray_window, HOVER_TIMER );
        win10_hover_timer = FALSE;
        win10_hot_button = NULL;
        win10_pressed = win10_hot_part = 0;
        if (clock_tooltip) SendMessageW( clock_tooltip, TTM_ACTIVATE, FALSE, 0 );
        if (win10_task_tooltip) SendMessageW( win10_task_tooltip, TTM_ACTIVATE, FALSE, 0 );
    }
    do_show_systray();
}

static void apply_display_settings( const struct display_settings *settings )
{
    HKEY hkey;

    density = settings->density;
    taskbar_rows = max( 1, min( settings->rows, TASKBAR_MAX_ROWS ));
    taskbar_locked = settings->locked;
    show_clock = settings->clock;

    if (!RegCreateKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Taskbar", 0, NULL, 0,
                          KEY_SET_VALUE, NULL, &hkey, NULL ))
    {
        const WCHAR *style = settings->win10 ? L"win10" : L"classic";

        RegSetValueExW( hkey, L"Style", 0, REG_SZ, (const BYTE *)style, (lstrlenW( style ) + 1) * sizeof(WCHAR) );
        RegCloseKey( hkey );
    }
    shell_save_setting( L"Density", density );
    shell_save_setting( L"Rows", taskbar_rows );
    shell_save_setting( L"Locked", taskbar_locked );
    shell_save_setting( L"ShowClock", show_clock );
    shell_save_setting( L"Frames", settings->frames );
    shell_save_setting( L"Wallpaper", settings->wallpaper );
    if (settings->win10)
    {
        if (settings->accent != win10_accent || settings->mode != color_mode)
            InvalidateRect( GetDesktopWindow(), NULL, TRUE );
        win10_accent = settings->accent;
        color_mode = settings->mode;
        shell_save_setting( L"Accent", win10_accent );
        shell_save_setting( L"ColorMode", color_mode );
    }
    /* the Windows 10 style always has its own controls, light or dark like the window colours */
    apply_win10_controls( settings->win10 );
    /* let the other processes pick up the frame style, then have every window repaint its frame */
    if (settings->frames != shell_frames || settings->frames) SetTimer( tray_window, FRAMES_TIMER, FRAMES_DELAY, NULL );
    shell_frames = settings->frames;
    if (settings->wallpaper != shell_wallpaper || settings->win10 != win10_style)
    {
        shell_wallpaper = settings->wallpaper;
        /* the desktop icons are drawn differently too */
        InvalidateRect( GetDesktopWindow(), NULL, TRUE );
    }

    if (settings->win10 != win10_style) set_taskbar_style( settings->win10 );
    else do_show_systray();
    if (win10_style) shell_set_clock_timer();
    invalidate_taskbar();
}

static void load_combo_strings( HWND combo, const UINT *ids, unsigned int count, unsigned int selection )
{
    WCHAR str[64], *src, *dst;
    unsigned int i;

    for (i = 0; i < count; i++)
    {
        LoadStringW( NULL, ids[i], str, ARRAY_SIZE(str) );
        /* the menu strings carry accelerator prefixes */
        for (src = dst = str; *src; src++) if (*src != '&') *dst++ = *src;
        *dst = 0;
        SendMessageW( combo, CB_ADDSTRING, 0, (LPARAM)str );
    }
    SendMessageW( combo, CB_SETCURSEL, selection, 0 );
}

static void get_dialog_settings( HWND dlg, struct display_settings *settings )
{
    LRESULT sel;

    /* the style list: Windows 10, Windows Classic */
    sel = SendDlgItemMessageW( dlg, IDC_DP_STYLE, CB_GETCURSEL, 0, 0 );
    settings->win10 = sel == 0;
    sel = SendDlgItemMessageW( dlg, IDC_DP_MODE, CB_GETCURSEL, 0, 0 );
    settings->mode = sel >= 0 && sel <= 2 ? sel : 0;
    sel = SendDlgItemMessageW( dlg, IDC_DP_DENSITY, CB_GETCURSEL, 0, 0 );
    settings->density = sel >= 0 && sel <= 2 ? sel : 1;
    sel = SendDlgItemMessageW( dlg, IDC_DP_ROWS, CB_GETCURSEL, 0, 0 );
    settings->rows = sel >= 0 ? sel + 1 : 1;
    settings->locked = IsDlgButtonChecked( dlg, IDC_DP_LOCK ) == BST_CHECKED;
    settings->clock = IsDlgButtonChecked( dlg, IDC_DP_CLOCK ) == BST_CHECKED;
    settings->frames = IsDlgButtonChecked( dlg, IDC_DP_FRAMES ) == BST_CHECKED;
    settings->wallpaper = IsDlgButtonChecked( dlg, IDC_DP_WALLPAPER ) == BST_CHECKED;
    settings->accent = dialog_accent;
}

static void update_dialog_state( HWND dlg )
{
    struct display_settings settings;
    UINT ids[] = { IDC_DP_FRAMES, IDC_DP_WALLPAPER, IDC_DP_ROWS, IDC_DP_LOCK,
                   IDC_DP_CLOCK, IDC_DP_ACCENT, IDC_DP_MODE, IDC_DP_DENSITY };
    unsigned int i;

    get_dialog_settings( dlg, &settings );
    for (i = 0; i < ARRAY_SIZE(ids); i++) EnableWindow( GetDlgItem( dlg, ids[i] ), settings.win10 );
    InvalidateRect( GetDlgItem( dlg, IDC_DP_PREVIEW ), NULL, FALSE );
}

/* a small desktop with the taskbar as it would look with the selected settings */
static void draw_display_preview( const DRAWITEMSTRUCT *dis, const struct display_settings *settings )
{
    int width = dis->rcItem.right - dis->rcItem.left, height = dis->rcItem.bottom - dis->rcItem.top;
    BOOL dark = dark_for_mode( settings->mode );
    int bar = max( height * (4 + settings->density) / 20, 12 ), top = height - bar, start_width = bar * 3;
    HGDIOBJ old_bitmap, old_font;
    HBITMAP bitmap;
    RECT rect;
    HDC hdc;

    if (width <= 0 || height <= 0) return;
    hdc = CreateCompatibleDC( dis->hDC );
    bitmap = CreateCompatibleBitmap( dis->hDC, width, height );
    old_bitmap = SelectObject( hdc, bitmap );
    old_font = SelectObject( hdc, shell_font ? shell_font : GetStockObject( DEFAULT_GUI_FONT ));
    SetBkMode( hdc, TRANSPARENT );

    if (use_shell_wallpaper( settings->win10, settings->wallpaper ))
    {
        HBITMAP background = build_win10_wallpaper( hdc, width, top, dark );
        HDC background_dc = CreateCompatibleDC( hdc );
        HGDIOBJ old_background = SelectObject( background_dc, background );

        BitBlt( hdc, 0, 0, width, top, background_dc, 0, 0, SRCCOPY );
        SelectObject( background_dc, old_background );
        DeleteDC( background_dc );
        DeleteObject( background );
    }
    else fill_gradient2( hdc, 0, 0, width, top, RGB(0x3a,0x6e,0xd6), RGB(0x6a,0xa2,0xf0) );

    /* a small window with the selected title bar (the frames themselves are drawn by win32u) */
    {
        int wx = width * 3 / 10, wy = max( 4, top / 6 ), ww = width * 2 / 5, wh = top - wy - 4;
        int cap = max( bar - 2, 10 ), button = cap - 4;

        if (wh > cap + 6)
        {
            if (settings->win10 && settings->frames)
            {
                /* flat title bar, a thin border in the accent color */
                COLORREF back = dark ? RGB(0x20,0x20,0x20) : RGB(0xff,0xff,0xff);

                fill_solid( hdc, wx, wy, ww, wh, settings->accent );
                fill_solid( hdc, wx + 1, wy + 1, ww - 2, wh - 2, back );
                fill_solid( hdc, wx + 1, wy + cap, ww - 2, wh - cap - 1, GetSysColor( COLOR_BTNFACE ));
                fill_solid( hdc, wx + ww - button - 6, wy + cap / 2, button * 2 / 3, 1,
                            dark ? RGB(0xff,0xff,0xff) : RGB(0x00,0x00,0x00) );
                SetTextColor( hdc, dark ? RGB(0xff,0xff,0xff) : RGB(0x00,0x00,0x00) );
            }
            else
            {
                fill_solid( hdc, wx, wy, ww, wh, GetSysColor( COLOR_ACTIVEBORDER ));
                fill_solid( hdc, wx + 2, wy + 2, ww - 4, cap - 2, GetSysColor( COLOR_ACTIVECAPTION ));
                fill_solid( hdc, wx + 2, wy + cap, ww - 4, wh - cap - 2, GetSysColor( COLOR_BTNFACE ));
                SetRect( &rect, wx + ww - button - 4, wy + 3, wx + ww - 4, wy + 3 + button - 1 );
                DrawFrameControl( hdc, &rect, DFC_CAPTION, DFCS_CAPTIONCLOSE );
                SetTextColor( hdc, GetSysColor( COLOR_CAPTIONTEXT ));
            }
            SetRect( &rect, wx + 6, wy, wx + ww - button - 6, wy + cap );
            DrawTextW( hdc, L"Wine", -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX );
        }
    }

    if (settings->win10)
    {
        COLORREF accent = blend_color( settings->accent, dark ? RGB(255,255,255) : RGB(24,24,24), 4, 10 );
        int glyph = max( bar * 2 / 3, 6 );
        BYTE *alpha;

        fill_solid( hdc, 0, top, width, bar, dark ? RGB(16,16,16) : RGB(243,243,243) );
        if ((alpha = render_wine_glass( glyph, TRUE )))
        {
            draw_coverage( hdc, (bar * 3 / 2 - glyph) / 2, top + (bar - glyph) / 2, glyph, alpha, dark ? RGB(255,255,255) : RGB(24,24,24) );
            free( alpha );
        }
        /* one running program */
        fill_solid( hdc, bar * 3, top, bar * 3 / 2, bar, dark ? RGB(51,51,51) : RGB(208,208,208) );
        fill_solid( hdc, bar * 3, height - 2, bar * 3 / 2, 2, accent );
        if (settings->clock)
        {
            SetTextColor( hdc, dark ? RGB(255,255,255) : RGB(24,24,24) );
            SetRect( &rect, width - bar * 3, top, width, height );
            DrawTextW( hdc, clock_time, -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX );
        }
    }
    else
    {
        fill_solid( hdc, 0, top, width, bar, GetSysColor( COLOR_BTNFACE ));
        SetRect( &rect, 2, top + 2, start_width, height - 2 );
        DrawFrameControl( hdc, &rect, DFC_BUTTON, DFCS_BUTTONPUSH );
        SetTextColor( hdc, GetSysColor( COLOR_BTNTEXT ));
        DrawTextW( hdc, L"Start", -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX );
    }

    BitBlt( dis->hDC, dis->rcItem.left, dis->rcItem.top, width, height, hdc, 0, 0, SRCCOPY );
    SelectObject( hdc, old_font );
    SelectObject( hdc, old_bitmap );
    DeleteObject( bitmap );
    DeleteDC( hdc );
}

/* the accent button of Display Properties: a swatch of the color */
static void draw_accent_button( const DRAWITEMSTRUCT *dis, COLORREF accent )
{
    RECT rect = dis->rcItem;
    HBRUSH brush;

    DrawFrameControl( dis->hDC, &rect, DFC_BUTTON, DFCS_BUTTONPUSH | ((dis->itemState & ODS_SELECTED) ? DFCS_PUSHED : 0) );
    InflateRect( &rect, -4, -4 );
    if ((brush = CreateSolidBrush( (dis->itemState & ODS_DISABLED) ? GetSysColor( COLOR_BTNSHADOW ) : accent )))
    {
        FillRect( dis->hDC, &rect, brush );
        DeleteObject( brush );
    }
    FrameRect( dis->hDC, &rect, GetSysColorBrush( COLOR_WINDOWFRAME ));
    if (dis->itemState & ODS_FOCUS)
    {
        InflateRect( &rect, 2, 2 );
        DrawFocusRect( dis->hDC, &rect );
    }
}

#define ACCENT_COLUMNS 8

static BOOL get_accent_cell( HWND grid, int index, RECT *rect )
{
    RECT client;
    int cw, ch;

    GetClientRect( grid, &client );
    cw = client.right / ACCENT_COLUMNS;
    ch = client.bottom / (ARRAY_SIZE(win10_palette) / ACCENT_COLUMNS);
    if (index < 0 || index >= (int)ARRAY_SIZE(win10_palette) || cw <= 0 || ch <= 0) return FALSE;
    SetRect( rect, (index % ACCENT_COLUMNS) * cw, (index / ACCENT_COLUMNS) * ch,
             (index % ACCENT_COLUMNS + 1) * cw, (index / ACCENT_COLUMNS + 1) * ch );
    return TRUE;
}

static void draw_accent_grid( const DRAWITEMSTRUCT *dis, COLORREF selected )
{
    int i, edge = max( 2, shell_scale( 2 ));
    HBRUSH brush;
    RECT rect;

    FillRect( dis->hDC, &dis->rcItem, GetSysColorBrush( COLOR_BTNFACE ));
    for (i = 0; i < (int)ARRAY_SIZE(win10_palette); i++)
    {
        if (!get_accent_cell( dis->hwndItem, i, &rect )) continue;
        if (win10_palette[i] == selected)
        {
            if ((brush = CreateSolidBrush( GetSysColor( COLOR_WINDOWTEXT ))))
            {
                FillRect( dis->hDC, &rect, brush );
                DeleteObject( brush );
            }
        }
        InflateRect( &rect, -edge, -edge );
        if ((brush = CreateSolidBrush( win10_palette[i] )))
        {
            FillRect( dis->hDC, &rect, brush );
            DeleteObject( brush );
        }
    }
}

/* a grid of swatches; lparam points to the color, which is changed on OK */
static INT_PTR CALLBACK accent_colors_proc( HWND dlg, UINT msg, WPARAM wparam, LPARAM lparam )
{
    static COLORREF *result, selected;
    HWND grid = GetDlgItem( dlg, IDC_AC_GRID );
    POINT pt;
    RECT rect;
    int i;

    switch (msg)
    {
    case WM_INITDIALOG:
        result = (COLORREF *)lparam;
        selected = *result;
        return TRUE;

    case WM_DRAWITEM:
        if (wparam != IDC_AC_GRID) break;
        draw_accent_grid( (const DRAWITEMSTRUCT *)lparam, selected );
        return TRUE;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        pt.x = (short)LOWORD( lparam );
        pt.y = (short)HIWORD( lparam );
        MapWindowPoints( dlg, grid, &pt, 1 );
        for (i = 0; get_accent_cell( grid, i, &rect ); i++)
        {
            if (!PtInRect( &rect, pt )) continue;
            selected = win10_palette[i];
            InvalidateRect( grid, NULL, FALSE );
            if (msg == WM_LBUTTONDBLCLK)
            {
                *result = selected;
                EndDialog( dlg, IDOK );
            }
            break;
        }
        return TRUE;

    case WM_COMMAND:
        if (LOWORD( wparam ) == IDOK) *result = selected;
        if (LOWORD( wparam ) == IDOK || LOWORD( wparam ) == IDCANCEL) EndDialog( dlg, LOWORD( wparam ));
        return TRUE;
    }
    return FALSE;
}

static INT_PTR CALLBACK display_properties_proc( HWND dlg, UINT msg, WPARAM wparam, LPARAM lparam )
{
    static const UINT style_ids[] = { IDS_DP_STYLE_WIN10, IDS_DP_STYLE_CLASSIC };
    static const UINT mode_ids[] = { IDS_MODE_SYSTEM, IDS_MODE_LIGHT, IDS_MODE_DARK };
    static const UINT density_ids[] = { IDS_COMPACT, IDS_STANDARD, IDS_LARGE };
    static const UINT rows_ids[] = { IDS_TASKBAR_ROWS1, IDS_TASKBAR_ROWS2, IDS_TASKBAR_ROWS3 };
    struct display_settings settings;

    switch (msg)
    {
    case WM_INITDIALOG:
        display_dialog = dlg;
        /* opened from the desktop, whose window never takes the foreground: take it, as on Windows */
        SetForegroundWindow( dlg );
        load_combo_strings( GetDlgItem( dlg, IDC_DP_STYLE ), style_ids, ARRAY_SIZE(style_ids),
                            win10_style ? 0 : 1 );
        load_combo_strings( GetDlgItem( dlg, IDC_DP_ROWS ), rows_ids, ARRAY_SIZE(rows_ids), taskbar_rows - 1 );
        CheckDlgButton( dlg, IDC_DP_LOCK, taskbar_locked ? BST_CHECKED : BST_UNCHECKED );
        CheckDlgButton( dlg, IDC_DP_CLOCK, show_clock ? BST_CHECKED : BST_UNCHECKED );
        CheckDlgButton( dlg, IDC_DP_FRAMES, shell_frames ? BST_CHECKED : BST_UNCHECKED );
        CheckDlgButton( dlg, IDC_DP_WALLPAPER, shell_wallpaper ? BST_CHECKED : BST_UNCHECKED );
        load_combo_strings( GetDlgItem( dlg, IDC_DP_MODE ), mode_ids, ARRAY_SIZE(mode_ids), color_mode );
        load_combo_strings( GetDlgItem( dlg, IDC_DP_DENSITY ), density_ids, ARRAY_SIZE(density_ids), density );
        dialog_accent = win10_accent;
        update_dialog_state( dlg );
        return TRUE;

    case WM_DRAWITEM:
        if (wparam == IDC_DP_ACCENT)
        {
            draw_accent_button( (const DRAWITEMSTRUCT *)lparam, dialog_accent );
            return TRUE;
        }
        if (wparam != IDC_DP_PREVIEW) break;
        get_dialog_settings( dlg, &settings );
        draw_display_preview( (const DRAWITEMSTRUCT *)lparam, &settings );
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD( wparam ))
        {
        case IDC_DP_STYLE:
        case IDC_DP_MODE:
        case IDC_DP_DENSITY:
        case IDC_DP_ROWS:
            if (HIWORD( wparam ) == CBN_SELCHANGE) update_dialog_state( dlg );
            break;
        case IDC_DP_LOCK:
        case IDC_DP_CLOCK:
        case IDC_DP_FRAMES:
        case IDC_DP_WALLPAPER:
            update_dialog_state( dlg );
            break;
        case IDC_DP_ACCENT:
            if (DialogBoxParamW( GetModuleHandleW( NULL ), MAKEINTRESOURCEW( IDD_ACCENT_COLORS ), dlg,
                                 accent_colors_proc, (LPARAM)&dialog_accent ) == IDOK)
                update_dialog_state( dlg );
            break;
        case IDC_DP_APPLY:
        case IDOK:
            get_dialog_settings( dlg, &settings );
            apply_display_settings( &settings );
            if (LOWORD( wparam ) == IDOK) EndDialog( dlg, IDOK );
            break;
        case IDCANCEL:
            EndDialog( dlg, IDCANCEL );
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void show_display_properties( HWND owner )
{
    if (display_dialog)  /* already open */
    {
        SetForegroundWindow( display_dialog );
        return;
    }
    init_common_controls();
    /* no owner: a dialog owned by the desktop window would disable it, and since a window whose
     * parent is the desktop doesn't get an owner, EndDialog would never enable it again */
    DialogBoxParamW( GetModuleHandleW( NULL ), MAKEINTRESOURCEW( IDD_DISPLAY_PROPERTIES ), NULL,
                     display_properties_proc, 0 );
    display_dialog = 0;
    if (owner && !IsWindowEnabled( owner )) EnableWindow( owner, TRUE );
}

/* Settings in the Windows 10 style start menu */
void show_theme_settings(void)
{
    show_display_properties( NULL );
}

/* right click on the desktop */
void show_desktop_menu( HWND hwnd, LPARAM lparam )
{
    WCHAR str[64];
    HMENU menu;
    POINT pt;
    int cmd;

    if (!enable_taskbar || !tray_window) return;
    pt.x = (short)LOWORD( lparam );
    pt.y = (short)HIWORD( lparam );
    ClientToScreen( hwnd, &pt );
    if (!(menu = CreatePopupMenu())) return;
    LoadStringW( NULL, IDS_DESKTOP_REFRESH, str, ARRAY_SIZE(str) );
    AppendMenuW( menu, MF_STRING, IDM_DESKTOP_REFRESH, str );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    LoadStringW( NULL, IDS_DESKTOP_PROPERTIES, str, ARRAY_SIZE(str) );
    AppendMenuW( menu, MF_STRING, IDM_DESKTOP_PROPERTIES, str );
    cmd = TrackPopupMenuEx( menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN, pt.x, pt.y, hwnd, NULL );
    DestroyMenu( menu );

    if (cmd == IDM_DESKTOP_REFRESH) InvalidateRect( hwnd, NULL, TRUE );
    else if (cmd == IDM_DESKTOP_PROPERTIES) show_display_properties( hwnd );
}

static void do_hide_systray(void)
{
    ShowWindow( tray_window, SW_HIDE );
}

static void do_show_systray(void)
{
    SIZE size;
    NONCLIENTMETRICSW ncm;
    HFONT font;
    HDC hdc;

    if (!enable_taskbar)
    {
        size = get_window_size();
        SetWindowPos( tray_window, 0, 0, 0, size.cx, size.cy, SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW );
        return;
    }

    if (win10_style)
    {
        shell_update_metrics();
        tray_width = GetSystemMetrics( SM_CXSCREEN );
        tray_height = taskbar_rows * row_height;
        notify_left = -1;
        SetWindowPos( tray_window, 0, 0, GetSystemMetrics( SM_CYSCREEN ) - tray_height,
                      tray_width, tray_height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
        shell_reposition_icons();
        sync_taskbar_buttons();
        InvalidateRect( tray_window, NULL, TRUE );
        return;
    }

    hdc = GetDC( 0 );

    ncm.cbSize = sizeof(NONCLIENTMETRICSW);
    SystemParametersInfoW( SPI_GETNONCLIENTMETRICS, sizeof(NONCLIENTMETRICSW), &ncm, 0 );
    font = CreateFontIndirectW( &ncm.lfCaptionFont );
    /* FIXME: Implement BCM_GETIDEALSIZE and use that instead. */
    SelectObject( hdc, font );
    GetTextExtentPointA( hdc, "abcdefghijklmnopqrstuvwxyz", 26, &size );
    taskbar_button_width = size.cx;
    GetTextExtentPointW( hdc, start_label, lstrlenW(start_label), &size );
    /* add some margins (FIXME) */
    size.cx += 12 + GetSystemMetrics( SM_CXSMICON );
    size.cy += 4;
    ReleaseDC( 0, hdc );
    DeleteObject( font );

    tray_width = GetSystemMetrics( SM_CXSCREEN );
    tray_height = max( icon_cy, size.cy );
    start_button_width = size.cx;
    SetWindowPos( tray_window, 0, 0, GetSystemMetrics( SM_CYSCREEN ) - tray_height,
                  tray_width, tray_height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
    sync_taskbar_buttons();
}

static LRESULT WINAPI shell_traywnd_proc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    switch (msg)
    {
    case WM_COPYDATA:
        return handle_incoming((HWND)wparam, (COPYDATASTRUCT *)lparam);

    case WM_SYSCOLORCHANGE:
        if (win10_style && !color_mode)
        {
            apply_win10_controls( TRUE );
            InvalidateRect( GetDesktopWindow(), NULL, TRUE );
            invalidate_taskbar();
            SetTimer( hwnd, FRAMES_TIMER, FRAMES_DELAY, NULL );
        }
        break;

    case WM_DISPLAYCHANGE:
        if (!show_systray) do_hide_systray();
        else if (!nb_displayed && !enable_taskbar) do_hide_systray();
        else do_show_systray();
        break;

    case WM_WINDOWPOSCHANGING:
    {
        WINDOWPOS *p = (WINDOWPOS *)lparam;

        if (p->flags & SWP_SHOWWINDOW && (!show_systray || !nb_displayed) && !enable_taskbar)
        {
            TRACE( "WM_WINDOWPOSCHANGING clearing SWP_SHOWWINDOW.\n" );
            p->flags &= ~SWP_SHOWWINDOW;
        }
        break;
    }

    case WM_MOVE:
        update_systray_balloon_position();
        break;

    case WM_CLOSE:
        /* don't destroy the tray window, just hide it */
        ShowWindow( hwnd, SW_HIDE );
        hide_balloon( balloon_icon );
        show_systray = FALSE;
        return 0;

    case WM_DRAWITEM:
        paint_taskbar_button( (const DRAWITEMSTRUCT *)lparam );
        break;

    case WM_PAINT:
        if (!win10_style) return DefWindowProcW( hwnd, msg, wparam, lparam );
        shell_paint_tray( hwnd );
        break;

    case WM_ERASEBKGND:
        if (!win10_style) return DefWindowProcW( hwnd, msg, wparam, lparam );
        return 1;

    case WM_CTLCOLORBTN:
        /* the owner drawn buttons paint their whole area */
        if (!win10_style) return DefWindowProcW( hwnd, msg, wparam, lparam );
        return (LRESULT)GetStockObject( NULL_BRUSH );

    case WM_TIMER:
        switch (wparam)
        {
        case HOVER_TIMER:
            win10_update_hover();
            break;
        case CLOCK_TIMER:
            if (shell_update_clock())
            {
                shell_reposition_icons();
                sync_taskbar_buttons();
                InvalidateRect( hwnd, NULL, TRUE );
            }
            else
            {
                RECT rect;

                get_clock_rect( &rect );
                InvalidateRect( hwnd, &rect, TRUE );
                shell_update_clock_tooltip();
            }
            shell_set_clock_timer();
            break;
        case SYNC_TIMER:
            KillTimer( hwnd, SYNC_TIMER );
            sync_taskbar_buttons();
            break;
        case FRAMES_TIMER:
            KillTimer( hwnd, FRAMES_TIMER );
            EnumWindows( refresh_frame_proc, 0 );
            break;
        case SIZE_TIMER:
            /* poll, the taskbar never takes the foreground so it can't rely on the capture */
            shell_update_sizing();
            if (!(GetAsyncKeyState( VK_LBUTTON ) & 0x8000)) shell_end_sizing();
            break;
        default:
            return DefWindowProcW( hwnd, msg, wparam, lparam );
        }
        break;

    case WM_LBUTTONDOWN:
        if ((win10_pressed = win10_hit_test( lparam )))
        {
            SetCapture( hwnd );
            win10_invalidate_part( win10_pressed );
            break;
        }
        if (win10_style && !taskbar_locked)
        {
            POINT pt;

            GetCursorPos( &pt );
            sizing_taskbar = TRUE;
            sizing_start_y = pt.y;
            sizing_start_rows = taskbar_rows;
            SetTimer( hwnd, SIZE_TIMER, SIZE_POLL_DELAY, NULL );
            break;
        }
        return DefWindowProcW( hwnd, msg, wparam, lparam );

    case WM_MOUSEMOVE:
        if (sizing_taskbar) shell_update_sizing();
        return DefWindowProcW( hwnd, msg, wparam, lparam );

    case WM_LBUTTONUP:
        if (win10_pressed)
        {
            int part = win10_pressed;

            win10_pressed = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            win10_invalidate_part( part );
            if (win10_hit_test( lparam ) != part) break;
            if (part == WIN10_SEARCH) do_run_dialog();
            else win10_show_desktop();
            break;
        }
        if (sizing_taskbar)
        {
            shell_update_sizing();
            shell_end_sizing();
            break;
        }
        return DefWindowProcW( hwnd, msg, wparam, lparam );

    case WM_CAPTURECHANGED:
        if (win10_pressed && (HWND)lparam != hwnd)
        {
            win10_invalidate_part( win10_pressed );
            win10_pressed = 0;
        }
        return DefWindowProcW( hwnd, msg, wparam, lparam );

    case WM_NOTIFY:
    {
        NMHDR *hdr = (NMHDR *)lparam;

        if (win10_task_tooltip && hdr->hwndFrom == win10_task_tooltip && hdr->code == TTN_GETDISPINFOW)
        {
            static WCHAR title[256];
            NMTTDISPINFOW *info = (NMTTDISPINFOW *)lparam;
            struct taskbar_button *win;

            title[0] = 0;
            LIST_FOR_EACH_ENTRY( win, &taskbar_buttons, struct taskbar_button, entry )
                if ((UINT_PTR)win->button == hdr->idFrom && win->hwnd)
                    InternalGetWindowText( win->hwnd, title, ARRAY_SIZE(title) );
            info->lpszText = title;
            return 0;
        }
        return DefWindowProcW( hwnd, msg, wparam, lparam );
    }

    case WM_SETCURSOR:
        /* also sent here for the buttons, which pass it to their parent */
        if (win10_style && !win10_hover_timer)
        {
            win10_hover_timer = TRUE;
            SetTimer( hwnd, HOVER_TIMER, 100, NULL );
            win10_update_hover();
        }
        if (win10_style && !taskbar_locked && (HWND)wparam == hwnd && LOWORD(lparam) == HTCLIENT)
        {
            POINT pt;

            GetCursorPos( &pt );
            ScreenToClient( hwnd, &pt );
            if (sizing_taskbar || pt.y < shell_scale( 4 ))
            {
                SetCursor( LoadCursorW( 0, (const WCHAR *)IDC_SIZENS ));
                return TRUE;
            }
        }
        return DefWindowProcW( hwnd, msg, wparam, lparam );

    case WM_COMMAND:
        if (HIWORD(wparam) == BN_CLICKED)
        {
            if (LOWORD(wparam) == TRAY_MINIMIZE_ALL || LOWORD(wparam) == TRAY_MINIMIZE_ALL_UNDO)
            {
                FIXME( "Shell command %u is not supported.\n", LOWORD(wparam) );
                break;
            }
            click_taskbar_button( (HWND)lparam );
        }
        break;

    case WM_CONTEXTMENU:
        if (win10_style && (HWND)wparam == hwnd) shell_show_taskbar_menu( hwnd, lparam );
        else show_taskbar_contextmenu( (HWND)wparam, lparam );
        break;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_INITMENUPOPUP:
    case WM_MENUCOMMAND:
        return menu_wndproc(hwnd, msg, wparam, lparam);

    case WM_USER + 0:
        update_systray_balloon_position();
        return 0;

    case WM_USER + 1:
    {
        struct icon *icon;

        LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
        {
            if (!icon->window) continue;
            hide_icon( icon );
            show_icon( icon );
        }

        return 0;
    }

    default:
        return DefWindowProcW( hwnd, msg, wparam, lparam );
    }
    return 0;
}

/* notification posted to the desktop window */
void handle_parent_notify( HWND hwnd, WPARAM wp )
{
    switch (LOWORD(wp))
    {
    case WM_CREATE:
        add_taskbar_button( hwnd );
        break;
    case WM_DESTROY:
        remove_taskbar_button( hwnd );
        cleanup_systray_window( hwnd );
        break;
    }
    sync_taskbar_buttons();
}

/* this function creates the listener window */
void initialize_systray( BOOL arg_using_root, BOOL arg_enable_shell, BOOL arg_show_systray, BOOL arg_no_tray_items )
{
    RECT work_rect, primary_rect, taskbar_rect;

    shell_traywnd_class.hIcon = LoadIconW( 0, (const WCHAR *)IDI_WINLOGO );
    shell_traywnd_class.hCursor = LoadCursorW( 0, (const WCHAR *)IDC_ARROW );
    tray_icon_class.hIcon = shell_traywnd_class.hIcon;
    tray_icon_class.hCursor = shell_traywnd_class.hCursor;

    icon_cx = GetSystemMetrics( SM_CXSMICON ) + 2*ICON_BORDER;
    icon_cy = GetSystemMetrics( SM_CYSMICON ) + 2*ICON_BORDER;

    if (arg_using_root)
    {
        show_systray = arg_show_systray;
        enable_taskbar = FALSE;
        enable_dock = TRUE;
    }
    else
    {
        show_systray = arg_show_systray && !arg_enable_shell;
        enable_taskbar = arg_enable_shell;
        enable_dock = FALSE;
    }

    no_tray_items = arg_no_tray_items;

    /* register the systray listener window class */
    if (!RegisterClassExW( &shell_traywnd_class ))
    {
        ERR( "Could not register SysTray window class\n" );
        return;
    }
    if (!RegisterClassExW( &tray_icon_class ))
    {
        ERR( "Could not register Wine SysTray window classes\n" );
        return;
    }

    if (enable_taskbar)
    {
        shell_load_settings();
        apply_win10_controls( win10_style );

        SystemParametersInfoW( SPI_GETWORKAREA, 0, &work_rect, 0 );
        SetRect( &primary_rect, 0, 0, GetSystemMetrics( SM_CXSCREEN ), GetSystemMetrics( SM_CYSCREEN ) );
        SubtractRect( &taskbar_rect, &primary_rect, &work_rect );

        tray_window = CreateWindowExW( WS_EX_NOACTIVATE, shell_traywnd_class.lpszClassName, NULL,
                                       WS_POPUP | (win10_style ? WS_CLIPCHILDREN : 0),
                                       taskbar_rect.left, taskbar_rect.top, taskbar_rect.right - taskbar_rect.left,
                                       taskbar_rect.bottom - taskbar_rect.top, 0, 0, 0, 0 );
    }
    else
    {
        SIZE size = get_window_size();
        tray_window = CreateWindowExW( WS_EX_NOACTIVATE, shell_traywnd_class.lpszClassName, L"", WS_CAPTION | WS_SYSMENU,
                                       CW_USEDEFAULT, CW_USEDEFAULT, size.cx, size.cy, 0, 0, 0, 0 );
        NtUserMessageCall( tray_window, WINE_SYSTRAY_DOCK_INIT, 0, 0, NULL, NtUserSystemTrayCall, FALSE );
    }

    if (!tray_window)
    {
        ERR( "Could not create tray window\n" );
        return;
    }

    LoadStringW( NULL, IDS_START_LABEL, start_label, ARRAY_SIZE( start_label ));

    add_taskbar_button( 0 );

    if (enable_taskbar)
    {
        do_show_systray();
        if (win10_style) shell_init_taskbar();
        /* the desktop may have been painted before the settings were loaded */
        InvalidateRect( GetDesktopWindow(), NULL, TRUE );
    }
    else do_hide_systray();
}
