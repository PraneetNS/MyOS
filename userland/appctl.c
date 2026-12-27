/* appctl - add, remove, inspect and run MyOS apps. See include/apps.h for the format. */
#include "include/apps.h"

static int usage(void) {
    printf("Usage:\n"
           "  appctl list\n"
           "  appctl info <id>\n"
           "  appctl open <id>                  start in the background\n"
           "  appctl run <id>                   run here and wait\n"
           "  appctl install <program> [options]\n"
           "      --name <text>      shown name (default: file name)\n"
           "      --window           it draws its own window (default: runs in a terminal)\n"
           "      --folder <dir>     folder under /home it may change (default: its own)\n"
           "      --network          allow network connections\n"
           "  appctl remove <id>\n"
           "  appctl trust <id> | untrust <id>  run without or with the sandbox\n");
    return 2;
}

static bool copy_file(const char* from, const char* to) {
    int in = open(from, O_RDONLY);
    if (in < 0) return false;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) {
        close(in);
        return false;
    }
    static char buf[32768];
    ssize_t n;
    bool ok = true;
    while (ok && (n = read(in, buf, sizeof(buf))) != 0) {
        if (n < 0) ok = false;
        for (ssize_t done = 0; ok && done < n;) {
            ssize_t w = write(out, buf + done, (size_t)(n - done));
            if (w <= 0) ok = false;
            else done += w;
        }
    }
    close(in);
    if (close(out) != 0) ok = false;
    if (!ok) unlink(to);
    return ok;
}

static int install(int argc, char** argv) {
    const char *src = NULL, *name = NULL, *folder = NULL;
    bool window = false, network = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) name = argv[++i];
        else if (strcmp(argv[i], "--folder") == 0 && i + 1 < argc) folder = argv[++i];
        else if (strcmp(argv[i], "--window") == 0) window = true;
        else if (strcmp(argv[i], "--network") == 0) network = true;
        else if (argv[i][0] != '-' && !src) src = argv[i];
        else return usage();
    }
    if (!src) return usage();

    const char* base = strrchr(src, '/');
    base = base ? base + 1 : src;
    if (!name) name = base;
    if (strpbrk(name, "\r\n") || (folder && strpbrk(folder, "\r\n"))) {
        fprintf(stderr, "appctl: names must be a single line\n");
        return 2;
    }
    /* "My App.elf" -> "my-app" */
    char id[32];
    size_t n = 0;
    for (const char* p = name; *p && n < sizeof(id) - 1; p++) {
        char c = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
        if (strcmp(p, ".elf") == 0) break;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) id[n++] = c;
        else if (n > 0 && id[n - 1] != '-') id[n++] = '-';
    }
    while (n > 0 && id[n - 1] == '-') n--;
    id[n] = '\0';
    app_t a;
    if (!app_id_ok(id)) {
        fprintf(stderr, "appctl: the name needs a letter or digit\n");
        return 2;
    }
    if (app_find(id, &a)) {
        fprintf(stderr, "appctl: '%s' already exists; remove it first or choose another --name\n", id);
        return 1;
    }
    if (folder) {
        char used[80];
        memset(&a, 0, sizeof(a));
        snprintf(a.id, sizeof(a.id), "%s", id);
        snprintf(a.folder, sizeof(a.folder), "%s", folder);
        app_folder(&a, used, sizeof(used));
        if (strcmp(used, folder) != 0) {
            fprintf(stderr, "appctl: --folder must be a folder inside /home, outside " APPS_USER "\n");
            return 2;
        }
    }

    unsigned char magic[4] = { 0 };
    int fd = open(src, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "appctl: cannot open %s: %s\n", src, strerror(errno));
        return 1;
    }
    ssize_t got = read(fd, magic, 4);
    close(fd);
    if (got != 4 || (memcmp(magic, "\177ELF", 4) != 0 && memcmp(magic, "#!", 2) != 0)) {
        fprintf(stderr, "appctl: %s is not a program (Linux x86-64 ELF) or a #! script\n", src);
        return 1;
    }

    char dir[64], bin[128], manifest[96];
    snprintf(dir, sizeof(dir), "%s/%s", APPS_USER, id);
    snprintf(bin, sizeof(bin), "%s/program", dir);
    snprintf(manifest, sizeof(manifest), "%s/%s.app", APPS_USER, id);
    mkdir(APPS_USER, 0755);
    mkdir(dir, 0755);
    if (!copy_file(src, bin)) {
        fprintf(stderr, "appctl: cannot copy to %s: %s\n", bin, strerror(errno));
        return 1;
    }
    FILE* f = fopen(manifest, "w");
    if (!f) {
        fprintf(stderr, "appctl: cannot write %s: %s\n", manifest, strerror(errno));
        return 1;
    }
    fprintf(f, "name=%s\nexec=%s\nabout=Added from %s\nterminal=%s\nnetwork=%s\n", name, bin, base,
            window ? "no" : "yes", network ? "yes" : "no");
    if (folder) fprintf(f, "folder=%s\n", folder);
    if (fclose(f) != 0) return 1;
    printf("Installed '%s' as %s. It runs in a sandbox.\n", name, id);
    return 0;
}

/* Rewrites the trusted list without id, then adds it when on is set */
static int set_trust(const char* id, bool on) {
    static char keep[4096];
    size_t n = 0;
    char line[64];
    FILE* f = fopen(APPS_TRUSTED, "r");
    while (f && fgets(line, sizeof(line), f)) {
        app_trim(line);
        if (line[0] && strcmp(line, id) != 0 && n + strlen(line) + 2 < sizeof(keep))
            n += (size_t)snprintf(keep + n, sizeof(keep) - n, "%s\n", line);
    }
    if (f) fclose(f);
    f = fopen(APPS_TRUSTED, "w");
    if (!f) {
        fprintf(stderr, "appctl: cannot write " APPS_TRUSTED ": %s\n", strerror(errno));
        return 1;
    }
    fputs(keep, f);
    if (on) fprintf(f, "%s\n", id);
    return fclose(f) == 0 ? 0 : 1;
}

static int remove_app(const app_t* a) {
    if (a->system) {
        fprintf(stderr, "appctl: '%s' is part of the system\n", a->id);
        return 1;
    }
    char path[400], dir[64];
    snprintf(path, sizeof(path), "%s/%s.app", APPS_USER, a->id);
    snprintf(dir, sizeof(dir), "%s/%s", APPS_USER, a->id);
    if (unlink(path) != 0) {
        fprintf(stderr, "appctl: cannot remove %s: %s\n", path, strerror(errno));
        return 1;
    }
    set_trust(a->id, false);
    /* Only what appctl created. Files the app saved stay where they are. */
    snprintf(path, sizeof(path), "%s/program", dir);
    unlink(path);
    if (rmdir(dir) != 0 && access(dir, F_OK) == 0) printf("Removed. Its saved files are still in %s\n", dir);
    else printf("Removed.\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const char* cmd = argv[1];
    if (strcmp(cmd, "list") == 0) {
        static app_t list[APPS_MAX];
        int n = apps_load(list, APPS_MAX);
        for (int i = 0; i < n; i++)
            printf("%-16s %-22s %s\n", list[i].id, list[i].name,
                   list[i].system ? "system" : (list[i].trusted ? "trusted" : "sandboxed"));
        return 0;
    }
    if (strcmp(cmd, "install") == 0) return install(argc - 2, argv + 2);

    app_t a;
    if (argc != 3) return usage();
    if (!app_find(argv[2], &a)) {
        fprintf(stderr, "appctl: no app '%s'\n", argv[2]);
        return 1;
    }
    if (strcmp(cmd, "run") == 0) return app_run(&a);
    if (strcmp(cmd, "open") == 0) return app_launch(&a) ? 0 : 1;
    if (strcmp(cmd, "remove") == 0) return remove_app(&a);
    if (strcmp(cmd, "trust") == 0 || strcmp(cmd, "untrust") == 0) {
        if (a.system) {
            fprintf(stderr, "appctl: '%s' is part of the system\n", a.id);
            return 1;
        }
        return set_trust(a.id, cmd[0] == 't');
    }
    if (strcmp(cmd, "info") == 0) {
        char folder[80];
        app_folder(&a, folder, sizeof(folder));
        printf("Name:     %s\nAbout:    %s\nRuns:     %s%s\n", a.name, a.about, a.exec, a.terminal ? " (in a terminal)" : "");
        if (a.trusted) printf("Sandbox:  none, it has your full access\n");
        else printf("Sandbox:  may change %s, network %s\n", folder, a.network ? "on" : "off");
        return 0;
    }
    return usage();
}
