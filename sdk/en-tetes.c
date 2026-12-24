/* en-tetes.c -- the headers the kit gives an application. scripts/make-sdk.sh
 * copies these and every header they include into the kit; nothing is built
 * from this file. */
#include "farfa.h"
#include "farfa_sys.h"
#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "desktop/clipboard.h"
#include "desktop/fileops.h"
#include "desktop/farfa_icons.h"
#include "kernel/mm/heap.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/time.h"
#include "kernel/sched/spinlock.h"
#include "kernel/image.h"
#include "libc/string.h"
#include "gfx.h"
#include "icon_store.h"
