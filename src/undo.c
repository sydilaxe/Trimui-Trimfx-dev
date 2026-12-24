/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "undo.h"

#include <stdlib.h>
#include <string.h>

static char *ring;                    /* depth changes, each the block before and after */
static size_t size;
static int depth, first, count, at;   /* the oldest; how many; how many of them stand (the rest can be done again) */
static int open_key;
static uint32_t open_ms;

static char *before(int i) { return ring + (size_t)((first + i) % depth) * 2 * size; }
static char *after(int i) { return before(i) + size; }

void undo_reset(void) { first = count = at = open_key = 0; }

int undo_init(size_t n, int d)
{
    free(ring);
    ring = malloc(2 * n * (size_t)d);
    size = n, depth = d;
    undo_reset();
    return ring != NULL;
}

void undo_note(const void *b, const void *a, int key, uint32_t ms)
{
    if (!ring) return;
    if (!memcmp(b, a, size)) {
        if (key != open_key) open_key = 0; /* another control in between: the cursor moved, say */
        return;
    }
    if (key && key == open_key && ms - open_ms < 600 && at == count && at > 0) {
        if (!memcmp(before(at - 1), a, size)) { at = --count, open_key = 0; return; } /* back where it began */
    } else {
        count = at; /* what was taken back is gone now */
        if (count == depth) first = (first + 1) % depth, count--;
        memcpy(before(count), b, size);
        at = ++count;
    }
    memcpy(after(at - 1), a, size);
    open_key = key, open_ms = ms;
}

int undo_step(int dir, void *now)
{
    if (!ring || (dir < 0 ? at == 0 : at == count)) return 0;
    int i = dir < 0 ? at - 1 : at;
    const char *from = dir < 0 ? after(i) : before(i), *to = dir < 0 ? before(i) : after(i);
    for (size_t k = 0; k < size; k += 4)
        if (memcmp(from + k, to + k, 4)) memcpy((char *)now + k, to + k, 4);
    at += dir, open_key = 0;
    return 1;
}
