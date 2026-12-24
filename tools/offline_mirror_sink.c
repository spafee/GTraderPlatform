// Linux offline probe for --daily-mirror. No storage ACK or trading authority.
// Compile with cc -std=gnu99 -O2. Input is a synthetic little-endian test stream.
#include <errno.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

// Independent checker for two-lot mixed orders, in delivery order.
// A cancel may be separated from its submit by earlier reports.
struct mixed_state { size_t submitted, cancelled, reports; };
static int mixed_row(struct mixed_state *s, const uint64_t *row, size_t orders) {
    const uint64_t order=row[16];
    if (!order || order>orders || row[6]!=901+order || row[11]!=2) return 0;
    if (row[1]==1) {
        if (order!=++s->submitted || row[17] || row[21]!=2 ||
            s->submitted-s->reports/2>32) return 0;
    } else if (row[1]==4) {
        const size_t expected=4*(s->cancelled/2)+3+s->cancelled%2;
        if (order!=expected || order>s->submitted || row[17] ||
            row[20]!=10000000+order-1 || row[21]) return 0;
        ++s->cancelled;
    } else {
        const int second=s->reports%2, pattern=(order-1)%4;
        const int partial=pattern==1 || pattern==2;
        const uint64_t kind=second ? (pattern>=2 ? 5 : 3) : (partial ? 3 : 2);
        const uint64_t lots=second ? (partial ? 1 : 2) : (partial ? 1 : 0);
        if (order!=s->reports/2+1 || order>s->submitted || row[1]!=kind ||
            row[17]!=s->reports+2 || row[18]!=3000000+row[17] || row[21]!=lots ||
            (kind==3 && (row[19]!=row[17] || row[22]!=99)) ||
            (kind==5 && (row[20]!=10000000+order-1 ||
                         s->cancelled<2*((order-1)/4)+pattern-1))) return 0;
        ++s->reports;
    }
    return 1;
}

static int transfer(FILE *file, int replay, const char *mode, size_t count) {
    uint64_t row[23],submitted=0,reported=0;
    struct mixed_state state={0};
    const int mixed=!strncmp(mode,"mixed",5);
    const int pipeline=!strncmp(mode,"pipeline",8);
    const int slow=!strcmp(mode,"mixed-slow");
    const int pause=!strcmp(mode,"mixed-resume");
    if (!strncmp(mode,"mixed-",6)) mode+=6;
    if (!strncmp(mode,"pipeline-",9)) mode+=9;
    for (size_t i = 1; i <= count; ++i) {
        if (fread(row, sizeof row, 1, replay ? file : stdin) != 1) return 1;
        if (mixed) {
            if (row[0]!=i || !mixed_row(&state,row,count/7*2)) return 1;
        } else {
            const int submit=row[1]==1;
            const uint64_t order=submit ? ++submitted : ++reported;
            if (row[0]!=i || (!pipeline && submit!=(int)(i%2)) ||
                submitted>count/2 || reported>submitted || submitted-reported>8 ||
                row[1]!=(submit ? 1 : order==count/2 ? 2 : 3) ||
                row[6]!=901+order || row[16]!=order || row[17]!=(submit ? 0 : order+1)) return 1;
        }
        if (replay) continue;
        if (i == count / 4 && !strcmp(mode, "cpu")) {
            struct rlimit limit;
            if (getrlimit(RLIMIT_CPU, &limit) || limit.rlim_cur != 1 || limit.rlim_max != 2)
                return 1;
            fprintf(stderr, "cpu_probe_at=%zu\n", i);
            // Bound even on a kernel which fails to deliver SIGXCPU.
            clock_t start = clock();
            while (clock() - start < 3 * CLOCKS_PER_SEC) {}
            return 1;
        }
        if (i == count / 4 && !strcmp(mode, "memory")) {
            struct rlimit bound;
            if (getrlimit(RLIMIT_AS, &bound) || bound.rlim_cur != 32UL * 1024 * 1024) return 1;
            void *p = mmap(NULL, 64UL * 1024 * 1024, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p != MAP_FAILED || errno != ENOMEM) return 1;
            fprintf(stderr, "memory_limit_at=%zu\n", i);
            return 42;
        }
        if (fwrite(row, sizeof row, 1, file) != 1) return 1;
        if (i % 256 == 0 || i == count) {
            if (fflush(file) || fdatasync(fileno(file))) return 1;
        }
        // Stay below the mirror writer's two-second no-progress cutoff.
        if (slow && i%256==0 && usleep(20000)) return 1;
        if (pause && i==count/4) {
            fprintf(stderr, "paused_at=%zu\n",i);
            if (sleep(1)) return 1;
        }
        if (!strcmp(mode, "stall") && i == count / 4) {
            fprintf(stderr, "stall_at=%zu\n", i);
            sleep(10);
        }
    }
    if (mixed && (state.submitted!=count/7*2 || state.cancelled!=count/7 ||
                  state.reports!=count/7*4)) return 1;
    FILE *input = replay ? file : stdin;
    return fgetc(input) != EOF || ferror(input);
}

int main(int argc, char **argv) {
    const uint16_t one = 1;
    if (argc != 3 || *(const unsigned char *)&one != 1 ||
        (strcmp(argv[2],"mixed-slow") && strcmp(argv[2],"mixed-resume") &&
         strcmp(argv[2],"mixed") && strcmp(argv[2],"mixed-file") &&
         strcmp(argv[2],"mixed-cpu") && strcmp(argv[2],"mixed-memory") &&
         strcmp(argv[2], "pipeline-file") && strcmp(argv[2], "pipeline-cpu") &&
         strcmp(argv[2], "pipeline") && strcmp(argv[2], "stall") && strcmp(argv[2], "normal") &&
         strcmp(argv[2], "file") && strcmp(argv[2], "memory") && strcmp(argv[2], "cpu"))) return 2;
    char *end;
    unsigned long orders = strtoul(argv[1], &end, 10);
    if (*end || orders < 2 || orders > 200000) return 2;
    const int mixed=!strncmp(argv[2],"mixed",5);
    if (mixed && orders%4) return 2;
    const unsigned long count=mixed ? orders/2*7 : orders*2;
    char path[] = "./mirror-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || unlink(path)) return 1;
    FILE *file = fdopen(fd, "w+b");
    if (!file) return 1;
    const int limited=!strcmp(argv[2],"mixed-file") || !strcmp(argv[2],"file") || !strcmp(argv[2],"pipeline-file");
    if (limited && signal(SIGXFSZ, SIG_IGN) == SIG_ERR) return 1;
    errno = 0;
    int result = transfer(file, 0, argv[2], count);
    if (result && limited && errno == EFBIG) {
        fprintf(stderr, "file_limit=EFBIG\n");
        return 43;
    }
    if (result) return result;
    if (fseek(file, 0, SEEK_SET) || transfer(file, 1, argv[2], count) ||
        fclose(file)) return 1;
    fprintf(stderr, "verified=%lu bytes=%lu\n", count, count * 184);
    return 0;
}
