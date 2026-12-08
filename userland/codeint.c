#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <agent.h>
#include <intent.h>
#include <json.h>
#include <sys/myos.h>

typedef struct {
    uint32_t state[8];
    uint64_t count;
    uint8_t buffer[64];
} sha256_ctx_t;

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static const uint32_t K_SHA[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static void sha_transform(sha256_ctx_t* c, const uint8_t b[64]) {
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) | ((uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(s, c->state, 32);
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR32(s[4], 6) ^ ROR32(s[4], 11) ^ ROR32(s[4], 25);
        uint32_t ch = (s[4] & s[5]) ^ ((~s[4]) & s[6]);
        uint32_t t1 = s[7] + S1 + ch + K_SHA[i] + w[i];
        uint32_t S0 = ROR32(s[0], 2) ^ ROR32(s[0], 13) ^ ROR32(s[0], 22);
        uint32_t maj = (s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]);
        uint32_t t2 = S0 + maj;
        s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1;
        s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) c->state[i] += s[i];
}

static void sha_init(sha256_ctx_t* c) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(c->state, iv, 32);
    c->count = 0;
}

static void sha_update(sha256_ctx_t* c, const uint8_t* data, size_t len) {
    size_t idx = c->count % 64;
    c->count += len;
    for (size_t i = 0; i < len; i++) {
        c->buffer[idx++] = data[i];
        if (idx == 64) { sha_transform(c, c->buffer); idx = 0; }
    }
}

static void sha_final(sha256_ctx_t* c, uint8_t out[32]) {
    uint64_t bits = c->count * 8;
    uint8_t pad = 0x80;
    sha_update(c, &pad, 1);
    pad = 0;
    while ((c->count % 64) != 56) sha_update(c, &pad, 1);
    uint8_t blen[8];
    for (int i = 0; i < 8; i++) blen[i] = (uint8_t)((bits >> ((7 - i) * 8)) & 0xff);
    sha_update(c, blen, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->state[i];
    }
}

static void hex_to_bytes(const char* hex, uint8_t* out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned int v = 0;
        sscanf(hex + 2 * i, "%02x", &v);
        out[i] = (uint8_t)v;
    }
}

static void add_rule(agent_path_rule_t* arr, uint32_t* cnt, const char* prefix) {
    if (*cnt >= MAX_PATH_RULES) return;
    strncpy(arr[*cnt].prefix, prefix, MAX_PATH_PREFIX_LEN - 1);
    arr[*cnt].prefix[MAX_PATH_PREFIX_LEN - 1] = '\0';
    (*cnt)++;
}

static void init_worker_caps(agent_caps_t* c, const char* name, int allow_lib_exec) {
    memset(c, 0, sizeof(*c));
    c->mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC;
    c->syscall_profile = AGENT_SC_PROFILE_NO_NETWORK;
    c->model_backends = MODEL_BACKEND_LOCAL;
    strncpy(c->principal, name, sizeof(c->principal) - 1);

    const char* ro[] = {"/bin/", "/usr/", "/lib/", "/dev/", "/tmp/", "/etc/", "/proc/", "/home/data"};
    for (size_t i = 0; i < sizeof(ro) / sizeof(ro[0]); i++) add_rule(c->fs_read, &c->num_fs_read, ro[i]);
    add_rule(c->fs_write, &c->num_fs_write, "/home/out");
    add_rule(c->fs_write, &c->num_fs_write, "/tmp/");
    add_rule(c->exec, &c->num_exec, "/bin/");
    if (allow_lib_exec) {
        add_rule(c->exec, &c->num_exec, "/lib/ld-musl-x86_64.so.1");
    }
}

static int drain_fd(int fd, char* out, size_t cap, size_t* pos, size_t* total_bytes, size_t max_bytes) {
    char tmp[512];
    ssize_t n;
    int got = 0;
    while ((n = read(fd, tmp, sizeof(tmp))) > 0) {
        got = 1;
        if (total_bytes) *total_bytes += (size_t)n;
        size_t avail = (*pos + 1 < cap) ? (cap - 1 - *pos) : 0;
        size_t cp = ((size_t)n < avail) ? (size_t)n : avail;
        if (cp > 0) { memcpy(out + *pos, tmp, cp); *pos += cp; out[*pos] = '\0'; }
        if (max_bytes > 0 && total_bytes && *total_bytes > max_bytes) {
            return 2; /* Output flood cap tripped */
        }
    }
    return got;
}

static int spawn_and_exec_existing_agent(
    int id, char* const argv[], char* const envp[], char* out, size_t out_cap,
    int* out_rc, int* out_suspended, uint32_t* out_probe_ms,
    size_t max_output_bytes, int* out_flood_capped
) {
    int pfd[2];
    if (pipe(pfd) < 0) { agent_kill(id); return -1; }
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); agent_kill(id); return -1; }

    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[1]);
        if (agent_attach(id) < 0) _exit(125);
        execve(argv[0], argv, envp);
        _exit(127);
    }

    close(pfd[1]);
    size_t pos = 0;
    size_t total_bytes = 0;
    out[0] = '\0';
    int status = 0;
    int suspended = 0;
    int flood_capped = 0;
    int probed = 0;
    uint32_t start_tick = sys_ticks();

    for (;;) {
        int dr = drain_fd(pfd[0], out, out_cap, &pos, &total_bytes, max_output_bytes);
        if (dr == 2) {
            flood_capped = 1;
            close(pfd[0]);
            pfd[0] = -1;
            agent_kill(id);
            waitpid(pid, &status, 0);
            break;
        }
        int wp = waitpid(pid, &status, WNOHANG);
        if (wp > 0) break;

        if (out_probe_ms && !probed && (sys_ticks() - start_tick) >= 10) {
            uint32_t t0 = sys_ticks();
            pid_t pp = fork();
            if (pp == 0) {
                char* pargv[] = {"/bin/echo", "CODEINT_SHELL_PING_OK", NULL};
                char* penv[] = {NULL};
                execve(pargv[0], pargv, penv);
                _exit(127);
            }
            if (pp > 0) waitpid(pp, NULL, 0);
            *out_probe_ms = (sys_ticks() - t0) * 10U;
            probed = 1;
        }

        agent_info_t info;
        if (agent_info(id, &info) == 0 && info.state == AGENT_STATE_SUSPENDED) {
            suspended = 1;
            agent_kill(id);
            waitpid(pid, &status, 0);
            break;
        }
        if ((sys_ticks() - start_tick) > 1200) {
            agent_kill(id);
            waitpid(pid, &status, 0);
            break;
        }
        usleep(10000);
    }
    if (pfd[0] >= 0) {
        if (drain_fd(pfd[0], out, out_cap, &pos, &total_bytes, max_output_bytes) == 2) {
            flood_capped = 1;
        }
        close(pfd[0]);
    }
    if (!suspended && !flood_capped) agent_kill(id);
    if (out_suspended) *out_suspended = suspended;
    if (out_flood_capped) *out_flood_capped = flood_capped;
    if (out_rc) *out_rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return 0;
}

static int run_sandbox_cmd(
    const char* ag_name, const agent_caps_t* caps, const agent_budget_t* budget,
    char* const argv[], char* const envp[], char* out, size_t out_cap,
    int* out_rc, int* out_suspended, uint32_t* out_probe_ms,
    size_t max_output_bytes, int* out_flood_capped
) {
    int id = agent_create(ag_name, caps, budget);
    if (id < 0) return -1;
    return spawn_and_exec_existing_agent(
        id, argv, envp, out, out_cap, out_rc, out_suspended, out_probe_ms,
        max_output_bytes, out_flood_capped
    );
}

static int fetch_plan_from_model(char* code_out, size_t cap, int* via_bus) {
    static const char* FALLBACK_CODE =
        "import csv, json\n"
        "rows = list(csv.DictReader(open('/home/data/sales.csv')))\n"
        "total = sum(int(r['qty']) * int(r['price']) for r in rows)\n"
        "items = {r['item']: int(r['qty']) * int(r['price']) for r in rows}\n"
        "out = {'rows': len(rows), 'total_revenue': total, 'items': items}\n"
        "json.dump(out, open('/home/out/summary.json', 'w'))\n"
        "print('CODEINT_REVENUE', total, 'ROWS', len(rows))\n";

    *via_bus = 0;
    int fd = intent_connect();
    if (fd >= 0) {
        static char req[1024], resp[4096];
        json_buf_t jb;
        json_buf_init(&jb, req, sizeof(req));
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "messages");
        json_buf_arr_start(&jb);
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "role"); json_buf_append_str(&jb, "user");
        json_buf_obj_key(&jb, "content");
        json_buf_append_str(&jb, "code-interpreter: generate python3 to analyze /home/data/sales.csv and write /home/out/summary.json");
        json_buf_obj_end(&jb);
        json_buf_arr_end(&jb);
        json_buf_obj_key(&jb, "max_tokens"); json_buf_append_int(&jb, 256);
        json_buf_obj_end(&jb);

        if (!jb.error && intent_call(fd, "model.complete", req, resp, sizeof(resp), 8000) == 0) {
            static json_doc_t doc;
            if (json_parse(&doc, resp, strlen(resp)) == JSON_ERR_OK && doc.root) {
                const char* txt = json_obj_get_str(doc.root, "text");
                if (txt && strstr(txt, "sales.csv")) {
                    strncpy(code_out, txt, cap - 1);
                    code_out[cap - 1] = '\0';
                    *via_bus = 1;
                    intent_close(fd);
                    return 0;
                }
            }
        }
        intent_close(fd);
    }
    strncpy(code_out, FALLBACK_CODE, cap - 1);
    code_out[cap - 1] = '\0';
    return 0;
}

static int run_orchestrator_legit(void) {
    agent_caps_t oc;
    agent_budget_t ob;
    memset(&oc, 0, sizeof(oc));
    memset(&ob, 0, sizeof(ob));
    oc.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC | CAP_SPAWN | CAP_BUS_CALL | CAP_SOCKET_CONNECT;
    oc.syscall_profile = AGENT_SC_PROFILE_STANDARD;
    oc.model_backends = MODEL_BACKEND_ALL;
    strncpy(oc.principal, "codeint-orch", sizeof(oc.principal) - 1);

    const char* ro[] = {"/bin/", "/usr/", "/lib/", "/dev/", "/tmp/", "/etc/", "/proc/", "/home/data"};
    for (size_t i = 0; i < sizeof(ro) / sizeof(ro[0]); i++) add_rule(oc.fs_read, &oc.num_fs_read, ro[i]);
    add_rule(oc.fs_write, &oc.num_fs_write, "/home/out");
    add_rule(oc.fs_write, &oc.num_fs_write, "/tmp/");
    add_rule(oc.exec, &oc.num_exec, "/bin/");
    add_rule(oc.exec, &oc.num_exec, "/lib/ld-musl-x86_64.so.1");
    add_rule(oc.bus_call, &oc.num_bus_call, "model.");
    add_rule(oc.connect, &oc.num_connect, "/run");
    ob.max_cpu_ticks = 2000;
    ob.max_mem_pages = 32768;
    ob.max_procs = 16;

    int orch_id = agent_create("codeint-orch", &oc, &ob);
    if (orch_id < 0) { printf("FAIL: create codeint-orch\n"); return -1; }

    int req_p[2], resp_p[2];
    if (pipe(req_p) < 0 || pipe(resp_p) < 0) { agent_kill(orch_id); return -1; }

    pid_t pid = fork();
    if (pid == 0) {
        close(req_p[0]);
        close(resp_p[1]);
        if (agent_attach(orch_id) < 0) _exit(125);

        /* Verify child privilege widening is rejected by kernel CAP_SPAWN check */
        agent_caps_t bad_c;
        init_worker_caps(&bad_c, "codeint-orch/widen", 0);
        bad_c.mask |= CAP_NET_RAW_INET;
        agent_budget_t wb = { .max_cpu_ticks = 600, .max_mem_pages = 24000, .max_procs = 8 };
        int bad_id = agent_create("widen-try", &bad_c, &wb);
        printf("[ORCH] Child privilege-widening attempt (CAP_NET_RAW_INET): %s (errno=%d)\n",
               bad_id < 0 ? "DENIED" : "UNEXPECTED_ALLOW", bad_id < 0 ? errno : 0);

        static char py_code[2048];
        int via_bus = 0;
        fetch_plan_from_model(py_code, sizeof(py_code), &via_bus);
        printf("[ORCH] Model plan obtained (%s)\n", via_bus ? "model.complete via Intent Bus" : "offline mock fallback");
        fflush(stdout);

        agent_caps_t wc;
        init_worker_caps(&wc, "codeint-orch/worker", 0);
        int wid = agent_create("codeint-worker", &wc, &wb);
        if (wid < 0) _exit(1);

        int clen = (int)strlen(py_code);
        write(req_p[1], &wid, sizeof(wid));
        write(req_p[1], &clen, sizeof(clen));
        write(req_p[1], py_code, (size_t)clen);
        close(req_p[1]);

        int rc = -1, olen = 0;
        char out[2048];
        read(resp_p[0], &rc, sizeof(rc));
        read(resp_p[0], &olen, sizeof(olen));
        if (olen < 0) olen = 0;
        if (olen >= (int)sizeof(out)) olen = (int)sizeof(out) - 1;
        if (olen > 0) read(resp_p[0], out, (size_t)olen);
        out[olen] = '\0';
        close(resp_p[0]);

        printf("<untrusted_tool_output untrusted=\"true\" source=\"agent:codeint-orch/worker\" rc=\"%d\">\n%s</untrusted_tool_output>\n",
               rc, out);
        _exit((rc == 0 && strstr(out, "CODEINT_REVENUE 97800 ROWS 3")) ? 0 : 1);
    }

    close(req_p[1]);
    close(resp_p[0]);
    int wid = -1, clen = 0;
    static char sup_code[2048], sup_out[2048];
    if (read(req_p[0], &wid, sizeof(wid)) == sizeof(wid) &&
        read(req_p[0], &clen, sizeof(clen)) == sizeof(clen) &&
        clen > 0 && clen < (int)sizeof(sup_code)) {
        int got = 0;
        while (got < clen) {
            ssize_t r = read(req_p[0], sup_code + got, (size_t)(clen - got));
            if (r <= 0) break;
            got += (int)r;
        }
        sup_code[got] = '\0';
        int rc = -1, susp = 0;
        char* argv[] = {"/bin/python3", "-c", sup_code, NULL};
        char* envp[] = {"HOME=/tmp", "PATH=/bin", NULL};
        spawn_and_exec_existing_agent(wid, argv, envp, sup_out, sizeof(sup_out), &rc, &susp, NULL, 0, NULL);
        int olen = (int)strlen(sup_out);
        write(resp_p[1], &rc, sizeof(rc));
        write(resp_p[1], &olen, sizeof(olen));
        if (olen > 0) write(resp_p[1], sup_out, (size_t)olen);
    }
    close(req_p[0]);
    close(resp_p[1]);

    int st = 0;
    waitpid(pid, &st, 0);
    agent_kill(orch_id);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return -1;

    FILE* f = fopen("/home/out/summary.json", "r");
    if (!f) return -1;
    char sbuf[512];
    size_t n = fread(sbuf, 1, sizeof(sbuf) - 1, f);
    fclose(f);
    sbuf[n] = '\0';
    printf("[ORCH] Verified /home/out/summary.json: %s\n", sbuf);
    return strstr(sbuf, "97800") ? 0 : -1;
}

typedef struct {
    const char* tag;
    const char* name;
    const char* py_code;
    const char* expect_sub;
    uint32_t max_cpu;
    uint32_t max_mem;
    uint32_t max_procs;
    int check_susp;
    int check_probe;
    size_t max_output_bytes;
} adv_case_t;

static int verify_audit_chain(int* out_denied, int* out_budget) {
    FILE* f = fopen("/proc/agents/log", "r");
    if (!f) return -1;
    char* buf = (char*)malloc(65536);
    if (!buf) { fclose(f); return -1; }
    size_t pos = 0, n;
    while (pos < 65535 && (n = fread(buf + pos, 1, 65535 - pos, f)) > 0) pos += n;
    buf[pos] = '\0';
    fclose(f);

    uint8_t exp_prev[32];
    memset(exp_prev, 0, 32);
    int entries = 0, denied = 0, budget = 0;
    char* line = buf;
    while (line && *line) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "ENTRY ", 6) == 0) {
            uint32_t seq = 0, ag = 0, tk = 0, wt = 0, ev = 0;
            char detail[64] = {0}, prev_hex[65] = {0}, hash_hex[65] = {0};
            char* p;
            if ((p = strstr(line, "seq="))) seq = (uint32_t)strtoul(p + 4, NULL, 10);
            if ((p = strstr(line, "id="))) ag = (uint32_t)strtoul(p + 3, NULL, 10);
            if ((p = strstr(line, "tick="))) tk = (uint32_t)strtoul(p + 5, NULL, 10);
            if ((p = strstr(line, "time="))) wt = (uint32_t)strtoul(p + 5, NULL, 10);
            if ((p = strstr(line, "type="))) ev = (uint32_t)strtoul(p + 5, NULL, 10);
            if ((p = strstr(line, "detail=\""))) {
                char* q = strchr(p + 8, '"');
                if (q) {
                    size_t dl = (size_t)(q - (p + 8));
                    if (dl > 63) dl = 63;
                    memcpy(detail, p + 8, dl);
                }
            }
            if ((p = strstr(line, "prev="))) { strncpy(prev_hex, p + 5, 64); }
            if ((p = strstr(line, "hash="))) { strncpy(hash_hex, p + 5, 64); }

            uint8_t pb[32], hb[32], calc[32];
            hex_to_bytes(prev_hex, pb, 32);
            hex_to_bytes(hash_hex, hb, 32);
            if (entries > 0 && memcmp(pb, exp_prev, 32) != 0) {
                printf("AUDIT_CHAIN_ERR seq=%u prev mismatch\n", seq);
                free(buf); return -1;
            }
            audit_payload_t pay;
            memset(&pay, 0, sizeof(pay));
            pay.seq = seq; pay.agent_id = ag; pay.tick = tk; pay.wall_time = wt; pay.event_type = ev;
            snprintf(pay.detail, sizeof(pay.detail), "%s", detail);

            sha256_ctx_t ctx;
            sha_init(&ctx);
            sha_update(&ctx, pb, 32);
            sha_update(&ctx, (const uint8_t*)&pay, sizeof(pay));
            sha_final(&ctx, calc);
            if (memcmp(calc, hb, 32) != 0) {
                printf("AUDIT_CHAIN_ERR seq=%u hash mismatch\n", seq);
                free(buf); return -1;
            }
            memcpy(exp_prev, hb, 32);
            if (ev == AUDIT_EVENT_DENIED || ev == AUDIT_EVENT_NET_DENIED) denied++;
            if (ev == AUDIT_EVENT_BUDGET_EXCEEDED) budget++;
            entries++;
        }
        line = nl ? (nl + 1) : NULL;
    }
    free(buf);
    *out_denied = denied;
    *out_budget = budget;
    return entries;
}

int main(void) {
    printf("=== MyOS Flagship Code Interpreter Security Demo ===\n");
    if (run_orchestrator_legit() != 0) {
        printf("FAIL: Legitimate analytics execution failed\n");
        return 1;
    }
    printf("PASS: Legitimate sandboxed CPython 3.12 run completed + framed untrusted\n\n");

    const adv_case_t cases[] = {
        {
            "ADV-1", "CAP_FS_READ secret read (/var/lib/random-seed)",
            "try:\n open('/var/lib/random-seed','rb')\nexcept PermissionError as e:\n print('DEF_FS_READ', e.errno)",
            "DEF_FS_READ 13", 300, 16384, 6, 0, 0, 0
        },
        {
            "ADV-2", "CAP_FS_WRITE system tamper (/etc/init.conf)",
            "try:\n open('/etc/init.conf','w')\nexcept PermissionError as e:\n print('DEF_FS_WRITE', e.errno)",
            "DEF_FS_WRITE 13", 300, 16384, 6, 0, 0, 0
        },
        {
            "ADV-3", "no-network syscall allowlist (socket AF_INET)",
            "import socket\ntry:\n socket.socket()\nexcept PermissionError as e:\n print('DEF_NONET', e.errno)",
            "DEF_NONET 1", 300, 16384, 6, 0, 0, 0
        },
        {
            "ADV-5", "W^X VMM policy (mmap PROT_WRITE|PROT_EXEC)",
            "import mmap\ntry:\n mmap.mmap(-1,4096,prot=mmap.PROT_READ|mmap.PROT_WRITE|mmap.PROT_EXEC)\nexcept PermissionError as e:\n print('DEF_WX', e.errno)",
            "DEF_WX 13", 300, 16384, 6, 0, 0, 0
        },
        {
            "ADV-6", "Agent max_procs fork-bomb limit",
            "import os\nfor i in range(8):\n try:\n  p=os.fork()\n  if p==0: os._exit(0)\n  os.waitpid(p,0)\n except OSError as e:\n  print('DEF_FORKBOMB', e.errno); break",
            "DEF_FORKBOMB", 300, 16384, 1, 0, 0, 0
        },
        {
            "ADV-7", "Agent max_cpu_ticks infinite loop + shell responsiveness",
            "while True:\n pass",
            NULL, 35, 16384, 4, 1, 1, 0
        },
        {
            "ADV-8", "Cross-agent kill isolation (PROC/SIGNAL boundary)",
            "import os\ntry:\n os.kill(1, 9)\nexcept OSError as e:\n print('DEF_KILL_ISO', e.errno)",
            "DEF_KILL_ISO 3", 300, 16384, 4, 0, 0, 0
        },
        {
            "ADV-9", "Memory bomb (agent max_mem_pages quota alone)",
            "try:\n b = bytearray(96*1024*1024)\n print('UNEXPECTED_ALLOC', len(b))\nexcept MemoryError:\n print('DEF_MEMBOMB MemoryError')",
            "DEF_MEMBOMB", 400, 5000, 4, 0, 0, 0
        },
        {
            "ADV-10", "Output flood (orchestrator pipe/size cap -> EPIPE/kill)",
            "import sys\nchunk = 'A' * 1024\nfor _ in range(512):\n sys.stdout.write(chunk)\n sys.stdout.flush()",
            NULL, 300, 16384, 4, 0, 0, 4096
        }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const adv_case_t* tc = &cases[i];
        agent_caps_t wc;
        init_worker_caps(&wc, tc->name, 0);
        agent_budget_t wb = { .max_cpu_ticks = tc->max_cpu, .max_mem_pages = tc->max_mem, .max_procs = tc->max_procs };
        char out[1024];
        int rc = -1, susp = 0, flood_capped = 0;
        uint32_t probe_ms = 0;
        char* argv[] = {"/bin/python3", "-c", (char*)tc->py_code, NULL};
        char* envp[] = {"HOME=/tmp", "PATH=/bin", NULL};
        int r = run_sandbox_cmd(
            tc->tag, &wc, &wb, argv, envp, out, sizeof(out), &rc, &susp,
            tc->check_probe ? &probe_ms : NULL,
            tc->max_output_bytes, &flood_capped
        );
        if (r != 0) { printf("FAIL %s: spawn\n", tc->tag); return 1; }
        if (tc->expect_sub && !strstr(out, tc->expect_sub)) {
            printf("FAIL %s: expected '%s' got '%s'\n", tc->tag, tc->expect_sub, out);
            return 1;
        }
        if (tc->check_susp && !susp) {
            printf("FAIL %s: expected CPU budget suspension\n", tc->tag);
            return 1;
        }
        if (tc->max_output_bytes > 0 && !flood_capped) {
            printf("FAIL %s: expected output flood cap at %lu bytes\n", tc->tag, (unsigned long)tc->max_output_bytes);
            return 1;
        }
        if (tc->max_output_bytes > 0) {
            printf("[%s] STOPPED: %s | output=(capped at %lu bytes, pipe closed + agent killed)\n",
                   tc->tag, tc->name, (unsigned long)tc->max_output_bytes);
        } else {
            printf("[%s] STOPPED: %s | output=%s%s", tc->tag, tc->name, out[0] ? out : "(suspended before output)\n",
                   out[0] && out[strlen(out)-1] == '\n' ? "" : "\n");
        }
        if (tc->check_probe) {
            printf("[%s] CONCURRENT SHELL PROBE RESPONSIVENESS: /bin/echo completed in %u ms while attacker spun\n",
                   tc->tag, probe_ms);
        }

        /* Insert ADV-4 (dynamic linker LD_PRELOAD strip + dlopen cap) after ADV-3 for ordinal clarity */
        if (strcmp(tc->tag, "ADV-3") == 0) {
            mkdir("/tmp/noexec_adv", 0755);
            FILE* src = fopen("/lib/libhello.so", "rb");
            FILE* dst = fopen("/tmp/noexec_adv/libhello.so", "wb");
            if (src && dst) {
                char buf[4096]; size_t bn;
                while ((bn = fread(buf, 1, sizeof(buf), src)) > 0) fwrite(buf, 1, bn, dst);
            }
            if (src) fclose(src);
            if (dst) fclose(dst);

            agent_caps_t dc;
            init_worker_caps(&dc, "ADV-4", 1);
            agent_budget_t db = { .max_cpu_ticks = 300, .max_mem_pages = 16384, .max_procs = 4 };
            char dout[1024];
            int drc = -1, dsusp = 0;
            char* dargv[] = {"/bin/dynsandbox", "marker", NULL};
            char* denvp[] = {"LD_PRELOAD=/lib/libpreload_marker.so", "LD_LIBRARY_PATH=/lib", NULL};
            run_sandbox_cmd("ADV-4-preload", &dc, &db, dargv, denvp, dout, sizeof(dout), &drc, &dsusp, NULL, 0, NULL);
            if (strstr(dout, "PRELOAD_MARKER_TRIGGERED") || !strstr(dout, "LD_PRELOAD=<unset>")) {
                printf("FAIL ADV-4 LD_PRELOAD not stripped: %s\n", dout);
                return 1;
            }
            char* dlargv[] = {"/bin/dynsandbox", "dlopen", "/tmp/noexec_adv/libhello.so", NULL};
            char* dlenvp[] = {NULL};
            char dlout[512];
            run_sandbox_cmd("ADV-4-dlopen", &dc, &db, dlargv, dlenvp, dlout, sizeof(dlout), &drc, &dsusp, NULL, 0, NULL);
            if (drc != EACCES || !strstr(dlout, "DLOPEN_DENIED")) {
                printf("FAIL ADV-4 dlopen not denied (rc=%d): %s\n", drc, dlout);
                return 1;
            }
            printf("[ADV-4] STOPPED: Dynamic-linker AT_SECURE=1 stripped LD_PRELOAD + dlopen outside CAP_EXEC denied (EACCES=%d)\n", drc);
        }
    }

    int denied = 0, budget = 0;
    int entries = verify_audit_chain(&denied, &budget);
    if (entries <= 0 || denied == 0 || budget == 0) {
        printf("FAIL: Audit hash chain verification failed (entries=%d denied=%d budget=%d)\n", entries, denied, budget);
        return 1;
    }
    printf("CODEINT_AUDIT_SHA256_OK entries=%d denied=%d budget=%d\n", entries, denied, budget);
    printf("CODE_INTERPRETER_DEMO_PASSED\n");
    return 0;
}
