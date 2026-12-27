/*
 * A complete MyOS window app. Build it and add it to the disk image from the
 * repository root (the toolchain is described in CONTRIBUTING.md):
 *
 *   tools/myos-gcc -O2 examples/hello-app/hello.c -o hello.elf
 *   tools/add_app.sh hello.elf --name "Hello" --window
 */
#include <stdio.h>
#include <kit.h>

int main(void) {
    kit_t* k = kit_open("Hello", 380, 230, 0);
    if (!k) return 1;
    char name[40] = "";
    int count = 0;
    while (kit_wait(1000)) {
        if (!kit_begin(k)) continue; /* nothing changed */
        char line[80];
        snprintf(line, sizeof(line), "Hello, %s!", name[0] ? name : "world");
        kit_text(k, 24, 22, KIT_TITLE, KIT_TEXT, line);
        kit_input(k, 24, 66, 332, 40, name, sizeof(name), "Your name");
        if (kit_button(k, 24, 124, 130, 38, "Count", KIT_PRIMARY)) count++;
        snprintf(line, sizeof(line), "Clicked %d times", count);
        kit_text(k, 172, 134, KIT_BODY, KIT_MUTED, line);
        kit_end(k);
    }
    return 0;
}
