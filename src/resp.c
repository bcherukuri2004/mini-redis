#include "resp.h"

#include <stdlib.h>
#include <string.h>

#include "util.h"

static void args_push(args_t *a, const char *p, size_t len) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->v = xrealloc(a->v, a->cap * sizeof *a->v);
    }
    a->v[a->n].p = p;
    a->v[a->n].len = len;
    a->n++;
}

void args_free(args_t *a) {
    free(a->v);
    a->v = NULL;
    a->n = a->cap = 0;
}

/* Find the end of a "\r\n" terminated line starting at pos. Returns the
 * index of the '\r', or (size_t)-1 if the line is not complete yet. */
static size_t find_crlf(const char *buf, size_t len, size_t pos, size_t maxline) {
    size_t limit = len - pos > maxline ? pos + maxline : len;
    const char *nl = memchr(buf + pos, '\n', limit - pos);
    if (!nl) return (size_t)-1;
    size_t i = (size_t)(nl - buf);
    if (i == pos || buf[i - 1] != '\r') return (size_t)-2; /* bare \n */
    return i - 1;
}

static void span_push(resp_state_t *st, size_t off, size_t len) {
    if (st->n == st->cap) {
        st->cap = st->cap ? st->cap * 2 : 8;
        st->span = xrealloc(st->span, st->cap * sizeof *st->span);
    }
    st->span[st->n].off = off;
    st->span[st->n].len = len;
    st->n++;
}

/* Forget the command in progress, keeping the memory for the next one. */
static void state_reset(resp_state_t *st) {
    st->want = 0;
    st->pos = 0;
    st->n = 0;
    st->scanned = 0;
}

void resp_state_free(resp_state_t *st) {
    free(st->span);
    st->span = NULL;
    st->cap = 0;
    state_reset(st);
}

static resp_status fail(resp_state_t *st, const char **err, const char *why) {
    state_reset(st);
    *err = why;
    return RESP_ERROR;
}

resp_status resp_parse_state(const char *buf, size_t len, args_t *out, resp_state_t *st, size_t *consumed,
                             const char **err) {
    out->n = 0;
    /* The caller must hand back at least what it gave last time. If it did
     * not, the bookmark is meaningless, so start over. */
    if (len == 0 || len < st->pos || len < st->scanned) state_reset(st);
    if (len == 0) return RESP_INCOMPLETE;

    if (buf[0] != '*') {
        /* Inline command, e.g. typed into telnet: words separated by spaces.
         * Only search the bytes that are new since last time. */
        size_t limit = len > RESP_MAX_INLINE ? RESP_MAX_INLINE : len;
        size_t from = st->scanned < limit ? st->scanned : limit;
        const char *nl = memchr(buf + from, '\n', limit - from);
        if (!nl) {
            if (len >= RESP_MAX_INLINE) return fail(st, err, "too big inline request");
            st->scanned = limit;
            return RESP_INCOMPLETE;
        }
        size_t end = (size_t)(nl - buf);
        size_t line_end = (end > 0 && buf[end - 1] == '\r') ? end - 1 : end;
        size_t i = 0;
        while (i < line_end) {
            while (i < line_end && (buf[i] == ' ' || buf[i] == '\t')) i++;
            size_t start = i;
            while (i < line_end && buf[i] != ' ' && buf[i] != '\t') i++;
            if (i > start) args_push(out, buf + start, i - start);
        }
        *consumed = end + 1;
        state_reset(st);
        return RESP_OK;
    }

    size_t pos, e;
    /* A command parsed in one call (the usual case) puts its arguments
     * straight into out, as pointers. Only when it turns out to be
     * incomplete are they saved in the bookmark as positions, once. */
    int fresh = st->want == 0;
    long long want;
    if (fresh) {
        /* A new command: read the "*<count>" header, at most 32 bytes. */
        pos = 1;
        e = find_crlf(buf, len, pos, 32);
        if (e == (size_t)-1) {
            if (len > 32) return fail(st, err, "invalid multibulk length");
            return RESP_INCOMPLETE;
        }
        if (e == (size_t)-2) return fail(st, err, "invalid multibulk length");
        long long count;
        if (!str2ll(buf + pos, e - pos, &count) || count > RESP_MAX_ARGS)
            return fail(st, err, "invalid multibulk length");
        pos = e + 2;
        if (count <= 0) {
            *consumed = pos;
            return RESP_OK;
        }
        want = count;
    } else {
        want = st->want;
        pos = st->pos; /* pick up where the last call stopped */
    }

    for (;;) {
        long long have = fresh ? (long long)out->n : (long long)st->n;
        if (have == want) break;
        if (pos >= len) goto incomplete;
        if (buf[pos] != '$') return fail(st, err, "expected '$' for bulk string");
        e = find_crlf(buf, len, pos + 1, 32);
        if (e == (size_t)-1) {
            if (len - pos > 32) return fail(st, err, "invalid bulk length");
            goto incomplete;
        }
        if (e == (size_t)-2) return fail(st, err, "invalid bulk length");
        long long blen;
        if (!str2ll(buf + pos + 1, e - (pos + 1), &blen) || blen < 0 || blen > RESP_MAX_BULK)
            return fail(st, err, "invalid bulk length");
        size_t data = e + 2;
        if (len - data < (size_t)blen + 2) goto incomplete;
        if (buf[data + blen] != '\r' || buf[data + blen + 1] != '\n')
            return fail(st, err, "bulk string not terminated by CRLF");
        if (fresh)
            args_push(out, buf + data, (size_t)blen);
        else
            span_push(st, data, (size_t)blen);
        pos = data + (size_t)blen + 2;
    }

    if (!fresh) {
        /* Finished over several calls: turn the saved positions into
         * pointers into this buffer. */
        for (size_t i = 0; i < st->n; i++) args_push(out, buf + st->span[i].off, st->span[i].len);
    }
    *consumed = pos;
    state_reset(st);
    return RESP_OK;

incomplete:
    if (fresh) {
        /* Save what this call found, as positions, for the next call. */
        st->want = want;
        st->n = 0;
        for (size_t i = 0; i < out->n; i++) span_push(st, (size_t)(out->v[i].p - buf), out->v[i].len);
        out->n = 0;
    }
    st->pos = pos;
    return RESP_INCOMPLETE;
}

resp_status resp_parse(const char *buf, size_t len, args_t *out, size_t *consumed, const char **err) {
    resp_state_t st = {0};
    resp_status r = resp_parse_state(buf, len, out, &st, consumed, err);
    resp_state_free(&st);
    return r;
}

void resp_encode(buf_t *b, const arg_t *v, size_t n) {
    buf_appendf(b, "*%zu\r\n", n);
    for (size_t i = 0; i < n; i++) {
        buf_appendf(b, "$%zu\r\n", v[i].len);
        buf_append(b, v[i].p, v[i].len);
        buf_append(b, "\r\n", 2);
    }
}
