# Hint models

A hint model proposes the node an operation starts from. The tree checks every proposal, so a model can
change only speed, never results (the valid-start lemma, [hint.h](hint.h)). The models are `nop` (none,
the baseline), `chaos` (wrong on purpose, for tests) and `zloc` (the default,
[docs/zloc.md](../../docs/zloc.md)).

## Adding one

1. Write `src/hint/models/<name>.h`. It provides the type `hint_<name>_t` and the functions
   `hint_<name>_init`, `_free` and `_land`, and optionally `_feedback`, `_on_split`, `_on_unlink` and
   `_on_shift` (the contract is in [hint.h](hint.h)). A model larger than one file gets a directory,
   `src/hint/models/<name>/`, with `<name>.h` as its entry.
2. A model talks to the tree only through that interface and the services in [types.h](types.h):
   `sp_node_read`, `sp_node_ends`, `sp_node_kids` and `sp_node_cover`, and events that carry their fences
   as values. It includes no tree headers and sees no `struct sp` and no node fields. If a model needs
   something else from the tree, add a service there. `make lint-hint` (part of `make quick`) checks
   this.
3. Add `SP_HINT_<NAME>` to [src/base/config.h](../base/config.h) and one `#elif` to `hint.h`.
4. Add a line to `FEATURE_SETS` in the Makefile. The whole test suite then runs against the model.

A candidate may be a node on any level, not only a leaf: the landing walks right and then down. `chaos`
is the hostile reference, and a new model must pass everything `chaos` passes.
