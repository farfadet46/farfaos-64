/* ============================================================================
 * shell.h -- FarfaOS 64 taskbar, tray and Start menu (src/desktop/shell.c)
 *
 * desktop_draw_taskbar(), desktop_draw_start_menu() and
 * desktop_get_taskbar_button_rect() (desktop.h) are implemented there too.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/input.h"
#include "cursor.h"

/* A mouse sample for the shell. 1 if it was the shell's (consumed). */
int  shell_handle_click(int32_t mx, int32_t my, uint8_t buttons);
/* Cursor shape and hover tracking; 1 if the point is the shell's. */
int  shell_cursor(int32_t mx, int32_t my, cursor_shape_t *shape);
/* Keys while the Start menu is open, and the Win key: 1 if used. */
int  shell_handle_key(const struct key_event *ev);
/* The Start menu, a flyout of the tray or a menu of the shell is open. */
int  shell_menu_open(void);
/* Wheel notches with the pointer at mx, my: 1 if they were the shell's. */
int  shell_wheel(int32_t mx, int32_t my, int32_t notches);
/* The compositor, at each turn of its loop (notifications, their cards). */
void shell_tick(void);
/* Open a file or folder with its app (what the Start menu does for a
 * recent/search entry). Used by the desktop icons. */
void shell_open_path(const char *path, int dir);
