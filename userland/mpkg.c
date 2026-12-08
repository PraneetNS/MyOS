#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <zlib.h>

#define MPKG_DB_DIR      "/var/lib/mpkg"
#define MPKG_DB_FILE     "/var/lib/mpkg/db.tsv"
#define MPKG_JOURNAL     "/var/lib/mpkg/journal.log"
#define MPKG_STAGE_DIR   "/var/lib/mpkg/stage"
#define MPKG_HIST_DIR    "/var/lib/mpkg/history"
#define MPKG_HIST_LOG    "/var/lib/mpkg/history.log"
#define MPKG_PUBKEY      "/etc/mpkg/keys/repo.pub"
#define MPKG_DEFAULT_REPO "/var/cache/mpkg/repo"

#define MAX_PKGS   128
#define MAX_FILES  64
#define MAX_DEPS   16

typedef struct {
    char path[160];
    char sha256[65];
    int mode;
} pkg_file_t;

typedef struct {
    char name[64];
    char version[32];
    char license[32];
    char tarball[128];
    char sha256[65];
    char deps[MAX_DEPS][64];
    int num_deps;
    pkg_file_t files[MAX_FILES];
    int num_files;
    int auto_installed;
} pkg_rec_t;

static void mkdir_p(const char* path) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int read_entire_file(const char* path, uint8_t** out_buf, size_t* out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return -1; }
    size_t sz = (size_t)st.st_size;
    uint8_t* buf = (uint8_t*)malloc(sz + 1);
    if (!buf) { close(fd); return -1; }
    size_t off = 0;
    while (off < sz) {
        ssize_t n = read(fd, buf + off, sz - off);
        if (n <= 0) { free(buf); close(fd); return -1; }
        off += (size_t)n;
    }
    buf[sz] = '\0';
    close(fd);
    *out_buf = buf;
    *out_len = sz;
    return 0;
}

static int sha256_file_hex(const char* path, char hex[65]) {
    uint8_t* buf = NULL;
    size_t len = 0;
    if (read_entire_file(path, &buf, &len) != 0) return -1;
    uint8_t digest[32];
    SHA256(buf, len, digest);
    free(buf);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[i * 2] = hx[digest[i] >> 4];
        hex[i * 2 + 1] = hx[digest[i] & 0xF];
    }
    hex[64] = '\0';
    return 0;
}

static int verify_ed25519_sig(const char* data_path, const char* sig_path, const char* pubkey_path) {
    FILE* kf = fopen(pubkey_path, "r");
    if (!kf) {
        fprintf(stderr, "mpkg: cannot open public key %s\n", pubkey_path);
        return -1;
    }
    EVP_PKEY* pkey = PEM_read_PUBKEY(kf, NULL, NULL, NULL);
    fclose(kf);
    if (!pkey) {
        fprintf(stderr, "mpkg: invalid PEM public key %s\n", pubkey_path);
        return -1;
    }

    uint8_t *data = NULL, *sig = NULL;
    size_t dlen = 0, slen = 0;
    if (read_entire_file(data_path, &data, &dlen) != 0 ||
        read_entire_file(sig_path, &sig, &slen) != 0) {
        free(data); free(sig); EVP_PKEY_free(pkey);
        fprintf(stderr, "mpkg: missing data or signature (%s / %s)\n", data_path, sig_path);
        return -1;
    }

    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    int ok = (mctx &&
              EVP_DigestVerifyInit(mctx, NULL, NULL, NULL, pkey) == 1 &&
              EVP_DigestVerify(mctx, sig, slen, data, dlen) == 1);
    EVP_MD_CTX_free(mctx);
    EVP_PKEY_free(pkey);
    free(data);
    free(sig);
    return ok ? 0 : -1;
}

static int copy_file_atomic(const char* src, const char* dst, int mode) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", dst);
    char* sl = strrchr(dir, '/');
    if (sl && sl != dir) { *sl = '\0'; mkdir_p(dir); }

    char tmp[280];
    snprintf(tmp, sizeof(tmp), "%s.mpkg.tmp", dst);
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return -1;
    int out_fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, mode ? mode : 0755);
    if (out_fd < 0) { close(in_fd); return -1; }
    uint8_t buf[65536];
    ssize_t n;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w <= 0) { close(in_fd); close(out_fd); unlink(tmp); return -1; }
            off += w;
        }
    }
    fsync(out_fd);
    close(in_fd);
    close(out_fd);
    if (n < 0) { unlink(tmp); return -1; }
    chmod(tmp, mode ? (mode_t)mode : 0755);
    if (rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* Minimal POSIX ustar .tar.gz extractor using zlib */
static unsigned long parse_octal(const char* s, size_t n) {
    unsigned long v = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] >= '0' && s[i] <= '7') v = (v << 3) | (unsigned long)(s[i] - '0');
    }
    return v;
}

static int extract_targz(const char* tgz_path, const char* dest_dir) {
    gzFile gz = gzopen(tgz_path, "rb");
    if (!gz) return -1;
    mkdir_p(dest_dir);

    unsigned char hdr[512];
    while (1) {
        int r = gzread(gz, hdr, 512);
        if (r == 0) break;
        if (r != 512) { gzclose(gz); return -1; }
        int all_zero = 1;
        for (int i = 0; i < 512; i++) if (hdr[i]) { all_zero = 0; break; }
        if (all_zero) break;

        char name[256];
        memset(name, 0, sizeof(name));
        if (hdr[345]) {
            snprintf(name, sizeof(name), "%.155s/%.100s", (char*)(hdr + 345), (char*)hdr);
        } else {
            snprintf(name, sizeof(name), "%.100s", (char*)hdr);
        }
        /* Reject path traversal in tarballs */
        if (strstr(name, "..") != NULL || name[0] == '/') {
            fprintf(stderr, "mpkg: unsafe tar entry '%s' rejected\n", name);
            gzclose(gz);
            return -1;
        }

        unsigned long mode = parse_octal((char*)(hdr + 100), 8);
        unsigned long size = parse_octal((char*)(hdr + 124), 12);
        char typeflag = (char)hdr[156];

        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dest_dir, name);
        if (typeflag == '5') {
            mkdir_p(full);
        } else if (typeflag == '0' || typeflag == '\0') {
            char dir[512];
            snprintf(dir, sizeof(dir), "%s", full);
            char* sl = strrchr(dir, '/');
            if (sl) { *sl = '\0'; mkdir_p(dir); }
            int fd = open(full, O_CREAT | O_WRONLY | O_TRUNC, mode ? (mode_t)mode : 0644);
            if (fd < 0) { gzclose(gz); return -1; }
            unsigned long rem = size;
            unsigned char buf[16384];
            while (rem > 0) {
                unsigned long chunk = rem < sizeof(buf) ? rem : sizeof(buf);
                int nr = gzread(gz, buf, (unsigned int)chunk);
                if (nr <= 0) { close(fd); gzclose(gz); return -1; }
                ssize_t off = 0;
                while (off < nr) {
                    ssize_t w = write(fd, buf + off, (size_t)(nr - off));
                    if (w <= 0) { close(fd); gzclose(gz); return -1; }
                    off += w;
                }
                rem -= (unsigned long)nr;
            }
            fsync(fd);
            close(fd);
            chmod(full, mode ? (mode_t)mode : 0644);
            unsigned long pad = (512 - (size % 512)) % 512;
            if (pad > 0) {
                unsigned char skip[512];
                gzread(gz, skip, (unsigned int)pad);
            }
        }
    }
    gzclose(gz);
    return 0;
}

/* Parse declarative manifest.conf (key=value lines, file=PATH:MODE:SHA256) */
static int parse_manifest(const char* path, pkg_rec_t* rec) {
    memset(rec, 0, sizeof(*rec));
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';
        if (!line[0] || line[0] == '#') continue;
        if (strncmp(line, "name=", 5) == 0) snprintf(rec->name, sizeof(rec->name), "%s", line + 5);
        else if (strncmp(line, "version=", 8) == 0) snprintf(rec->version, sizeof(rec->version), "%s", line + 8);
        else if (strncmp(line, "license=", 8) == 0) snprintf(rec->license, sizeof(rec->license), "%s", line + 8);
        else if (strncmp(line, "dep=", 4) == 0 && rec->num_deps < MAX_DEPS) {
            snprintf(rec->deps[rec->num_deps++], 64, "%s", line + 4);
        } else if (strncmp(line, "file=", 5) == 0 && rec->num_files < MAX_FILES) {
            char* p1 = line + 5;
            char* c1 = strchr(p1, ':');
            if (!c1) continue;
            *c1 = '\0';
            char* p2 = c1 + 1;
            char* c2 = strchr(p2, ':');
            if (!c2) continue;
            *c2 = '\0';
            char* p3 = c2 + 1;
            pkg_file_t* pf = &rec->files[rec->num_files++];
            snprintf(pf->path, sizeof(pf->path), "%s", p1);
            pf->mode = (int)strtol(p2, NULL, 8);
            snprintf(pf->sha256, sizeof(pf->sha256), "%s", p3);
        }
    }
    fclose(f);
    return rec->name[0] ? 0 : -1;
}

/* Load/save ownership DB (/var/lib/mpkg/db.tsv) */
static pkg_rec_t s_db[MAX_PKGS];
static int s_db_count = 0;

static void db_load(void) {
    s_db_count = 0;
    FILE* f = fopen(MPKG_DB_FILE, "r");
    if (!f) return;
    char line[512];
    pkg_rec_t* cur = NULL;
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';
        if (strncmp(line, "PKG\t", 4) == 0 && s_db_count < MAX_PKGS) {
            cur = &s_db[s_db_count++];
            memset(cur, 0, sizeof(*cur));
            sscanf(line + 4, "%63[^\t]\t%31[^\t]\t%31[^\t]\t%d",
                   cur->name, cur->version, cur->license, &cur->auto_installed);
        } else if (cur && strncmp(line, "DEP\t", 4) == 0 && cur->num_deps < MAX_DEPS) {
            snprintf(cur->deps[cur->num_deps++], 64, "%s", line + 4);
        } else if (cur && strncmp(line, "FILE\t", 5) == 0 && cur->num_files < MAX_FILES) {
            pkg_file_t* pf = &cur->files[cur->num_files++];
            sscanf(line + 5, "%159[^\t]\t%o\t%64s", pf->path, (unsigned int*)&pf->mode, pf->sha256);
        }
    }
    fclose(f);
}

static int db_save_atomic(void) {
    mkdir_p(MPKG_DB_DIR);
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", MPKG_DB_FILE);
    FILE* f = fopen(tmp, "w");
    if (!f) return -1;
    for (int i = 0; i < s_db_count; i++) {
        pkg_rec_t* p = &s_db[i];
        fprintf(f, "PKG\t%s\t%s\t%s\t%d\n", p->name, p->version,
                p->license[0] ? p->license : "unknown", p->auto_installed);
        for (int d = 0; d < p->num_deps; d++) fprintf(f, "DEP\t%s\n", p->deps[d]);
        for (int k = 0; k < p->num_files; k++) {
            fprintf(f, "FILE\t%s\t%o\t%s\n", p->files[k].path, (unsigned int)p->files[k].mode, p->files[k].sha256);
        }
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return rename(tmp, MPKG_DB_FILE);
}

static int db_find(const char* name) {
    for (int i = 0; i < s_db_count; i++) {
        if (strcmp(s_db[i].name, name) == 0) return i;
    }
    return -1;
}

/* Signed repo INDEX.tsv loader */
static pkg_rec_t s_index[MAX_PKGS];
static int s_index_count = 0;

static int load_signed_index(const char* repo_dir, const char* pubkey_path) {
    char idx_path[256], sig_path[280];
    snprintf(idx_path, sizeof(idx_path), "%s/INDEX.tsv", repo_dir);
    snprintf(sig_path, sizeof(sig_path), "%s/INDEX.tsv.sig", repo_dir);
    if (verify_ed25519_sig(idx_path, sig_path, pubkey_path) != 0) {
        fprintf(stderr, "mpkg: SECURITY ERROR: Ed25519 signature verification failed for %s\n", idx_path);
        return -1;
    }
    s_index_count = 0;
    FILE* f = fopen(idx_path, "r");
    if (!f) return -1;
    char line[512];
    while (fgets(line, sizeof(line), f) && s_index_count < MAX_PKGS) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';
        if (!line[0] || line[0] == '#') continue;
        pkg_rec_t* r = &s_index[s_index_count];
        memset(r, 0, sizeof(*r));
        char deps_csv[256] = "-";
        if (sscanf(line, "%63[^\t]\t%31[^\t]\t%31[^\t]\t%127[^\t]\t%64[^\t]\t%255[^\t]",
                   r->name, r->version, r->license, r->tarball, r->sha256, deps_csv) >= 5) {
            if (strcmp(deps_csv, "-") != 0 && deps_csv[0]) {
                char* tok = strtok(deps_csv, ",");
                while (tok && r->num_deps < MAX_DEPS) {
                    snprintf(r->deps[r->num_deps++], 64, "%s", tok);
                    tok = strtok(NULL, ",");
                }
            }
            s_index_count++;
        }
    }
    fclose(f);
    return 0;
}

static int index_find(const char* name) {
    for (int i = 0; i < s_index_count; i++) {
        if (strcmp(s_index[i].name, name) == 0) return i;
    }
    return -1;
}

static void journal_write(const char* msg) {
    mkdir_p(MPKG_DB_DIR);
    int fd = open(MPKG_JOURNAL, O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (fd >= 0) {
        write(fd, msg, strlen(msg));
        write(fd, "\n", 1);
        fsync(fd);
        close(fd);
    }
}

static void history_record(const char* action, const char* pkg, const char* ver) {
    mkdir_p(MPKG_HIST_DIR);
    /* Snapshot current DB before mutation */
    int gen = 1;
    FILE* hf = fopen(MPKG_HIST_LOG, "r");
    if (hf) {
        char line[256];
        while (fgets(line, sizeof(line), hf)) gen++;
        fclose(hf);
    }
    char snap[256];
    snprintf(snap, sizeof(snap), "%s/gen_%04d.tsv", MPKG_HIST_DIR, gen);
    struct stat st;
    if (stat(MPKG_DB_FILE, &st) == 0) {
        copy_file_atomic(MPKG_DB_FILE, snap, 0644);
    } else {
        int fd = open(snap, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd >= 0) close(fd);
    }
    hf = fopen(MPKG_HIST_LOG, "a");
    if (hf) {
        fprintf(hf, "%d\t%ld\t%s\t%s\t%s\n", gen, (long)time(NULL), action, pkg, ver);
        fflush(hf);
        fsync(fileno(hf));
        fclose(hf);
    }
}

static void rm_rf_simple(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) { unlink(dir); return; }
    struct dirent* de;
    char p[512];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) rm_rf_simple(p);
        else unlink(p);
    }
    closedir(d);
    rmdir(dir);
}

static int recover_journal(void) {
    struct stat st;
    if (stat(MPKG_JOURNAL, &st) != 0) return 0;
    printf("mpkg: recovering incomplete journal %s...\n", MPKG_JOURNAL);
    /* Remove any partial staging files and files listed as COMMITTED without DONE */
    FILE* f = fopen(MPKG_JOURNAL, "r");
    if (f) {
        char line[256];
        int has_done = 0;
        char committed_files[MAX_FILES][160];
        int n_cf = 0;
        while (fgets(line, sizeof(line), f)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';
            if (strcmp(line, "DONE") == 0) has_done = 1;
            else if (strncmp(line, "INSTALL_FILE ", 13) == 0 && n_cf < MAX_FILES) {
                snprintf(committed_files[n_cf++], 160, "%s", line + 13);
            }
        }
        fclose(f);
        if (!has_done) {
            /* Roll back any partially committed files not owned by DB */
            db_load();
            for (int i = 0; i < n_cf; i++) {
                int owned = 0;
                for (int p = 0; p < s_db_count && !owned; p++) {
                    for (int k = 0; k < s_db[p].num_files; k++) {
                        if (strcmp(s_db[p].files[k].path, committed_files[i]) == 0) { owned = 1; break; }
                    }
                }
                if (!owned) unlink(committed_files[i]);
            }
        }
    }
    rm_rf_simple(MPKG_STAGE_DIR);
    unlink(MPKG_JOURNAL);
    printf("mpkg: journal recovery complete\n");
    return 1;
}

static int install_one(const char* name, const char* repo_dir, const char* pubkey,
                       int is_auto, const char* fault_inject) {
    int idx = index_find(name);
    if (idx < 0) {
        fprintf(stderr, "mpkg: package '%s' not found in signed index\n", name);
        return 1;
    }
    pkg_rec_t* ir = &s_index[idx];

    /* Resolve dependencies first */
    for (int d = 0; d < ir->num_deps; d++) {
        if (db_find(ir->deps[d]) < 0) {
            if (install_one(ir->deps[d], repo_dir, pubkey, 1, NULL) != 0) return 1;
        }
    }

    /* Check CAP_PKG_INSTALL write permission to /var/lib/mpkg */
    mkdir_p(MPKG_DB_DIR);
    int probe = open("/var/lib/mpkg/.cap_probe", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (probe < 0) {
        fprintf(stderr, "mpkg: permission denied writing /var/lib/mpkg (requires CAP_PKG_INSTALL): %s\n", strerror(errno));
        return 1;
    }
    close(probe);
    unlink("/var/lib/mpkg/.cap_probe");

    char tgz[256], sig[280];
    snprintf(tgz, sizeof(tgz), "%s/%s", repo_dir, ir->tarball);
    snprintf(sig, sizeof(sig), "%s/%s.sig", repo_dir, ir->tarball);

    /* Verify Ed25519 signature + SHA-256 of tarball */
    if (verify_ed25519_sig(tgz, sig, pubkey) != 0) {
        fprintf(stderr, "mpkg: SECURITY ERROR: Ed25519 signature invalid for %s\n", ir->tarball);
        return 1;
    }
    char actual_sha[65];
    if (sha256_file_hex(tgz, actual_sha) != 0 || strcmp(actual_sha, ir->sha256) != 0) {
        fprintf(stderr, "mpkg: SECURITY ERROR: SHA-256 mismatch for %s\n", ir->tarball);
        return 1;
    }

    /* Begin atomic journaled transaction */
    char jline[256];
    snprintf(jline, sizeof(jline), "BEGIN %s %s", ir->name, ir->version);
    journal_write(jline);

    char stg[256];
    snprintf(stg, sizeof(stg), "%s/%s", MPKG_STAGE_DIR, ir->name);
    rm_rf_simple(stg);
    if (extract_targz(tgz, stg) != 0) {
        fprintf(stderr, "mpkg: failed to extract %s\n", tgz);
        rm_rf_simple(stg);
        unlink(MPKG_JOURNAL);
        return 1;
    }

    char mpath[280];
    snprintf(mpath, sizeof(mpath), "%s/manifest.conf", stg);
    pkg_rec_t rec;
    if (parse_manifest(mpath, &rec) != 0) {
        fprintf(stderr, "mpkg: invalid manifest.conf in %s\n", ir->tarball);
        rm_rf_simple(stg);
        unlink(MPKG_JOURNAL);
        return 1;
    }
    rec.auto_installed = is_auto;

    /* Verify every staged file matches manifest SHA-256 before committing */
    for (int k = 0; k < rec.num_files; k++) {
        char sp[384], fsha[65];
        snprintf(sp, sizeof(sp), "%s/root%s", stg, rec.files[k].path);
        if (sha256_file_hex(sp, fsha) != 0 || strcmp(fsha, rec.files[k].sha256) != 0) {
            fprintf(stderr, "mpkg: file checksum mismatch for %s\n", rec.files[k].path);
            rm_rf_simple(stg);
            unlink(MPKG_JOURNAL);
            return 1;
        }
    }
    journal_write("STAGED");
    if (fault_inject && strcmp(fault_inject, "after_stage") == 0) {
        fprintf(stderr, "mpkg: [FAULT_INJECT] simulating crash at after_stage\n");
        _exit(99);
    }

    history_record("install", rec.name, rec.version);

    /* Commit staged files atomically */
    for (int k = 0; k < rec.num_files; k++) {
        char sp[384];
        snprintf(sp, sizeof(sp), "%s/root%s", stg, rec.files[k].path);
        snprintf(jline, sizeof(jline), "INSTALL_FILE %s", rec.files[k].path);
        journal_write(jline);
        if (copy_file_atomic(sp, rec.files[k].path, rec.files[k].mode) != 0) {
            fprintf(stderr, "mpkg: failed to install %s\n", rec.files[k].path);
            return 1;
        }
        if (fault_inject && strcmp(fault_inject, "mid_commit") == 0 && k == 0) {
            fprintf(stderr, "mpkg: [FAULT_INJECT] simulating crash at mid_commit\n");
            _exit(99);
        }
    }

    int existing = db_find(rec.name);
    if (existing >= 0) {
        s_db[existing] = rec;
    } else if (s_db_count < MAX_PKGS) {
        s_db[s_db_count++] = rec;
    }
    if (db_save_atomic() != 0) {
        fprintf(stderr, "mpkg: failed to save db\n");
        return 1;
    }

    if (fault_inject && strcmp(fault_inject, "pre_done") == 0) {
        fprintf(stderr, "mpkg: [FAULT_INJECT] simulating crash at pre_done\n");
        _exit(99);
    }

    journal_write("DONE");
    rm_rf_simple(stg);
    unlink(MPKG_JOURNAL);
    printf("MPKG_INSTALL_OK %s %s (%d files)\n", rec.name, rec.version, rec.num_files);
    return 0;
}

static int cmd_remove(const char* name) {
    db_load();
    int idx = db_find(name);
    if (idx < 0) {
        fprintf(stderr, "mpkg: package '%s' is not installed\n", name);
        return 1;
    }
    /* Check reverse dependencies */
    for (int i = 0; i < s_db_count; i++) {
        if (i == idx) continue;
        for (int d = 0; d < s_db[i].num_deps; d++) {
            if (strcmp(s_db[i].deps[d], name) == 0) {
                fprintf(stderr, "mpkg: cannot remove '%s': required by '%s'\n", name, s_db[i].name);
                return 1;
            }
        }
    }
    history_record("remove", s_db[idx].name, s_db[idx].version);
    for (int k = 0; k < s_db[idx].num_files; k++) {
        unlink(s_db[idx].files[k].path);
    }
    for (int i = idx; i + 1 < s_db_count; i++) s_db[i] = s_db[i + 1];
    s_db_count--;
    db_save_atomic();
    printf("MPKG_REMOVE_OK %s\n", name);
    return 0;
}

static int cmd_autoremove(void) {
    db_load();
    int removed = 0;
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < s_db_count; i++) {
            if (!s_db[i].auto_installed) continue;
            int needed = 0;
            for (int j = 0; j < s_db_count && !needed; j++) {
                if (i == j) continue;
                for (int d = 0; d < s_db[j].num_deps; d++) {
                    if (strcmp(s_db[j].deps[d], s_db[i].name) == 0) { needed = 1; break; }
                }
            }
            if (!needed) {
                char nm[64];
                snprintf(nm, sizeof(nm), "%s", s_db[i].name);
                if (cmd_remove(nm) == 0) { removed++; changed = 1; break; }
            }
        }
    }
    printf("MPKG_AUTOREMOVE_OK removed=%d\n", removed);
    return 0;
}

static int cmd_doctor(void) {
    int recovered = recover_journal();
    db_load();
    int checked = 0, errors = 0;
    for (int i = 0; i < s_db_count; i++) {
        for (int k = 0; k < s_db[i].num_files; k++) {
            char sha[65];
            checked++;
            if (sha256_file_hex(s_db[i].files[k].path, sha) != 0 ||
                strcmp(sha, s_db[i].files[k].sha256) != 0) {
                fprintf(stderr, "mpkg doctor: CORRUPT/MISSING %s (%s)\n",
                        s_db[i].files[k].path, s_db[i].name);
                errors++;
            }
        }
    }
    printf("MPKG_DOCTOR_OK pkgs=%d files_checked=%d errors=%d recovered_journal=%d\n",
           s_db_count, checked, errors, recovered);
    return errors == 0 ? 0 : 1;
}

static int cmd_rollback(void) {
    int last_gen = 0;
    FILE* hf = fopen(MPKG_HIST_LOG, "r");
    if (!hf) { fprintf(stderr, "mpkg: no history available\n"); return 1; }
    char line[256];
    while (fgets(line, sizeof(line), hf)) {
        int g = atoi(line);
        if (g > last_gen) last_gen = g;
    }
    fclose(hf);
    if (last_gen <= 0) { fprintf(stderr, "mpkg: no snapshot to rollback to\n"); return 1; }
    char snap[256];
    snprintf(snap, sizeof(snap), "%s/gen_%04d.tsv", MPKG_HIST_DIR, last_gen);
    if (copy_file_atomic(snap, MPKG_DB_FILE, 0644) != 0) {
        fprintf(stderr, "mpkg: failed to restore snapshot %s\n", snap);
        return 1;
    }
    printf("MPKG_ROLLBACK_OK gen=%d\n", last_gen);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: mpkg <list|search Q|info PKG|install PKG|upgrade PKG|remove PKG|autoremove|history|rollback|doctor> [--repo DIR] [--pubkey FILE] [--fault-inject STAGE]\n");
        return 1;
    }
    const char* cmd = argv[1];
    const char* repo = MPKG_DEFAULT_REPO;
    const char* pubkey = MPKG_PUBKEY;
    const char* fault = NULL;
    const char* target = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc) repo = argv[++i];
        else if (strcmp(argv[i], "--pubkey") == 0 && i + 1 < argc) pubkey = argv[++i];
        else if (strcmp(argv[i], "--fault-inject") == 0 && i + 1 < argc) fault = argv[++i];
        else if (!target) target = argv[i];
    }

    if (strcmp(cmd, "doctor") == 0) return cmd_doctor();
    if (strcmp(cmd, "list") == 0) {
        db_load();
        printf("%-18s %-12s %-12s %s\n", "NAME", "VERSION", "LICENSE", "AUTO");
        for (int i = 0; i < s_db_count; i++) {
            printf("%-18s %-12s %-12s %s\n", s_db[i].name, s_db[i].version,
                   s_db[i].license, s_db[i].auto_installed ? "yes" : "no");
        }
        return 0;
    }
    if (strcmp(cmd, "history") == 0) {
        FILE* hf = fopen(MPKG_HIST_LOG, "r");
        if (!hf) { printf("(no history)\n"); return 0; }
        char line[256];
        while (fgets(line, sizeof(line), hf)) fputs(line, stdout);
        fclose(hf);
        return 0;
    }
    if (strcmp(cmd, "rollback") == 0) return cmd_rollback();
    if (strcmp(cmd, "remove") == 0 && target) { recover_journal(); return cmd_remove(target); }
    if (strcmp(cmd, "autoremove") == 0) { recover_journal(); return cmd_autoremove(); }
    if (strcmp(cmd, "search") == 0) {
        if (load_signed_index(repo, pubkey) != 0) return 1;
        for (int i = 0; i < s_index_count; i++) {
            if (!target || strstr(s_index[i].name, target)) {
                printf("%-18s %-12s %-12s %s\n", s_index[i].name, s_index[i].version,
                       s_index[i].license, s_index[i].tarball);
            }
        }
        return 0;
    }
    if (strcmp(cmd, "info") == 0 && target) {
        if (load_signed_index(repo, pubkey) != 0) return 1;
        int idx = index_find(target);
        if (idx < 0) { fprintf(stderr, "mpkg: '%s' not found\n", target); return 1; }
        printf("Name: %s\nVersion: %s\nLicense: %s\nTarball: %s\nSHA256: %s\n",
               s_index[idx].name, s_index[idx].version, s_index[idx].license,
               s_index[idx].tarball, s_index[idx].sha256);
        return 0;
    }
    if ((strcmp(cmd, "install") == 0 || strcmp(cmd, "upgrade") == 0) && target) {
        recover_journal();
        db_load();
        if (load_signed_index(repo, pubkey) != 0) return 1;
        return install_one(target, repo, pubkey, 0, fault);
    }

    fprintf(stderr, "mpkg: unknown or incomplete command '%s'\n", cmd);
    return 1;
}
