#include "pipe.h"
#include "scheduler.h"
#include "kheap.h"
#include "serial.h"
#include "vga.h"
#include "errno.h"
#include "signal.h"
#include "io.h"
#include "stress.h"
#include "agent.h"
#include "flow.h"
#include "pmm.h"

#define PAGES(bytes) (((bytes) + FRAME_SIZE - 1) / FRAME_SIZE)

static int active_pipe_count = 0;

/* Between a ring and flat memory, in at most two pieces. The caller has checked that there is as much. */
void ring_get(void* dst, const uint8_t* ring, uint32_t size, uint32_t* tail, uint32_t n) {
    uint32_t part = size - *tail < n ? size - *tail : n;
    memcpy(dst, ring + *tail, part);
    memcpy((uint8_t*)dst + part, ring, n - part);
    *tail = (*tail + n) % size;
}

void ring_put(uint8_t* ring, uint32_t size, uint32_t* head, const void* src, uint32_t n) {
    uint32_t part = size - *head < n ? size - *head : n;
    memcpy(ring + *head, src, part);
    memcpy(ring, (const uint8_t*)src + part, n - part);
    *head = (*head + n) % size;
}

void pipe_init(void) {
    active_pipe_count = 0;
}

int pipe_get_active_count(void) {
    return active_pipe_count;
}

int pipe_create(int agent_id, pipe_t** out_pipe) {
    if (!out_pipe) return -EINVAL;

    pipe_t* p = (pipe_t*) kmalloc(sizeof(pipe_t));
    if (!p) return -ENOMEM;

#ifdef MYOS_MUTATE_MEM_PIPE
    agent_id = 0;
#endif
    /* A large buffer if there is room for it, else a small one */
    p->capacity = PIPE_CAPACITY_LARGE;
    p->buffer = 0;
    if (p->capacity > PIPE_CAPACITY && agent_try_charge_mem(agent_id, PAGES(p->capacity), 0)) {
        p->buffer = (uint8_t*) kmalloc(p->capacity);
        if (!p->buffer) agent_uncharge_mem(agent_id, PAGES(p->capacity));
    }
    if (!p->buffer) {
        p->capacity = PIPE_CAPACITY;
        if (!agent_try_charge_mem(agent_id, PAGES(p->capacity), "memory: pipe buffer")) {
            kfree(p);
            return -ENOMEM;
        }
        p->buffer = (uint8_t*) kmalloc(p->capacity);
    }
    if (!p->buffer) {
        agent_uncharge_mem(agent_id, PAGES(p->capacity));
        kfree(p);
        return -ENOMEM;
    }
    p->buffer_agent_id = agent_id;

    p->head = 0;
    p->tail = 0;
    p->count = 0;
    p->flow_labels = 0;
    p->reader_count = 1;
    p->writer_count = 1;
    p->read_wait = 0;
    p->write_wait = 0;

    active_pipe_count++;
    *out_pipe = p;
    return 0;
}

int pipe_read(pipe_t* p, void* buf, uint32_t count, int nonblock) {
    if (!p) return -EBADF;
    if (count == 0) return 0;

    uint32_t read_bytes = 0;

    for (;;) {
        MIGHT_SLEEP("pipe_read");
        STRESS_PREEMPT("pipe_read_before_sleep", 6);
        uint64_t f = irq_save();
        if (p->count > 0) {
#ifndef MYOS_MUTATE_FLOW_PIPE_READ
            flow_taint_process(scheduler_current(), p->flow_labels);
#endif
            read_bytes = count < p->count ? count : p->count;
            ring_get(buf, p->buffer, p->capacity, &p->tail, read_bytes);
            p->count -= read_bytes;
            irq_restore(f);
            break;
        }
        if (p->writer_count == 0) {
            irq_restore(f);
            return 0; /* EOF */
        }
        if (nonblock) {
            irq_restore(f);
            return -EAGAIN;
        }
        if (signal_has_deliverable(scheduler_current())) {
            irq_restore(f);
            return -EINTR;
        }
        STRESS_CHECK_SLEEP_COND(p->count > 0 || p->writer_count == 0, "pipe_read");
        scheduler_sleep_channel_irq(&p->read_wait, f);
        if (signal_has_deliverable(scheduler_current())) {
            return -EINTR;
        }
    }

    /* Buffer now has space: wake any blocked writers */
    scheduler_wake_channel(&p->write_wait);

    return (int) read_bytes;
}

int pipe_write(pipe_t* p, const void* buf, uint32_t count, int nonblock) {
    if (!p) return -EBADF;
    if (count == 0) return 0;

    const uint8_t* src = (const uint8_t*) buf;
    uint32_t written = 0;

    while (written < count) {
        MIGHT_SLEEP("pipe_write");
        STRESS_PREEMPT("pipe_write_before_sleep", 6);
        uint64_t f = irq_save();
        if (p->reader_count == 0) {
            irq_restore(f);
            sig_send(scheduler_current(), SIGPIPE);
            if (written > 0) return (int) written;
            return -EPIPE;
        }
        if (p->count == p->capacity) {
            if (nonblock) {
                irq_restore(f);
                return (written > 0) ? (int) written : -EAGAIN;
            }
            if (signal_has_deliverable(scheduler_current())) {
                irq_restore(f);
                return (written > 0) ? (int) written : -EINTR;
            }
            STRESS_CHECK_SLEEP_COND(p->count < p->capacity || p->reader_count == 0, "pipe_write");
            scheduler_sleep_channel_irq(&p->write_wait, f);
            continue;
        }
#ifndef MYOS_MUTATE_FLOW_PIPE_WRITE
        p->flow_labels |= flow_process_labels(scheduler_current());
#endif
        uint32_t n = p->capacity - p->count;
        if (n > count - written) n = count - written;
        ring_put(p->buffer, p->capacity, &p->head, src + written, n);
        p->count += n;
        written += n;
#ifdef MYOS_CANARY_PIPE_DROP
        /* Deliberate canary bug: silently drop final byte on multi-byte writes */
        if (count > 1 && written == count) {
            p->head = (p->head + p->capacity - 1) % p->capacity;
            p->count--;
        }
#endif
        irq_restore(f);

        scheduler_wake_channel(&p->read_wait);
    }

    return (int) written;
}

void pipe_close_end(pipe_t* p, int flags) {
    if (!p) return;

    uint64_t f = irq_save();
    void* wake_chan = NULL;
    int free_now = 0;

    if ((flags & 3) == O_WRONLY) {
        p->writer_count--;
        if (p->writer_count < 0) {
            serial_printf("[pipe] ASSERTION FAILED: pipe %p writer_count negative: %d\n", p, p->writer_count);
        }
        /* Wake any blocked readers so they see EOF or remaining data */
        wake_chan = &p->read_wait;
    } else {
        p->reader_count--;
        if (p->reader_count < 0) {
            serial_printf("[pipe] ASSERTION FAILED: pipe %p reader_count negative: %d\n", p, p->reader_count);
        }
        /* Wake any blocked writers so they receive -EPIPE */
        wake_chan = &p->write_wait;
    }

    uint8_t* buf_to_free = NULL;
    if (p->reader_count <= 0 && p->writer_count <= 0) {
        free_now = 1;
        buf_to_free = p->buffer;
        p->buffer = NULL;
        active_pipe_count--;
        if (active_pipe_count < 0) {
            serial_printf("[pipe] ASSERTION FAILED: active_pipe_count negative: %d\n", active_pipe_count);
        }
    }
    irq_restore(f);

    if (wake_chan && !free_now) {
        scheduler_wake_channel(wake_chan);
    }

    if (free_now) {
        if (buf_to_free) kfree(buf_to_free);
        agent_uncharge_mem(p->buffer_agent_id, PAGES(p->capacity));
        kfree(p);
    }
}
