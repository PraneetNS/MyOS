#ifndef PIPE_H
#define PIPE_H

#include <stdint.h>

#define PIPE_CAPACITY CONFIG_PIPE_BUFFER

typedef struct pipe {
    uint8_t* buffer;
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

#endif
