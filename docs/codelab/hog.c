/* Codelab step 5, hog.c: burn every CPU, at the default priority, until killed. */
#include <pthread.h>
#include <unistd.h>

static void *burn(void *arg)
{
    for (volatile unsigned long n = 0;; n++)
        ;                                   /* never sleeps, never yields */
    return arg;
}

int main(void)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    for (long i = 1; i < ncpu; i++) {
        pthread_t th;
        pthread_create(&th, NULL, burn, NULL);
    }
    burn(NULL);                             /* and one on this thread */
}
