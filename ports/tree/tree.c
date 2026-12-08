#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

static void walk(const char* path, int depth) {
    DIR* d = opendir(path);
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        for (int i = 0; i < depth; i++) printf("  ");
        printf("|-- %s\n", de->d_name);
        char sub[512];
        snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
        struct stat st;
        if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode) && depth < 3) {
            walk(sub, depth + 1);
        }
    }
    closedir(d);
}

int main(int argc, char** argv) {
    const char* root = (argc > 1) ? argv[1] : ".";
    printf("%s\n", root);
    walk(root, 0);
    return 0;
}
