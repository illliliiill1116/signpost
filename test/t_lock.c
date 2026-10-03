/* L1: version lock -- semantics single-threaded, then the three guarantees under contention */
#include <stdint.h>
#include "base/lock.h"
#include "test.h"

/* ---- single thread: the state machine ---- */
static void test_semantics(void)
{
    vlock_t l = 0;
    uint64_t v = vl_load(&l);
    CHECK(v == 0);
    CHECK(vl_valid(&l, v));

    /* upgrade succeeds once, on the exact version */
    CHECK(vl_upgrade(&l, v));
    CHECK(l == 1, "locked word is %lu", (unsigned long)l);
    CHECK(!vl_valid(&l, v), "reader that started before the lock must fail");
    CHECK(!vl_upgrade(&l, v), "second upgrade of the same version must fail");
    CHECK(!vl_valid(&l, vl_load(&l)), "a locked version is never valid");

    vl_unlock(&l);
    CHECK(l == 2, "unlock bumps the version: %lu", (unsigned long)l);
    CHECK(!vl_valid(&l, v), "reader that started before the write must fail");
    CHECK(!vl_upgrade(&l, v), "stale version cannot upgrade");

    v = vl_load(&l);
    CHECK(vl_valid(&l, v));
    CHECK(vl_upgrade(&l, v));
    vl_unlock(&l);

    /* blind lock */
    vl_lock(&l);
    CHECK(l & VL_WRITER);
    vl_unlock(&l);
    CHECK(l == 6, "after 3 lock/unlock pairs: %lu", (unsigned long)l);

    /* abort restores the version: a reader that started before still validates, an upgrade still works */
    vlock_t a = 10;
    uint64_t va = vl_load(&a);
    CHECK(vl_upgrade(&a, va));
    vl_abort(&a, va);
    CHECK(a == 10 && vl_valid(&a, va), "abort must not bump the version");
    CHECK(vl_upgrade(&a, va));
    vl_unlock(&a);
    CHECK(a == 12 && !vl_valid(&a, va));

    /* a locked word cannot be upgraded */
    vl_lock(&l);
    CHECK(!vl_upgrade(&l, l));
    vl_unlock(&l);
}

/* ---- contention ---- */
typedef struct {
    vlock_t  ctrl;
    /* protected fields, always accessed relaxed; invariant when unlocked: a == b == c */
    uint64_t a, b, c;
    uint64_t counter;     /* incremented with a plain read-modify-write under the lock */
} shared_t;

#define ITERS 200000

/* mutual exclusion: the lost-update counter is exact only if the lock excludes */
static void mutex_worker(void *p, int idx)
{
    shared_t *s = p;
    for (int i = 0; i < ITERS; i++) {
        if ((i + idx) & 1) {
            vl_lock(&s->ctrl);
        } else {                       /* the optimistic route: read a version, then upgrade it */
            for (;;) {
                uint64_t v = vl_load(&s->ctrl);
                if (vl_upgrade(&s->ctrl, v)) break;
                vl_wait(&s->ctrl);
            }
        }
        SP_WR(s->counter, SP_RD(s->counter) + 1);
        vl_unlock(&s->ctrl);
    }
}

/*
 * seqlock: one writer thread keeps a==b==c while moving forward; readers must
 * never see a validated snapshot where they differ. This is the check that
 * catches missing fences on weakly ordered CPUs, and (under tsan) races.
 */
static void seq_worker(void *p, int idx)
{
    shared_t *s = p;
    if (idx == 0) {
        for (uint64_t i = 1; i <= ITERS; i++) {
            vl_lock(&s->ctrl);
            SP_WR(s->a, i);
            SP_WR(s->b, i);
            SP_WR(s->c, i);
            vl_unlock(&s->ctrl);
        }
        return;
    }
    uint64_t last = 0;
    for (long n = 0; last < ITERS; n++) {
        uint64_t v = vl_load(&s->ctrl);
        if (v & VL_WRITER) { SP_CPU_RELAX(); continue; }
        uint64_t a = SP_RD(s->a), b = SP_RD(s->b), c = SP_RD(s->c);
        if (!vl_valid(&s->ctrl, v)) continue;
        CHECK(a == b && b == c, "torn snapshot %lu %lu %lu", (unsigned long)a, (unsigned long)b, (unsigned long)c);
        CHECK(a >= last, "snapshot went backwards: %lu after %lu", (unsigned long)a, (unsigned long)last);
        last = a;
    }
}

/* the version counts exactly one step per unlock, so validation cannot ABA */
static void test_version_count(shared_t *s, uint64_t locks)
{
    CHECK(s->ctrl == 2 * locks, "word %lu after %lu locks", (unsigned long)s->ctrl, (unsigned long)locks);
}

#define THREADS 8

int main(void)
{
    test_semantics();

    static shared_t s;
    test_parallel(THREADS, mutex_worker, &s);
    CHECK(s.counter == (uint64_t)THREADS * ITERS, "counter %lu", (unsigned long)s.counter);
    test_version_count(&s, (uint64_t)THREADS * ITERS);

    static shared_t q;
    test_parallel(THREADS, seq_worker, &q);
    test_version_count(&q, ITERS);

    return TEST_DONE();
}
