# Using signpost

How to build the library, a first program, the rules a program must follow, and what signpost is and
is not for. The API itself is [include/signpost.h](../include/signpost.h).

## Building

    make build/release/libsignpost.a

Then compile against `include/` and link the library and pthreads:

    cc -O2 -Isignpost/include app.c signpost/build/release/libsignpost.a -lpthread

Only the functions in `signpost.h` are global in the library, so its internal names cannot clash with
yours. The release build uses `-march=native`, so the library runs on the kind of CPU it was built on. The hint
model and a few parameters are chosen at compile time ([src/base/config.h](../src/base/config.h)). The
defaults are what the README's benchmarks were measured with.

## A first program

A tree holds 64-bit values. With byte-string keys, each value is a handle to one of your records, and
the record holds its key. The tree keeps a few bytes of each key and asks `key_of` for the rest.

```c
#include <signpost.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the user's record: its data, and its own key */
typedef struct {
    int    count;
    size_t len;
    char   key[];
} rec_t;

static rec_t *rec_of(uint64_t val) { return (rec_t *)(uintptr_t)val; }

/* how the tree finds a value's key */
static sp_key_ref key_of(uint64_t val, void *ctx)
{
    (void)ctx;
    return (sp_key_ref){rec_of(val)->key, rec_of(val)->len};
}

static void rec_free(uint64_t val) { free(rec_of(val)); }

static void put(sp_t *t, const char *key, int count)
{
    size_t len = strlen(key);
    rec_t *r   = malloc(sizeof *r + len);
    r->count = count;
    r->len   = len;
    memcpy(r->key, key, len);

    uint64_t old;
    if (sp_put(t, r->key, len, (uintptr_t)r, &old) == 0     /* 0: an update */
        && old != (uintptr_t)r)                             /* that replaced another record */
        sp_retire(t, old, rec_free);                        /* freed once no reader can see it */
}

int main(void)
{
    sp_t *t = sp_new(key_of, NULL);
    put(t, "apple", 3);
    put(t, "apricot", 5);
    put(t, "banana", 7);
    put(t, "apple", 4);                                     /* replaces the first apple */

    sp_pin();                                               /* the records read below stay until sp_unpin */
    uint64_t val;
    if (sp_get(t, "apple", 5, &val) == 1)
        printf("apple: %d\n", rec_of(val)->count);

    uint64_t vals[16];
    size_t   n = sp_scan(t, "ap", 2, vals, 16);             /* keys >= "ap", ascending */
    for (size_t i = 0; i < n; i++)
        printf("%.*s %d\n", (int)rec_of(vals[i])->len, rec_of(vals[i])->key, rec_of(vals[i])->count);
    sp_unpin();

    uint64_t old;
    if (sp_del(t, "banana", 6, &old) == 1)
        sp_retire(t, old, rec_free);

    /* no other thread is running: free what is left, then the tree */
    n = sp_scan(t, "", 0, vals, 16);
    sp_free(t);
    for (size_t i = 0; i < n; i++)
        rec_free(vals[i]);

    /* 8-byte integer keys need no records */
    sp_t *u = sp_new(NULL, NULL);
    for (uint64_t k = 1; k <= 5; k++)
        sp_put_u64(u, k * 10, k * 100);
    sp_kv_t kv[4];
    n = sp_scan_u64(u, 25, kv, 4);                          /* keys >= 25 */
    for (size_t i = 0; i < n; i++)
        printf("%llu -> %llu\n", (unsigned long long)kv[i].key, (unsigned long long)kv[i].val);
    sp_free(u);
    return 0;
}
```

It prints:

```
apple: 4
apple 4
apricot 5
banana 7
30 -> 300
40 -> 400
50 -> 500
```

## Rules

- **Threads.** Any thread may call `sp_get`, `sp_put`, `sp_del`, `sp_scan` and `sp_retire` at any time,
  on the same tree, with no lock of its own. At most 1024 threads may use signpost at the same time
  (`SP_MAX_THREADS`). A thread keeps its place from its first call until it exits.
- **A record's key never changes** while its value is in the tree. `key_of(val)` must return the key the
  value was put under.
- **`key_of` only reads the key.** It runs inside operations, at times under a node's lock, so it must
  not call signpost or wait for anything.
- **Replaced and deleted records go to `sp_retire`.** Another thread may still be reading one, so do not
  free it yourself. `sp_retire` calls your free function once no operation or pin can see the record.
  Putting a value that is already there is an update that replaced nothing: `old` is that value, and it
  must not be retired.
  That call happens outside any operation or pin of the thread that makes it, so the function may call
  signpost too.
- **Read records between `sp_pin()` and `sp_unpin()`.** Once `sp_get` or `sp_scan` returns, another
  thread may replace the value and retire its record. A record whose value you got inside a pin is not
  freed before the pin ends. Pins nest, and any call may be made inside one. Keep them short: while a
  thread is pinned, nothing retired after the pin began is freed, in any tree.
- **`sp_free` frees the tree, not your records**, and needs every other thread to have stopped using the
  tree. Free the records that are still in it yourself, as the example does.
- **A scan is not a snapshot.** Keys come back in order, every value was in the tree at some moment of
  the call, and a key present for the whole call is not missed. A concurrent change may or may not be
  seen. A scan holds back freeing like a pin until it returns, so scan a large range in parts of a few
  hundred values.
- **Keys** are 1 to 255 bytes, compared byte by byte, with a prefix before its extensions. `sp_get`, `sp_put`
  and `sp_del` return -1 for a key outside that.
- **Return values.** `sp_put` returns 1 for an insert and 0 for an update. `sp_get` and `sp_del` return
  1 when the key was there and 0 when it was not.

## What it is for

signpost is a reference implementation of an in-memory ordered index: the design, its measurements and
its tests, in code meant to be read. It is a library to learn from and build on, not a finished
database component.

- **In memory only.** Nothing is written to disk, and a tree does not survive its process.
- **One index.** No transactions, and no operation spans more than one key, except a scan.
- **Tested on x86-64 Linux**: a desktop (Ryzen 7 9800X3D, under WSL2) and a two-socket server
  (2x EPYC 7402). The code has portable paths for other CPUs (AArch64 included), but they are not
  tested.
- **GCC 13 or later.** The tests pass with GCC 13 and 15. The code is GNU C (statement expressions,
  `__atomic` builtins), so Clang may work too, but it is not tested.
- **Some limits abort the process** with a message, as there is no error to return: memory runs out,
  more than 1024 threads use signpost at once (`SP_MAX_THREADS`), the nodes exceed the arena
  (2^25 nodes, 64 GB at 2 KB each, `SP_ARENA_BITS`), or more than 65,535 trees exist at once.
- **Values are 64 bits.** Anything larger lives in your records.
- **Deletes give back leaves, not height.** A leaf left with few keys merges into its neighbour, and a
  node above it that loses its last child goes too, so queues and sliding windows stay the size of what
  they hold ([leaf.md](leaf.md#deletes-giving-nodes-back)). Internal nodes merge only when empty, and the
  tree never gets lower.
