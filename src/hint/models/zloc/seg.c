/* seg.c -- segments (seg.h): built from a bucket's fit, the landing through one, freeing */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"
#if (defined(__AVX512F__) || defined(__AVX2__)) && !defined(__SANITIZE_THREAD__)
#include <immintrin.h>
#endif

/* ---- reading ---- */

static inline uint32_t seg_min(uint32_t a, uint32_t b) { return a < b ? a : b; }

/* the route key of bottom slot `slot` (its bytes are written before the slot is: acquire) */
static inline sp_key_t seg_key(const zloc_seg_t *seg, uint32_t slot)
{
    uint32_t off = SP_RD_ACQ(seg->key_off[slot]);
    return sp_key_from_bytes(seg->arena + off, SP_RD(seg->key_len[slot]));
}

/*
 * Which of a node's 16 heads are below kh (lt) and equal to it (eq), bit i for head i. Vector loads are
 * plain loads: a benign race with a writer's relaxed stores, discarded unless the version holds; so the
 * ThreadSanitizer build reads them one by one, as words.
 */
static inline void seg_cmp(const uint64_t *heads, uint64_t kh, uint32_t *lt, uint32_t *eq)
{
#if defined(__AVX512F__) && !defined(__SANITIZE_THREAD__)
    __m512i key = _mm512_set1_epi64((long long)kh);
    __m512i a = _mm512_load_si512((const void *)heads), b = _mm512_load_si512((const void *)(heads + 8));
    *lt = (uint32_t)_mm512_cmplt_epu64_mask(a, key) | (uint32_t)_mm512_cmplt_epu64_mask(b, key) << 8;
    *eq = (uint32_t)_mm512_cmpeq_epu64_mask(a, key) | (uint32_t)_mm512_cmpeq_epu64_mask(b, key) << 8;
#elif defined(__AVX2__) && !defined(__SANITIZE_THREAD__)
    const __m256i bias = _mm256_set1_epi64x((long long)0x8000000000000000ull);   /* unsigned order by signed compares */
    __m256i key = _mm256_xor_si256(_mm256_set1_epi64x((long long)kh), bias);
    uint32_t l = 0, e = 0;
    for (int g = 0; g < 4; g++) {
        __m256i h = _mm256_xor_si256(_mm256_load_si256((const __m256i *)(heads + 4 * g)), bias);
        l |= (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(key, h))) << (4 * g);
        e |= (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(key, h))) << (4 * g);
    }
    *lt = l;
    *eq = e;
#else
    uint32_t l = 0, e = 0;
    for (int i = 0; i < ZLOC_SEG_F; i++) {                  /* no branches: a mask bit for each */
        uint64_t h = SP_RD(heads[i]);
        l |= (uint32_t)(h < kh) << i;
        e |= (uint32_t)(h == kh) << i;
    }
    *lt = l;
    *eq = e;
#endif
}

/* equal heads (rare): how many of the entries `eq` (of the node whose first entry is `first` on level k) have route keys <= key */
static __attribute__((noinline)) uint32_t seg_ties(const zloc_seg_t *seg, unsigned k, uint64_t first, uint32_t eq, sp_key_t key)
{
    uint32_t c = 0;
    for (; eq; eq &= eq - 1, c++) {
        uint64_t entry = first + (uint64_t)__builtin_ctz(eq);
        if (!sp_key_le(seg_key(seg, (uint32_t)(entry << (4 * k))), key)) break;   /* entry e of level k: bottom slot e << 4k */
    }
    return c;
}

_Static_assert(ZLOC_SEG_F == 16, "seg_ties: entry e of level k is bottom slot e << 4k");

node_t *zloc_seg_land(const zloc_seg_t *seg, sp_key_t key)
{
    uint32_t version = __atomic_load_n(&seg->version, __ATOMIC_ACQUIRE);
    if (version & 1) return NULL;                           /* a writer is moving slots */
    uint64_t node = 0;
    uint32_t leaf;
    for (unsigned k = seg->levels - 1;; k--) {
        uint32_t at   = seg->first_node[k] + (uint32_t)node;
        uint32_t used = k ? seg_min(ZLOC_SEG_F, seg->nodes[k - 1] - (uint32_t)node * ZLOC_SEG_F) : SP_RD(seg->count[node]);
        uint64_t kh   = sp_key_head(key, SP_RD(seg->pfx[at]));
        uint32_t lt, eq;
        HINT_COUNT_LOAD();
        HINT_TOUCH_RANGE(seg->heads[at], sizeof seg->heads[at]);
        seg_cmp(seg->heads[at], kh, &lt, &eq);
        uint32_t valid = used >= ZLOC_SEG_F ? 0xFFFFu : (1u << used) - 1;
        uint32_t c = (uint32_t)__builtin_popcount(lt & valid);
        if (__builtin_expect((eq &= valid) != 0, 0)) c += seg_ties(seg, k, node * ZLOC_SEG_F, eq, key);
        uint64_t entry = node * ZLOC_SEG_F + (c ? c - 1 : 0);   /* the last entry at or below the key */
        if (!k) {
            HINT_TOUCH(&seg->leaf[entry]);
            leaf = SP_RD(seg->leaf[entry]);
            break;
        }
        node = entry;
    }
    VL_FENCE(__ATOMIC_ACQUIRE);                             /* the reads above before the version is read again */
    if (SP_RD(seg->version) != version) return NULL;
    return node_from_index(leaf);
}

/* ---- building ---- */

static inline size_t seg_round(size_t n, size_t to) { return (n + to - 1) & ~(to - 1); }

/* the route key of the first entry of node j on level k: its first bottom slot's */
static inline sp_key_t seg_first_key(const zloc_seg_t *seg, unsigned k, uint64_t j)
{
    return seg_key(seg, (uint32_t)((j << (4 * k)) * ZLOC_SEG_F));
}

/*
 * The segment of a bucket fit: fences [0, count) of build in order, route key 0 = `first` (the bucket's
 * smallest key), route key i = fence i's lo as the fit copied it, the bound past the last one if the fit
 * found it. NULL out of memory, or a bucket too big for ZLOC_SEG_LEVELS.
 */
zloc_seg_t *zloc_seg_build(const zloc_build_t *build, sp_key_t first)
{
    size_t n = build->count;
    if (!n) return NULL;
    uint32_t nodes[ZLOC_SEG_LEVELS];
    unsigned levels = 1;
    nodes[0] = (uint32_t)((n + ZLOC_SEG_FILL - 1) / ZLOC_SEG_FILL);
    while (nodes[levels - 1] > 1) {
        if (levels == ZLOC_SEG_LEVELS) return NULL;
        nodes[levels] = (nodes[levels - 1] + ZLOC_SEG_F - 1) / ZLOC_SEG_F;
        levels++;
    }
    size_t total_nodes = 0;
    for (unsigned k = 0; k < levels; k++) total_nodes += nodes[k];
    size_t slots = (size_t)nodes[0] * ZLOC_SEG_F;
    size_t key_bytes = sp_key_len(first);
    for (size_t i = 1; i < n; i++) key_bytes += build->key_len[i];
    size_t arena_cap = key_bytes + key_bytes / 2 + 64;      /* room for the route keys of splits (events.c) */

    size_t at = seg_round(sizeof(zloc_seg_t), 64), off_head = at;
    at += total_nodes * sizeof(uint64_t[ZLOC_SEG_F]);
    size_t off_pfx = at;     at = seg_round(at + total_nodes * sizeof(uint16_t), 8);
    size_t off_count = at;   at = seg_round(at + nodes[0], 8);
    size_t off_leaf = at;    at += slots * sizeof(uint32_t);
    size_t off_key = at;     at += slots * sizeof(uint32_t);
    size_t off_len = at;     at = seg_round(at + slots, 8);
    size_t off_arena = at;   at = seg_round(at + arena_cap, 64);
    char *mem = aligned_alloc(64, at);
    if (!mem) return NULL;
    memset(mem, 0, at);
    zloc_seg_t *seg = (zloc_seg_t *)mem;
    seg->levels    = (uint16_t)levels;
    seg->slots     = (uint32_t)slots;
    seg->arena_cap = (uint32_t)arena_cap;
    seg->bytes     = at;
    seg->heads      = (uint64_t (*)[ZLOC_SEG_F])(mem + off_head);
    seg->pfx       = (uint16_t *)(mem + off_pfx);
    seg->count     = (uint8_t *)(mem + off_count);
    seg->leaf      = (uint32_t *)(mem + off_leaf);
    seg->key_off   = (uint32_t *)(mem + off_key);
    seg->key_len   = (uint8_t *)(mem + off_len);
    seg->arena     = (uint8_t *)(mem + off_arena);
    for (unsigned k = levels, next = 0; k-- > 0; ) {        /* the root first, the bottom nodes last */
        seg->nodes[k] = nodes[k];
        seg->first_node[k] = next;
        next += nodes[k];
    }

    /* the bottom slots: leaves and route keys, ZLOC_SEG_FILL a node */
    for (uint32_t j = 0; j < nodes[0]; j++) {
        size_t used = n - (size_t)j * ZLOC_SEG_FILL < ZLOC_SEG_FILL ? n - (size_t)j * ZLOC_SEG_FILL : ZLOC_SEG_FILL;
        seg->count[j] = (uint8_t)used;
        for (size_t i = 0; i < used; i++) {
            size_t   f = (size_t)j * ZLOC_SEG_FILL + i, slot = (size_t)j * ZLOC_SEG_F + i;
            sp_key_t key = f ? build_key(build, f) : first;
            size_t   len = sp_key_len(key);
            seg->leaf[slot]    = node_number(build->fences[f].leaf);
            seg->key_off[slot] = seg->arena_used;
            seg->key_len[slot] = (uint8_t)len;
            sp_key_bytes(key, 0, seg->arena + seg->arena_used, len);
            seg->arena_used += (uint32_t)len;
        }
    }
    sp_key_t bound = build->has_bound ? sp_key_from_bytes(build->key_bytes + build->bound_off, build->bound_len) : SP_KEY_MIN;

    /* every node: its prefix (with the next node's first key, or the bound), then its heads from there */
    for (unsigned k = 0; k < levels; k++) {
        for (uint32_t j = 0; j < nodes[k]; j++) {
            uint32_t at_node = seg->first_node[k] + j;
            sp_key_t lo = seg_first_key(seg, k, j);
            size_t   pfx = j + 1 < nodes[k] ? sp_key_cpl(lo, seg_first_key(seg, k, j + 1))
                         : build->has_bound ? sp_key_cpl(lo, bound) : 0;
            seg->pfx[at_node] = (uint16_t)pfx;
            for (uint32_t i = 0; i < ZLOC_SEG_F; i++) {
                uint64_t entry = (uint64_t)j * ZLOC_SEG_F + i, head = UINT64_MAX;   /* (past the used ones: never counted) */
                if (!k && i < seg->count[j])  head = sp_key_head(seg_key(seg, (uint32_t)entry), pfx);
                else if (k && entry < nodes[k - 1]) head = sp_key_head(seg_first_key(seg, k - 1, entry), pfx);
                seg->heads[at_node][i] = head;
            }
        }
    }
    HINT_TOUCH_RANGE(mem, at);
    return seg;
}

void zloc_seg_free(void *seg) { free(seg); }

/* ---- changes (events.c: under the tree's locks, so bounded, no allocation, never waiting) ---- */

static int seg_trylock(zloc_seg_t *seg)
{
    uint32_t zero = 0;
    if (SP_RD(seg->lock)) return 0;
    return __atomic_compare_exchange_n(&seg->lock, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void seg_unlock(zloc_seg_t *seg) { __atomic_store_n(&seg->lock, 0, __ATOMIC_RELEASE); }

/* the bottom slot of the last route key <= key (the lock is held: nothing moves) */
static uint32_t seg_slot(const zloc_seg_t *seg, sp_key_t key)
{
    uint64_t node = 0;
    for (unsigned k = seg->levels - 1;; k--) {
        uint32_t at   = seg->first_node[k] + (uint32_t)node;
        uint32_t used = k ? seg_min(ZLOC_SEG_F, seg->nodes[k - 1] - (uint32_t)node * ZLOC_SEG_F) : seg->count[node];
        uint64_t kh   = sp_key_head(key, seg->pfx[at]);
        uint32_t c = 0;
        for (uint32_t i = 0; i < used; i++) {               /* the slow path: one by one */
            uint64_t h = seg->heads[at][i];
            if (h > kh || (h == kh && !sp_key_le(seg_key(seg, (uint32_t)((node * ZLOC_SEG_F + i) << (4 * k))), key))) break;
            c++;
        }
        uint64_t entry = node * ZLOC_SEG_F + (c ? c - 1 : 0);
        if (!k) return (uint32_t)entry;
        node = entry;
    }
}

/*
 * Leaf `left` gave the keys from `lo` on to `right` (a split; a shift's second half): the slot after left's gets
 * (lo, right). Not when left's slot is not where lo falls (the segment is stale), the node is full, or the
 * arena is: then the segment is marked stale and the keys walk one step right from left until feedback fits
 * the bucket again. 1 if inserted.
 */
int zloc_seg_insert(zloc_seg_t *seg, node_t *left, node_t *right, sp_key_t lo)
{
    if (!seg_trylock(seg)) { SP_WR(seg->stale, 1); return 0; }
    uint32_t slot = seg_slot(seg, lo), j = slot / ZLOC_SEG_F, i = slot % ZLOC_SEG_F, used = seg->count[j];
    size_t   len  = sp_key_len(lo);
    int      done = 0;
    if (seg->leaf[slot] != node_number(left)) {
        SP_WR(seg->stale, 1);                               /* (a slot of a dead leaf, or one we missed: refit) */
    } else if (sp_key_eq(seg_key(seg, slot), lo)) {
        SP_WR(seg->leaf[slot], node_number(right));          /* (left starts there no more: the route key is right's) */
        done = 1;
    } else if (used == ZLOC_SEG_F || seg->arena_used + len > seg->arena_cap) {
        SP_WR(seg->stale, 1);
    } else {
        uint32_t at = seg->first_node[0] + j, off = seg->arena_used;
        sp_key_bytes(lo, 0, seg->arena + off, len);         /* bytes no reader can reach yet */
        seg->arena_used += (uint32_t)len;
        uint32_t version = seg->version;
        __atomic_store_n(&seg->version, version + 1, __ATOMIC_RELAXED);   /* odd: slots move */
        VL_FENCE(__ATOMIC_RELEASE);                         /* ... before any of them does */
        for (uint32_t m = used; m > i + 1; m--) {           /* slots i+1 .. used-1 one to the right */
            uint32_t from = j * ZLOC_SEG_F + m - 1;
            SP_WR(seg->heads[at][m], SP_RD(seg->heads[at][m - 1]));
            SP_WR(seg->leaf[from + 1], SP_RD(seg->leaf[from]));
            SP_WR(seg->key_len[from + 1], SP_RD(seg->key_len[from]));
            SP_WR_REL(seg->key_off[from + 1], SP_RD(seg->key_off[from]));
        }
        uint32_t to = j * ZLOC_SEG_F + i + 1;
        SP_WR(seg->heads[at][i + 1], sp_key_head(lo, seg->pfx[at]));
        SP_WR(seg->leaf[to], node_number(right));
        SP_WR(seg->key_len[to], (uint8_t)len);
        SP_WR_REL(seg->key_off[to], off);                   /* its bytes are written: a reader of the offset sees them */
        SP_WR(seg->count[j], (uint8_t)(used + 1));
        __atomic_store_n(&seg->version, version + 2, __ATOMIC_RELEASE);
        done = 1;
    }
    seg_unlock(seg);
    return done;
}

/*
 * The keys [lo, hi) that leaf `from` held are `to`'s now (an unlink: the dead leaf's range goes to its left
 * neighbour; a shift's first half): every slot in it that names `from` (more than one may, after earlier
 * redirects) names `to`. A word each: either leaf read by a landing meanwhile is a valid start. At most
 * SP_ZLOC_SET_CAP slots (the tree's locks are held); past that, the segment is stale.
 */
void zloc_seg_redirect(zloc_seg_t *seg, node_t *from, node_t *to, sp_key_t lo, sp_key_t hi)
{
    if (!seg_trylock(seg)) { SP_WR(seg->stale, 1); return; }
    uint32_t was = node_number(from), now = node_number(to), slot = seg_slot(seg, lo);
    for (unsigned visited = 0;; visited++) {
        if (visited == SP_ZLOC_SET_CAP) { SP_WR(seg->stale, 1); break; }
        if (seg->leaf[slot] == was) SP_WR(seg->leaf[slot], now);
        uint32_t j = slot / ZLOC_SEG_F;
        if (++slot % ZLOC_SEG_F == seg->count[j]) slot = (j + 1) * ZLOC_SEG_F;   /* past a node's used slots: the next node */
        if (slot >= seg->slots || !sp_key_lt(seg_key(seg, slot), hi)) break;
    }
    seg_unlock(seg);
}

/* the bucket's start is held by leaf number `owner` now (a split or an unlink moved a range over it): slot 0 */
void zloc_seg_hold(zloc_seg_t *seg, uint32_t owner)
{
    if (!seg_trylock(seg)) { SP_WR(seg->stale, 1); return; }
    SP_WR(seg->leaf[0], owner);
    seg_unlock(seg);
}
