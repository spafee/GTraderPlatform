// PID 1 of a disposable diskless Linux guest. One role per kernel.
#include <sys/mount.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) ||
        mount("proc", "/proc", "proc", 0, NULL)) return 1;
    if (!freopen("/dev/ttyS0","r+",stdin) || dup2(0,1)<0 || dup2(0,2)<0) return 2;
    struct termios t;
    if (tcgetattr(0,&t)) return 3;
    cfmakeraw(&t);
    if (tcsetattr(0,TCSANOW,&t)) return 4;
    char cmd[1024];
    FILE *f=fopen("/proc/cmdline","r");
    if (!f || !fgets(cmd,sizeof(cmd),f)) return 5;
    fclose(f);
    puts("BOOTED");
    fflush(stdout);
    if (strstr(cmd,"role=origin")) {
        execl("/densevm","densevm","--vm-origin",NULL);
    } else if (strstr(cmd,"role=issuer")) {
        execl("/densevm","densevm","--vm-issuer",NULL);
    } else if (strstr(cmd,"role=live")) {
        execl("/actor","actor","live",NULL);
    }
    return 7;
}
