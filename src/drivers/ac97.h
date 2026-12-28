#ifndef AC97_H
#define AC97_H

#include <stdint.h>

/* Behind /dev/dsp in devfs.c */
int ac97_present(void);
int ac97_write(const uint8_t* data, uint32_t count, int nonblock);
int ac97_ioctl(unsigned long req, void* argp);
short ac97_poll(short events, void** chan_out);

#endif
