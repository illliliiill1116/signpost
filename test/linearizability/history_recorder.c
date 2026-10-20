/*
 * history_recorder.c -- runs concurrent get / put / delete against one tree and writes down every operation
 * on a set of watched keys: who called it, what it asked, what it got back, and when it was called and
 * when it returned. The checker in checker/ (Porcupine) then decides whether some order of those
 * operations, each taking effect at one moment between its call and its return, explains every result:
 * whether the tree is linearizable. README.md has the whole picture.
 *
 *   watched keys   a few hundred keys (--watched-keys), spread over the key space; --threads threads run
 *                  random gets, puts and deletes on them, and only these operations are recorded
 *   background     every region of the key space is filled with keys first, so the tree has thousands of
 *                  leaves and zloc builds its tables; --churn-threads threads then insert and delete whole
 *                  windows of them, many right around the watched keys, so the leaves under the recorded
 *                  operations keep splitting, shifting and being unlinked. They run alone for --warm-up-ms
 *                  first, so that recording starts on a tree already being reshaped. These are not
 *                  recorded: keys are independent of each other, so linearizability is decided key by key.
 *
 * The run goes through ROUNDS rounds, each on its own watched keys (the same gaps between background keys,
 * one offset further on), so that no key's history grows long: the checker's search keeps a set of
 * operations per state it has seen, which costs about n * n / 8 bytes for n operations on one key. A
 * thread moves to the next round's keys on its own, after its share of operations.
 *
 * Every put of a watched key writes a value no other put writes, so a value read back names the put it
 * came from. In --mode string the value is a record holding its key (key_of); the record of a watched key
 * is never freed while the tree is alive: sp_retire's free function overwrites its key bytes instead, so a
 * value read back stays unique, and a tree that still reads a retired record sees a wrong key and gives a
 * wrong answer the checker can catch. Background records are freed for real (asan / tsan builds see them).
 *
 * At the end the main thread reads every watched key of every round once more (recorded as one more client) and runs
 * sp_check on the tree.
 *
 * Output, one operation per line (tab separated), after a header line starting with '#':
 *     client  operation  key  input  result  output  call  return
 * operation is get, put or delete; key is the key's bytes in hex; input is put's value (else 0); result is
 * 1 found / inserted / removed, 0 not found / updated / not present; output is get's value, the value a put
 * replaced or a delete removed (else 0); call and return are CLOCK_MONOTONIC nanoseconds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "tree/tree.h"
#include "test.h"

#define REGIONS      64            /* the key space: REGIONS regions of GRID background keys each */
#define GRID         2048
#define SPACING      64            /* background key j of a region sits at offset j * SPACING ... */
#define ROUNDS       (SPACING - 1) /* ... and round r's watched keys at offset j * SPACING + 1 + r, between two of them */
#define WINDOW       96            /* background keys a churn thread inserts or deletes in one go */

enum { OP_GET, OP_PUT, OP_DELETE };
static const char *const op_names[] = {"get", "put", "delete"};

typedef struct {
    int64_t  call, ret;
    uint64_t input, output;
    uint32_t watched;              /* index into the watched keys: round * watched_count + key */
    uint8_t  op, result;
} history_entry_t;

typedef struct {
    uint8_t len;
    uint8_t bytes[63];
} key_bytes_t;

/* a record of a tree with key_of (--mode string) */
typedef struct {
    uint16_t len;
    uint8_t  watched;              /* 1: retired by poisoning, freed at the end; 0: retired by free() */
    uint8_t  key[];
} record_t;

typedef struct {
    sp_t            *tree;
    int              string_mode;
    unsigned         threads, churn_threads, watched_count;   /* watched keys per round */
    size_t           ops_per_thread;
    uint64_t         seed;
    key_bytes_t     *watched_keys; /* ROUNDS * watched_count */
    history_entry_t *history;      /* threads * ops_per_thread, then ROUNDS * watched_count final reads */
    record_t       **watched_records[64];   /* per recording thread: every watched record it made */
    size_t           watched_record_count[64];
    unsigned         warm_up_ms;
    int              start, record, stop;   /* churn starts, recording starts, churn stops */
    unsigned         churn_rounds;
} run_t;

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static uint64_t next_random(uint64_t *state)
{
    *state ^= *state << 13; *state ^= *state >> 7; *state ^= *state << 17;
    return *state;
}

/* the key at `offset` in `region`: 8 bytes big-endian (u64), or a URL-like string with a long shared prefix */
static void make_key(const run_t *run, unsigned region, unsigned offset, key_bytes_t *key)
{
    if (run->string_mode) {
        key->len = (uint8_t)snprintf((char *)key->bytes, sizeof key->bytes, "https://example.com/tenant/%02u/item/%06u", region, offset);
        return;
    }
    uint64_t value = (uint64_t)region << 32 | offset;
    for (int i = 0; i < 8; i++) key->bytes[i] = (uint8_t)(value >> (56 - 8 * i));
    key->len = 8;
}

static sp_key_ref record_key(uint64_t value, void *context)
{
    (void)context;
    const record_t *record = (const record_t *)(uintptr_t)value;
    return (sp_key_ref){record->key, record->len};
}

static uint64_t make_record(const key_bytes_t *key, int watched)
{
    record_t *record = malloc(sizeof *record + key->len);
    record->len = key->len;
    record->watched = (uint8_t)watched;
    memcpy(record->key, key->bytes, key->len);
    return (uint64_t)(uintptr_t)record;
}

static void free_record(uint64_t value) { free((void *)(uintptr_t)value); }

/* a watched record no operation can read any more: its key is overwritten, its memory kept until the end */
static void poison_record(uint64_t value)
{
    record_t *record = (record_t *)(uintptr_t)value;
    memset(record->key, 0xEE, record->len);
}

static void retire(run_t *run, uint64_t value, int watched)
{
    if (run->string_mode) sp_retire(run->tree, value, watched ? poison_record : free_record);
}

/* the background slot j a watched key sits right after, in region w % REGIONS: the watched keys of a region evenly spaced */
static unsigned watched_slot(const run_t *run, uint32_t w)
{
    unsigned per_region = (run->watched_count + REGIONS - 1) / REGIONS;
    return (unsigned)((w / REGIONS + 0.5) * GRID / per_region);
}

static void wait_for(int *flag)
{
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) SP_CPU_RELAX();
}

/* ---- the recorded operations ---- */

static void run_operation(run_t *run, unsigned client, uint64_t serial, uint32_t watched, int op, history_entry_t *entry)
{
    const key_bytes_t *key   = &run->watched_keys[watched];
    uint64_t           value = 0, output = 0;
    if (op == OP_PUT) {
        if (run->string_mode) {
            value = make_record(key, 1);
            run->watched_records[client][run->watched_record_count[client]++] = (record_t *)(uintptr_t)value;
        } else {
            value = (uint64_t)(client + 1) << 40 | serial;   /* no other put writes this value */
        }
    }
    int64_t call = now_ns();
    int     result;
    switch (op) {
    case OP_GET:    result = sp_get(run->tree, key->bytes, key->len, &output); break;
    case OP_PUT:    result = sp_put(run->tree, key->bytes, key->len, value, &output); break;
    default:        result = sp_del(run->tree, key->bytes, key->len, &output); break;
    }
    int64_t ret = now_ns();
    CHECK(result == 0 || result == 1, "%s returned %d", op_names[op], result);
    if (op == OP_PUT && result == 1) output = 0;           /* an insert replaced nothing */
    if (op == OP_DELETE && result == 0) output = 0;
    if (op == OP_GET && result == 0) output = 0;
    if ((op == OP_PUT && result == 0) || (op == OP_DELETE && result == 1)) retire(run, output, 1);
    *entry = (history_entry_t){.call = call, .ret = ret, .input = value, .output = output,
                               .watched = watched, .op = (uint8_t)op, .result = (uint8_t)result};
}

static void recording_thread(run_t *run, unsigned client)
{
    uint64_t         random_state = run->seed * 0x9E3779B97F4A7C15ull + client + 1;
    history_entry_t *history      = run->history + (size_t)client * run->ops_per_thread;
    wait_for(&run->record);
    for (size_t i = 0; i < run->ops_per_thread; i++) {
        uint32_t round   = (uint32_t)(i * ROUNDS / run->ops_per_thread);
        uint32_t watched = round * run->watched_count + (uint32_t)(next_random(&random_state) % run->watched_count);
        unsigned roll    = (unsigned)(next_random(&random_state) % 100);
        int      op      = roll < 40 ? OP_GET : roll < 75 ? OP_PUT : OP_DELETE;
        run_operation(run, client, i, watched, op, &history[i]);
    }
}

/* ---- the background ---- */

static void put_background(run_t *run, unsigned region, unsigned j)
{
    key_bytes_t key;
    make_key(run, region, j * SPACING, &key);
    uint64_t value = run->string_mode ? make_record(&key, 0) : (uint64_t)region << 32 | j;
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

/* a window of background keys inserted or deleted as a whole, half the time right around a watched key */
static void churn_thread(run_t *run, unsigned index)
{
    uint64_t random_state = run->seed * 0xD1B54A32D192ED03ull + index + 1;
    unsigned rounds       = 0;
    wait_for(&run->start);
    while (!__atomic_load_n(&run->stop, __ATOMIC_RELAXED)) {
        unsigned region, center;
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

static void choose_watched_keys(run_t *run)
{
    run->watched_keys = calloc((size_t)ROUNDS * run->watched_count, sizeof *run->watched_keys);
    for (unsigned r = 0; r < ROUNDS; r++)
        for (unsigned w = 0; w < run->watched_count; w++)
            make_key(run, w % REGIONS, watched_slot(run, w) * SPACING + 1 + r, &run->watched_keys[r * run->watched_count + w]);
}

static void write_history(const run_t *run, FILE *out, size_t entries)
{
    fprintf(out, "# signpost history mode=%s threads=%u churn_threads=%u watched_keys=%u rounds=%u ops_per_thread=%zu seed=%llu\n",
            run->string_mode ? "string" : "u64", run->threads, run->churn_threads, run->watched_count, ROUNDS,
            run->ops_per_thread, (unsigned long long)run->seed);
    for (size_t i = 0; i < entries; i++) {
        const history_entry_t *entry  = &run->history[i];
        const key_bytes_t     *key    = &run->watched_keys[entry->watched];
        unsigned               client = i < (size_t)run->threads * run->ops_per_thread ? (unsigned)(i / run->ops_per_thread) : run->threads;
        char                   hex[2 * sizeof key->bytes + 1];
        for (unsigned b = 0; b < key->len; b++) sprintf(hex + 2 * b, "%02x", key->bytes[b]);
        fprintf(out, "%u\t%s\t%s\t%llu\t%u\t%llu\t%lld\t%lld\n", client, op_names[entry->op], hex,
                (unsigned long long)entry->input, entry->result, (unsigned long long)entry->output,
                (long long)entry->call, (long long)entry->ret);
    }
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
        if (!((record_t *)(uintptr_t)values[i])->watched) free_record(values[i]);
    for (unsigned c = 0; c < run->threads; c++) {
        for (size_t i = 0; i < run->watched_record_count[c]; i++) free(run->watched_records[c][i]);
        free(run->watched_records[c]);
    }
    free(values);
    free(run->history);
    free(run->watched_keys);
}

static void usage(void)
{
    fprintf(stderr, "usage: history_recorder [--mode u64|string] [--threads N] [--churn-threads N] [--watched-keys N (per round)]\n"
                    "                        [--ops N (per thread)] [--warm-up-ms N] [--seed N] --out FILE\n");
    exit(2);
}

int main(int argc, char **argv)
{
    run_t       run    = {.threads = 8, .churn_threads = 4, .watched_count = 256, .ops_per_thread = 100000, .warm_up_ms = 200, .seed = 1};
    const char *output = NULL;
    for (int i = 1; i < argc; i++) {
        const char *option = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        if (!value) usage();
        if      (!strcmp(option, "--mode"))          run.string_mode = !strcmp(value, "string");
        else if (!strcmp(option, "--threads"))       run.threads = (unsigned)atoi(value);
        else if (!strcmp(option, "--churn-threads")) run.churn_threads = (unsigned)atoi(value);
        else if (!strcmp(option, "--watched-keys"))  run.watched_count = (unsigned)atoi(value);
        else if (!strcmp(option, "--ops"))           run.ops_per_thread = (size_t)atoll(value);
        else if (!strcmp(option, "--warm-up-ms"))    run.warm_up_ms = (unsigned)atoi(value);
        else if (!strcmp(option, "--seed"))          run.seed = (uint64_t)atoll(value);
        else if (!strcmp(option, "--out"))           output = value;
        else usage();
        i++;
    }
    if (!output || !run.threads || run.threads + run.churn_threads > 64 || !run.watched_count ||
        run.watched_count > REGIONS * (GRID / 2) || run.ops_per_thread < ROUNDS) usage();

    run.tree = sp_new(run.string_mode ? record_key : NULL, NULL);
    choose_watched_keys(&run);
    size_t final_reads = (size_t)ROUNDS * run.watched_count, entries = (size_t)run.threads * run.ops_per_thread + final_reads;
    run.history    = malloc(entries * sizeof *run.history);
    for (unsigned c = 0; c < run.threads; c++)
        if (run.string_mode) run.watched_records[c] = malloc(run.ops_per_thread * sizeof(record_t *));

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

    history_entry_t *last = run.history + (size_t)run.threads * run.ops_per_thread;
    for (uint32_t w = 0; w < final_reads; w++) run_operation(&run, run.threads, 0, w, OP_GET, &last[w]);

    char       error[200];
    sp_stats_t stats;
    if (sp_check(run.tree, &stats, error, sizeof error)) CHECK(0, "sp_check: %s", error);

    FILE *out = fopen(output, "w");
    if (!out) { perror(output); return 2; }
    write_history(&run, out, entries);
    fclose(out);
    printf("%s: %zu recorded operations on %zu keys in %.2f s, %u churn windows (with the warm-up), %zu keys, height %u, %zu leaves unlinked\n",
           run.string_mode ? "string" : "u64", entries, final_reads, seconds, run.churn_rounds, stats.keys,
           stats.height, stats.unlinked);

    free_everything(&run);
    return TEST_DONE();
}
