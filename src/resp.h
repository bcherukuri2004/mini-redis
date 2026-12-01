#ifndef RESP_H
#define RESP_H

#include <stddef.h>

#include "buf.h"

#define RESP_MAX_BULK (64u * 1024 * 1024) /* largest single argument */
#define RESP_MAX_ARGS (1024 * 1024)       /* most arguments in one command */
#define RESP_MAX_INLINE (64 * 1024)       /* longest telnet style line */

typedef struct {
    const char *p;
    size_t len;
} arg_t;

/* A parsed command. The pointers in v point into the input buffer, so they
 * are only valid until that buffer is consumed. */
typedef struct {
    arg_t *v;
    size_t n, cap;
} args_t;

typedef enum { RESP_OK, RESP_INCOMPLETE, RESP_ERROR } resp_status;

/* Where an unfinished command got to, so parsing can pick up there when
 * more bytes arrive instead of starting again from the first byte. Positions
 * are byte offsets from the start of the command, not pointers, because the
 * input buffer may move in memory while it grows. Start it zeroed. */
typedef struct {
    size_t off, len;
} resp_span_t;

typedef struct {
    long long want;    /* arguments the command has; 0 when not inside one */
    size_t pos;        /* where the next argument starts */
    resp_span_t *span; /* the arguments read so far */
    size_t n, cap;
    size_t scanned;    /* inline commands: bytes already searched for '\n' */
} resp_state_t;

/* Try to read one command from the front of buf. On RESP_OK, *consumed is
 * how many bytes it used (n may be 0 for an empty line). On RESP_INCOMPLETE
 * nothing is consumed and the caller should wait for more bytes. On
 * RESP_ERROR *err explains what was wrong and the connection should close.
 *
 * After RESP_INCOMPLETE, call again with the same command at the front of
 * buf (more bytes may follow it) and the same state; the work already done
 * is not repeated. */
resp_status resp_parse_state(const char *buf, size_t len, args_t *out, resp_state_t *st, size_t *consumed,
                             const char **err);

/* The same, starting fresh every time. Fine for whole commands; slow for a
 * big command that arrives in many pieces. */
resp_status resp_parse(const char *buf, size_t len, args_t *out, size_t *consumed, const char **err);

void resp_state_free(resp_state_t *st);

/* Append a command in RESP array form (used for the append only file). */
void resp_encode(buf_t *b, const arg_t *v, size_t n);

void args_free(args_t *a);

#endif
