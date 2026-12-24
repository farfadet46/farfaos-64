<!-- docs: sources=include/desktop/farfa_abi.h,src/desktop/remote_app.c,src/desktop/remote_app_more.c,src/desktop/app_launch.c,src/kernel/nt/nt_farfa.c,user/farfa reviewed=2026-12-24 -->
# The applications as programs

## What is it?

Each FarfaOS application is its own program, `C:\FarfaOS\Apps\<name>.exe`, in its own address space, with its threads on every processor:

| Program | Application |
| --- | --- |
| `explorer.exe` | Explorateur de fichiers |
| `notepad.exe` | Bloc-notes, and the Atelier Lua (`atelier:` argument) |
| `imageview.exe` | Visionneuse d'images |
| `taskmgr.exe` | Gestionnaire des tâches |
| `settings.exe` | Paramètres |
| `mesapps.exe` | Mes applications, `.fapp` packages and the Lua programs they hold |
| `browser.exe` | Navigateur, with its HTML, CSS, DOM and QuickJS |

The kernel keeps the desktop: the window manager and compositor, the taskbar, the Start menu, the desktop icons, the terminal, the gallery and the installer engine, and the network stack with its web client (HTTP and TLS). An application that crashes, hangs or is ended from the task manager takes only its own windows with it.

## How does it work?

**One service.** A program reaches the desktop through one NT service, `SSDT_NtFarfaUser` (`0x03DF`, [`nt_farfa.c`](../../src/kernel/nt/nt_farfa.c)): an operation number and up to five arguments, listed with their structures in [`farfa_abi.h`](../../include/desktop/farfa_abi.h). [`remote_app.c`](../../src/desktop/remote_app.c) and [`remote_app_more.c`](../../src/desktop/remote_app_more.c) carry them out: windows, events and frames, the clipboard, files (handles of the program's own, closed with it), the settings store, the clock, processes and windows for the task manager, the machine for Paramètres, the wallpaper, USB sticks, the installer and the web client. What changes the machine (the clock, the keyboard layout, the wallpaper, the settings store, a restart) is refused to any program the desktop did not start from `C:\FarfaOS\Apps`.

**Windows.** A program's window is an ordinary WM window with an appwin slot whose handlers draw nothing: a click, a key, a wheel notch, a new size or the close button becomes an event in the program's queue, read with `FOP_EVENTS`. The window manager belongs to the compositor thread, so every window operation a program asks for waits in a queue the compositor serves between two frames (`remote_app_service`, called from `appwin_render_all`). A frame is copied there from the program's pages into the window, with the scheduler held so the address space cannot go away during the copy. The close button asks the program; one that has not answered within three seconds is closed at the next click.

**Starting.** [`app_launch.c`](../../src/desktop/app_launch.c) starts an application in a kernel task that reads the file, gives it its argument (the file to open) and becomes the program. The task manager and Paramètres have one window: a second start brings the first forward (`FEV_OPEN`). The old entry points (`explorer_open`, `settings_open` and the rest) are these starts now, for the Start menu, the taskbar and the desktop; inside a program, one application opening another starts that program too ([`opens.c`](../../user/farfa/opens.c)).

**libfarfa.** The application code is the code that ran in the kernel, built for ring 3 against [`user/farfa`](../../user/farfa): it gives it the kernel names it was written with, done as a program does them. `kmalloc` is a size-class allocator over private pages, locks spin in user mode, events and threads are NT ones (threads get 256 KiB stacks or more; the application's own code runs in a 4 MiB one), `vfs_open` and the rest go to `FOP_FS_*`, the clock and the clipboard to their operations. The window manager has a copy in the program ([`winshim.c`](../../user/farfa/winshim.c)): each window's pixels live there, and `appwin.c` and the drawing kit (`gfx`, fonts, icons, images) paint them as before. `farfa_main_loop` reads the events, hands them to `appwin.c`, presents what was painted, and ends the program when its last window is gone.

**Loading.** Programs are linked at `USER_APP_BASE` (1 GiB, [`user_range.h`](../../include/kernel/mm/user_range.h)), where up to 512 MiB of image fits; only the pages of their segments are mapped. The smaller programs (`cmd.exe` and the tests) keep the window at 8 MiB.

**Applications of others.** An application written in C with the kit (`make sdk` makes `build/farfaos64-kit.tar.gz`: the headers, `libfarfa.a`, the start code, the link script, `farfapack.py` and an example; see [the kit's guide](../guides/kit-c.md)) comes as a `.fapp` package of format 3: the 512-byte header, the icon, then the program at a 4 KiB boundary. Mes applications installs it in `C:\Programmes` like a Lua package; running it is `FOP_OPEN` with `FAPP_NATIVE` and the package's path. The loader reads the whole package, checks the header, the sizes and the CRC-32, and starts the program it holds, named `<id>.exe`. Such a program is not trusted: what changes the machine is refused to it, as to any program the desktop did not start from `C:\FarfaOS\Apps`.

**Deep work.** A program's threads have 8 KiB of kernel stack. The web client's requests and the network test (a name lookup, a TCP connection, a TLS handshake) need far more: they run on a kernel thread with a 256 KiB stack, which the compositor creates for them (`run_deep` in `remote_app_more.c`), the program's thread waiting.

**Preferences.** What Paramètres sets for every application (double-click delay, high contrast, the time and date formats) is `struct aw_prefs` in `desktop/appwin.h`; a program gets it with `FOP_UI`, again at each `FEV_UI`. The mouse speed, the left-handed buttons, the cursor size, the screen saver and the screen going off are the desktop's: Paramètres saves the setting, then `SYSSET_APPLY` has the desktop read the store again. The session lock, the screen saver and the screen off are `lock_screen.c`: the compositor hands it the screen and the keys while it shows; the password is an Argon2i hash in the store, which no program can read (`FOP_PASSWORD` changes it).

**When a program cannot start.** The launcher watches each application it starts (`app_launch_watch`, from the compositor four times a second): one that ends before showing a window, or shows none for 30 s, opens the **Journal du système** (`src/desktop/journal.c`), a window of the desktop itself with the kernel's log, the reason in red. Ctrl+Maj+J opens it too. Its « Enregistrer » writes the log to the first other drive that takes a file (a USB stick), else to Documents.

**Sound.** `src/kernel/drivers/hda.c` drives an Intel HD Audio controller (polled CORB/RIRB, the analogue outputs of the first codec that has one, a 64 KiB DMA ring at 48 kHz 16-bit stereo kept 170 ms ahead) from `src/kernel/audio.c`, a mixer of up to eight streams, each resampled as it is written. A program opens a stream with `FOP_AUDIO_OPEN` (rate, channels), writes with `FOP_AUDIO_WRITE`, follows it with `FOP_AUDIO_QUEUED`; the stream closes with the program. The Lecteur (`apps/lecteur.c`) plays WAV files with it (and MP4 videos, below); Paramètres > Son sets the general volume (`SYSSET_VOLUME`).

**Video.** `src/desktop/apps/media.c` reads MP4 files (FarfaOS's own demuxer: the `moov` box read whole, then each sample where its tables put it) and decodes them with h264bsd (H.264 Baseline pictures) and FAAD2 (AAC sound), both in `src/libs` behind `src/libs/media_port/fmedia_glue.h`. `src/desktop/apps/mplayer.c` plays one for a window: its thread keeps half a second of sound queued, shows each picture when the sound heard reaches its time (with no sound card, the clock), drops late ones, and does the seeks itself. The Lecteur opens `.mp4`, `.m4v`, `.m4a` and `.mov` files with it; the Navigateur draws a `<video>` (its `src` or first MP4 `<source>`, its `width` and `height`, 640×360 by default) as a box with a play button, downloads the file whole on a click (128 MB at most) and plays it in the box. This is the format of YouTube's 360p file (itag 18: H.264 Baseline and AAC-LC); videos in the Main or High profile play their sound only.

**Tests.** The applications' own tests (HTML and CSS, JavaScript, Lua) are a program too, `test_apps.exe`, among the user tests ([`user/farfa/test`](../../user/farfa/test)); the kernel suite keeps the desktop's (file operations, keyboard, fields).

## What is not done

- Each program loads the fonts and icons itself at start (about half a second under QEMU without acceleration); they are not shared between programs.
- A program draws its whole window and hands all of it over at each frame; a part of it is not enough yet.
- The applications' programs trust the kernel's checks for files (pledge, unveil); there are no per-user file permissions beyond those.
