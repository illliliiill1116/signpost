/*
 * L5: arena and epoch-based reclamation, without the tree.
 *
 *   arena     a released node comes back, with its version intact
 *   index     node numbers: round trip, uniqueness, garbage numbers give NULL
 *   retire    a retired node returns to the arena after a quiescent point
 *   pinned    while one thread sits inside an operation, nothing retired after
 *             it entered may be freed, however many scans run
 *   stress    threads alloc/retire at full speed; once all exited and the
 *             system is quiet, every node is back (no leak, no double free)
 *   nest      pins nest, and operations inside a pin leave it held
 *   records   sp_retire's functions run only outside any operation, however the
 *             retires and reclaims interleave with operations and pins
 */
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include "mem/mem.h"
#include "test.h"

static size_t live_now(void) { mem_stats_t s; mem_stats(&s); return s.live; }

static void test_arena(void)
{
    size_t base = live_now();
    node_t *n = node_alloc();
    CHECK(n->level == SP_LEVEL_DEAD && n->num == 0 && n->next == NULL && !(n->ctrl & VL_WRITER));
    CHECK(live_now() == base + 1);
    vl_lock(&n->ctrl);
    vl_unlock(&n->ctrl);
    uint64_t v = n->ctrl;
    node_release(n);
    CHECK(live_now() == base);
    node_t *m = node_alloc();
    CHECK(m == n, "the thread cache should hand the same node back");
    CHECK(m->ctrl == v, "recycling must not reset the version word");
    node_release(m);

    /* a burst larger than the thread cache and one chunk */
    enum { K = 5000 };
    node_t **a = malloc(K * sizeof *a);
    for (int i = 0; i < K; i++) { a[i] = node_alloc(); CHECK(a[i]->level == SP_LEVEL_DEAD); }
    for (int i = 0; i < K; i++) for (int j = i + 1; j < i + 3 && j < K; j++) CHECK(a[i] != a[j]);
    CHECK(live_now() == base + K);
    for (int i = 0; i < K; i++) node_release(a[i]);
    CHECK(live_now() == base);
    free(a);
}

static void test_index(void)
{
    /* enough nodes to span several chunks */
    size_t cnt = 3 * MEM_CHUNK_NODES + 17;
    node_t **a = malloc(cnt * sizeof *a);
    uint32_t *idx = malloc(cnt * sizeof *idx);
    for (size_t i = 0; i < cnt; i++) {
        a[i] = node_alloc();
        CHECK(((uintptr_t)a[i] & (SP_CACHE_LINE - 1)) == 0, "node not cache-line aligned");
        idx[i] = node_index(a[i]);
        CHECK(idx[i] != 0 && idx[i] < ((uint64_t)1 << SP_ARENA_BITS), "index %u out of range", idx[i]);
        CHECK(node_from_index(idx[i]) == a[i], "round trip failed for node %zu", i);
    }
    for (size_t i = 0; i < cnt; i++)                      /* distinct nodes get distinct numbers */
        for (size_t j = i + 1; j < i + 5 && j < cnt; j++) CHECK(idx[i] != idx[j]);
    for (size_t i = 0; i + MEM_CHUNK_NODES < cnt; i += 7) CHECK(idx[i] != idx[i + MEM_CHUNK_NODES]);

    /* numbers that name nothing */
    CHECK(node_from_index(0) == NULL, "0 means no node");
    CHECK(node_from_index(MEM_CHUNK_NODES) == NULL, "slot 0 of a chunk is the header, not a node");
    CHECK(node_from_index(~0ull) == NULL && node_from_index((uint64_t)1 << 40) == NULL, "garbage");
    mem_stats_t st;
    mem_stats(&st);
    {   /* past the last chunk, inside the reserved range: readable, all zeros (a node no tree owns) */
        node_t *past = node_from_index((uint64_t)mem_nchunks * MEM_CHUNK_NODES + 1);
        CHECK(past && past->owner == 0 && past->level == 0 && past->ctrl == 0, "first number past the last chunk");
        CHECK(node_from_index(((uint64_t)1 << SP_ARENA_BITS) - 1) != NULL, "the last number of the range");
        CHECK(node_from_index((uint64_t)1 << SP_ARENA_BITS) == NULL, "past the range");
    }

    /* every carved node is reachable by number, and mem_node_at agrees */
    for (size_t i = 0; i < st.carved; i += 13) {
        node_t *n = mem_node_at(i);
        CHECK(n && node_from_index(node_index(n)) == n, "carved node %zu", i);
    }
    for (size_t i = 0; i < cnt; i++) node_release(a[i]);
    free(a); free(idx);
}

static void test_retire(void)
{
    size_t base = live_now();
    node_t *n = node_alloc();
    ebr_enter();
    node_retire(n);
    ebr_exit();
    ebr_quiesce();
    CHECK(live_now() == base, "retired node not reclaimed at a quiescent point: live=%zu base=%zu", live_now(), base);
}

static volatile int pin_ready, pin_release;

static void *pinned(void *arg)
{
    (void)arg;
    ebr_enter();
    __atomic_store_n(&pin_ready, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&pin_release, __ATOMIC_SEQ_CST)) sched_yield();
    ebr_exit();
    return NULL;
}

static int g_freed;
static void count_free(void *p) { (void)p; __atomic_fetch_add(&g_freed, 1, __ATOMIC_RELAXED); }

/* non-node garbage (hint tables) is held back by a pinned reader too */
static void test_garbage(void)
{
    g_freed = 0;
    pthread_t th;
    __atomic_store_n(&pin_ready, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&pin_release, 0, __ATOMIC_SEQ_CST);
    pthread_create(&th, NULL, pinned, NULL);
    while (!__atomic_load_n(&pin_ready, __ATOMIC_SEQ_CST)) sched_yield();
    enum { K = 10 * SP_EBR_SCAN };
    for (int i = 0; i < K; i++) ebr_retire(NULL, count_free);
    ebr_quiesce();
    CHECK(__atomic_load_n(&g_freed, __ATOMIC_RELAXED) == 0, "%d garbage items freed under a pinned reader", g_freed);
    __atomic_store_n(&pin_release, 1, __ATOMIC_SEQ_CST);
    pthread_join(th, NULL);
    ebr_quiesce();
    CHECK(g_freed == K, "after the reader left: %d of %d freed", g_freed, K);
}

static void test_pinned(void)
{
    size_t base = live_now();
    pthread_t th;
    __atomic_store_n(&pin_ready, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&pin_release, 0, __ATOMIC_SEQ_CST);
    pthread_create(&th, NULL, pinned, NULL);
    while (!__atomic_load_n(&pin_ready, __ATOMIC_SEQ_CST)) sched_yield();

    enum { K = 20 * SP_EBR_SCAN };                     /* many scans */
    for (int i = 0; i < K; i++) {
        node_t *n = node_alloc();
        ebr_enter();
        node_retire(n);
        ebr_exit();
    }
    ebr_quiesce();                                     /* cannot help: the pinned thread is still inside */
    CHECK(live_now() == base + K, "freed %zu nodes under a pinned reader", base + K - live_now());

    __atomic_store_n(&pin_release, 1, __ATOMIC_SEQ_CST);
    pthread_join(th, NULL);
    ebr_quiesce();
    CHECK(live_now() == base, "after the reader left: live=%zu base=%zu", live_now(), base);
}

static void stress_worker(void *arg, int tid)
{
    (void)arg;
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(tid + 1);
    node_t *held[16] = {0};
    for (int i = 0; i < 30000; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        unsigned j = s % 16;
        if (held[j]) {
            ebr_enter();
            node_retire(held[j]);
            ebr_exit();
            held[j] = NULL;
        } else {
            held[j] = node_alloc();
        }
    }
    for (int j = 0; j < 16; j++) if (held[j]) node_release(held[j]);
}

static void test_stress(void)
{
    size_t base = live_now();
    test_parallel(8, stress_worker, NULL);
    ebr_quiesce();
    CHECK(live_now() == base, "leak: live=%zu base=%zu", live_now(), base);
}

static void test_nest(void)
{
    ebr_pin();
    ebr_pin();
    ebr_enter();
    CHECK(ebr_my_slot->state & 1);
    ebr_exit();
    CHECK(ebr_my_slot->state & 1, "an operation inside a pin left it");
    ebr_unpin();
    CHECK(ebr_my_slot->state & 1, "an inner unpin left the outer pin");
    ebr_unpin();
    CHECK(ebr_my_slot->state == 0 && !(ebr_attn & EBR_PINNED));
}

static int g_vals, g_vals_inside;
static void count_val(uint64_t v)
{
    (void)v;
    __atomic_fetch_add(&g_vals, 1, __ATOMIC_RELAXED);
    if (ebr_inside()) __atomic_fetch_add(&g_vals_inside, 1, __ATOMIC_RELAXED);
}

static void records_worker(void *arg, int tid)
{
    (void)arg;
    uint64_t s = 0x2545F4914F6CDD1Dull * (uint64_t)(tid + 1);
    for (int i = 0; i < 20000; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        int pinned = s & 1;
        if (pinned) ebr_pin();                         /* a pin around the operation */
        ebr_enter();
        node_retire(node_alloc());                     /* reclaims run in here */
        if (s & 2) ebr_retire_val(i, count_val);
        ebr_exit();
        if (s & 4) ebr_retire_val(i, count_val);
        if (pinned) ebr_unpin();
    }
}

static void test_records(void)
{
    g_vals = g_vals_inside = 0;
    size_t base = live_now();
    test_parallel(8, records_worker, NULL);
    ebr_quiesce();
    CHECK(g_vals_inside == 0, "%d of sp_retire's functions ran inside an operation", g_vals_inside);
    int want = 0;
    for (int tid = 0; tid < 8; tid++) {
        uint64_t s = 0x2545F4914F6CDD1Dull * (uint64_t)(tid + 1);
        for (int i = 0; i < 20000; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            want += !!(s & 2) + !!(s & 4);
        }
    }
    CHECK(g_vals == want, "%d of %d records freed", g_vals, want);
    CHECK(live_now() == base, "leak: live=%zu base=%zu", live_now(), base);
}

int main(void)
{
    printf("SP_NODE_SIZE=%d\n", SP_NODE_SIZE);
    test_arena();
    test_index();
    test_retire();
    test_garbage();
    test_pinned();
    test_stress();
    test_nest();
    test_records();
    mem_stats_t s; mem_stats(&s);
    printf("carved=%zu live=%zu\n", s.carved, s.live);
    return TEST_DONE();
}
