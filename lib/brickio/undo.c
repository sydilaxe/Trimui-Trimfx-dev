/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "undo.h"

#include <stdlib.h>
#include <string.h>

static char *ring;                  /* depth changes, each the block before and after */
static int *tags;
static size_t size;
static int depth, first, count, at; /* the oldest; how many; how many of them stand (the rest can be done again) */
static int open_key;
static uint32_t open_ms;

static int slot(int i) { return (first + i) % depth; }
static char *before(int i) { return ring + (size_t)slot(i) * 2 * size; }
static char *after(int i) { return before(i) + size; }

void undo_reset(void) { first = count = at = open_key = 0; }
void undo_close(void) { open_key = 0; }

int undo_init(size_t n, int d)
{
    free(ring), free(tags);
    ring = NULL, tags = NULL;
    undo_reset();
    if (!n || n % 4 || d < 1)
        return 0;
    ring = calloc((size_t)d, 2 * n), tags = calloc((size_t)d, sizeof *tags);
    if (!ring || !tags) {
        free(ring), free(tags);
        ring = NULL, tags = NULL;
        return 0;
    }
    size = n, depth = d;
    return 1;
}

void undo_note(const void *b, const void *a, int key, int tag, uint32_t ms)
{
    if (!ring)
        return;
    if (!memcmp(b, a, size)) {
        if (key != open_key)
            open_key = 0; /* another control in between: the cursor moved, say */
        return;
    }
    if (key && key == open_key && ms - open_ms < 600 && at == count && at > 0) {
        /* on with the same change: the words this step changed. One that moved by itself since the last step (a tempo
         * that's followed) is no part of it */
        char *was = before(at - 1), *is = after(at - 1);
        for (size_t k = 0; k < size; k += 4) {
            const char *bk = (const char *)b + k, *ak = (const char *)a + k;
            if (!memcmp(bk, ak, 4))
                continue;
            if (!memcmp(was + k, is + k, 4))
                memcpy(was + k, bk, 4); /* the first time in this change */
            memcpy(is + k, ak, 4);
        }
        open_ms = ms;
        if (!memcmp(was, is, size)) /* back where it began */
            at = --count, open_key = 0;
        return;
    }
    count = at; /* what was taken back is gone now */
    if (count == depth)
        first = slot(1), count--;
    memcpy(before(count), b, size);
    tags[slot(count)] = tag;
    at = ++count;
    memcpy(after(at - 1), a, size);
    open_key = key, open_ms = ms;
}

int undo_step(int dir, void *now)
{
    if (!ring || (dir < 0 ? at == 0 : at == count))
        return -1;
    int i = dir < 0 ? at - 1 : at;
    const char *from = dir < 0 ? after(i) : before(i), *to = dir < 0 ? before(i) : after(i);
    for (size_t k = 0; k < size; k += 4)
        if (memcmp(from + k, to + k, 4))
            memcpy((char *)now + k, to + k, 4);
    at += dir < 0 ? -1 : 1, open_key = 0;
    return tags[slot(i)];
}
