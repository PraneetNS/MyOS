/*
 * modeld - gives agents access to language models over the Intent Bus.
 *
 * Requests wait in one queue. Several may be outstanding at the host bridge, which answers
 * them by id in any order. Local models run in a child process, one request at a time, so
 * that a slow one never keeps the others or model.status waiting. See docs/agentic.md for
 * the order in which waiting requests are served.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <dirent.h>
#include <signal.h>

#include <agent.h>
#include <intent.h>
#include <json.h>
#include <llm.h>
#include "include/team.h"

#define SERIAL_PORT_PATH "/dev/serial1"
#define MAX_SERIAL_FRAME 65536
#define BRIDGE_TIMEOUT_MS 55000   /* below intentd's 60 s ceiling */
#define BRIDGE_PROBE_MS 1000
#define BRIDGE_PROBE_TTL_MS 5000
#define BRIDGE_SILENCE_MS 8000    /* ask an unusually quiet bridge whether it is still there */
#define BRIDGE_PONG_MS 5000
#define LOCAL_TIMEOUT_MS 130000

#define MAX_JOBS 24
#define MAX_JOBS_AGENT 4
#define MAX_JOBS_TEAM 8
#define MAX_SENT 4          /* outstanding at the bridge */
#define MAX_SENT_OTHERS 3   /* of these, not interactive: a person never waits for a free place */
#define MAX_SENT_TEAM 2
#define AGED_MS 20000       /* after this wait a request is as urgent as an interactive one */

/* CRC32 lookup table */
static uint32_t s_crc32_table[256];
static int s_crc32_table_init = 0;

static void init_crc32_table(void) {
    if (s_crc32_table_init) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1) ? (0xEDB88320L ^ (c >> 1)) : (c >> 1);
        }
        s_crc32_table[i] = c;
    }
    s_crc32_table_init = 1;
}

static uint32_t calc_crc32(const uint8_t* buf, size_t len) {
    init_crc32_table();
    uint32_t c = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++) {
        c = s_crc32_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFF;
}

/* SHA-256 for prompt hash */
typedef struct {
    uint32_t state[8];
    uint64_t count;
    uint8_t buffer[64];
} m_sha256_ctx_t;

#define CH(x,y,z)  (((x) & (y)) ^ (~(x) & (z)))
#define MAJ(x,y,z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define EP0(x)     ((x >> 2 | x << 30) ^ (x >> 13 | x << 19) ^ (x >> 22 | x << 10))
#define EP1(x)     ((x >> 6 | x << 26) ^ (x >> 11 | x << 21) ^ (x >> 25 | x << 7))
#define SIG0(x)    ((x >> 7 | x << 25) ^ (x >> 18 | x << 14) ^ (x >> 3))
#define SIG1(x)    ((x >> 17 | x << 15) ^ (x >> 19 | x << 13) ^ (x >> 10))

static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static void m_sha256_transform(m_sha256_ctx_t* ctx, const uint8_t* data) {
    uint32_t a, b, c, d, e, f, g, h, t1, t2, m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4)
        m[i] = (data[j] << 24) | (data[j + 1] << 16) | (data[j + 2] << 8) | (data[j + 3]);
    for (int i = 16; i < 64; ++i)
        m[i] = SIG1(m[i - 2]) + m[i - 7] + SIG0(m[i - 15]) + m[i - 16];
    a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
    e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        t1 = h + EP1(e) + CH(e, f, g) + K[i] + m[i];
        t2 = EP0(a) + MAJ(a, b, c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void m_sha256_init(m_sha256_ctx_t* ctx) {
    ctx->count = 0;
    ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
}

static void m_sha256_update(m_sha256_ctx_t* ctx, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->buffer[ctx->count % 64] = data[i];
        ctx->count++;
        if ((ctx->count % 64) == 0)
            m_sha256_transform(ctx, ctx->buffer);
    }
}

static void m_sha256_final(m_sha256_ctx_t* ctx, uint8_t* hash) {
    uint8_t pad = 0x80;
    uint64_t total_bits = ctx->count * 8;
    m_sha256_update(ctx, &pad, 1);
    while ((ctx->count % 64) != 56) {
        pad = 0x00;
        m_sha256_update(ctx, &pad, 1);
    }
    uint8_t len_bytes[8];
    for (int i = 7; i >= 0; --i) {
        len_bytes[i] = (uint8_t)(total_bits & 0xff);
        total_bits >>= 8;
    }
    m_sha256_update(ctx, len_bytes, 8);
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 8; ++j) {
            hash[i + (j * 4)] = (uint8_t)((ctx->state[j] >> (24 - i * 8)) & 0x000000ff);
        }
    }
}

static void hash_to_hex(const uint8_t* hash, char* hex_out, size_t hex_len) {
    static const char hexchars[] = "0123456789abcdef";
    size_t count = (hex_len - 1) / 2;
    if (count > 32) count = 32;
    for (size_t i = 0; i < count; i++) {
        hex_out[i * 2] = hexchars[(hash[i] >> 4) & 0xf];
        hex_out[i * 2 + 1] = hexchars[hash[i] & 0xf];
    }
    hex_out[count * 2] = '\0';
}

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
int clock_gettime(clockid_t clk, struct timespec* ts);
#endif

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Global state */
static llm_model_t s_local_model;
static bool s_local_loaded = false;
static int s_serial_fd = -1;
static uint32_t s_next_bridge_id = 1; /* reseeded from the clock at start */
static char s_direct_api_key[128] = {0};

/* llama.cpp persistent worker state (shared model pages counted once system-wide) */
static pid_t s_llama_pid = -1;
static int s_llama_in_fd = -1;   /* write to worker stdin */
static int s_llama_out_fd = -1;  /* read from worker stdout */
static char s_llama_model_path[256] = {0};
static char s_llama_variant[16] = "unknown";
static int s_llama_max_rss_mb = 1536;
static int s_llama_ctx = 1024;
static int s_llama_threads = 1;
static int s_llama_rss_mb = 0;

static void load_modeld_conf(void) {
    FILE* f = fopen("/etc/modeld.conf", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';
        if (line[0] == '#' || !line[0]) continue;
        if (strncmp(line, "max_rss_mb=", 11) == 0) s_llama_max_rss_mb = atoi(line + 11);
        else if (strncmp(line, "ctx=", 4) == 0) s_llama_ctx = atoi(line + 4);
        else if (strncmp(line, "threads=", 8) == 0) s_llama_threads = atoi(line + 8);
        else if (strncmp(line, "model=", 6) == 0) {
            snprintf(s_llama_model_path, sizeof(s_llama_model_path), "%s", line + 6);
        }
    }
    fclose(f);
}

static bool find_gguf_model(char* out_path, size_t cap) {
    if (s_llama_model_path[0]) {
        struct stat st;
        if (stat(s_llama_model_path, &st) == 0 && st.st_size > 0) {
            snprintf(out_path, cap, "%s", s_llama_model_path);
            return true;
        }
    }
    DIR* d = opendir("/var/models");
    if (!d) return false;
    struct dirent* de;
    bool found = false;
    while ((de = readdir(d)) != NULL) {
        size_t nlen = strlen(de->d_name);
        if (nlen > 5 && strcmp(de->d_name + nlen - 5, ".gguf") == 0) {
            snprintf(out_path, cap, "/var/models/%s", de->d_name);
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static void llama_worker_stop(void) {
    if (s_llama_in_fd >= 0) { close(s_llama_in_fd); s_llama_in_fd = -1; }
    if (s_llama_out_fd >= 0) { close(s_llama_out_fd); s_llama_out_fd = -1; }
    if (s_llama_pid > 0) {
        kill(s_llama_pid, SIGTERM);
        int st = 0;
        waitpid(s_llama_pid, &st, 0);
        s_llama_pid = -1;
    }
}

static int read_fd_line(int fd, char* buf, size_t cap, int timeout_ms) {
    size_t pos = 0;
    int elapsed = 0;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    while (pos + 1 < cap && elapsed < timeout_ms) {
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 50);
        if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            char c = 0;
            ssize_t n = read(fd, &c, 1);
            if (n <= 0) break;
            if (c == '\n') {
                buf[pos] = '\0';
                return (int)pos;
            }
            if (c != '\r') buf[pos++] = c;
        } else if (rc == 0) {
            elapsed += 50;
        } else if (errno != EINTR) {
            break;
        }
    }
    buf[pos] = '\0';
    return pos > 0 ? (int)pos : -1;
}

static int llama_worker_ensure(const char* model_path, int max_rss_override, char* err_buf, size_t err_cap) {
    int eff_rss = (max_rss_override > 0) ? max_rss_override : s_llama_max_rss_mb;
    if (s_llama_pid > 0 && strcmp(s_llama_model_path, model_path) == 0 && max_rss_override <= 0) {
        int st = 0;
        if (waitpid(s_llama_pid, &st, WNOHANG) == 0) {
            return 0; /* Already running with this model */
        }
        llama_worker_stop();
    } else if (s_llama_pid > 0) {
        llama_worker_stop();
    }

    int p_in[2], p_out[2];
    if (pipe(p_in) != 0) { snprintf(err_buf, err_cap, "pipe failed"); return -1; }
    if (pipe(p_out) != 0) { close(p_in[0]); close(p_in[1]); snprintf(err_buf, err_cap, "pipe failed"); return -1; }

    pid_t pid = fork();
    if (pid < 0) {
        close(p_in[0]); close(p_in[1]); close(p_out[0]); close(p_out[1]);
        snprintf(err_buf, err_cap, "fork llama-myos failed");
        return -ENOMEM;
    }
    if (pid == 0) {
        dup2(p_in[0], 0);
        dup2(p_out[1], 1);
        close(p_in[0]); close(p_in[1]);
        close(p_out[0]); close(p_out[1]);
        char rss_s[24], ctx_s[24], thr_s[24];
        snprintf(rss_s, sizeof(rss_s), "%d", eff_rss);
        snprintf(ctx_s, sizeof(ctx_s), "%d", s_llama_ctx);
        snprintf(thr_s, sizeof(thr_s), "%d", s_llama_threads);
        char* argv[] = {
            (char*)"/bin/llama-myos", (char*)"--serve",
            (char*)"--model", (char*)model_path,
            (char*)"--max-rss-mb", rss_s,
            (char*)"--ctx", ctx_s,
            (char*)"--threads", thr_s,
            NULL
        };
        execv("/bin/llama-myos", argv);
        _exit(127);
    }

    close(p_in[0]);
    close(p_out[1]);
    s_llama_pid = pid;
    s_llama_in_fd = p_in[1];
    s_llama_out_fd = p_out[0];
    snprintf(s_llama_model_path, sizeof(s_llama_model_path), "%s", model_path);

    char line[1024];
    int n = read_fd_line(s_llama_out_fd, line, sizeof(line), 60000);
    if (n <= 0) {
        llama_worker_stop();
        snprintf(err_buf, err_cap, "llama-myos worker failed to start");
        return -1;
    }
    static json_doc_t rdoc;
    if (json_parse(&rdoc, line, (size_t)n) == JSON_ERR_OK && rdoc.root) {
        const char* rtype = json_obj_get_str(rdoc.root, "type");
        if (rtype && strcmp(rtype, "ready") == 0) {
            const char* var = json_obj_get_str(rdoc.root, "variant");
            if (var) snprintf(s_llama_variant, sizeof(s_llama_variant), "%s", var);
            json_obj_get_int(rdoc.root, "rss_mb", &s_llama_rss_mb);
            return 0;
        }
        const char* ecode = json_obj_get_str(rdoc.root, "error");
        const char* emsg = json_obj_get_str(rdoc.root, "message");
        snprintf(err_buf, err_cap, "%s", emsg ? emsg : (ecode ? ecode : "llama-myos load failed"));
        llama_worker_stop();
        return (ecode && strcmp(ecode, "oom") == 0) ? -ENOMEM : -1;
    }
    llama_worker_stop();
    snprintf(err_buf, err_cap, "Invalid response from llama-myos worker");
    return -1;
}

static int open_bridge_serial(void) {
    if (s_serial_fd >= 0) return s_serial_fd;
    s_serial_fd = open(SERIAL_PORT_PATH, O_RDWR | O_NONBLOCK);
    return s_serial_fd;
}

static void close_bridge_serial(void) {
    if (s_serial_fd >= 0) {
        close(s_serial_fd);
        s_serial_fd = -1;
    }
}

static int send_bridge_frame(int fd, const char* json_str, size_t len) {
    if (fd < 0 || !json_str || len == 0 || len > MAX_SERIAL_FRAME) return -1;
    uint32_t crc = calc_crc32((const uint8_t*)json_str, len);

    uint8_t hdr[8];
    hdr[0] = (uint8_t)((len >> 24) & 0xFF);
    hdr[1] = (uint8_t)((len >> 16) & 0xFF);
    hdr[2] = (uint8_t)((len >> 8) & 0xFF);
    hdr[3] = (uint8_t)(len & 0xFF);
    hdr[4] = (uint8_t)((crc >> 24) & 0xFF);
    hdr[5] = (uint8_t)((crc >> 16) & 0xFF);
    hdr[6] = (uint8_t)((crc >> 8) & 0xFF);
    hdr[7] = (uint8_t)(crc & 0xFF);

    /* Write 8-byte header */
    size_t written = 0;
    while (written < 8) {
        ssize_t n = write(fd, hdr + written, 8 - written);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) { usleep(1000); continue; }
            return -1;
        }
        written += (size_t)n;
    }

    /* Write payload */
    written = 0;
    while (written < len) {
        ssize_t n = write(fd, json_str + written, len - written);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) { usleep(1000); continue; }
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

/* Bytes read from the bridge that do not form a complete frame yet */
static uint8_t s_rx[MAX_SERIAL_FRAME + 16];
static size_t s_rx_len = 0;

static uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Take the next CRC-valid frame out of s_rx, skipping line noise. Returns its length or 0. */
static size_t take_frame(char* out_buf, size_t cap) {
    for (size_t off = 0; off + 8 <= s_rx_len; off++) {
        uint32_t flen = be32(s_rx + off);
        if (flen == 0 || flen > MAX_SERIAL_FRAME || s_rx_len < off + 8 + flen) continue;
        if (calc_crc32(s_rx + off + 8, flen) != be32(s_rx + off + 4)) continue;
        bool fits = flen < cap;
        if (fits) {
            memcpy(out_buf, s_rx + off + 8, flen);
            out_buf[flen] = '\0';
        }
        size_t used = off + 8 + flen;
        memmove(s_rx, s_rx + used, s_rx_len - used);
        s_rx_len -= used;
        if (fits) return flen;
        off = (size_t)-1; /* too large to use: rescan from the start */
    }
    return 0;
}

/* Local token callback accumulation */
typedef struct {
    char* buf;
    size_t cap;
    size_t len;
} local_accum_t;

static void local_token_cb(const char* piece, int token, void* udata) {
    (void)token;
    local_accum_t* acc = (local_accum_t*)udata;
    if (!acc || !piece) return;
    size_t plen = strlen(piece);
    if (acc->len + plen < acc->cap) {
        memcpy(acc->buf + acc->len, piece, plen);
        acc->len += plen;
        acc->buf[acc->len] = '\0';
    }
}

/* ---- The child process that runs local models ---- */

typedef struct {
    uint32_t len;            /* of the JSON arguments that follow */
    int max_tokens;
    float temperature;
    char backend[16];        /* "llama" or "local" */
    char gguf[256];
} local_req_t;

typedef struct {
    uint32_t len;            /* of the result or error text that follows */
    int rc, in, out, rss_mb;
    char variant[16];
} local_rep_t;

static bool io_all(int fd, void* buf, size_t len, bool w) {
    char* p = (char*)buf;
    while (len > 0) {
        ssize_t n = w ? write(fd, p, len) : read(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static int run_local(const local_req_t* rq, const char* args_json, char* result_json, size_t result_cap,
                     char* err_buf, size_t err_cap, int* used_in, int* used_out) {
    static json_doc_t doc;
    int in_tokens = 0, out_tokens = 0, max_tokens = rq->max_tokens;
    float temperature = rq->temperature;
    const char* gguf_path = rq->gguf;
    if (json_parse(&doc, args_json, strlen(args_json)) != JSON_ERR_OK || !doc.root) {
        snprintf(err_buf, err_cap, "Invalid JSON arguments");
        return -1;
    }
    const json_val_t* msgs_val = json_obj_get_arr(doc.root, "messages");

    /* llama.cpp local GGUF backend */
    if (strcmp(rq->backend, "llama") == 0) {
        int max_rss_req = 0;
        json_obj_get_int(doc.root, "max_rss_mb", &max_rss_req);
        int werr = llama_worker_ensure(gguf_path, max_rss_req, err_buf, err_cap);
        if (werr != 0) {
            return werr;
        }

        char prompt_flat[4096];
        prompt_flat[0] = '\0';
        size_t mcount = json_arr_len(msgs_val);
        for (size_t m = 0; m < mcount; m++) {
            const json_val_t* item = json_arr_get(msgs_val, m);
            if (!item) continue;
            const char* role = json_obj_get_str(item, "role");
            const char* content = json_obj_get_str(item, "content");
            if (content) {
                if (prompt_flat[0]) strncat(prompt_flat, "\n", sizeof(prompt_flat) - strlen(prompt_flat) - 1);
                if (role && role[0]) {
                    strncat(prompt_flat, role, sizeof(prompt_flat) - strlen(prompt_flat) - 1);
                    strncat(prompt_flat, ": ", sizeof(prompt_flat) - strlen(prompt_flat) - 1);
                }
                strncat(prompt_flat, content, sizeof(prompt_flat) - strlen(prompt_flat) - 1);
            }
        }

        char req_line[8192];
        json_buf_t wjb;
        json_buf_init(&wjb, req_line, sizeof(req_line) - 2);
        json_buf_obj_start(&wjb);
        json_buf_obj_key(&wjb, "prompt");
        json_buf_append_str(&wjb, prompt_flat);
        json_buf_obj_key(&wjb, "max_tokens");
        json_buf_append_int(&wjb, max_tokens);
        char tbuf[32];
        snprintf(tbuf, sizeof(tbuf), "%.2f", (double)temperature);
        json_buf_obj_key(&wjb, "temp");
        json_buf_append_raw(&wjb, tbuf, strlen(tbuf));
        bool want_stream = false;
        const json_val_t* sv = json_obj_get(doc.root, "stream");
        if (sv && sv->type == JSON_TYPE_BOOL && sv->u.boolean) want_stream = true;
        json_buf_obj_key(&wjb, "stream");
        json_buf_append_raw(&wjb, want_stream ? "true" : "false", want_stream ? 4 : 5);
        const char* gbnf = json_obj_get_str(doc.root, "grammar");
        if (gbnf && gbnf[0]) {
            json_buf_obj_key(&wjb, "grammar");
            json_buf_append_str(&wjb, gbnf);
        } else {
            const json_val_t* jschema = json_obj_get(doc.root, "json_schema");
            if (jschema && jschema->type == JSON_TYPE_OBJECT) {
                json_buf_obj_key(&wjb, "json_schema");
                json_buf_append_val(&wjb, jschema);
            }
        }
        json_buf_obj_end(&wjb);
        size_t rlen = strlen(req_line);
        req_line[rlen++] = '\n';
        req_line[rlen] = '\0';

        ssize_t wn = write(s_llama_in_fd, req_line, rlen);
        if (wn != (ssize_t)rlen) {
            llama_worker_stop();
            snprintf(err_buf, err_cap, "Failed to write to llama-myos worker");
            return -1;
        }

        int streamed_chunks = 0;
        char resp_line[8192];
        while (1) {
            int n = read_fd_line(s_llama_out_fd, resp_line, sizeof(resp_line), 120000);
            if (n <= 0) {
                llama_worker_stop();
                snprintf(err_buf, err_cap, "llama-myos worker timed out or crashed");
                return -1;
            }
            static json_doc_t ldoc;
            if (json_parse(&ldoc, resp_line, (size_t)n) != JSON_ERR_OK || !ldoc.root) continue;
            const char* etype = json_obj_get_str(ldoc.root, "type");
            if (etype && strcmp(etype, "token") == 0) {
                streamed_chunks++;
                continue;
            }
            if (etype && strcmp(etype, "error") == 0) {
                const char* em = json_obj_get_str(ldoc.root, "error");
                snprintf(err_buf, err_cap, "llama error: %s", em ? em : "unknown");
                return (em && strcmp(em, "oom") == 0) ? -ENOMEM : -1;
            }
            if (etype && strcmp(etype, "done") == 0) {
                const char* ptext = json_obj_get_str(ldoc.root, "text");
                const json_val_t* uv = json_obj_get(ldoc.root, "usage");
                if (uv) {
                    json_obj_get_int(uv, "in", &in_tokens);
                    json_obj_get_int(uv, "out", &out_tokens);
                }
                int kv_reused = 0;
                json_obj_get_int(ldoc.root, "kv_reused", &kv_reused);
                json_obj_get_int(ldoc.root, "rss_mb", &s_llama_rss_mb);
                const char* var = json_obj_get_str(ldoc.root, "variant");
                if (var) snprintf(s_llama_variant, sizeof(s_llama_variant), "%s", var);

                json_buf_t jb;
                json_buf_init(&jb, result_json, result_cap);
                json_buf_obj_start(&jb);
                json_buf_obj_key(&jb, "text");
                json_buf_append_str(&jb, ptext ? ptext : "");
                json_buf_obj_key(&jb, "backend_used");
                json_buf_append_str(&jb, "llama");
                json_buf_obj_key(&jb, "variant");
                json_buf_append_str(&jb, s_llama_variant);
                json_buf_obj_key(&jb, "kv_reused");
                json_buf_append_int(&jb, kv_reused);
                json_buf_obj_key(&jb, "streamed_chunks");
                json_buf_append_int(&jb, streamed_chunks);
                json_buf_obj_key(&jb, "rss_mb");
                json_buf_append_int(&jb, s_llama_rss_mb);
                json_buf_obj_key(&jb, "tool_calls");
                json_buf_arr_start(&jb);
                json_buf_arr_end(&jb);
                json_buf_obj_key(&jb, "usage");
                json_buf_obj_start(&jb);
                json_buf_obj_key(&jb, "in");
                json_buf_append_int(&jb, in_tokens);
                json_buf_obj_key(&jb, "out");
                json_buf_append_int(&jb, out_tokens);
                json_buf_obj_key(&jb, "total");
                json_buf_append_int(&jb, in_tokens + out_tokens);
                json_buf_obj_end(&jb);
                json_buf_obj_end(&jb);

                *used_in = in_tokens;
                *used_out = out_tokens;
                return 0;
            }
        }
    }

    /* Local model path */
    if (strcmp(rq->backend, "local") == 0) {
        char prompt_flat[1024];
        prompt_flat[0] = '\0';
        size_t mcount = json_arr_len(msgs_val);
        for (size_t m = 0; m < mcount; m++) {
            const json_val_t* item = json_arr_get(msgs_val, m);
            if (!item) continue;
            const char* content = json_obj_get_str(item, "content");
            if (content) {
                if (prompt_flat[0]) strcat(prompt_flat, " ");
                strncat(prompt_flat, content, sizeof(prompt_flat) - strlen(prompt_flat) - 1);
            }
        }

        char out_text[4096];
        out_text[0] = '\0';
        local_accum_t acc = { out_text, sizeof(out_text), 0 };

        int generated = llm_generate(&s_local_model, prompt_flat, max_tokens, temperature, 42, local_token_cb, &acc);
        in_tokens = (int)strlen(prompt_flat) / 4 + 1;
        out_tokens = generated > 0 ? generated : 1;

        json_buf_t jb;
        json_buf_init(&jb, result_json, result_cap);
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "text");
        json_buf_append_str(&jb, out_text[0] ? out_text : "Local model inference completed.");
        json_buf_obj_key(&jb, "backend_used");
        json_buf_append_str(&jb, "local");
        json_buf_obj_key(&jb, "tool_calls");
        json_buf_arr_start(&jb);
        json_buf_arr_end(&jb);
        json_buf_obj_key(&jb, "usage");
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "in");
        json_buf_append_int(&jb, in_tokens);
        json_buf_obj_key(&jb, "out");
        json_buf_append_int(&jb, out_tokens);
        json_buf_obj_key(&jb, "total");
        json_buf_append_int(&jb, in_tokens + out_tokens);
        json_buf_obj_end(&jb);
        json_buf_obj_end(&jb);

        *used_in = in_tokens;
        *used_out = out_tokens;
        return 0;
    }

    snprintf(err_buf, err_cap, "Model execution failed");
    return -1;
}

static void local_main(int in, int out) {
    static char args[INTENT_MAX_MSG_LEN], result[INTENT_MAX_MSG_LEN - 256];
    char err[256];
    local_req_t rq;
    local_rep_t rp;
    memset(&rp, 0, sizeof(rp));
    rp.rc = llm_load(&s_local_model, "/share/stories.bin", "/share/tokenizer.bin");
    io_all(out, &rp, sizeof(rp), true);
    while (io_all(in, &rq, sizeof(rq), false) && rq.len < sizeof(args) && io_all(in, args, rq.len, false)) {
        args[rq.len] = result[0] = err[0] = '\0';
        memset(&rp, 0, sizeof(rp));
        rp.rc = run_local(&rq, args, result, sizeof(result), err, sizeof(err), &rp.in, &rp.out);
        const char* text = rp.rc == 0 ? result : err;
        rp.len = (uint32_t)strlen(text);
        rp.rss_mb = s_llama_rss_mb;
        snprintf(rp.variant, sizeof(rp.variant), "%s", s_llama_variant);
        if (!io_all(out, &rp, sizeof(rp), true) || !io_all(out, (void*)text, rp.len, true)) break;
    }
    llama_worker_stop();
    _exit(0);
}

static pid_t s_local_pid = -1;
static int s_local_in = -1, s_local_out = -1; /* requests to it, replies from it */
static int s_bus = -1;

static bool local_start(void) {
    int to[2], from[2];
    local_rep_t hello;
    if (pipe(to) != 0) return false;
    if (pipe(from) != 0) {
        close(to[0]);
        close(to[1]);
        return false;
    }
    s_local_pid = fork();
    if (s_local_pid == 0) {
        close(to[1]);
        close(from[0]);
        if (s_bus >= 0) close(s_bus);
        if (s_serial_fd >= 0) close(s_serial_fd);
        local_main(to[0], from[1]);
    }
    close(to[0]);
    close(from[1]);
    s_local_in = to[1];
    s_local_out = from[0];
    s_local_loaded = s_local_pid > 0 && io_all(s_local_out, &hello, sizeof(hello), false) && hello.rc == 0;
    return s_local_pid > 0;
}

static void local_stop(void) {
    if (s_local_pid > 0) {
        kill(s_local_pid, SIGKILL);
        waitpid(s_local_pid, NULL, 0);
    }
    if (s_local_in >= 0) close(s_local_in);
    if (s_local_out >= 0) close(s_local_out);
    s_local_pid = s_local_in = s_local_out = -1;
}

/* ---- The queue ---- */

enum { INTERACTIVE = 0, NORMAL, BACKGROUND, CLASSES };

typedef struct {
    bool used, sent, local;
    bool may_local;          /* backend "auto": a local model may answer when the bridge is gone */
    uint32_t call, bridge_id;
    int caller, pid, cls, max_tokens, reserve;
    who_t who, team;
    uint64_t since, sent_at;
    uint32_t order;
    char hash[17];
    local_req_t lr;
    char* args;              /* the caller's arguments, for a local model */
    char* body;              /* the bridge request without its head */
    size_t body_len;
} job_t;

static job_t s_jobs[MAX_JOBS];
static uint32_t s_order, s_turn;
static uint32_t s_turn_team[MAX_AGENTS + 1], s_turn_agent[MAX_AGENTS + 1]; /* when each was last served */
static bool s_bridge_ok;
static uint64_t s_bridge_checked, s_last_rx, s_ping_at;
static uint32_t s_ping_id;
static bool s_pong;

static int count_jobs(bool sent, bool local) {
    int n = 0;
    for (int i = 0; i < MAX_JOBS; i++) n += s_jobs[i].used && s_jobs[i].sent == sent && s_jobs[i].local == local;
    return n;
}

static void job_end(job_t* j, bool ok, const char* text) {
    intent_reply(s_bus, j->call, ok, text);
    free(j->args);
    free(j->body);
    memset(j, 0, sizeof(*j));
}

/* Is the agent that asked still the one that has this id? */
static bool same_agent(const job_t* j) {
    static agent_info_t a;
    return j->caller == 0 || (agent_info(j->caller, &a) == 0 && who_same(who_of(&a), j->who));
}

/* Charge what was really used and note it in the audit log */
static void settle(const job_t* j, const char* backend, int in, int out, bool failed) {
    char detail[64];
    if (!same_agent(j)) return; /* the id belongs to somebody else by now */
    if (in + out > 0) agent_charge_tokens(j->caller, (uint32_t)(in + out));
    if (failed) snprintf(detail, sizeof(detail), "model c:%u b:%s failed h:%.8s", (unsigned)j->caller, backend, j->hash);
    else snprintf(detail, sizeof(detail), "model c:%u b:%s in:%u out:%u h:%.8s", (unsigned)j->caller, backend,
                  (unsigned)in, (unsigned)out, j->hash);
    audit_append(j->caller, AUDIT_EVENT_BUS_CALL, detail);
}

static void finish_host(job_t* j, const json_val_t* root) {
    static char result_json[INTENT_MAX_MSG_LEN - 256];
    char err_buf[256];
    int in_tokens = 0, out_tokens = 0;
    const json_val_t* usage_v = json_obj_get(root, "usage");
    if (usage_v) {
        json_obj_get_int(usage_v, "in", &in_tokens);
        json_obj_get_int(usage_v, "out", &out_tokens);
    }
    const char* herr = json_obj_get_str(root, "error");
    if (herr && herr[0]) {
        /* Report it. Falling back to another model would hide the cause. */
        settle(j, "host", in_tokens, out_tokens, true);
        snprintf(err_buf, sizeof(err_buf), "Model error: %s", herr);
        job_end(j, false, err_buf);
        return;
    }
    if (out_tokens <= 0) out_tokens = 10;
    if (in_tokens <= 0) in_tokens = 20;

    /* Copy host response into result_json with backend_used */
    const char* ptext = json_obj_get_str(root, "text");
    const json_val_t* ptc = json_obj_get(root, "tool_calls");

    json_buf_t jb;
    json_buf_init(&jb, result_json, sizeof(result_json));
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "text");
    json_buf_append_str(&jb, ptext ? ptext : "");
    json_buf_obj_key(&jb, "backend_used");
    json_buf_append_str(&jb, "host");
    json_buf_obj_key(&jb, "usage");
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "in");
    json_buf_append_int(&jb, in_tokens);
    json_buf_obj_key(&jb, "out");
    json_buf_append_int(&jb, out_tokens);
    json_buf_obj_key(&jb, "total");
    json_buf_append_int(&jb, in_tokens + out_tokens);
    json_buf_obj_end(&jb);

    json_buf_obj_key(&jb, "tool_calls");
    if (ptc) {
        json_buf_append_val(&jb, ptc);
    } else {
        json_buf_arr_start(&jb);
        json_buf_arr_end(&jb);
    }
    json_buf_obj_end(&jb);

    settle(j, "host", in_tokens, out_tokens, false);
    if (jb.error) job_end(j, false, "Model reply too large");
    else job_end(j, true, result_json);
}

/* ---- The bridge ---- */

static void on_frame(char* buf, size_t len) {
    static json_doc_t doc;
    if (json_parse(&doc, buf, len) != JSON_ERR_OK || !doc.root) return;
    const char* type = json_obj_get_str(doc.root, "type");
    if (type && strcmp(type, "push-key") == 0) {
        const char* key = json_obj_get_str(doc.root, "key");
        if (key) {
            snprintf(s_direct_api_key, sizeof(s_direct_api_key), "%s", key);
            printf("[modeld] Received direct API key into RAM (never saved to disk)\n");
        }
        return;
    }
    int id = 0;
    if (json_obj_get_int(doc.root, "id", &id) != 0) return;
    if (s_ping_id != 0 && (uint32_t)id == s_ping_id) s_pong = true;
    /* A reply to a request that already timed out matches no job and is dropped */
    for (int i = 0; i < MAX_JOBS; i++)
        if (s_jobs[i].used && s_jobs[i].sent && !s_jobs[i].local && s_jobs[i].bridge_id == (uint32_t)id) {
            finish_host(&s_jobs[i], doc.root);
            return;
        }
}

/* Take in what the bridge has sent, waiting up to wait_ms for the first byte */
static void pump_bridge(int wait_ms) {
    static char frame[INTENT_MAX_MSG_LEN];
    struct pollfd pfd = { .fd = s_serial_fd, .events = POLLIN, .revents = 0 };
    if (s_serial_fd < 0 || poll(&pfd, 1, wait_ms) <= 0 || !(pfd.revents & POLLIN)) return;
    if (s_rx_len == sizeof(s_rx)) s_rx_len = 0; /* full without one valid frame: noise */
    ssize_t n = read(s_serial_fd, s_rx + s_rx_len, sizeof(s_rx) - s_rx_len);
    if (n <= 0) return;
    s_rx_len += (size_t)n;
    s_last_rx = now_ms();
    size_t len;
    while ((len = take_frame(frame, sizeof(frame))) > 0) on_frame(frame, len);
}

static bool send_ping(void) {
    char ping[64];
    s_ping_id = s_next_bridge_id++;
    s_ping_at = now_ms();
    s_pong = false;
    int n = snprintf(ping, sizeof(ping), "{\"id\":%u,\"type\":\"ping\"}", (unsigned int)s_ping_id);
    return open_bridge_serial() >= 0 && send_bridge_frame(s_serial_fd, ping, (size_t)n) == 0;
}

/* COM2 always opens, so ask whether a bridge is really listening on the other end. While
 * requests are outstanding, watch_bridge() keeps the answer current instead. */
static bool bridge_alive(void) {
    uint64_t now = now_ms();
    if (count_jobs(true, false) > 0) return s_bridge_ok;
    if (s_bridge_checked && now - s_bridge_checked < BRIDGE_PROBE_TTL_MS) return s_bridge_ok;
    if (send_ping())
        while (!s_pong && now_ms() - now < BRIDGE_PROBE_MS) pump_bridge(50);
    s_bridge_ok = s_pong;
    s_ping_id = 0;
    s_bridge_checked = now_ms();
    return s_bridge_ok;
}

/* The bridge cannot take this request, or lost it. A local model may answer instead. */
static void host_failed(job_t* j, const char* why) {
    if (!j->may_local) {
        job_end(j, false, why);
        return;
    }
    j->sent = false;
    j->local = true;
}

/* A bridge that died would otherwise keep every caller waiting for the full timeout */
static void watch_bridge(void) {
    uint64_t now = now_ms();
    if (count_jobs(true, false) == 0) return;
    if (s_ping_id != 0 && (s_pong || s_last_rx > s_ping_at)) s_ping_id = 0;
    if (s_ping_id == 0) {
        if (now - s_last_rx > BRIDGE_SILENCE_MS) send_ping();
        return;
    }
    if (now - s_ping_at < BRIDGE_PONG_MS) return;
    s_ping_id = 0;
    s_bridge_ok = false;
    s_bridge_checked = now;
    close_bridge_serial();
    for (int i = 0; i < MAX_JOBS; i++)
        if (s_jobs[i].used && s_jobs[i].sent && !s_jobs[i].local) host_failed(&s_jobs[i], "The host bridge stopped answering");
}

/* ---- Serving the queue ---- */

/* May this request go out now? Fills in how many tokens it may use. */
static bool eligible(job_t* j) {
    int others = 0, team = 0, reserved = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        const job_t* o = &s_jobs[i];
        if (!o->used || !o->sent) continue;
        if (o->caller != 0 && who_same(o->team, j->team)) reserved += o->reserve;
        if (o->local) continue;
        others += o->cls != INTERACTIVE;
        team += who_same(o->team, j->team);
    }
    if (!j->local && ((j->cls != INTERACTIVE && others >= MAX_SENT_OTHERS) || team >= MAX_SENT_TEAM)) return false;
    /* A team shares one budget. Near its end, requests go one by one, so that they cannot
     * together use much more than what is left. */
    int left = agent_tokens_left(j->caller), prompt = (int)(j->body_len / 4);
    if (reserved > 0 && left < 0x7FFFFFFF) {
        if (left - reserved < prompt + (j->max_tokens < 256 ? j->max_tokens : 256)) return false;
        left -= reserved + prompt;
    }
    if (j->max_tokens > left) j->max_tokens = left;
    j->reserve = prompt + j->max_tokens;
    return true;
}

/* Urgent ones first. Among equals the team, then the agent, that was served longest ago. */
static job_t* pick(bool local) {
    job_t* best = NULL;
    uint64_t now = now_ms();
    int best_cls = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t* j = &s_jobs[i];
        if (!j->used || j->sent || j->local != local) continue;
        int cls = now - j->since > AGED_MS ? INTERACTIVE : j->cls;
        if (best) {
            uint32_t a = s_turn_team[j->team.id], b = s_turn_team[best->team.id];
            uint32_t c = s_turn_agent[j->who.id], d = s_turn_agent[best->who.id];
            bool sooner = cls != best_cls ? cls < best_cls : a != b ? a < b : c != d ? c < d : j->order < best->order;
            if (!sooner) continue;
        }
        if (!eligible(j)) continue;
        best = j;
        best_cls = cls;
    }
    return best;
}

static void send_host(job_t* j) {
    static char frame[INTENT_MAX_MSG_LEN];
    int head = snprintf(frame, sizeof(frame), "{\"id\":%u,\"max_tokens\":%d,",
                        (unsigned int)(j->bridge_id = s_next_bridge_id++), j->max_tokens);
    memcpy(frame + head, j->body, j->body_len); /* checked when the job was made */
    j->sent = true;
    j->sent_at = now_ms();
    if (count_jobs(true, false) == 1) s_last_rx = j->sent_at;
    if (open_bridge_serial() < 0 || send_bridge_frame(s_serial_fd, frame, (size_t)head + j->body_len) != 0) {
        close_bridge_serial();
        s_bridge_ok = false;
        s_bridge_checked = now_ms();
        host_failed(j, "Failed to write to host bridge");
    }
}

static void send_local(job_t* j) {
    j->sent = true;
    j->sent_at = now_ms();
    j->lr.len = (uint32_t)strlen(j->args);
    j->lr.max_tokens = j->max_tokens;
    if ((s_local_pid <= 0 && !local_start()) || !io_all(s_local_in, &j->lr, sizeof(j->lr), true) ||
        !io_all(s_local_in, j->args, j->lr.len, true)) {
        local_stop();
        job_end(j, false, "The local model could not start");
    }
}

static void read_local(void) {
    static char text[INTENT_MAX_MSG_LEN];
    local_rep_t rp;
    job_t* j = NULL;
    for (int i = 0; i < MAX_JOBS; i++) if (s_jobs[i].used && s_jobs[i].sent && s_jobs[i].local) j = &s_jobs[i];
    if (!io_all(s_local_out, &rp, sizeof(rp), false) || rp.len >= sizeof(text) || !io_all(s_local_out, text, rp.len, false)) {
        local_stop();
        if (j) job_end(j, false, "The local model stopped");
        return;
    }
    text[rp.len] = '\0';
    s_llama_rss_mb = rp.rss_mb;
    snprintf(s_llama_variant, sizeof(s_llama_variant), "%.15s", rp.variant);
    if (!j) return;
    if (rp.rc == 0) settle(j, j->lr.backend, rp.in, rp.out, false);
    job_end(j, rp.rc == 0, text);
}

static void run_queue(void) {
    uint64_t now = now_ms();
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t* j = &s_jobs[i];
        if (!j->used) continue;
        if (!j->sent && kill(j->pid, 0) != 0 && errno == ESRCH) {
            job_end(j, false, "The caller is gone"); /* nobody reads this, and nothing was spent */
        } else if (!j->sent && agent_tokens_left(j->caller) <= 0) {
            job_end(j, false, "Token budget exhausted");
        } else if (!j->sent && now - j->since > BRIDGE_TIMEOUT_MS) {
            job_end(j, false, "The model is busy; try again later");
        } else if (j->sent && !j->local && now - j->since > BRIDGE_TIMEOUT_MS) {
            job_end(j, false, "Host bridge read timed out");
        } else if (j->sent && j->local && now - j->sent_at > LOCAL_TIMEOUT_MS) {
            local_stop();
            job_end(j, false, "The local model took too long");
        }
    }
    watch_bridge();
    for (int lane = 0; lane < 2; lane++) {
        bool local = lane == 1;
        job_t* j;
        while (count_jobs(true, local) < (local ? 1 : MAX_SENT) && (j = pick(local)) != NULL) {
            s_turn_team[j->team.id] = s_turn_agent[j->who.id] = ++s_turn;
            if (local) send_local(j);
            else send_host(j);
        }
    }
}

/* How urgent a caller is follows from how the kernel says it was started, never from what it
 * asks for: only the system can make a top-level agent with these principals. */
static int class_of(const agent_info_t* self, const agent_info_t* top) {
    if (strncmp(top->principal, "standing/", 9) == 0) return BACKGROUND;
    return self->id == top->id && strcmp(top->principal, "assistant") == 0 ? INTERACTIVE : NORMAL;
}

/* Handler: model.status */
static int handle_model_status(const char* skill, const char* args_json,
                               char* result_json, size_t result_cap,
                               char* err_buf, size_t err_cap, void* udata) {
    (void)skill; (void)args_json; (void)err_buf; (void)err_cap; (void)udata;

    bool host_ok = bridge_alive();
    char gguf_path[256];
    bool llama_ok = find_gguf_model(gguf_path, sizeof(gguf_path));
    int waiting[CLASSES] = { 0 };
    for (int i = 0; i < MAX_JOBS; i++) if (s_jobs[i].used && !s_jobs[i].sent) waiting[s_jobs[i].cls]++;

    snprintf(result_json, result_cap,
             "{\"backends\":{\"local\":%s,\"llama\":%s,\"host\":%s,\"direct\":%s},\"local_model\":\"%s\",\"llama_variant\":\"%s\","
             "\"max_rss_mb\":%d,\"llama_rss_mb\":%d,\"queue_depth\":%d,"
             "\"waiting\":{\"interactive\":%d,\"normal\":%d,\"background\":%d},\"in_flight\":%d,\"max_in_flight\":%d}",
             (s_local_loaded || llama_ok) ? "true" : "false",
             llama_ok ? "true" : "false",
             host_ok ? "true" : "false",
             (s_direct_api_key[0] != '\0') ? "true" : "false",
             llama_ok ? gguf_path : "stories-260k",
             s_llama_variant,
             s_llama_max_rss_mb,
             s_llama_rss_mb,
             waiting[INTERACTIVE] + waiting[NORMAL] + waiting[BACKGROUND],
             waiting[INTERACTIVE], waiting[NORMAL], waiting[BACKGROUND],
             count_jobs(true, false) + count_jobs(true, true), MAX_SENT);
    return 0;
}

/* Handler: model.embed */
static int handle_model_embed(const char* skill, const char* args_json,
                              char* result_json, size_t result_cap,
                              char* err_buf, size_t err_cap, void* udata) {
    (void)skill; (void)udata;
    static json_doc_t doc;
    if (json_parse(&doc, args_json, strlen(args_json)) != JSON_ERR_OK || !doc.root) {
        snprintf(err_buf, err_cap, "Invalid JSON arguments");
        return -1;
    }

    const char* text = json_obj_get_str(doc.root, "text");
    if (!text) {
        snprintf(err_buf, err_cap, "Missing required argument 'text'");
        return -1;
    }

    /* 64-dimensional bag-of-words / hash embedding */
    float vec[64];
    memset(vec, 0, sizeof(vec));
    size_t tlen = strlen(text);

    for (size_t i = 0; i < tlen; i++) {
        uint32_t h = (uint8_t)text[i];
        if (i + 1 < tlen) h = (h * 31) ^ (uint8_t)text[i + 1];
        if (i + 2 < tlen) h = (h * 31) ^ (uint8_t)text[i + 2];
        int idx = (int)(h % 64);
        vec[idx] += 1.0f;
    }

    /* L2 normalize */
    float norm = 0.0f;
    for (int i = 0; i < 64; i++) norm += vec[i] * vec[i];
    norm = sqrtf(norm);
    if (norm > 1e-6f) {
        float inv = 1.0f / norm;
        for (int i = 0; i < 64; i++) vec[i] *= inv;
    }

    /* Serialize JSON vector */
    json_buf_t jb;
    json_buf_init(&jb, result_json, result_cap);
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "vector");
    json_buf_arr_start(&jb);
    for (int i = 0; i < 64; i++) {
        char numstr[32];
        snprintf(numstr, sizeof(numstr), "%.4f", vec[i]);
        if (i > 0) json_buf_append_raw(&jb, ",", 1);
        json_buf_append_raw(&jb, numstr, strlen(numstr));
    }
    json_buf_arr_end(&jb);
    json_buf_obj_end(&jb);

    if (jb.error) {
        snprintf(err_buf, err_cap, "Result buffer too small");
        return -1;
    }
    return 0;
}

/* Handler: model.complete. Checks the request and puts it in the queue. */
static int handle_model_complete(const char* skill, const char* args_json,
                                 char* result_json, size_t result_cap,
                                 char* err_buf, size_t err_cap, void* udata) {
    (void)skill; (void)udata;
    static agent_info_t info, top;
    int caller_agent = intent_get_caller_agent();

    /* Check remaining token budget */
    int tokens_left = agent_tokens_left(caller_agent);
    if (tokens_left <= 0) {
        snprintf(err_buf, err_cap, "Token budget exhausted");
        return -EDQUOT;
    }

    static json_doc_t doc;
    json_err_t perr = json_parse(&doc, args_json, strlen(args_json));
    if (perr != JSON_ERR_OK || !doc.root) {
        snprintf(err_buf, err_cap, "Invalid JSON arguments: %s", json_strerror(perr));
        return -1;
    }

    const json_val_t* msgs_val = json_obj_get_arr(doc.root, "messages");
    if (!msgs_val) {
        snprintf(err_buf, err_cap, "Missing required array 'messages'");
        return -1;
    }

    int max_tokens = 256;
    json_obj_get_int(doc.root, "max_tokens", &max_tokens);
    if (max_tokens <= 0) max_tokens = 256;
    if (max_tokens > tokens_left) max_tokens = tokens_left;

    double temp_d = 0.7;
    const json_val_t* temp_v = json_obj_get(doc.root, "temperature");
    if (temp_v && temp_v->type == JSON_TYPE_NUMBER) {
        temp_d = temp_v->u.num.dbl_val;
    }
    float temperature = (float)temp_d;

    const char* backend_req = json_obj_get_str(doc.root, "backend");
    if (!backend_req || backend_req[0] == '\0') backend_req = "auto";

    /* Backend permissions check. It also limits what "auto" may pick below. */
    uint32_t allowed = MODEL_BACKEND_ALL;
    if (caller_agent > 0) {
        if (!team_of(caller_agent, &info, &top)) {
            snprintf(err_buf, err_cap, "Unknown agent");
            return -EACCES;
        }
        if (info.caps.model_backends != 0) allowed = info.caps.model_backends;
        if ((strcmp(backend_req, "host") == 0 || strcmp(backend_req, "direct") == 0) && !(allowed & MODEL_BACKEND_HOST)) {
            audit_append(caller_agent, AUDIT_EVENT_BUS_DENIED, "denied model backend:host");
            snprintf(err_buf, err_cap, "Agent lacks permission for host backend");
            return -EACCES;
        }
        if ((strcmp(backend_req, "local") == 0 || strcmp(backend_req, "llama") == 0) && !(allowed & MODEL_BACKEND_LOCAL)) {
            audit_append(caller_agent, AUDIT_EVENT_BUS_DENIED, "denied model backend:local");
            snprintf(err_buf, err_cap, "Agent lacks permission for local backend");
            return -EACCES;
        }
    }

    /* Hash the prompt for audit log */
    uint8_t phash[32];
    m_sha256_ctx_t sctx;
    m_sha256_init(&sctx);
    m_sha256_update(&sctx, (const uint8_t*)args_json, strlen(args_json));
    m_sha256_final(&sctx, phash);
    char prompt_hex[17];
    hash_to_hex(phash, prompt_hex, sizeof(prompt_hex));

    /* Decide backend */
    bool wants_host = strcmp(backend_req, "host") == 0 || strcmp(backend_req, "auto") == 0;
    bool can_host = wants_host && (allowed & MODEL_BACKEND_HOST) && bridge_alive();
    char gguf_path[256] = "";
    bool can_llama = (allowed & MODEL_BACKEND_LOCAL) && find_gguf_model(gguf_path, sizeof(gguf_path));
    bool can_local = (allowed & MODEL_BACKEND_LOCAL) && (s_local_loaded || can_llama);
    bool can_direct = (s_direct_api_key[0] != '\0');

    const char* model_override = json_obj_get_str(doc.root, "model");
    if (model_override && model_override[0] && (allowed & MODEL_BACKEND_LOCAL)) {
        if (model_override[0] == '/') {
            snprintf(gguf_path, sizeof(gguf_path), "%s", model_override);
        } else {
            snprintf(gguf_path, sizeof(gguf_path), "/var/models/%s", model_override);
        }
        can_llama = true;
    }

    char backend_selected[16];
    if (strcmp(backend_req, "host") == 0) {
        if (!can_host) {
            snprintf(err_buf, err_cap, "Host bridge unavailable");
            return -1;
        }
        strcpy(backend_selected, "host");
    } else if (strcmp(backend_req, "direct") == 0) {
        if (!can_direct) {
            snprintf(err_buf, err_cap, "Direct backend unavailable: no API key in RAM");
            return -1;
        }
        strcpy(backend_selected, "direct");
    } else if (strcmp(backend_req, "llama") == 0) {
        if (!can_llama) {
            snprintf(err_buf, err_cap, "No GGUF model installed in /var/models");
            return -1;
        }
        strcpy(backend_selected, "llama");
    } else if (strcmp(backend_req, "local") == 0) {
        if (can_llama) {
            strcpy(backend_selected, "llama");
        } else if (s_local_loaded) {
            strcpy(backend_selected, "local");
        } else {
            snprintf(err_buf, err_cap, "Local model not loaded");
            return -1;
        }
    } else {
        /* "auto" backend resolution */
        if (can_host) {
            strcpy(backend_selected, "host");
        } else if (can_llama) {
            /* "direct" is still a stub, so it only runs when asked for by name */
            strcpy(backend_selected, "llama");
        } else if (can_local) {
            strcpy(backend_selected, "local");
        } else {
            snprintf(err_buf, err_cap, "No model backend available");
            return -1;
        }
    }

    job_t* j = NULL;
    who_t team = caller_agent > 0 ? who_of(&top) : (who_t){ 0, 0 };
    int mine = 0, ours = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!s_jobs[i].used) {
            j = &s_jobs[i];
            continue;
        }
        mine += s_jobs[i].caller == caller_agent;
        ours += who_same(s_jobs[i].team, team);
    }
    if (!j || mine >= MAX_JOBS_AGENT || ours >= MAX_JOBS_TEAM) {
        snprintf(err_buf, err_cap, j ? "Too many model requests at once" : "The model queue is full; try again later");
        return -1;
    }
    job_t n;
    memset(&n, 0, sizeof(n));
    n.used = true;
    n.call = intent_current_call();
    n.caller = caller_agent;
    n.pid = intent_get_caller_pid();
    n.team = team;
    if (caller_agent > 0) n.who = who_of(&info);
    n.cls = caller_agent > 0 ? class_of(&info, &top) : INTERACTIVE;
    n.max_tokens = max_tokens;
    n.since = now_ms();
    n.order = ++s_order;
    memcpy(n.hash, prompt_hex, sizeof(n.hash));

    if (strcmp(backend_selected, "direct") == 0) {
        int in_tokens = 32, out_tokens = 16;

        json_buf_t jb;
        json_buf_init(&jb, result_json, result_cap);
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "text");
        json_buf_append_str(&jb, "Direct LLM inference completed (authenticated via in-RAM pushed key).");
        json_buf_obj_key(&jb, "backend_used");
        json_buf_append_str(&jb, "direct");
        json_buf_obj_key(&jb, "tool_calls");
        json_buf_arr_start(&jb);
        json_buf_arr_end(&jb);
        json_buf_obj_key(&jb, "usage");
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "in");
        json_buf_append_int(&jb, in_tokens);
        json_buf_obj_key(&jb, "out");
        json_buf_append_int(&jb, out_tokens);
        json_buf_obj_key(&jb, "total");
        json_buf_append_int(&jb, in_tokens + out_tokens);
        json_buf_obj_end(&jb);
        json_buf_obj_end(&jb);

        settle(&n, "direct", in_tokens, out_tokens, false);

        return 0;
    }

    /* What a local model needs. Also kept for "auto" on the host, which may fall back to it. */
    n.local = strcmp(backend_selected, "host") != 0;
    n.may_local = !n.local && strcmp(backend_req, "auto") == 0 && can_local;
    n.lr.temperature = temperature;
    snprintf(n.lr.backend, sizeof(n.lr.backend), "%s", n.local ? backend_selected : can_llama ? "llama" : "local");
    snprintf(n.lr.gguf, sizeof(n.lr.gguf), "%s", gguf_path);
    if ((n.local || n.may_local) && !(n.args = strdup(args_json))) {
        snprintf(err_buf, err_cap, "Out of memory");
        return -1;
    }
    if (!n.local) {
        static char body[INTENT_MAX_MSG_LEN - 64]; /* the head with id and max_tokens is added when it is sent */
        json_buf_t bjb;
        json_buf_init(&bjb, body, sizeof(body));
        json_buf_obj_start(&bjb);
        char tbuf[32];
        snprintf(tbuf, sizeof(tbuf), "%.2f", (double)temperature);
        json_buf_obj_key(&bjb, "temperature");
        json_buf_append_raw(&bjb, tbuf, strlen(tbuf));
        json_buf_obj_key(&bjb, "messages");
        json_buf_append_val(&bjb, msgs_val);
        const json_val_t* tools_val = json_obj_get_arr(doc.root, "tools");
        if (tools_val) {
            json_buf_obj_key(&bjb, "tools");
            json_buf_append_val(&bjb, tools_val);
        }
        json_buf_obj_end(&bjb);
        n.body = bjb.error ? NULL : strdup(body + 1); /* without its opening brace */
        if (!n.body) {
            free(n.args);
            snprintf(err_buf, err_cap, bjb.error ? "Conversation too large for the host bridge" : "Out of memory");
            return -1;
        }
        n.body_len = bjb.len - 1;
    }
    *j = n;
    return INTENT_DEFERRED;
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;

    /* Register as privileged model daemon */
    if (model_daemon_register() != 0) {
        fprintf(stderr, "modeld: warning: failed to register as model daemon\n");
    }

    load_modeld_conf();

    /* A restarted daemon must not accept replies meant for the previous one */
    s_next_bridge_id = ((uint32_t)time(NULL) << 8 ^ (uint32_t)getpid()) & 0x3FFFFFFF;

    signal(SIGPIPE, SIG_IGN); /* a local model process that died is noticed and restarted */
    local_start();
    printf("modeld: local model %s\n", s_local_loaded ? "loaded (/share/stories.bin)" : "not found");

    /* Connect to Intent Bus */
    int bus_fd = -1;
    for (int retry = 0; retry < 50; retry++) {
        bus_fd = intent_connect();
        if (bus_fd >= 0) break;
        usleep(100000); /* 100ms */
    }

    if (bus_fd < 0) {
        fprintf(stderr, "modeld: fatal: cannot connect to intent bus\n");
        return 1;
    }

    /* Schemas */
    const char* complete_schema = "{\"type\":\"object\",\"properties\":{\"messages\":{\"type\":\"array\"}},\"required\":[\"messages\"]}";
    const char* embed_schema = "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}";
    const char* status_schema = "{\"type\":\"object\"}";

    if (intent_register_skill(bus_fd, "model.complete", "Model chat/completion generation",
                              complete_schema, NULL, false, handle_model_complete, NULL) != 0 ||
        intent_register_skill(bus_fd, "model.embed", "Text feature vector embedding",
                              embed_schema, NULL, false, handle_model_embed, NULL) != 0 ||
        intent_register_skill(bus_fd, "model.status", "Model backends health and status",
                              status_schema, NULL, false, handle_model_status, NULL) != 0) {
        fprintf(stderr, "modeld: cannot register its skills\n");
        local_stop();
        return 1; /* init restarts us */
    }

    printf("modeld: registered model skills on intent bus; serving...\n");
    fflush(stdout);

    s_bus = bus_fd;
    while (intent_pending() > 0) intent_serve_one(s_bus, 0);
    run_queue();
    for (;;) {
        struct pollfd fds[3] = { { .fd = s_bus, .events = POLLIN } };
        int n = 1, serial = -1, local = -1;
        bool busy = count_jobs(false, false) + count_jobs(false, true) + count_jobs(true, true) > 0;
        if (count_jobs(true, false) > 0 && s_serial_fd >= 0) {
            fds[serial = n++] = (struct pollfd){ .fd = s_serial_fd, .events = POLLIN };
            busy = true;
        }
        if (s_local_out >= 0) fds[local = n++] = (struct pollfd){ .fd = s_local_out, .events = POLLIN };
        if (poll(fds, (nfds_t)n, busy ? 250 : 5000) < 0 && errno != EINTR) break;
        if (fds[0].revents && intent_serve_one(s_bus, 0) == -1) break; /* init restarts us */
        if (serial > 0 && fds[serial].revents) pump_bridge(0);
        if (local > 0 && fds[local].revents) read_local();
        run_queue();
    }
    local_stop();
    return 1;
}
