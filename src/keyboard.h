#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <stdint.h>

void keyboard_install(void);
void keyboard_handle_char(char c);
int keyboard_read_line(char* out, int maxlen); /* blocks until Enter is pressed */
uint32_t keyboard_get_modifiers(void);
/* A key from any keyboard as a PS/2 set 1 scan code (bit 7: release). Interrupts must be off. */
void keyboard_handle_scancode(int e0, uint8_t sc);

#endif
