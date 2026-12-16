# Keys

signpost's keys are byte strings of 1 to 255 bytes, and an 8-byte integer is a key of 8 bytes. This note
says how a key is represented, where its bytes live, and what the hint models may see of it. The leaf layout
built on it is in [leaf.md](leaf.md).

## What the others do

| index | in the node | full key | order inside a node |
|---|---|---|---|
| ART-OLC | radix nodes, a compressed path prefix; leaves are tuple ids | loaded from the record to confirm | radix (implicit) |
| HOT | discriminative bits per node; leaves are tuple ids | loaded from the record | trie on bits |
| Masstree | 8-byte slices (`uint64` and a length), a B+-tree per slice layer; the rest of a key a per-node suffix | in the tree | slice order |
| FB+-tree | inner: a common prefix and 4 feature bytes per key, column-wise for SIMD; leaf: unsorted, 1-byte fingerprints and record pointers | in the record | inner sorted, leaf unsorted |
| LeanStore, Umbra | a slotted page, prefix truncated by its fences; a 4-byte head per slot, the rest in a heap | in the page | sorted slots |

What they share, and what signpost takes: keys are compared as byte strings, and a node holds a short
fixed-size piece of each key (a head, feature or slice) after a common prefix. Most comparisons then
never leave the node, and the whole key is read only on a tie.

## The key model

- A key is a byte string of length 1..`SP_KEY_MAX_LEN` (255, so a length fits a byte), ordered by
  `memcmp` on the common length and then shorter first: a prefix sorts before its extensions.
- An integer is its 8 bytes big-endian, so their order is numeric order. Every `uint64_t` is a key.
- The sentinels are not keys: the first node of a level has the empty string as its lower fence, the last
  has +infinity (a flag) as its upper one. Users never see them.

**The one primitive.** `head(k, off)` (`sp_key_head`): the 8 bytes of k from byte `off`, big-endian,
zero past the end, as a `uint64_t`. For example, `head("user/12", 5)` is the bytes `12` followed by six
zero bytes. For keys a, b that share `off` bytes, `head(a, off) < head(b, off)` implies `a < b`, and
equal heads mean "compare the rest". Fences, a node's heads and the models' projections (below) are all
built on it. For an 8-byte integer `head(k, 0)` is the key, so integer comparisons never go further.

**Representation** (`src/base/key.h`). `sp_key_t` is 16 bytes, passed in two registers. The first word
is the head at 0. The second holds a pointer to all of the key's bytes (NULL when they fit in the head),
the +infinity flag and the length. The type is opaque outside key.h, so nothing else compares keys with
operators. A key passed in is only borrowed for the call. Keys the tree stores (fences, separators) own a
copy (`src/tree/keys.h`): each copy has one owner, a move clears the source, a replaced copy goes through
EBR, and `sp_check` verifies that every copy has exactly one owner.

## Where the bytes live

In the user's records, as in ART, HOT and FB+-tree. A value is a record handle, and `sp_new` takes
`key_of(value) -> (pointer, length)`. A leaf keeps a head of each key and reads the record only when
heads tie. A key that fits in the node (every 8-byte integer) never calls `key_of`.

- **The contract**: the bytes `key_of` returns for a stored value must not change, and must stay readable
  until no operation can reach the value. An update or delete hands back the value it replaced
  (`sp_put` / `sp_del`, `old`), and `sp_retire(t, value, free_fn)` frees its record through the tree's EBR.
- **Publication**: a value whose record a reader may read is stored with release and read with acquire
  (`test/model-checking/record_publication.c` checks it).
- **Trees without `key_of`** hold 8-byte keys only, whole in the leaves. The get and put fast paths are
  compiled twice, with `key_of` known to be present or absent.

The alternative, a tree that owns a copy of every key (Masstree), needs no extractor and no reclamation
rule from the user. But its memory grows with the key length, which records avoid for keys of 64 to 128
bytes.

The API is `include/signpost.h`: `sp_get`, `sp_put`, `sp_del`, `sp_scan` on byte strings, `sp_retire`,
and `_u64` wrappers for integers. `sp_scan` returns values only: each value's record carries its key, and
a scan reads no records.

## Keys and the hint models

A model never sees how keys are stored. It gets a key handle, valid during the call, and:

- `sp_key_proj(k)`: the default projection, `head(k, 0)`.
- `sp_key_proj_at(k, off)`: the projection past `off` bytes, for a model that has seen its keys share
  them (zloc's lens, [zloc.md](zloc.md) §2).
- `sp_key_len(k)`, `sp_key_bytes(k, off, buf, n)` and `sp_key_cpl(a, b)`: read-only access to the bytes.
- `sp_key_from_proj(proj, off)`: the smallest key whose projection at `off` is `proj`. A model hands it
  to `sp_node_cover` to search by projection.

A model's lasting state holds projections or copies of key bytes, never key handles. A handle points
into the tree's memory, which may be freed, while copied bytes are the model's own (zloc's segments,
[segments.md](segments.md)). Events carry fences as handles that are valid during the callback.

The default projection is exact for 8-byte integers and keeps the order of every key, but keys that
share a long prefix (URLs) all project alike. The tree does not pick an offset for them, since that
would be tuning to a data set. The model finds its own: zloc's lens (an offset past the prefix all keys
share), and segments where no offset will do.

## Data sets

Synthetic (`make bench-str`, `eval/ext/sbench.cpp`), at 32, 64 and 128 bytes from a fixed seed: `rand`
(random bytes), `prefix` (one shared random prefix of half the length, then random bytes) and `mixed`
(lengths uniform in [L/2, 3L/2]). Bytes are 1..255 and no key is a prefix of another, because HOT's
string keys are NUL-terminated and ART-OLC needs a prefix-free set.

Real keys are read from a file (`sbench --file PATH`), one key a line. A uniform sample of `--n` keys is
taken, and a final byte 0x01 makes the set prefix-free.

- `wiki.txt`: English Wikipedia's article titles (`enwiki-20261001-all-titles-in-ns0.gz` without its
  header line). 19.3M keys, mean 21 bytes. Neighbours in key order share 12 bytes on average, and 70% of
  them share at least 8.
- `cc.txt`: the SURT keys of Common Crawl CC-MAIN-2024-33, index shards `cdx-00100` and `cdx-00101`
  (`zcat | cut -d' ' -f1 | uniq`). 19.7M keys, mean 68 bytes. Neighbours share 37 bytes on average, and
  all of them share at least 8.

MD5 of the files as used: `wiki.txt` 0320d27deb4190067b294d591fad7ec0, `cc.txt`
fbe0cf755918ff71b88c64377a0bb5dc.
