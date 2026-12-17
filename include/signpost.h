/*
 * signpost.h -- public API. A first program and the rules: docs/usage.md.
 *
 * A concurrent ordered index. Keys are byte strings of 1..255 bytes, ordered byte by byte, with a prefix
 * before its extensions (docs/keys.md). Values are 64-bit. Every call may be made from any thread at any
 * time, except sp_free.
 *
 * Where the keys live. A tree made with a key_of function stores only a few bytes of each key and reads
 * the rest from the value. Every value is then a handle to a record that holds its key, and
 * key_of(value) returns that key.
 *   - A record's key must not change while its value is in the tree.
 *   - key_of runs inside operations, at times under a node's lock. It must only read the key: no
 *     signpost call, no waiting.
 *   - A record that an update replaced or a delete removed may still be read by operations in flight,
 *     and by threads that got its value. Hand it to sp_retire, which frees it once no operation or pin
 *     can see it.
 *   - Read the record of a value from sp_get or sp_scan between sp_pin and sp_unpin: another thread may
 *     retire it as soon as the call returns.
 * A tree made without key_of (NULL) holds 8-byte keys only, and its values are any 64-bit numbers.
 *
 * Integer keys are their 8 bytes big-endian (the _u64 calls), so their order is numeric. Every 64-bit
 * number is a key.
 */
#ifndef SIGNPOST_H
#define SIGNPOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sp sp_t;

typedef struct {
    const void *p;
    size_t      len;
} sp_key_ref;
typedef sp_key_ref (*sp_key_of_fn)(uint64_t val, void *ctx);

sp_t *sp_new(sp_key_of_fn key_of, void *ctx);   /* key_of NULL: 8-byte keys only */
/* frees the tree, not the records still in it; no other thread may be using the tree */
void  sp_free(sp_t *t);

/* 1 found (the value in *val, if val is not NULL), 0 not present, -1 bad key (not 1..255 bytes) */
int sp_get(sp_t *t, const void *key, size_t len, uint64_t *val);
/*
 * insert or update: 1 inserted, 0 updated, -1 bad key. With key_of, key_of(val) must be this key.
 * An update puts the value it replaced in *old (old may be NULL). That value's record goes to sp_retire,
 * unless it is val itself: putting the value already there returns 0 with *old == val.
 */
int sp_put(sp_t *t, const void *key, size_t len, uint64_t val, uint64_t *old);
/* remove: 1 removed (the value in *old, if old is not NULL), 0 not present, -1 bad key */
int sp_del(sp_t *t, const void *key, size_t len, uint64_t *old);

/*
 * Range scan. Copies into vals[] up to `max` values whose keys are >= from, in ascending key order, and
 * returns how many. Fewer than max means the end of the index was reached. `from` may be any key, or
 * empty (len 0) to start at the beginning. Only values come back: their keys are in the records.
 *
 * It guarantees three things:
 *   1. the keys come back strictly ascending;
 *   2. every value returned was in the index, under its key, at some moment during the call;
 *   3. a key present for the whole call, and inside the range returned, is returned.
 * The scan as a whole is no snapshot: a change made during the call may or may not be seen.
 *
 * It takes no lock, with one exception. A leaf whose latest inserts are not in key order yet is sorted
 * first, under that leaf's lock, and the scan never waits while it holds that lock.
 *
 * A scan is one operation: until it returns, nothing retired after it began is freed, in any tree, as
 * with a pin. Scan a large range in parts of a few hundred values.
 */
size_t sp_scan(sp_t *t, const void *from, size_t len, uint64_t *vals, size_t max);

/*
 * Calls free_fn(val) once no operation or pin can still read val's record (trees with key_of). free_fn
 * runs on a thread that uses signpost, outside any operation or pin of its own, so it may call signpost.
 */
void sp_retire(sp_t *t, uint64_t val, void (*free_fn)(uint64_t val));

/*
 * Between sp_pin and sp_unpin, no record whose value this thread gets from a tree is freed: read records
 * there. Pins nest, and any call may be made inside one. Keep them short: while a thread is pinned,
 * nothing retired after the pin began is freed, in any tree.
 */
void sp_pin(void);
void sp_unpin(void);

/* integer keys (8 bytes big-endian). The same results as above, and every number is a valid key. */
int sp_get_u64(sp_t *t, uint64_t key, uint64_t *val);   /* 1 found, 0 not present */
int sp_put_u64(sp_t *t, uint64_t key, uint64_t val);    /* 1 inserted, 0 updated */
int sp_del_u64(sp_t *t, uint64_t key);                  /* 1 removed, 0 not present */
typedef struct {
    uint64_t key;
    uint64_t val;
} sp_kv_t;
/* as sp_scan, with each value's key; only for a tree made without key_of */
size_t sp_scan_u64(sp_t *t, uint64_t from, sp_kv_t *out, size_t max);

#ifdef __cplusplus
}
#endif
#endif
