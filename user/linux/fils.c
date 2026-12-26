/* fils.c -- threads of a Linux program (clone, futex): four threads share a
 * counter under a mutex, wait on a condition, and each keeps its own copy of
 * a __thread variable. Built like bonjour-dynamique (PIE, libc.so.6). */

#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>

#define N      4
#define ROUNDS 20000

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  go = PTHREAD_COND_INITIALIZER;
static int started, released;
static long counter;
static __thread int mine;

static void *work(void *arg)
{
    long id = (long)arg;
    pthread_mutex_lock(&lock);
    started++;
    pthread_cond_broadcast(&go);
    while (!released) pthread_cond_wait(&go, &lock);
    pthread_mutex_unlock(&lock);
    for (int i = 0; i < ROUNDS; i++) {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
        mine++;
    }
    usleep(1000 * (int)id);
    printf("  fil %ld (tid %ld) : %d tours\n", id, (long)syscall(SYS_gettid), mine);
    return (void *)(id * 10);
}

int main(void)
{
    pthread_t th[N];
    long sum = 0;

    printf("Threads Linux : %d fils, %d tours chacun\n", N, ROUNDS);
    for (long i = 0; i < N; i++)
        if (pthread_create(&th[i], NULL, work, (void *)(i + 1)) != 0) { printf("pthread_create a echoue\n"); return 1; }
    pthread_mutex_lock(&lock);
    while (started < N) pthread_cond_wait(&go, &lock);
    released = 1;
    pthread_cond_broadcast(&go);
    pthread_mutex_unlock(&lock);
    for (int i = 0; i < N; i++) {
        void *r;
        pthread_join(th[i], &r);
        sum += (long)r;
    }
    printf("compteur = %ld (attendu %d), retours = %ld (attendu 100), pid %d\n",
           counter, N * ROUNDS, sum, (int)getpid());
    return counter == N * ROUNDS && sum == 100 ? 0 : 1;
}
