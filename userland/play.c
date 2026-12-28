/*
 * userland/play.c - plays a WAV file on /dev/dsp.
 * Takes 8 and 16-bit PCM, mono or stereo, any sampling rate, and converts to 48 kHz 16-bit stereo.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define DSP_SYNC 0x5001
#define OUT_RATE 48000u

static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16(const uint8_t* p) { return p[0] | p[1] << 8; }

static int write_all(int fd, const void* data, size_t len) {
    const char* p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: play <file.wav>\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "play: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }

    uint8_t h[16];
    uint32_t channels = 0, rate = 0, bits = 0, left = 0;
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "play: %s is not a WAV file\n", argv[1]);
        return 1;
    }
    for (;;) {
        if (fread(h, 1, 8, f) != 8) {
            fprintf(stderr, "play: no sound data in %s\n", argv[1]);
            return 1;
        }
        uint32_t size = le32(h + 4);
        if (memcmp(h, "data", 4) == 0) {
            left = size;
            break;
        }
        uint32_t used = 0;
        if (memcmp(h, "fmt ", 4) == 0 && size >= 16) {
            if (fread(h, 1, 16, f) != 16) return 1;
            used = 16;
            channels = le16(h + 2);
            rate = le32(h + 4);
            bits = le16(h + 14);
            uint32_t format = le16(h);
            if (format != 1 && format != 0xFFFE) bits = 0; /* compressed or floating point */
        }
        if (size > 0x7FFFFFF0u || fseek(f, (long)(size - used + (size & 1)), SEEK_CUR) != 0) {
            fprintf(stderr, "play: %s is damaged\n", argv[1]);
            return 1;
        }
    }
    if ((channels != 1 && channels != 2) || (bits != 8 && bits != 16) || rate < 1000 || rate > 384000) {
        fprintf(stderr, "play: %s: only 8 or 16-bit PCM, mono or stereo\n", argv[1]);
        return 1;
    }

    int dsp = open("/dev/dsp", O_WRONLY);
    if (dsp < 0) {
        fprintf(stderr, "play: no sound card (/dev/dsp: %s)\n", strerror(errno));
        return 1;
    }

    static uint8_t in[16384];
    static int16_t out[4096];
    uint32_t frame = channels * bits / 8;
    size_t used = 0;
    uint32_t phase = 0; /* counts output samples against input samples, in units of 1/(rate * 48000) s */
    int failed = 0;
    while (left >= frame && !failed) {
        size_t want = left < sizeof(in) ? left : sizeof(in);
        size_t got = fread(in, 1, want - want % frame, f);
        got -= got % frame;
        if (!got) break; /* shorter than its header says */
        left -= (uint32_t)got;
        for (size_t i = 0; i < got && !failed; i += frame) {
            int16_t s[2];
            for (uint32_t c = 0; c < 2; c++) {
                const uint8_t* p = in + i + (c < channels ? c : 0) * bits / 8;
                s[c] = bits == 8 ? (int16_t)((p[0] - 128) * 256) : (int16_t)le16(p);
            }
            for (phase += OUT_RATE; phase >= rate; phase -= rate) {
                out[used++] = s[0];
                out[used++] = s[1];
                if (used == sizeof(out) / sizeof(out[0])) {
                    failed = write_all(dsp, out, sizeof(out)) != 0;
                    used = 0;
                    if (failed) break;
                }
            }
        }
    }
    if (!failed && used) failed = write_all(dsp, out, used * sizeof(out[0])) != 0;
    if (!failed) failed = ioctl(dsp, DSP_SYNC, 0) < 0;
    if (failed) fprintf(stderr, "play: %s\n", strerror(errno));
    close(dsp);
    fclose(f);
    return failed;
}
