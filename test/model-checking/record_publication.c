/*
 * record_publication.c -- a value that points to a record (sp_put with key_of, or any value a caller
 * dereferences), published into a leaf that readers are reading, under GenMC (README.md). The reader
 * reads the record after its get returns, so the record's contents must be visible to whoever got the
 * value.
 *
 *   inserter   write a record, lock the leaf with the version it read, insert the value
 *              (node_insert_at, src/node/mutate.h), unlock.
 *   updater    write a record, lock, replace the value, and give the version back as it was: a quiet
 *              update, as put.c's leaf_put makes it (its two lines are mirrored here: leaf_put is static
 *              there). Readers of the leaf are not sent back, so they may read the new value under the
 *              old version.
 *   reader     what leaf_get (src/tree/get.c) does: read the version, the value with acquire, validate;
 *              then, as its caller, read the record.
 */
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include "node/node.h"

typedef struct { uint64_t contents; } record_t;

static _Alignas(64) uint64_t leaf_memory[SP_NODE_SIZE / 8];
static node_t *leaf = (node_t *)leaf_memory;

static uint64_t make_record(uint64_t contents)
{
    record_t *r = malloc(sizeof *r);
    r->contents = contents;
    return (uint64_t)(uintptr_t)r;
}

static void *inserter(void *argument)
{
    (void)argument;
    uint64_t value = make_record(1);
    uint64_t v     = vl_load(&leaf->ctrl);
    if (!vl_upgrade(&leaf->ctrl, v)) return NULL;
    if (leaf->num == 0) node_insert_at(leaf, 0, sp_key_from_u64(5), (slot_t){.val = value}, NULL);
    vl_unlock(&leaf->ctrl);
    return NULL;
}

static void *updater(void *argument)
{
    (void)argument;
    uint64_t value = make_record(2);
    uint64_t v     = vl_load(&leaf->ctrl);
    if (!vl_upgrade(&leaf->ctrl, v)) return NULL;
    if (leaf->num == 1) {
        SP_WR_REL(node_vals(leaf, NULL)[0].val, value);      /* as leaf_put's quiet update */
        vl_abort(&leaf->ctrl, v);
    } else {
        vl_unlock(&leaf->ctrl);
    }
    return NULL;
}

static void *reader(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&leaf->ctrl);
    if (v & VL_WRITER) return NULL;
    uint32_t num   = SP_RD(leaf->num);
    uint64_t value = num == 1 ? SP_RD_ACQ(node_vals(leaf, NULL)[0].val) : 0;   /* as leaf_get */
    if (!vl_valid(&leaf->ctrl, v) || num != 1) return NULL;
    const record_t *r = (const record_t *)(uintptr_t)value;
    assert(r->contents == 1 || r->contents == 2);           /* the caller reads the record */
    return NULL;
}

int main(void)
{
    node_init(leaf, 0, SP_KEY_MIN, SP_KEY_MAX);
    pthread_t threads[3];
    pthread_create(&threads[0], NULL, inserter, NULL);
    pthread_create(&threads[1], NULL, updater, NULL);
    pthread_create(&threads[2], NULL, reader, NULL);
    for (int i = 0; i < 3; i++) pthread_join(threads[i], NULL);
    return 0;
}
