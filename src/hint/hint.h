/*
 * hint.h -- the hint interface: an advisory map from key to a candidate leaf.
 *
 * A hint model answers one question, "which node should this key start at?",
 * and is told what happened so it can improve. It never has to be right:
 *
 *   Valid-start lemma. A live node of this tree, on ANY level, with lo <= key (lo:
 *   the node's lower fence) is always a legal place to start looking for key: walking right on its level
 *   reaches the node that covers key there, and going down from that one reaches
 *   the leaf that covers key. That holds of the tree as it is at one moment, and a node's lo can
 *   move up: a leaf's when it gives its first entries to its left neighbour (a shift), and a node's
 *   on any level when the first leaf under it is unlinked (docs/leaf.md, "Deletes"); a node
 *   can also be unlinked, on any level, once its last child is. So a stored node that was a valid
 *   start may stop being one. Every such change locks the node, its parent and its left
 *   neighbour, and the tree reads lo on landing under the version the operation then validates:
 *   the landing sees one moment of the tree, as a descent does. The model hears of the changes to
 *   leaves (on_shift, on_unlink), not of those above them. So the tree only checks, on landing, that the candidate is unlocked,
 *   a live node owned by this tree, and not above key; it walks right for at
 *   most SP_HINT_MAX_HOPS steps (all levels together) and then down to the leaf.
 *   Anything else -- NULL, a stale node, a recycled node, another tree's node --
 *   is rejected and the operation descends from the root as if there were no
 *   hint. Results never depend on the model; only speed does.
 *
 *   Choosing the level is the model's trade: a leaf saves the most when it is
 *   right; a node of level L costs L more steps down, but covers about fanout^L
 *   leaves and goes stale far more slowly (it changes when it splits, and after deletes).
 *
 * A model lives in src/hint/models/ (<name>.h, or a directory of its own), selected by SP_HINT, and provides
 *
 *   hint_<name>_t                      its state, embedded in struct sp (t->hint)
 *   hint_<name>_init(h, t)             t is not yet published
 *   hint_<name>_free(h)                no concurrent operations
 *   hint_<name>_land(h, key) -> node   the hot path: candidate node (any level), or NULL. Lock-free,
 *                                      wait-free, reads only its own state. The node
 *                                      is NOT dereferenced by the model.
 *   hint_<name>_feedback(h, t, key, obs)
 *                                      after an operation, OUTSIDE tree locks: what the
 *                                      landing achieved (obs.level: how far down it had to go)
 *                                      and which leaf really covered key.
 *                                      This is how a model learns: repair an entry, deepen
 *                                      a crowded region, schedule a rebuild (by the caller's
 *                                      thread, single flight -- the model's own business).
 *   hint_<name>_on_split(h, ev)        ev: const hint_split_t *
 *   hint_<name>_on_unlink(h, ev)       ev: const hint_unlink_t *
 *   hint_<name>_on_shift(h, ev)        ev: const hint_shift_t *  (hint/types.h)
 *                                      leaf structure changed: a leaf split, an emptied
 *                                      or sparse leaf was unlinked, or a leaf gave the start of its
 *                                      range to its left neighbour (a shift, docs/leaf.md,
 *                                      "Fuller leaves"). Called WHILE HOLDING node locks:
 *                                      bounded work only, no allocation, no waiting.
 *                                      The event carries the fences as values.
 *   HINT_WANTS_FEEDBACK_<name> / HINT_WANTS_EVENTS_<name>   0/1, so a model that ignores them costs nothing.
 *   hint_<name>_stats(h, st)           optional (HINT_HAS_STATS_<name> = 1): memory and maintenance counts,
 *                                      for the evaluation harness; quiescent use only.
 *
 * Decoupling. A model talks to the tree only through this interface and the
 * services in hint/types.h (sp_node_read, sp_node_ends, sp_node_kids, sp_node_cover): it
 * does not include tree headers, read struct sp, or read node fields. Node
 * pointers are opaque to it -- stored, compared, handed back; node numbers
 * (mem.h node_index / node_from_index) are allowed for packing them. So the
 * tree can change its layout without touching any model, and models can be
 * swapped freely.
 *
 * Models are namespaced by <name>, so several may be compiled into one program
 * (a test can drive a model directly); SP_HINT picks the one the tree uses.
 *
 * Everything runs inside the operation's EBR section (mem.h).
 *
 * Tree-side contract. A landing gives the tree a leaf and its version but no
 * ancestors (not even when it started higher up: the path is not recorded), so only the parts of an operation that need the leaf alone use
 * it (get, in-leaf put/update/delete, the start of a scan). A split or unlink
 * needs the parents' versions and restarts with a normal descent.
 */
#ifndef SP_HINT_H
#define SP_HINT_H

#include "base/config.h"
#include "node/node.h"
#include "hint/types.h"

struct sp;

/* ---- model selection: token pasting, one model per build ---- */

#define HINT_CAT_(a, b) a##b
#define HINT_CAT(a, b)  HINT_CAT_(a, b)

#if SP_HINT == SP_HINT_NOP
#  define SP_HINT_NAME nop
#  include "hint/models/nop.h"
#elif SP_HINT == SP_HINT_CHAOS
#  define SP_HINT_NAME chaos
#  include "hint/models/chaos.h"
#elif SP_HINT == SP_HINT_ZLOC
#  define SP_HINT_NAME zloc
#  include "hint/models/zloc/zloc.h"
#endif

/* each model header defines HINT_WANTS_FEEDBACK_<name> and HINT_WANTS_EVENTS_<name> (0/1) */
#define SP_HINT_WANTS_FEEDBACK HINT_CAT(HINT_WANTS_FEEDBACK_, SP_HINT_NAME)
#define SP_HINT_WANTS_EVENTS   HINT_CAT(HINT_WANTS_EVENTS_, SP_HINT_NAME)
#define HINT_HAS_STATS         HINT_CAT(HINT_HAS_STATS_, SP_HINT_NAME)

#define HINT_FN(fn)  HINT_CAT(HINT_CAT(hint_, SP_HINT_NAME), HINT_CAT(_, fn))
typedef HINT_CAT(HINT_CAT(hint_, SP_HINT_NAME), _t) sp_hint_t;

static inline void hint_init(sp_hint_t *h, struct sp *t) { HINT_FN(init)(h, t); }
static inline void hint_free(sp_hint_t *h)               { HINT_FN(free)(h); }
static inline node_t *hint_land(sp_hint_t *h, sp_key_t key) { return HINT_FN(land)(h, key); }

static inline void hint_feedback(sp_hint_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
#if SP_HINT_WANTS_FEEDBACK
    HINT_FN(feedback)(h, t, key, o);
#else
    (void)h; (void)t; (void)key; (void)o;
#endif
}

static inline void hint_stats(sp_hint_t *h, hint_stats_t *st)
{
    memset(st, 0, sizeof *st);
#if HINT_HAS_STATS
    HINT_FN(stats)(h, st);
#else
    (void)h;
#endif
}

static inline void hint_on_split(sp_hint_t *h, const hint_split_t *ev)
{
#if SP_HINT_WANTS_EVENTS
    HINT_FN(on_split)(h, ev);
#else
    (void)h; (void)ev;
#endif
}

static inline void hint_on_unlink(sp_hint_t *h, const hint_unlink_t *ev)
{
#if SP_HINT_WANTS_EVENTS
    HINT_FN(on_unlink)(h, ev);
#else
    (void)h; (void)ev;
#endif
}

static inline void hint_on_shift(sp_hint_t *h, const hint_shift_t *ev)
{
#if SP_HINT_WANTS_EVENTS
    HINT_FN(on_shift)(h, ev);
#else
    (void)h; (void)ev;
#endif
}

#endif
