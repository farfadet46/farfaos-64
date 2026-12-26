/* evenements.c -- what an event loop needs from Linux: pipes, eventfd, poll,
 * epoll, socketpair, and signals (handler, mask, pending, EINTR, SIGPIPE).
 * Each test prints "ok" or what went wrong; the exit status is the count of
 * failures. Built like bonjour-dynamique (PIE, libc.so.6). */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

static int failures;
static volatile sig_atomic_t got_usr1, got_usr2, info_ok;
static int pfd[2], efd;

static void check(const char *what, int ok)
{
    printf("  %-34s %s\n", what, ok ? "ok" : "ECHEC");
    if (!ok) failures++;
}

static long ms_since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

static void on_usr1(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    got_usr1++;
    info_ok = sig == SIGUSR1 && si && si->si_signo == SIGUSR1;
}

static void on_usr2(int sig) { (void)sig; got_usr2++; }

static void *writer(void *arg)
{
    (void)arg;
    usleep(50000);
    write(pfd[1], "ping", 4);
    usleep(30000);
    uint64_t one = 1;
    write(efd, &one, 8);
    return NULL;
}

static void *blocked_reader(void *arg)
{
    char c;
    int *res = arg;
    *res = (int)read(pfd[0], &c, 1) < 0 ? errno : 0;
    return NULL;
}

int main(void)
{
    char buf[64];
    pthread_t th;
    struct timespec t0;
    struct sigaction sa;

    printf("Boucle d'evenements Linux :\n");

    /* pipe + thread */
    pipe(pfd);
    efd = eventfd(0, 0);
    pthread_create(&th, NULL, writer, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ssize_t n = read(pfd[0], buf, sizeof buf);
    check("pipe : lecture qui attend un fil", n == 4 && !memcmp(buf, "ping", 4) && ms_since(&t0) >= 30);

    /* epoll on the eventfd */
    int ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 42 }, out[4];
    epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
    int k = epoll_wait(ep, out, 4, 2000);
    uint64_t v = 0;
    if (k == 1) read(efd, &v, 8);
    check("epoll + eventfd", k == 1 && out[0].data.u64 == 42 && v == 1);
    pthread_join(th, NULL);

    /* poll with a timeout */
    struct pollfd p = { .fd = pfd[0], .events = POLLIN };
    clock_gettime(CLOCK_MONOTONIC, &t0);
    k = poll(&p, 1, 100);
    long el = ms_since(&t0);
    check("poll : delai de 100 ms", k == 0 && el >= 90 && el < 1000);

    /* socketpair, messages kept whole */
    int sv[2];
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    write(sv[0], "un", 2);
    write(sv[0], "deux", 4);
    ssize_t a = read(sv[1], buf, sizeof buf), b = read(sv[1], buf + 10, sizeof buf - 10);
    check("socketpair SEQPACKET", a == 2 && b == 4 && !memcmp(buf + 10, "deux", 4));
    write(sv[1], "retour", 6);
    a = read(sv[0], buf, sizeof buf);
    check("socketpair dans l'autre sens", a == 6);

    /* signal with a handler */
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_usr1;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);
    volatile long keep = 12345;
    raise(SIGUSR1);
    check("signal : gestionnaire SA_SIGINFO", got_usr1 == 1 && info_ok && keep == 12345);

    /* blocked, pending, then delivered */
    signal(SIGUSR2, on_usr2);
    sigset_t set, pend;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, NULL);
    kill(getpid(), SIGUSR2);
    sigpending(&pend);
    int was_pending = sigismember(&pend, SIGUSR2) && got_usr2 == 0;
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check("signal bloque puis delivre", was_pending && got_usr2 == 1);

    /* a thread waiting in read gets EINTR */
    int res = -1;
    sa.sa_flags = SA_SIGINFO;                     /* no SA_RESTART */
    sigaction(SIGUSR1, &sa, NULL);
    pthread_create(&th, NULL, blocked_reader, &res);
    usleep(50000);
    pthread_kill(th, SIGUSR1);
    pthread_join(th, NULL);
    check("pthread_kill : read rend EINTR", res == EINTR && got_usr1 == 2);

    /* SIGPIPE ignored: EPIPE */
    signal(SIGPIPE, SIG_IGN);
    close(pfd[0]);
    n = write(pfd[1], "x", 1);
    check("SIGPIPE ignore : EPIPE", n < 0 && errno == EPIPE);

    printf("%s (%d echec%s)\n", failures ? "Termine avec des echecs" : "Tout est bon",
           failures, failures > 1 ? "s" : "");
    return failures;
}
