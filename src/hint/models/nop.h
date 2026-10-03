/*
 * hint_nop.h -- the empty model: never proposes a candidate, so every operation
 * descends from the root. A complete implementation of the interface, the
 * default, and the reference every other model must agree with.
 */
#ifndef SP_HINT_NOP_H
#define SP_HINT_NOP_H

#define HINT_WANTS_FEEDBACK_nop 0
#define HINT_WANTS_EVENTS_nop   0
#define HINT_HAS_STATS_nop      0

typedef struct { char unused; } hint_nop_t;

static inline void    hint_nop_init(hint_nop_t *h, struct sp *t) { (void)h; (void)t; }
static inline void    hint_nop_free(hint_nop_t *h)               { (void)h; }
static inline node_t *hint_nop_land(hint_nop_t *h, sp_key_t key) { (void)h; (void)key; return NULL; }

#endif
