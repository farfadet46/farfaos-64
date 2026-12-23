/* js_host.c sees QuickJS through these: the kernel has the types */
#include "kernel/types.h"
typedef struct fqjs_file FILE;
/* the same JSValue layout as QuickJS's own files (see include/fqjs.h) */
#undef __x86_64__
