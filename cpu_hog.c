/*
 * cpu_hog.c — CPU-bound workload for scheduling experiments
 * Usage: ./cpu_hog [seconds]  (default: 30)
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char *argv[])
{
    int duration = (argc > 1) ? atoi(argv[1]) : 30;
    time_t start = time(NULL);
    unsigned long long count = 0;

    printf("cpu_hog: running for %d seconds\n", duration);
    fflush(stdout);

    while ((int)(time(NULL) - start) < duration) {
        /* Busy spin — pure CPU work */
        for (volatile int i = 0; i < 1000000; i++);
        count++;
    }

    printf("cpu_hog: done, loops=%llu\n", count);
    return 0;
}
