/* bonjour.c -- a Linux program, for the Linux layer of FarfaOS (src/kernel/linux)
 *
 * Built by the host's gcc against glibc, statically, at the address of the
 * application window. It tries what glibc does at start and a little more:
 * stdio, malloc (break and mmap), uname, the clock, the thread block (FS). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>

static __thread int s_tls = 41;

int main(int argc, char **argv)
{
    struct utsname u;
    struct timespec ts;
    char *small = malloc(1000);
    char *big = malloc(4u << 20);          /* past the mmap threshold */

    printf("Bonjour depuis Linux ! (%d argument%s, %s)\n", argc, argc > 1 ? "s" : "", argv[0]);
    if (uname(&u) == 0)
        printf("uname : %s %s %s\n", u.sysname, u.release, u.machine);
    s_tls++;
    printf("TLS : %d\n", s_tls);
    if (small && big) {
        memset(big, 'x', 4u << 20);
        strcpy(small, "ok");
        printf("malloc : %s, %c\n", small, big[(4u << 20) - 1]);
    } else {
        printf("malloc : echec\n");
    }
    free(big);
    free(small);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    printf("horloge : %ld s, pid %d\n", (long)ts.tv_sec, (int)getpid());
    return 3;
}
