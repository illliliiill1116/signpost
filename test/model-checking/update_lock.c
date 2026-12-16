/*
 * update_lock.c -- a leaf's update lock (src/node/layout.h) against a writer that moves the leaf's entries,
 * under GenMC (README.md): an update that succeeds is never lost, and never lands in a slot after its
 * entry has moved out of it.
 *
 *   updater   what tree/put.c's leaf_put does for a key it found (its lines are mirrored here: leaf_put is
 *             static there): read the version, take the update lock, check the version is unchanged (else
 *             give up: leaf_put retries), store the value, give the lock back. Its search found the key in
 *             slot 0 only under the first version: under a later one (after the move) it gives up too, as
 *             leaf_put would search again and find the key in slot 1.
 *   mover     what a split, shift, settle or delete does to the entries: lock the version with the one it
 *             read (vl_upgrade), wait for updates in progress (node_leaf_quiesce), move the key's value
 *             from slot 0 to slot 1 and put another key's value in slot 0, unlock.
 *   checked   if both succeeded, the update came first (the mover waits for it), so slot 1 holds the
 *             new value and slot 0 the other key's; if only the update succeeded, slot 0 holds it.
 */
#include <assert.h>
#include <pthread.h>
#include "node/node.h"

enum { OLD = 1, NEW = 2, OTHER = 3 };

static _Alignas(64) uint64_t leaf_memory[SP_NODE_SIZE / 8];
static node_t *leaf = (node_t *)leaf_memory;
static int updated, moved;
static uint64_t first_version;                 /* the version before the move */

static void *updater(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&leaf->ctrl);
    if (v != first_version) return NULL;
    node_ulock_take(leaf);
    if (__atomic_load_n(&leaf->ctrl, __ATOMIC_SEQ_CST) != v) {   /* as leaf_put */
        node_ulock_give(leaf);
        return NULL;
    }
    SP_WR_REL(node_vals(leaf, NULL)[0].val, NEW);
    node_ulock_give(leaf);
    updated = 1;
    return NULL;
}

static void *mover(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&leaf->ctrl);
    if (!vl_upgrade(&leaf->ctrl, v)) return NULL;
    node_leaf_quiesce(leaf);
    SP_WR(node_vals(leaf, NULL)[1].val, SP_RD(node_vals(leaf, NULL)[0].val));
    SP_WR(node_vals(leaf, NULL)[0].val, OTHER);
    vl_unlock(&leaf->ctrl);
    moved = 1;
    return NULL;
}

int main(void)
{
    node_init(leaf, 0, SP_KEY_MIN, SP_KEY_MAX);
    SP_WR(node_vals(leaf, NULL)[0].val, OLD);
    first_version = vl_load(&leaf->ctrl);
    pthread_t threads[2];
    pthread_create(&threads[0], NULL, updater, NULL);
    pthread_create(&threads[1], NULL, mover, NULL);
    for (int i = 0; i < 2; i++) pthread_join(threads[i], NULL);
    uint64_t at0 = SP_RD(node_vals(leaf, NULL)[0].val), at1 = SP_RD(node_vals(leaf, NULL)[1].val);
    if (updated && moved) assert(at1 == NEW && at0 == OTHER);   /* not lost, not written into a moved-out slot */
    if (updated && !moved) assert(at0 == NEW);
    if (!updated && moved) assert(at1 == OLD && at0 == OTHER);
    return 0;
}
