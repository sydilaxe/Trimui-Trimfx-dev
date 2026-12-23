/* SPDX-License-Identifier: GPL-3.0-or-later */
/* CLOCK_MONOTONIC in ns and us (part of brickio): the one clock every module stamps with. Header only. */
#pragma once
#include <stdint.h>
#include <time.h>

static inline uint64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static inline uint64_t mono_us(void) { return mono_ns() / 1000; }
