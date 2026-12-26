/* bonjour-dynamique.c -- a Linux program as a distribution builds them: PIE,
 * linked against libc.so.6 and libm.so.6, started by ld-linux-x86-64.so.2.
 * The three come from the build host's glibc, copied under C:\Linux\lib. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    char cwd[256];
    char *p = malloc(200000);
    FILE *f;
    DIR *d;
    int n = 0;

    strcpy(p, "ok");
    printf("Bonjour (dynamique) ! %d argument%s, %s\n", argc, argc > 1 ? "s" : "", argv[0]);
    printf("libm : sqrt(2) = %.4f, malloc : %s\n", sqrt(2.0 + argc - 1), p);
    free(p);
    if (getcwd(cwd, sizeof cwd)) printf("dossier courant : %s\n", cwd);
    d = opendir("/lib/x86_64-linux-gnu");
    if (d) {
        while (readdir(d)) n++;
        closedir(d);
        printf("/lib/x86_64-linux-gnu : %d entr\xc3\xa9" "es\n", n);
    }
    f = fopen("/bonjour-dynamique.txt", "w");
    if (f) {
        fprintf(f, "\xc3\x89" "crit par un programme Linux.\n");
        fclose(f);
        f = fopen("/bonjour-dynamique.txt", "r");
        if (f && fgets(cwd, sizeof cwd, f)) printf("fichier relu : %s", cwd);
        if (f) fclose(f);
    } else {
        printf("fichier : impossible de l'\xc3\xa9" "crire\n");
    }
    return 0;
}
