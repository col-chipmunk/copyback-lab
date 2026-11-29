# copyback-lab

Sketches for finding and removing unnecessary GPU-to-CPU copy-back in a translation layer on unified memory.

**Status: design sketches (C, Windows, x64). They compile with MSVC and pass the 23 synthetic tests in `tests/`, but have never run against a real game.** Treat them as a starting point, not a drop-in. See "Synthetic versus real testing" below for what that does and does not prove.

## Background

A runtime that emulates discrete-GPU semantics copies whatever the GPU wrote back into the game's CPU-visible buffers, in case the game's CPU reads it. On unified memory that copy is often pure overhead. If the game never reads a buffer, the copy-back for it can go. The difficulty is knowing which buffers are never read, and doing so safely.

The repo has two kinds of code:

- **Loggers** keep the existing copy-back and only observe which buffers the CPU reads. They cannot break anything.
- **Lazy copy-back** skips the copy and does it only when the CPU actually touches the data.

## Files

| File | What it is |
|---|---|
| `copyback_engine.c`, `copyback_engine.h` | Combined engine: `eager` / `log` / `lazy` modes, per-buffer allowlist, page-granular tracking, periodic CSV report, any buffer size and alignment, register/unregister with slot reuse. The header is the public API |
| `variants/lazy_a_whole.c` | Lazy copy-back, whole-buffer granularity |
| `variants/lazy_b_paged.c` | Lazy copy-back, page granularity |
| `variants/lazy_c_adaptive.c` | Lazy copy-back, page granularity, per-buffer locks, fence hook, adaptive backoff |
| `variants/logger_a_whole.c` | Logger, whole-buffer |
| `variants/logger_b_paged.c` | Logger, per-page, with reader-instruction histogram |
| `variants/logger_c_workingset.c` | Logger using working-set trimming (no protection changes) |

The `variants/` files are teaching sketches: they require a page-aligned buffer whose size is a multiple of 4096 (`lcb_register` returns -1 and says so otherwise), reject registration past 256 buffers, have no unregister, and exist to show one idea each. Only the engine handles arbitrary sizes and alignment, unregistering, and slot reuse.
(The two earliest root-level sketches were exact duplicates of `variants/lazy_b_paged.c` and `variants/logger_a_whole.c` and were removed so they could not drift apart; they are in the git history.)

## The three lazy copy-back variants in depth

All three use the same trick. When the GPU finishes writing a buffer, instead of copying, the code sets the buffer's pages to `PAGE_NOACCESS` and records that a copy is owed. If the game's CPU never touches the buffer, nothing is copied. If it does, the access faults, a vectored exception handler (`AddVectoredExceptionHandler`) performs the owed copy, restores access, and returns `EXCEPTION_CONTINUE_EXECUTION` so the faulting instruction retries as if nothing happened. The variants differ in how much they copy per fault, how they lock, and how they cope with buffers that are read heavily.

### A. Whole-buffer (`lazy_a_whole.c`)

**Mechanism.** `lcb_gpu_wrote(id)` protects the entire buffer and sets a single `pending` flag. The first fault on any page calls `lcb_flush(id)`, which unprotects the whole buffer and copies all of it.

**Strengths.** Smallest and simplest. One flag per buffer, one lock per buffer, no per-page bookkeeping. Good for small buffers that the game reads all-or-nothing.

**Weaknesses.**
- A single touched byte costs a full-buffer copy. For a large buffer that is read sparsely, this can be as expensive as eager copy-back plus the fault.
- No adaptive behavior: a hot buffer faults and copies every cycle.

**Use when.** The buffer is small, or you already know it is read in full whenever it is read.

### B. Page-granular (`lazy_b_paged.c`)

**Mechanism.** Same arming, but with a per-page `armed` array. A fault unprotects and copies only the 4 KB page that was touched; the rest stay armed. Cost scales with what the game actually reads.

**Adaptive fallback.** Each cycle it counts how many pages the CPU faulted in. If at least a quarter of the pages were touched (`HOT_NUM/HOT_DEN`), the buffer is treated as hot and copied eagerly for `BACKOFF_CYCLES` (128) cycles, then it tries lazy again. This is a per-cycle rate, not a lifetime total. (An earlier version counted total faults and flipped any buffer read once per cycle to permanent eager after 64 cycles; the synthetic tests caught that.) On the eager path it unprotects and clears the armed pages only if any are still armed, so the switch does not fault into the handler and steady-state eager cycles do not pay for `VirtualProtect`.

**Strengths.** Large, sparsely read buffers (the common case for big GPU outputs) cost almost nothing. The fault path also gives you a natural place to log buffer, page and instruction address.

**Weaknesses.**
- It uses one global lock (`g_lock`) in the fault path, so unrelated buffers serialize.
- It does not distinguish GPU-completion from submission (see C).
- Torn reads without an alias view (see the limitations below).

**Use when.** You want the best cost/complexity trade for large buffers and a quick experiment.

### C. Page-granular, adaptive with probing (`lazy_c_adaptive.c`)

**Mechanism.** Page-granular like B, with four changes.

1. **Per-buffer locks.** The fault path locks only the buffer it belongs to, so unrelated buffers do not contend.
2. **Fence-tied arming.** The hook is `lcb_gpu_wrote_fenced(id)`. Call it when the GPU work that writes this buffer is known complete, not merely submitted. Arming earlier lets a lazily copied page be read while the GPU is still writing it.
3. **Adaptive backoff that re-probes.** At the start of each cycle it checks last cycle's fault count. If at least a quarter of the pages faulted (`HOT_FRACTION_NUM/DEN`), the buffer is treated as hot and copied eagerly for `BACKOFF_CYCLES` (128) cycles. After that it tries lazy again, because a game's access pattern changes between scenes. While eager, faults can't be observed, so the "hot" decision is purely timer-based and the first lazy cycle after the backoff re-measures.
4. **`lcb_flush_range(id, ptr, len)`.** Flushes owed pages overlapping a range. Call it before kernel or driver code reads a buffer on the game's behalf (`ReadFile`, `WriteFile`, driver calls). Kernel-mode access to a `PAGE_NOACCESS` page returns an error instead of faulting, so without this hook such calls can fail.

**Strengths.** Handles buffers whose read pattern varies over time, and scales better with many buffers.

**Weaknesses.** More moving parts to wire up (fence hook, flush calls). Thresholds (`1/4`, `128`) are guesses and need tuning against real traces.

**Use when.** You are going past experiments and want behavior that survives scene changes.

### Comparison

| | A: whole-buffer | B: page-granular | C: adaptive |
|---|---|---|---|
| Copy per fault | whole buffer | 1 page | 1 page |
| Bookkeeping | 1 flag | per-page array | per-page array + counters |
| Locking | per buffer | one global lock | per buffer |
| Hot-buffer handling | none | eager for 128 cycles when 1/4 of pages fault, then re-probe | same rule as B |
| Waits for GPU completion | no | no | yes (fence hook) |
| Kernel-read flush | whole buffer | none (add one) | range flush |
| Best for | small, all-or-nothing | large, sparse | long sessions, varied scenes |

## Limitations common to all three

- **Torn reads.** The handler unprotects a page and then copies into it, so a second thread can read a half-copied page in that window. The fix is to copy through a second mapped view of the same memory while the game's view is still `PAGE_NOACCESS`, then unprotect. `copyback_engine.c` supports this via its `alias` argument, but it requires the game's buffers to be backed by a section (`CreateFileMapping`). Plain `VirtualAlloc` memory cannot be aliased this way.
- **Kernel-side reads fail instead of faulting.** Use the flush hooks at API boundaries, as above.
- **Interference.** Games and anti-cheat sometimes install their own vectored handlers or watch page protections. Priority 1 puts this handler first, but it can still conflict. Do not use it where anti-cheat is active.
- **Large pages** cannot be protected at 4 KB granularity. If `VirtualProtect` fails for any reason (large pages, an image-backed mapping), the code reports it on stderr and copies eagerly for that buffer instead of pretending pages are armed (a log-mode CSV marks such a buffer `unobservable(VirtualProtect_failed)`). This failure path has **no test**: I could not make `VirtualProtect(NOACCESS)` fail on demand, so it is reviewed, not exercised.
- **Faults the engine does not own.** A fault inside a registered range that is not an armed page (the game changed protection itself, a DEP fault) is passed on to the game's own handler. The earlier sketches retried it unconditionally, which loops forever; the tests now guard that (`T6`). Execute (DEP) faults are never ours at all: unprotecting a page to read/write does not make it executable, so retrying one loops forever. Every handler now passes them on (`T7`; this was an infinite loop in every handler, the engine included, before the fix).
- **A locked CSV.** If another program holds the CSV open (a viewer, Excel), the dump retries the rename for about 100 ms and otherwise leaves the fresh report in `<path>.tmp` and says so on stderr. The next dump after the lock clears replaces the CSV normally.
- **CSV counts.** `read_faults` / `write_faults` are pages that faulted at least once per copy-back cycle, not instruction counts: a page read 500 times in one cycle counts once. The `never_read` / `sparse` / `hot` verdicts compare `read_faults` to cycles, so treat them as a screening heuristic and confirm interesting buffers in Ghidra.
- **Fault cost.** Each fault cost about 50 microseconds in these tests. That is fine for rare reads and a regression for buffers read every frame.
- **Coverage.** A buffer unread in one test run may be read in a menu, a save, or a rare scene. Run a logger across varied play before enabling any lazy mode.

## Alias view: the default for lazy mode

`copyback_engine.c` only runs lazy mode on buffers that have an alias view, because the stress test showed that every other lazy path hands wrong data to concurrent readers. In practice:

- Create the game-visible buffer with `lcb_alloc_aliased(size, &game_view, &alias_view)` (a pagefile-backed section mapped twice), give `game_view` to the game, and pass `alias_view` to `lcb_register`. Call `lcb_init()` before `lcb_register`.
- A buffer registered without an alias stays eager in lazy mode and prints one stderr note per buffer. The CSV verdict column reads `lazy`, `eager(no_alias)`, `eager(too_small)` (allowlisted but under one page, so nothing can be protected) or `eager(not_allowlisted)`, so you can see exactly which buffers are really lazy.
- `LCB_ALLOW_UNSAFE_LAZY=1` overrides this and runs lazy on un-aliased buffers anyway. It is racy with several reader threads; use it only for measurements or single-threaded readers.
- If the runtime cannot allocate the game's buffers as sections (for example, memory handed out by the game itself with `VirtualAlloc`), lazy mode will not apply to them, and the logger is still useful for finding what to do with them.

## Live toggle

The engine's mode can be switched while the game is running, so you can A/B frame times in one session without restarting. Three ways to trigger it:

| Method | How |
|---|---|
| Code | `lcb_set_mode(M_EAGER)`, `M_LOG` or `M_LAZY`; `lcb_get_mode()` reads it back |
| Hotkeys | set `LCB_HOTKEYS=1`, then **Ctrl+Shift+F9** eager, **F10** log, **F11** lazy, **F12** write the CSV now |
| Control file | set `LCB_CONTROL=<path>`, then write `eager`, `log`, `lazy` or `dump` into that file (it is acted on once the file's time and content have stayed the same for two consecutive 100 ms polls, so a half-written file is never taken for a command; it is re-acted on whenever either changes, and once at startup if the file already exists) |

Each change is announced on stderr. Call `lcb_frame()` once per presented frame (from one thread): the CSV header then reports the mean and max frame time **per mode**, and a frame that spans a switch is discarded, so the toggle gives you its own comparison.

Why switching is safe at any moment: each buffer remembers whether its current arming owes a copy (`armed_lazy`), decided when it was armed rather than from the current mode. A buffer keeps serving reads correctly under the old rules until its next cycle. That cycle then runs `lcb_on_gpu_write` under the new mode, and anything a lazy cycle still owed is repaid by a full copy before the new mode applies. The vectored exception handler is now always installed, which costs nothing while no page is armed.

Tested: `t_toggle_engine` runs lazy, eager, log, lazy, eager for 80 frames each on the 133 MB stress workload with four reader threads, and read **0 wrong pages** across every switch (steady-state frame totals below). `t_control` checks the control-file path, including `dump` and ignoring garbage. The **hotkeys are untested**: they use `GetAsyncKeyState`, which can't be driven headlessly.

| Segment (80 frames each, first 10 skipped) | Hook | Frame total |
|---|---|---|
| lazy | 0.66 ms | 0.84 ms |
| eager | 7.56 ms | 7.60 ms |
| log | 8.45 ms | 9.71 ms |
| lazy again | 2.12 ms | 2.18 ms |
| eager again | 7.41 ms | 7.43 ms |

The second lazy segment is slower than the first because the adaptive logic is still re-probing hot buffers after the mode change. Log mode costs more than eager by design, because it re-arms and traps every cycle.

## Recommended workflow

1. Run `copyback_engine.c` with `LCB_MODE=log` over varied play. Read the CSV. Each buffer gets a verdict: `never_read`, `sparse` or `hot`.
2. Open each reader instruction address in Ghidra (image base + RVA) to confirm what the game is doing with it.
3. Put the `never_read` and `sparse` buffers in an allow file.
4. Run with `LCB_MODE=lazy LCB_ALLOW=allow.txt`. Compare frame times and watch for visual bugs, I/O errors and crashes. Any new fault in the log under lazy mode is a read you missed.
5. If a buffer misbehaves, remove its name from the allow file. No rebuild needed.
6. To compare modes in a running session, use the live toggle (hotkeys or the control file) and read the per-mode frame times from the CSV header.

## Synthetic tests

`tests/` has two harnesses, a small per-behavior one and a heavier stress one (below). The small one plays both sides: a fake GPU writes known byte patterns into a "GPU" buffer, the runtime hook is called, and "game" threads read the CPU-visible buffer. Build with `tests\build.bat` (MSVC x64; `python tests/gen_wrappers.py` regenerates the thin `t_*.c` wrappers). It uses a 256 KB buffer (64 pages), so absolute numbers say little about a real game's multi-megabyte buffers. They show relative behavior only.

| Test | What it checks |
|---|---|
| T1 | Data is correct on random reads across 2000 cycles |
| T2 | How many pages stay armed after one page is touched (granularity) |
| T3a / T3b | Cost when one page is read per cycle / when the buffer is never read (and no stale data later) |
| T4 | Cost when every page is read every cycle (hot buffer) |
| T5 | Two threads read the same page the instant it is published (torn-read race) |

Results from one run (Windows 11, `us` = microseconds per cycle; plain eager memcpy of the buffer was about 5 us):

| Variant | T1 wrong | Armed after 1 touch | T3a sparse | T3b never read | T4 hot | T5 wrong reads |
|---|---|---|---|---|---|---|
| lazy_a (whole) | 0 | 0 / 64 | 72 us | 1.5 us | 72 us | 213 |
| lazy_b (paged) | 0 | 63 / 64 | 5.4 us, stayed lazy | 1.5 us | 6.9 us | 113 |
| lazy_c (adaptive) | 0 | 63 / 64 | 5.9 us, stayed lazy | 1.5 us | 6.8 us | 108 |
| engine, lazy, no alias (unsafe override) | 0 | 63 / 64 | 6.3 us | 1.4 us | 8.2 us | 115 |
| engine, lazy, alias view | 0 | 63 / 64 | 5.0 us | 1.3 us | 6.5 us | **0** |
| engine, log mode | 0 | 63 / 64 | 73 us | 73 us | 257 us | 0 |

Log mode is slow by design: it copies eagerly and also re-arms every cycle and traps every read, so it is for measuring, not for shipping.

What the tests showed:

- **Correctness holds**, including a late read after 20000 unread cycles (no stale data).
- **The torn-read race is real.** Without an alias view, readers got wrong data (stale `0xEE` bytes) in roughly 100 to 250 of 20000 cycles in this run (counts vary from run to run; one earlier run of `lazy_b` saw 1). With the alias view, 0. This is the strongest argument for the alias view when the game's buffers can be section-backed.
- **A fault is expensive, about 50 us here**, which is ten times a 256 KB memcpy. Lazy wins when a buffer is rarely read or very large, and loses when it is read every cycle. Never-read buffers cost about 1.5 us per cycle, so the saving on those is real.
- **Two perf bugs were found and fixed.** `lazy_b` counted total faults, so a buffer read once per cycle went permanently eager after 64 cycles (T3a: 54 us instead of 5 us). And the eager path in `lazy_b`, `lazy_c` and the engine called `VirtualProtect` every cycle even when nothing was armed, costing about 50 us instead of 5 us on hot buffers (T4 dropped from about 54 us to about 7 us after skipping it when nothing is armed). Both fixes are measured in the table above.
- **`logger_b` was exact**: 500 read faults and 50 write faults on the watched buffer (one per cycle, since the CSV counts faulted pages per cycle), 1 page read, 1 page written, the same reader address 500 times, and zero for the untouched buffer. `logger_a` also got the reads right but showed 0 writes, because the first read disarms the whole buffer, so use `logger_b` when writes matter.
- **`logger_c` is a coarse cross-check**: it found the one touched page and nothing in the untouched buffer, but it also reports an upper bound only, with no read/write split or instruction address.

Bugs these tests caught and that are now fixed: the engine's no-alias lazy path deadlocked (it copied into a page that was still `PAGE_NOACCESS`, faulting inside its own handler), and `logger_c` marked every page as touched at start because it checked residency before trimming.

### Stress test

`tests/harness_stress.c` is a heavier workload: 22 buffers (133 MB total: 6 never-read 16 MB, 8 sparse 4 MB, 4 medium 1 MB, 4 hot 256 KB), four game threads verifying a stamp at both ends of every page they read, and 400 frames. At frame 201 a scene change flips the access pattern: the hot buffers go idle and the sparse buffers become fully read, which exercises the adaptive logic. The fake GPU stamps every page each frame (untimed); the table times the hook, and "frame total" is hook plus the game threads reading (16-core machine, 6.9 million verified page reads per run).

| Variant | Wrong reads (of 6.9 M) | Frame total, phase 1 | Frame total, phase 2 | p99 / max frame |
|---|---|---|---|---|
| engine, eager (baseline) | 0 | 7.71 ms | 8.12 ms | 11.2 / 13.9 ms |
| lazy_a (whole) | 2,696,906 (39%) | 10.31 ms | 13.25 ms | 15.9 / 16.5 ms |
| lazy_b (paged) | 5,148 | 2.35 ms | 4.25 ms | 11.5 / 50.2 ms |
| lazy_c (adaptive) | 3,803 | 2.11 ms | 3.78 ms | 11.2 / 39.3 ms |
| engine, lazy, no alias, `LCB_ALLOW_UNSAFE_LAZY=1` | 1,049 | 2.56 ms | 4.52 ms | 11.8 / 73.1 ms |
| engine, lazy, no alias (default: stays eager) | 0 | 7.53 ms | 8.10 ms | 10.8 / 12.1 ms |
| engine, lazy, alias view | **0** | **0.90 ms** | **3.32 ms** | **7.0** / 43.5 ms |

(The engine rows are from a re-run after the alias view became the default, so they differ slightly from the first run; p99 and max vary run to run.)

Phase 1 is the steady state with mostly idle buffers; phase 2 is after the scene change. Late reads of never-read buffers were correct in every variant.

What it showed:

- **The alias view is the only variant that is both fast and correct under load.** It was about 8.5 times faster than eager in phase 1 (0.91 vs 7.71 ms per frame) and 2.7 times faster in phase 2, with zero wrong reads in 6.9 million.
- **Without it, lazy mode is not safe with several reader threads.** The page-granular variants returned wrong data on about 0.02 to 0.08% of reads. These are real torn or stale reads, not a harness artifact, because the eager baseline and the alias variant both read zero.
- **`lazy_a` is unusable here.** Its handler unprotects the whole buffer and then copies up to 16 MB, so other threads read stale data for the whole copy (39% of reads were wrong), and it was slower than eager.
- **The adaptive logic recovered from the scene change.** After frame 201 the formerly sparse buffers went eager within a cycle or two, so phase 2 stayed well below the cost of faulting every page lazily. The tail frames (max 39 to 69 ms) are probably the scene-change frame itself, which I have not confirmed.
- **The caveats matter.** Eager copying is fast on this machine (133 MB in about 7.7 ms), and the fake GPU never overlaps the copy. A real game's gain depends on how much of its copy-back volume is never read, which is what the logger finds out first.

## Running the whole suite

```powershell
python tests/gen_wrappers.py          # regenerate the thin t_*.c wrappers (only needed after editing the generator)
powershell -File tests/run_all.ps1    # builds with MSVC, runs every test with a timeout, writes tests/out/report.txt
```

`run_all.ps1` exits non-zero if a build fails (old executables are deleted first, so a failed build can never run stale code), a test fails, or a test times out. A GitHub Actions workflow (`.github/workflows/tests.yml`) runs the same thing on `windows-latest`.

How the pass/fail rules work: every harness returns a failing exit code on a wrong answer. Correctness (T1/T3/T4, stale data on never-read buffers, odd sizes, foreign faults) is asserted for everything. Variants that claim to be race-free (eager, alias-view lazy, log mode, the toggle and chaos builds) must also read **zero** wrong pages under concurrency. The deliberately racy sketches (`lazy_a/b/c`, and the engine with `LCB_ALLOW_UNSAFE_LAZY=1`) report their wrong-read counts but are not asserted on them, because the race is the documented reason not to use them.

What the 23 tests cover: per-variant correctness, granularity, cost and a two-thread race (`t_lazy_*`, `t_engine_*`); the 133 MB four-thread stress run (`t_stress_*`); live toggling under load (`t_toggle_engine`); a chaos run with random mode flips every 1 to 3 ms plus random scene changes over 23 million verified reads (`t_fuzz_engine`); control-file switching including near-miss words (`t_control`); loggers with known workloads (`t_logger_*`); and the edge cases in `t_edge` (kernel-side `ReadFile`/`WriteFile`, game writes, odd sizes, unaligned buffers, foreign exceptions, page-straddling reads, allowlist, CSV verdicts, log-mode hooks, unregister, slot reuse, concurrent dumps with a reader checking the CSV is never torn, a 128 MB buffer) and `t_edge_overflow` (registering past `MAX_BUFS`).

**Not covered by any test:** the hotkeys, the `VirtualProtect` failure fallback, 32-bit builds, more than one process, anti-cheat, real GPU/driver behavior, and any real game. See the next section for why that last gap matters most.

## Synthetic versus real testing

The synthetic suite is good at one thing: proving the **mechanism** is sound. It caught a crash on odd buffer sizes, a deadlock in the no-alias path, a logger that marked every page touched at startup, handlers that retry foreign faults forever, torn reads (and that the alias view removes them), and that the build script had been silently failing. It is a safety net for refactoring, and it gives relative costs: a fault costs about 50 us here, arming 128 MB costs about what copying it does (once), and a re-arm of an untouched buffer is nearly free.

It cannot answer the question the project exists for: **does the real game read the copied-back data, how often, and from where?** Every speedup in this README (the "8.5x") comes from an access mix I invented: 6 buffers never read, 8 sparse, 4 medium, 4 hot. If a real game reads most of its copy-back volume, the gain is near zero or negative, and no synthetic test can tell you that. Other things a synthetic harness bakes in, and a real layer will not:

- **The copy may not be a plain memcpy.** If the runtime converts or detiles when copying back, a page-granular lazy copy is impossible; you would copy the whole resource on first touch (that is `lazy_a`'s model, which did badly under concurrency here).
- **The fake GPU finishes instantly.** Real GPU work is still in flight when you want to arm; the fence hook matters far more in a real layer.
- **There may be a better hook than page faults.** If the game reads results through API calls (`Map`/`Unmap`, queries), the right moment to copy back is that API call: no protection tricks, no torn reads. Faults only earn their complexity for memory the game reads without telling the API.
- **Hardware and software context.** These numbers are one 16-core desktop with fast memcpy. A unified-memory SoC shares bandwidth between CPU and GPU, so the copy may cost more there, or less. Games also bring 32-bit builds (this code is x64 only), their own exception handlers, anti-cheat, and large pages.

The practical order of work: run the engine in **log mode** on the real game first (it never changes behavior), look at which buffers are never read and which instructions read the rest, confirm the interesting ones in Ghidra, and only then try lazy mode on an allowlist, using the live toggle to compare real frame times in one session. Treat the synthetic suite as the regression harness for that work, not as evidence that it will pay off.

## License

MIT. See `LICENSE`.
