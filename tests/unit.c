/* Unit tests for the building blocks: number parsing, glob matching, the
 * buffer, the hash table and the protocol parser. Built with sanitizers. */
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "dict.h"
#include "replproto.h"
#include "resp.h"
#include "util.h"

static int failures, checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

static int ll(const char *s, long long *out) { return str2ll(s, strlen(s), out); }
static int glob(const char *p, const char *s) { return glob_match(p, strlen(p), s, strlen(s)); }

static void test_str2ll(void) {
    long long v;
    CHECK(ll("0", &v) && v == 0);
    CHECK(ll("123", &v) && v == 123);
    CHECK(ll("-456", &v) && v == -456);
    CHECK(ll("9223372036854775807", &v) && v == LLONG_MAX);
    CHECK(ll("-9223372036854775808", &v) && v == LLONG_MIN);
    CHECK(!ll("9223372036854775808", &v));
    CHECK(!ll("-9223372036854775809", &v));
    CHECK(!ll("", &v));
    CHECK(!ll("-", &v));
    CHECK(!ll("-0", &v));
    CHECK(!ll("00", &v));
    CHECK(!ll("01", &v));
    CHECK(!ll("+1", &v));
    CHECK(!ll(" 1", &v));
    CHECK(!ll("1 ", &v));
    CHECK(!ll("1.5", &v));
    CHECK(!ll("abc", &v));
    CHECK(!ll("99999999999999999999999", &v));
}

static void test_glob(void) {
    CHECK(glob("*", ""));
    CHECK(glob("*", "anything"));
    CHECK(glob("a*", "abc"));
    CHECK(glob("*c", "abc"));
    CHECK(glob("a*c", "abc"));
    CHECK(glob("a*c", "ac"));
    CHECK(!glob("a*c", "ab"));
    CHECK(glob("a?c", "abc"));
    CHECK(!glob("a?c", "ac"));
    CHECK(glob("h[ae]llo", "hello"));
    CHECK(glob("h[ae]llo", "hallo"));
    CHECK(!glob("h[ae]llo", "hillo"));
    CHECK(glob("h[^e]llo", "hallo"));
    CHECK(!glob("h[^e]llo", "hello"));
    CHECK(glob("h[a-c]llo", "hbllo"));
    CHECK(!glob("h[a-c]llo", "hdllo"));
    CHECK(glob("a\\*b", "a*b"));
    CHECK(!glob("a\\*b", "axb"));
    CHECK(glob("*a*b*c*", "xxaxxbxxcxx"));
    CHECK(!glob("*a*b*c*", "xxcxxbxxaxx"));
    CHECK(glob("", ""));
    CHECK(!glob("", "x"));
    /* A pattern full of stars must not take exponential time. */
    char s[64];
    memset(s, 'a', sizeof s - 1);
    s[sizeof s - 1] = '\0';
    CHECK(!glob("*a*a*a*a*a*a*a*a*a*a*a*a*b", s));
}

static void test_buf(void) {
    buf_t b;
    buf_init(&b);
    buf_append(&b, "hello", 5);
    buf_appendf(&b, " %d %s", 42, "world");
    CHECK(buf_used(&b) == 14 && memcmp(buf_ptr(&b), "hello 42 world", 14) == 0);
    buf_consume(&b, 6);
    CHECK(buf_used(&b) == 8 && memcmp(buf_ptr(&b), "42 world", 8) == 0);
    /* Long formatted output goes down the slow path. */
    char big[300];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    buf_appendf(&b, "%s", big);
    CHECK(buf_used(&b) == 8 + 299);
    buf_consume(&b, buf_used(&b));
    CHECK(buf_used(&b) == 0);
    /* Many small appends and consumes should keep working after compaction. */
    for (int i = 0; i < 100000; i++) {
        buf_append(&b, "abcdefgh", 8);
        if (i % 3 == 0) buf_consume(&b, 8);
    }
    CHECK(buf_used(&b) == (size_t)(100000 - 33334) * 8);
    buf_shrink_if_idle(&b, 16);
    CHECK(b.data != NULL); /* not idle, so not freed */
    buf_free(&b);
}

static void count_cb(const entry_t *e, void *ud) {
    (void)e;
    (*(size_t *)ud)++;
}

static void test_dict(void) {
    dict_t *d = dict_create();
    char k[32], v[32];
    const int N = 200000;
    for (int i = 0; i < N; i++) {
        int kl = snprintf(k, sizeof k, "key:%d", i);
        int vl = snprintf(v, sizeof v, "val:%d", i);
        dict_set(d, k, (size_t)kl, v, (size_t)vl);
    }
    CHECK(d->used == (size_t)N);
    CHECK(d->size >= d->used / 2); /* it grew */
    int bad = 0;
    for (int i = 0; i < N; i++) {
        int kl = snprintf(k, sizeof k, "key:%d", i);
        entry_t *e = dict_find(d, k, (size_t)kl);
        int vl = snprintf(v, sizeof v, "val:%d", i);
        if (!e || e->vlen != (size_t)vl || memcmp(e->val, v, (size_t)vl) != 0) bad++;
    }
    CHECK(bad == 0);
    CHECK(dict_find(d, "nope", 4) == NULL);

    /* Replacing a value keeps the expiry; a new key starts without one. */
    entry_t *e = dict_set(d, "key:5", 5, "new", 3);
    CHECK(e->expire == -1);
    e->expire = 12345;
    e = dict_set(d, "key:5", 5, "newer", 5);
    CHECK(e->expire == 12345 && e->vlen == 5 && d->used == (size_t)N);

    /* Binary safe keys and values. */
    dict_set(d, "a\0b", 3, "x\0y", 3);
    e = dict_find(d, "a\0b", 3);
    CHECK(e && e->vlen == 3 && e->val[1] == '\0' && e->val[2] == 'y');
    CHECK(dict_find(d, "a\0c", 3) == NULL);

    /* Delete the even keys. */
    for (int i = 0; i < N; i += 2) {
        int kl = snprintf(k, sizeof k, "key:%d", i);
        CHECK(dict_remove(d, k, (size_t)kl) == 1);
    }
    CHECK(dict_remove(d, "key:0", 5) == 0);
    CHECK(d->used == (size_t)(N / 2) + 1);

    /* Sweep: expire every key ending in 1 in the past, others in the future. */
    size_t expected = 0;
    for (size_t i = 0; i < d->size; i++) {
        for (entry_t *x = d->tab[i]; x; x = x->next) {
            if (x->klen > 4 && x->key[x->klen - 1] == '1') {
                x->expire = 100;
                expected++;
            } else if (x->klen > 4) {
                x->expire = 1000000;
            }
        }
    }
    size_t cursor = 0, seen = 0, removed = 0;
    size_t before = d->used;
    for (size_t round = 0; round < d->size / 64 + 2; round++)
        removed += dict_sweep_expired(d, &cursor, 64, 5000, count_cb, &seen);
    CHECK(removed == expected && seen == expected && d->used == before - expected);
    CHECK(dict_find(d, "key:11", 6) == NULL);
    CHECK(dict_find(d, "key:13", 6) != NULL);

    dict_clear(d);
    CHECK(d->used == 0 && dict_find(d, "key:13", 6) == NULL);
    dict_set(d, "after", 5, "clear", 5);
    CHECK(dict_find(d, "after", 5) != NULL);
    dict_destroy(d);
}

static resp_status parse(const char *s, size_t len, args_t *a, size_t *consumed, const char **err) {
    return resp_parse(s, len, a, consumed, err);
}

static void test_resp(void) {
    args_t a = {0};
    size_t used;
    const char *err = NULL;

    const char *cmd = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nhello\r\n";
    size_t clen = strlen(cmd);
    CHECK(parse(cmd, clen, &a, &used, &err) == RESP_OK);
    CHECK(used == clen && a.n == 3);
    CHECK(a.v[0].len == 3 && memcmp(a.v[0].p, "SET", 3) == 0);
    CHECK(a.v[2].len == 5 && memcmp(a.v[2].p, "hello", 5) == 0);

    /* Every strict prefix is "incomplete", never an error and never OK. */
    int all_incomplete = 1;
    for (size_t n = 0; n < clen; n++)
        if (parse(cmd, n, &a, &used, &err) != RESP_INCOMPLETE) all_incomplete = 0;
    CHECK(all_incomplete);

    /* Two pipelined commands: the first parse stops after the first. */
    char two[256];
    snprintf(two, sizeof two, "%s*1\r\n$4\r\nPING\r\n", cmd);
    CHECK(parse(two, strlen(two), &a, &used, &err) == RESP_OK && used == clen);
    CHECK(parse(two + used, strlen(two) - used, &a, &used, &err) == RESP_OK && a.n == 1);

    /* Binary data inside a bulk string, including CRLF. */
    const char bin[] = "*2\r\n$3\r\nGET\r\n$6\r\na\r\nb\0c\r\n";
    CHECK(parse(bin, sizeof bin - 1, &a, &used, &err) == RESP_OK && a.v[1].len == 6);

    /* Empty argument and empty array. */
    CHECK(parse("*1\r\n$0\r\n\r\n", 10 + 1, &a, &used, &err) == RESP_OK && a.n == 1 && a.v[0].len == 0);
    CHECK(parse("*0\r\n", 4, &a, &used, &err) == RESP_OK && a.n == 0 && used == 4);

    /* Inline commands. */
    const char *il = "  set   foo  bar \r\n";
    CHECK(parse(il, strlen(il), &a, &used, &err) == RESP_OK && a.n == 3 && used == strlen(il));
    CHECK(a.v[1].len == 3 && memcmp(a.v[1].p, "foo", 3) == 0);
    CHECK(parse("PING\n", 5, &a, &used, &err) == RESP_OK && a.n == 1);
    CHECK(parse("\r\n", 2, &a, &used, &err) == RESP_OK && a.n == 0 && used == 2);
    CHECK(parse("PIN", 3, &a, &used, &err) == RESP_INCOMPLETE);

    /* Malformed input is an error, not a hang or a crash. */
    CHECK(parse("*x\r\n", 4, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*-5\r\n", 5, &a, &used, &err) == RESP_OK && a.n == 0);
    CHECK(parse("*99999999\r\n", 11, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*1\r\n+OK\r\n", 9, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*1\r\n$-1\r\n", 9, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*1\r\n$abc\r\n", 10, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*1\r\n$99999999999\r\n", 18, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*1\r\n$3\r\nabcXY", 13, &a, &used, &err) == RESP_ERROR);
    CHECK(parse("*1\n$3\r\nabc\r\n", 12, &a, &used, &err) == RESP_ERROR);

    /* A header line that never ends must not be buffered forever. */
    char junk[200];
    memset(junk, '1', sizeof junk);
    junk[0] = '*';
    CHECK(parse(junk, sizeof junk, &a, &used, &err) == RESP_ERROR);

    /* Encode then parse gives the same command back. */
    arg_t orig[3] = {{"SET", 3}, {"k\r\ney", 5}, {"", 0}};
    buf_t b;
    buf_init(&b);
    resp_encode(&b, orig, 3);
    CHECK(parse(buf_ptr(&b), buf_used(&b), &a, &used, &err) == RESP_OK && used == buf_used(&b));
    CHECK(a.n == 3 && a.v[1].len == 5 && memcmp(a.v[1].p, "k\r\ney", 5) == 0 && a.v[2].len == 0);
    buf_free(&b);
    args_free(&a);
}


/* Feed cmd to the resumable parser in pieces of `step` bytes (0 means
 * random sizes). Before every call the bytes so far are copied into a fresh
 * block of memory, the way a growing input buffer moves, so a bookmark that
 * kept a pointer instead of a position would be caught by AddressSanitizer.
 * Returns the final status; on RESP_OK *got holds the arguments, copied. */
static unsigned rng_state = 12345;
static unsigned next_rand(void) {
    rng_state = rng_state * 1103515245u + 12345u;
    return rng_state >> 8;
}

typedef struct {
    size_t n;
    char *data[16];
    size_t len[16];
    size_t consumed;
} copied_t;

static void copied_free(copied_t *c) {
    for (size_t i = 0; i < c->n; i++) free(c->data[i]);
    c->n = 0;
}

static resp_status feed_in_pieces(const char *cmd, size_t clen, size_t step, resp_state_t *st, copied_t *got,
                                  int *early_ok) {
    args_t a = {0};
    size_t have = 0, used = 0;
    const char *err = NULL;
    resp_status r = RESP_INCOMPLETE;
    *early_ok = 0;
    while (have < clen) {
        size_t piece = step ? step : 1 + next_rand() % 40;
        have = have + piece > clen ? clen : have + piece;
        char *moved = xmalloc(have ? have : 1);
        memcpy(moved, cmd, have);
        r = resp_parse_state(moved, have, &a, st, &used, &err);
        if (r == RESP_OK) {
            if (have < clen) *early_ok = 1;
            got->n = a.n;
            for (size_t i = 0; i < a.n && i < 16; i++) {
                got->data[i] = xmalloc(a.v[i].len + 1);
                memcpy(got->data[i], a.v[i].p, a.v[i].len);
                got->len[i] = a.v[i].len;
            }
            got->consumed = used;
        }
        free(moved);
        if (r != RESP_INCOMPLETE) break;
    }
    args_free(&a);
    return r;
}

static void test_resp_resume(void) {
    /* Commands of every shape: several arguments, binary data with CRLF
     * inside, empty arguments, a long argument, and inline commands. */
    char longarg[3000];
    memset(longarg, 'z', sizeof longarg);
    char longcmd[3100];
    int ll = snprintf(longcmd, sizeof longcmd, "*2\r\n$3\r\nGET\r\n$%zu\r\n", sizeof longarg);
    memcpy(longcmd + ll, longarg, sizeof longarg);
    memcpy(longcmd + ll + sizeof longarg, "\r\n", 2);
    struct {
        const char *p;
        size_t len;
    } cmds[] = {
        {"*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nhello\r\n", 0},
        {"*2\r\n$3\r\nGET\r\n$6\r\na\r\nb\0c\r\n", 25},
        {"*3\r\n$3\r\nSET\r\n$0\r\n\r\n$0\r\n\r\n", 0},
        {"*1\r\n$4\r\nPING\r\n", 0},
        {"  set   foo  bar \r\n", 0},
        {"PING\n", 0},
        {longcmd, (size_t)ll + sizeof longarg + 2},
    };
    int same = 1, never_early = 1;
    for (size_t c = 0; c < sizeof cmds / sizeof cmds[0]; c++) {
        size_t clen = cmds[c].len ? cmds[c].len : strlen(cmds[c].p);
        /* The answer from parsing it whole, from scratch. */
        args_t whole = {0};
        size_t wused;
        const char *err = NULL;
        CHECK(resp_parse(cmds[c].p, clen, &whole, &wused, &err) == RESP_OK && wused == clen);
        size_t steps[] = {1, 2, 3, 7, 0, 0, 0};
        for (size_t s = 0; s < sizeof steps / sizeof steps[0]; s++) {
            resp_state_t st = {0};
            copied_t got = {0};
            int early;
            resp_status r = feed_in_pieces(cmds[c].p, clen, steps[s], &st, &got, &early);
            if (r != RESP_OK || got.n != whole.n || got.consumed != clen) same = 0;
            for (size_t i = 0; r == RESP_OK && i < got.n && i < 16; i++)
                if (got.len[i] != whole.v[i].len || memcmp(got.data[i], whole.v[i].p, got.len[i]) != 0) same = 0;
            if (early) never_early = 0;
            /* The bookmark is clear afterwards, ready for the next command. */
            CHECK(st.want == 0 && st.n == 0 && st.pos == 0 && st.scanned == 0);
            copied_free(&got);
            resp_state_free(&st);
        }
        args_free(&whole);
    }
    CHECK(same);
    CHECK(never_early);

    /* Two pipelined commands with one bookmark: the second parses from its
     * own start after the first is consumed. */
    {
        resp_state_t st = {0};
        args_t a = {0};
        size_t used;
        const char *err = NULL;
        const char *two = "*2\r\n$3\r\nGET\r\n$1\r\na\r\n*1\r\n$4\r\nPING\r\n";
        CHECK(resp_parse_state(two, 10, &a, &st, &used, &err) == RESP_INCOMPLETE);
        CHECK(resp_parse_state(two, strlen(two), &a, &st, &used, &err) == RESP_OK && used == 20 && a.n == 2);
        CHECK(resp_parse_state(two + used, strlen(two) - used, &a, &st, &used, &err) == RESP_OK && a.n == 1);
        CHECK(a.v[0].len == 4 && memcmp(a.v[0].p, "PING", 4) == 0);
        args_free(&a);
        resp_state_free(&st);
    }

    /* Errors found after a resume are still errors, and they clear the
     * bookmark so the next command on a fresh buffer parses normally. */
    {
        const char *bad[] = {
            "*3\r\n$3\r\nSET\r\n$1\r\nk\r\nX1\r\nv\r\n",     /* not '$' */
            "*2\r\n$3\r\nGET\r\n$abc\r\nk\r\n",             /* bad length */
            "*2\r\n$3\r\nGET\r\n$1\r\nkXY",                 /* missing CRLF */
            "*2\r\n$3\r\nGET\r\n$1111111111111111111111111111111111111\r\n", /* length line too long */
        };
        for (size_t b = 0; b < sizeof bad / sizeof bad[0]; b++) {
            resp_state_t st = {0};
            copied_t got = {0};
            int early;
            CHECK(feed_in_pieces(bad[b], strlen(bad[b]), 1, &st, &got, &early) == RESP_ERROR);
            CHECK(st.want == 0 && st.n == 0 && st.pos == 0);
            args_t a = {0};
            size_t used;
            const char *err = NULL;
            CHECK(resp_parse_state("*1\r\n$4\r\nPING\r\n", 14, &a, &st, &used, &err) == RESP_OK && a.n == 1);
            args_free(&a);
            copied_free(&got);
            resp_state_free(&st);
        }
    }

    /* A caller that hands back fewer bytes than last time gets a fresh
     * parse, not a read past the end of its buffer. */
    {
        resp_state_t st = {0};
        args_t a = {0};
        size_t used;
        const char *err = NULL;
        const char *cmd = "*2\r\n$3\r\nGET\r\n$5\r\nhello\r\n";
        CHECK(resp_parse_state(cmd, 20, &a, &st, &used, &err) == RESP_INCOMPLETE && st.pos > 0);
        CHECK(resp_parse_state(cmd, 6, &a, &st, &used, &err) == RESP_INCOMPLETE);
        CHECK(resp_parse_state(cmd, strlen(cmd), &a, &st, &used, &err) == RESP_OK && a.n == 2);
        CHECK(a.v[1].len == 5 && memcmp(a.v[1].p, "hello", 5) == 0);
        /* An inline line that never ends is still refused at the limit,
         * even when it arrives a little at a time. */
        char *big = xmalloc(RESP_MAX_INLINE + 10);
        memset(big, 'a', RESP_MAX_INLINE + 10);
        resp_status r = RESP_INCOMPLETE;
        size_t have = 0;
        while (r == RESP_INCOMPLETE && have < RESP_MAX_INLINE + 10) {
            have += 1000;
            if (have > RESP_MAX_INLINE + 10) have = RESP_MAX_INLINE + 10;
            r = resp_parse_state(big, have, &a, &st, &used, &err);
        }
        CHECK(r == RESP_ERROR && have >= RESP_MAX_INLINE);
        free(big);
        args_free(&a);
        resp_state_free(&st);
    }

    /* A command with many arguments sent in small pieces: each call only
     * reads the new bytes, so the bookmark's argument count only grows. */
    {
        size_t n = 20000;
        buf_t b;
        buf_init(&b);
        buf_appendf(&b, "*%zu\r\n", n);
        for (size_t i = 0; i < n; i++) buf_append(&b, "$1\r\nx\r\n", 7);
        resp_state_t st = {0};
        args_t a = {0};
        size_t used, prev = 0;
        const char *err = NULL;
        int grows = 1;
        resp_status r = RESP_INCOMPLETE;
        for (size_t have = 512;; have += 512) {
            if (have > buf_used(&b)) have = buf_used(&b);
            r = resp_parse_state(buf_ptr(&b), have, &a, &st, &used, &err);
            if (r == RESP_INCOMPLETE && st.n < prev) grows = 0;
            prev = st.n;
            if (r != RESP_INCOMPLETE || have == buf_used(&b)) break; /* never wait past the end */
        }
        CHECK(grows);
        CHECK(r == RESP_OK && a.n == n && used == buf_used(&b));
        args_free(&a);
        resp_state_free(&st);
        buf_free(&b);
    }
}

/* ---------- replication pieces ---------- */

/* Parse a full copy back into a fresh table, the way a replica applies it. */
static dict_t *apply_snapshot(buf_t *b, long long *cmds) {
    dict_t *d = dict_create();
    args_t a = {0};
    size_t off = 0;
    *cmds = 0;
    while (off < buf_used(b)) {
        size_t used;
        const char *err = NULL;
        resp_status st = resp_parse(buf_ptr(b) + off, buf_used(b) - off, &a, &used, &err);
        CHECK(st == RESP_OK);
        if (st != RESP_OK) break;
        (*cmds)++;
        if (a.n == 3 && a.v[0].len == 3 && !memcmp(a.v[0].p, "SET", 3)) {
            dict_set(d, a.v[1].p, a.v[1].len, a.v[2].p, a.v[2].len);
        } else if (a.n == 3 && a.v[0].len == 9 && !memcmp(a.v[0].p, "PEXPIREAT", 9)) {
            entry_t *e = dict_find(d, a.v[1].p, a.v[1].len);
            CHECK(e != NULL); /* PEXPIREAT always follows the SET of the same key */
            long long at;
            CHECK(str2ll(a.v[2].p, a.v[2].len, &at));
            if (e) e->expire = at;
        } else {
            CHECK(!"unexpected command in full copy");
        }
        off += used;
    }
    args_free(&a);
    return d;
}

static int count_flush_calls;
static buf_t flushed;
static int collect(buf_t *b, void *ud) {
    (void)ud;
    count_flush_calls++;
    buf_append(&flushed, buf_ptr(b), buf_used(b));
    buf_consume(b, buf_used(b));
    return 0;
}
static int fail_flush(buf_t *b, void *ud) {
    (void)b;
    (void)ud;
    return -1;
}

static void test_snapshot(void) {
    long long now = 1000000, cmds;
    buf_t b;

    /* Empty table: nothing at all. */
    dict_t *d = dict_create();
    buf_init(&b);
    CHECK(snapshot_encode(d, now, &b, 0, NULL, NULL) == 0);
    CHECK(buf_used(&b) == 0);

    /* Binary keys and values, empty value, live and expired TTLs. */
    dict_set(d, "plain", 5, "v", 1);
    dict_set(d, "bin\0\r\nkey", 9, "\0\r\n$*", 5);
    dict_set(d, "empty", 5, "", 0);
    dict_set(d, "ttl", 3, "x", 1)->expire = now + 5000;
    dict_set(d, "gone", 4, "x", 1)->expire = now;      /* expires exactly now: skipped */
    dict_set(d, "gone2", 5, "x", 1)->expire = now - 1; /* already past: skipped */
    CHECK(snapshot_encode(d, now, &b, 0, NULL, NULL) == 4);
    dict_t *r = apply_snapshot(&b, &cmds);
    CHECK(cmds == 5); /* 4 SET + 1 PEXPIREAT */
    CHECK(r->used == 4);
    entry_t *e = dict_find(r, "bin\0\r\nkey", 9);
    CHECK(e && e->vlen == 5 && !memcmp(e->val, "\0\r\n$*", 5) && e->expire == -1);
    e = dict_find(r, "empty", 5);
    CHECK(e && e->vlen == 0);
    e = dict_find(r, "ttl", 3);
    CHECK(e && e->expire == now + 5000);
    CHECK(!dict_find(r, "gone", 4) && !dict_find(r, "gone2", 5));
    dict_destroy(r);
    dict_destroy(d);
    buf_free(&b);

    /* 50,000 keys through small chunks: every key arrives exactly once and
     * the chunk size is respected. */
    d = dict_create();
    char k[32], v[32];
    for (int i = 0; i < 50000; i++) {
        int kl = snprintf(k, sizeof k, "key:%d", i), vl = snprintf(v, sizeof v, "%d", i * 7);
        entry_t *x = dict_set(d, k, (size_t)kl, v, (size_t)vl);
        if (i % 10 == 0) x->expire = now + i + 1;
    }
    buf_init(&b);
    buf_init(&flushed);
    count_flush_calls = 0;
    CHECK(snapshot_encode(d, now, &b, 4096, collect, NULL) == 50000);
    CHECK(buf_used(&b) == 0);
    CHECK(count_flush_calls > 100);
    r = apply_snapshot(&flushed, &cmds);
    CHECK(cmds == 55000);
    CHECK(r->used == 50000);
    int bad = 0;
    for (int i = 0; i < 50000; i++) {
        int kl = snprintf(k, sizeof k, "key:%d", i), vl = snprintf(v, sizeof v, "%d", i * 7);
        e = dict_find(r, k, (size_t)kl);
        if (!e || e->vlen != (size_t)vl || memcmp(e->val, v, (size_t)vl) ||
            e->expire != (i % 10 == 0 ? now + i + 1 : -1))
            bad++;
    }
    CHECK(bad == 0);
    dict_destroy(r);

    /* A failing writer is reported. */
    buf_consume(&b, buf_used(&b));
    CHECK(snapshot_encode(d, now, &b, 1, fail_flush, NULL) == -1);
    dict_destroy(d);
    buf_free(&b);
    buf_free(&flushed);
}

static int fs(const char *s, long long *off, size_t *used) { return parse_fullsync_line(s, strlen(s), off, used); }

static void test_fullsync_line(void) {
    long long off = -7;
    size_t used = 0;
    CHECK(fs("+FULLSYNC 0\r\n", &off, &used) == 1 && off == 0 && used == 13);
    CHECK(fs("+FULLSYNC 123456\r\nSET...", &off, &used) == 1 && off == 123456 && used == 18);
    CHECK(fs("+FULLSYNC 9223372036854775807\r\n", &off, &used) == 1 && off == LLONG_MAX);
    /* Not enough bytes yet: wait, at every split point of a valid line. */
    const char *full = "+FULLSYNC 42\r\n";
    for (size_t i = 0; i < strlen(full); i++) CHECK(parse_fullsync_line(full, i, &off, &used) == 0);
    /* Wrong from the first byte: a real Redis primary sends a binary
     * snapshot that starts with '$', and errors start with '-'. */
    CHECK(fs("$175\r\nREDIS0010", &off, &used) == -1);
    CHECK(fs("-ERR unknown command 'SYNC'\r\n", &off, &used) == -1);
    CHECK(fs("+", &off, &used) == 0);
    CHECK(fs("+F", &off, &used) == 0);
    CHECK(fs("+FX", &off, &used) == -1);
    CHECK(fs("+OK\r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC\r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC \r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC -1\r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC 12a\r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC 012\r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC 9223372036854775808\r\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC 1\n", &off, &used) == -1);
    CHECK(fs("+FULLSYNC 1 \r\n", &off, &used) == -1);
    /* A line that never ends is rejected once it is clearly too long. */
    char longline[200];
    memset(longline, '9', sizeof longline);
    memcpy(longline, "+FULLSYNC ", 10);
    CHECK(parse_fullsync_line(longline, sizeof longline, &off, &used) == -1);
    CHECK(parse_fullsync_line(longline, 30, &off, &used) == 0);
    /* Every possible single byte after the prefix is either a digit, an
     * end of line, or rejected; nothing crashes. */
    for (int ch = 0; ch < 256; ch++) {
        char line[16] = "+FULLSYNC 5?\r\n";
        line[11] = (char)ch;
        int rc = parse_fullsync_line(line, 14, &off, &used);
        if (ch >= '0' && ch <= '9') CHECK(rc == 1 && off == 50 + (ch - '0'));
        else if (ch == '\n') CHECK(rc == -1);
        else CHECK(rc == -1);
    }
}

int main(void) {
    test_str2ll();
    test_glob();
    test_buf();
    test_dict();
    test_resp();
    test_resp_resume();
    test_snapshot();
    test_fullsync_line();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
