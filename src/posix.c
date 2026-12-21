#include "liboml.h"
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/types.h>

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

static char *read_line(FILE *stream, char **buf, size_t *cap, int *status) {
    ssize_t length = getline(buf, cap, stream);
    if (length < 0) {
        if (feof(stream))
            *status = 0;
        else
            *status = errno == ENOMEM ? -1 : -2;
        return NULL;
    }

    if (memchr(*buf, 0, (size_t)length)) {
        *status = -3;
        return NULL;
    }

    if (length && (*buf)[length - 1] == '\n')
        (*buf)[length - 1] = 0;

    *status = 1;
    return *buf;
}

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

static const char *read_error(int status) {
    if (status == -3) return "embedded NUL byte";
    if (status == -2) return "failed to read file";
    return "out of memory";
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
                      size_t base, unsigned depth, bool replace) {
    FILE *f = fopen(filename, "r");
    if (!f) return errno == ENOENT ? -1 : 0;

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
            l = read_line(f, &linebuf, &linecap, &read_status);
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
                part = read_line(f, &linebuf, &linecap, &read_status);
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
    for (size_t i = 0; i < append_count; i++) {
        const struct include_file *file = &appends[i];
        int result = parse_file(t, file->path, file->section, depth + 1, file->replace);
        if (result == -1) {
#ifndef OML_QUIET
            fprintf(stderr, "%s: file %s not found!\n", filename, file->path);
#endif
        } else if (!result) {
            line_number = file->line;
            error_message = file->replace ? "failed to override from file"
                                          : "failed to append file";
            goto fail;
        }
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
    fclose(f);
    return ok;
}

table *oml_get(const char *filename) {
    if (!filename) return NULL;
    table *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    if (add_section(t, 0, undefined) && parse_file(t, filename, 0, 0, false) == 1)
        return t;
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
