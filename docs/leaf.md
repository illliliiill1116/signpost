# Nodes and leaves

How a node holds its keys, and how inserts, updates and scans use a leaf. Keys themselves are in
[keys.md](keys.md). The code is in `src/node/` (layout, search, insert and settle) and `src/tree/` (the
operations that take locks).

## The problem

Two costs are the tree's own, whatever the hint model does:

- **Keys that share bytes.** If a node kept each key's first 8 bytes, keys that share a prefix would have
  equal heads, and every comparison would read the record (a leaf) or a separator's copy (an internal
  node), each a cache miss. Shared prefixes are not a special case: inside a leaf the keys always share
  what its two fences share, and the more keys a tree holds the narrower each leaf and the longer that
  prefix. URLs, paths, composite keys (`tenant|time`) and the high bytes of integers share far more.
- **Memory.** A leaf entry of an 8-byte head, an 8-byte value and a tag is 17 bytes, or 26 bytes a key
  at 70% fill. That is about what ART takes, and twice what FB+-tree and HOT take.

B-trees cut the prefix a node's fences share (prefix truncation: WiredTiger, InnoDB, LMDB) and keep
separators no longer than they need to be (suffix truncation, Bayer and Unterauer's prefix B-trees).
signpost does both, and narrows the heads.

## Layout

Nodes are 2 KB (`SP_NODE_SIZE`). The header (56 bytes) holds the version lock, the right link, the
fences `lo` and `hi`, the count, the leaf's sorted count, its prefix length `pfx`, the level and the
owning tree (`src/node/layout.h`).

```
leaf:      [ header | tags[cap] | heads[cap] (w bytes each) | values[cap] | ... | update lock ]
internal:  [ header | separators[62] (whole keys) | heads[62] | children[62] ]
```

- **Tags**: a byte per entry, a hash of the whole key (`src/node/tags.h`). A lookup compares the key's
  tag with all of them at once and looks at the heads and record of a matching entry only. The tags
  follow the header, so they come in with it.
- **Heads**: `w` bytes of each key from byte `pfx` on. A tree with records uses 4-byte heads (152 entries
  a leaf). A tree of 8-byte keys keeps its keys whole in 8-byte heads from byte 0 (116 entries), since it
  has no records to fall back on. One set of leaf functions serves both: the width is a constant per tree
  kind (`SP_LW`), so the fast paths see constants.
- **Values**: 8 bytes, the user's.
- **The update lock**: the leaf's last word, free past the values (below).

## Shorter keys in the node

**Shortest separators.** When a leaf splits, the separator only has to be above the left half's last key
and at or below the right half's first. So signpost takes the right half's first key and cuts it after
the first byte where it differs from the left half's last: between `apple pie` and `apricot` the
separator is `apr`. For random 32-byte keys that is 3 or 4 bytes, so it fits in a head. There is then no
copy to own, and comparing against it reads no memory. The cost is reading the two records at split
time. Separators become fences and internal keys, and none of them has to be a real key.

**A prefix per node.** Every key in `[lo, hi)` shares the common prefix of `lo` and `hi`: in a leaf from
`user/1000` to `user/1999`, every key starts with `user/1`. So a node keeps its heads from byte `pfx` on,
where `pfx` is at most that common prefix. A search takes the probe key's head at `pfx` once per node.
Like everything else in a node, `pfx` is read under the node's version.

- A **split** narrows the left leaf, so its common prefix can only grow. Taking its heads again means
  reading every record, so it is done only when it pays: when the fences share more than `pfx` and more
  than one neighbouring pair in 8 has equal heads (`node_leaf_wants_heads`, `src/node/mutate.h`). The
  reads are batched so their misses overlap. Random keys grow the common prefix by a byte at nearly every
  split, and taking their heads again each time would buy nothing.
- An **unlink** (only of an emptied leaf) widens the left neighbour, so its prefix can only shrink. The
  bytes now needed in front of the old heads are part of the old prefix, so the heads are shifted and
  nothing is read.
- **Internal nodes** keep each separator whole (16 bytes, since the hint API and ties need it), and beside
  it an 8-byte head from the node's `pfx`. Both halves take their heads again at every internal split,
  which reads no record because separators are owned. Routing compares heads, and a separator's bytes
  only on a tie.

**Narrower heads.** Past the prefix, fewer bytes discriminate as well as 8 did from byte 0:

| head width | leaf entry | entries a leaf | node bytes a key at 70% fill |
|---|---|---|---|
| 8 | 17 B | 116 | 25.9 (measured) |
| 4 (used) | 13 B | 152 | about 20 |
| 2 | 11 B | 179 | about 17 |

Narrower heads tie more often, and a tie reads the record. That costs only where the leaf needs the
order of its keys (an insert's place, a scan's start). A get reads the record of a matching entry in any
case, since a long key is only known equal from its record.

**Fuller leaves.** A full leaf first gives entries to a neighbour under the same parent
(`src/tree/shift.c`), and splits only when that cannot help. Random inserts then leave leaves 83% full
instead of 69%.

## Lookups and updates

A get goes from the tags to the first entry whose head equals the key's, and compares that entry's
record inline (`node_record_eq_`, `src/node/search.h`). A second entry with the same head is handled out
of line. A key that ends inside its head, on a byte that is not zero, needs no record at all: every key
with that head starts with it.

A put first looks for its key optimistically, as a get does, and reads records only after validating.
It then locks the leaf with the version its search ran under. What it found is therefore exact (the
key's entry or its absence), and no record is read under a lock.

## Leaf tails: inserts that do not look for their place

An insert into a sorted leaf has two costs, both under the leaf's lock:

- finding the place: a binary search of the heads and, where neighbouring heads tie, of the records
  (about five dependent record misses an insert on URLs);
- moving the entries above it: half a leaf, some twenty cache lines.

A lookup needs neither, since it finds a key by its tag. So a leaf keeps a count `sorted`
(`src/node/node.h`): its first `sorted` entries are in key order, and the rest, its **tail**, are in the
order they arrived.

- An insert writes its entry after the last one (`node_leaf_append`, `src/node/settle.h`). A key above
  every other in a leaf with no tail is already in its place, so keys that arrive in order leave no tail.
- What needs the order settles the leaf first (`node_leaf_settle`): a split, a shift, a scan and
  `sp_node_ends`. A short tail is inserted one entry at a time. A longer one is sorted by head and merged
  once. Among equal heads, the tail's entries are ordered by their records, read ahead so their misses
  overlap.
- A delete of a tail entry moves the last entry into its slot.

A scan that meets a tail settles it. It locks the leaf with the version it read (an upgrade, so it never
waits while holding a lock), settles it and unlocks. It then reads on under the version its own unlock
produced (`vl_unlocked`). Loading the version afresh would let a writer split the leaf in between, and
the scan could return keys below its start. The mutation `scan-settle-reload` in
`test/linearizability/mutations.py` plants exactly that bug.

## Updates: a lock of their own

An update stores one value and changes no key, count or position, so it does not lock the version. It
takes the leaf's **update lock** (the leaf's last word), checks that the version is still the one its
search ran under, stores the value and releases the lock (`leaf_put`, `src/tree/put.c`). Readers never
look at this lock: they see the old value or the new one.

A writer that moves or removes entries (split, shift, settle, delete, unlink) locks the version and then
waits for the update lock to be free (`node_leaf_quiesce`, `src/node/layout.h`). It reads the lock with a
read-modify-write, not a plain load, and that is what makes the two meet. Either the writer sees an
update holding the lock and waits for its store, or the update takes the lock after the writer's
read-modify-write, and then it sees the version locked and retries. Inserts only append and move
nothing, so they need not wait.

Why not lock the version for an update? The version shares the header's cache line, which every
operation on the leaf reads. Locking it and releasing it unchanged (a "quiet update", as in Masstree)
sends no reader back, but it writes that line twice per update. Under updates to a few hot keys, the line
then travelled between cores, and between sockets, at every update.

Why not a CAS on the value's slot alone, as FB+-tree does? Its values are pointers to records, so each is
unique. signpost's values are any 64-bit word. A CAS racing a settle or a split could land in a slot that
now holds another key with an equal value.

GenMC checks the protocol (`test/model-checking/update_lock.c`, with weakenings that must be caught),
along with the linearizability suite and ThreadSanitizer.

## What each piece earned

Each piece was measured when it was added, against the build without it, in Mops unless stated. The
update lock's runs are in `eval/out/epyc-7402/update-lock/`.

| piece | measured on | effect |
|---|---|---|
| shortest separators | 10M strings | resident memory -11 to -48 MB; throughput level |
| a prefix per leaf | 10M strings, shared 32-byte prefix | load 1.13 -> 2.47, YCSB A 2.24 -> 3.07, scans 1.24 -> 2.44 |
| heads taken again on ties | SOSD books, 100M | load 1.38 -> 2.61, scans 1.57 -> 2.79 (with a fixed step, every leaf kept `pfx` 0) |
| internal heads from the prefix | 10M URLs, `nop` | gets 2.0 -> 2.4 (96% of neighbouring separators had one head from byte 0) |
| 4-byte heads | 10M strings | memory -54 to -63 MB (the index's share about -24%); load +1 to +19% |
| shifts to a neighbour | YCSB 100M with records | 3499 -> 3197 MB; load -14%; gets and scans level |
| a shorter get path | YCSB 100M with records | 343 -> 296 instructions a get; one-thread gets +4 to +6% |
| leaf tails | 20M YCSB, 10M URLs and titles | load +35 to +50%; the first scans after a load -2% (records) to -18% (8-byte keys) |
| the update lock | YCSB 100M, 2x EPYC 7402 | YCSB A at 48 threads 15.3 -> 36.4 (FB+-tree 37.0); reads level; one-thread updates -2% |

## Tried and not kept

- **2-byte heads**: another 30-35 MB saved at 10M strings, but load -50% and YCSB A -30%: insert places
  tie on two bytes and read records.
- **16-byte internal heads** (two words, 49 separators a node): half the ties on URLs, but every step
  compares two words, and gets were level or a few percent slower.
- **`pfx` always the fences' common prefix**: random keys then took their heads again at nearly every
  split, 4-7% of the load at 128 bytes, for heads no better. Taking new heads on any equal pair, instead
  of more than one in 8, cost random strings 3-5% of the load.
- **Values first in the leaf** (one offset for both widths): the tags left the header's cache line, -7%
  on gets of 8-byte keys.
- **The slot by interpolation**: a bound per leaf, and a get that reads the heads around an interpolated
  guess instead of every tag. One-thread gets 6.94 -> 5.65 and load 3.08 -> 2.71: the tags come in with
  the header anyway, and the get waited for the header and then for the guess.
- **AVX-512 tag compares**: -13 instructions a get, +0.7%, within noise, and not on every x86.

## Checks and tests

`sp_check` (`src/tree/check.c`) verifies that:

- every node's `pfx` is at most the common prefix of its fences (0 in a tree of 8-byte keys);
- every leaf head is its key's bytes from `pfx` (through `key_of`), and every internal head its
  separator's;
- a leaf's sorted entries are strictly ascending;
- every separator is its child's `lo`.

`test/t_bytes.c` covers prefixes, equal heads, lengths 1 and 255, and prefixes that grow at a split and
shrink at an unlink. The linearizability suite's mutations (`test/linearizability/mutations.md`) include
the tie and tail paths.
