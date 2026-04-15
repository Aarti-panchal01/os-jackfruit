/*
 * memory_hog.c — Gradually allocates memory to trigger soft/hard limits
 * Usage: ./memory_hog [target_mib] [step_mib] [delay_ms]
 *   target_mib : total MiB to allocate  (default: 200)
 *   step_mib   : MiB to add per step    (default: 10)
 *   delay_ms   : ms between steps       (default: 500)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
    int target_mib = (argc > 1) ? atoi(argv[1]) : 200;
    int step_mib   = (argc > 2) ? atoi(argv[2]) : 10;
    int delay_ms   = (argc > 3) ? atoi(argv[3]) : 500;

    printf("memory_hog: targeting %d MiB in %d-MiB steps, %d ms delay\n",
           target_mib, step_mib, delay_ms);
    fflush(stdout);

    int allocated = 0;
    while (allocated < target_mib) {
        int chunk = step_mib < (target_mib - allocated) ?
                    step_mib : (target_mib - allocated);
        size_t bytes = (size_t)chunk * 1024 * 1024;
        char *p = malloc(bytes);
        if (!p) {
            printf("memory_hog: malloc failed at %d MiB\n", allocated);
            break;
        }
        /* Touch every page so the allocation is backed by real RSS */
        memset(p, 0xAB, bytes);
        allocated += chunk;
        printf("memory_hog: allocated %d MiB so far\n", allocated);
        fflush(stdout);
        usleep((unsigned)(delay_ms) * 1000);
    }

    printf("memory_hog: holding %d MiB, sleeping 60s ...\n", allocated);
    fflush(stdout);
    sleep(60);
    return 0;
}
