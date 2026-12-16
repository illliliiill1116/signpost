# Segments: landing on a leaf where projections cannot tell leaves apart

zloc's tables find a leaf with arithmetic: a subtraction and a shift on the key's projection
([zloc.md](zloc.md) §2-§4). That fails where many leaves start at the same projection, as the pages of
one site do. In such a bucket the entry points to a **segment** instead: a small directory of the
bucket's leaves, searched by comparing the key's bytes. Everywhere else the tables stay as they are.

---

## 1. The problem

Before segments, zloc was slower than `nop` (no model at all) on strings that share local prefixes,
such as Common Crawl URLs and Wikipedia titles.

- The pages of one host, or titles that begin alike, have `lo` values that agree on the 8 bytes past the
  lens. They all start at one projection, and no table can separate them, however fine. zloc could only
  name an internal node above them (a "raised" entry) or let the landing walk.
- Almost all of a descent's cost is in the level just above the leaves: 1333 of 1677 cycles on URLs, 859
  of 1175 on titles. That level fits only in L3, and searching it is a chain of dependent L3 reads, with
  ties on the heads for URLs. A raised entry lands at that level, so it saves only the two cheap levels
  above it, about 300 cycles.
- To win, a landing has to reach the **leaf**, through a structure that fits in L2 and settles ties
  without reading records.

## 2. Why bucket by bucket

Two throwaway prototypes were measured first (one thread, a static tree of 10M keys, Mops):

- a **directory** of every leaf's `lo`: 16 heads a node compared at once, ties decided on copies of `lo`,
  always landing on the leaf;
- an **oracle** that hashes each key straight to its leaf, as an upper bound.

| | nop | zloc | directory | oracle |
|---|---|---|---|---|
| URLs | 1.93 | 1.75 | **2.58** | 2.75 |
| titles | 2.54 | 2.36 | **3.33** | 3.28 |
| u64 (8 random bytes) | 2.99 | **4.30** | 3.67 | 4.20 |
| synthetic strings (32-128 B) | 1.83-2.83 | **3.13-3.96** | 2.71-3.57 | 2.33-3.45 |

The directory wins only on the real strings. Everywhere else zloc's tables win by 6-19%, so the choice
is made bucket by bucket.

Several conditions for handing a bucket to a directory were tried: zloc lands on an internal node, it
goes through any sub-table, it goes through a second-level one. The one that keeps nearly all of the
directory's gain and costs other keys nothing is: **two neighbouring leaves of the bucket start at the
same projection**.

- On URLs it marks 401 of 15530 buckets, which hold 99.4% of the leaves. On titles it marks 264 of
  114174, with 89% of the leaves.
- 8-byte keys (random, SOSD) and synthetic strings mark none, because two 8-byte keys never share a
  start.
- "Goes through a sub-table" would be the wrong condition: on SOSD osm 85% of landings go through one,
  and they are fast.

## 3. Design

### 3.1 The entry

A segment pointer is a sub-table pointer with bit 44 set ([zloc.md](zloc.md) §3). No table address
reaches bit 44, so the two never clash:

```
sub-table    | HENT_SUB_MARK | 0 | table address >> 6   |
segment      | HENT_SUB_MARK | 1 | segment address >> 6 |      (the 0/1: bit 44)
```

`hent_is_sub` is true for both. So the code that must never overwrite a pointer (an event's rewrite, a
repair, a publication's check) protects segments without any change. The code that follows a pointer
down (the landing, `fill`, `locate`, `find_entry`, freeing, sizing, the copy relay) asks `hent_is_seg`
first.

### 3.2 The structure

A segment covers the leaves of one bucket `[start, end)`. It is a small B-tree of its own, built in one
go and afterwards changed only in its bottom level:

```
header   version (seqlock), try-lock, stale flag, levels, nodes per level
levels   16 heads per node (two cache lines) and a prefix length per node
bottom   16 slots per node: head (8 B), leaf (u32 node number), route key
         12 filled when built, 4 left free for splits
cold     the route keys' bytes: an offset and a length into an arena
         (bump-allocated, 1.5 times what the build needs)
```

- Each bottom slot pairs a **route key** with a leaf. Slot 0 is the leaf that holds the bucket's start,
  with the bucket's smallest key as its route key, so every key that reaches the bucket is at or above
  it (the job a sub-table's `below` does). Every other slot holds a leaf and that leaf's `lo`.
- The rule every entry keeps holds here too: a slot's leaf starts at or below its route key. A key
  between two neighbouring route keys is in that slot's leaf, or in one a few steps right of it.
- Each node has a prefix: the common prefix of its first route key and the next node's first (for the
  last node, the `lo` of the first leaf past the bucket, kept as `bound`). Every key that reaches the
  node lies between those two, so it shares that prefix, and heads taken past it order the node.
- The upper levels need no child pointers: entry `e` of a level is the first route key of node `e` one
  level down. A split only inserts inside a bottom node (§3.5), so the upper levels never change between
  two builds.

Size: about one bottom node per 12 leaves. On URLs a segment holds about 200 leaves on average (401
segments, 79k leaves), on titles about 270. The hot part (head and leaf) is 12 bytes a slot, about
1.2 MB for all segments at 10M keys.

### 3.3 Landing

`zloc_land_at` takes the key along with its projection (two more registers). At a segment entry it calls
`zloc_seg_land`, out of line so that the hot path for 8-byte keys does not grow:

```
v = version (acquire); odd -> NULL (the tree descends)
node = root
on each level:
    kh = the key's head at the node's prefix
    compare kh with the node's 16 heads at once -> position
    (equal heads: compare the route keys' bytes, out of line)
leaf = the bottom slot's leaf
version still v -> leaf, else NULL
```

The 16 heads are compared with AVX-512 where there is AVX-512, AVX2 where there is AVX2, and a
branch-free loop otherwise (the ThreadSanitizer build reads them word by word). Trees of 8-byte keys
never have a segment entry (§2), so their landing pays one extra comparison that is never true.

### 3.4 Where segments come from

A bucket becomes a segment when two neighbouring leaves in it start at the same projection (§2). zloc
notices such buckets in two places.

1. **A whole-tree fit** (`fit_walk` → `build_step`). The walk marks a fence whose next leaf starts at the
   same projection (`dup`). `build_step` gives such a bucket no sub-table. It stays a leaf pair, valid
   but walking, until a deepen turns it into a segment. The whole-tree fit reads no key bytes, so it can
   still be spread over operations as a relay.
2. **A deepen** (`feedback.c` → `zloc_fit_bucket`). A bucket's fit copies each leaf's `lo`. It runs in
   feedback with no tree lock held, so it may allocate, and a big one goes on as a relay like any other
   fit ([zloc.md](zloc.md) §7.5). If the fit saw a `dup` it builds a segment, otherwise a sub-table, and
   publishes it the same way: a CAS on the bucket's entry.

So every segment comes from one bucket fit, and the whole-tree fit only marks where segments belong.
`SP_ZLOC_MECH_SEGMENT` turns segments off for measurement: such buckets then get sub-tables or leaf
pairs.

### 3.5 Events

Events run under the tree's locks, so they must be bounded, allocate nothing and never wait. `fill` and
`locate` hand a segment entry to the segment (`seg_edit.c`).

- **Split** (`left` gives `[right_lo, ...)` to `right`):
  1. Take the segment's try-lock. If it is busy, mark the segment stale and stop. Keys of `right` then
     walk one step from `left` until the next fit.
  2. Find the last slot whose route key is at or below `right_lo`. If its leaf is not `left`, the
     segment is behind the tree: mark it stale.
  3. Otherwise insert `(right_lo, right)` after that slot in its bottom node. Make the version odd, move
     the later slots right, write the head, the leaf and the route key's bytes (into the arena), and make
     the version even again. If the node or the arena is full, mark the segment stale instead.
- **Unlink** (`dead`'s range goes to `left`) and **shift** (`leaf` gives `[old_lo, new_lo)` to `left`):
  every slot in the range that names the leaf that gave the range up now names `left`, one word per
  slot. A reader in between may see either leaf, and both are valid starts. At most `SP_ZLOC_SET_CAP`
  slots are rewritten, and past that the segment is marked stale. A shift then inserts
  `(new_lo, leaf)` as a split does.

Route keys never change, so heads, prefixes and upper levels stay valid. Only slots inside a bottom node
move. Slots that are no longer needed go at the next build.

### 3.6 Feedback

- A landing through a segment that hits returns at once, as every hit does.
- A landing that walked two or more steps, gave up or was rejected (a slot naming a wrong leaf), or that
  reached a segment marked stale, gets its bucket fitted again (§3.4, item 2). The result is a new
  segment, or a sub-table or leaf pair if the shared starts are gone. It replaces the old entry with a
  CAS, and the old segment goes through EBR.
- A stale segment gets one fit per change it missed. Bad landings are counted first (8, one in four
  sampled).
- Repair leaves segments alone, since their entry is a pointer. There is no refit by range either: a
  segment covers its whole bucket, and the bucket's range is fixed.

### 3.7 Copying, freeing and sizing

The copy relay moves segment pointers as it moves sub-table pointers, and retires the segments of
dropped buckets with them. Freeing, retiring and sizing tell the two apart by type: a sub-table is
walked recursively, a segment is freed directly with its arena.

### 3.8 Concurrency

- Readers take no lock. The entry is read with acquire, and the CAS that published the segment released
  its contents. Inside, the version works as a seqlock: an odd or changed version gives no candidate.
- Events change a segment under its try-lock and never wait for it. Bucket fits run under
  `z->building`, build privately, publish by CAS and are dropped if the CAS fails.
- Every replaced segment goes through `ebr_retire`.
- Every shared field is read and written with relaxed, acquire or release atomics, so ThreadSanitizer
  can check them. A torn read at worst lands on a wrong leaf, which the tree rejects.

### 3.9 What a model may keep

Segments needed no new tree service. A bucket fit gets the leaves' `lo` from `sp_node_cover` and
`sp_node_kids`, events carry the keys, and `sp_key_bytes`, `sp_key_head` and `sp_key_cpl` let a model
read and copy bytes. What they did need is a rule of the hint interface ([keys.md](keys.md)): a model's
lasting state holds projections or **copies of key bytes**, never key handles. A handle points into the
tree's memory, which may be freed. Copied bytes belong to the model.

## 4. Memory and scale

| | leaves | segments, hot part | route-key copies |
|---|---|---|---|
| URLs, 10M | about 80k, 99% in segments | about 1.2 MB | about 4 MB (6 MB with the 1.5x room) |
| titles, 10M | about 80k, 89% in segments | about 1.1 MB | about 2 MB (3 MB) |
| strings, 100M | about 800k | about 12 MB (L3) | about 40-60 MB |
| u64, SOSD, synthetic | | 0 | 0 |

## 5. Open questions

- **Inserts in order** fill one segment quickly, and each full segment costs a bucket fit of about 200
  leaves. The cost per insert is bounded, but keys walk between fits.
- **100M string keys**: the segments then fit only in L3, so the gain should shrink, although a segment
  slot is about a third the size of an internal node's entry and has no head ties. Not measured yet.

## 6. Results

10M keys, `sbench`. Runs of the build without segments and the build with them were interleaved, and a
range shows the spread over runs. Mops, and MB for memory. Cz1 and Cu1 are one-thread reads, zipfian
and uniform.

| | load | Cz1 | Cu1 | C16 | A1 | A16 | E1 | MB |
|---|---|---|---|---|---|---|---|---|
| URLs, without | 0.79 | 2.25 | 1.57 | 26.0 | 1.86 | 21.7 | 1.04 | 984 |
| URLs, segments | 0.86-0.88 | **2.99** | **2.16-2.18** | **32.1-34.5** | **2.29-2.31** | 21.2-25.3 | 1.13 | 990 |
| titles, without | 1.31 | 3.12 | 2.13 | 33.1 | 2.66 | 27.1 | 1.58 | 577 |
| titles, segments | 1.36-1.37 | **3.64-3.70** | **2.69-2.72** | 36.6-41.1 | **3.13-3.20** | 32.8-34.2 | 1.65-1.67 | 578 |
| HOT (URLs / titles) | 1.15 / 1.38 | 2.66 / 3.30 | 1.95 / 2.39 | 30.2 / 34.6 | 1.97 / 2.47 | 24.4 / 28.7 | 0.62 / 0.67 | 965 / 562 |

Gets on URLs and titles went from behind HOT to 11-13% ahead of it, at 6 MB more memory. 8-byte keys,
SOSD and synthetic strings make no segment, and their speed is unchanged (266 -> 267 instructions a get
on 8-byte keys). On a 2x EPYC 7402, which has no AVX-512, zloc with the AVX2 path leads the other
indexes by about 25% in one-thread gets on both data sets ([eval/out/README.md](../eval/out/README.md)).
