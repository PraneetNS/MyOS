/*
 * userland/beep.c - plays a tone on /dev/dsp: beep [frequency in Hz] [milliseconds]
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define DSP_SYNC 0x5001
#define RATE 48000
#define FADE 240 /* 5 ms at each end, without which it clicks */

int main(int argc, char** argv) {
    int hz = argc > 1 ? atoi(argv[1]) : 880;
    int ms = argc > 2 ? atoi(argv[2]) : 200;
    if (argc > 3 || hz < 20 || hz > 20000 || ms < 10 || ms > 60000) {
        fprintf(stderr, "Usage: beep [20-20000 Hz] [10-60000 ms]\n");
        return 2;
    }
    int dsp = open("/dev/dsp", O_WRONLY);
    if (dsp < 0) {
        fprintf(stderr, "beep: no sound card (/dev/dsp: %s)\n", strerror(errno));
        return 1;
    }

    static int16_t out[4096];
    int total = RATE / 1000 * ms, failed = 0;
    for (int i = 0; i < total && !failed;) {
        size_t used = 0;
        for (; i < total && used < sizeof(out) / sizeof(out[0]); i++) {
            int edge = i < total - i ? i : total - i;
            double level = edge < FADE ? 8000.0 * edge / FADE : 8000.0;
            int16_t s = (int16_t)(level * sin(2 * M_PI * hz * (i % RATE) / RATE));
            out[used++] = s;
            out[used++] = s;
        }
        const char* p = (const char*)out;
        size_t len = used * sizeof(out[0]);
        while (len && !failed) {
            ssize_t n = write(dsp, p, len);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) failed = 1;
            else p += n, len -= (size_t)n;
        }
    }
    if (!failed) failed = ioctl(dsp, DSP_SYNC, 0) < 0;
    if (failed) fprintf(stderr, "beep: %s\n", strerror(errno));
    close(dsp);
    return failed;
}
