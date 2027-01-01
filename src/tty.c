#include "tty.h"
#include "vfs.h"
#include "vga.h"
#include "console.h"
#include "serial.h"
#include "scheduler.h"
#include "errno.h"
#include "uaccess.h"
#include "signal.h"
#include "io.h"
#include "stress.h"
#include "agent.h"

static tty_t main_tty;
tty_t* global_tty = &main_tty;

void tty_init_struct(tty_t* tty) {
    if (!tty) return;
    for (size_t i = 0; i < sizeof(tty_t); i++) {
        ((uint8_t*)tty)[i] = 0;
    }

    tty->termios.c_iflag = ICRNL | IXON;
    tty->termios.c_oflag = OPOST | ONLCR;
    tty->termios.c_cflag = CS8 | CREAD;
    tty->termios.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK;

    tty->termios.c_cc[VINTR] = 3;     /* Ctrl+C */
    tty->termios.c_cc[VQUIT] = 28;    /* Ctrl+\ */
    tty->termios.c_cc[VERASE] = 0x7F; /* Backspace / DEL */
    tty->termios.c_cc[VKILL] = 21;    /* Ctrl+U */
    tty->termios.c_cc[VEOF] = 4;      /* Ctrl+D */
    tty->termios.c_cc[VTIME] = 0;
    tty->termios.c_cc[VMIN] = 1;
    tty->termios.c_cc[VSUSP] = 26;    /* Ctrl+Z */
    tty->termios.c_cc[VWERASE] = 23;  /* Ctrl+W */

    tty->winsize.ws_row = 25;
    tty->winsize.ws_col = 80;
    tty->winsize.ws_xpixel = 0;
    tty->winsize.ws_ypixel = 0;

    tty->fg_pgid = 0;
    tty->canon_len = 0;
    tty->line_head = 0;
    tty->line_tail = 0;
    tty->line_count = 0;
    tty->raw_head = 0;
    tty->raw_tail = 0;
    tty->raw_count = 0;
    tty->eof_pending = 0;
    tty->read_wait = 0;
}

void tty_init(void) {
    tty_init_struct(&main_tty);
    main_tty.fg_pgid = 1;
}

tty_t* tty_get_global(void) {
    return global_tty;
}

int tty_is_canonical(tty_t* tty) {
    if (!tty) return 1;
    return (tty->termios.c_lflag & ICANON) != 0;
}

static void tty_put_char(tty_t* tty, char c) {
    if (tty && tty->output_char) {
        tty->output_char(tty, c);
        return;
    }
    terminal_putchar(c);
    serial_out(c); /* the caller has interrupts off and ends with serial_out_end() */
}

static void tty_emit_char(tty_t* tty, char c) {
    const uint64_t f = irq_save();
    tty_put_char(tty, c);
    serial_out_end();
    irq_restore(f);
}

static void tty_echo_char(tty_t* tty, char c) {
    if (!(tty->termios.c_lflag & ECHO)) return;
    tty_emit_char(tty, c);
}

static void tty_echo_erase(tty_t* tty) {
    if (!(tty->termios.c_lflag & ECHO)) return;
    if (tty && tty->output_char) {
        tty->output_char(tty, '\b');
        tty->output_char(tty, ' ');
        tty->output_char(tty, '\b');
        return;
    }
    terminal_putchar('\b');
    serial_putc('\b');
    serial_putc(' ');
    serial_putc('\b');
}

void tty_input_char(tty_t* tty, char c) {
    if (!tty) return;
    uint64_t flags = irq_save();

    /* Input mode conversions */
    if ((tty->termios.c_iflag & ICRNL) && c == '\r') {
        c = '\n';
    } else if ((tty->termios.c_iflag & INLCR) && c == '\n') {
        c = '\r';
    }
    if ((tty->termios.c_iflag & IGNCR) && c == '\r') {
        irq_restore(flags);
        return;
    }

    if (tty->termios.c_lflag & ISIG) {
        if (c == tty->termios.c_cc[VINTR]) { /* Ctrl+C */
            if (tty->termios.c_lflag & ECHO) {
                tty_echo_char(tty, '^');
                tty_echo_char(tty, 'C');
                tty_echo_char(tty, '\n');
            }
            tty->canon_len = 0;
            if (tty->fg_pgid > 0) {
                sig_send_pid(-tty->fg_pgid, SIGINT);
            }
            irq_restore(flags);
            return;
        }
        if (c == tty->termios.c_cc[VQUIT]) { /* Ctrl+\ */
            if (tty->termios.c_lflag & ECHO) {
                tty_echo_char(tty, '^');
                tty_echo_char(tty, '\\');
                tty_echo_char(tty, '\n');
            }
            tty->canon_len = 0;
            if (tty->fg_pgid > 0) {
                sig_send_pid(-tty->fg_pgid, SIGQUIT);
            }
            irq_restore(flags);
            return;
        }
        if (c == tty->termios.c_cc[VSUSP]) { /* Ctrl+Z */
            if (tty->termios.c_lflag & ECHO) {
                tty_echo_char(tty, '^');
                tty_echo_char(tty, 'Z');
                tty_echo_char(tty, '\n');
            }
            tty->canon_len = 0;
            if (tty->fg_pgid > 0) {
                sig_send_pid(-tty->fg_pgid, SIGTSTP);
            }
            irq_restore(flags);
            return;
        }
    }

    if (tty->termios.c_lflag & ICANON) {
        /* Canonical mode line editing */
        if (c == '\n') {
            tty_echo_char(tty, '\n');
            if (tty->canon_len < TTY_CANON_BUF_SIZE - 1) {
                tty->canon_buf[tty->canon_len++] = '\n';
            }
            /* Transfer canon_buf to line_queue */
            for (int i = 0; i < tty->canon_len; i++) {
                if (tty->line_count < TTY_QUEUE_SIZE) {
                    tty->line_queue[tty->line_head] = tty->canon_buf[i];
                    tty->line_head = (tty->line_head + 1) % TTY_QUEUE_SIZE;
                    tty->line_count++;
                }
            }
            tty->canon_len = 0;
            scheduler_wake_channel(&tty->read_wait);
        } else if (c == tty->termios.c_cc[VEOF]) { /* Ctrl+D */
            if (tty->canon_len == 0) {
                tty->eof_pending = 1;
                scheduler_wake_channel(&tty->read_wait);
            } else {
                /* Flush current line without trailing newline */
                for (int i = 0; i < tty->canon_len; i++) {
                    if (tty->line_count < TTY_QUEUE_SIZE) {
                        tty->line_queue[tty->line_head] = tty->canon_buf[i];
                        tty->line_head = (tty->line_head + 1) % TTY_QUEUE_SIZE;
                        tty->line_count++;
                    }
                }
                tty->canon_len = 0;
                scheduler_wake_channel(&tty->read_wait);
            }
        } else if (c == tty->termios.c_cc[VERASE] || c == '\b' || c == 0x7F) {
            if (tty->canon_len > 0) {
                tty->canon_len--;
                tty_echo_erase(tty);
            }
        } else if (c == tty->termios.c_cc[VKILL]) { /* Ctrl+U */
            while (tty->canon_len > 0) {
                tty->canon_len--;
                tty_echo_erase(tty);
            }
        } else if (c == tty->termios.c_cc[VWERASE]) { /* Ctrl+W */
            while (tty->canon_len > 0 && tty->canon_buf[tty->canon_len - 1] == ' ') {
                tty->canon_len--;
                tty_echo_erase(tty);
            }
            while (tty->canon_len > 0 && tty->canon_buf[tty->canon_len - 1] != ' ') {
                tty->canon_len--;
                tty_echo_erase(tty);
            }
        } else if ((unsigned char)c >= 32 || c == '\t') {
            if (tty->canon_len < TTY_CANON_BUF_SIZE - 2) {
                tty->canon_buf[tty->canon_len++] = c;
                tty_echo_char(tty, c);
            }
        }
    } else {
        /* Raw / non-canonical mode */
        if (tty->raw_count < TTY_QUEUE_SIZE) {
            tty->raw_queue[tty->raw_head] = c;
            tty->raw_head = (tty->raw_head + 1) % TTY_QUEUE_SIZE;
            tty->raw_count++;
        }
        tty_echo_char(tty, c);
        scheduler_wake_channel(&tty->read_wait);
    }
    irq_restore(flags);
}

void tty_input_string(tty_t* tty, const char* s) {
    if (!tty || !s) return;
    while (*s) {
        tty_input_char(tty, *s++);
    }
}

int tty_read(tty_t* tty, char* buf, uint32_t count, int nonblock) {
    if (!tty || !buf || count == 0) return 0;

    process_t* cur = scheduler_current();
    if (cur && !cur->is_kernel_task && cur->ctty == (void*)tty && tty->fg_pgid > 0 && cur->pgid != tty->fg_pgid) {
        if (cur->sig_actions[SIGTTIN].sa_handler == SIG_IGN ||
            (cur->sig_blocked & sigmask(SIGTTIN))) {
            return -EIO;
        }
        sig_send_pid(-cur->pgid, SIGTTIN);
        return -EINTR;
    }

    if (tty->termios.c_lflag & ICANON) {
        /* Canonical mode: wait atomically until line available or EOF */
        for (;;) {
            MIGHT_SLEEP("tty_read_canon");
            STRESS_PREEMPT("tty_read_before_sleep", 6);
            uint64_t f = irq_save();
            if (tty->line_count > 0 || tty->eof_pending) {
                if (tty->line_count == 0 && tty->eof_pending) {
                    tty->eof_pending = 0;
                    irq_restore(f);
                    return 0;
                }
                uint32_t n = 0;
                while (n < count && tty->line_count > 0) {
                    char ch = tty->line_queue[tty->line_tail];
                    tty->line_tail = (tty->line_tail + 1) % TTY_QUEUE_SIZE;
                    tty->line_count--;
                    buf[n++] = ch;
                    if (ch == '\n') break;
                }
                irq_restore(f);
                return (int) n;
            }
            if (nonblock) {
                irq_restore(f);
                return -EAGAIN;
            }
            if (signal_has_deliverable(scheduler_current())) {
                irq_restore(f);
                return -EINTR;
            }
            STRESS_CHECK_SLEEP_COND(tty->line_count > 0 || tty->eof_pending, "tty_read_canon");
            scheduler_sleep_channel_irq(&tty->read_wait, f);
            if (signal_has_deliverable(scheduler_current())) {
                return -EINTR;
            }
        }
    } else {
        uint8_t vmin = tty->termios.c_cc[VMIN];
        if (vmin > 0) {
            uint32_t needed = (vmin < count) ? vmin : count;
            for (;;) {
                MIGHT_SLEEP("tty_read_raw");
                STRESS_PREEMPT("tty_read_raw_before_sleep", 6);
                uint64_t f = irq_save();
                if (tty->raw_count >= (int) needed) {
                    uint32_t n = 0;
                    while (n < count && tty->raw_count > 0) {
                        char ch = tty->raw_queue[tty->raw_tail];
                        tty->raw_tail = (tty->raw_tail + 1) % TTY_QUEUE_SIZE;
                        tty->raw_count--;
                        buf[n++] = ch;
                    }
                    irq_restore(f);
                    return (int) n;
                }
                if (nonblock) {
                    int rc = tty->raw_count;
                    irq_restore(f);
                    return (rc > 0) ? rc : -EAGAIN;
                }
                if (signal_has_deliverable(scheduler_current())) {
                    irq_restore(f);
                    return -EINTR;
                }
                STRESS_CHECK_SLEEP_COND(tty->raw_count >= (int) needed, "tty_read_raw");
                scheduler_sleep_channel_irq(&tty->read_wait, f);
                if (signal_has_deliverable(scheduler_current())) {
                    return -EINTR;
                }
            }
        } else {
            uint64_t f = irq_save();
            if (tty->raw_count == 0) { irq_restore(f); return 0; }
            uint32_t n = 0;
            while (n < count && tty->raw_count > 0) {
                char ch = tty->raw_queue[tty->raw_tail];
                tty->raw_tail = (tty->raw_tail + 1) % TTY_QUEUE_SIZE;
                tty->raw_count--;
                buf[n++] = ch;
            }
            irq_restore(f);
            return (int) n;
        }
    }
}

int tty_write(tty_t* tty, const char* buf, uint32_t count) {
    serial_log_flush();
    if (!buf || count == 0) return 0;
    uint32_t i = 0;
    while (i < count) {
        /* Copy line-bounded chunk (<=128 chars) with IRQs enabled so demand-paged
         * user buffers remain safe, then emit atomically to console/COM1. */
        char kbuf[128];
        uint32_t chunk = 0;
        while (i < count && chunk < sizeof(kbuf)) {
            char c = buf[i++];
            kbuf[chunk++] = c;
            if (c == '\n') break;
        }
        uint64_t f = (!tty || !tty->output_char) ? irq_save() : 0;
        for (uint32_t j = 0; j < chunk; j++) {
            char c = kbuf[j];
            if (tty && (tty->termios.c_oflag & OPOST)) {
                if (c == '\n' && (tty->termios.c_oflag & ONLCR)) {
                    tty_put_char(tty, '\r');
                    tty_put_char(tty, '\n');
                    continue;
                }
            }
            tty_put_char(tty, c);
        }
        if (!tty || !tty->output_char) {
            serial_out_end();
            irq_restore(f);
        }
    }
    return (int) count;
}

int tty_ioctl(tty_t* tty, unsigned long req, void* argp) {
    if (!tty) return -ENOTTY;
#ifndef MYOS_MUTATE_TTY_IOCTL
    if (tty == global_tty && req != TCGETS && req != TIOCGWINSZ && req != TIOCGPGRP &&
        req != KDGETMODE && req != KDGKBMODE) {
        process_t* cur_a = scheduler_current();
        if (cur_a && cur_a->agent_id > 0) {
            agent_audit_log(cur_a->agent_id, AUDIT_EVENT_DENIED, "tty_ioctl: agent denied console mutation");
            return -EPERM;
        }
    }
#endif

    switch (req) {
        case TCGETS: {
            if (!argp) return -EFAULT;
            if (copy_to_user(argp, &tty->termios, sizeof(struct termios)) != 0)
                return -EFAULT;
            return 0;
        }
        case TCSETS:
        case TCSETSW:
        case TCSETSF: {
            if (!argp) return -EFAULT;
            struct termios new_t;
            if (copy_from_user(&new_t, argp, sizeof(struct termios)) != 0)
                return -EFAULT;
            tty->termios = new_t;
            if (req == TCSETSF) {
                tty->raw_head = tty->raw_tail = tty->raw_count = 0;
                tty->line_head = tty->line_tail = tty->line_count = 0;
                tty->canon_len = 0;
            }
            return 0;
        }
        case TIOCGWINSZ: {
            if (!argp) return -EFAULT;
            if (copy_to_user(argp, &tty->winsize, sizeof(struct winsize)) != 0)
                return -EFAULT;
            return 0;
        }
        case TIOCSWINSZ: {
            if (!argp) return -EFAULT;
            struct winsize new_ws;
            if (copy_from_user(&new_ws, argp, sizeof(struct winsize)) != 0)
                return -EFAULT;
            int changed = (tty->winsize.ws_row != new_ws.ws_row || tty->winsize.ws_col != new_ws.ws_col);
            tty->winsize = new_ws;
            if (changed && tty->fg_pgid > 0) {
                sys_kill(-tty->fg_pgid, SIGWINCH);
            }
            return 0;
        }
        case TIOCGPGRP: {
            if (!argp) return -EFAULT;
            int pgid = tty->fg_pgid;
            if (copy_to_user(argp, &pgid, sizeof(int)) != 0)
                return -EFAULT;
            return 0;
        }
        case TIOCSPGRP: {
            if (!argp) return -EFAULT;
            int pgid;
            if (copy_from_user(&pgid, argp, sizeof(int)) != 0)
                return -EFAULT;
            tty->fg_pgid = pgid;
            return 0;
        }
        case TIOCSCTTY: {
            process_t* me = scheduler_current();
            if (me) {
                me->ctty = tty;
                tty->fg_pgid = me->pgid;
            }
            return 0;
        }
        case TIOCNOTTY: {
            process_t* me = scheduler_current();
            if (me && me->ctty == tty) {
                me->ctty = NULL;
                if (tty->fg_pgid == me->pgid) {
                    tty->fg_pgid = 0;
                }
            }
            return 0;
        }
        case KDSETMODE: {
            int mode = (int)(uintptr_t) argp;
            return console_set_mode(mode);
        }
        case KDGETMODE: {
            if (!argp) return -EFAULT;
            int mode = console_get_mode();
            if (copy_to_user(argp, &mode, sizeof(int)) != 0)
                return -EFAULT;
            return 0;
        }
        case KDSKBMODE: {
            int mode = (int)(uintptr_t) argp;
            return console_set_kbmode(mode);
        }
        case KDGKBMODE: {
            if (!argp) return -EFAULT;
            int mode = console_get_kbmode();
            if (copy_to_user(argp, &mode, sizeof(int)) != 0)
                return -EFAULT;
            return 0;
        }
        default:
            return -EINVAL;
    }
}

short tty_poll(tty_t* tty, short events, void** chan_out) {
    if (!tty) return POLLNVAL;
    short revents = 0;
    if (events & POLLOUT) {
        revents |= POLLOUT;
    }
    if (events & POLLIN) {
        int ready = 0;
        if (tty->termios.c_lflag & ICANON) {
            ready = (tty->line_count > 0 || tty->eof_pending);
        } else {
            ready = (tty->raw_count > 0);
        }
        if (ready) {
            revents |= POLLIN;
        } else if (chan_out && !*chan_out) {
            *chan_out = &tty->read_wait;
        }
    }
    return revents;
}
