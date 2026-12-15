# Segments: finding the leaf by comparison where projections cannot

Status: implemented 2026-10-19 (`src/hint/models/zloc/seg.h`, `seg.c`, `seg_edit.c`). Background:
[keys.md](keys.md), "A model of its own for string keys?" and its correction. §2 holds the measurements
that led to this design, §8 the results.

In one sentence: zloc's tables stay as they are wherever a projection tells leaves apart (arithmetic: a
subtraction and a shift); in a bucket where **many leaves start at the same projection**, the entry
points to a **segment** instead: a small directory of that bucket's leaves, searched by comparing the
key's bytes, which lands on the leaf.

---

## 1. The problem

On strings that share local prefixes (Common Crawl URLs, Wikipedia titles), zloc was slower than `nop`,
which has no hint at all:

- The pages of one host, or titles that begin alike, have `lo` values whose 8 bytes past the lens are
  equal: they start at one projection. No table separates them, however fine. zloc could only name an
  internal node above them (a "raised" entry) or let the landing walk.
- The descent's cost is almost all in the level just above the leaves (URLs: 1333 of 1677 cycles; titles:
  859 of 1175). That level fits only in L3, and its search is a chain of dependent L3 reads, with ties on
  the heads for URLs. A raised entry lands at that level and saves only the two cheap levels above it
  (about 300 cycles).
- To win, a landing has to reach the **leaf**, through a structure that fits in L2 and settles ties
  without reading records.

## 2. Measurements (one-thread gets, a static tree, 20M gets; throwaway prototypes, not in the repo)

**Prototype directory**: the `lo` of every leaf of the tree, 16 entries per node, each entry the 8 bytes
of `lo` from the node's prefix on, children implicit, one node compared at once (AVX-512), ties decided on
the model's own copies of `lo`; it always lands on a leaf. About 1 MB at 10M keys, plus 2-4 MB of `lo`
copies.

| Mops | nop | zloc | directory | oracle |
|---|---|---|---|---|
| URLs, 10M | 1.93 | 1.75 | **2.58** | 2.75 |
| titles, 10M | 2.54 | 2.36 | **3.33** | 3.28 |
| u64 (8 random bytes) | 2.99 | **4.30** | 3.67 | 4.20 |
| synthetic rand / prefix / mixed (32-128 B) | 1.83-2.83 | **3.13-3.96** | 2.71-3.57 | 2.33-3.45 |

The directory wins only on the real strings; zloc wins by 6-19% everywhere else. So the choice cannot be
made for a whole tree: it has to be made **bucket by bucket**.

**Hybrid**: zloc's tables as usual, handing over to the prototype directory under some condition. The
directory here is the whole tree's (5 levels), bigger than a segment would be, so this is a lower bound.

| hand over when | URLs | titles | SOSD (u64) |
|---|---|---|---|
| zloc gives an internal node | 2.34-2.36 | 2.48-2.55 | |
| zloc reaches any sub-table | 2.46-2.55 | 3.26 | osm 8-12% slower |
| zloc reaches a second-level sub-table | 2.44 | 3.16 | osm, wiki_ts 6% slower |
| **two neighbouring leaves in the bucket start at one projection** | **2.50-2.51** | **3.11-3.16** | no bucket marked |
| the directory alone | 2.54-2.58 | 3.25-3.37 | |

- Marked buckets: 401 of 15530 on URLs, covering 99.4% of the leaves; 264 of 114174 on titles, covering
  89%.
- u64 keys (random; SOSD books, osm and wiki_ts at 10M and 100M) and synthetic strings mark **no bucket**:
  the starts of 8-byte keys always differ. The 2.5-9% measured on SOSD was all the prototype's own check
  (a bitmap lookup per get); in the real design that check is the entry's type.
- u64 keys do make sub-tables (85% of landings on osm go through one), and those are fast: the condition
  cannot be "needs a sub-table".

## 3. Design

### 3.1 The entry: a third kind

An entry (`entry.h`) is a leaf pair or a sub-table pointer (`next_at` all ones, the address >> 6 in the
low 44 bits). A segment pointer is a sub-table pointer with **bit 44 set**, which no table address
reaches:

```
sub-table    | HENT_SUB_MARK | 0 | table address >> 6   |
segment      | HENT_SUB_MARK | 1 | segment address >> 6 |      (the 0/1: bit 44)
```

`hent_is_sub` holds for both, so everything that must not overwrite a pointer (an event's rewrite, a
repair, a publication's check) protects segments with no change. What goes down into a pointer (the
landing, `fill`, `locate`, `find_entry`, freeing, sizing, the copy relay) asks `hent_is_seg` first.

### 3.2 The structure

A segment covers the leaves of one bucket `[start, end)`:

```
header   version (seqlock), try-lock, stale flag, levels, nodes per level
levels   an implicit multi-level directory: 16 heads per node (two cache lines), a prefix length per node
bottom   16 slots per node: head (8 B), leaf (u32 node number), route key; 12 filled when built, 4 left
         for splits
cold     each slot's route key: an offset and a length into an arena of key bytes (bump-allocated,
         1.5 times what the build needs)
```

- **Slot 0** is the leaf that holds the bucket's start, with the bucket's smallest key as its route key:
  every key that reaches the bucket is `>=` it (the same job as a sub-table's `below`). Slot `i >= 1` has
  leaf `Li` and its `lo` as route key.
- **Invariant** (as for every entry): a slot's leaf starts at or below its route key. A key between two
  neighbouring route keys is covered by that slot's leaf or one a few steps right of it.
- **A node's prefix** is the common prefix of its first route key and the next node's (for the last node:
  the `lo` of the first leaf past the bucket, kept as `bound`). Every key that reaches the node lies
  between those two, so it shares that prefix, and the heads taken past it order the entries.
- Entry `e` of level `k >= 1` is the first route key of node `e` of level `k - 1`, so children are
  implicit. A split only inserts inside a bottom node (§3.5), so the upper levels do not change between
  two builds.

Size: about `ceil(L / 12)` bottom nodes for `L` leaves. On URLs a segment holds about 200 leaves on
average (401 segments, 79k leaves), on titles about 270. The hot part (head and leaf) is 12 bytes a slot:
about 1.2 MB for all segments at 10M keys.

### 3.3 Landing

`zloc_land_at` takes the key along with its projection (two more registers). At a segment entry it calls
`zloc_seg_land` (out of line: the 8-byte-key hot path does not grow):

```
v = version (acquire); odd -> NULL (the tree descends)
node = root; on each level: kh = the key's head at the node's prefix;
    compare kh with the node's 16 heads at once -> position (equal heads: compare the route keys' bytes,
    out of line)
leaf = the bottom slot's leaf
version unchanged -> leaf; else NULL
```

The 16 heads are compared with AVX-512 where there is AVX-512, AVX2 where there is AVX2, and a
branch-free loop otherwise (the ThreadSanitizer build reads them word by word). Trees of 8-byte keys
never have a segment entry (§2), so their landing gains one comparison that never holds.

### 3.4 Where segments come from

**The condition**: two neighbouring leaves of a bucket start at one projection (the condition measured in
§2). zloc meets such buckets in two places:

1. **A whole-tree fit** (`fit_walk` → `build_step`). The walk marks a fence whose next leaf starts at the
   same projection (`dup`). `build_step` gives such a bucket **no sub-table**: it stays a leaf pair (valid,
   it walks) until a deepen turns it into a segment. A whole-tree fit reads no key bytes, so it stays
   spread over operations as a relay.
2. **A deepen** (`feedback.c` → `zloc_fit_bucket`). A bucket's fit **copies each leaf's `lo`** (only in a
   bucket's fit, at most `SP_ZLOC_DEEPEN_CAP` leaves; it runs in feedback, with no tree lock held, so it
   may allocate). With a `dup`, it builds a segment and publishes it as a sub-table is published (CAS on
   the bucket's entry); without, it builds a sub-table as before.

Every segment is the product of one bucket fit, the same path as a sub-table's deepen; the whole-tree fit
only marks where they belong. The ablation switch is `SP_ZLOC_MECH_SEGMENT` (off: such buckets get
sub-tables or leaf pairs as before).

### 3.5 Events (under the tree's locks: bounded, no allocation, no waiting)

`fill` and `locate` hand a segment entry to the segment (`seg_edit.c`):

- **split** (`left` gives `[right_lo, ...)` to `right`): take the segment's try-lock (if busy: mark it
  stale and stop; keys of `right` walk one step from `left`). Find the last slot whose route key is
  `<= right_lo`; if its leaf is not `left` (the segment is behind), mark it stale. Otherwise insert
  `(right_lo, right)` after it in its bottom node: version + 1 (odd), move the later slots right, write
  head, leaf and the route key's bytes (from the arena), version + 1. A full node or a full arena: no
  insert, mark stale.
- **unlink** (`dead`'s range goes to `left`) and **shift** (`leaf` gives `[old_lo, new_lo)` to `left`):
  every slot in the range that names the leaf that gave it up now names `left` (a word each; either leaf
  is a valid start for a reader in between). At most `SP_ZLOC_SET_CAP` slots; past that, stale. A shift
  then inserts `(new_lo, leaf)` as a split does.

Route keys never change, so heads, prefixes and upper levels stay; only slots inside a bottom node move.
Superfluous slots go at the next build.

### 3.6 Feedback

- A landing through a segment that hits returns at once, as every hit does.
- A landing that walked two or more steps, gave up, or was **rejected** (a slot naming a wrong leaf), or a
  segment marked stale: its bucket is fitted again (§3.4, item 2). The result is a new segment, or a
  sub-table or leaf pair if the shared starts are gone; it replaces the old entry with a CAS, and the old
  segment goes through EBR. A stale segment gets one try per change it missed; bad landings are counted
  (8, one in four sampled) before a fit.
- `repair` does not touch a segment (it is a pointer). There is no refit by range: a segment covers its
  whole bucket, whose range is fixed.

### 3.7 Copy relay, freeing, statistics

The copy relay moves segment pointers as it moves sub-table pointers; segments of dropped buckets are
retired with them. Freeing, retiring and sizing tell the two apart by type: a sub-table recursively, a
segment directly (its arena included).

### 3.8 Concurrency

- Readers take no lock. The entry is read with acquire (the segment's contents were released by the CAS
  that published it); inside, the seqlock: an odd or changed version gives no candidate.
- Writers: events under the segment's try-lock (events never wait); bucket fits under `z->building`,
  built privately and published by CAS, dropped if the CAS fails.
- Every replaced segment goes through `ebr_retire`.
- Every shared field is accessed through relaxed, acquire or release atomics, so tsan can check them. A
  torn read at worst lands on a wrong leaf, which the tree rejects.

### 3.9 The one rule that changed

No new tree service was needed: a bucket fit's `sp_node_cover` and `sp_node_kids` already give the
leaves' `lo`, the events already carry the keys, and `sp_key_bytes`, `sp_key_head`, `sp_key_cpl` let a
model read and copy bytes. What changed is a rule ([keys.md](keys.md) [D4]):

> before: persistent model state holds projections, never key handles.
> now: persistent model state holds projections or **copies of key bytes**, never key handles.

A handle points into the tree's memory, which may be freed; copied bytes belong to the model.

## 4. Memory and scale

| | leaves | segments, hot part | route-key copies |
|---|---|---|---|
| URLs, 10M | about 80k, 99% in segments | about 1.2 MB | about 4 MB (6 MB with the 1.5x room) |
| titles, 10M | about 80k, 89% in segments | about 1.1 MB | about 2 MB (3 MB) |
| strings, 100M | about 800k | about 12 MB (L3) | about 40-60 MB |
| u64, SOSD, synthetic | | 0 | 0 |

At 100M keys segments fit only in L3, so the gain should shrink, though an entry is about a third of an
internal node's and has no head ties. Not measured yet.

## 5. Open questions

- **Inserts in order** fill one segment quickly, and each full segment costs a bucket fit (about 200
  leaves). The cost is bounded per insert, but keys walk between fits.
- **A bucket with very many leaves** (one host with tens of thousands of pages) is beyond
  `SP_ZLOC_DEEPEN_CAP`: its fit does not finish. Either spread it as a relay, or let a segment grow
  (repeated projections cannot be split by a finer table).
- **AVX-512 is not on every x86**: the AVX2 and plain C paths should be measured on other machines too.

## 6. What the implementation changed

- **Unlink and shift redirect a range**, not a slot: after earlier redirects several slots may name one
  leaf, and when that leaf gives up its start (a shift), every slot whose route key falls in the range it
  gave up must change, or its leaf would start above its route key. At most `SP_ZLOC_SET_CAP` slots; if
  the range runs into the next bucket's segment, that one changes too.
- **A rejected landing counts as bad**: a slot naming a wrong leaf makes landings rejected, and the
  segment must be rebuilt.
- **A whole-tree fit carries no bytes**: marked buckets stay leaf pairs until a deepen. In practice they
  all become segments soon after a load, so no queue for them was needed.

## 7. Results (2026-10-19)

One-thread gets (harness, after a static load, 20M gets, Mops): URLs 1.78 → **2.45**, titles 2.32 →
**3.09** (prototype directory: 2.54 / 3.24). Instructions per get on u64: 266.3 → 267.3. SOSD, synthetic
strings and u64 make no segment, and their speed is unchanged.

sbench (10M keys, one machine, the version before segments and this one interleaved):

| | load | Cz1 | Cu1 | C16 | A1 | A16 | E1 | MB |
|---|---|---|---|---|---|---|---|---|
| URLs, before | 0.79 | 2.25 | 1.57 | 26.0 | 1.86 | 21.7 | 1.04 | 984 |
| URLs, segments | 0.86-0.88 | **2.99** | **2.16-2.18** | **32.1-34.5** | **2.29-2.31** | 21.2-25.3 | 1.13 | 990 |
| titles, before | 1.31 | 3.12 | 2.13 | 33.1 | 2.66 | 27.1 | 1.58 | 577 |
| titles, segments | 1.36-1.37 | **3.64-3.70** | **2.69-2.72** | 36.6-41.1 | **3.13-3.20** | 32.8-34.2 | 1.65-1.67 | 578 |
| HOT (URLs / titles) | 1.15 / 1.38 | 2.66 / 3.30 | 1.95 / 2.39 | 30.2 / 34.6 | 1.97 / 2.47 | 24.4 / 28.7 | 0.62 / 0.67 | 965 / 562 |

On synthetic strings (rand 32 / 128, prefix 32 / 128, mixed 64) both versions are within 1-5% (no
segments); load latency p99.99 80 µs against 87 µs, the slowest 5.0 ms against 4.6 ms.

On URLs and titles gets now beat HOT by 11-13%, and scans run at 1.8-2.5 times HOT's. Load is still the
slowest (half of FB+-tree's): that is the tree's insert path, not the model. Leaf tails (2026-11-10,
[leaf.md](leaf.md)) later raised string loads by 35-40% at one thread.
