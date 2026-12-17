# make [MODE=release|debug|asan|tsan] [EXTRA="-DSP_FEAT_X=0 ..."] [BTAG=-name]   build library + tests
# make test        build and run every test in MODE
# make quick       the everyday check: debug + tsan, default features and the hostile hint (a few minutes)
# make ablation    what each of zloc's mechanisms earns (eval/ablation.py)
# make lint-hint   hint models use only the hint API (part of quick)
# make linearizability   record concurrent histories and check them with Porcupine (test/linearizability; needs Go)
# make model-check  the lock-free protocols under GenMC, weak memory models included (test/model-checking; needs Docker)
# make matrix      the full sweep over MODES x FEATURE_SETS (see below); slow, run it before a release
# make clean
#
# Output goes to build/$(MODE)$(BTAG); different feature sets never share objects.

MODE ?= release
CC   ?= gcc
B    := build/$(MODE)$(BTAG)

CFLAGS_release := -O3 -march=native -DNDEBUG
CFLAGS_debug   := -O0 -g
CFLAGS_asan    := -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS_tsan    := -O1 -g -fsanitize=thread -fno-omit-frame-pointer
ifndef CFLAGS_$(MODE)
$(error MODE must be release, debug, asan or tsan)
endif

SAN_asan := -fsanitize=address,undefined
SAN_tsan := -fsanitize=thread
SAN      := $(SAN_$(MODE))
# -Wundef: `#if SP_FEAT_TYPO` is an error, not a silent 0 (see src/config.h)
WARN    := -Wall -Wextra -Wshadow -Wundef -Wstrict-prototypes -Werror
CFLAGS  := -std=gnu11 $(WARN) -Iinclude -Isrc -MMD -MP $(CFLAGS_$(MODE)) $(EXTRA)
LDFLAGS := -pthread $(SAN)

SRC   := $(shell find src -name "*.c")
OBJ   := $(SRC:src/%.c=$(B)/%.o)
LIB   := $(B)/libsignpost.a            # for applications: only the API's names are global
ILIB  := $(B)/libsignpost-internal.a   # for the tests and tools here, which call internals too
TESTS := $(patsubst test/%.c,%,$(wildcard test/t_*.c))
TBIN  := $(TESTS:%=$(B)/%)

all: $(if $(OBJ),$(LIB) $(ILIB)) $(TBIN)

$(B)/%.o: src/%.c | $(B)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# from scratch: `ar r` only adds and replaces, so the object of a source that is gone would stay in, and
# the linker could take its old definitions over the current ones
$(ILIB): $(OBJ)
	rm -f $@
	ar rcs $@ $^

# One object linked from all the others, in which only the functions signpost.h declares stay global:
# internal names (node_alloc, mem_stats, ...) cannot clash with an application's.
$(LIB): $(OBJ) include/signpost.h
	rm -f $@ $(B)/signpost.o
	grep -o '\bsp_[a-z0-9_]*(' include/signpost.h | tr -d '(' | sort -u > $(B)/api.syms
	$(LD) -r -o $(B)/signpost.o $(OBJ)
	objcopy --keep-global-symbols=$(B)/api.syms $(B)/signpost.o
	ar rcs $@ $(B)/signpost.o

$(B)/t_%: test/t_%.c $(if $(OBJ),$(ILIB)) | $(B)
	$(CC) $(CFLAGS) $< $(if $(OBJ),$(ILIB)) -o $@ $(LDFLAGS) -lm

$(B)/bench: eval/bench.c eval/workload.h $(ILIB) | $(B)
	$(CC) $(CFLAGS) -Ieval eval/bench.c $(ILIB) -o $@ $(LDFLAGS) -lm

$(B)/eval: eval/eval.c eval/workload.h $(ILIB) | $(B)
	$(CC) $(CFLAGS) -Ieval eval/eval.c $(ILIB) -o $@ $(LDFLAGS) -lm

$(B):
	mkdir -p $@

test: $(TBIN)
	@for t in $(TBIN); do echo "== $$t"; $$t || exit 1; done

# ---- linearizability (test/linearizability/README.md) ----
# history_recorder runs concurrent gets, puts, deletes and scans and writes them down; the Go checker
# (Porcupine) decides whether each key's history is linearizable (a scan as what it saw of each key).
# Each run is "mode:recording threads:watched keys per round:start": u64 keys, string keys, and hard
# keys (strings made to tie: shared prefixes, zero bytes, 0xFF heads, prefixes of each other, 255
# bytes); many keys with a few writers each, a few keys that every thread fights over, and a tree that
# grows from empty while it is recorded (its root splits under the operations). Every run once per seed, each on a new tree, and
# once more with schedule noise (SP_FEAT_NOISE: random pauses in the version lock, which widen race
# windows). A history that passes is deleted (they are 50-100 MB); one that fails is kept in
# LINEARIZABILITY_DIR, with HTML timelines of the failing keys under failures/. MODE picks the build
# (MODE=tsan: the same runs under ThreadSanitizer, slower).
LINEARIZABILITY_RUNS    := u64:8:256:full u64:16:8:full u64:8:256:empty string:8:256:full string:16:8:full string:8:256:empty \
                           hard:8:256:full hard:16:8:full hard:8:256:empty
LINEARIZABILITY_SEEDS   := 1 2 3 4 5
LINEARIZABILITY_OPS     := 100000
LINEARIZABILITY_CHURN   := 4
LINEARIZABILITY_DIR     := build/linearizability
LINEARIZABILITY_CHECKER := build/linearizability-checker

$(B)/history_recorder: test/linearizability/history_recorder.c test/test.h $(ILIB) | $(B)
	$(CC) $(CFLAGS) -Itest $< $(ILIB) -o $@ $(LDFLAGS) -lm

$(LINEARIZABILITY_CHECKER): test/linearizability/checker/main.go test/linearizability/checker/go.mod
	cd test/linearizability/checker && go test -count=1 . && go build -o $(CURDIR)/$@ .

linearizability: $(B)/history_recorder $(LINEARIZABILITY_CHECKER)
	@$(MAKE) --no-print-directory BTAG=$(BTAG)-noise EXTRA="$(EXTRA) -DSP_FEAT_NOISE=1" $(B)-noise/history_recorder
	@mkdir -p $(LINEARIZABILITY_DIR)
	@for recorder in $(B)/history_recorder $(B)-noise/history_recorder; do \
	for run in $(LINEARIZABILITY_RUNS); do for seed in $(LINEARIZABILITY_SEEDS); do \
	    set -- $$(echo $$run | tr : ' '); mode=$$1; threads=$$2; keys=$$3; start=$$4; \
	    history=$(LINEARIZABILITY_DIR)/$$mode-$$threads-threads-$$keys-keys-$$start-seed-$$seed.tsv; \
	    echo "== $$recorder: $$mode, $$threads threads on $$keys keys per round, $$start start, $(LINEARIZABILITY_CHURN) churning, seed $$seed"; \
	    $$recorder --mode $$mode --threads $$threads --watched-keys $$keys --start $$start --churn-threads $(LINEARIZABILITY_CHURN) \
	        --ops $(LINEARIZABILITY_OPS) --seed $$seed --out $$history || exit 1; \
	    $(LINEARIZABILITY_CHECKER) -visualize-dir $(LINEARIZABILITY_DIR)/failures $$history || exit 1; \
	    rm -f $$history; \
	done; done; done

# how strong is it? one planted concurrency bug at a time (test/linearizability/mutations.md); about 45 minutes
linearizability-mutations:
	python3 test/linearizability/mutations.py --mode $(MODE)

# ---- model checking (test/model-checking/README.md) ----
# The lock-free protocols (version lock, key and record publication, EBR) under GenMC, on every execution
# the C11 model and a weak hardware model allow, each also with a fence or an acquire / release dropped,
# which must be caught. Needs Docker and the genmc/genmc image; about a minute.
model-check:
	python3 test/model-checking/check.py

# ---- matrix ----
# Each entry is "tag:flags". Add a line per switch as features appear; every
# switch must be exercised both ways.
MODES        := release debug asan tsan
FEATURE_SETS := default: \
                nochecks:-DSP_CHECKS=0 \
                node512:-DSP_NODE_SIZE=512 \
                nohuge:-DSP_FEAT_HUGEPAGE=0 \
                nop:-DSP_HINT=SP_HINT_NOP \
                chaos:-DSP_HINT=SP_HINT_CHAOS \
                zloc:-DSP_HINT=SP_HINT_ZLOC+-DSP_ZLOC_MIN_LEAVES=8

matrix:
	@set -e; for m in $(MODES); do for f in $(FEATURE_SETS); do \
	    tag=$${f%%:*}; flags=$$(echo "$${f#*:}" | tr + " "); \
	    echo "#### MODE=$$m FEATURES=$$tag"; \
	    $(MAKE) --no-print-directory MODE=$$m BTAG=-$$tag EXTRA="$$flags" test; \
	done; done

# Everyday check. The full matrix multiplies every mode by every feature set and takes
# a long time; this keeps the two modes that find the most (assertions, data races)
# and every hint model (the default zloc, none, hostile, and zloc small enough to build tables).
QUICK_SETS := default: nop:-DSP_HINT=SP_HINT_NOP chaos:-DSP_HINT=SP_HINT_CHAOS zloc:-DSP_HINT=SP_HINT_ZLOC+-DSP_ZLOC_MIN_LEAVES=8
quick: lint-hint ablation-build
	$(MAKE) --no-print-directory matrix MODES="debug tsan" FEATURE_SETS="$(QUICK_SETS)"

# zloc's mechanisms (src/base/config.h) can each be turned off to measure them; every one of those builds
# must keep compiling (part of quick). make ablation runs them: eval's landings (deterministic, a few
# minutes), and with ABLATION_ARGS=--hw real hardware too (an hour or so).
ZLOC_MECHS    := REPAIR DEEPEN REFIT COPY EVENTS LENS NEXT CROWDED RELAY SUBTABLES REGROW SEGMENT
ABLATION_ARGS :=
ablation-build:
	@for m in $(ZLOC_MECHS); do \
	    $(MAKE) --no-print-directory MODE=debug BTAG=-off-$$m EXTRA="-DSP_ZLOC_OFF=SP_ZLOC_MECH_$$m" build/debug-off-$$m/libsignpost.a > /dev/null || exit 1; \
	done; echo "ablation-build: ok"
ablation:
	python3 eval/ablation.py $(ABLATION_ARGS)

# Hint models talk to the tree only through the hint API (src/hint/hint.h, "Decoupling"): no tree
# headers, no struct sp, no node fields or node internals, no key representation (projections only,
# key.h). A cheap textual check, run by `quick`.
HINT_FORBIDDEN := \#include \"tree/|->(lo|hi|next|owner|num|ctrl|body|id|height|head)\b|node_(keys|slots|route|lower_bound)|\bvl_[a-z]+\(|\bsp_key_(u64|from_u64)\(
lint-hint:
	@if grep -rnE '$(HINT_FORBIDDEN)' src/hint/models; then \
	    echo "lint-hint: a hint model reaches into the tree (see src/hint/hint.h, Decoupling)"; exit 1; fi
	@echo "lint-hint: ok"

# ---- hint evaluation (eval/README.md) ----
# Deterministic scenarios over strict key distributions and update patterns; prints how each model's
# landings turned out. EVAL_ARGS passes options to the program, e.g. EVAL_ARGS=--quick or "--only churn".
EVAL_MODELS := nop zloc
EVAL_ARGS   :=

# The models are built one after the other, then run side by side (each run is single-threaded and
# deterministic, so only the noisy `mops` column can notice the neighbours).
eval-run:
	@mkdir -p eval/out
	@for m in $(EVAL_MODELS); do \
	    M=$$(echo $$m | tr a-z A-Z); \
	    $(MAKE) --no-print-directory MODE=release BTAG=-eval-$$m EXTRA="-DSP_FEAT_METER=1 -DSP_HINT=SP_HINT_$$M" build/release-eval-$$m/eval > /dev/null || exit 1; \
	done
	@echo "== eval $(EVAL_MODELS)"
	@pids=""; for m in $(EVAL_MODELS); do \
	    build/release-eval-$$m/eval $(EVAL_ARGS) --tsv eval/out/$$m.tsv > eval/out/$$m.txt & pids="$$pids $$!"; \
	done; rc=0; for p in $$pids; do wait $$p || rc=1; done; exit $$rc

eval: eval-run
	python3 eval/compare.py $(EVAL_MODELS:%=eval/out/%.tsv)

# Wall-clock throughput on a big tree (eval/bench.c): does the node-visit proxy hold when the tree
# does not fit in cache? BENCH_N keys, BENCH_THREADS threads. Takes a few minutes.
BENCH_N       := 10000000
BENCH_THREADS := 8
BENCH_DISTS   := uniform cluster loguni twoblock
bench:
	@mkdir -p eval/out
	@for m in $(EVAL_MODELS); do \
	    M=$$(echo $$m | tr a-z A-Z); \
	    $(MAKE) --no-print-directory MODE=release BTAG=-bench-$$m EXTRA="-DSP_HINT=SP_HINT_$$M" build/release-bench-$$m/bench > /dev/null || exit 1; \
	done
	@printf "model\tdist\tn\tleaves\theight\tload\tget1\tget%s\tmix%s\tB/leaf\n" $(BENCH_THREADS) $(BENCH_THREADS) | tee eval/out/bench.tsv
	@for d in $(BENCH_DISTS); do for m in $(EVAL_MODELS); do \
	    build/release-bench-$$m/bench --n $(BENCH_N) --threads $(BENCH_THREADS) --dist $$d | tee -a eval/out/bench.tsv; \
	done; done
	@echo "(Mops; get1 = one thread, get$(BENCH_THREADS) and mix$(BENCH_THREADS) = $(BENCH_THREADS) threads, mix = 90% get + 10% update)"

# Real hardware, the final word on speed (eval/perf.py, eval/README.md): the scenario suite of
# eval/bench.c on PERF_N keys, single-threaded, throughput and hardware counters per operation, the
# median of PERF_REPEAT runs. PERF_ONLY narrows the suite (e.g. PERF_ONLY=append). Needs perf with
# access to the PMU. About 20-40 minutes for the whole suite at 20M keys and three models.
PERF_N      := 20000000
PERF_OPS    := 20000000
PERF_REPEAT := 1
PERF_ONLY   :=
bench-perf:
	@mkdir -p eval/out
	@for m in $(EVAL_MODELS); do \
	    M=$$(echo $$m | tr a-z A-Z); \
	    $(MAKE) --no-print-directory MODE=release BTAG=-bench-$$m EXTRA="-DSP_HINT=SP_HINT_$$M" build/release-bench-$$m/bench > /dev/null || exit 1; \
	done
	python3 eval/perf.py --models $(EVAL_MODELS) --n $(PERF_N) --ops $(PERF_OPS) --repeat $(PERF_REPEAT) --only "$(PERF_ONLY)"

# the stress suite (eval/perf.py, STRESS): threads, per-operation latency, growth, a moving key set, hard keys
STRESS_MODELS := nop zloc
bench-stress:
	@mkdir -p eval/out
	@for m in $(STRESS_MODELS); do \
	    M=$$(echo $$m | tr a-z A-Z); \
	    $(MAKE) --no-print-directory MODE=release BTAG=-bench-$$m EXTRA="-DSP_HINT=SP_HINT_$$M" build/release-bench-$$m/bench > /dev/null || exit 1; \
	done
	python3 eval/perf.py --suite stress --models $(STRESS_MODELS) --n $(PERF_N) --ops $(PERF_OPS) --repeat $(PERF_REPEAT) --only "$(PERF_ONLY)"

# fail if the model under development (EVAL_MODEL, default zloc) regressed against eval/baseline/<model>.tsv
EVAL_MODEL := zloc
eval-check: eval-run
	python3 eval/compare.py --check eval/baseline/$(EVAL_MODEL).tsv eval/out/$(EVAL_MODEL).tsv

# accept the current results as the new baseline (do this deliberately, in its own commit)
eval-baseline: eval-run
	cp eval/out/$(EVAL_MODEL).tsv eval/baseline/$(EVAL_MODEL).tsv

clean:
	rm -rf build

# every depth: model objects live in $(B)/hint/models/<name>/, and a header change must rebuild them too
-include $(shell find $(B) -name '*.d' 2>/dev/null)

# ---- against external indexes (eval/ext; eval/README.md) ----
# IndexResearch (ART-OLC, FB+-tree, HOT, BTreeOLC; also masstree, stx), built with its own CMake under IDX/build.
# signpost stores a pointer to a record as its value, as the others do (eval/ext/xbench.cpp).
# make bench-ycsb: YCSB's C, A and E (scans) from the files in YCSB_BIG (build/ext/ycsb_gen writes them,
# eval/README.md); one index at a time in memory.
# EXT_SP names hint models.
IDX       ?= $(HOME)/index_research/IndexResearch
EXT_N     ?= 20000000
EXT_DISTS ?= uniform cluster loguni
EXT_IDX   ?= art fb hot btreeolc
EXT_SP    ?= nop zloc
YCSB_DIR  ?= $(HOME)/index_research/workloads20m
YCSB_BIG  ?= $(HOME)/index_research/workloads100m
YCSB_IDX  ?= art fb hot
build/ext/ycsb_gen: eval/ext/ycsb_gen.c
	@mkdir -p build/ext
	$(CC) -std=gnu11 -O2 -Wall -Wextra $< -o $@ -lm
build/ext/keys: eval/ext/keys.c eval/workload.h
	@mkdir -p build/ext
	$(CC) -std=gnu11 -O2 -march=native -Wall -Wextra -Isrc -Ieval $< -o $@ -lm
# the external indexes' drivers: xbench (8-byte keys) and sbench (byte strings)
build/ext/xbench-ext build/ext/sbench-ext: build/ext/%-ext: eval/ext/%.cpp
	@mkdir -p build/ext
	$(CXX) -std=c++17 -O3 -march=native -Wall -I$(IDX)/test -I$(IDX)/util $< -L$(IDX)/build/test -lindexes \
	    -Wl,-rpath,$(IDX)/build/test -lpthread -ljemalloc -ltbb -lnuma -o $@
# learned indexes: GRE's concurrent ALEX+ and LIPP+ (github.com/gre4index/GRE, with its lippol submodule)
GRE ?= $(HOME)/index_research/learned/GRE/src/competitor
build/ext/xbench-alex build/ext/xbench-lipp: build/ext/xbench-%: eval/ext/xbench.cpp
	@mkdir -p build/ext
	$(CXX) -std=c++17 -O3 -march=native -DXB_$$(echo $* | tr a-z A-Z) -I$(GRE) $< -lpthread -ljemalloc -ltbb -o $@
xbench-sp: build/ext/keys build/ext/xbench-ext
	@for m in $(EXT_SP); do M=$$(echo $$m | tr a-z A-Z); \
	    $(MAKE) --no-print-directory MODE=release BTAG=-bench-$$m EXTRA="-DSP_HINT=SP_HINT_$$M" build/release-bench-$$m/libsignpost.a > /dev/null || exit 1; \
	    $(CXX) -std=c++17 -O3 -march=native -DXB_SIGNPOST -Iinclude -Isrc eval/ext/xbench.cpp build/release-bench-$$m/libsignpost.a -lpthread -ljemalloc -o build/ext/xbench-$$m || exit 1; done
bench-ycsb: xbench-sp
	@mkdir -p eval/out build/ext/y
	build/ext/keys --ycsb $(YCSB_BIG)/load.dat $(YCSB_BIG)/run_c.dat --ycsb-a $(YCSB_BIG)/run_a.dat --ycsb-c $(YCSB_BIG)/run_c.dat \
	    --ycsb-e $(YCSB_BIG)/run_e.dat --q 1 --out build/ext/y
	@printf "index\tkeys\tload\tC1\tC8\tC16\tA1\tA8\tA16\tE1\tE8\tE16\tMB\n" | tee eval/out/ycsb.tsv
	@for i in $(YCSB_IDX); do build/ext/xbench-ext --index $$i --dir build/ext/y --ycsb | tee -a eval/out/ycsb.tsv; done
	@for m in $(EXT_SP); do build/ext/xbench-$$m --index $$m --dir build/ext/y --ycsb | tee -a eval/out/ycsb.tsv; done
	@rm -rf build/ext/y
# make bench-str: byte-string keys (eval/ext/sbench.cpp), STR_DISTS x STR_LENS at STR_N keys.
STR_N     ?= 10000000
STR_DISTS ?= rand prefix mixed
STR_LENS  ?= 32 64 128
STR_IDX   ?= art fb hot
STR_SP    ?= nop zloc               # hint models; nop (no model) separates the tree from the model
STR_TMO   ?= 600                  # seconds per run: ART-OLC can livelock in E (scans with inserts, as its wrapper says)
sbench-sp: build/ext/sbench-ext
	@for m in $(STR_SP); do M=$$(echo $$m | tr a-z A-Z); \
	    $(MAKE) --no-print-directory MODE=release BTAG=-bench-$$m EXTRA="-DSP_HINT=SP_HINT_$$M" build/release-bench-$$m/libsignpost.a > /dev/null || exit 1; \
	    $(CXX) -std=c++17 -O3 -march=native -Wall -DXB_SIGNPOST -Iinclude eval/ext/sbench.cpp build/release-bench-$$m/libsignpost.a -lpthread -ljemalloc -o build/ext/sbench-$$m || exit 1; done
bench-str: sbench-sp
	@mkdir -p eval/out
	@printf "dist\tlen\tindex\tkeys\tload\tCz1\tCu1\tC8\tC16\tA1\tA8\tA16\tE1\tE8\tE16\tMB\n" | tee eval/out/str.tsv
	@for l in $(STR_LENS); do for d in $(STR_DISTS); do \
	    for i in $(STR_IDX); do r=$$(timeout $(STR_TMO) build/ext/sbench-ext --index $$i --dist $$d --len $$l --n $(STR_N)) \
	        || r="$$r	hung"; echo "$$r" | tee -a eval/out/str.tsv; done; \
	    for m in $(STR_SP); do build/ext/sbench-$$m --index $$m --dist $$d --len $$l --n $(STR_N) | tee -a eval/out/str.tsv; done; done; done
bench-ext: xbench-sp
	@mkdir -p eval/out build/ext/w
	@printf "dist\tindex\tkeys\tload\tget1_uni\tget1_zipf\tget8\tget16\tA1\tA8\tA16\tMB\n" | tee eval/out/ext.tsv
	@for d in $(EXT_DISTS) $(if $(wildcard $(YCSB_DIR)/load.dat),ycsb); do \
	    if [ $$d = ycsb ]; then build/ext/keys --ycsb $(YCSB_DIR)/load.dat $(YCSB_DIR)/run_c.dat --ycsb-a $(YCSB_DIR)/run_a.dat --q $(EXT_N) --out build/ext/w; \
	    else build/ext/keys --dist $$d --n $(EXT_N) --q $(EXT_N) --out build/ext/w; fi || exit 1; \
	    for i in $(EXT_IDX); do printf "$$d\t" | tee -a eval/out/ext.tsv; build/ext/xbench-ext --index $$i --dir build/ext/w | tee -a eval/out/ext.tsv; done; \
	    for m in $(EXT_SP); do printf "$$d\t" | tee -a eval/out/ext.tsv; \
	        build/ext/xbench-$$m --index $$m --dir build/ext/w | tee -a eval/out/ext.tsv; done; \
	done
	@rm -rf build/ext/w

.PHONY: all test quick lint-hint linearizability linearizability-mutations model-check ablation ablation-build matrix clean eval eval-run eval-check eval-baseline bench bench-perf bench-stress bench-ext bench-ycsb xbench-sp bench-str sbench-sp
