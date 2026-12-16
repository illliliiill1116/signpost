# Leaf layout: prefix truncation and head width (phase 3 design)

Status: decisions [L1] to [L4] taken as recommended (2026-10-03). 3a, 3b and 3c done (results under
"Phases and gates"; 3c chose W = 4); 3d only if needed. Follows docs/keys.md (phases 1 and 2 done).
Leaf tails (inserts appended, a leaf put in order only when something needs it) added 2026-11-10: their own
section, before "Decisions".

## Why

Two problems are left after phase 2, both on the tree's side (the hint models are not involved):

1. **Speed when keys share bytes.** A leaf keeps the first 8 bytes of each key (its head). Where keys share
   a prefix, the heads are equal and every comparison reads the record (leaves) or the owned copy of a
   separator (internal nodes). `bench-str`, 10M keys, `prefix` 32 B (`eval/out/str.tsv`, `str-lens.tsv`):
   gets are level with FB+-tree since the zloc lens (4.08 vs 4.14), but load is 1.16 vs 2.80 and YCSB A
   2.29 vs 3.38: an insert has to find its position in the leaf, and that is where the records are read.
2. **Memory.** The nodes take 25.9 bytes per key (2M random 32-byte keys in records: leaf fill 69.6%,
   2048-byte nodes, `SP_CAP` 116). A leaf entry is 17 bytes: head 8, value 8, tag 1. The index's share of
   the resident memory in `bench-str` (RSS minus the records, so rough; `rand` 32 B): signpost about 25 B/key, ART about
   the same, FB+-tree and HOT about half.

Shared prefixes are not a special case to optimize for: inside one leaf the keys always share the bytes
that the leaf's two fences share, and the more keys a tree holds the narrower each leaf and the longer that
prefix. Random keys share about 2 bytes per leaf at a few million keys (24763 leaves for 2M keys); URLs, paths, composite keys
(`tenant|time`) and the high bytes of integers share far more. With nothing shared, everything here
reduces to what the tree does today.

## What the others do

B-trees cut the prefix that a node's fences share (prefix truncation: WiredTiger, InnoDB, LMDB) and make
separators no longer than they need to be (suffix truncation, Bayer and Unterauer's prefix B-trees). Tries
compress paths (ART, HOT) or slice the key into 8-byte layers (Masstree). FB+-tree keeps a few feature
bytes per slot taken after the node's common prefix, and the record pointer.

## The pieces

### P1. Shortest separators (suffix truncation)

When a leaf splits, the separator today is the whole first key of the right half. It need only be greater
than the last key of the left half and no greater than the first of the right: the shortest such string is
the first key of the right half cut after the first byte where the two differ (`cpl + 1` bytes). For random
32-byte keys that is 3 to 4 bytes instead of 32, so the separator fits in a fence head: no owned copy (no
malloc, no EBR), and comparisons against it never read memory. Costs a read of the two records at split time.

Separators become fences (`lo` of the right leaf, `hi` of the left) and internal keys; none of these has
to be a real key. Only for trees with records: the separators of a tree of 8-byte keys already fit in a head.

### P2. A prefix per node (prefix truncation)

A node's prefix length `p` is the length of the common prefix of its fences `lo` and `hi` (0 for a node at
either end: `SP_KEY_MIN` and `SP_KEY_MAX` share nothing). Every key in `[lo, hi)` shares those `p` bytes, so
the node stores each key's head from byte `p` on instead of from byte 0. A search computes the probe's head
at `p` once per node (`sp_key_head(key, p)`, the caller's bytes) and compares heads as today.

- `p` lives in the header, written with the heads and read under the node's version like everything else:
  an optimistic reader that saw a stale `p` with new heads fails validation.
- A leaf's fences change in two places only. A **split** narrows the left leaf (its `hi` becomes the
  separator), so its `p` can only grow; the new right leaf gets its own. A head taken at a larger `p` needs
  bytes past the old head, so the heads of a leaf whose `p` grew are taken again from the records (keys
  shorter than `p + 8` need nothing). That is up to one record read per entry per split, issued together so
  the misses overlap, about 2 record reads per insert spread over all inserts (a split every ~58 inserts at
  the measured fill). An **unlink** (only of an emptied leaf, del.c) widens the left neighbour, so its `p` can
  only shrink, and the bytes in front of the old heads are the prefix itself: heads are shifted, nothing read.
- With P1 the fences are short, so `p` is usually set by the bytes that really discriminate.
- Internal nodes get the same, done 2026-10-18: beside each whole separator (16 bytes, kept for the
  hint API and for ties) an 8-byte head from the node's `p` on (node/layout.h), `p` the common prefix of
  its fences, taken again for both halves at every internal split (no record reads: separators are
  owned). Routing compares heads, and a separator's bytes only where its head equals the key's. Before,
  the heads were from byte 0, and on keys that share long prefixes every step of the binary search
  compared owned copies: on Common Crawl URLs 96% of neighbouring level-1 separators had one head, and
  memcmp in routing was 28% of nop's instructions per get. 62 separators a node instead of 83 (internal
  nodes are 2% of the nodes; memory +4 MB at 10M string keys, unchanged for YCSB 100M). Cz1 at 10M
  (`eval/out/str-real.tsv`): URLs nop 1.99-2.05 -> 2.39-2.42, zloc 1.72-1.74 -> 1.89; Wikipedia titles
  nop 3.04-3.07 -> 3.12-3.19, zloc level; YCSB 100M (`zloc+key`) level.
  Tried and dropped: 16-byte heads (two words, 49 separators a node). On the URLs ties fall by half
  (offline: 1.0 -> 0.46 a lookup through a directory of the leaves) and L1 misses by 7%, but every step
  compares two words and every node takes a second head of the key: nop's gets 1301 -> 1426
  instructions on the URLs (cycles -2%), 874 -> 1106 on the titles (cycles +6%); sbench zloc +1-2% / -1-3%.

### P3. Narrower heads (memory)

Once heads start after the node's prefix, fewer bytes discriminate as well as 8 did from byte 0. A leaf
entry with a head of W bytes (still the tag and the value):

| W | entry | `SP_CAP` (2048 B node) | node bytes per key at 69.6% fill |
|---|---|---|---|
| 8 (today) | 17 B | 116 | 25.9 (measured) |
| 4 | 13 B | 152 | about 20 (-22%) |
| 2 | 11 B | 179 | about 17 (-34%) |

Narrower heads tie more often, and a tie reads the record. That costs only where the leaf needs the order
of keys: an insert's position, a scan's start. A get goes through the tags and reads the record of a
matching entry in any case (a long key is only known equal from its record, phase 2a), so it does not care.
Which W is right is for the measurements to say (gate below), not for this document.

### Not here

The value (8 bytes, the user's handle) is left as is. The fill factor is the other big lever, taken up
later (2026-10-17) on its own: a full leaf first gives entries to a neighbour under the same parent
(tree/shift.c), and random inserts leave leaves 83% full instead of 69%. YCSB 100M with
key_of: 3499 -> 3197 MB (the index about 1.9 -> 1.6 GB), load -14%, gets and scans unchanged.

## Trees of 8-byte keys

A tree without `key_of` has no records: its heads are its keys, and must stay whole. Such a tree keeps
today's layout (8-byte heads from byte 0, `p` = 0, no P1), so nothing above touches it. The code is shared:
the layout constants become a parameter of the leaf functions, instantiated twice the way the get / put fast
paths already are for trees with and without `key_of` (phase 2a), so there is one set of functions and two
sets of constants, not two node formats written out. That is the decision [L1].

## Hint models

Unaffected: they see leaves through `sp_node_read` (fences) and `sp_node_ends` (first / last key too, which
come from the records or the heads behind the hint API; since leaf tails, it puts a leaf in order first) and keep projections of their own (zloc's lens). `lint-hint` stays as is.

## Checks and tests

`sp_check`: every node's `p` is at most the common prefix of its fences (0 for trees of 8-byte keys);
every internal head equals its separator's bytes from `p`; every head equals the key's bytes from
`p` (through `key_of`); P1 separators lie strictly above the left leaf's last key and at or below the right
leaf's first. Tests: `t_bytes` (prefixes, equal heads, lengths 1 and 255) runs as is; new cases for a leaf
whose `p` grows at a split and shrinks at an unlink; tsan with concurrent splits and readers (`quick`).

## Phases and gates

Each step measured on its own (`bench-str` at 10M plus `xbench --ycsb` for 8-byte keys) before the next:

- **3a. P1, shortest separators.** Gate: no change for 8-byte keys; fewer owned copies; `rand` / `mixed`
  not slower.
  Done (`eval/out/str-3a.tsv`, in git history at a21a6f2, 10M keys, against the build before): resident memory -11 to -48 MB (most at
  128 B, where separators were longest); throughput within noise; trees of 8-byte keys take the old path.
- **3b. P2 in leaves.** Gate: `prefix` load and A close to FB+-tree; `rand` / `mixed` not slower (the
  split's record reads are the risk).
  Done (`eval/out/str-3b2.tsv`, in git history at a21a6f2): `prefix` 32 B load 1.13 -> 2.47 (FB+-tree 2.80), A1 2.24 -> 3.07
  (3.38), E1 1.24 -> 2.44 (1.33); 128 B load 0.89 -> 1.70 (1.65), A1 1.65 -> 2.26 (2.28). `rand` / `mixed`
  level. A first version kept `pfx` equal to the fences' common prefix and took the heads again at every
  split where it grew: random keys grow it by a byte at nearly every split, which cost 4-7% of load at
  128 B for no better heads. So `pfx` is at most the common prefix, and a split takes the heads again only
  once the fences share more than `pfx` and more than one neighbour in 8 of the leaf's heads are equal
  (`node_leaf_wants_heads`, node/mutate.h). Until 2026-10-18 the rule was a step instead (fences sharing
  4 bytes more than `pfx`, half of an 8-byte head): with 4-byte heads it left SOSD books at `pfx` 0 in
  every leaf, its fences sharing 3 bytes, with 96% of neighbouring heads equal and every insert's search
  on the records. The rule on ties, `zloc+key` at 100M (`eval/out/sosd-100M.tsv`): books load 1.38 ->
  2.61, A16 37 -> 46, E1 1.57 -> 2.79, E16 15 -> 23; osm load 1.46 -> 2.41, E16 17 -> 22; gets level or
  better; YCSB level (the same prefixes: its heads never tie). New heads on any equal pair instead cost
  random strings 3-5% of load (`str` 10M, `rand` 64 / 128, `mixed` 32: birthday ties that a set of new
  heads does not pay for); at one in 8 they are level.
- **3c. P3, narrower heads.** Gate: node memory down by about the table above, and throughput on `rand`,
  `mixed`, `prefix` within noise or better, at each length. If no W passes, heads stay 8 bytes and phase 3
  still keeps 3a and 3b.
  Done: `SP_LEAF_HEAD_BYTES` (config.h, default 4) is the head width of trees with records; trees of
  8-byte keys keep 8. Leaf functions take the tree's kf and derive the width from it (`SP_LW`), so the
  fast paths (get, put, and now scan, compiled per tree kind) see constants. Measured at 10M keys against
  3b (`eval/out/str-3c.tsv`, in git history at a21a6f2, `str-3c3.tsv`):
  - W = 4 (capacity 152): resident memory -54 to -63 MB on every dataset (`rand` 32 B: 835 -> 781 MB,
    the index's share about -24%); load +1 to +19%; E (scans) +1 to +11%; A level; Cz1 level at 32 B,
    -2 to -3% at 128 B on `rand` / `mixed`, and -5 to -13% on `prefix` 128 B (three runs; a uniform-get
    microbenchmark on such keys does not reproduce it: 3c there takes 5% fewer cycles per get).
  - W = 2 (capacity 180): another -30 to -35 MB, but load -50% and A -30%: insert positions tie on two
    bytes and read records. Rejected.
  - Two things the first version got wrong, both found by measuring: values first in the leaf (one
    offset for both widths) put the tags out of the header's cache line, -7% on gets of 8-byte keys, so
    the order is tags, heads, values again, with the values' offset per width; and scan, not compiled per
    tree kind, decided the width at every head and reloaded `t->kf` after every acquire load: +21%
    instructions per scan until it was.
  - Trees of 8-byte keys (xbench YCSB 20M, against 3b): get +1.3% instructions per operation; throughput
    within 0 to 3% (get at 8 threads -4% in 4 of 4 rounds, noisy).
- **After 3c: the record compare.** YCSB at 100M (`eval/out/ycsb-100M.tsv`, in git history at a21a6f2) left the memory of trees of
  8-byte keys as the gap (about 25 B per key in the nodes, against 9-14 for the others). Building the same
  keys as a tree with records (`xbench --index NAME+key`: the record holds the key big-endian) takes 3c's
  layout: at 20M, 815 -> 704 MB (-14%). It first cost C -23% and A -34 to -54%, which showed two things true
  of every tree with records: an update took the lock and then read the record under it (a hot leaf
  serialized on a cache miss), and the record compare of every found get was out of line, about 145
  instructions more per get than a tree of 8-byte keys (counted by single-stepping), which also cuts how
  many gets the CPU overlaps. Now an update is found as a get finds it (optimistically, the record read
  after validating) and the lock is taken with that version; the compare is inline and on the record's
  bytes (`node_record_eq_`). Trees of 8-byte keys are unchanged (their copy never reaches it).
  - `NAME+key` against the tree of 8-byte keys, YCSB 20M: load +5%, C -3 to +2%, E level, A -14 to -19%:
    an update must read the old record to know its key, where a whole 8-byte head is the key. So for
    integer keys, records trade 14% of the memory for a fifth of the update throughput; both stay available
    (`sp_new` with or without `key_of`).
  - Byte-string keys (`eval/out/str-upd.tsv`, in git history at a21a6f2, 10M, rand / prefix x 32 / 128 B, against 3c): C +1 to +27%,
    A +4 to +25% (one +69%), load level, E1 and E8 level, E16 -6% (two of two reruns at `rand` 32).
- **Open: one-thread gets of `NAME+key` at 100M.** Uniform lookups of the YCSB 100M keys, one thread,
  counted with perf over the lookups alone (2026-10-17, after leaf shifts): a tree of 8-byte keys 818
  cycles and 241 instructions per get, `zloc+key` 1045 and 343 (-22% throughput; at 16 threads the gap is
  smaller, C16 about 72 against 84). Taken apart, each piece A/B against the same binary:
  - the record compare inside the get (a get that trusts an equal head): about 5%, 34 instructions;
  - the fourth cache line of header and tags (152 tags; 128, which fit in three lines as for 8-byte keys):
    2 to 3%, 0.5 DRAM fills per get;
  - the general key (an entry for 8-byte keys whose length the compiler knows): 8% with 8-byte heads,
    nothing with 4-byte heads;
  - not the EBR fence (a relaxed store: +2% for both kinds, as mem.h says).
  With 8-byte heads, so the same layout as a tree of 8-byte keys and the same DRAM fills per get (5.7
  against 5.6), the trusting get with the 8-byte entry still takes 928 cycles: about 13% is code, not
  layout. Its mark: dispatch stalls on a full integer scheduler, 140 to 300 cycles per get against 31,
  so some instructions wait on a miss and keep the next get's loads from dispatching. The counts of cmov
  and setcc are the same in both paths. Below 5%, A/B results do not add up: the L1 prefetcher's DRAM
  fills move between 0.7 and 2.7 per get from one binary to the next (code placement trains it). Next:
  IBS on native Linux (per-instruction load latency), which WSL does not expose.
- **Tried: the slot by interpolation, not kept (2026-10-18; branch `exp/leaf-interp`).** ALEX+ (GRE's,
  `eval/out/learned-100M.tsv`) gets YCSB C one-thread 60% faster than `zloc+key` on smooth keys (books,
  YCSB's hashed or ordered keys), with 1.4 DRAM fills per get against 3.0. A cache model of the get
  (`eval/cache.h`, since removed; LRU, one category per line) put 1.35 of zloc's L3 misses per get on the tags, which
  every get reads whole (4 lines). So a leaf kept a bound `ierr`: the most any entry is from its guess
  `(head - lo head) * num / (hi head - lo head)`, plus one per insert or removal (a guess moves by at most
  one), computed again at a split, shift or unlink, or when it outgrew three lines. A get read the heads in
  `[guess - ierr - 2, guess + ierr + 2]` instead of the tags. Offline, at 100M, that was 1.74 head lines
  per get on hashed keys and 2.5 on books against 4.2 lines now. Measured (one thread, C1 and load
  against main): hashed keys C1 6.92 -> 6.00, load 3.03 -> 2.58; books 6.01 -> 5.12, 2.63 -> 2.30; osm
  4.85 -> 4.56; 8-byte keys C1 8.28 -> 6.23. A branch-free count in the window and a forced inline (the
  larger search had left the get's path, +130 instructions per get) brought hashed C1 only to 5.65.
  perf: DRAM fills per get 2.99 -> 2.86, cycles 726 -> 907. Two reasons:
  - The tags cost almost nothing in DRAM. They follow the header, and the adjacent-line prefetcher brings
    them in with it; the cache model has no prefetcher, so it overcounted them. It is good for lines that
    are far apart (hint entries, records), not for lines next to each other in one node.
  - The window lengthened the chain. The tags' address is the node's, so they load beside the header;
    the window waits for the header's fences and count, then the guess (a division). The bounds also
    drifted to 8-20 between refits (exact: about 6), so a window was 2-3 lines, and keeping them cost
    load 12-15%.
  What remains of ALEX+'s lead is the chain and the code per get (its data node goes from model to key
  slot by one multiply-add, with no tag compare), not the lines a leaf reads.
- **Done: fewer instructions per get (2026-10-18).** A get's instructions cost cycles even though it waits on
  DRAM: the CPU overlaps the misses of consecutive gets only while both fit in its reorder window. Measured
  (yhash, `zloc+key`, C1 one thread, 343 instructions and 730 cycles per get): 64 independent adds per get
  cost 110 cycles (-13%), 128 cost 360 (-32%), far more than the adds themselves. A ptrace single-stepper
  that counts every executed instruction put them at: xbench's get 36, `sp_get` 23, the frame and EBR 50,
  the zloc lookup 47, the landing's checks 35, tags and heads 73, the record 27, the rest 25. Four cuts,
  all portable, 343 -> 305 instructions, 738 -> 703 cycles:
  - the landing decides lo < key < hi from the fences' heads (the full compare only when one is equal);
  - the leaf search returns the first equal head and the record is compared after it, so fewer registers
    are live (and spilled) across `key_of`; another key with the same head goes out of line;
  - zloc's feedback passes a bad landing's observation by value, so a direct hit builds none in memory;
  - `sp_get` checks the key once (`sp_get_key` and `get_fast` checked it again).
  C1 (4 runs): hashed keys 6.88 -> 7.20 (+4.6%), books 5.93 -> 6.25, osm 5.14 -> 5.38, 8-byte keys 7.97 ->
  8.24; load unchanged. Not kept: AVX-512 tag compares (one per 64 tags, the masks in registers): -13
  instructions, +0.7% on top, within noise, and not on every x86. EBR's locked store (a relaxed one saves
  5 instructions and no cycles) and the stack protector (no change) are not where the time goes.
  Then zloc's lookup, 46 instructions on the way to a candidate: the offset into the bucket is the low
  `shift` bits of the offset from the table's base (it was the bucket's start computed again, and the unit
  of `next_at` worked out each time: now a table field), and `node_from_index` checks a number against
  2^SP_ARENA_BITS, a constant, not against `mem_nchunks` (the whole range is mapped readable, so a number
  past the last chunk reads as zeros, a node no tree owns). 305 -> 296 instructions; C1 yhash +1%, books
  6.07 -> 6.44, osm +0.6% (3 runs each; within the noise on yhash and osm). The rest of the lookup is the
  table's own checks (no table, a lens, below base, past the last bucket) and the entry's decoding.
- **3d. P2 in internal nodes,** only if routing still shows in the profile after 3b.

## Leaf tails: inserts that do not look for their place (2026-11-10)

**Why.** After 3a to 3c the load was the one column where signpost still trailed: 20M YCSB keys about 4.2
Mops (ART 5.7), Common Crawl URLs 0.9 (FB+-tree 1.7). A profile of an insert into a leaf of records (URLs)
showed where it goes, all of it under the leaf's lock:

- the place among the sorted entries: a binary search of the heads and then, because neighbouring URLs
  share their 4-byte heads, of the records: about five records per insert (counted offline on 3000 leaves
  of real keys: 5.4 for URLs, 4.2 for titles), each a cache miss, each waiting for the one before;
- the move of the entries above that place: half a leaf of heads, values and tags, some twenty cache
  lines (a cold-leaf microbenchmark: 81 ns of a sorted insert against 26 ns of an append).

The lookup does not need the order: it finds a key by its tag (search.h). Only a few things do.

**What.** A leaf keeps `sorted` (node.h): its first `sorted` entries are in key order, the rest, its tail,
in the order they came. An insert writes its entry after the last (`node_leaf_append`, settle.h); a key
above every other in a leaf with no tail is in its place, so keys that arrive in order leave no tail. What
needs the order settles the leaf first (`node_leaf_settle`): a split, a move to a neighbour (shift.c), a
scan, and `sp_node_ends`. A tail of fewer than 4 is put in an entry at a time; a longer one is sorted by
head, merged with the sorted entries by head, and written back once. Among equal heads the tail's entries
are put in order by their records, and the records a run will compare are read first, one after the other,
so their misses overlap (`node_leaf_settle_ties_`). A delete of a tail entry moves the last entry into its
slot. The tree's shape is unchanged: `make eval-check` gives the baseline's numbers to the digit.

Two smaller changes came with it. The binary search over equal heads loads the records of a probe and of
both probes that may follow it together (two steps per wait), which alone was +7..17% on the URL load
(three noisy rounds). A search
for a key that ends inside its head, on a byte that is not zero, needs no record: every key with that head
starts with it. A record tree of 8-byte integer keys then scans without reading a record.

**The scan writes.** A scan that meets a tail locks the leaf with the version it read it under (an
upgrade: it never waits while holding a lock), settles it and unlocks. It must read on under the version its
own unlock made (`vl_unlocked`), which is still the leaf that covers its key. The first version loaded the
version again instead: a writer could split the leaf in between, the new version validated, and the scan
returned keys below its start. `make linearizability` caught it, at the fourth seed of the 16-thread runs;
`scan-settle-reload` in `test/linearizability/mutations.py` plants it back.

**Measured** (`eval/out/tails-20M.tsv`; against main, the runs interleaved, means of 2-4 rounds).

| | main | tails | |
|---|---|---|---|
| YCSB 20M load, `zloc+key` / `zloc` | 4.24 / 4.21 | 6.06 / 6.07 | +43% / +44% |
| inserts into a half-full tree, single thread, 8-byte keys in records | 3.76 | 5.65 | +50% |
| URLs load, 1 / 16 threads | 0.79 / 8.98 | 1.16 / 12.14 | +47% / +35% |
| titles load, 1 / 16 threads | 1.26 / 13.48 | 1.75 / 17.29 | +39% / +28% |
| churn (delete, insert, two gets), uniform / cluster | 6.89 / 5.09 | 8.36 / 6.01 | +21% / +18% |
| append, timestamp / pareto | 39.0 / 17.7 | 44.7 / 19.6 | +15% / +11% |
| YCSB E, single thread, after its first third | 4.4 | 6.0 | +36% |
| gets (C, Cz1, read), updates, window | | | level (8-byte keys' updates +4%) |
| YCSB E1 (the first scans after the load) `zloc+key` / `zloc` | 3.95 / 3.59 | 3.86 / 2.93 | -2% / -18% |

The last row is the cost: the first scans after a load sort what the load did not. On 8-byte keys without
records a settle is most of a scan's work, so E1 there loses a fifth; from then on scans are faster than
before (E8 `zloc+key` 27.8 -> 35.8).

Against ART-OLC and HOT on the same 20M YCSB workload, the same day (they and the two morning main runs one
after the other; main and tails interleaved in the afternoon, main measuring the same in both):

| index | load | C1 | C16 | A1 | A16 | E1 | E16 | MB |
|---|---|---|---|---|---|---|---|---|
| ART-OLC | 5.69 | 7.26 | 66.6 | 6.16 | 46.7 | 1.19 | 10.8 | 510 |
| HOT | 2.68 | 10.37 | 79.7 | 7.64 | 71.7 | 1.61 | 16.0 | 572 |
| `zloc+key`, main (morning, 2 runs) | 4.15 | 10.05 | 85.0 | 8.21 | 64.5 | 4.04 | 29.8 | 640 |
| `zloc+key`, main (afternoon, 2 runs) | 4.24 | 9.75 | 88.5 | 8.00 | 68.8 | 3.95 | 39.5 | 640 |
| `zloc+key`, tails (2 runs) | 6.06 | 9.83 | 85.3 | 8.05 | 70.7 | 3.86 | 42.6 | 640 |

The load was ART's column; with tails it is level with ART, or a little ahead. Memory is unchanged (the
count of sorted entries takes two bytes of the header that `pfx` and `level` gave up).

**Not done.** 100M keys and the string table against ART / HOT / FB+-tree (`bench-ycsb`, `bench-str`) were
not run again. On 2026-10-19 FB+-tree loaded the URLs at 1.68 Mops (1 thread) and 18.8 (16 threads): the
URL load is likely still below it.

## Updates that leave the version alone (2026-12-16)

**Found on two sockets.** On a two-socket 2x AMD EPYC 7402 (`eval/out/epyc-7402/`), YCSB A at
100M keys (half reads, half updates of zipfian keys) went down from 24 to 48 threads: 22 to 15 Mops, while
FB+-tree went up to 37. `nop+key` fell the same way, so the tree, not the model. An update then locked the
leaf's version (`vl_upgrade`), stored the value and gave the version back as it was (a "quiet update", as
Masstree makes it): readers were not sent back, but the version shares the header's cache line, which
every operation on the leaf reads, and two writes to it per update made that line travel between cores,
and across the sockets, at every update of a hot leaf. FB+-tree's update is one CAS on the value's own slot
and leaves the header alone.

**A CAS on the slot is not enough here.** FB+-tree's values are pointers to records, unique, so a CAS cannot
hit the wrong entry. signpost's values are any 64-bit word: a settle or a split moving entries while an
update is about to CAS could let it write into a slot that now holds another key with an equal value.

**The update lock.** A leaf's last word (free: 16 bytes are left over past the values of a 2 KB leaf) is a
lock for updates only (`src/node/layout.h`). An update takes it, checks the version is still the one its
search ran under, stores the value and gives the lock back; the version is not written. A writer that
moves or removes entries (split, shift, settle, delete, unlink) locks the version as before, then waits
for the update lock to be free with an RMW (`node_leaf_quiesce`): either it sees an update's hold, or the
update's exchange reads from its RMW and so sees the version locked. Inserts append and move nothing, so
they do not wait. Readers never look at the lock. GenMC checks it (`test/model-checking/update_lock.c`,
with weakenings that must be caught), as do the linearizability suite and tsan.

**Measured** on the same machine, the build before and with the lock interleaved, three runs each, YCSB
100M, memory interleaved over both sockets (Mops):

| | C1 | C48 | A1 | A24 | A48 | E48 |
|---|---|---|---|---|---|---|
| version lock | 2.27 | 105.1 | 1.79 | 21.9 | 15.3 | 47.5 |
| update lock | 2.27 | 105.0 | 1.75 | 33.6 | 36.4 | 50.0 |
| FB+-tree | 1.39 | 62.4 | 1.20 | 24.3 | 37.0 | 28.6 |

A at 48 threads 2.4 times as fast, level with FB+-tree; on one socket with its own memory A24 32.9 to 46.4
(ART 40.0); on the Common Crawl URLs A48 13.4 to 28.3 (FB+-tree 30.9). Reads and scans unchanged, one-thread
updates 2% slower (one more atomic exchange). `nop+key` with the lock: A48 14.4 to 38.3.
Raw runs: `eval/out/epyc-7402/update-lock/`.

## Tried and not kept: a key's slot by interpolation (2026-10-18)

A bound per leaf, and a get that interpolates the key's slot and reads the heads around the guess
instead of every tag (branch `exp/leaf-interp`, deleted; commit `8b7d9a4`). On YCSB C at 100M (hashed
keys) one-thread gets fell 6.94 → 5.65 Mops and the load 3.08 → 2.71. DRAM fills per get went down only
2.99 → 2.86, because the tag lines next to the header come with the header anyway; the gain was eaten by
the time the get waits for the header and then for the guess.

## Decisions

- **[L1]** Trees of 8-byte keys keep today's layout; P1 to P3 apply to trees with records (one set of leaf
  functions, two sets of constants). Recommended: yes. The other way is one layout for both, which either
  gives 8-byte keys records to read (they have none) or gives record trees no memory gain.
- **[L2]** Head width for trees with records: decided by the 3c measurements among 8, 4 and 2. Recommended:
  try 4 first. Taken: 4.
- **[L3]** When a split grows a leaf's `p`, take its heads again from the records (batched reads, about 2
  per insert overall). Recommended: yes. The alternative, a `p` fixed when the leaf is made, costs nothing at
  split time but would leave every leaf with the prefix of the first leaf, 0.
- **[L4]** Shortest separators (P1). Recommended: yes; it is independent and small.
