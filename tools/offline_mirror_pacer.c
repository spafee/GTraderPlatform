// Offline per-stream admission control, upstream of SSH or the disk writer.
// Bound payload (not physical interface or device traffic) to one 16 KiB
// burst plus the configured bytes/second. Never catch up after a stall.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static uint64_t nanos(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    char *end;
    unsigned long rate = strtoul(argv[1], &end, 10);
    if (*end || rate < 16384 || rate > 1000000000) return 2;
    unsigned char block[16384];
    uint64_t total = 0, first = 0, due = 0;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, block, sizeof block);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return 1;
        if (!n) break;
        for (;;) {
            uint64_t now = nanos();
            if (now >= due) break;
            uint64_t left = due - now;
            struct timespec delay = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
            if (nanosleep(&delay, NULL) && errno != EINTR) return 1;
        }
        if (!first) first = nanos();
        for (ssize_t sent = 0; sent < n;) {
            ssize_t result = write(STDOUT_FILENO, block + sent, n - sent);
            if (result < 0 && errno == EINTR) continue;
            if (result <= 0) return 1;
            sent += result;
        }
        total += n;
        due = nanos() + ((uint64_t)n * 1000000000 + rate - 1) / rate;
    }
    uint64_t elapsed = first ? nanos() - first : 0;
    fprintf(stderr, "rate=%lu bytes=%llu elapsed_ns=%llu\n", rate,
            (unsigned long long)total, (unsigned long long)elapsed);
    return !total || (double)total > sizeof block + (double)rate * elapsed / 1e9;
}
