#ifndef PIPE_H
#define PIPE_H

#include <stdint.h>

#define PIPE_CAPACITY CONFIG_PIPE_BUFFER
#define PIPE_CAPACITY_LARGE CONFIG_PIPE_BUFFER_LARGE

typedef struct pipe {
    uint8_t* buffer;
    uint32_t capacity;
    int buffer_agent_id;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t flow_labels;
    int reader_count;
    int writer_count;
    int read_wait;   /* address used as wait channel for blocked readers */
    int write_wait;  /* address used as wait channel for blocked writers */
} pipe_t;

void pipe_init(void);
int pipe_create(int agent_id, pipe_t** out_pipe);
int pipe_read(pipe_t* p, void* buf, uint32_t count, int nonblock);
int pipe_write(pipe_t* p, const void* buf, uint32_t count, int nonblock);
void pipe_close_end(pipe_t* p, int flags);
int pipe_get_active_count(void);

/* Copy between a ring and flat memory, for Unix sockets too */
void ring_get(void* dst, const uint8_t* ring, uint32_t size, uint32_t* tail, uint32_t n);
void ring_put(uint8_t* ring, uint32_t size, uint32_t* head, const void* src, uint32_t n);

#endif
