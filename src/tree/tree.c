/* tree.c -- create and destroy. The operations live in get.c, put.c, del.c, scan.c. */
#include "tree/tree.h"
#include "tree/walk.h"

static uint16_t next_id = 1;

#if SP_FEAT_METER
__thread uint32_t hint_loads_tl;
sp_touch_fn_t sp_touch_fn;
#endif

sp_t *sp_new(sp_key_of_fn key_of, void *ctx)
{
    sp_t *t = calloc(1, sizeof *t);
    if (!t) abort();
    t->id = __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED);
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
    free(t);
}

/* a record the tree may still read (keys in records, signpost.h): freed after the grace period */
typedef struct {
    uint64_t val;
    void   (*fn)(uint64_t);
} retired_t;

static void retired_run(void *p)
{
    retired_t *r = p;
    r->fn(r->val);
    free(r);
}

void sp_retire(sp_t *t, uint64_t val, void (*free_fn)(uint64_t val))
{
    (void)t;
    retired_t *r = malloc(sizeof *r);
    if (!r) abort();
    *r = (retired_t){val, free_fn};
    ebr_retire(r, retired_run);
}
