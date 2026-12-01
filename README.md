# compact-dma-pin-bench

Microbenchmark for measuring Linux direct memory compaction overhead when
`isolate_migratepages_block()` encounters mapped folios that are long-term
DMA-pinned (`FOLL_PIN | FOLL_LONGTERM`), such as `MAP_SHARED | MAP_ANONYMOUS`
shmem pages pinned by GPU/VFIO drivers.

## Directory Layout

```text
compact-dma-pin-bench/
├── README.md
├── .gitignore
├── Makefile
├── kmod/
│   ├── Makefile
│   └── compact_dma_pin_bench.c
├── user/
│   ├── Makefile
│   └── pin_helper.c
├── scripts/
│   └── run_bench.sh
└── logs/
```

## Requirements

- Linux x86_64 kernel built with `CONFIG_KPROBES=y` and `CONFIG_CONTIG_ALLOC=y`
- Full kernel source/build tree available for building the out-of-tree module
  (needed for `mm/internal.h` to access `struct compact_control`)
- Root privileges to load the kernel module and run the benchmark

## Components

### 1. Kernel Module (`kmod/compact_dma_pin_bench.c`)

Creates `/proc/compact_dma_pin_bench/` with four control files:

- `/proc/compact_dma_pin_bench/kprobe`
  - Write `1`: registers two kprobes:
    - `compact_zone()`: when `cc->direct_compaction` is true, forces
      `cc->whole_zone = true` and `cc->ignore_skip_hint = true` so repeated
      direct compaction attempts deterministically scan the full zone instead
      of short-circuiting on cached scan cursors or pageblock skip hints.
    - `try_to_compact_pages()`: resets `compact_considered`,
      `compact_defer_shift`, and `compact_order_failed` across all populated
      zones so compaction is not deferred across repeated 2MB allocations.
  - Write `0`: unregisters both kprobes.
  - Write `reset`: resets kprobe hit counters.
  - Read: displays registration status and hit counters.

- `/proc/compact_dma_pin_bench/fragment`
  - Write `1`: incrementally fragments memory without releasing previously
    held anchor pages, so callers can invoke it in a loop before each
    `alloc_2m` trial to maintain consistent fragmentation:
    1. Drains free order-9 (2MB) blocks across all online CPUs via
       `work_on_cpu()` (covering both buddy freelists and per-CPU order-9
       lists), retains the last 4KB page of each pageblock as an unmovable
       anchor (so `MIGRATE_ASYNC` scans pinned pages earlier in the block
       before hitting the anchor), and returns the other 511 pages via
       `free_contig_range()`.
    2. Scans populated zones for any remaining compactible pageblocks and
       reserves their last 4KB page directly with `alloc_contig_range()`.
  - Write `0`: releases all retained anchor pages.
  - Read: reports `anchored_blocks`, `anchored_bytes`, `total_blocks`,
    `unmovable_blocks`, and `compactible_blocks`.

- `/proc/compact_dma_pin_bench/pin`
  - Write `pin <hex_addr> <size_bytes>`: pins the calling process's user pages
    using `pin_user_pages_fast(..., FOLL_WRITE | FOLL_LONGTERM, ...)`.
  - Write `unpin` or `0`: unpins all pinned pages via `unpin_user_pages()`.
  - Read: reports `pinned_pages`, `pinned_bytes`, `pinned_pid`, and
    `pinned_addr`.

- `/proc/compact_dma_pin_bench/alloc_2m`
  - Write `<count>`: performs `<count>` order-9 (2MB) `GFP_TRANSHUGE`
    allocations, holds any succeeded pages until the loop completes, then frees
    them. Measures total allocation latency (`alloc_ns` / `alloc_ms`) and
    attempt/success/failure counts.
  - Read: displays statistics from the latest run.

### 2. Userspace Helper (`user/pin_helper.c`)

Maps a `MAP_SHARED | MAP_ANONYMOUS` (shmem) region of the requested size,
applies `madvise(MADV_NOHUGEPAGE)` to ensure 4KB order-0 folios even when
shmem THP is enabled globally, faults in every page, pins the range through
`/proc/compact_dma_pin_bench/pin`, and waits until `SIGTERM`/`SIGINT` before
unpinning and unmapping.

### 3. Benchmark Script (`scripts/run_bench.sh`)

```text
scripts/run_bench.sh [pin_mb] [alloc_count] [trials] [frag_rounds]
```

Defaults: `pin_mb` = ~60% of `MemTotal` (2MB-aligned), `alloc_count` = 50,
`trials` = 1, `frag_rounds` = 5.

Workflow:
1. Disables proactive compaction (`/proc/sys/vm/compaction_proactiveness = 0`)
   and restores it on exit.
2. Loads `compact_dma_pin_bench.ko`, drops caches, and runs incremental
   fragmentation passes.
3. Starts `pin_helper` to fault in and long-term DMA-pin the 4KB shmem pages.
4. For each trial: drops clean pagecache, runs incremental fragmentation passes
   to ensure no free 2MB blocks remain, enables kprobes, snapshots `/proc/vmstat`,
   triggers `alloc_count` 2MB `GFP_TRANSHUGE` allocations, disables kprobes, and
   records latency and `/proc/vmstat` deltas.
5. Prints mean metrics across trials and checks `dmesg` for kernel warnings or
   bugs.

## Build

Build against a kernel source/build tree (example with out-of-tree `O=o` and
`LLVM=1`):

```bash
make KDIR=/path/to/linux/o LLVM=1
```

Or against an in-tree kernel build:

```bash
make KDIR=/path/to/linux
```

## Usage

Run directly as root on the target kernel:

```bash
./scripts/run_bench.sh 5120 50 3 100
```

Or run in an 8GB QEMU VM using `virtme-ng` (`vng`) to compare an unpatched
kernel (`bzImage-old`) and a patched kernel (`bzImage-new`):

```bash
vng -r /path/to/bzImage-old \
    --user root -m 8G -p 4 \
    --rwdir /path/to/compact-dma-pin-bench \
    -- env BENCH_TAG=old /path/to/compact-dma-pin-bench/scripts/run_bench.sh 5120 50 3 100

vng -r /path/to/bzImage-new \
    --user root -m 8G -p 4 \
    --rwdir /path/to/compact-dma-pin-bench \
    -- env BENCH_TAG=new /path/to/compact-dma-pin-bench/scripts/run_bench.sh 5120 50 3 100
```

## Sample Results

Environment: Linux 7.4.0-rc4 (x86_64), 8GB VM (`-m 8G -p 4`), 5120 MB
(1,310,720 x 4KB) long-term DMA-pinned shmem pages, 50 x 2MB `GFP_TRANSHUGE`
allocations per trial, mean over 3 trials.

```
  Metric                   Before          After           Delta
  alloc_ms                 38134.772 ms    961.924 ms      -97.48% (39.64x)
  compact_migrate_scanned  175,671,741     130,391,479     -25.78%
  compact_free_scanned     1,004,877       343,528         -65.81%
  compact_isolated         61,953,531      32,272          -99.95%
  pgmigrate_success        47,742          13,435          -71.86%
  pgmigrate_fail           61,784,613      72              -99.99%
```
