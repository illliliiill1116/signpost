/* tree.c -- create and destroy. The operations live in get.c, put.c (split.c, shift.c), del.c, scan.c. */
#include <pthread.h>
#include <stdio.h>
#include "tree/tree.h"
#include "tree/walk.h"

/*
 * Tree ids. A node's owner names its tree, and the landing check (walk.h) trusts it, so no two live trees
 * may share an id. The ids of freed trees are used again, in turn; 0 is none.
 */
#define ID_COUNT ((unsigned)UINT16_MAX + 1)
static pthread_mutex_t id_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        id_used[ID_COUNT / 64];        /* under id_mu */
static unsigned        id_next = 1;

static uint16_t id_take(void)
{
    pthread_mutex_lock(&id_mu);
    for (unsigned i = 0; i < ID_COUNT - 1; i++) {
        unsigned id = (id_next - 1 + i) % (ID_COUNT - 1) + 1;
        if (!(id_used[id / 64] >> (id % 64) & 1)) {
            id_used[id / 64] |= (uint64_t)1 << (id % 64);
            id_next = id % (ID_COUNT - 1) + 1;
            pthread_mutex_unlock(&id_mu);
            return (uint16_t)id;
        }
    }
    fprintf(stderr, "signpost: more than %u trees at once\n", ID_COUNT - 1);
    abort();
}

static void id_give(uint16_t id)
{
    pthread_mutex_lock(&id_mu);
    id_used[id / 64] &= ~((uint64_t)1 << (id % 64));
    pthread_mutex_unlock(&id_mu);
}

#if SP_FEAT_METER
__thread uint32_t hint_loads_tl;
#endif

sp_t *sp_new(sp_key_of_fn key_of, void *ctx)
{
    sp_t *t = calloc(1, sizeof *t);
    if (!t) abort();
    t->id = id_take();
    t->kfs = (sp_kfn_t){key_of, ctx};
    t->kf  = key_of ? &t->kfs : NULL;
    hint_init(&t->hint, t);
    node_t *leaf = node_alloc();
    node_init(leaf, 0, SP_KEY_MIN, SP_KEY_MAX);
    SP_WR(leaf->owner, t->id);
    t->head[0] = leaf;
    t->height = 1;
    return t;
}

/* no concurrent operations allowed */
void sp_free(sp_t *t)
{
    if (!t) return;
    hint_free(&t->hint);
    for (unsigned l = 0; l < t->height; l++) {
        for (node_t *n = t->head[l], *nx; n; n = nx) {
            nx = n->next;
            if (l) for (uint32_t i = 0; i < n->num; i++) key_free(node_ikeys(n)[i]);   /* separators; fences go with the node */
            node_release(n);
        }
    }
    id_give(t->id);                                    /* its nodes are released: none names it any more */
    free(t);
}

/* a record the tree may still read (keys in records, signpost.h): freed after the grace period */
void sp_retire(sp_t *t, uint64_t val, void (*free_fn)(uint64_t val))
{
    (void)t;
    ebr_retire_val(val, free_fn);
}

void sp_pin(void)   { ebr_pin(); }
void sp_unpin(void) { ebr_unpin(); }
