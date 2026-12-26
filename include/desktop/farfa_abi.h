/* ============================================================================
 * farfa_abi.h -- the service the FarfaOS applications run on in user mode.
 *
 * One NT service, SSDT_NtFarfaUser, takes an operation number and up to five
 * arguments. The kernel side is src/desktop/remote_app.c; the program side is
 * user/farfa (libfarfa). Every structure here has one layout on both sides
 * (LP64, natural alignment), and only grows at its end.
 *
 * Windows: a program's window is an ordinary WM window. The program draws it
 * in its own memory and hands each finished frame over (FOP_WIN_PRESENT); the
 * desktop sends back what happens to it (FOP_EVENTS). A window goes when its
 * program does.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

#define FARFA_ABI_VERSION 1

enum farfa_op {
    FOP_VERSION = 0,          /* -> FARFA_ABI_VERSION */

    /* windows (run by the desktop, between two frames) */
    FOP_WIN_CREATE = 1,       /* a1 = struct farfa_win_create* -> handle, or < 0 */
    FOP_WIN_DESTROY,          /* a1 = handle */
    FOP_WIN_TITLE,            /* a1 = handle, a2 = UTF-8 title */
    FOP_WIN_FOCUS,            /* a1 = handle: focus and raise it */
    FOP_WIN_RESTORE,          /* a1 = handle: out of the taskbar */
    FOP_WIN_KIND,             /* a1 = handle, a2 = APPK_* (the taskbar's icon) */
    FOP_WIN_INFO,             /* a1 = handle, a2 = struct farfa_win_info* */
    FOP_WIN_RESIZE,           /* a1 = handle, a2 = client width, a3 = client height */
    FOP_WIN_PRESENT,          /* a1 = handle, a2 = pixels (w*h ARGB), a3 = w, a4 = h
                               * -> 0, or 1: the window is another size now (an
                               * FEV_SIZE is on its way) */
    FOP_WIN_FOCUSED,          /* -> the focused window, any program's, or -1 */
    FOP_WIN_LIST,             /* a1 = struct farfa_win_entry*, a2 = max -> count */
    FOP_WIN_CLOSE,            /* a1 = handle, a2 = generation: as its close button */
    FOP_WIN_SWITCH,           /* a1 = handle, a2 = generation: restore and focus */
    FOP_EVENTS,               /* a1 = struct farfa_event*, a2 = max, a3 = timeout ms -> count */
    FOP_WAKE,                 /* the program's FOP_EVENTS returns now */

    /* the rest of the desktop */
    FOP_CLIP_SET = 32,        /* a1 = text, a2 = length */
    FOP_CLIP_GET,             /* a1 = buffer, a2 = capacity -> full length */
    FOP_OPEN,                 /* a1 = FAPP_* , a2 = path or NULL -> pid, or < 0 */
    FOP_UI,                   /* a1 = struct farfa_ui* */
    FOP_UI_SET,               /* a1 = accent, a2 = text scale (Paramètres only) */
    FOP_LOG,                  /* a1 = level, a2 = tag, a3 = message */
    FOP_TIME,                 /* a1 = struct farfa_time* */
    FOP_PROC_LIST,            /* a1 = struct farfa_proc*, a2 = max -> count */
    FOP_PROC_KILL,            /* a1 = pid -> 0, or < 0 */
    FOP_SYS_STATS,            /* a1 = struct farfa_sys* */
    FOP_RECENT_ADD,           /* a1 = path: the Start menu's recent files */
    FOP_RECENT_GET,           /* a1 = index, a2 = buffer, a3 = capacity, a4 = uint64_t* when (ms) -> 1, 0 */

    /* files: a handle is the program's own, closed with it */
    FOP_FS_OPEN = 64,         /* a1 = path, a2 = VFS_O_*, a3 = struct farfa_node* -> handle */
    FOP_FS_OPEN_LISTED,       /* a1 = path, a2 = struct farfa_node* -> handle */
    FOP_FS_CLOSE,             /* a1 = handle */
    FOP_FS_READ,              /* a1 = handle, a2 = offset, a3 = length, a4 = buffer -> bytes */
    FOP_FS_WRITE,             /* a1 = handle, a2 = offset, a3 = length, a4 = buffer -> bytes */
    FOP_FS_FLUSH,             /* a1 = handle */
    FOP_FS_READDIR,           /* a1 = handle, a2 = index, a3 = struct vfs_dirent* -> VFS_DIR_* */
    FOP_FS_STAT,              /* a1 = path, a2 = struct vfs_stat* */
    FOP_FS_CREATE,            /* a1 = path, a2 = VFS_FILE / VFS_DIRECTORY */
    FOP_FS_MKDIR_LISTED,      /* a1 = path */
    FOP_FS_UNLINK,            /* a1 = path */
    FOP_FS_RENAME,            /* a1 = old path, a2 = new path */
    FOP_FS_MOUNTED,           /* a1 = drive letter */
    FOP_FS_MOUNT_GEN,         /* -> vfs_mount_generation() */
    FOP_FS_VOLUME_INFO,       /* a1 = letter, a2 = struct vfs_volume_info*, a3 = want */
    FOP_FS_VOLUME_LABEL,      /* a1 = letter, a2 = buffer, a3 = capacity */
    FOP_FS_APPEND_RECORD,     /* a1 = struct farfa_append* */
    FOP_FS_SIZE,              /* a1 = handle -> the size now (lower 31 bits), a2 = uint64_t* */

    /* the settings store, HKLM\SOFTWARE\FarfaOS\Settings (writes: the
     * FarfaOS applications only) */
    FOP_SET_GET_DWORD = 96,   /* a1 = name, a2 = default, a3 = uint32_t* */
    FOP_SET_SET_DWORD,        /* a1 = name, a2 = value */
    FOP_SET_GET_STR,          /* a1 = name, a2 = buffer, a3 = capacity -> 1 found, 0 not */
    FOP_SET_SET_STR,          /* a1 = name, a2 = value */

    /* the desktop and the machine (changes: the FarfaOS applications only) */
    FOP_INPUT_MODS = 128,     /* -> the MOD_* keys held now */
    FOP_WALLPAPER_GET,        /* a1 = path buffer, a2 = capacity, a3 = mode buffer, a4 = capacity */
    FOP_WALLPAPER_SET,        /* a1 = path, a2 = mode -> as desktop_set_wallpaper */
    FOP_WALLPAPER_BUSY,
    FOP_USB_CAN_EJECT,        /* a1 = letter */
    FOP_USB_EJECT,            /* a1 = letter: starts it */
    FOP_USB_EJECT_RESULT,
    FOP_POWER,                /* a1 = 0: restart */
    FOP_LIVE_ROOT,            /* -> partition_live_root() */
    FOP_INST_AVAILABLE,
    FOP_INST_NEEDED,          /* a1 = uint64_t* */
    FOP_INST_LIST,            /* a1 = struct inst_disk*, a2 = max -> count */
    FOP_INST_START,           /* a1 = disk, a2 = error buffer, a3 = capacity */
    FOP_INST_STATUS,          /* a1 = struct farfa_inst_status* -> INST_* */
    FOP_SYSINFO,              /* a1 = struct farfa_sysinfo* */
    FOP_CPUID,                /* a1 = struct cpu_features*, a2 = its size */
    FOP_SYS_SET,              /* a1 = SYSSET_*, a2 = value */
    FOP_NET_TEST,             /* a1 = host, a2 = port, a3 = timeout ms -> 0, -1 no name, -2 no answer */
    FOP_DISPLAY_MODES,        /* a1 = struct farfa_mode*, a2 = max -> count (the firmware's modes) */
    FOP_BOOT_RES,             /* a1 = width, a2 = height (0, 0: automatic) -> 0, or < 0 */
    FOP_PASSWORD,             /* a1 = old password, a2 = new one ("": none) -> 0, -1 wrong, -2 refused */
    FOP_AUDIO_OPEN,           /* a1 = rate (Hz), a2 = channels (1, 2) -> stream, or -1 (no sound) */
    FOP_AUDIO_WRITE,          /* a1 = stream, a2 = int16 samples, a3 = frames -> frames taken */
    FOP_AUDIO_QUEUED,         /* a1 = stream -> frames still to be heard (48 kHz) */
    FOP_AUDIO_FLUSH,          /* a1 = stream: drop what is queued (pause, seek) */
    FOP_AUDIO_CLOSE,          /* a1 = stream */
    FOP_AUDIO_INFO,           /* a1 = struct farfa_audio* -> 0 */
    FOP_NOTIFY,               /* a1 = struct farfa_notify* -> 0, -1 refused (too many) */

    /* the web client (the Navigateur): BEGIN gives a request, RUN fetches
     * (and waits), TAKE hands over the body and ends it */
    FOP_HTTP_BEGIN = 160,     /* -> request id */
    FOP_HTTP_RUN,             /* a1 = id, a2 = struct farfa_http* -> as http_request */
    FOP_HTTP_PROGRESS,        /* a1 = id, a2 = uint32_t* received, a3 = int64_t* total */
    FOP_HTTP_CANCEL,          /* a1 = id */
    FOP_HTTP_TAKE,            /* a1 = id, a2 = body buffer, a3 = capacity, a4 = struct farfa_http_meta*;
                               * a2 = a4 = NULL: only the body's size */
    FOP_HTTP_RESOLVE,         /* a1 = base, a2 = location, a3 = out, a4 = capacity */
    FOP_COOKIE_GET,           /* a1 = page URL, a2 = out, a3 = capacity -> length (document.cookie) */
    FOP_COOKIE_SET,           /* a1 = page URL, a2 = "name=value; attributes" -> 0, or -1 refused */

    /* a Linux program run for the application (Chromium): its descriptor 3
     * reads what SEND writes, its descriptor 4 writes what RECV reads. It ends
     * with the application. The FarfaOS applications only. */
    FOP_LINUX_START = 176,    /* a1 = struct farfa_linux* -> pid, or -1 */
    FOP_LINUX_SEND,           /* a1 = pid, a2 = data, a3 = length -> bytes taken, -1 ended */
    FOP_LINUX_RECV,           /* a1 = pid, a2 = buffer, a3 = capacity -> bytes, 0 none now, -1 ended */
    FOP_LINUX_STOP,           /* a1 = pid */
};

struct farfa_http {
    const char *url;
    const char *method;       /* NULL: GET */
    const char *body;
    uint32_t    body_len;
    uint32_t    max_body;
    const char *content_type;
    uint32_t    timeout_ms;
    uint32_t    flags;        /* HTTP_* */
    uint32_t    range_from;   /* with HTTP_RANGE: these bytes only, both ends in */
    uint32_t    range_to;
};

#define FARFA_LINUX_ARGS 32

struct farfa_linux {
    const char *path;         /* C:\Linux\... */
    const char *argv;         /* strings one after the other, each with its NUL */
    const char *envp;         /* the same, NAME=value */
    uint32_t    argv_len, envp_len;
};

struct farfa_http_meta {
    int32_t  status;
    uint32_t body_len;
    uint8_t  tls;
    uint8_t  pad[3];
    uint32_t cert;
    char     content_type[96];
    char     final_url[512];
};

enum farfa_sysset {
    SYSSET_TIMEZONE = 1,      /* minutes east of UTC */
    SYSSET_KEYBOARD,          /* KB_LAYOUT_* */
    SYSSET_TIME_DELTA,        /* move the clock by this many seconds */
    SYSSET_NTP_KICK,
    SYSSET_NTP_START,
    SYSSET_APPLY,             /* read the settings store again and apply it all */
    SYSSET_LOCK,              /* lock the session now (when a password is set) */
    SYSSET_VOLUME,            /* value = volume 0-100, | 0x100 muted */
};

/* A notification (FOP_NOTIFY). app and open are the FarfaOS applications'
 * only: another program's carries the program's name, and opens nothing. */
struct farfa_notify {
    int32_t  icon;            /* FI_* */
    uint32_t folder;          /* open is a folder */
    char     app[32];
    char     title[80];
    char     text[200];
    char     open[260];       /* what a click opens, or "" */
};

/* The sound (FOP_AUDIO_INFO). */
struct farfa_audio {
    uint32_t present;         /* 1: an output plays */
    uint32_t volume;          /* 0-100 */
    uint32_t muted;
    uint32_t pad;
    char     device[48];      /* "Realtek ALC887", or "" */
};

/* A display mode the firmware offers (FOP_DISPLAY_MODES). */
struct farfa_mode {
    uint32_t width, height;
    uint32_t current;         /* 1: the mode in use */
    uint32_t pad;
};

#define FARFA_NICS 8

struct farfa_nic {
    uint8_t  kind, state, link, pad;
    uint8_t  mac[6];
    uint8_t  pad2[2];
    uint32_t mbps;
    char     name[48];
};

/* What Paramètres shows of the machine. */
struct farfa_sysinfo {
    uint32_t ip, subnet, gateway, dns;
    uint8_t  mac[6];
    uint8_t  configured;
    uint8_t  pad;
    int32_t  nic_count;
    int32_t  nic_active;      /* index, -1 none */
    uint32_t nic_generation;
    struct farfa_nic nics[FARFA_NICS];
    int32_t  ntp_state;
    int32_t  tz_bias;         /* timezone_total_bias() */
    int64_t  ntp_last_sync;
    int32_t  keyboard;
    uint32_t cpus;
    uint64_t total_frames, used_frames;
};

struct farfa_inst_status {
    uint64_t done, total;
    char     err[160];
};

/* Applications FOP_OPEN starts, each as C:\FarfaOS\Apps\<name>.exe.
 * FAPP_NATIVE: the path is a .fapp package holding a C program (format 3);
 * it runs as an ordinary program, without the rights of the system ones. */
enum farfa_app {
    FAPP_EXPLORER = 1, FAPP_NOTEPAD, FAPP_ATELIER, FAPP_IMAGEVIEW, FAPP_TASKMGR,
    FAPP_SETTINGS, FAPP_MESAPPS, FAPP_BROWSER, FAPP_LUA, FAPP_NATIVE, FAPP_PLAYER,
    FAPP_RUN,           /* the path is a program, run in the Invite de commandes */
    FAPP_CHROMIUM,      /* the path is an address */
    FAPP_COUNT
};
/* A format-3 package: a 512-byte header, the icon, then the program at a
 * 4 KiB boundary; header and icon take FAPP_NATIVE_SLACK at most. */
#define FAPP_NATIVE_HDR   512u
#define FAPP_NATIVE_SLACK (2u << 20)

struct farfa_win_create {
    char     title[64];
    int32_t  x, y;            /* outer position; WM_POS_* as wm_create_window */
    uint32_t w, h;            /* client size */
    uint32_t flags;           /* WM_FLAG_* */
};

struct farfa_win_info {
    int32_t  x, y;            /* outer position */
    uint32_t outer_w, outer_h;
    uint32_t client_w, client_h;
    uint32_t flags;
    uint32_t gen;
};

struct farfa_win_entry {
    int32_t  handle;
    uint32_t gen;
    uint32_t flags;
    uint32_t pid;             /* 0: the desktop's own (terminal, installer...) */
    int32_t  kind;            /* APPK_* */
    uint8_t  terminal;        /* the command prompt */
    uint8_t  focused;
    uint8_t  pad[2];
    char     title[64];
};

enum farfa_event_type {
    FEV_SIZE = 1,             /* x, y = client size: draw again and present */
    FEV_MOUSE,                /* x, y = client position (far away: not over it), a = buttons */
    FEV_KEY,                  /* a = scancode | ascii << 8 | modifiers (14 bits) << 16 |
                               *     pressed << 30 | extended << 31 */
    FEV_WHEEL,                /* x, y = client position, a = notches (signed) */
    FEV_CLOSE,                /* its close button: close it, or ask first */
    FEV_DESTROYED,            /* it is gone */
    FEV_UI,                   /* accent colour or text size changed: FOP_UI */
    FEV_OPEN,                 /* started again: a = its argument (a page), or -1 */
};

struct farfa_event {
    uint32_t type;
    int32_t  win;
    int32_t  x, y;
    int32_t  a;
    uint32_t gen;
};

struct farfa_ui {
    uint32_t accent;          /* ARGB */
    int32_t  text_scale;      /* percent */
    uint32_t screen_w, screen_h;
    uint32_t generation;      /* changes with any field */
    uint32_t dblclick_ms;     /* the rest: struct aw_prefs (desktop/appwin.h) */
    int32_t  contrast;
    int32_t  clock_24h;
    int32_t  date_fmt;
};

struct farfa_time {
    uint64_t uptime_ns;
    int64_t  unix_utc;
    int64_t  unix_local;
    int32_t  tz_offset_min;
    int32_t  pad;
};

struct farfa_proc {
    uint32_t pid;
    uint32_t state;           /* TASK_* */
    uint32_t threads;
    uint8_t  kernel;          /* no user program: a kernel task */
    uint8_t  pad[3];
    uint64_t cpu_ns;          /* user and kernel time */
    char     name[40];
};

struct farfa_sys {
    uint64_t busy_ns;         /* all processors' busy time so far */
    uint32_t cores;           /* processors that run programs, besides the first */
    uint32_t cpus;            /* processors in all */
    uint64_t total_frames, used_frames;
};

/* What FOP_FS_OPEN tells of the file. */
struct farfa_node {
    uint64_t size;
    uint8_t  type;            /* VFS_FILE / VFS_DIRECTORY */
    uint8_t  pad[7];
};

struct farfa_append {
    const char *path;
    const char *rotated;
    uint64_t    rotate_bytes;
    const void *data;
    uint32_t    len;
    uint32_t    pad;
};

#define FARFA_PRESENT_MAX_PIXELS (4096u * 4096u)
