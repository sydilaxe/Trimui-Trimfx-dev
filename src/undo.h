/* SPDX-License-Identifier: GPL-3.0-or-later */
/* UNDO: what a hand changed, one change at a time, back and forth.
 *
 * It knows nothing of the app: the app gives its state as one block of plain memory (a struct, zeroed first so its gaps
 * compare equal), as it was before a press and as it is after. Only the words that differ are put back, so what moved by
 * itself meanwhile (a tempo that's followed, say) stays. Memory is taken once, at undo_init. The UI's thread only. */
#pragma once
#include <stddef.h>
#include <stdint.h>

int undo_init(size_t size, int depth); /* size: of the block, a multiple of 4; 0 when there's no memory (then it does nothing) */
/* key: which control it was. The same one again within 600 ms goes on with the same change, unless it is 0 */
void undo_note(const void *before, const void *after, int key, uint32_t ms);
/* dir -1 back, 1 forth, on *now; 0 when there is nothing to */
int undo_step(int dir, void *now);
void undo_reset(void);
