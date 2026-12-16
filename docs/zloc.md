# zloc: the hint model

zloc is the default hint model (`src/hint/models/zloc/`). This document explains it from the start,
with one small tree worked through by hand, and then collects what was measured about it and what was
tried and dropped.

**In short.** A table maps a key's leading bytes to the leaf that holds it, so most operations skip the
descent from the root. Where many leaves crowd into one bucket, the bucket gets a finer table of its own,
and where even that cannot tell leaves apart, a segment compares the key's bytes. The tables follow the
tree as it changes: small fixes as leaves split, a repair after each bad guess, and big rebuilds cut into
shares that many operations take in turn. A guess can be wrong, a result never.

Read in order:

- §1-§4: the data structures. §5 builds and queries an example tree with them.
- §6: segments, for keys that tables cannot tell apart.
- §7: how the tables keep up with a changing tree. §8: concurrency and memory.
- §9: what each mechanism earns. §10: what did not work.
- §11: files and parameters.

---

## 1. Where zloc sits

### 1.1 A guess that may be wrong

Every get, put and delete first asks the model where to start (`hint_land`), instead of descending from
the root. The answer is advice only. The tree checks it (`land_from`, `src/tree/walk.h`):

```
candidate n:
  locked, dead, another tree's, or n.lo > key   -> rejected: descend from the root
  n.lo <= key < n.hi                            -> HIT (if n is above the leaves, go down from it)
  n.lo <= key, key >= n.hi                      -> walk right, at most SP_HINT_MAX_HOPS (3) steps (WALKED),
                                                   else give up and descend (FALLBACK)
```

This works because of the **valid-start lemma** (`src/hint/hint.h`): any live node of the tree with
`lo <= key` is a legal place to start looking for `key`. Walking right from it reaches the node that
covers the key, and going down from there reaches the leaf. A node's `lo` can move up: a leaf's when it
gives its first keys to its left neighbour (a shift, [leaf.md](leaf.md#shorter-keys-in-the-node), "Fuller
leaves"), and a node's on any level when the first leaf under it is unlinked
([leaf.md](leaf.md#deletes-giving-nodes-back)). Each such change locks the node, its parent and its left
neighbour. The tree reads `lo` on landing under the version the operation then validates, so a node
that stopped being a valid start is rejected. zloc also hears of the changes to leaves (`on_shift`,
`on_unlink`); it names leaves only, so it needs to hear of nothing above them.

So nothing zloc does can change a result, only speed. An entry may be stale, point at a recycled node
or name the wrong leaf: the operation costs more, and stays correct. That is why the code below so
often gives up (a CAS that fails is dropped, work that does not fit a budget is left for later). The one
rule zloc keeps:

> An entry never names, for a key, a leaf that starts above that key (`lo > key`): such a candidate is
> rejected and the guess is wasted.

### 1.2 What the model sees

A model talks to the tree only through the hint interface (`hint.h`, *Decoupling*):

| direction | call | when | limits |
|---|---|---|---|
| tree → model | `hint_zloc_land(z, key)` | start of every operation | hot path: reads only zloc's own tables, never a node |
| tree → model | `hint_zloc_feedback(z, t, key, obs)` | end of the operation, no locks held | may do slow work: read nodes, build tables |
| tree → model | `hint_zloc_on_split / on_unlink / on_shift` | **while the tree holds node locks** | bounded work, no allocation, no waiting |
| model → tree | `sp_node_read`, `sp_node_ends`, `sp_node_kids`, `sp_node_cover` | feedback and relays | best effort: may see a node as it was a moment ago |

`hint_obs_t.outcome` says how the guess went: `HIT`, `WALKED` (`hops` steps right), `REJECTED`,
`FALLBACK` (gave up after 3 steps), `NONE` (no candidate).

### 1.3 Where it began, and the name

zloc began as a question: could a table indexed by a key's leading bytes, as in a radix tree, let an
operation skip the descent? It can, and it should stop at the leaf. A leaf finds a key among its up to
152 in one step, and a guess of the slot inside it was tried and made gets slower
([leaf.md](leaf.md), *Tried and not kept*).

**z**oom with **loc**al maintenance (nothing to do with Z-order curves). "Zoom": a table of the key space,
and finer tables where the keys are dense. "Local": nothing is ever rebuilt in one go except the first
table (the seed). A region that has gone bad is refitted on its own, and big jobs are cut into small
shares that ordinary operations take in turn (relays, §7.5).

---

## 2. Projections and the lens

Tables work on 64-bit integers. A key is a byte string of up to 255 bytes, and its **projection** is its
first 8 bytes read big-endian (`sp_key_proj`). Projection keeps order (`a < b` implies
`proj(a) <= proj(b)`) but loses information: different keys may share a projection. Only speed depends
on that.

**The lens** (`tab.h`). When all keys share a long prefix (URLs, paths, composite keys), their first 8
bytes are equal and every key would land in one bucket. So a whole-tree fit reads the smallest and the
largest key, takes their common prefix of `c` bytes, and projects from byte `off = c - SP_ZLOC_LENS_ROOM`
on (4 bytes of the prefix are kept, as room for keys that arrive later beyond either end):

```
smallest key   https://ex.com/item/0001
largest key    https://ex.com/item/9999
common prefix  "https://ex.com/item/"  = 20 bytes, off = 16

key                         projection
https://ex.com/item/5000    "tem/5000"   (the 8 bytes from off)
apple                       0            (below the prefix)
zebra                       UINT64_MAX   (above the prefix)
```

The projection stays monotone over all keys. When feedback sees keys outside the prefix in the tree
(it reads the leaf the operation ended on), the whole tree is fitted again with a new lens. The lens is
stored after the top table's entries. `off == 0` (8-byte keys) is the plain projection, and the lens
branch is kept out of line (`zloc_land_through_lens_`): inlined, it cost 3-6% of a get on 8-byte keys.

**Where a leaf starts.** Entries are built from each leaf's start, `zloc_start(lo)`: the least projection
at and above which every key is `>= lo`. That is `lo`'s projection when the projection is all of `lo`
(every 8-byte key), else one more. This is what keeps rule §1.1 for keys of any length.

From here on, "key" means a projected key unless said otherwise.

---

## 3. Entries

A table cuts the projected key space into buckets of `2^shift` keys. Each bucket has one 8-byte entry
(`entry.h`). With `IDX = SP_ARENA_BITS` (25: nodes are named by 25-bit numbers):

```
leaf pair    63          2*IDX | 2*IDX-1      IDX | IDX-1        0
             |    next_at      |      next        |     leaf     |

sub-table    | HENT_SUB_MARK   | 0 (bit 44) | table address >> 6   |
segment      | HENT_SUB_MARK   | 1 (bit 44) | segment address >> 6 |
```

- `leaf`: the leaf that holds the bucket's start `s`.
- `next`: the first leaf that starts strictly inside the bucket (0: none).
- `next_at`: where `next` starts, as an offset from `s` in units of `2^unit`, **rounded up**.

A key goes to `next` if its offset into the bucket, in units, is `>= next_at`, else to `leaf`
(`hent_pick`). With 14 bits for `next_at`, a bucket wider than `2^14` counts in coarser units. Rounding
up keeps rule §1.1: suppose `next` starts at offset 1000 and the unit is 64.

- Rounded down to 15 (offset 960): keys at 960..999 would go to `next`, which starts at 1000. Wrong.
- Rounded up to 16 (offset 1024): keys at 1000..1023 go to `leaf` and walk one step right. Slower, valid.

An entry whose `next_at` is all ones is a pointer: to a sub-table (§4), or, with bit 44 set, to a
segment (§6). Everything that rewrites leaf pairs (events, repair) checks `hent_is_sub` first, so a
pointer is never overwritten by accident.

---

## 4. Tables and the hierarchy

```c
typedef struct zloc_tab {
    uint64_t base;          /* projected key where bucket 0 starts */
    uint64_t nbuckets;
    uint64_t below;         /* sub-tables: the entry for keys below base */
    unsigned shift;         /* buckets are 2^shift keys wide */
    uint16_t depth;         /* 0 for the top table */
    uint16_t unit;          /* the unit of next_at */
    uint32_t bad_landings;  /* sampled bad landings (racy: a hint) */
    uint32_t lens_off;      /* top table: the lens' offset */
    uint64_t entry[];       /* nbuckets entries; a top table's lens follows */
} zloc_tab_t;
```

A table covers `[base, base + nbuckets * 2^shift)`. A key's bucket is `(key - base) >> shift`, one
subtraction and one shift.

The rules for the hierarchy (`zloc.h`, `build.c`):

1. A bucket in which `SP_ZLOC_T` (4) or more leaves start gets a sub-table instead of a leaf pair.
2. **A sub-table is fitted to those leaf starts, not to its parent's bucket**: it covers the first
   start to the last. A dense cluster in an otherwise empty part of the key space is then two levels
   down, not as many levels as it takes to halve the bucket down to it.
3. Keys of the parent bucket below the sub-table's base belong to the leaf that holds the bucket's start:
   the sub-table's `below` entry.
4. Keys above the sub-table's last bucket take its last bucket.
5. The top table has neither: outside its range zloc has no candidate (NULL) and the tree descends.
6. At most `SP_ZLOC_MAXDEPTH` (8) levels of sub-tables.

Table geometry (`build_table`):

- The bucket count aimed for is about `SP_ZLOC_BPL` (2) per leaf start, at least 8, rounded up to a power
  of two.
- The width `2^shift` spreads the range over that many buckets.
- The bucket count is then what that width needs (at most `2^28`).

The top table's range is the smallest key to the largest plus a quarter, as room for keys that keep
growing. A sub-table starts one below its first leaf start: a run of leaves whose `lo` share a
projection starts one past it (§2), but its keys land at it.

---

## 5. A worked example

All numbers below follow the formulas in the code, so you can check them against it. To keep the
arithmetic small, keys are small integers and a key's projection is the key itself. (The real seed
waits for `SP_ZLOC_MIN_LEAVES` = 64 leaves, and the tests lower it. Here 7 will do.)

### 5.1 The tree

| leaf | range `[lo, hi)` |
|---|---|
| L1 | `[MIN, 100)` |
| L2 | `[100, 300)` |
| L3 | `[300, 310)` |
| L4 | `[310, 320)` |
| L5 | `[320, 330)` |
| L6 | `[330, 500)` |
| L7 | `[500, MAX)` |

The smallest key in the tree is 20, the largest 600. Four leaves start between 300 and 330: real data
is like that, dense in places.

**Why a flat table is not enough.** Cut `[20, 788)` into 12 equal buckets of 64. Bucket 4, `[276, 340)`,
holds the end of L2 and the starts of L3, L4, L5 and L6. One entry per bucket cannot serve them all: if
it names L2, key 335 walks L2 → L3 → L4 → L5 → L6, four steps, more than the three allowed, and the
guess is lost. zloc answers with two things: an entry names two leaves (§3), and a crowded bucket gets
a table of its own (§4).

### 5.2 Fences

A fit starts from the **fences**: each leaf and where it starts, left to right (`fit_walk`, `fit.c`). It
reads them from the level-1 nodes (`sp_node_kids`): one node read lists about a hundred leaves.

| i | fence | start |
|---|---|---|
| 0 | L1 | 0 (fence 0 is the leaf that holds the range's start) |
| 1 | L2 | 100 |
| 2 | L3 | 300 |
| 3 | L4 | 310 |
| 4 | L5 | 320 |
| 5 | L6 | 330 |
| 6 | L7 | 500 |

### 5.3 The top table

`setup_whole`, then `build_table`:

```
base   = smallest key           = 20
last   = largest + a quarter    = 600 + (600 - 20) / 4 = 745
span   = last - base + 1        = 726
want   = 2^ceil(log2(max(8, 7 fences x 2))) = 16 buckets
shift  = ceil(log2(726)) - log2(16) = 10 - 4 = 6     (buckets 64 wide)
nbuckets = ceil(726 / 64)       = 12                 (covers [20, 788))
```

### 5.4 Filling it

`build_step` takes each bucket `[s, s + 64)` and finds the fences that start **strictly inside** it
(`s < start < s + 64`: a leaf that starts exactly at `s` is the one holding `s`). The fence before them
holds `s` and becomes the entry's `leaf`. None inside: `{leaf}`. One to three: `{leaf | next @ offset}`.
Four or more (`SP_ZLOC_T`): a sub-table.

| bucket | range | starts inside | holds `s` | entry |
|---|---|---|---|---|
| 0 | [20, 84) | none | L1 | `{L1}` |
| 1 | [84, 148) | L2 (100) | L1 | `{L1 \| L2 @16}` |
| 2 | [148, 212) | none | L2 | `{L2}` |
| 3 | [212, 276) | none | L2 | `{L2}` |
| **4** | **[276, 340)** | **L3, L4, L5, L6** | L2 | **sub-table** |
| 5 | [340, 404) | none | L6 | `{L6}` |
| 6 | [404, 468) | none | L6 | `{L6}` |
| 7 | [468, 532) | L7 (500) | L6 | `{L6 \| L7 @32}` |
| 8-11 | [532, 788) | none | L7 | `{L7}` |

(`{A | B @q}`: leaf A, next B, B starts q past the bucket's start.)

### 5.5 The sub-table of bucket 4

```
first start = 300, last start = 330, 4 starts
base   = 300 - 1 = 299           (a sub-table starts one below its first start, §4)
below  = L2                      (keys of the bucket below 299)
span   = 330 - 299 + 1 = 32
want   = 2^ceil(log2(max(8, 4 x 2))) = 8
shift  = ceil(log2(32)) - 3 = 2  (buckets 4 wide)
nbuckets = ceil(32 / 4) = 8      (covers [299, 331))
```

| sub-bucket | range | starts inside | holds `s` | entry |
|---|---|---|---|---|
| 0 | [299, 303) | L3 (300) | L2 | `{L2 \| L3 @1}` |
| 1 | [303, 307) | none | L3 | `{L3}` |
| 2 | [307, 311) | L4 (310) | L3 | `{L3 \| L4 @3}` |
| 3 | [311, 315) | none | L4 | `{L4}` |
| 4 | [315, 319) | none | L4 | `{L4}` |
| 5 | [319, 323) | L5 (320) | L4 | `{L4 \| L5 @1}` |
| 6 | [323, 327) | none | L5 | `{L5}` |
| 7 | [327, 331) | L6 (330) | L5 | `{L5 \| L6 @3}` |

The builder uses an explicit stack, not recursion: on reaching top bucket 4 it pushes the sub-table and
fills it before going on with top bucket 5. So it can stop at any bucket when its budget runs out and
resume later, which the relays need (§7.5).

```
top table  base 20, shift 6, 12 buckets
  0     1          2     3     4      5     6     7           8-11
 {L1} {L1|L2@16} {L2} {L2} [sub] {L6} {L6} {L6|L7@32} {L7}
                               |
                               v
       sub-table  base 299, shift 2, 8 buckets, below {L2}
         0          1     2         3     4     5         6     7
        {L2|L3@1} {L3} {L3|L4@3} {L4} {L4} {L4|L5@1} {L5} {L5|L6@3}
```

The tables are private until the last bucket is filled. Then one CAS makes the new top table live
(publication, §7.5).

### 5.6 Lookups

`hint_zloc_land` → `zloc_land_at` (`tab.h`):

```
bucket = (key - base) >> shift            outside the top table: NULL
entry  = acquire load of the bucket's entry
  leaf pair  -> pick leaf or next (§3)
  sub-table  -> key below its base: `below`, else its bucket (past its last: the last), repeat
  segment    -> search the segment by the key's bytes (§6)
```

| key | path | candidate | covering leaf | outcome |
|---|---|---|---|---|
| 10 | below the top table's base | none | L1 | descend |
| 50 | bucket 0 | L1 | L1 | HIT |
| 95 | bucket 1, offset 11 < 16 | L1 | L1 | HIT |
| 120 | bucket 1, offset 36 >= 16 | L2 | L2 | HIT |
| 290 | bucket 4 → sub, 290 < 299 | `below` L2 | L2 | HIT |
| 315 | bucket 4 → sub bucket (315-299)>>2 = 4 | L4 | L4 | HIT |
| 335 | bucket 4 → sub, past the last bucket: bucket 7, offset 3 >= 3 | L6 | L6 | HIT |
| 1000 | past the top table | none | L7 | descend |

Key 335, which took four steps with a flat table, now lands directly. No lock, no retry and no node
read on the way: only zloc's own tables, one dependent load per level.

---

## 6. Segments: where projections cannot tell leaves apart

On URLs and titles many leaves start at the same projection (the pages of one site, titles that begin
alike): their `lo` agree on the 8 bytes past the lens. No table can separate them, however deep. Such a
bucket gets a **segment** (`seg.h`) instead: a small directory of the bucket's leaves (nodes of 16
entries, a level or a few) that compares the key's bytes against copies of their `lo`, all 16 entries
of a node at once, and lands on the leaf. 8-byte keys never make one (their starts are all distinct).
The design, the measurements behind it and the results are in [segments.md](segments.md).

---

## 7. Keeping up with the tree

The tree changes all the time. zloc follows it with repairs of different sizes, cheapest first:

| what happens | reaction | where | cost |
|---|---|---|---|
| a leaf splits, is unlinked, or gives its first entries to its left neighbour | rewrite the entries it moved (under the tree's locks) | `events.c` | at most `SP_ZLOC_SET_CAP` (64) entries |
| a landing walked or was rejected | repair the entry that served it | `feedback.c` | one node read, one CAS |
| a bad landing in a crowded leaf-pair bucket | deepen: the bucket becomes a sub-table, or a segment | `feedback.c` → `fit.c` | a fit of the bucket |
| bad landings past a sub-table's range | refit the sub-table | `feedback.c` → `fit.c` | a fit of the parent bucket |
| a segment missed a change, or lands badly | fit its bucket again | `feedback.c` → `fit.c` | a fit of the bucket |
| keys above the top table | copy relay: a top table with more buckets | `copy.c` | spread over operations |
| the tree has doubled, or keys left the lens | whole-tree fit relay | `fit.c` | spread over operations |

### 7.1 Events: a leaf splits

In the example, L2 `[100, 300)` splits at 200 into L2 `[100, 200)` and L2' `[200, 300)`. The tree calls
`hint_zloc_on_split` while it holds the locks, with `left = L2, right = L2', right_lo = 200,
right_hi = 300, succ = L3`. Two steps:

**(a) Buckets that start in `[200, 300)` now belong to L2'** (`fill`):

- top bucket 2 `[148, 212)` starts before 200: left to step (b).
- top bucket 3 `[212, 276)`: `{L2'}` (L3 starts at 300, outside this bucket: no next).
- top bucket 4 is a sub-table whose base 299 is in the range: its `below` becomes `{L2'}`. `fill` goes
  into it: sub-bucket 0 starts at 299, in the range: `{L2' | L3 @1}`. Sub-bucket 1 starts at 303: done.

**(b) The bucket that contains 200 but starts before it** (top bucket 2): its `leaf` stays L2, which
still holds 148. L2' now starts inside it, so it becomes its `next`: `{L2 | L2' @52}`.

```
top bucket 2:     {L2}          ->  {L2 | L2'@52}
top bucket 3:     {L2}          ->  {L2'}
sub below:        {L2}          ->  {L2'}
sub bucket 0:     {L2 | L3@1}   ->  {L2' | L3@1}
```

Check: key 180 → bucket 2, offset 32 < 52 → L2. Key 250 → bucket 3 → L2'. Key 290 → `below` → L2'.

The work is bounded (the locks are held): at most 64 entries. An entry left unrewritten still names L2,
whose `lo` (100) is below every key it serves: valid, one step slower, and repair (§7.2) fixes it later.
A rule in step (b): if `left` itself starts inside the bucket and is already its `next`, the entry stays
(it can name only one next, and keys of `right` then walk one step).

`on_unlink` (an emptied or sparse leaf goes, its left neighbour takes its keys and range) and
`on_shift` (a full leaf gives its first entries to its left neighbour, so it starts higher) are the same
with the range going left.
A leaf that gives entries to its **right** neighbour needs no event: the neighbour now starts lower,
which every stored pointer allows.

### 7.2 Repair and deepen: a hot spot

Now keys pour into `[404, 468)` (top bucket 6, `{L6}`), and L6 `[330, 500)` splits again and again:

| event | new leaf | bucket 6 becomes | why |
|---|---|---|---|
| L6 splits at 410 | A `[410, 500)` | `{L6 \| A @6}` | A starts inside: the next |
| A splits at 430 | B `[430, 500)` | unchanged | left (A) is already the next |
| B splits at 450 | C `[450, 500)` | `{L6 \| C @46}` | left (B) is not the next: C is |
| C splits at 460 | D `[460, 500)` | unchanged | left (C) is already the next |

Four leaves start in bucket 6 now, and no pair can serve them. A get of 445: bucket 6, offset 41 < 46 → L6,
which walks L6 → A → B: two steps. The tree reports `WALKED, hops = 2` in the feedback, after the
operation, with no lock held (`hint_zloc_feedback_slow`):

1. **Repair.** Read the leaf the operation ended on (B, `lo` 430). B starts inside the bucket, so it
   becomes the next: `{L6 | B @26}`. One CAS, and if it fails, never mind. (A key that went to the entry's
   `next` and walked on from it does not repair: the entry is not stale, the bucket just holds more
   leaves than a pair names. Rewriting the next for each such key only moved the walk elsewhere, at a
   node read and a store each time: 10% of the instructions on Wikipedia titles.)
2. **Bad?** Two or more steps right, or gave up. One step is not bad: repair is enough.
3. **Crowded?** A bad landing can also come from a stale entry (repair just fixed it). So first a cheap
   check (`crowded`): from the entry's leaf, follow the chain and count leaves whose keys land in the
   bucket: A (410), B (430), C (450), D (460). Four, `>= SP_ZLOC_T`: crowded.
4. **Deepen.** Fit the bucket (`zloc_fit_bucket`): the same steps as §5 on one bucket. Fences L6 (holds
   404), A 410, B 430, C 450, D 460. The sub-table runs from 409 (one below A) to the last start plus a
   quarter, kept inside the bucket: 467. 8 buckets of 8:

   ```
   sub-bucket  [409,417) [417,425) [425,433) [433,441) [441,449) [449,457) [457,465) [465,473)
   entry       {L6|A@1}  {A}       {A|B@5}   {B}       {B}       {B|C@1}   {C|D@3}   {D}
   below {L6}
   ```

   Publication finds bucket 6 again from the current top table (`find_entry`), checks it is still the
   leaf pair the fit started from, and swaps in the sub-table pointer with one CAS.

Key 445 now lands on B directly. A small fit like this one runs at once, inside the feedback. A big one
(hundreds of leaves) continues as a relay (§7.5).

If the walk finds leaves in the bucket that start at the **same** projection (§6), the bucket becomes a
segment instead.

### 7.3 Refit: a sub-table outgrown

Back to the sub-table of §5.5: it covers `[299, 331)`, its parent bucket is `[276, 340)`, and keys 331-339
take its last bucket. Now L6 splits at 333 and 336, into R and S. A get of 338: the last sub-bucket,
`{L5 | L6 @3}`, gives L6, which walks L6 → R → S: two steps.

`locate` marks this `above`: the key is past the sub-table's range.

- **No repair.** That entry serves `[327, 331)`. 338 only borrows it, and rewriting it would spoil it for
  its own keys.
- **Count.** One bad landing in four is counted on the sub-table (`count_bad`). At `max(8, nbuckets / 4)`
  counted (here 8, about 32 bad landings), it is time: a refit reads leaves, and the threshold makes
  the wasted landings pay for it first.
- **Refit** the parent bucket `[276, 340)` from the leaves as they are now: L2' (holds 276), L3 300, L4
  310, L5 320, L6 330, R 333, S 336. The new sub-table covers them. Publication checks that the parent
  bucket still holds the same old sub-table (`old_entry`), swaps, and retires the old one through EBR.

### 7.4 Segments keep up

Events change a segment in place, under its own try-lock (`seg_edit.c`): a split inserts a slot after
its left leaf's, and an unlink or a shift redirects the slots of the leaf that gave its range. Readers take
no lock: a writer makes the segment's version odd while it moves slots, and a landing that saw an odd or
changed version gives no candidate. A change the segment cannot take (its node is full, its lock is
busy) marks it **stale**, and the next landing through it that is not a hit fits its bucket again. So does a
segment whose landings are bad often enough (8 counted).

### 7.5 Relays: big work in small shares

Some work is big: refitting the top table of a tree with a million leaves reads a million fences. Done
by the operation that noticed, that one operation would stall for milliseconds.

So the work is cut into shares of `SP_ZLOC_RELAY_STEP` (256) units, about a microsecond each, and many
ordinary operations each take one. The last one publishes.

```
time ->
T1: get -+                        get          get -+
         +- share 1 (1 us)                          +- share 4
T2:      put   put -+                 put
                    +- share 2
T3:  get     get        get -+          get -+
                             +- share 3      +- share 5: done, CAS publishes
```

Readers go on using the old tables the whole time.

- `z->duty` is set while there is work. Every feedback looks at it: an operation that missed takes a
  share, and of those that hit, one in `SP_ZLOC_RELAY_EVERY` (8) per thread does.
- Taking a share means taking `z->building` (single flight). **Nobody waits**: who does not get it goes
  on with its own operation.
- A unit is a rough cost: a fence read 4, a descent 64, a bucket filled 3, a leaf read 64, an entry
  copied 1.
- To be resumable, everything keeps its place. `fit_walk` remembers the key it reached (`resume`) and
  the level-1 node it was on (checked before reuse). `build_step` keeps an explicit stack. A fit
  remembers its phase (`PROBE → WALK → KMIN → KMAX → BUILD`). All of it lives in `z->relay` (`relay.h`)
  and belongs to whoever holds `building`.
- A relay reads the tree as it was during its steps, so its entries may miss later splits. They are still
  valid hints, and repair takes them up.

**The whole-tree fit relay** (`fit.c`) is §5 spread out: started when the tree has doubled since the top
table was fitted (`on_split` sets `want_whole`, a sampled operation starts it), when keys fall outside
the lens, or when the top table has run far ahead of the leaves. Publication is a CAS on `z->top`. If
the top table was replaced meanwhile, the work is dropped.

**The copy relay** (`copy.c`): keys keep arriving above the top table (inserts in increasing order: 800,
810, 820 ... past 788 in the example). Their lookups get no candidate, and feedback counts them. After
16 counted (about 64), the top table gets a copy with twice the buckets of the same width:

```
old top  base 20, shift 6, 12 buckets   covers [20, 788)
new top  base 20, shift 6, 24 buckets   covers [20, 1556)
  buckets 0-11: copied as they are (sub-tables and segments too: shared, not copied)
  buckets 12-23: empty, the first lookups there get no candidate, and repair fills them in
```

The old array alone is retired (`zloc_retire_alone`): its sub-tables live on in the new one. A range that
moves up while its bottom is deleted (a sliding window) leaves buckets below whose keys are all gone:
their leaves were unlinked, and the entries name what took their range. The
copy relay first **seeks** past the buckets whose leaves hold no keys and drops them, and the new table
gets what is left plus a quarter. A top table that already has four times the buckets the leaves need
(keys that leap over voids) gets a whole-tree fit instead, which also compacts.

While a copy runs, no deepen or refit starts: they would publish into the old top table after its
bucket was copied, and the new one would never see them.

**Small fits** (deepen, refit, a segment's bucket) first run at once, up to `32 * SP_ZLOC_DEEPEN_CAP`
units. Only a big fit (512 fences or more) that does not finish goes on as the relay. A small one that
stopped (typically at a node being written, at the hot end of the tree) is dropped, because handing it
on would keep every thread's sampled operations queuing for `building`.

### 7.6 A tree's life

```
fewer than 64 leaves     no table: land gives NULL, every operation descends
64 leaves (on_split)     want_whole + duty: the next sampled operation builds the seed in one go
                         (the tree is small: this is the only build in one go)
from then on             split / unlink / shift: events rewrite entries
                         a missed landing: repair
                         a crowded bucket: deepen (a sub-table, or a segment)
                         a sub-table outgrown: refit
                         a stale segment: fit again
                         keys above the top table: copy relay
leaves doubled, keys outside the lens, a top table far too wide
                         whole-tree fit relay, and one CAS replaces the hierarchy
```

---

## 8. Concurrency and memory

- **Readers** do acquire loads only: no lock, no retry, no write.
- **Entries** are written with relaxed stores (events, under the tree's locks) or CAS (repair, the
  events' fix-ups), and a failed CAS is dropped. Sub-table and segment pointers are published with a
  release CAS and read with acquire, so a reader that sees the pointer sees the filled table.
- **Structural changes** (fits, copies) run under `z->building`, single flight, and their state belongs
  to the holder. Tables are built privately and published with one CAS. Publication checks that what it
  replaces is still what the fit started from, and drops the work otherwise.
- **Reclamation**: every replaced table or segment goes through EBR (`ebr_retire`) and is freed only
  after every operation that could hold it has left. `zloc_retire_tree` takes a table with everything
  below it, `zloc_retire_alone` only the array (after a copy, its sub-tables are shared with the new top).
- **Counters** (`leaves`, `bad_landings`, `rng`) are racy on purpose: they only decide when to act.
- **Layout of `hint_zloc_t`**: `top` and `duty`, read by every landing and feedback, share a cache line.
  `building` has its own, because trying it must not take the line the landings read. `building_trylock`
  reads before its CAS: a failed CAS takes the line too.
- **Tests**: `test/t_zloc.c` grows trees, inserts in order and slides windows, checks that nothing is
  rebuilt in one go after the seed, and that at rest every table is well formed and every entry names a
  node whose `lo` is at or below every key it can serve. Its `frozen` flag turns repairs and relays off,
  so events can be checked alone. The whole test suite also runs against `chaos`, a model that proposes
  hostile candidates.

---

## 9. What each mechanism earns

Every mechanism can be turned off to measure it, with `SP_ZLOC_OFF` (`src/base/config.h`), and
`make ablation` (`eval/ablation.py`) measures each in turn. Two kinds of evidence:

- **eval** (`eval/out/ablation.tsv`): the landing scenarios of `eval/eval.c`, single-threaded
  and deterministic. `gain` is the geometric mean of the model's gain in node visits over `nop`. With
  everything on it is 2.106. "phases −5%": scenario phases that lose more than 5% of their gain.
- **hardware**: wall-clock throughput on the desktop of `eval/out/` (AMD Ryzen 7 9800X3D), 10M keys, one
  thread, and EVENTS and REPAIR also at 16 threads.

| off | eval gain | phases −5% | on hardware, when it is off |
|---|---|---|---|
| (none) | 2.106 | 0 | |
| SUBTABLES | 1.116 | 44 | the gain is almost gone (one flat table) |
| NEXT | 1.658 | 87 | |
| REGROW | 1.512 | 68 | |
| DEEPEN | 1.999 | 19 | (eval: in the worst phase 40% of gets land within one step, 92% with it) |
| REFIT | 2.030 | 5 | (eval: in the worst phase 40% of gets land within one step) |
| REPAIR | 2.100 | 3 | 1 thread: churn −7%, shift −10.6%, URLs scan −7% |
| EVENTS | 2.081 | 2 | YCSB load −8%, other 1-thread scenarios within ±4%. 16 threads: append −14%, URLs YCSB A −25-30% in half the runs |
| COPY | 2.103 | 1 | shift −14% |
| CROWDED | 2.106 | 0 | append/pareto −12% |
| LENS | 2.106 | 0 | strings sharing a prefix: gets 9 times slower |
| RELAY | 2.108 | 0 | same throughput, but one operation stalls 2-6 ms where a fit or copy would be spread |
| SEGMENT | (not in the eval) | | one-thread gets on URLs 2.45 → 1.78 Mops, on titles 3.09 → 2.32 ([segments.md](segments.md)) |

Each one pays somewhere. The eval cannot see what LENS, CROWDED and RELAY do (its keys are 8-byte
integers, and it counts node visits, not time), which is why the hardware column is there. The eval
numbers predate segments and leaf tails, and `make ablation` refreshes them.

---

## 10. Tried and not kept

- **Deeper lenses, raised entries**. For string keys that tables cannot tell apart: a sub-table
  projecting from its own common prefix, then entries that name an internal node above the crowded
  leaves. Both lost to plain `nop` on URLs: the descent's cost is almost all in the level just above the
  leaves, which a raised entry still searches. Replaced by segments ([segments.md](segments.md)).
- **No events**. A hint API with only `land` and `feedback`, immutable segments: about 400 lines fewer.
  Level at one thread, but at 16 threads append −14% (median of 8) and URLs YCSB A −25-30% in half the
  runs: without events, sixteen threads CAS the same stale entries to repair them (3.6 times the
  repairs), and segments stay one step stale after a concurrent load.
- **Per-table lenses**. A sub-table with a lens of its own instead of segments, as the unification of the
  two. On Common Crawl URLs (9.5M keys) 51.6% of gets hit against 99.0% with segments, 16k tables reached
  the depth limit against 30 tables and 241 segments, and gets fell from 3.1 to 1.8 Mops. A table
  resolves 8 bytes past one divergence point per level, and URL leaves diverge at every depth. A segment
  compares whole keys at each node.

---

## 11. Files and parameters

| file | what | look for |
|---|---|---|
| `src/hint/hint.h` | the hint interface, the valid-start lemma | why a model may be wrong |
| `src/hint/types.h` | `hint_obs_t`, events, the tree's services | what a model is told |
| `zloc/zloc.h` | overview, `hint_zloc_t`, `land`, the feedback fast path | |
| `zloc/entry.h` | the 8-byte entry | `hent_make`, `hent_pick`, pointers |
| `zloc/tab.h` | `zloc_tab_t`, the lens, `zloc_land_at` | the whole hot path |
| `zloc/seg.h`, `seg.c`, `seg_edit.c` | segments: layout, landing, building, event edits | |
| `zloc/relay.h` | the state of builds and relays | |
| `zloc/internal.h` | `locate` (the landing's path, returning where), cross-file calls | |
| `zloc/build.c` | `build_table`, `build_step` | geometry, when a bucket gets a sub-table |
| `zloc/fit.c` | the fit relay's phases, publication, `zloc_fit_bucket` | |
| `zloc/copy.c` | the copy relay | seeking, shared sub-tables |
| `zloc/events.c` | `on_split`, `on_unlink`, `on_shift` | bounded rewrites under locks |
| `zloc/feedback.c` | repair, deepen, refit, duty | every decision |
| `zloc/lens.c` | the lens probe, keys made back from projections | |
| `zloc/tab.c` | freeing, retiring, sizes | |
| `src/tree/walk.h` | `land_from`, `land_leaf`, `land_done` | where the observation comes from |

| parameter (`src/base/config.h`) | default | meaning |
|---|---|---|
| `SP_ZLOC_T` | 4 | leaf starts in a bucket that make it a sub-table |
| `SP_ZLOC_BPL` | 2 | buckets per leaf start |
| `SP_ZLOC_MAXDEPTH` | 8 | levels of sub-tables |
| `SP_ZLOC_MIN_LEAVES` | 64 | leaves before the seed |
| `SP_ZLOC_DEEPEN_CAP` | 1024 | leaves one deepen or refit covers (also sizes a fit done at once) |
| `SP_ZLOC_RELAY_STEP` | 256 | units in one share of a relay (about 1 µs) |
| `SP_ZLOC_RELAY_EVERY` | 8 | while a relay runs, one hit in this many (per thread) takes a share |
| `SP_ZLOC_LENS_ROOM` | 4 | bytes of the common prefix kept in the projections |
| `SP_ZLOC_SET_CAP` | 64 | entries one split, unlink or shift may rewrite under the locks |
| `SP_ZLOC_OFF` | 0 | mechanisms turned off, for measurement only (§9) |

### Details that are easy to trip on

- **`locate` and `zloc_land_at`** walk the same path, but `locate` returns where the entry is (table,
  bucket, parent) so that it can be rewritten. A key below a sub-table's base gets nothing from it
  (`below` is not repaired), and it stops at a segment without going in.
- **`fill` skips the bucket that contains `from` but starts before it**: that bucket's `leaf` must not
  change, only its `next`, so `on_split` and the unlink path handle it after `fill`.
- **Fence 0** is overwritten by every leaf that starts at or below the fitted range's start, so the last
  one, the leaf that holds the start, stays. Later fences must start strictly higher, and one read out of
  order across a concurrent change is skipped. A leaf that starts where the previous fence does marks
  it `dup`: the bucket is a candidate for a segment.
- **Publication finds the bucket again** from the current top table (`find_entry`) instead of keeping a
  pointer: a long fit may outlive the table it started in (a copy relay replaced it). Lens, depth, width,
  start and the old entry must all match, or the work is dropped. The next bad landing will ask again.
- **The bad-landing counter restarts** at every attempt, whether or not the fit publishes, so a refit
  that cannot help is not retried on every landing.
- **A hit through a node above the leaves**: zloc only names leaves, so the entry names a node number
  that was recycled as an internal node. Not counted as bad, since an event or a fit replaces it.
