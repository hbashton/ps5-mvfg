/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef GTA6FM_PCM_FLUSH_H
#define GTA6FM_PCM_FLUSH_H

#include <stdbool.h>
#include <stdint.h>

/* Unsigned distance makes this comparison safe across uint32_t wrap. A
 * producer ring cannot legitimately have more than capacity frames queued,
 * so a larger distance means the boundary is stale or from an older flush. */
static inline bool g6sp_flush_boundary_advances(uint32_t read_frame,
						       uint32_t boundary,
						       uint32_t capacity)
{
	const uint32_t distance = boundary - read_frame;
	return distance != 0 && distance <= capacity;
}

#endif
