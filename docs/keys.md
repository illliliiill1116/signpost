# Keys: abstraction and API (phases 1 and 2 implemented)

Status: design agreed (2026-10-03), not implemented. Decisions: **[D1]** maximum length 255 bytes (a one-byte
length); **[D2]** key bytes live in the user's record (option A, with `sp_retire`); **[D3]** `sp_scan` returns
values only; **[D4]** models get a default projection plus `sp_key_proj_at` and read-only key bytes;
**[D5]** the fixed-width integer build is retired (proposed; integers are 8-byte keys).
The leaf layout that uses this (prefix truncation, in-node key heads, memory) is the *next* design and is
only sketched here where the key abstraction must anticipate it.

## Goals

- Keys of any length up to a fixed maximum (32, 64, 128 bytes are the target sizes) and strings, through
  one code path. Integer keys are not a separate build any more.
- Nothing tuned to a dataset: no dense-integer tricks, no fixed offsets into keys.
- The hint interface stays small and model-neutral: models never see node layout or key storage.
- Integer (8-byte) keys must cost what they cost today (gate for phase 1, below).

## How other indexes handle string keys

| index | in the node | full key | ordering inside a node |
|---|---|---|---|
| ART-OLC | radix nodes, compressed path prefix; leaves are tuple ids | loaded from the record to confirm | radix (implicit) |
| HOT | discriminative bits per node; leaves are tuple ids | loaded from the record | trie on bits |
| Masstree | 8-byte key slices (`uint64` + length), a B+tree per slice layer; longer keys go to a next layer, the rest of a key is a per-node suffix | in the tree (slices + suffix) | slice order |
| FB+-tree | inner: common prefix (inline up to 224 B) + 4 "feature" bytes per key, column-wise for SIMD, anchors are pointers to keys; leaf: unsorted, 1-byte fingerprints + record pointers + bitmap | in the record | inner sorted, leaf unsorted |
| LeanStore / Umbra B-trees | slotted page; prefix truncated by the page's fences; per slot a 4-byte head ("poor man's normalized key"), the rest in a heap | in the page | sorted slots |

What they share, and what this design takes: (1) keys are compared as byte strings; (2) the node holds a
short fixed-size piece of each key (head / feature / slice) after a common prefix, so most comparisons
never leave the node; (3) the full key is touched only on a tie, either in the record (ART, HOT, FB) or in
node-owned storage (Masstree, LeanStore).

## The key model

- A key is a byte string of length 1..`SP_KEY_MAX_LEN`, ordered by `memcmp` on the common length, then
  shorter first (so a prefix sorts before its extensions). **[D1]** `SP_KEY_MAX_LEN` = 255 (the length fits a
  byte).
- Integers are keys too: a `uint64_t` is its 8 bytes big-endian, so their order is numeric order.
  Convenience wrappers take a `uint64_t`. Every `uint64_t` is a valid key (today 0 and `UINT64_MAX` are
  reserved; they no longer need to be).
- Sentinels are not keys: the leftmost node's lower fence is "−∞" (the empty string), the rightmost
  node's upper fence is "+∞" (a flag). Users never see them.

### The one primitive everything uses

`head(k, off)`: the 8 bytes of k starting at byte `off`, big-endian, zero-padded past the end, as a
`uint64_t`. For any keys a, b with a common prefix of length `off`:
`head(a, off) < head(b, off)` ⇒ `a < b`, and equal heads mean "compare the rest" (bytes beyond `off+8`,
then lengths). Fences, projections and the later leaf layout are all built on it. For an 8-byte integer
key, `head(k, 0)` *is* the key, so integer comparisons never go further.

## Ownership of the key bytes **[D2]**

Option A — in the user's record (what ART, HOT and FB do). A value is a record handle; at `sp_new` the user
registers `key_of(value) -> (ptr, len)`. The tree stores heads in nodes and reads the record only on a tie.
No key bytes are duplicated.
- Contract: the bytes `key_of` returns for a stored value must not change and must stay readable until the
  tree says the value is no longer reachable. Updates and deletes replace or remove a value; the old
  record may still be compared against by a concurrent operation. So the API gives the user a deferred
  free: `sp_retire(t, value, free_fn)`, run through the tree's EBR once no operation can see it.
  (IndexResearch ignores reclamation and the harness never frees records; the rule is still part of the API.)

Option B — the tree owns a copy of each key (Masstree-like). Self-contained, values are opaque 64-bit,
no extractor, no reclamation rule for the user. Costs one key copy per entry (the bytes beyond the in-node
head), so memory grows with key length, which is exactly what we want to avoid for 64–128-byte keys.

Chosen: **A**, with the in-node head making the record touch rare: a key whose bytes all fit in the
node (any key of ≤ prefix + 8 bytes, e.g. every 8-byte integer) never calls `key_of`.

## Public API

```c
typedef struct { const void *p; size_t len; } sp_key_ref;
typedef sp_key_ref (*sp_key_of_fn)(uint64_t value, void *ctx);

sp_t *sp_new(sp_key_of_fn key_of, void *ctx);      /* key_of may be NULL: then every key must fit in the node (<= 8 bytes) */
void  sp_free(sp_t *t);

int    sp_get(sp_t *t, const void *key, size_t len, uint64_t *val);   /* 1 found, 0 not */
int    sp_put(sp_t *t, const void *key, size_t len, uint64_t val);    /* 1 inserted, 0 updated, -1 bad key; key == key_of(val) (asserted in debug builds) */
int    sp_del(sp_t *t, const void *key, size_t len);                  /* 1 removed, 0 absent, -1 bad key */
size_t sp_scan(sp_t *t, const void *from, size_t len, uint64_t *vals, size_t max);   /* [D3] */
void   sp_retire(sp_t *t, uint64_t val, void (*free_fn)(uint64_t));   /* option A only */

/* integer keys: 8 bytes big-endian */
int    sp_get_u64(sp_t *t, uint64_t key, uint64_t *val);
int    sp_put_u64(sp_t *t, uint64_t key, uint64_t val);
int    sp_del_u64(sp_t *t, uint64_t key);
size_t sp_scan_u64(sp_t *t, uint64_t from, uint64_t *vals, size_t max);
```

**[D3]** `sp_scan` returns values only: every value is a record that carries its key, and a scan then reads
no records (as the external indexes' scans).

## Inside the tree

- `sp_key_t` stops being a value that can be copied anywhere. Two internal forms:
  - a *probe*: the search key as given (pointer, length) plus `head(k, 0)` computed once per operation;
  - a *fence*: a node's lo / hi, stored as an inline 8-byte head in the node header plus a pointer to
    immutable, suffix-truncated fence bytes (the shortest string separating the two sides of a split), or
    NULL when the head holds the whole fence. Fence bytes are tree-owned, written once, and reclaimed
    through EBR when a split or unlink replaces a node's hi.
- Comparing a probe with a fence compares heads first; only equal heads read the fence bytes. On every
  landing (`land_leaf`) the check `lo <= key < hi` is then two `uint64_t` compares in the common case.
- Header: lo and hi become head (8 B) + pointer (8 B) each, i.e. +16 bytes over today's 40, which costs
  about one entry per leaf at today's layout. (The leaf layout design will revisit this.)
- Stored copies of keys that dangle once keys have length, and what replaces them:
  `node.lo/hi` → fences; `hint_split_t` / `hint_unlink_t` fences and `hint_node_t.lo/hi/first/last` →
  references valid during the call; `hint_fence_t.lo`, `kmin/kmax` → projections; zloc's relay
  `resume/kmin/kmax` and pfx's `key` → projections; scan's `cur` → a buffer owned by the scan.

## Keys and the hint models **[D4]**

Models already see keys only as opaque values plus `sp_key_proj(k) -> uint64_t`, which keeps them
independent of storage. With byte strings the default projection is `head(k, 0)`. That is exact for
8-byte integers and order-preserving for every key, but it collapses keys that share a long prefix
(URLs, `user…`-style keys): many keys, one projection. Rather than pick an offset in the tree (that would
be tuning to a dataset), the interface gives models what they need to learn their own:

- `sp_key_proj(k)`: `head(k, 0)`, the default;
- `sp_key_proj_at(k, off)`: `head(k, off)`, so a model that has seen that its keys share `off` bytes can
  project past them;
- `sp_key_len(k)` and `sp_key_bytes(k, off, buf, n)`: read-only access for models that want more;
- `sp_key_from_proj(proj, off)`: the smallest key whose projection at `off` is `proj`, which a model hands
  to `sp_node_cover` to search by projection (replaces zloc's cast of a projection back to a key).

Rules: a key handle given to a model is valid only during the call; persistent model state holds
projections or copies of key bytes, never key handles (a handle points into the tree's memory, which may
be freed; bytes the model copied are its own: zloc's segments, docs/segments.md). Event structs carry fences
as handles valid during the callback.

## Lengths **[D1]**

Targets are 32, 64 and 128 bytes. 255 covers those and leaves headroom with a one-byte length; 256 or
longer would need a two-byte length everywhere a length is stored. (No numbers from production studies are
quoted here until checked against the sources.)

## Benchmarks (dataset-neutral)

`make bench-str` (`eval/ext/sbench.cpp`): signpost (zloc, keys in the records through `key_of`) against
ART-OLC, HOT and FB+-tree (IndexResearch's `String` specializations, built into `libindexes`), each in its
own process, on keys generated from a fixed seed. Generators, each at 32, 64 and 128 bytes: `rand` (random
bytes, no shared prefix), `prefix` (one shared random prefix of L/2 bytes, then random bytes) and `mixed`
(lengths uniform in [L/2, 3L/2]). Bytes are 1..255 and no key is a prefix of another: HOT's string keys are
NUL-terminated and ART-OLC requires a prefix-free set; both are properties of the competitors, not of
signpost. Workloads as `bench-ycsb` (C zipf and uniform, A, E), at 10M keys. Integers keep the existing
distributions through the `_u64` API.

Real keys: `sbench --file PATH` reads one key a line (a final byte 0x01 makes the set prefix-free; lines over
253 bytes or holding a byte 0 or 1 are dropped) and takes a uniform sample of `--n`. Two files, made by hand
(`build/ext/str/`, not in the repository):
- `wiki.txt`: English Wikipedia's article titles (`enwiki-latest-all-titles-in-ns0.gz`), 19.3M, mean 21 B;
  neighbours in key order share 12 bytes on average, 70% of them at least 8.
- `cc.txt`: the SURT keys of Common Crawl CC-MAIN-2024-33, index shards `cdx-00100` and `cdx-00101`
  (`zcat | cut -d' ' -f1 | uniq`; one contiguous range of hosts, `com,microsoft,learn)/...` to
  `com,mi...`), 19.7M, mean 68 B; neighbours share 37 bytes on average, all of them at least 8.

## Phases

1. **Internal abstraction, integer keys only.** Done 2026-10-03: `sp_key_t` is an opaque one-word struct
   (key.h), so the compiler rejects any comparison or arithmetic outside key.h; `SP_RD`/`SP_WR` are generic
   atomics so a key goes through them like a word; the public API is `sp_*_u64`; zloc's relay state and pfx's
   per-thread record hold projections; `lint-hint` forbids models `sp_key_u64` / `sp_key_from_u64`; the
   32-bit key build is gone. Keys 0 and `UINT64_MAX` stay reserved until fences carry their own flags (phase 2).
   Originally: Probes and fences with heads, the projection interface,
   models moved to projections; still 8-byte keys, so every key fits in the node and `key_of` is never
   called. Gate: eval-check identical to the baseline, `get1` and `put` within noise (same method as
   before: one binary per variant, `dec.c` / `ins.c`), quick + tsan pass. The main risk is passing a
   struct key by value through `land_leaf` and `get_fast`; measured before anything else is added.
2. **Byte-string keys and the public API** ([D2], [D3]): fence bytes, `key_of`, `sp_retire`, the `_u64`
   wrappers; the string xbench. 2a (keys, API, tests) done 2026-10-03:
   - `sp_key_t` is 16 bytes (head; pointer | +inf flag | length); fences and separators are whole keys,
     a key longer than 8 bytes owning a copy (`tree/keys.h`: one owner, moves clear the source, replaced
     copies through EBR, fences freed with their node); `sp_check` verifies one owner per copy.
   - leaves keep heads (8 bytes) and values; internal nodes keep whole keys (header 56 bytes, leaf
     capacity 116, internal 83). Equal heads read the record through `key_of`, only on a validated node.
   - `sp_put` / `sp_del` hand back the replaced / removed value (`old`), for `sp_retire`.
   - values are published with release and read with acquire where their record may be read (tsan found
     the relaxed version: correct on x86 only).
   - every u64 is a key now; trees without `key_of` take a copy of the get / put fast paths with
     `key_of` known to be absent.
   - cost on 8-byte keys (xbench ycsb 20M, against the phase-1 binary): load equal, single-thread get
     -4% (uniform) / -8% (zipf), YCSB A 1 thread -3%; structural (16-byte fences, header, internal fanout).
   2b (string xbench) done 2026-10-03, `eval/out/str.tsv` (10M keys; Mops; zloc and nop are signpost):
   - `rand` / `mixed`, every length: zloc is level with the best of ART, HOT, FB+-tree on gets and A
     (Cz1 4.6 vs 4.4-4.5 at 32 B; 3.7-3.8 vs 3.5-3.9 at 128 B), first on E (scans, 1.6-2.4x FB+-tree),
     load behind ART only. Memory: about ART's, 100-160 MB above HOT and FB+-tree.
   - `prefix` (every head equal): zloc 0.34-0.38 Cz1 against 3.5-4.4 for the others; nop (no model)
     1.5-2.0. Two causes: zloc's projections are all equal, so it mispredicts every operation and its
     feedback slow path reads records (`sp_node_read` first/last); and the tree compares internal
     separators and leaf entries through their bytes (owned copies, records). The leaf's equal-head
     search was linear (up to 116 records per insert); now binary.
   - zloc lens (zloc/tab.h "Lens"): a whole-tree fit takes the common prefix of the smallest and largest key,
     less `SP_ZLOC_LENS_ROOM` (4) bytes, and projects from there (`sp_key_proj_at`); keys outside the prefix
     project to 0 / `UINT64_MAX` (still monotone) and, once feedback sees such keys in the tree, the whole
     tree is fitted again. `prefix` at 10M (`eval/out/str-lens.tsv`, in git history at a21a6f2): Cz1 0.34 -> 4.08 / 3.63 / 2.96 at 32 /
     64 / 128 B (FB+-tree 4.14 / 3.97 / 3.52, HOT 4.41 / 4.24 / 3.67); load 1.16 (FB+-tree 2.80), A1 2.29
     (3.38), E1 1.29 (1.33): what is left is the tree's (separators and leaf entries compared through their
     bytes), for phase 3.
     eval-check unchanged (no u64 scenario has a common prefix over 4 bytes). One offset for the whole
     hierarchy: a big shared-prefix cluster plus a few keys far outside it falls back to offset 0
     (t_zloc "lens outside"); an offset per sub-table would cover that.
3. **Leaf layout**: docs/leaf.md (shortest separators, a prefix per leaf, 4-byte heads for trees with
   records). Done 2026-10-03.

`bench-str` again on 2026-10-18 (after phase 3, the tags, and the shorter get path; every index rerun,
`eval/out/str.tsv`; zloc against the best of ART, HOT and FB+-tree in each column):
- `rand` / `mixed`, every length: gets Cz1 1.03-1.13x, A1 1.11-1.21x, E1 1.9-2.2x; load 0.79-0.92x
  (ART loads fastest); C16 and A16 0.85-1.27x (16 threads, the noisiest columns).
- `prefix`: gets 0.87-0.93x (HOT and FB+-tree), A1 0.98-1.06x, E1 1.9x, load level with FB+-tree;
  against zloc with the lens alone (`str-lens.tsv`, 32 B): load 1.16 -> 2.62, A1 2.29 -> 3.61, E1 1.29 ->
  2.59, Cz1 4.08 -> 4.32.
- memory: 26-45 MB above HOT, the smallest (3-5 B a key), 8-13% below zloc on 2026-10-03.

Real keys (`eval/out/str-real.tsv`, 10M of each file, `sbench --file`), 2026-10-18. On the URLs zloc was
2.5x slower than nop (no model): Cz1 0.80 against 2.05 (HOT 2.66). Its 8-byte projection told 88% of
neighbouring leaves apart by nothing (the leaves of one host share 20-40 bytes; the tree's lens only
`com,mi`), so 81% of gets were rejected or gave up after 3 steps. Two changes in zloc:
- strict starts: a leaf's start is its lo's projection only when that is all of lo, else one more
  (`zloc_start_lens`, `sp_key_proj_exact`). A key whose projection equals a longer lo's may be below it,
  and the entry named that leaf: a rejected landing. Rejections went from 40% to 0 (they became walks).
- raised entries (fit.c `publish_raised`): a deepen that finds its bucket crowded (SP_ZLOC_T leaves or
  more) but with too few distinct starts for a table (keys that share 8 bytes past the lens' offset, as
  the pages of one host do) names the lowest node above the leaves that covers the whole bucket. A
  landing goes down from it: as many levels as it is high, instead of 3 steps along the leaves and a
  descent from the root. Landings through it are left alone by feedback unless they fail. Which leaves
  hold keys of a bucket goes by lo's projection, not the start (a run of leaves with one projection
  starts one past it, but its keys land at it).
Gets on the URLs: hit 6% -> 69%, gave up 77% -> 15%, 1.25 levels down a get; Wikipedia titles: hit 54%
-> 70%, gave up 12% -> 1%. Cz1: URLs 0.80 -> 1.66-1.69 (nop 1.98), titles 2.09 -> 2.96-2.99 (nop 3.21);
A1 1.46-1.54 / 2.59 (nop 1.77 / 2.72). 8-byte keys never raise (their starts are all distinct).
Tried first and dropped: deeper lenses (a sub-table projecting from its leaves' own common prefix), 1.40 /
2.85-3.02 for about 250 more lines (`zloc-deeper` rows of str-real.tsv). What is left against nop: the
model's loads (2.8 tables a get on the URLs, 3.7 on the titles) on top of a leaf search that compares
records (96% of the URL leaves' fences have equal heads), and through a raised entry the descent too.

A model of its own for string keys? Measured first, 2026-10-18, one thread, 10M keys, the same gets for
each: an oracle (MEASUREMENT ONLY, not kept: a hash of every key to its leaf, built once the tree is
loaded; a landing is one hash and one slot read, 512 MB) against nop and zloc.

| | nop | zloc | oracle |
|---|---|---|---|
| URLs: Mops / instructions / cycles a get | 1.90 / 1301 / 2660 | 1.75 / 1518 / 2860 | 2.76 / 619 / 1838 |
| titles | 2.51 / 874 / 2010 | 2.36 / 774 / 2121 | 3.26 / 447 / 1559 |

So a perfect landing would be worth 30-45% over the descent. But what gives it that is a hash of the
whole key, memory in proportion to the keys: a hash index, not a hint. Offline (the leaves' lo and 20K
gets from each tree), structures in proportion to the leaves do not come near it on this machine (96 MB of
L3 hold the tree's internal nodes): a static directory of the leaves (a B-tree with heads from each node's
prefix, fanout 64, about 1 MB) is 3 dependent reads and, on the URLs, a tie of heads about once a lookup,
which is the tree's own internal levels again; a prefix hash in the style of Wormhole (every prefix of
every leaf's lo, 8-22 MB) takes 4.4 (titles) to 5.9 (URLs) hash probes a lookup; and a HOT of the
leaves' lo (a Patricia trie of their bits packed into compound nodes, HOT's 32 entries at most, about 1
MB) is 4.9 node reads, and finds the leaf only 45% of the time on both: the leaf is found by the last lo
at or below the key, which a trie answers only after reading the lo it reached (a leaf that a hint lands
on, wrong in 55%, next to the right one in 47%). HOT wins as an index on exact matches, where the key
it reaches is the one asked for. No string model, then.

**Corrected, 2026-10-19: that conclusion was wrong.** The offline structures were counted in reads and
taken to cost what the tree's own levels cost; measured in cycles, the tree's levels are not alike. Where a
descent's time goes (one thread, 10M keys, perf over the gets alone): an oracle that lands on the node of
level L (0 is the leaf; the tree is 4 levels high), so that each level skipped is the difference between
two rows (the oracle's own hash and its slot in DRAM are in every row and cancel).

| a get | root (3) | level 2 | level 1 | the descent |
|---|---|---|---|---|
| URLs: cycles / instructions | 144 / 148 | 200 / 150 | 1333 / 605 | 1677 / 903 (nop: 2614 / 1301) |
| titles | 71 / 127 | 245 / 146 | 859 / 305 | 1175 / 578 (nop: 1999 / 874) |

The two upper levels stay in L1 and L2 (about 1 and 6 L2 fills). Level 1, right above the leaves, is
about 1850 nodes of 2 KB, 3.7 MB: only L3 holds it, and its search is a chain of L3 lines (header, 2.5
lines of heads, the child) that the leaf's own DRAM miss waits for; on the URLs 1.56 of its head
compares a lookup tie and read a separator's copy (another miss, and a memcmp from byte 0): 12 L3 fills
on the URLs, 6 on the titles. This is also why zloc loses to nop on the URLs: a raised entry lands on
level 1, which saves only the two cheap levels (about 340 cycles), for 2.8 table loads.

So the measure of a string model is whether it lands on the leaf from structures that L2 holds. A
prototype (MEASUREMENT ONLY, not kept): a static directory of the leaves' lo, 16 entries a node,
children implicit (entry e of level k is node e of level k-1); an entry is 8 bytes of its lo from the
node's prefix (the common prefix of the node's first entry and the next node's), a node's 16 compared
at once (AVX-512, two lines read side by side, no dependent probes); equal heads are decided on the
model's own copies of the leaves' lo. About 1 MB (5 levels over 80K leaves), plus the copies (4 MB on
the URLs, 2.2 MB on the titles), read on ties only. Every sampled landing was on the right leaf.

| | nop | zloc | directory | oracle |
|---|---|---|---|---|
| URLs: Mops / cycles / instructions a get | 1.93 / 2614 / 1301 | 1.75 / 2860 / 1518 | 2.58 / 1959 / 988 | 2.75 / 1836 / 619 |
| titles | 2.54 / 1999 / 874 | 2.36 / 2121 / 774 | 3.33 / 1517 / 669 | 3.28 / 1543 / 447 |

+34% and +31% over nop: 80% of the way to the oracle on the URLs, all of it on the titles (where the
oracle's own DRAM slot costs as much as the directory). Fills a URL get: L2 10.6 -> 5.1, L3 15.4 -> 9.3,
DRAM 6.3 -> 5.9 (the leaf and the record stay). Fanout 32 is the same speed with more instructions. Not
measured yet: anything but one-thread gets on a static tree. A real model has to hold key bytes ([D4] now
allows copies) and keep up with splits: done as a segment entry in zloc, where many leaves start at one
projection (docs/segments.md, with the measurements). sbench, 10M keys: URLs Cz1 2.25 -> 2.99 Mops (HOT
2.66), C16 26 -> 32-34, A1 1.86 -> 2.30; titles Cz1 3.12 -> 3.64-3.70 (HOT 3.30), A1 2.66 -> 3.13-3.20;
8-byte keys, SOSD and synthetic strings make no segment and stay level.

**[D5]** The fixed-width integer build (`SP_KEY_BITS=32|64`) is retired: integers are 8-byte keys.
(A 32-bit build would only save memory that the leaf layout design addresses anyway.)
