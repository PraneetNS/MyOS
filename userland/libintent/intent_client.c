#include "intent.h"
#include <json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>

#define MAX_LOCAL_SKILLS 32

typedef struct {
    char name[64];
    intent_skill_handler_t handler;
    void* udata;
    bool active;
} local_skill_t;

static local_skill_t s_skills[MAX_LOCAL_SKILLS];
static int s_num_skills = 0;
static volatile int s_serve_running = 0;
static uint32_t s_next_call_id = 1;

static int s_current_caller_agent = 0;
static int s_current_caller_pid = 0;
static char s_current_caller_principal[32] = {0};

int intent_get_caller_agent(void) {
    return s_current_caller_agent;
}

int intent_get_caller_pid(void) {
    return s_current_caller_pid;
}

const char* intent_get_caller_principal(void) {
    return s_current_caller_principal;
}

int intent_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, INTENT_SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    return fd;
}

void intent_close(int fd) {
    if (fd >= 0) {
        close(fd);
    }
}

static void extract_json_value(const char* p, char* out, size_t cap) {
    if (!p || !out || cap == 0) return;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '{' || *p == '[') {
        int depth = 0;
        const char* cur = p;
        while (*cur) {
            if (*cur == '"') {
                cur++;
                while (*cur && *cur != '"') {
                    if (*cur == '\\' && *(cur + 1)) cur++;
                    cur++;
                }
                if (*cur == '"') cur++;
                continue;
            }
            if (*cur == '{' || *cur == '[') depth++;
            else if (*cur == '}' || *cur == ']') {
                depth--;
                if (depth == 0) {
                    cur++;
                    break;
                }
            }
            cur++;
        }
        size_t len = (size_t)(cur - p);
        if (len >= cap) len = cap - 1;
        memcpy(out, p, len);
        out[len] = '\0';
    } else if (*p == '"') {
        const char* cur = p + 1;
        while (*cur && *cur != '"') {
            if (*cur == '\\' && *(cur + 1)) cur++;
            cur++;
        }
        if (*cur == '"') cur++;
        size_t len = (size_t)(cur - p);
        if (len >= cap) len = cap - 1;
        memcpy(out, p, len);
        out[len] = '\0';
    } else {
        const char* cur = p;
        while (*cur && *cur != ',' && *cur != '}' && *cur != ']' && *cur != ' ' && *cur != '\n') cur++;
        size_t len = (size_t)(cur - p);
        if (len >= cap) len = cap - 1;
        memcpy(out, p, len);
        out[len] = '\0';
    }
}

static int send_frame(int fd, uint16_t type, uint32_t call_id, const char* body, size_t body_len) {
    if (fd < 0) return -1;
    uint32_t total_len = sizeof(struct intent_header) + body_len;
    if (total_len > INTENT_MAX_MSG_LEN) return -1;

    struct intent_header hdr;
    hdr.len = total_len;
    hdr.type = type;
    hdr.flags = 0;
    hdr.call_id = call_id;

    size_t written = 0;
    while (written < sizeof(hdr)) {
        ssize_t n = write(fd, (const char*)&hdr + written, sizeof(hdr) - written);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return -1;
        }
        written += (size_t)n;
    }
    written = 0;
    while (written < body_len) {
        ssize_t n = write(fd, body + written, body_len - written);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

static int recv_frame(int fd, struct intent_header* out_hdr, char* body_buf, size_t body_cap, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int prc = poll(&pfd, 1, timeout_ms);
    if (prc <= 0) return (prc == 0) ? -ETIMEDOUT : -1;
    if (!(pfd.revents & POLLIN)) return -1;

    /* Read 12-byte header */
    size_t hdr_read = 0;
    while (hdr_read < sizeof(struct intent_header)) {
        ssize_t n = read(fd, (char*)out_hdr + hdr_read, sizeof(struct intent_header) - hdr_read);
        if (n <= 0) return -1;
        hdr_read += (size_t)n;
    }

    if (out_hdr->len < sizeof(struct intent_header) || out_hdr->len > INTENT_MAX_MSG_LEN) {
        return -1;
    }

    size_t payload_len = out_hdr->len - sizeof(struct intent_header);
    size_t to_read = payload_len;
    size_t to_store = (payload_len < body_cap) ? payload_len : (body_cap > 0 ? body_cap - 1 : 0);
    size_t body_read = 0;
    while (body_read < to_read) {
        char dummy[128];
        char* target = (body_read < to_store) ? (body_buf + body_read) : dummy;
        size_t chunk = (body_read < to_store) ? (to_store - body_read) : sizeof(dummy);
        if (chunk > to_read - body_read) chunk = to_read - body_read;
        ssize_t n = read(fd, target, chunk);
        if (n <= 0) return -1;
        body_read += (size_t)n;
    }
    if (body_cap > 0) body_buf[to_store] = '\0';
    if (payload_len >= body_cap) return -1;
    return 0;
}

/* Newlib only declares these when _POSIX_TIMERS is set; libmyos provides them */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
int clock_gettime(clockid_t clk, struct timespec* ts);
#endif

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Receive the reply to call_id. A late reply to an earlier call that timed out is dropped. */
static int recv_reply(int fd, uint32_t call_id, struct intent_header* hdr, char* buf, size_t cap, int timeout_ms) {
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = now_ms();
        hdr->call_id = 0; /* stays 0 when no header arrives */
        int rc = recv_frame(fd, hdr, buf, cap, now >= deadline ? 0 : (int)(deadline - now));
        if (rc == -ETIMEDOUT || hdr->call_id == call_id) return rc;
        if (rc < 0 && hdr->call_id == 0) return rc;
    }
}

/* A skill can be called as soon as it is registered, so calls may arrive while the provider
 * still registers the next one. They are kept here for intent_serve_one(). */
#define MAX_EARLY 8
static struct {
    struct intent_header hdr;
    char* body;
} s_early[MAX_EARLY];
static int s_num_early;

static void keep_early(const struct intent_header* hdr, const char* body) {
    char* copy = s_num_early < MAX_EARLY ? strdup(body) : NULL;
    if (!copy) return; /* the caller gets a timeout from the bus */
    s_early[s_num_early].hdr = *hdr;
    s_early[s_num_early++].body = copy;
}

static bool take_early(struct intent_header* hdr, char* body, size_t cap) {
    if (s_num_early == 0) return false;
    *hdr = s_early[0].hdr;
    snprintf(body, cap, "%s", s_early[0].body);
    free(s_early[0].body);
    memmove(&s_early[0], &s_early[1], sizeof(s_early[0]) * (size_t)--s_num_early);
    return true;
}

int intent_register_skill(int fd, const char* name, const char* description,
                          const char* input_schema_json, const char* output_schema_json,
                          bool sensitive, intent_skill_handler_t handler, void* udata) {
    if (fd < 0 || !name || !handler) return -1;

    /* Record locally */
    int slot = -1;
    for (int i = 0; i < MAX_LOCAL_SKILLS; i++) {
        if (!s_skills[i].active || strcmp(s_skills[i].name, name) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;

    /* Build JSON message */
    char body[4096];
    json_buf_t jb;
    json_buf_init(&jb, body, sizeof(body));
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "name");
    json_buf_append_str(&jb, name);
    json_buf_obj_key(&jb, "description");
    json_buf_append_str(&jb, description ? description : "");
    json_buf_obj_key(&jb, "sensitive");
    json_buf_append_bool(&jb, sensitive);

    if (input_schema_json && input_schema_json[0]) {
        json_buf_obj_key(&jb, "input_schema");
        json_buf_append_raw(&jb, input_schema_json, strlen(input_schema_json));
    }
    if (output_schema_json && output_schema_json[0]) {
        json_buf_obj_key(&jb, "output_schema");
        json_buf_append_raw(&jb, output_schema_json, strlen(output_schema_json));
    }
    json_buf_obj_end(&jb);

    if (jb.error) return -1;

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_REGISTER, cid, body, jb.len) < 0) {
        return -1;
    }

    struct intent_header rh;
    static char resp[INTENT_MAX_MSG_LEN];
    for (;;) {
        if (recv_frame(fd, &rh, resp, sizeof(resp), INTENT_DEFAULT_TIMEOUT) < 0) return -1;
        if (rh.type != INTENT_MSG_CALL_FORWARD) break;
        keep_early(&rh, resp);
    }

    static json_doc_t s_reg_doc;
    if (rh.type == INTENT_MSG_REGISTER_ACK) {
        if (json_parse(&s_reg_doc, resp, strlen(resp)) == JSON_ERR_OK) {
            bool ok = false;
            json_obj_get_bool(s_reg_doc.root, "ok", &ok);
            if (ok) {
                strncpy(s_skills[slot].name, name, sizeof(s_skills[slot].name) - 1);
                s_skills[slot].handler = handler;
                s_skills[slot].udata = udata;
                s_skills[slot].active = true;
                if (slot >= s_num_skills) s_num_skills = slot + 1;
                return 0;
            }
        }
    }
    return -1;
}

int intent_unregister_skill(int fd, const char* name) {
    if (fd < 0 || !name) return -1;

    char body[512];
    json_buf_t jb;
    json_buf_init(&jb, body, sizeof(body));
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "name");
    json_buf_append_str(&jb, name);
    json_buf_obj_end(&jb);

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_UNREGISTER, cid, body, jb.len) < 0) {
        return -1;
    }

    struct intent_header rh;
    char resp[512];
    if (recv_frame(fd, &rh, resp, sizeof(resp), INTENT_DEFAULT_TIMEOUT) < 0) {
        return -1;
    }

    for (int i = 0; i < MAX_LOCAL_SKILLS; i++) {
        if (s_skills[i].active && strcmp(s_skills[i].name, name) == 0) {
            s_skills[i].active = false;
            break;
        }
    }
    return 0;
}

int intent_reply(int fd, uint32_t call_id, bool ok, const char* text) {
    static char resp_body[INTENT_MAX_MSG_LEN];
    json_buf_t jb;
    for (int pass = 0; pass < 2; pass++) {
        json_buf_init(&jb, resp_body, sizeof(resp_body) - sizeof(struct intent_header));
        json_buf_obj_start(&jb);
        json_buf_obj_key(&jb, "call_id");
        json_buf_append_int(&jb, call_id);
        json_buf_obj_key(&jb, "ok");
        json_buf_append_bool(&jb, ok);
        json_buf_obj_key(&jb, ok ? "result" : "error");
        if (ok && (text[0] == '{' || text[0] == '[' || text[0] == '"')) json_buf_append_raw(&jb, text, strlen(text));
        else json_buf_append_str(&jb, text);
        json_buf_obj_end(&jb);
        if (!jb.error) break;
        ok = false;
        text = "Result too large";
    }
    return send_frame(fd, INTENT_MSG_RESULT, call_id, resp_body, jb.len);
}

static uint32_t s_current_call;

int intent_pending(void) {
    return s_num_early;
}

uint32_t intent_current_call(void) {
    return s_current_call;
}

int intent_serve(int fd) {
    if (fd < 0) return -1;
    s_serve_running = 1;
    while (s_serve_running) {
        int rc = intent_serve_one(fd, 500);
        if (rc < 0 && rc != -ETIMEDOUT) return -1;
    }
    return 0;
}

int intent_serve_one(int fd, int timeout_ms) {
    static char body[INTENT_MAX_MSG_LEN];
    struct intent_header hdr;
    if (!take_early(&hdr, body, sizeof(body))) {
        int rc = recv_frame(fd, &hdr, body, sizeof(body), timeout_ms);
        if (rc == -ETIMEDOUT) return rc;
        if (rc < 0) return -1;
    }

    if (hdr.type == INTENT_MSG_CALL_FORWARD) {
        static json_doc_t doc;
        json_err_t perr = json_parse(&doc, body, strlen(body));
        if (perr != JSON_ERR_OK) {
            /* Answer, so the caller does not wait for its timeout */
            char fail[160];
            int fl = snprintf(fail, sizeof(fail), "{\"call_id\":%u,\"ok\":false,\"error\":\"Request rejected: %s\"}",
                              (unsigned int)hdr.call_id, json_strerror(perr));
            send_frame(fd, INTENT_MSG_RESULT, hdr.call_id, fail, (size_t)fl);
            return 0;
        }

        int call_id = 0;
        json_obj_get_int(doc.root, "call_id", &call_id);
        int caller_agent = 0;
        json_obj_get_int(doc.root, "caller_agent", &caller_agent);
        int caller_pid = 0;
        json_obj_get_int(doc.root, "caller_pid", &caller_pid);
        s_current_call = (uint32_t)call_id;
        s_current_caller_agent = caller_agent;
        s_current_caller_pid = caller_pid;
        const char* princ = json_obj_get_str(doc.root, "caller_principal");
        if (princ) {
            strncpy(s_current_caller_principal, princ, sizeof(s_current_caller_principal) - 1);
            s_current_caller_principal[sizeof(s_current_caller_principal) - 1] = '\0';
        } else {
            s_current_caller_principal[0] = '\0';
        }

        const char* skill_name = json_obj_get_str(doc.root, "skill");
        const json_val_t* args_val = json_obj_get(doc.root, "args");

        /* Find handler */
        local_skill_t* sk = NULL;
        if (skill_name) {
            for (int i = 0; i < s_num_skills; i++) {
                if (s_skills[i].active && strcmp(s_skills[i].name, skill_name) == 0) {
                    sk = &s_skills[i];
                    break;
                }
            }
        }

        static char result_buf[INTENT_MAX_MSG_LEN - 256];
        static char err_buf[256];
        result_buf[0] = '\0';
        err_buf[0] = '\0';

        int handler_rc = -1;
        if (sk && sk->handler) {
            /* Format args as JSON string */
            static char args_str[INTENT_MAX_MSG_LEN];
            if (args_val && args_val->type == JSON_TYPE_STRING) {
                strncpy(args_str, args_val->u.str.ptr, sizeof(args_str) - 1);
                args_str[sizeof(args_str) - 1] = '\0';
            } else if (args_val) {
                const char* raw_args = strstr(body, "\"args\":");
                if (raw_args) {
                    raw_args += 7;
                    while (*raw_args == ' ') raw_args++;
                    extract_json_value(raw_args, args_str, sizeof(args_str));
                } else {
                    strcpy(args_str, "{}");
                }
            } else {
                strcpy(args_str, "{}");
            }

            handler_rc = sk->handler(skill_name, args_str, result_buf, sizeof(result_buf),
                                     err_buf, sizeof(err_buf), sk->udata);
        } else {
            snprintf(err_buf, sizeof(err_buf), "Skill not found or inactive");
        }

        const char* text = handler_rc == 0 ? result_buf : err_buf[0] ? err_buf : "Execution failed";
        if (handler_rc != INTENT_DEFERRED) intent_reply(fd, (uint32_t)call_id, handler_rc == 0, text);
    }
    return 0;
}

void intent_break_serve(void) {
    s_serve_running = 0;
}

int intent_call(int fd, const char* skill, const char* json_args,
                char* json_result, size_t result_cap, int timeout_ms) {
    if (fd < 0 || !skill) return -1;

    static char body[INTENT_MAX_MSG_LEN];
    json_buf_t jb;
    json_buf_init(&jb, body, sizeof(body));
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "skill");
    json_buf_append_str(&jb, skill);
    if (timeout_ms > 0) {
        json_buf_obj_key(&jb, "timeout");
        json_buf_append_int(&jb, timeout_ms);
    }
    json_buf_obj_key(&jb, "args");
    if (json_args && (json_args[0] == '{' || json_args[0] == '[')) {
        json_buf_append_raw(&jb, json_args, strlen(json_args));
    } else if (json_args && json_args[0]) {
        json_buf_append_str(&jb, json_args);
    } else {
        json_buf_append_raw(&jb, "{}", 2);
    }
    json_buf_obj_end(&jb);

    if (jb.error) return -1;

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_CALL, cid, body, jb.len) < 0) {
        return -1;
    }

    if (timeout_ms <= 0) timeout_ms = INTENT_DEFAULT_TIMEOUT;

    struct intent_header rh;
    static char resp[INTENT_MAX_MSG_LEN];
    int rc = recv_reply(fd, cid, &rh, resp, sizeof(resp), timeout_ms);
    if (rc < 0) {
        if (json_result && result_cap > 0) {
            snprintf(json_result, result_cap, "%s", (rc == -ETIMEDOUT) ? "Timed out" : "Call failed");
        }
        return -1;
    }

    static json_doc_t doc;
    if (rh.type == INTENT_MSG_RESULT) {
        if (json_parse(&doc, resp, strlen(resp)) == JSON_ERR_OK) {
            bool ok = false;
            json_obj_get_bool(doc.root, "ok", &ok);
            if (ok) {
                const char* res = strstr(resp, "\"result\":");
                if (res && json_result && result_cap > 0) {
                    res += 9;
                    while (*res == ' ') res++;
                    extract_json_value(res, json_result, result_cap);
                }
                return 0;
            } else {
                const char* err = json_obj_get_str(doc.root, "error");
                if (json_result && result_cap > 0) {
                    snprintf(json_result, result_cap, "%s", err ? err : "Call error");
                }
                return -1;
            }
        }
    } else if (rh.type == INTENT_MSG_ERROR) {
        if (json_parse(&doc, resp, strlen(resp)) == JSON_ERR_OK) {
            const char* err = json_obj_get_str(doc.root, "error");
            if (json_result && result_cap > 0) {
                snprintf(json_result, result_cap, "%s", err ? err : "Daemon error");
            }
        }
        return -1;
    }

    return -1;
}

static int list_skills(int fd, const char* query, char* out_json, size_t cap) {
    if (fd < 0 || !out_json || cap == 0) return -1;

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_LIST, cid, query, strlen(query)) < 0) return -1;

    struct intent_header rh;
    int rc = recv_reply(fd, cid, &rh, out_json, cap, INTENT_DEFAULT_TIMEOUT);
    if (rc < 0 || rh.type != INTENT_MSG_LIST_ACK) return -1;
    return 0;
}

int intent_list_skills(int fd, char* out_json, size_t cap) {
    return list_skills(fd, "{}", out_json, cap);
}

int intent_list_callable(int fd, char* out_json, size_t cap) {
    return list_skills(fd, "{\"callable\":true,\"schemas\":true}", out_json, cap);
}

int intent_list_approvals(int fd, char* out_json, size_t cap) {
    if (fd < 0 || !out_json || cap == 0) return -1;

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_LIST_APPROVALS, cid, "{}", 2) < 0) return -1;

    struct intent_header rh;
    int rc = recv_frame(fd, &rh, out_json, cap, INTENT_DEFAULT_TIMEOUT);
    if (rc < 0 || rh.type != INTENT_MSG_LIST_APPROVALS_ACK) return -1;
    return 0;
}

int intent_resolve_approval(int fd, uint32_t approval_id, bool approved, char* err_buf, size_t err_cap) {
    if (fd < 0) return -1;

    char body[256];
    json_buf_t jb;
    json_buf_init(&jb, body, sizeof(body));
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "id");
    json_buf_append_int(&jb, approval_id);
    json_buf_obj_key(&jb, "approved");
    json_buf_append_bool(&jb, approved);
    json_buf_obj_end(&jb);

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_RESOLVE_APPROVAL, cid, body, jb.len) < 0) return -1;

    struct intent_header rh;
    char resp[512];
    int rc = recv_frame(fd, &rh, resp, sizeof(resp), INTENT_DEFAULT_TIMEOUT);
    if (rc < 0 || rh.type != INTENT_MSG_RESOLVE_APPROVAL_ACK) return -1;

    static json_doc_t doc;
    if (json_parse(&doc, resp, strlen(resp)) == JSON_ERR_OK) {
        bool ok = false;
        json_obj_get_bool(doc.root, "ok", &ok);
        if (!ok) {
            const char* err = json_obj_get_str(doc.root, "error");
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "%s", err ? err : "Resolve failed");
            return -1;
        }
    }
    return 0;
}

int intent_get_stats(int fd, char* out_json, size_t cap) {
    if (fd < 0 || !out_json || cap == 0) return -1;

    uint32_t cid = s_next_call_id++;
    if (send_frame(fd, INTENT_MSG_STATS, cid, "{}", 2) < 0) return -1;

    struct intent_header rh;
    int rc = recv_frame(fd, &rh, out_json, cap, INTENT_DEFAULT_TIMEOUT);
    if (rc < 0 || rh.type != INTENT_MSG_STATS_ACK) return -1;
    return 0;
}
