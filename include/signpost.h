/*
 * signpost.h -- public API.
 *
 * A B+tree-shaped ordered index. Keys are byte strings of 1..255 bytes ordered by memcmp, a prefix
 * before its extensions (docs/keys.md). Values are 64-bit.
 *
 * Where the keys live. A tree made with a key_of function stores only a few bytes of each key and reads
 * the rest from the value: every value is a handle to a record that holds its key, and key_of(value)
 * returns that key. The record's key must not change while the value is in the tree, and a record that
 * an update replaced or a delete removed may still be read by operations in flight: hand it to
 * sp_retire, which frees it once no operation can see it. A tree made without key_of (NULL) holds 8-byte
 * keys only, and values are any 64-bit numbers.
 *
 * Integer keys are their 8 bytes big-endian (the _u64 calls), so their order is numeric; every 64-bit
 * value is a key.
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
void  sp_free(sp_t *t);

/* 1 if found (*val set when val != NULL), 0 otherwise; -1 if the key is not 1..255 bytes */
int sp_get(sp_t *t, const void *key, size_t len, uint64_t *val);
/*
 * insert or update: 1 inserted, 0 updated, -1 bad key. With key_of, key_of(val) must be this key.
 * An update stores the value it replaced in *old (old may be NULL): its record goes to sp_retire.
 */
int sp_put(sp_t *t, const void *key, size_t len, uint64_t val, uint64_t *old);
/* remove: 1 removed (the value in *old, if old is not NULL), 0 not present, -1 bad key */
int sp_del(sp_t *t, const void *key, size_t len, uint64_t *old);

/*
 * Range scan: copy up to `max` values whose keys are >= from, in ascending key order, into vals[];
 * returns how many (fewer than max means the end of the index was reached). The keys are in the records.
 * It takes no lock, with one exception: a leaf whose latest inserts are not yet in key order is put in
 * order first, under that leaf's lock (the sort those inserts left out; never waiting while it holds a
 * lock). The keys of each leaf are read as a consistent snapshot (a value updated during the call
 * may be seen old or new, each on its own), but the scan as a whole is not: concurrent updates may or
 * may not be seen. What is guaranteed: keys are strictly ascending; every returned value was in the index
 * (under its key) at some moment during the call; a key present for the whole call and inside the
 * returned range is returned. `from` may be any key, or empty (len 0: from the start).
 */
size_t sp_scan(sp_t *t, const void *from, size_t len, uint64_t *vals, size_t max);

/* free_fn(val) once no operation in flight can still read val's record (trees with key_of) */
void sp_retire(sp_t *t, uint64_t val, void (*free_fn)(uint64_t val));

/* integer keys (8 bytes big-endian) */
int sp_get_u64(sp_t *t, uint64_t key, uint64_t *val);
int sp_put_u64(sp_t *t, uint64_t key, uint64_t val);
int sp_del_u64(sp_t *t, uint64_t key);
typedef struct {
    uint64_t key;
    uint64_t val;
} sp_kv_t;
/* as sp_scan, with each value's key (a tree of 8-byte keys) */
size_t sp_scan_u64(sp_t *t, uint64_t from, sp_kv_t *out, size_t max);

#ifdef __cplusplus
}
#endif
#endif
