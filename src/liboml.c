#include "liboml.h"
#include <ctype.h>
#if defined(_WIN32)
#include <windows.h>
#include <ioringapi.h>
#elif defined(__APPLE__)
#include <dispatch/dispatch.h>
#elif defined(__linux__)
#include <liburing.h>
#include <poll.h>
#include <sys/mman.h>
#endif
#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#ifndef OML_QUIET
#define oml_error(line, message) \
    fprintf(stderr, "%s: %s on line %zu\n", \
            (filename), (message), (size_t)(line))
#else
#define oml_error(line, message) ((void)(message))
#endif
static char *trim(char *s) {
    while (isspace((unsigned char)*s))
        s++;
    for (char *e = s + strlen(s);
         e > s && isspace((unsigned char)e[-1]);)
        *--e = 0;
    return s;
}
static void strip_quotes(char *v) {
    size_t len = strlen(v);
    if (len >= 2 && v[0] == '"' && v[len - 1] == '"') {
        memmove(v, v + 1, len - 2);
        v[len - 2] = '\0';
    }
}
static void *copy_bytes(const void *src, size_t size) {
    void *copy = malloc(size);
    return copy ? memcpy(copy, src, size) : NULL;
}
static char *xstrdup(const char *s) {
    return copy_bytes(s, strlen(s) + 1);
}
static char *next_item(char **cursor) {
    char *item = *cursor, *comma = strchr(item, ',');
    if (comma)
        *comma++ = 0;
    *cursor = comma;
    return trim(item);
}
static void *grow(void *arr, size_t *cap,
                  size_t elem_size, size_t need) {
    if (need <= *cap) return arr;
    if (!elem_size || need > SIZE_MAX / elem_size) return NULL;
    size_t ncap = *cap ? *cap : 4;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    if (ncap > SIZE_MAX / elem_size) return NULL;
    void *p = realloc(arr, ncap * elem_size);
    if (!p) return NULL;
    *cap = ncap;
    return p;
}
#define OML_BATCH 8
#ifdef _WIN32
#define OML_READ_CHUNK (64 * 1024 - 1)
#else
#define OML_READ_CHUNK (64 * 1024)
#endif

struct input_file {
    FILE *stream;
    char *data;
    size_t size, capacity;
    bool done;
#ifdef _WIN32
    HANDLE handle;
#endif
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    size_t offset;
#endif
};

static void release_input(struct input_file *file) {
#ifdef __linux__
    if (file->data) munmap(file->data, file->capacity);
#else
    free(file->data);
#endif
    file->data = NULL;
}

#if defined(_WIN32) || defined(__APPLE__)
static char *reserve_input(struct input_file *file, size_t extra) {
    if (extra >= SIZE_MAX - file->size) return NULL;
    char *data = grow(file->data, &file->capacity, 1, file->size + extra + 1);
    if (data)
        file->data = data;
    return data;
}
#endif

#if defined(_WIN32)
struct read_context {
    HIORING ring;
    HANDLE event;
};

static void close_reader(struct read_context *ctx) {
    if (ctx->ring)
        CloseIoRing(ctx->ring);
    if (ctx->event)
        CloseHandle(ctx->event);
    *ctx = (struct read_context){0};
}

static void init_reader(struct read_context *ctx) {
    IORING_CREATE_FLAGS flags = {0};
    if (FAILED(CreateIoRing(IORING_VERSION_1, flags, OML_BATCH, OML_BATCH,
                            &ctx->ring)))
        return;
    ctx->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ctx->event || !IsIoRingOpSupported(ctx->ring, IORING_OP_READ) ||
        FAILED(SetIoRingCompletionEvent(ctx->ring, ctx->event)))
        close_reader(ctx);
}

static void prefetch(struct read_context *ctx, const char **paths,
                     struct input_file *files, size_t count) {
    if (!ctx->ring) return;

    for (size_t i = 0; i < count; i++) {
        struct input_file *file = &files[i];
        file->handle = CreateFileA(paths[i], GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        file->done = file->handle == INVALID_HANDLE_VALUE ||
                     GetFileType(file->handle) != FILE_TYPE_DISK;
    }

    for (;;) {
        UINT32 pending = 0;
        for (size_t i = 0; i < count; i++) {
            struct input_file *file = &files[i];
            if (file->done) continue;
            char *data = reserve_input(file, OML_READ_CHUNK);
            if (!data) goto fallback;

            IORING_HANDLE_REF handle = IoRingHandleRefFromHandle(file->handle);
            IORING_BUFFER_REF buffer = IoRingBufferRefFromPointer(data + file->size);
            if (FAILED(BuildIoRingReadFile(ctx->ring, handle, buffer,
                                           OML_READ_CHUNK, file->size,
                                           (UINT_PTR)file, (IORING_SQE_FLAGS)0)))
                goto fallback;
            pending++;
        }
        if (!pending) break;
        if (FAILED(SubmitIoRing(ctx->ring, 0, 0, NULL))) goto fallback;

        bool failed = false;
        while (pending) {
            IORING_CQE completion;
            if (PopIoRingCompletion(ctx->ring, &completion) != S_OK) {
                if (WaitForSingleObject(ctx->event, INFINITE) != WAIT_OBJECT_0) {
                    failed = true;
                    Sleep(1);
                }
                continue;
            }
            pending--;
            struct input_file *file = (struct input_file *)completion.UserData;
            if (completion.ResultCode == HRESULT_FROM_WIN32(ERROR_HANDLE_EOF)) {
                file->done = true;
            } else if (FAILED(completion.ResultCode) ||
                       completion.Information > OML_READ_CHUNK) {
                failed = true;
            } else {
                file->size += completion.Information;
                file->done = completion.Information == 0;
            }
        }
        if (failed) goto fallback;
    }
    goto close_handles;

fallback:
    close_reader(ctx);
    for (size_t i = 0; i < count; i++) {
        free(files[i].data);
        files[i].data = NULL;
    }
close_handles:
    for (size_t i = 0; i < count; i++) {
        if (files[i].handle != INVALID_HANDLE_VALUE)
            CloseHandle(files[i].handle);
        if (files[i].size && files[i].data &&
            memchr(files[i].data, 0, files[i].size)) {
            free(files[i].data);
            files[i].data = NULL;
        } else if (files[i].data) {
            char *eof = memchr(files[i].data, '\x1a', files[i].size);
            if (eof)
                files[i].size = (size_t)(eof - files[i].data);
        }
    }
}

#elif defined(__APPLE__)
struct read_context {
    dispatch_queue_t queue;
};

static void init_reader(struct read_context *ctx) {
    ctx->queue = dispatch_queue_create("liboml.read", DISPATCH_QUEUE_CONCURRENT);
}

static void close_reader(struct read_context *ctx) {
    if (ctx->queue)
        dispatch_release(ctx->queue);
}

static void prefetch(struct read_context *ctx, const char **paths,
                     struct input_file *files, size_t count) {
    if (!ctx->queue) return;
    dispatch_group_t group = dispatch_group_create();
    if (!group) return;
    dispatch_io_t channels[OML_BATCH] = {0};

    for (size_t i = 0; i < count; i++) {
        int fd = open(paths[i], O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            continue;
        }

        channels[i] = dispatch_io_create(DISPATCH_IO_STREAM, fd, ctx->queue,
                                         ^(int error) {
            (void)error;
            close(fd);
        });
        if (!channels[i]) {
            close(fd);
            continue;
        }

        struct input_file *file = &files[i];
        dispatch_group_enter(group);
        dispatch_io_read(channels[i], 0, SIZE_MAX, ctx->queue,
                         ^(bool done, dispatch_data_t data, int error) {
            if (error)
                file->done = true;
            if (data && !file->done) {
                const void *bytes;
                size_t length;
                dispatch_data_t mapped = dispatch_data_create_map(data, &bytes, &length);
                file->done = !mapped || (length && !reserve_input(file, length));
                if (!file->done && length) {
                    memcpy(file->data + file->size, bytes, length);
                    file->size += length;
                }
                if (mapped)
                    dispatch_release(mapped);
            }
            if (done)
                dispatch_group_leave(group);
        });
    }

    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    for (size_t i = 0; i < count; i++) {
        if (channels[i]) {
            dispatch_io_close(channels[i], 0);
            dispatch_release(channels[i]);
        }
        if (files[i].data && (files[i].done ||
            memchr(files[i].data, 0, files[i].size))) {
            free(files[i].data);
            files[i].data = NULL;
        }
    }
    dispatch_release(group);
}

#elif defined(__linux__)
struct read_context {
    struct io_uring ring;
    bool ready;
};

static void init_reader(struct read_context *ctx) {
    ctx->ready = io_uring_queue_init(OML_BATCH, &ctx->ring, 0) == 0;
}

static void close_reader(struct read_context *ctx) {
    if (ctx->ready)
        io_uring_queue_exit(&ctx->ring);
    ctx->ready = false;
}

static void prefetch(struct read_context *ctx, const char **paths,
                     struct input_file *files, size_t count) {
    if (!ctx->ready || count > OML_BATCH) return;
    int fds[OML_BATCH];
    struct iovec buffers[OML_BATCH];
    size_t indices[OML_BATCH];
    unsigned pending = 0;
    for (size_t i = 0; i < count; ++i) fds[i] = -1;
    for (size_t i = 0; i < count; ++i) {
        fds[i] = open(paths[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fds[i] < 0) continue;
        struct stat st;
        if (fstat(fds[i], &st) || !S_ISREG(st.st_mode) ||
            st.st_size <= 0 || st.st_size > 16L * 1024 * 1024)
            continue;
        struct input_file *file = &files[i];
        size_t length = (size_t)st.st_size;
        void *data = mmap(NULL, length + 1, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (data == MAP_FAILED) continue;
        file->data = data;
        file->size = length;
        file->capacity = length + 1;
        indices[pending] = i;
        buffers[pending++] = (struct iovec){data, length + 1};
    }

    if (!pending) goto cleanup;
    if (io_uring_register_buffers(&ctx->ring, buffers, pending) < 0)
        goto cleanup;
    for (unsigned j = 0; j < pending; ++j) {
        size_t i = indices[j];
        struct io_uring_sqe *sqe = io_uring_get_sqe(&ctx->ring);
        if (!sqe) goto disable;
        io_uring_prep_read_fixed(sqe, fds[i], files[i].data,
                                 (unsigned)files[i].capacity, 0, j);
        io_uring_sqe_set_data(sqe, &files[i]);
    }

    unsigned submitted = 0;
    while (submitted < pending) {
        int rc = io_uring_submit(&ctx->ring);
        if (rc <= 0) goto disable;
        submitted += (unsigned)rc;
    }
    while (submitted) {
        struct io_uring_cqe *cqe;
        int rc = io_uring_peek_cqe(&ctx->ring, &cqe);
        if (rc == -EAGAIN) {
            struct pollfd fd = { .fd = ctx->ring.ring_fd, .events = POLLIN };
            if (poll(&fd, 1, 5000) <= 0 || !(fd.revents & POLLIN))
                goto disable;
            rc = io_uring_peek_cqe(&ctx->ring, &cqe);
        }
        if (rc < 0) goto disable;
        struct input_file *file = io_uring_cqe_get_data(cqe);
        if (cqe->res == (int)file->size) {
            file->data[file->size] = 0;
            file->done = true;
        }
        io_uring_cqe_seen(&ctx->ring, cqe);
        --submitted;
    }
    if (io_uring_unregister_buffers(&ctx->ring) == 0) goto cleanup;
disable:
    close_reader(ctx);
cleanup:
    for (size_t i = 0; i < count; ++i) {
        if (fds[i] >= 0) close(fds[i]);
        if (!files[i].done) {
            release_input(&files[i]);
            files[i] = (struct input_file){0};
        }
    }
}

#else
struct read_context { bool unused; };
static void init_reader(struct read_context *ctx) { (void)ctx; }
static void close_reader(struct read_context *ctx) { (void)ctx; }
static void prefetch(struct read_context *ctx, const char **paths,
                     struct input_file *files, size_t count) {
    (void)ctx;
    (void)paths;
    (void)files;
    (void)count;
}
#endif

static const char *read_error(int status) {
    if (status == -3) return "embedded NUL byte";
    if (status == -2) return "failed to read file";
    return "out of memory";
}

static char *read_line(FILE *f, struct input_file *input,
                       char **buf, size_t *cap, int *status) {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    if (input->data) {
        *status = 0;
        if (input->offset == input->size) return NULL;
        char *start = input->data + input->offset;
        char *end = input->data + input->size;
        char *newline = memchr(start, '\n', (size_t)(end - start));
        input->offset = newline ? (size_t)(newline - input->data) + 1 : input->size;
        if (newline)
            end = newline;
#ifdef _WIN32
        if (newline && end > start && end[-1] == '\r')
            end--;
#endif
        if (memchr(start, 0, (size_t)(end - start))) {
            *status = -3;
            return NULL;
        }
        *end = 0;
        *status = 1;
        return start;
    }
#else
    (void)input;
#endif
    size_t len = 0;
    *status = -1;
    for (;;) {
        if (len > SIZE_MAX - 2) return NULL;
        char *p = grow(*buf, cap, 1, len + 2);
        if (!p) return NULL;
        *buf = p;
        int ch = fgetc(f);
        if (ch == EOF) {
            if (ferror(f) || !len) {
                *status = ferror(f) ? -2 : 0;
                return NULL;
            }
            break;
        }
        if (ch == 0) {
            *status = -3;
            return NULL;
        }
        if (ch == '\n') break;
        (*buf)[len++] = (char)ch;
    }
    (*buf)[len] = 0;
    *status = 1;
    return *buf;
}
static bool append_raw(char **buf, size_t *cap, size_t *len,
                       const char *text, size_t n, bool newline) {
    if (n >= SIZE_MAX - *len || (newline && *len + n == SIZE_MAX - 1)) return false;
    char *data = grow(*buf, cap, 1, *len + n + newline + 1);
    if (!data) return false;
    *buf = data;
    memcpy(data + *len, text, n);
    *len += n;
    if (newline)
        data[(*len)++] = '\n';
    data[*len] = 0;
    return true;
}
static entry *find_entry(const section *s, const char *key) {
    if (!s || !key || !s->entries) return NULL;
    for (size_t i = 0; i < s->size; i++)
        if (s->entries[i].key && !strcmp(s->entries[i].key, key)) return &s->entries[i];
    return NULL;
}
static void free_entry(entry *e) {
    free(e->key);
    free(e->value);
    if (e->array) {
        for (char **a = e->array; *a; a++)
            free(*a);
        free(e->array);
    }
}
static bool parse_array(entry *e) {
    size_t len = strlen(e->value);
    if (len < 2 || e->value[0] != '[' || e->value[len - 1] != ']') return true;
    e->value[len - 1] = 0;
    char *items = trim(e->value + 1);
    size_t slots = 2;
    for (const char *p = items; *p; p++)
        slots += *p == ',';
    if (slots > SIZE_MAX / sizeof *e->array) return false;
    e->array = calloc(slots, sizeof *e->array);
    if (!e->array) return false;
    size_t i = 0;
    while (items) {
        char *item = items;
        bool quoted = false;
        while (*items && (quoted || *items != ',')) {
            if (*items == '"')
                quoted = !quoted;
            items++;
        }
        if (*items)
            *items++ = 0;
        else
            items = NULL;
        item = trim(item);
        if (!*item && !items) break;
        e->array[i] = xstrdup(item);
        if (!e->array[i]) return false;
        strip_quotes(e->array[i++]);
    }
    free(e->value);
    e->value = NULL;
    return true;
}
static bool add_section(table *t, size_t parent, const char *name) {
    section *sections = grow(t->sections, &t->capacity, sizeof *sections, t->size + 1);
    if (!sections) return false;
    t->sections = sections;
    section *next = &sections[t->size++];
    *next = (section){ .parent = parent };
    if (!name) return true;
    next->name = xstrdup(name);
    return next->name != NULL;
}
static size_t find_section(const table *t, size_t parent, const char *name) {
    for (size_t i = 0; i < t->size; i++) {
        const section *s = &t->sections[i];
        if (i != parent && s->parent == parent && s->name &&
            !strcmp(s->name, name))
            return i;
    }
    return t->size;
}
void oml_free(table *t) {
    if (!t) return;
    for (size_t i = 0; i < t->size; i++) {
        section *s = &t->sections[i];
        for (size_t j = 0; j < s->size; j++)
            free_entry(&s->entries[j]);
        free(s->entries);
        free(s->name);
    }
    free(t->sections);
    free(t);
}
static int parse_file(table *t, const char *filename,
                      size_t base, unsigned depth, bool replace,
                      struct read_context *ctx, struct input_file *input) {
    FILE *f = input->stream;
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    if (!input->data)
#endif
    {
        if (!f)
            f = fopen(filename, "r");
        if (!f) return errno == ENOENT ? -1 : 0;
    }
    struct include_file {
        char *path;
        size_t section, line;
        bool replace;
    } *appends = NULL;
    size_t append_count = 0, append_capacity = 0;
    int ok = 0;
    entry staged = {0};
    char *linebuf = NULL, *pending = NULL;
    size_t linecap = 0, line_number = 0, raw_start = 0;
    const char *error_message = "out of memory";
    int read_status = 0;
    char *l, *s0, *v, *e, *c;
    size_t cur = base;
    int raw;
    for (;;) {
        if (pending) {
            l = pending;
            pending = NULL;
        } else {
            l = read_line(f, input, &linebuf, &linecap, &read_status);
            if (!l) {
                if (read_status == 0) break;
                line_number++;
                error_message = read_error(read_status);
                goto fail;
            }
            line_number++;
        }
        s0 = l;
        while (isspace((unsigned char)*s0))
            s0++;
        bool override = !strncmp(s0, "override:", 9);
        if (override || !strncmp(s0, "append:", 7)) {
            if (depth >= 32) {
                error_message = override ? "override nesting limit exceeded"
                                         : "append nesting limit exceeded";
                goto fail;
            }
            const char *slash = strrchr(filename, '/');
#ifdef _WIN32
            const char *backslash = strrchr(filename, '\\');
            if (backslash && (!slash || backslash > slash))
                slash = backslash;
#endif
            size_t dir_len = slash ? (size_t)(slash - filename) + 1 : 0;
            char *item = s0 + (override ? 9 : 7);
            do {
                char *name = next_item(&item);
                if (!*name) {
                    error_message = override ? "missing filename in override"
                                             : "missing filename in append";
                    goto fail;
                }
                void *p = grow(appends, &append_capacity,
                               sizeof *appends, append_count + 1);
                if (!p) goto fail;
                appends = p;
                bool rooted = name[0] == '/';
#ifdef _WIN32
                rooted = rooted || name[0] == '\\' ||
                         (isalpha((unsigned char)name[0]) && name[1] == ':');
#endif
                size_t prefix = rooted ? 0 : dir_len;
                size_t len = strlen(name) + 1;
                if (prefix > SIZE_MAX - len) goto fail;
                char *path = malloc(prefix + len);
                if (!path) goto fail;
                memcpy(path, filename, prefix);
                memcpy(path + prefix, name, len);
                appends[append_count++] =
                    (struct include_file){ path, cur, line_number, override };
            } while (item);
            continue;
        }
        e = strchr(s0, '=');
        v = e ? e + 1 : NULL;
        while (v && (*v == ' ' || *v == '\t'))
            v++;
        raw = *s0 != '#' && e && e > s0 && v && *v == '`';
        if (raw) {
            raw_start = line_number;
            *e = 0;
            if (!(staged.key = xstrdup(trim(s0)))) goto fail;
            char *part = v + 1;
            size_t rawlen = 0, rawcap = 0;
            while (!(c = strchr(part, '`'))) {
                if (!append_raw(&staged.value, &rawcap, &rawlen, part, strlen(part), true))
                    goto fail;
                part = read_line(f, input, &linebuf, &linecap, &read_status);
                if (!part) {
                    if (read_status == 0) {
                        error_message = "unclosed multiline value";
                        line_number = raw_start;
                    } else {
                        line_number++;
                        error_message = read_error(read_status);
                    }
                    goto fail;
                }
                line_number++;
            }
            if (!append_raw(&staged.value, &rawcap, &rawlen, part, (size_t)(c - part), false))
                goto fail;
            pending = c[1] ? c + 1 : NULL;
        } else {
            l = trim(l);
            size_t len = strlen(l);
            if (!len || *l == '#') continue;
            if (l[len - 1] == '{') {
                l[len - 1] = 0;
                l = trim(l);
                if (!*l) {
                    error_message = "missing section name";
                    goto fail;
                }
                size_t parent = cur;
                size_t j = find_section(t, parent, l);
                if (j < t->size && !replace) {
                    error_message = "duplicate section";
                    goto fail;
                }
                if (j == t->size && !add_section(t, parent, l)) goto fail;
                cur = j;
                continue;
            } else if (!strcmp(l, "}")) {
                if (cur == base) {
                    error_message = "unexpected closing brace";
                    goto fail;
                }
                cur = t->sections[cur].parent;
                continue;
            } else {
                if (!(e = strchr(l, '=')) || e == l) {
                    error_message = "invalid syntax";
                    goto fail;
                }
                *e = 0;
                staged.key = xstrdup(trim(l));
                staged.value = xstrdup(trim(e + 1));
                if (!staged.key || !staged.value) goto fail;
            }
        }
        section *s = &t->sections[cur];
        entry *existing = find_entry(s, staged.key);
        if (existing && !replace) {
            error_message = "duplicate key";
            if (raw)
                line_number = raw_start;
            goto fail;
        }
        if (!existing) {
            entry *p = grow(s->entries, &s->capacity,
                            sizeof *s->entries, s->size + 1);
            if (!p) goto fail;
            s->entries = p;
        }
        if (!raw && !parse_array(&staged)) goto fail;
        if (!raw && staged.value)
            strip_quotes(staged.value);
        if (existing)
            free_entry(existing);
        else
            existing = &s->entries[s->size++];
        *existing = staged;
        staged = (entry){0};
    }
    if (cur != base) {
        error_message = "unclosed section";
        goto fail;
    }
    for (size_t start = 0; start < append_count; start += OML_BATCH) {
        size_t count = append_count - start;
        if (count > OML_BATCH)
            count = OML_BATCH;
        struct input_file files[OML_BATCH] = {0};
        const char *paths[OML_BATCH];
        for (size_t n = 0; n < count; n++)
            paths[n] = appends[start + n].path;
        prefetch(ctx, paths, files, count);
        bool batch_ok = true;
        for (size_t n = 0; n < count; n++) {
            size_t i = start + n;
            int result = parse_file(t, appends[i].path,
                                    appends[i].section, depth + 1,
                                    appends[i].replace, ctx, &files[n]);
            files[n].stream = NULL;
            release_input(&files[n]);
            if (result == -1) {
#ifndef OML_QUIET
                fprintf(stderr, "%s: file %s not found!\n",
                        filename, appends[i].path);
#endif
            } else if (!result) {
                line_number = appends[i].line;
                error_message = appends[i].replace ? "failed to override from file"
                                                   : "failed to append file";
                batch_ok = false;
                break;
            }
        }
        for (size_t n = 0; n < count; n++) {
            if (files[n].stream)
                fclose(files[n].stream);
            release_input(&files[n]);
        }
        if (!batch_ok) goto fail;
    }
    ok = 1;
fail:
    if (!ok)
        oml_error(line_number, error_message);
    free_entry(&staged);
    for (size_t i = 0; i < append_count; i++)
        free(appends[i].path);
    free(appends);
    free(linebuf);
    if (f)
        fclose(f);
    return ok;
}
table *oml_get(const char *filename) {
    if (!filename) return NULL;
    table *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    if (add_section(t, 0, undefined)) {
        struct read_context ctx = {0};
        struct input_file input = {0};
        init_reader(&ctx);
        prefetch(&ctx, &filename, &input, 1);
        int result = parse_file(t, filename, 0, 0, false, &ctx, &input);
        release_input(&input);
        close_reader(&ctx);
        if (result == 1) return t;
    }
    oml_free(t);
    return NULL;
}
const section *oml_section(table *t, const char *name) {
    if (!t || !t->sections || !t->size) return NULL;
    if (!name) return &t->sections[0];
    size_t i = find_section(t, 0, name);
    return i < t->size ? &t->sections[i] : NULL;
}
static size_t section_index(const table *t, const section *s) {
    for (size_t i = 0; i < t->size; ++i)
        if (&t->sections[i] == s) return i;
    return t->size;
}

const section *oml_nested(table *t, const section *parent,
                          const char *name) {
    if (!t || !t->sections || !t->size || !parent || !name) return NULL;
    size_t pidx = section_index(t, parent);
    if (pidx == t->size) return NULL;
    size_t i = find_section(t, pidx, name);
    return i < t->size ? &t->sections[i] : NULL;
}

size_t oml_sections(const table *t, const section *parent,
                    const char **out, size_t capacity) {
    if (!t || !t->sections || !t->size) return 0;
    size_t pidx = parent ? section_index(t, parent) : 0;
    if (pidx == t->size) return 0;

    size_t count = 0;
    for (size_t i = 1; i < t->size; ++i) {
        const section *child = &t->sections[i];
        if (child->parent != pidx) continue;
        if (out) {
            if (count == capacity) break;
            out[count] = child->name;
        }
        ++count;
    }
    return count;
}

size_t oml_keys(const section *s, const char **out, size_t capacity) {
    if (!s || !s->entries) return 0;
    if (!out) return s->size;

    size_t count = s->size < capacity ? s->size : capacity;
    for (size_t i = 0; i < count; ++i)
        out[i] = s->entries[i].key;
    return count;
}

const entry *oml_value(const section *s, const char *key)
{
    return find_entry(s, key);
}
bool oml_int(const section *s, const char *key, int *out)
{
    const entry *e = oml_value(s, key);
    if (!out || !e || !e->value) return false;
    char *end;
    errno = 0;
    long value = strtol(e->value, &end, 10);
    if (end == e->value || *end != '\0' || errno == ERANGE ||
        value < INT_MIN || value > INT_MAX)
        return false;
    *out = (int)value;
    return true;
}
bool oml_double(const section *s, const char *key, double *out)
{
    const entry *e = oml_value(s, key);
    if (!out || !e || !e->value) return false;
    char *end;
    errno = 0;
    double value = strtod(e->value, &end);
    if (end == e->value || *end != '\0' || errno == ERANGE ||
        !isfinite(value))
        return false;
    *out = value;
    return true;
}
bool oml_bool(const section *s, const char *key, bool *out)
{
    const entry *e = oml_value(s, key);
    if (!out || !e || !e->value) return false;
    bool value = !strcmp(e->value, "true");
    if (!value && strcmp(e->value, "false")) return false;
    *out = value;
    return true;
}
