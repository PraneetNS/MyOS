/* sysinfo.h - system facts shared by the desktop apps */
#ifndef MYOS_SYSINFO_H
#define MYOS_SYSINFO_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <agent.h>

static inline int si_read(const char* path, char* buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t got = 0;
    ssize_t n;
    while (got + 1 < cap && (n = read(fd, buf + got, cap - 1 - got)) > 0) got += (size_t)n;
    close(fd);
    buf[got] = '\0';
    return (int)got;
}

static inline long si_field(const char* text, const char* key) {
    const char* p = strstr(text, key);
    return p ? strtol(p + strlen(key), NULL, 10) : 0;
}

/* CPU use since the previous call, in percent */
static inline int si_cpu_percent(void) {
    static unsigned long last_busy, last_all;
    char buf[1024];
    unsigned long user = 0, nice = 0, sys = 0, idle = 0;
    if (si_read("/proc/stat", buf, sizeof(buf)) <= 0 ||
        sscanf(buf, "cpu %lu %lu %lu %lu", &user, &nice, &sys, &idle) != 4) return 0;
    unsigned long busy = user + nice + sys, all = busy + idle;
    int pct = all > last_all ? (int)((busy - last_busy) * 100 / (all - last_all)) : 0;
    last_busy = busy;
    last_all = all;
    return pct;
}

static inline void si_memory(long* total_kb, long* free_kb) {
    char buf[1024];
    *total_kb = *free_kb = 0;
    if (si_read("/proc/meminfo", buf, sizeof(buf)) > 0) {
        *total_kb = si_field(buf, "MemTotal:");
        *free_kb = si_field(buf, "MemFree:");
    }
}

/* Agents with at least one live process, and the tokens all agents have used */
static inline int si_agents(long* tokens) {
    int n = 0;
    *tokens = 0;
    for (int id = 1; id <= MAX_AGENTS; id++) {
        agent_info_t a;
        if (agent_info(id, &a) != 0) continue;
        *tokens += a.usage.tokens_used;
        if (a.state == AGENT_STATE_RUNNING && a.usage.procs_count > 0) n++;
    }
    return n;
}

/* Local time from the offset in minutes kept in /etc/timezone */
static inline void si_local_time(struct tm* tm) {
    char buf[32];
    int offset = si_read("/etc/timezone", buf, sizeof(buf)) > 0 ? atoi(buf) : 0;
    time_t t = time(NULL) + offset * 60;
    gmtime_r(&t, tm);
}

/* Wallpaper colors, top and bottom. The choice is kept in /etc/myos/wallpaper. */
#define SI_WALLPAPERS 5
static const struct { const char* name; uint32_t top, bottom; } si_wallpapers[SI_WALLPAPERS] = {
    { "Midnight", 0xFF0B1020, 0xFF24365C }, { "Aurora", 0xFF071A1C, 0xFF1D5A54 },
    { "Dusk", 0xFF160E26, 0xFF573A68 },     { "Ember", 0xFF1A0F0E, 0xFF6A3A2A },
    { "Graphite", 0xFF0E0F12, 0xFF2C3038 },
};

static inline int si_wallpaper(void) {
    char buf[8];
    int n = si_read("/etc/myos/wallpaper", buf, sizeof(buf)) > 0 ? atoi(buf) : 0;
    return n >= 0 && n < SI_WALLPAPERS ? n : 0;
}

#endif
