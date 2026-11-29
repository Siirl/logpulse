#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "worker.h"
#include "parser.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RING_CAPACITY       1024
#define PUBLISH_INTERVAL_MS 500
#define READ_BUF_SIZE       65536

typedef struct {
    char *line;
    int is_poison;
} ring_item_t;

typedef struct {
    ring_item_t items[RING_CAPACITY];
    size_t head;
    size_t tail;
    size_t count;
    pthread_mutex_t mtx;
    pthread_cond_t not_full;
    pthread_cond_t not_empty;
} ring_buffer_t;

typedef struct {
    int worker_idx;
    const char *filepath;
    lp_mode_t mode;
    int use_read_io;
    int num_threads;
    int started_parsers;

    shm_layout_t *shm;
    int status_pipe_wr;
    int ctrl_pipe_rd;

    int reader_wake_pipe[2];
    int done_pipe[2];

    ring_buffer_t ring;
    worker_stats_t stats;

    pthread_mutex_t ctrl_mtx;
    pthread_cond_t ctrl_cond;
    int paused;
    int stop_requested;

    pthread_mutex_t pub_mtx;
    pthread_cond_t pub_cond;
    int pub_stop;

    int open_failed;
    int open_errno;
} worker_ctx_t;

static volatile sig_atomic_t g_worker_sig_pipe_wr = -1;

static void worker_sig_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    if (g_worker_sig_pipe_wr >= 0) {
        char b = 'S';
        ssize_t r = write(g_worker_sig_pipe_wr, &b, 1);
        (void)r;
    }
    errno = saved_errno;
}

static int set_nonblock_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0) {
        fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, p + sent, len - sent);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static uint64_t read_self_vm_rss_kb(void) {
    FILE *fp = fopen("/proc/self/status", "r");
    if (!fp) {
        return 0;
    }
    char buf[256];
    uint64_t rss_kb = 0;
    while (fgets(buf, sizeof(buf), fp) != NULL) {
        if (strncmp(buf, "VmRSS:", 6) == 0) {
            unsigned long long val = 0;
            if (sscanf(buf + 6, "%llu", &val) == 1) {
                rss_kb = (uint64_t)val;
            }
            break;
        }
    }
    fclose(fp);
    return rss_kb;
}

static void send_status_event(worker_ctx_t *ctx, status_evt_t evt, int err_code, const char *detail) {
    status_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.worker_idx = ctx->worker_idx;
    msg.pid = getpid();
    msg.event = evt;
    msg.err_code = err_code;
    if (detail) {
        snprintf(msg.detail, sizeof(msg.detail), "%s", detail);
    }
    (void)write_all(ctx->status_pipe_wr, &msg, sizeof(msg));
}

static int ring_init(ring_buffer_t *rb) {
    memset(rb, 0, sizeof(*rb));
    if (pthread_mutex_init(&rb->mtx, NULL) != 0) {
        return -1;
    }
    if (pthread_cond_init(&rb->not_full, NULL) != 0) {
        pthread_mutex_destroy(&rb->mtx);
        return -1;
    }
    if (pthread_cond_init(&rb->not_empty, NULL) != 0) {
        pthread_cond_destroy(&rb->not_full);
        pthread_mutex_destroy(&rb->mtx);
        return -1;
    }
    return 0;
}

static void ring_destroy(ring_buffer_t *rb) {
    for (size_t i = 0; i < rb->count; ++i) {
        size_t idx = (rb->head + i) % RING_CAPACITY;
        if (!rb->items[idx].is_poison && rb->items[idx].line) {
            free(rb->items[idx].line);
            rb->items[idx].line = NULL;
        }
    }
    pthread_cond_destroy(&rb->not_empty);
    pthread_cond_destroy(&rb->not_full);
    pthread_mutex_destroy(&rb->mtx);
}

static void ring_push(ring_buffer_t *rb, char *line, int is_poison) {
    pthread_mutex_lock(&rb->mtx);
    while (rb->count == RING_CAPACITY) {
        pthread_cond_wait(&rb->not_full, &rb->mtx);
    }
    rb->items[rb->tail].line = line;
    rb->items[rb->tail].is_poison = is_poison;
    rb->tail = (rb->tail + 1) % RING_CAPACITY;
    rb->count++;
    pthread_cond_signal(&rb->not_empty);
    pthread_mutex_unlock(&rb->mtx);
}

static ring_item_t ring_pop(ring_buffer_t *rb) {
    pthread_mutex_lock(&rb->mtx);
    while (rb->count == 0) {
        pthread_cond_wait(&rb->not_empty, &rb->mtx);
    }
    ring_item_t item = rb->items[rb->head];
    rb->items[rb->head].line = NULL;
    rb->items[rb->head].is_poison = 0;
    rb->head = (rb->head + 1) % RING_CAPACITY;
    rb->count--;
    pthread_cond_signal(&rb->not_full);
    pthread_mutex_unlock(&rb->mtx);
    return item;
}

static int worker_check_pause_or_stop(worker_ctx_t *ctx) {
    pthread_mutex_lock(&ctx->ctrl_mtx);
    while (ctx->paused && !ctx->stop_requested) {
        pthread_cond_wait(&ctx->ctrl_cond, &ctx->ctrl_mtx);
    }
    int stop = ctx->stop_requested;
    pthread_mutex_unlock(&ctx->ctrl_mtx);
    return stop;
}

static void push_poison_pills(worker_ctx_t *ctx) {
    for (int i = 0; i < ctx->started_parsers; ++i) {
        ring_push(&ctx->ring, NULL, 1);
    }
}

static void push_line_slice(worker_ctx_t *ctx, const char *data, size_t len) {
    if (len > 0 && data[len - 1] == '\r') {
        len--;
    }
    char *copy = malloc(len + 1);
    if (!copy) {
        return;
    }
    if (len > 0) {
        memcpy(copy, data, len);
    }
    copy[len] = '\0';
    ring_push(&ctx->ring, copy, 0);
}

/* Batch mode using mmap() + madvise(MADV_SEQUENTIAL) + munmap() */
static void reader_run_batch_mmap(worker_ctx_t *ctx) {
    int fd = open(ctx->filepath, O_RDONLY);
    if (fd < 0) {
        ctx->open_errno = errno;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ctx->open_errno, strerror(ctx->open_errno));
        return;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        ctx->open_errno = errno;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ctx->open_errno, strerror(ctx->open_errno));
        close(fd);
        return;
    }

    if (st.st_size == 0) {
        close(fd);
        return;
    }

    size_t file_size = (size_t)st.st_size;
    char *mapped = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
        ctx->open_errno = errno;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ctx->open_errno, strerror(ctx->open_errno));
        close(fd);
        return;
    }

    (void)madvise(mapped, file_size, MADV_SEQUENTIAL);

    size_t pos = 0;
    size_t lines_since_check = 0;
    while (pos < file_size) {
        if ((lines_since_check++ & 63) == 0 && worker_check_pause_or_stop(ctx)) {
            break;
        }

        const char *start = mapped + pos;
        size_t rem = file_size - pos;
        const char *nl = memchr(start, '\n', rem);
        if (nl) {
            size_t len = (size_t)(nl - start);
            push_line_slice(ctx, start, len);
            pos += len + 1;
        } else {
            push_line_slice(ctx, start, rem);
            pos = file_size;
        }
    }

    munmap(mapped, file_size);
    close(fd);
}

/* Line accumulator helper used by buffered read() and live mode */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} line_acc_t;

static int line_acc_append(line_acc_t *acc, const char *data, size_t n) {
    if (acc->len + n > acc->cap) {
        size_t new_cap = acc->cap ? acc->cap : 4096;
        while (new_cap < acc->len + n) {
            new_cap *= 2;
        }
        char *nb = realloc(acc->buf, new_cap);
        if (!nb) {
            return -1;
        }
        acc->buf = nb;
        acc->cap = new_cap;
    }
    memcpy(acc->buf + acc->len, data, n);
    acc->len += n;
    return 0;
}

static int drain_fd_lines(worker_ctx_t *ctx, int fd, char *rbuf, size_t rbuf_sz, line_acc_t *acc, int *io_err) {
    int read_any = 0;
    *io_err = 0;
    for (;;) {
        if (worker_check_pause_or_stop(ctx)) {
            return read_any;
        }
        ssize_t n = read(fd, rbuf, rbuf_sz);
        if (n > 0) {
            read_any = 1;
            const char *p = rbuf;
            size_t rem = (size_t)n;
            while (rem > 0) {
                const char *nl = memchr(p, '\n', rem);
                if (nl) {
                    size_t chunk = (size_t)(nl - p);
                    if (acc->len == 0) {
                        push_line_slice(ctx, p, chunk);
                    } else {
                        if (line_acc_append(acc, p, chunk) == 0) {
                            push_line_slice(ctx, acc->buf, acc->len);
                        }
                        acc->len = 0;
                    }
                    rem -= chunk + 1;
                    p = nl + 1;
                } else {
                    (void)line_acc_append(acc, p, rem);
                    rem = 0;
                }
            }
        } else if (n == 0) {
            break;
        } else {
            if (errno == EINTR) {
                continue;
            }
            *io_err = errno;
            break;
        }
    }
    return read_any;
}

/* Batch mode using buffered read() for experimental comparison against mmap() */
static void reader_run_batch_read(worker_ctx_t *ctx) {
    int fd = open(ctx->filepath, O_RDONLY);
    if (fd < 0) {
        ctx->open_errno = errno;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ctx->open_errno, strerror(ctx->open_errno));
        return;
    }

    char *rbuf = malloc(READ_BUF_SIZE);
    if (!rbuf) {
        ctx->open_errno = ENOMEM;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ENOMEM, "Sin memoria para bufer de lectura");
        close(fd);
        return;
    }

    line_acc_t acc = {NULL, 0, 0};
    int io_err = 0;
    (void)drain_fd_lines(ctx, fd, rbuf, READ_BUF_SIZE, &acc, &io_err);
    if (io_err != 0) {
        ctx->open_errno = io_err;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, io_err, "Error leyendo archivo");
    } else if (acc.len > 0 && !worker_check_pause_or_stop(ctx)) {
        push_line_slice(ctx, acc.buf, acc.len);
        acc.len = 0;
    }

    free(acc.buf);
    free(rbuf);
    close(fd);
}

static void extract_parent_dir(const char *filepath, char *dir_out, size_t cap) {
    const char *slash = strrchr(filepath, '/');
    if (!slash) {
        snprintf(dir_out, cap, ".");
    } else if (slash == filepath) {
        snprintf(dir_out, cap, "/");
    } else {
        size_t len = (size_t)(slash - filepath);
        if (len >= cap) {
            len = cap - 1;
        }
        memcpy(dir_out, filepath, len);
        dir_out[len] = '\0';
    }
}

/* Live mode using inotify + open + lseek + fstat (inode change & truncation detection) */
static void reader_run_live(worker_ctx_t *ctx) {
    int fd = open(ctx->filepath, O_RDONLY);
    if (fd < 0) {
        ctx->open_errno = errno;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ctx->open_errno, strerror(ctx->open_errno));
        return;
    }

    struct stat fd_st;
    if (fstat(fd, &fd_st) != 0) {
        ctx->open_errno = errno;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ctx->open_errno, strerror(ctx->open_errno));
        close(fd);
        return;
    }

    ino_t cur_ino = fd_st.st_ino;
    dev_t cur_dev = fd_st.st_dev;

    int inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int file_wd = -1;
    int dir_wd = -1;
    char parent_dir[LP_MAX_PATH];
    extract_parent_dir(ctx->filepath, parent_dir, sizeof(parent_dir));

    if (inotify_fd >= 0) {
        file_wd = inotify_add_watch(inotify_fd, ctx->filepath,
                                    IN_MODIFY | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
        dir_wd = inotify_add_watch(inotify_fd, parent_dir,
                                   IN_CREATE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE);
    }

    char *rbuf = malloc(READ_BUF_SIZE);
    if (!rbuf) {
        ctx->open_errno = ENOMEM;
        ctx->open_failed = 1;
        send_status_event(ctx, EVT_ERROR, ENOMEM, "Sin memoria para bufer de lectura");
        if (inotify_fd >= 0) close(inotify_fd);
        close(fd);
        return;
    }

    line_acc_t acc = {NULL, 0, 0};

    for (;;) {
        if (worker_check_pause_or_stop(ctx)) {
            break;
        }

        int io_err = 0;
        (void)drain_fd_lines(ctx, fd, rbuf, READ_BUF_SIZE, &acc, &io_err);
        if (io_err != 0) {
            ctx->open_errno = io_err;
            ctx->open_failed = 1;
            send_status_event(ctx, EVT_ERROR, io_err, "Error leyendo archivo");
            break;
        }

        if (worker_check_pause_or_stop(ctx)) {
            break;
        }

        /* 1. Check truncation on the currently open file descriptor */
        off_t cur_pos = lseek(fd, 0, SEEK_CUR);
        if (fstat(fd, &fd_st) == 0 && cur_pos >= 0 && fd_st.st_size < cur_pos) {
            if (lseek(fd, 0, SEEK_SET) != (off_t)-1) {
                acc.len = 0;
                continue;
            }
        }

        /* 2. Check log rotation (inode or device change at filepath) */
        struct stat path_st;
        if (stat(ctx->filepath, &path_st) == 0 &&
            (path_st.st_ino != cur_ino || path_st.st_dev != cur_dev)) {
            /* Drain any final bytes written to the rotated file before switching */
            (void)drain_fd_lines(ctx, fd, rbuf, READ_BUF_SIZE, &acc, &io_err);
            if (acc.len > 0) {
                push_line_slice(ctx, acc.buf, acc.len);
                acc.len = 0;
            }

            int new_fd = open(ctx->filepath, O_RDONLY);
            if (new_fd >= 0) {
                struct stat new_st;
                if (fstat(new_fd, &new_st) == 0) {
                    close(fd);
                    fd = new_fd;
                    cur_ino = new_st.st_ino;
                    cur_dev = new_st.st_dev;
                    acc.len = 0;

                    if (inotify_fd >= 0) {
                        if (file_wd >= 0) {
                            inotify_rm_watch(inotify_fd, file_wd);
                        }
                        file_wd = inotify_add_watch(inotify_fd, ctx->filepath,
                                                    IN_MODIFY | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
                    }
                    continue;
                }
                close(new_fd);
            }
        }

        /* 3. Block cleanly on poll() waiting for inotify events or coordinator wake */
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        pfds[nfds].fd = ctx->reader_wake_pipe[0];
        pfds[nfds].events = POLLIN;
        nfds++;

        if (inotify_fd >= 0 && (file_wd >= 0 || dir_wd >= 0)) {
            pfds[nfds].fd = inotify_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }

        int timeout_ms = (nfds == 2) ? -1 : 500;
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (pfds[0].revents & POLLIN) {
            char tmp[64];
            while (read(ctx->reader_wake_pipe[0], tmp, sizeof(tmp)) > 0) {
            }
        }

        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            char evbuf[4096];
            while (read(inotify_fd, evbuf, sizeof(evbuf)) > 0) {
            }
        }
    }

    free(acc.buf);
    free(rbuf);
    if (inotify_fd >= 0) {
        if (file_wd >= 0) inotify_rm_watch(inotify_fd, file_wd);
        if (dir_wd >= 0) inotify_rm_watch(inotify_fd, dir_wd);
        close(inotify_fd);
    }
    close(fd);
}

static void *reader_thread_fn(void *arg) {
    worker_ctx_t *ctx = (worker_ctx_t *)arg;

    if (ctx->mode == LP_MODE_LOTE) {
        if (ctx->use_read_io) {
            reader_run_batch_read(ctx);
        } else {
            reader_run_batch_mmap(ctx);
        }
    } else {
        reader_run_live(ctx);
    }

    push_poison_pills(ctx);

    char d = ctx->open_failed ? 'E' : 'D';
    (void)write_all(ctx->done_pipe[1], &d, 1);
    return NULL;
}

static void *parser_thread_fn(void *arg) {
    worker_ctx_t *ctx = (worker_ctx_t *)arg;
    parsed_log_t rec;

    for (;;) {
        ring_item_t item = ring_pop(&ctx->ring);
        if (item.is_poison) {
            break;
        }
        int valid = (parse_combined_line(item.line, &rec) == 0);
        worker_stats_record(&ctx->stats, &rec, valid);
        free(item.line);
    }

    return NULL;
}

static void publish_snapshot_to_shm(worker_ctx_t *ctx) {
    worker_shm_t local;
    memset(&local, 0, sizeof(local));
    worker_stats_snapshot(&ctx->stats, &local);

    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    (void)getrusage(RUSAGE_SELF, &ru);
    uint64_t rss_kb = read_self_vm_rss_kb();

    worker_shm_t *slot = &ctx->shm->workers[ctx->worker_idx];
    if (lp_sem_wait(&slot->sem) == 0) {
        slot->total_requests = local.total_requests;
        slot->req_per_sec = local.req_per_sec;
        slot->status_2xx = local.status_2xx;
        slot->status_3xx = local.status_3xx;
        slot->status_4xx = local.status_4xx;
        slot->status_5xx = local.status_5xx;
        slot->status_other = local.status_other;
        slot->total_bytes = local.total_bytes;
        slot->malformed_lines = local.malformed_lines;

        slot->vm_rss_kb = rss_kb;
        slot->minflt = ru.ru_minflt;
        slot->majflt = ru.ru_majflt;
        slot->elapsed_sec = local.elapsed_sec;

        slot->top_ip_count = local.top_ip_count;
        memcpy(slot->top_ips, local.top_ips, sizeof(slot->top_ips));

        slot->top_url_count = local.top_url_count;
        memcpy(slot->top_urls, local.top_urls, sizeof(slot->top_urls));

        slot->top_slow_count = local.top_slow_count;
        memcpy(slot->top_slow_urls, local.top_slow_urls, sizeof(slot->top_slow_urls));

        slot->seq++;
        sem_post(&slot->sem);
    }
}

static void *publisher_thread_fn(void *arg) {
    worker_ctx_t *ctx = (worker_ctx_t *)arg;

    pthread_mutex_lock(&ctx->pub_mtx);
    while (!ctx->pub_stop) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_nsec += PUBLISH_INTERVAL_MS * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = pthread_cond_timedwait(&ctx->pub_cond, &ctx->pub_mtx, &ts);
        int stopping = ctx->pub_stop;
        pthread_mutex_unlock(&ctx->pub_mtx);

        if (rc == 0 || rc == ETIMEDOUT) {
            publish_snapshot_to_shm(ctx);
        }

        pthread_mutex_lock(&ctx->pub_mtx);
        if (stopping) {
            break;
        }
    }
    pthread_mutex_unlock(&ctx->pub_mtx);

    /* Final snapshot flush after parsers finish */
    publish_snapshot_to_shm(ctx);
    return NULL;
}

static void set_worker_shm_state(worker_ctx_t *ctx, worker_state_t st) {
    worker_shm_t *slot = &ctx->shm->workers[ctx->worker_idx];
    if (lp_sem_wait(&slot->sem) == 0) {
        slot->state = st;
        sem_post(&slot->sem);
    }
}

int worker_run(int worker_idx,
               const char *filepath,
               lp_mode_t mode,
               int use_read_io,
               int num_threads,
               shm_layout_t *shm,
               int status_pipe_wr,
               int ctrl_pipe_rd) {
    worker_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.worker_idx = worker_idx;
    ctx.filepath = filepath;
    ctx.mode = mode;
    ctx.use_read_io = use_read_io;
    ctx.num_threads = num_threads;
    ctx.shm = shm;
    ctx.status_pipe_wr = status_pipe_wr;
    ctx.ctrl_pipe_rd = ctrl_pipe_rd;
    ctx.reader_wake_pipe[0] = -1;
    ctx.reader_wake_pipe[1] = -1;
    ctx.done_pipe[0] = -1;
    ctx.done_pipe[1] = -1;

    int sig_pipe[2] = {-1, -1};
    if (pipe(sig_pipe) != 0 || pipe(ctx.reader_wake_pipe) != 0 || pipe(ctx.done_pipe) != 0) {
        send_status_event(&ctx, EVT_ERROR, errno, "pipe() fallo en worker");
        if (sig_pipe[0] >= 0) { close(sig_pipe[0]); close(sig_pipe[1]); }
        if (ctx.reader_wake_pipe[0] >= 0) { close(ctx.reader_wake_pipe[0]); close(ctx.reader_wake_pipe[1]); }
        if (ctx.done_pipe[0] >= 0) { close(ctx.done_pipe[0]); close(ctx.done_pipe[1]); }
        return 1;
    }

    set_nonblock_cloexec(sig_pipe[0]);
    set_nonblock_cloexec(sig_pipe[1]);
    set_nonblock_cloexec(ctx.reader_wake_pipe[0]);
    set_nonblock_cloexec(ctx.reader_wake_pipe[1]);
    set_nonblock_cloexec(ctx.done_pipe[0]);
    set_nonblock_cloexec(ctx.done_pipe[1]);
    set_nonblock_cloexec(ctx.ctrl_pipe_rd);

    g_worker_sig_pipe_wr = sig_pipe[1];

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = worker_sig_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sigaction sa_ign;
    memset(&sa_ign, 0, sizeof(sa_ign));
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    sigaction(SIGPIPE, &sa_ign, NULL);
    sigaction(SIGCHLD, &sa_ign, NULL);

    if (ring_init(&ctx.ring) != 0 || worker_stats_init(&ctx.stats) != 0) {
        send_status_event(&ctx, EVT_ERROR, ENOMEM, "Error inicializando estructuras");
        close(sig_pipe[0]); close(sig_pipe[1]);
        close(ctx.reader_wake_pipe[0]); close(ctx.reader_wake_pipe[1]);
        close(ctx.done_pipe[0]); close(ctx.done_pipe[1]);
        return 1;
    }

    pthread_mutex_init(&ctx.ctrl_mtx, NULL);
    pthread_cond_init(&ctx.ctrl_cond, NULL);
    pthread_mutex_init(&ctx.pub_mtx, NULL);

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&ctx.pub_cond, &cattr);
    pthread_condattr_destroy(&cattr);

    set_worker_shm_state(&ctx, WORKER_ACTIVE);
    send_status_event(&ctx, EVT_INICIO, 0, filepath);

    pthread_t *parser_tids = calloc((size_t)num_threads, sizeof(pthread_t));
    if (!parser_tids) {
        send_status_event(&ctx, EVT_ERROR, ENOMEM, "Sin memoria para hilos");
        worker_stats_destroy(&ctx.stats);
        ring_destroy(&ctx.ring);
        return 1;
    }

    pthread_t reader_tid;
    pthread_t pub_tid;
    ctx.started_parsers = 0;

    for (int i = 0; i < num_threads; ++i) {
        if (pthread_create(&parser_tids[i], NULL, parser_thread_fn, &ctx) == 0) {
            ctx.started_parsers++;
        }
    }
    pthread_create(&pub_tid, NULL, publisher_thread_fn, &ctx);
    pthread_create(&reader_tid, NULL, reader_thread_fn, &ctx);

    /* Worker main loop monitors control pipe, signals, and reader completion */
    int reader_done = 0;
    while (!reader_done) {
        struct pollfd pfds[3];
        pfds[0].fd = ctx.ctrl_pipe_rd;
        pfds[0].events = POLLIN;
        pfds[1].fd = sig_pipe[0];
        pfds[1].events = POLLIN;
        pfds[2].fd = ctx.done_pipe[0];
        pfds[2].events = POLLIN;

        int pr = poll(pfds, 3, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (pfds[0].revents & POLLIN) {
            char cmd;
            while (read(ctx.ctrl_pipe_rd, &cmd, 1) > 0) {
                if (cmd == LP_CTRL_PAUSE) {
                    pthread_mutex_lock(&ctx.ctrl_mtx);
                    ctx.paused = 1;
                    pthread_mutex_unlock(&ctx.ctrl_mtx);
                    set_worker_shm_state(&ctx, WORKER_PAUSED);
                    send_status_event(&ctx, EVT_PAUSA, 0, "Pausado");
                } else if (cmd == LP_CTRL_RESUME) {
                    pthread_mutex_lock(&ctx.ctrl_mtx);
                    ctx.paused = 0;
                    pthread_cond_broadcast(&ctx.ctrl_cond);
                    pthread_mutex_unlock(&ctx.ctrl_mtx);
                    set_worker_shm_state(&ctx, WORKER_ACTIVE);
                    send_status_event(&ctx, EVT_REANUDA, 0, "Reanudado");
                } else if (cmd == LP_CTRL_QUIT) {
                    pthread_mutex_lock(&ctx.ctrl_mtx);
                    ctx.stop_requested = 1;
                    ctx.paused = 0;
                    pthread_cond_broadcast(&ctx.ctrl_cond);
                    pthread_mutex_unlock(&ctx.ctrl_mtx);
                    char w = 'Q';
                    (void)write_all(ctx.reader_wake_pipe[1], &w, 1);
                }
            }
        }

        if (pfds[0].revents & (POLLHUP | POLLERR)) {
            pthread_mutex_lock(&ctx.ctrl_mtx);
            ctx.stop_requested = 1;
            ctx.paused = 0;
            pthread_cond_broadcast(&ctx.ctrl_cond);
            pthread_mutex_unlock(&ctx.ctrl_mtx);
            char w = 'Q';
            (void)write_all(ctx.reader_wake_pipe[1], &w, 1);
        }

        if (pfds[1].revents & POLLIN) {
            char buf[32];
            while (read(sig_pipe[0], buf, sizeof(buf)) > 0) {
            }
            pthread_mutex_lock(&ctx.ctrl_mtx);
            ctx.stop_requested = 1;
            ctx.paused = 0;
            pthread_cond_broadcast(&ctx.ctrl_cond);
            pthread_mutex_unlock(&ctx.ctrl_mtx);
            char w = 'Q';
            (void)write_all(ctx.reader_wake_pipe[1], &w, 1);
        }

        if (pfds[2].revents & POLLIN) {
            char buf[16];
            while (read(ctx.done_pipe[0], buf, sizeof(buf)) > 0) {
            }
            reader_done = 1;
        }
    }

    pthread_join(reader_tid, NULL);
    for (int i = 0; i < ctx.started_parsers; ++i) {
        pthread_join(parser_tids[i], NULL);
    }
    free(parser_tids);

    pthread_mutex_lock(&ctx.pub_mtx);
    ctx.pub_stop = 1;
    pthread_cond_signal(&ctx.pub_cond);
    pthread_mutex_unlock(&ctx.pub_mtx);
    pthread_join(pub_tid, NULL);

    if (ctx.open_failed) {
        set_worker_shm_state(&ctx, WORKER_ERROR);
    } else {
        set_worker_shm_state(&ctx, WORKER_FINISHED);
        send_status_event(&ctx, EVT_FIN, 0, "Lectura finalizada");
    }

    pthread_cond_destroy(&ctx.pub_cond);
    pthread_mutex_destroy(&ctx.pub_mtx);
    pthread_cond_destroy(&ctx.ctrl_cond);
    pthread_mutex_destroy(&ctx.ctrl_mtx);

    worker_stats_destroy(&ctx.stats);
    ring_destroy(&ctx.ring);

    g_worker_sig_pipe_wr = -1;
    close(sig_pipe[0]);
    close(sig_pipe[1]);
    close(ctx.reader_wake_pipe[0]);
    close(ctx.reader_wake_pipe[1]);
    close(ctx.done_pipe[0]);
    close(ctx.done_pipe[1]);
    close(ctx.status_pipe_wr);
    close(ctx.ctrl_pipe_rd);

    munmap(shm, sizeof(*shm));
    return ctx.open_failed ? 1 : 0;
}
