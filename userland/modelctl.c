#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>

/* Minimal streaming SHA-256 */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} sha256_ctx_t;

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR32(x,n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(sha256_ctx_t* ctx, const uint8_t data[64]) {
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4)
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j+1] << 16) | ((uint32_t)data[j+2] << 8) | data[j+3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ROR32(m[i-15], 7) ^ ROR32(m[i-15], 18) ^ (m[i-15] >> 3);
        uint32_t s1 = ROR32(m[i-2], 17) ^ ROR32(m[i-2], 19) ^ (m[i-2] >> 10);
        m[i] = m[i-16] + s0 + m[i-7] + s1;
    }
    uint32_t a=ctx->state[0], b=ctx->state[1], c=ctx->state[2], d=ctx->state[3];
    uint32_t e=ctx->state[4], f=ctx->state[5], g=ctx->state[6], h=ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + m[i];
        uint32_t S0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0]+=a; ctx->state[1]+=b; ctx->state[2]+=c; ctx->state[3]+=d;
    ctx->state[4]+=e; ctx->state[5]+=f; ctx->state[6]+=g; ctx->state[7]+=h;
}

static void sha256_init(sha256_ctx_t* ctx) {
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0]=0x6a09e667; ctx->state[1]=0xbb67ae85; ctx->state[2]=0x3c6ef372; ctx->state[3]=0xa54ff53a;
    ctx->state[4]=0x510e527f; ctx->state[5]=0x9b05688c; ctx->state[6]=0x1f83d9ab; ctx->state[7]=0x5be0cd19;
}

static void sha256_update(sha256_ctx_t* ctx, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final_hex(sha256_ctx_t* ctx, char hex[65]) {
    size_t i = ctx->datalen;
    ctx->data[i++] = 0x80;
    if (i > 56) {
        while (i < 64) ctx->data[i++] = 0;
        sha256_transform(ctx, ctx->data);
        i = 0;
    }
    while (i < 56) ctx->data[i++] = 0;
    ctx->bitlen += (uint64_t)ctx->datalen * 8ULL;
    for (int j = 0; j < 8; j++) ctx->data[63 - j] = (uint8_t)(ctx->bitlen >> (j * 8));
    sha256_transform(ctx, ctx->data);
    static const char hx[] = "0123456789abcdef";
    for (int w = 0; w < 8; w++) {
        for (int b = 0; b < 4; b++) {
            uint8_t v = (uint8_t)(ctx->state[w] >> (24 - b * 8));
            hex[(w * 4 + b) * 2] = hx[v >> 4];
            hex[(w * 4 + b) * 2 + 1] = hx[v & 0xF];
        }
    }
    hex[64] = '\0';
}

static int sha256_file(const char* path, char hex_out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t* buf = (uint8_t*)malloc(65536);
    if (!buf) { close(fd); return -1; }
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    ssize_t n;
    while ((n = read(fd, buf, 65536)) > 0) {
        sha256_update(&ctx, buf, (size_t)n);
    }
    free(buf);
    close(fd);
    if (n < 0) return -1;
    sha256_final_hex(&ctx, hex_out);
    return 0;
}

typedef struct {
    char name[64];
    char file[128];
    char license[64];
    char sha256[80];
    char url[256];
    char desc[256];
    uint64_t size_bytes;
} model_entry_t;

static int load_model_conf(const char* name, model_entry_t* out) {
    memset(out, 0, sizeof(*out));
    char path[256];
    snprintf(path, sizeof(path), "/etc/models.d/%s.conf", name);
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char* k = line;
        const char* v = eq + 1;
        if (strcmp(k, "name") == 0) snprintf(out->name, sizeof(out->name), "%s", v);
        else if (strcmp(k, "file") == 0) snprintf(out->file, sizeof(out->file), "%s", v);
        else if (strcmp(k, "license") == 0) snprintf(out->license, sizeof(out->license), "%s", v);
        else if (strcmp(k, "sha256") == 0) snprintf(out->sha256, sizeof(out->sha256), "%s", v);
        else if (strcmp(k, "url") == 0) snprintf(out->url, sizeof(out->url), "%s", v);
        else if (strcmp(k, "description") == 0) snprintf(out->desc, sizeof(out->desc), "%s", v);
        else if (strcmp(k, "size_bytes") == 0) out->size_bytes = strtoull(v, NULL, 10);
    }
    fclose(f);
    if (!out->name[0]) snprintf(out->name, sizeof(out->name), "%s", name);
    return out->file[0] ? 0 : -1;
}

static int cmd_list(void) {
    printf("%-18s %-12s %-8s %-10s %s\n", "NAME", "LICENSE", "SIZE_MB", "STATUS", "FILE");
    DIR* d = opendir("/etc/models.d");
    if (d) {
        struct dirent* de;
        while ((de = readdir(d)) != NULL) {
            size_t len = strlen(de->d_name);
            if (len < 6 || strcmp(de->d_name + len - 5, ".conf") != 0) continue;
            char mname[64];
            size_t nlen = len - 5;
            if (nlen >= sizeof(mname)) nlen = sizeof(mname) - 1;
            memcpy(mname, de->d_name, nlen);
            mname[nlen] = '\0';
            model_entry_t me;
            if (load_model_conf(mname, &me) == 0) {
                char mpath[256];
                snprintf(mpath, sizeof(mpath), "/var/models/%s", me.file);
                struct stat st;
                int installed = (stat(mpath, &st) == 0);
                unsigned long mb = (unsigned long)((installed ? (uint64_t)st.st_size : me.size_bytes) / (1024ULL * 1024ULL));
                printf("%-18s %-12s %-8lu %-10s %s\n",
                       me.name, me.license[0] ? me.license : "-", mb,
                       installed ? "installed" : "available", me.file);
            }
        }
        closedir(d);
    }
    return 0;
}

static int cmd_verify(const char* name) {
    model_entry_t me;
    if (load_model_conf(name, &me) != 0) {
        fprintf(stderr, "FAIL: unknown model '%s' in /etc/models.d/\n", name);
        return 1;
    }
    char mpath[256];
    snprintf(mpath, sizeof(mpath), "/var/models/%s", me.file);
    char actual[65];
    if (sha256_file(mpath, actual) != 0) {
        fprintf(stderr, "FAIL: cannot read %s: %s\n", mpath, strerror(errno));
        return 1;
    }
    if (strcmp(actual, me.sha256) != 0) {
        fprintf(stderr, "MODELCTL_VERIFY_FAIL %s expected=%s actual=%s\n", name, me.sha256, actual);
        return 1;
    }
    printf("MODELCTL_VERIFY_OK %s sha256=%s license=%s\n", name, actual, me.license);
    return 0;
}

static int cmd_rm(const char* name) {
    model_entry_t me;
    char mpath[256];
    if (load_model_conf(name, &me) == 0) {
        snprintf(mpath, sizeof(mpath), "/var/models/%s", me.file);
    } else {
        snprintf(mpath, sizeof(mpath), "/var/models/%s", name);
    }
    if (unlink(mpath) != 0) {
        fprintf(stderr, "FAIL: unlink %s failed: %s\n", mpath, strerror(errno));
        return 1;
    }
    printf("MODELCTL_RM_OK %s\n", name);
    return 0;
}

static int cmd_pull(const char* name, const char* from_path) {
    model_entry_t me;
    if (load_model_conf(name, &me) != 0) {
        fprintf(stderr, "FAIL: unknown model '%s' in /etc/models.d/\n", name);
        return 1;
    }
    mkdir("/var", 0755);
    mkdir("/var/models", 0755);

    char dst[256], tmp[280];
    snprintf(dst, sizeof(dst), "/var/models/%s", me.file);
    snprintf(tmp, sizeof(tmp), "/var/models/%s.tmp", me.file);

    if (from_path && from_path[0]) {
        int in_fd = open(from_path, O_RDONLY);
        if (in_fd < 0) {
            fprintf(stderr, "FAIL: cannot open source %s: %s\n", from_path, strerror(errno));
            return 1;
        }
        int out_fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (out_fd < 0) {
            close(in_fd);
            fprintf(stderr, "FAIL: cannot create %s: %s\n", tmp, strerror(errno));
            return 1;
        }
        uint8_t* buf = (uint8_t*)malloc(262144);
        sha256_ctx_t ctx;
        sha256_init(&ctx);
        ssize_t n;
        while ((n = read(in_fd, buf, 262144)) > 0) {
            sha256_update(&ctx, buf, (size_t)n);
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
                if (w <= 0) { free(buf); close(in_fd); close(out_fd); unlink(tmp); return 1; }
                off += w;
            }
        }
        free(buf);
        fsync(out_fd);
        close(in_fd);
        close(out_fd);
        char actual[65];
        sha256_final_hex(&ctx, actual);
        if (me.sha256[0] && strcmp(actual, me.sha256) != 0) {
            unlink(tmp);
            fprintf(stderr, "FAIL: SHA-256 mismatch on pull expected=%s actual=%s\n", me.sha256, actual);
            return 1;
        }
        if (rename(tmp, dst) != 0) {
            unlink(tmp);
            fprintf(stderr, "FAIL: atomic rename to %s failed: %s\n", dst, strerror(errno));
            return 1;
        }
        printf("MODELCTL_PULL_OK %s sha256=%s\n", name, actual);
        return 0;
    }

    fprintf(stderr, "Offline pull: supply --from <staged_gguf_path> or stage %s via hostbridge.\n", me.file);
    return 1;
}

static int cmd_benchmark(const char* name, int threads, int n_predict) {
    model_entry_t me;
    char mpath[256];
    if (load_model_conf(name, &me) == 0) {
        snprintf(mpath, sizeof(mpath), "/var/models/%s", me.file);
    } else {
        snprintf(mpath, sizeof(mpath), "%s", name);
    }
    char tbuf[16], nbuf[16];
    snprintf(tbuf, sizeof(tbuf), "%d", threads);
    snprintf(nbuf, sizeof(nbuf), "%d", n_predict);
    char* args[] = {
        (char*)"/bin/llama-myos",
        (char*)"--bench",
        (char*)"--model", mpath,
        (char*)"--threads", tbuf,
        (char*)"--n-predict", nbuf,
        NULL
    };
    execv("/bin/llama-myos", args);
    perror("/bin/llama-myos");
    return 127;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: modelctl <list|verify NAME|rm NAME|pull NAME [--from PATH]|benchmark NAME [--threads N] [--n-predict N]>\n");
        return 1;
    }
    if (strcmp(argv[1], "list") == 0) return cmd_list();
    if (strcmp(argv[1], "verify") == 0 && argc >= 3) return cmd_verify(argv[2]);
    if (strcmp(argv[1], "rm") == 0 && argc >= 3) return cmd_rm(argv[2]);
    if (strcmp(argv[1], "pull") == 0 && argc >= 3) {
        const char* from = NULL;
        for (int i = 3; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--from") == 0) from = argv[i + 1];
        }
        return cmd_pull(argv[2], from);
    }
    if (strcmp(argv[1], "benchmark") == 0 && argc >= 3) {
        int threads = 1, n_predict = 32;
        for (int i = 3; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--threads") == 0) threads = atoi(argv[i + 1]);
            else if (strcmp(argv[i], "--n-predict") == 0) n_predict = atoi(argv[i + 1]);
        }
        return cmd_benchmark(argv[2], threads, n_predict);
    }
    fprintf(stderr, "Unknown command: %s\n", argv[1]);
    return 1;
}
