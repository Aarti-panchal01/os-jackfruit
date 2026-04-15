/*
 * io_pulse.c — I/O-bound workload for scheduling experiments
 * Usage: ./io_pulse [seconds]  (default: 30)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BUF_SIZE 4096

int main(int argc, char *argv[])
{
    int duration = (argc > 1) ? atoi(argv[1]) : 30;
    time_t start = time(NULL);
    char buf[BUF_SIZE];
    memset(buf, 'A', sizeof(buf));
    long writes = 0;

    printf("io_pulse: running for %d seconds\n", duration);
    fflush(stdout);

    while ((int)(time(NULL) - start) < duration) {
        FILE *f = tmpfile();
        if (!f) { perror("tmpfile"); break; }
        for (int i = 0; i < 256; i++)
            fwrite(buf, 1, sizeof(buf), f);
        fflush(f);
        /* Read back */
        rewind(f);
        while (fread(buf, 1, sizeof(buf), f) > 0);
        fclose(f);
        writes++;
        usleep(1000);  /* yield a bit — keeps it I/O-bound not compute-bound */
    }

    printf("io_pulse: done, iterations=%ld\n", writes);
    return 0;
}
