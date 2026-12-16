/*
 * history_recorder.c -- runs concurrent get / put / delete / scan against one tree and writes down every
 * operation on a set of watched keys: who called it, what it asked, what it got back, and when it was
 * called and when it returned. The checker in checker/ (Porcupine) then decides whether some order of
 * those operations, each taking effect at one moment between its call and its return, explains every
 * result: whether the tree is linearizable. README.md has the whole picture.
 *
 *   watched keys   a few hundred keys (--watched-keys), spread over the key space; --threads threads run
 *                  random gets, puts, deletes and scans on them, and only these operations are recorded
 *   background     every region of the key space is filled with keys first, so the tree has thousands of
 *                  leaves and zloc builds its tables; --churn-threads threads then insert and delete whole
 *                  windows of them, many right around the watched keys, so the leaves under the recorded
 *                  operations keep splitting, shifting, merging and being unlinked, and now and then sweep
 *                  whole regions out and back in, so that nodes above the leaves go too. They run alone for --warm-up-ms
 *                  first, so that recording starts on a tree already being reshaped. These are not
 *                  recorded: keys are independent of each other, so linearizability is decided key by key.
 *                  --start empty skips the filling and the warm-up: the tree grows from one leaf while
 *                  the recorded operations run, its root splitting under them.
 *
 * The run goes through ROUNDS rounds, each on its own watched keys (the same gaps between background keys,
 * one offset further on), so that no key's history grows long: the checker's search keeps a set of
 * operations per state it has seen, which costs about n * n / 8 bytes for n operations on one key. A
 * thread moves to the next round's keys on its own, after its share of operations.
 *
 * A scan is not linearizable as a whole (include/signpost.h), but what it promises comes apart into one
 * observation per key, each at its own moment during the call. A watched key it returned, with value v,
 * says v was that key's value at some moment: the scan's interval as a get that found v. A watched key (of
 * any round) inside the range the scan covered that it did not return says the key was absent at some
 * moment (else it was present for the whole call and had to be returned): a get that found nothing. The
 * keys of earlier rounds matter most there: they mostly sit still, present or absent, so a scan that
 * skips one of them stands out. Both go into that key's history, so the checker finds one order that explains them together
 * with every get, put and delete. The order of the returned keys is checked here.
 *
 * Every put of a watched key writes a value no other put writes, so a value read back names the put it
 * came from. In --mode string the value is a record holding its key (key_of), and a watched key's value is
 * its record's address with the low bit set (key_of clears it), so a scan's values tell watched records
 * from background ones without reading either. A watched record is never freed while the tree is alive:
 * sp_retire's free function overwrites its key bytes instead, so a value read back stays unique, its
 * header stays readable, and a tree that still read a retired record would see a wrong key and give a
 * wrong answer the checker can catch. Background records are freed for real (asan / tsan builds see them).
 *
 * --mode hard is --mode string with keys made to tie (make_hard_key): long shared prefixes, zero bytes,
 * 0xFF heads, keys that are prefixes of others, lengths up to 255.
 *
 * At the end the main thread reads every watched key of every round once more (recorded as one more client)
 * and runs sp_check on the tree.
 *
 * Output, tab separated: a header line starting with '#'; one line per watched key,
 *     key  id  bytes in hex
 * then one line per operation,
 *     client  operation  key id  input  result  output  call  return
 * operation is get, put, delete or scan (one line per key a scan observed);
 * input is put's value or the scan's number within its client (else 0); result is 1 found / inserted /
 * removed, 0 not found / updated / not present; output is the value found, the value a put replaced or a
 * delete removed (else 0); call and return are CLOCK_MONOTONIC nanoseconds.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "tree/tree.h"
#include "test.h"

#define REGIONS      64            /* the key space: REGIONS regions of GRID background keys each */
#define GRID         2048
#define SPACING      64            /* background key j of a region sits at offset j * SPACING ... */
#define ROUNDS       (SPACING - 1) /* ... and round r's watched keys at offset j * SPACING + 1 + r, between two of them */
#define WINDOW       96            /* background keys a churn thread inserts or deletes in one go */
#define SCAN_MAX     400           /* the most values one scan asks for (more than sp_scan_u64's batch of 256) */
#define NOT_WATCHED  UINT32_MAX

enum { OP_GET, OP_PUT, OP_DELETE, OP_SCAN };
static const char *const op_names[] = {"get", "put", "delete", "scan"};

typedef struct {
    int64_t  call, ret;
    uint64_t input, output;
    uint32_t watched;              /* index into the watched keys: round * watched_count + key */
    uint8_t  op, result;
} history_entry_t;

/* one client's operations, in the order it made them */
typedef struct {
    history_entry_t *entries;
    size_t           count, capacity;
} history_t;

typedef struct {
    uint8_t len;
    uint8_t bytes[SP_KEY_MAX_LEN];
} key_bytes_t;

/* a record of a tree with key_of (--mode string) */
typedef struct {
    uint32_t watched;              /* the watched key's index (retired by poisoning, freed at the end), or NOT_WATCHED */
    uint16_t len;
    uint8_t  key[];
} record_t;

typedef struct {
    sp_t        *tree;
    int          string_mode;
    int          hard_keys;        /* --mode hard: string keys made to tie */
    unsigned     threads, churn_threads, watched_count;   /* watched keys per round */
    size_t       ops_per_thread;
    unsigned     warm_up_ms;
    int          start_empty;      /* --start empty: no background keys at first, no warm-up */
    uint64_t     seed;
    key_bytes_t *watched_keys;     /* ROUNDS * watched_count */
    uint32_t    *sorted;           /* the watched keys' indices, round by round, each round's in key order */
    history_t    histories[65];    /* one per recording thread, then the main thread's final reads */
    record_t   **watched_records[64];   /* per recording thread: every watched record it made */
    size_t       watched_record_count[64];
    int          start, record, stop;   /* churn starts, recording starts, churn stops */
    unsigned     churn_rounds;
    size_t       scans, scan_values;
} run_t;

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/*
 * The times around a call. Reading the clock is not a memory access, so the CPU may read it out of order
 * with the call's: the call's last store may still wait in the store buffer when the return time is read,
 * and its first loads may run before the call time is read. Either one shrinks the recorded interval below
 * the real one, and a correct history then looks wrong by a few nanoseconds. The fences keep the clock
 * reads outside the call (on x86, LFENCE keeps later loads after the clock read).
 */
static int64_t call_time(void)
{
    int64_t t = now_ns();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_lfence();
#endif
    return t;
}

static int64_t return_time(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);           /* the call's stores are visible before the clock is read */
    return now_ns();
}

static uint64_t next_random(uint64_t *state)
{
    *state ^= *state << 13; *state ^= *state >> 7; *state ^= *state << 17;
    return *state;
}

static history_entry_t *history_add(history_t *history)
{
    if (history->count == history->capacity) {
        history->capacity = history->capacity ? 2 * history->capacity : 4096;
        history->entries  = realloc(history->entries, history->capacity * sizeof *history->entries);
        if (!history->entries) abort();
    }
    return &history->entries[history->count++];
}

/* ---- keys ---- */

/*
 * --mode hard: keys made to tie (docs/keys.md), in the order of (region, offset). The first byte is the
 * region; then a filler that depends on it: nothing, 60 equal bytes (heads that tie past any prefix) or
 * 9 zero bytes. The last region is 8 bytes of 0xFF instead (heads like +infinity's). Then the background
 * slot j in 2 bytes, where a background key ends. A watched key (offset j * SPACING + w) goes on: the
 * byte w - 1 (round 0: a zero byte, so "...j" < "...j\0"), then a tail of zero, 0xFF and letter bytes of
 * a length that depends on the key, up to the 255-byte limit (the last round's keys are all 255 bytes). So each background key is a prefix of the
 * watched keys after it.
 */
static void make_hard_key(unsigned region, unsigned offset, key_bytes_t *key)
{
    unsigned j = offset / SPACING, w = offset % SPACING, len = 0;
    uint8_t *b = key->bytes;
    if (region == REGIONS - 1) {
        memset(b, 0xFF, 8);
        len = 8;
    } else {
        b[len++] = (uint8_t)region;
        if (region % 3 == 1) { memset(b + len, 'P', 60); len += 60; }
        if (region % 3 == 2) { memset(b + len, 0, 9); len += 9; }
    }
    b[len++] = (uint8_t)(j >> 8);
    b[len++] = (uint8_t)j;
    if (w) {
        b[len++] = (uint8_t)(w - 1);
        unsigned tail = w % 3 == 0 ? 0 : w % 3 == 1 ? (j + w) % 9 : (j * 7 + w * 13) % 192;
        if (len + tail > SP_KEY_MAX_LEN || w == SPACING - 1) tail = SP_KEY_MAX_LEN - len;   /* the last round's: 255 bytes */
        for (unsigned i = 0; i < tail; i++) {
            unsigned kind = (j * 31 + w * 17 + i * 7) % 5;
            b[len++] = kind == 0 ? 0x00 : kind == 1 ? 0xFF : (uint8_t)('a' + i % 3);
        }
    }
    key->len = (uint8_t)len;
}

/* the key at `offset` in `region`: 8 bytes big-endian (u64), a URL-like string with a long shared prefix, or a hard key */
static void make_key(const run_t *run, unsigned region, unsigned offset, key_bytes_t *key)
{
    if (run->hard_keys) {
        make_hard_key(region, offset, key);
        return;
    }
    if (run->string_mode) {
        key->len = (uint8_t)snprintf((char *)key->bytes, sizeof key->bytes, "https://example.com/tenant/%02u/item/%06u", region, offset);
        return;
    }
    uint64_t value = (uint64_t)region << 32 | offset;
    for (int i = 0; i < 8; i++) key->bytes[i] = (uint8_t)(value >> (56 - 8 * i));
    key->len = 8;
}

static uint64_t key_u64(const key_bytes_t *key)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; i++) value = value << 8 | key->bytes[i];
    return value;
}

/* the tree's order: bytes, then length (a prefix first) */
static int key_compare(const key_bytes_t *a, const key_bytes_t *b)
{
    int c = memcmp(a->bytes, b->bytes, a->len < b->len ? a->len : b->len);
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

/* the background slot j a watched key sits right after, in region w % REGIONS: the watched keys of a region evenly spaced */
static unsigned watched_slot(const run_t *run, uint32_t w)
{
    unsigned per_region = (run->watched_count + REGIONS - 1) / REGIONS;
    return (unsigned)((w / REGIONS + 0.5) * GRID / per_region);
}

static const run_t *sorting_run;
static int watched_compare(const void *a, const void *b)
{
    return key_compare(&sorting_run->watched_keys[*(const uint32_t *)a], &sorting_run->watched_keys[*(const uint32_t *)b]);
}

static void choose_watched_keys(run_t *run)
{
    size_t total = (size_t)ROUNDS * run->watched_count;
    run->watched_keys = calloc(total, sizeof *run->watched_keys);
    run->sorted       = malloc(total * sizeof *run->sorted);
    for (unsigned r = 0; r < ROUNDS; r++)
        for (unsigned w = 0; w < run->watched_count; w++) {
            uint32_t index = r * run->watched_count + w;
            make_key(run, w % REGIONS, watched_slot(run, w) * SPACING + 1 + r, &run->watched_keys[index]);
            run->sorted[index] = index;
        }
    sorting_run = run;
    for (unsigned r = 0; r < ROUNDS; r++)
        qsort(run->sorted + (size_t)r * run->watched_count, run->watched_count, sizeof *run->sorted, watched_compare);
}

/* the first of round r's watched keys (as positions in run->sorted) that is >= key */
static size_t round_lower_bound(const run_t *run, unsigned r, const key_bytes_t *key)
{
    size_t lo = (size_t)r * run->watched_count, hi = lo + run->watched_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (key_compare(&run->watched_keys[run->sorted[mid]], key) < 0) lo = mid + 1;
        else                                                            hi = mid;
    }
    return lo;
}

/* the watched key's index, or NOT_WATCHED (u64 mode: watched keys sit off the background's grid) */
static uint32_t watched_index_of_key(const run_t *run, uint64_t value)
{
    unsigned offset = (unsigned)value % SPACING;
    if (!offset) return NOT_WATCHED;
    key_bytes_t key;
    make_key(run, (unsigned)(value >> 32), (unsigned)value, &key);
    size_t position = round_lower_bound(run, offset - 1, &key);
    if (position == (size_t)offset * run->watched_count) return NOT_WATCHED;
    uint32_t index = run->sorted[position];
    return key_compare(&run->watched_keys[index], &key) ? NOT_WATCHED : index;
}

/* ---- records (--mode string) ---- */

static record_t *record_of(uint64_t value) { return (record_t *)(uintptr_t)(value & ~(uint64_t)1); }

static sp_key_ref record_key(uint64_t value, void *context)
{
    (void)context;
    const record_t *record = record_of(value);
    return (sp_key_ref){record->key, record->len};
}

/* a new record; a watched one's value has the low bit set */
static uint64_t make_record(const key_bytes_t *key, uint32_t watched)
{
    record_t *record = malloc(sizeof *record + key->len);
    record->watched = watched;
    record->len     = key->len;
    memcpy(record->key, key->bytes, key->len);
    return (uint64_t)(uintptr_t)record | (watched != NOT_WATCHED);
}

/* the watched key of a scan's value, without reading a background record (it may be freed by now) */
static uint32_t watched_index_of_value(uint64_t value) { return value & 1 ? record_of(value)->watched : NOT_WATCHED; }

static void free_record(uint64_t value) { free(record_of(value)); }

/* a watched record no operation can read any more: its key is overwritten, its memory kept until the end */
static void poison_record(uint64_t value)
{
    record_t *record = record_of(value);
    memset(record->key, 0xEE, record->len);
}

static void retire(run_t *run, uint64_t value, int watched)
{
    if (run->string_mode) sp_retire(run->tree, value, watched ? poison_record : free_record);
}

static void wait_for(int *flag)
{
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) SP_CPU_RELAX();
}

/* ---- the recorded operations ---- */

static void run_operation(run_t *run, unsigned client, uint64_t serial, uint32_t watched, int op)
{
    const key_bytes_t *key   = &run->watched_keys[watched];
    uint64_t           value = 0, output = 0;
    if (op == OP_PUT) {
        if (run->string_mode) {
            value = make_record(key, watched);
            run->watched_records[client][run->watched_record_count[client]++] = record_of(value);
        } else {
            value = (uint64_t)(client + 1) << 40 | serial;   /* no other put writes this value */
        }
    }
    int64_t call = call_time();
    int     result;
    switch (op) {
    case OP_GET:    result = sp_get(run->tree, key->bytes, key->len, &output); break;
    case OP_PUT:    result = sp_put(run->tree, key->bytes, key->len, value, &output); break;
    default:        result = sp_del(run->tree, key->bytes, key->len, &output); break;
    }
    int64_t ret = return_time();
    CHECK(result == 0 || result == 1, "%s returned %d", op_names[op], result);
    if (op == OP_PUT && result == 1) output = 0;           /* an insert replaced nothing */
    if (op == OP_DELETE && result == 0) output = 0;
    if (op == OP_GET && result == 0) output = 0;
    if ((op == OP_PUT && result == 0) || (op == OP_DELETE && result == 1)) retire(run, output, 1);
    *history_add(&run->histories[client]) = (history_entry_t){.call = call, .ret = ret, .input = value, .output = output,
                                                              .watched = watched, .op = (uint8_t)op, .result = (uint8_t)result};
}

/* where a scan starts: half the time a little before one of this round's watched keys, else anywhere */
static void choose_scan_start(const run_t *run, unsigned round, uint64_t *random_state, key_bytes_t *from)
{
    if (next_random(random_state) & 1) {
        uint32_t w    = (uint32_t)(next_random(random_state) % run->watched_count);
        unsigned back = (unsigned)(next_random(random_state) % (8 * SPACING));
        unsigned at   = watched_slot(run, w) * SPACING + 1 + round;
        make_key(run, w % REGIONS, at > back ? at - back : 0, from);
    } else {
        make_key(run, (unsigned)(next_random(random_state) % REGIONS), (unsigned)(next_random(random_state) % (GRID * SPACING)), from);
    }
}

static void add_scan_observation(run_t *run, unsigned client, uint64_t serial, uint32_t watched, uint64_t value,
                                 int found, int64_t call, int64_t ret)
{
    *history_add(&run->histories[client]) = (history_entry_t){.call = call, .ret = ret, .input = serial, .output = value,
                                                              .watched = watched, .op = OP_SCAN, .result = (uint8_t)found};
}

/* whether the watched key `watched` is among returned[0..count), which is in key order */
static int returned_holds(const run_t *run, const uint32_t *returned, size_t count, uint32_t watched)
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int    c   = key_compare(&run->watched_keys[returned[mid]], &run->watched_keys[watched]);
        if (!c) return 1;
        if (c < 0) lo = mid + 1;
        else       hi = mid;
    }
    return 0;
}

/*
 * A scan from a random start, for up to SCAN_MAX values. Recorded: the watched keys it returned (found,
 * with their values), and the watched keys of every round inside the range it covered that it did not
 * return (absent at some moment). The range covered is [from, the last key returned], or [from, the end] when
 * it returned fewer than it asked for; in string mode a background record's key cannot be read, so the
 * range ends at the last watched key returned (a smaller range: fewer observations, none of them wrong).
 */
static void run_scan(run_t *run, unsigned client, uint64_t serial, unsigned round, uint64_t *random_state)
{
    static __thread sp_kv_t  pairs[SCAN_MAX];
    static __thread uint64_t values[SCAN_MAX];
    uint32_t                 returned[SCAN_MAX];
    uint64_t                 returned_values[SCAN_MAX];
    size_t                   returned_count = 0;
    key_bytes_t              from;
    choose_scan_start(run, round, random_state, &from);
    size_t max = next_random(random_state) % 8 ? 1 + next_random(random_state) % 40 : 1 + next_random(random_state) % SCAN_MAX;

    int64_t call  = call_time();
    size_t  count = run->string_mode ? sp_scan(run->tree, from.bytes, from.len, values, max)
                                     : sp_scan_u64(run->tree, key_u64(&from), pairs, max);
    int64_t ret   = return_time();
    CHECK(count <= max, "scan returned %zu values, asked for %zu", count, max);
    __atomic_fetch_add(&run->scans, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&run->scan_values, count, __ATOMIC_RELAXED);

    for (size_t i = 0; i < count; i++) {
        uint64_t value   = run->string_mode ? values[i] : pairs[i].val;
        uint32_t watched = run->string_mode ? watched_index_of_value(value) : watched_index_of_key(run, pairs[i].key);
        if (!run->string_mode) {                            /* every key is known: all of them in order */
            CHECK(i ? pairs[i].key > pairs[i - 1].key : pairs[i].key >= key_u64(&from), "scan from %llx: key %zu (%llx) out of order",
                  (unsigned long long)key_u64(&from), i, (unsigned long long)pairs[i].key);
        }
        if (watched == NOT_WATCHED) continue;
        if (run->string_mode) {                             /* only the watched keys are known: those in order */
            const key_bytes_t *key = &run->watched_keys[watched];
            if (returned_count) CHECK(key_compare(key, &run->watched_keys[returned[returned_count - 1]]) > 0, "scan: watched key %u out of order", watched);
            else                CHECK(key_compare(key, &from) >= 0, "scan: watched key %u before the start", watched);
        }
        returned[returned_count]          = watched;
        returned_values[returned_count++] = value;
    }
    for (size_t i = 0; i < returned_count; i++)
        add_scan_observation(run, client, serial, returned[i], returned_values[i], 1, call, ret);

    /* the watched keys in [from, end] that were not returned */
    key_bytes_t end;
    int         to_the_end = count < max;
    if (!to_the_end) {
        if (!run->string_mode) {
            make_key(run, (unsigned)(pairs[count - 1].key >> 32), (unsigned)pairs[count - 1].key, &end);
        } else if (returned_count) {
            end = run->watched_keys[returned[returned_count - 1]];
        } else {
            return;                                         /* no key of the range is known: nothing more to say */
        }
    }
    for (unsigned r = 0; r < ROUNDS; r++) {
        size_t last = (size_t)(r + 1) * run->watched_count;
        for (size_t p = round_lower_bound(run, r, &from); p < last; p++) {
            uint32_t watched = run->sorted[p];
            if (!to_the_end && key_compare(&run->watched_keys[watched], &end) > 0) break;
            if (!returned_holds(run, returned, returned_count, watched)) add_scan_observation(run, client, serial, watched, 0, 0, call, ret);
        }
    }
}

static void recording_thread(run_t *run, unsigned client)
{
    uint64_t random_state = run->seed * 0x9E3779B97F4A7C15ull + client + 1;
    wait_for(&run->record);
    for (size_t i = 0; i < run->ops_per_thread; i++) {
        unsigned round = (unsigned)(i * ROUNDS / run->ops_per_thread);
        unsigned roll  = (unsigned)(next_random(&random_state) % 100);
        if (roll < 5) {
            run_scan(run, client, i, round, &random_state);
            continue;
        }
        uint32_t watched = round * run->watched_count + (uint32_t)(next_random(&random_state) % run->watched_count);
        run_operation(run, client, i, watched, roll < 40 ? OP_GET : roll < 75 ? OP_PUT : OP_DELETE);
    }
}

/* ---- the background ---- */

static void put_background(run_t *run, unsigned region, unsigned j)
{
    key_bytes_t key;
    make_key(run, region, j * SPACING, &key);
    uint64_t value = run->string_mode ? make_record(&key, NOT_WATCHED) : (uint64_t)region << 32 | j;
    uint64_t old;
    if (sp_put(run->tree, key.bytes, key.len, value, &old) == 0) retire(run, old, 0);
}

static void delete_background(run_t *run, unsigned region, unsigned j)
{
    key_bytes_t key;
    make_key(run, region, j * SPACING, &key);
    uint64_t old;
    if (sp_del(run->tree, key.bytes, key.len, &old) == 1) retire(run, old, 0);
}

/*
 * A window of background keys inserted or deleted as a whole, half the time right around a watched key.
 * One round in SWEEP_EVERY is a sweep instead: every background key of SWEEP_REGIONS neighbouring regions
 * goes, in ascending order, and comes back. A region's leaves then empty from the left, as first children
 * of their parents, and the nodes above them go with their last child (where no watched key is present);
 * the boundaries above move with them.
 */
#define SWEEP_EVERY   64
#define SWEEP_REGIONS 3
static void churn_thread(run_t *run, unsigned index)
{
    uint64_t random_state = run->seed * 0xD1B54A32D192ED03ull + index + 1;
    unsigned rounds       = 0;
    wait_for(&run->start);
    while (!__atomic_load_n(&run->stop, __ATOMIC_RELAXED)) {
        unsigned region, center;
        if (next_random(&random_state) % SWEEP_EVERY == 0) {
            unsigned first_region = (unsigned)(next_random(&random_state) % REGIONS);
            for (int insert = 0; insert < 2; insert++)
                for (unsigned r = first_region; r < first_region + SWEEP_REGIONS && r < REGIONS; r++)
                    for (unsigned j = 0; j < GRID && !__atomic_load_n(&run->stop, __ATOMIC_RELAXED); j++) {
                        if (insert) put_background(run, r, j);
                        else        delete_background(run, r, j);
                    }
            rounds++;
            continue;
        }
        if (next_random(&random_state) & 1) {
            uint32_t watched = (uint32_t)(next_random(&random_state) % run->watched_count);
            region = watched % REGIONS;
            center = watched_slot(run, watched);
        } else {
            region = (unsigned)(next_random(&random_state) % REGIONS);
            center = (unsigned)(next_random(&random_state) % GRID);
        }
        unsigned first  = center > WINDOW / 2 ? center - WINDOW / 2 - (unsigned)(next_random(&random_state) % (WINDOW / 2)) : 0;
        int      insert = (int)(next_random(&random_state) & 1);
        for (unsigned j = first; j < first + WINDOW && j < GRID; j++) {
            if (insert) put_background(run, region, j);
            else        delete_background(run, region, j);
        }
        rounds++;
    }
    __atomic_fetch_add(&run->churn_rounds, rounds, __ATOMIC_RELAXED);
}

static void thread_main(void *argument, int index)
{
    run_t *run = argument;
    if ((unsigned)index < run->threads) recording_thread(run, (unsigned)index);
    else                                churn_thread(run, (unsigned)index - run->threads);
}

/* ---- the run ---- */

static const char *mode_name(const run_t *run) { return run->hard_keys ? "hard" : run->string_mode ? "string" : "u64"; }

static size_t write_history(const run_t *run, FILE *out)
{
    size_t written = 0;
    fprintf(out, "# signpost history mode=%s start=%s threads=%u churn_threads=%u watched_keys=%u rounds=%u ops_per_thread=%zu seed=%llu\n",
            mode_name(run), run->start_empty ? "empty" : "full", run->threads, run->churn_threads, run->watched_count, ROUNDS,
            run->ops_per_thread, (unsigned long long)run->seed);
    for (uint32_t w = 0; w < ROUNDS * run->watched_count; w++) {
        const key_bytes_t *key = &run->watched_keys[w];
        char               hex[2 * sizeof key->bytes + 1];
        for (unsigned b = 0; b < key->len; b++) sprintf(hex + 2 * b, "%02x", key->bytes[b]);
        hex[2 * key->len] = 0;
        fprintf(out, "key\t%u\t%s\n", w, hex);
    }
    for (unsigned client = 0; client <= run->threads; client++) {
        const history_t *history = &run->histories[client];
        for (size_t i = 0; i < history->count; i++) {
            const history_entry_t *entry = &history->entries[i];
            fprintf(out, "%u\t%s\t%u\t%llu\t%u\t%llu\t%lld\t%lld\n", client, op_names[entry->op], entry->watched,
                    (unsigned long long)entry->input, entry->result, (unsigned long long)entry->output,
                    (long long)entry->call, (long long)entry->ret);
        }
        written += history->count;
    }
    return written;
}

/* the tree and every record (string mode): watched ones from their threads' lists, background ones still in the tree from a scan */
static void free_everything(run_t *run)
{
    size_t    capacity = (size_t)REGIONS * GRID + (size_t)ROUNDS * run->watched_count, count = 0;
    uint64_t *values   = malloc(capacity * sizeof *values);
    if (run->string_mode) count = sp_scan(run->tree, "", 0, values, capacity);
    sp_free(run->tree);
    ebr_quiesce();                                          /* retired records are freed (or poisoned) first */
    for (size_t i = 0; i < count; i++)
        if (!(values[i] & 1)) free_record(values[i]);
    for (unsigned c = 0; c < run->threads; c++) {
        for (size_t i = 0; i < run->watched_record_count[c]; i++) free(run->watched_records[c][i]);
        free(run->watched_records[c]);
    }
    for (unsigned c = 0; c <= run->threads; c++) free(run->histories[c].entries);
    free(values);
    free(run->watched_keys);
    free(run->sorted);
}

/* a run that has not finished after --time-limit-s is stuck: a lost wakeup, a livelock, a loop in the tree */
static void time_limit_reached(int signal_number)
{
    (void)signal_number;
    static const char message[] = "history_recorder: FAIL time limit reached: the run hangs\n";
    if (write(2, message, sizeof message - 1) < 0) {}
    _exit(124);
}

static void usage(void)
{
    fprintf(stderr, "usage: history_recorder [--mode u64|string|hard] [--threads N] [--churn-threads N] [--watched-keys N (per round)]\n"
                    "                        [--start full|empty] [--ops N (per thread)] [--warm-up-ms N] [--time-limit-s N] [--seed N] --out FILE\n");
    exit(2);
}

int main(int argc, char **argv)
{
    run_t       run    = {.threads = 8, .churn_threads = 4, .watched_count = 256, .ops_per_thread = 100000, .warm_up_ms = 200, .seed = 1};
    const char *output = NULL;
    unsigned    time_limit_s = 120;
    for (int i = 1; i < argc; i++) {
        const char *option = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        if (!value) usage();
        if      (!strcmp(option, "--mode"))          run.string_mode = strcmp(value, "u64") != 0, run.hard_keys = !strcmp(value, "hard");
        else if (!strcmp(option, "--threads"))       run.threads = (unsigned)atoi(value);
        else if (!strcmp(option, "--churn-threads")) run.churn_threads = (unsigned)atoi(value);
        else if (!strcmp(option, "--watched-keys"))  run.watched_count = (unsigned)atoi(value);
        else if (!strcmp(option, "--ops"))           run.ops_per_thread = (size_t)atoll(value);
        else if (!strcmp(option, "--start"))         run.start_empty = !strcmp(value, "empty");
        else if (!strcmp(option, "--warm-up-ms"))    run.warm_up_ms = (unsigned)atoi(value);
        else if (!strcmp(option, "--time-limit-s"))  time_limit_s = (unsigned)atoi(value);
        else if (!strcmp(option, "--seed"))          run.seed = (uint64_t)atoll(value);
        else if (!strcmp(option, "--out"))           output = value;
        else usage();
        i++;
    }
    if (!output || !run.threads || run.threads + run.churn_threads > 64 || !run.watched_count ||
        run.watched_count > REGIONS * (GRID / 2) || run.ops_per_thread < ROUNDS) usage();

    signal(SIGALRM, time_limit_reached);
    alarm(time_limit_s);
    run.tree = sp_new(run.string_mode ? record_key : NULL, NULL);
    choose_watched_keys(&run);
    for (unsigned c = 0; c < run.threads; c++)
        if (run.string_mode) run.watched_records[c] = malloc(run.ops_per_thread * sizeof(record_t *));

    if (run.start_empty) run.warm_up_ms = 0;
    else
        for (unsigned region = 0; region < REGIONS; region++)
            for (unsigned j = 0; j < GRID; j++) put_background(&run, region, j);

    /* the recording threads finish on their own; the churn threads run until they have */
    pthread_t  handles[64];
    test_thr_t arguments[64];
    unsigned   total = run.threads + run.churn_threads;
    for (unsigned i = 0; i < total; i++) {
        arguments[i] = (test_thr_t){thread_main, &run, (int)i};
        if (pthread_create(&handles[i], NULL, test_thr_main, &arguments[i])) { perror("pthread_create"); return 2; }
    }
    __atomic_store_n(&run.start, 1, __ATOMIC_RELEASE);
    struct timespec warm_up = {run.warm_up_ms / 1000, (long)(run.warm_up_ms % 1000) * 1000000};
    nanosleep(&warm_up, NULL);
    int64_t started = now_ns();
    __atomic_store_n(&run.record, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < run.threads; i++) pthread_join(handles[i], NULL);
    __atomic_store_n(&run.stop, 1, __ATOMIC_RELAXED);
    for (unsigned i = run.threads; i < total; i++) pthread_join(handles[i], NULL);
    double seconds = (double)(now_ns() - started) / 1e9;

    size_t final_reads = (size_t)ROUNDS * run.watched_count;
    for (uint32_t w = 0; w < final_reads; w++) run_operation(&run, run.threads, 0, w, OP_GET);

    char       error[200];
    sp_stats_t stats;
    if (sp_check(run.tree, &stats, error, sizeof error)) CHECK(0, "sp_check: %s", error);

    FILE *out = fopen(output, "w");
    if (!out) { perror(output); return 2; }
    size_t entries = write_history(&run, out);
    fclose(out);
    printf("%s: %zu recorded operations on %zu keys in %.2f s (%zu scans, %.1f values each), %u churn windows (with the warm-up), "
           "%zu keys, height %u, %zu leaves and %zu internal nodes unlinked\n",
           mode_name(&run), entries, final_reads, seconds, run.scans,
           run.scans ? (double)run.scan_values / (double)run.scans : 0.0, run.churn_rounds, stats.keys, stats.height, stats.unlinked,
           stats.unlinked_inner);

    free_everything(&run);
    return TEST_DONE();
}
