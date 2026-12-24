/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BRICKIO_UNDO_H
#define BRICKIO_UNDO_H
/* UNDO: what a hand changed, one change at a time, back and forth.
 *
 * It knows nothing of the app: the app gives its state as one block of plain memory (a struct, zeroed first so its gaps
 * compare equal), as it was before a press and as it is after. Only the words that differ are put back, so what moved by
 * itself meanwhile (a tempo that's followed, a chain's next pattern) stays; the app checks what comes back where one
 * setting limits another. Memory is taken once, at undo_init. One thread only, the UI's. */
#include <stddef.h>
#include <stdint.h>

/* size: of the block, a multiple of 4; depth: how many changes are kept. 0 when it can't (then the rest does nothing) */
int undo_init(size_t size, int depth);
/* key: which control it was. The same one again within 600 ms goes on with the same change, unless it is 0.
 * tag: the app's own, 0 or more, given back by undo_step (the page it was made on, say) */
void undo_note(const void *before, const void *after, int key, int tag, uint32_t ms);
/* dir -1 back, 1 forth, on *now: that change's tag, or -1 when there is none */
int undo_step(int dir, void *now);
void undo_close(void); /* the next change is one of its own */
void undo_reset(void); /* another song: nothing to undo */

#endif
