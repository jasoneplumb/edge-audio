# Acceptance — simple freshness-first transport (issue #2)

> - **Scope:** the opt-in transport in `include/edge_audio/simple.h` and `src/simple.c`, built
>   as its own CMake target `edgeaudio_simple` (symbol prefix `eas_`).
> - **Source:** the Implementation and Acceptance sections of issue #2. The issue's v2
>   reference implementation, its supplied host tests and its acceptance list were not
>   available; this transport and these criteria were written from the issue text and
>   `SPEC.md`. They are not the reference and make no claim to match it.
> - **Relation to `SPEC.md`:** none normative; `SPEC.md` has no `eas_` content, and the tests here cite the `A-nn` ids below, not R/C/I/K/E/T ids. The transport does not implement the `SPEC.md`
>   stream API (`ea_*`), and no `SPEC.md` id is claimed for it.
> - **Status key:** **PASS (host)** = covered by a CTest test that passes on the host (Linux in
>   CI, macOS locally); **PENDING** = needs target hardware or another repository and has not
>   been run. No hardware measurement appears in this document.

## Behavior under test

One producer, one consumer, 16 kHz mono PCM16, 320-sample (20 ms) frames, 4 preallocated slots
inside a caller-allocated `eas_transport` (capacity 1–4 at `eas_init`). A single mutex guards
queue mutation and frame copying; `eas_pop` copies into caller-owned storage. With the queue
full, the oldest frame is evicted and counted. Each frame carries its source position and an
`eas_loss` record: what was lost between the previous delivered frame and this one (known gaps,
discarded partial frames, unknown-duration losses, evicted frames). A positional identity ties
the two together (see the header comment in `include/edge_audio/simple.h`).

## Host-verifiable criteria

| ID | Criterion (from issue #2) | Test | Status |
| --- | --- | --- | --- |
| A-01 | Overflow order and accounting: capacity 3 with A/B/C/D delivers B/C/D and counts one eviction; a stalled consumer receives the newest frames; an evicted frame's own loss record moves to the frame that becomes oldest | `tests/test_simple.c`: `overflow_order_and_accounting`, `stalled_consumer_gets_newest`, `eviction_carries_loss` | PASS (host) |
| A-02 | Complete frames assemble across arbitrary input block sizes (0, 1, sub-frame, multi-frame) with exact source positions, including a nonzero start position | `tests/test_simple.c`: `assembles_across_block_sizes` | PASS (host) |
| A-03 | Output ownership: pop copies into caller storage; changing the copy does not reach the queue, reusing or evicting slots does not change a copy already taken, and an output inside the transport is refused | `tests/test_simple.c`: `output_is_caller_owned` | PASS (host) |
| A-04 | Gap handling: a known gap advances the position and is reported; a partial frame it interrupts is discarded and reported separately; unknown-duration loss is reported and does not advance the position | `tests/test_simple.c`: `known_gap_discards_partial`, `unknown_loss_is_reported`, `gap_and_unknown_loss_in_one_block` | PASS (host) |
| A-05 | Ambiguous loss faults: loss reported while a block was being acquired (the lost-sample counter moved between the before and after reads) or a counter that moves backwards faults with `EAS_FAULT_AMBIGUOUS_LOSS`; the block is rejected and counted | `tests/test_simple.c`: `ambiguous_loss_faults`, `faulted_block_gap_not_totaled` (a faulted block's known gap stays out of `total`) | PASS (host) |
| A-06 | Source counters guarded against wrap: the source's 32-bit lost-sample counter is differenced modulo 2^32; a 64-bit position that would pass `UINT64_MAX` faults (`EAS_FAULT_POSITION_LIMIT`) instead of wrapping | `tests/test_simple.c`: `counters_guarded_against_wrap` | PASS (host) |
| A-07 | Shutdown drains complete frames, accounts for a trailing partial, then surfaces END; loss recorded after the last frame stays visible in `pending` | `tests/test_simple.c`: `finish_drains_then_end` | PASS (host) |
| A-08 | A terminal fault (source read/DMA failure or an internal fault) drains complete frames, accounts for the trailing partial, then surfaces the fault and its code | `tests/test_simple.c`: `source_fault_drains_then_fault`, `ambiguous_loss_faults` | PASS (host) |
| A-09 | Capacity-one concurrency: producer and consumer on separate threads, random block sizes, injected gaps and unknown losses; no torn or misordered frame, positional identity holds on every frame, every frame and every recorded loss accounted for | `tests/test_simple_concurrency.c`: `capacity_one_concurrency` | PASS (host) |
| A-10 | Stalled consumer under threads (default capacity and capacity one): evictions occur, all accounting balances, and no write waits on the consumer beyond a frame copy (bounded at 100 ms on the host) | `tests/test_simple_concurrency.c`: `capacity_one_concurrency`, `default_capacity_concurrency` | PASS (host) |
| A-11 | Own build target: the transport links beside the core API in one binary without symbol or type clashes; the core library does not contain it | `tests/test_simple_coexist.c`; `tests/test_boundary.c` (no hardware, clock or logging symbols in `src/`) | PASS (host) |
| A-12 | Fixed format and slots: 16 kHz, 320 samples per frame, 4 slots by default, capacity configurable from 1 to 4 and rejected outside it | `tests/test_simple.c`: `init_validates_config`, `null_arguments` | PASS (host) |

Further evidence from local runs during development, outside CI: `test_simple_concurrency` 10
times under ThreadSanitizer (clean), the three simple tests under AddressSanitizer and
UndefinedBehaviorSanitizer (clean), `ctest --repeat until-fail:50 -R test_simple` (150/150
passed), and `src/simple.c` compiled with the ESP32-S3 GCC 14.2 cross-compiler at
`-Wall -Wextra -Werror` (compile only; this is not an ESP-IDF project build).

## Hardware criteria

| ID | Criterion (from issue #2) | Status |
| --- | --- | --- |
| H-01 | Real ESP-IDF build output for ESP32-S3 of a synthetic bench that drives the transport. The issue's supplied bench was not available, so one has to be written | PENDING |
| H-02 | ESP32-S3 I2S adapter wiring for this transport with one microphone owner, reusing the existing board and codec setup in `adapters/soundguardian/`, and confirming the actual sample format and channel on the board | PENDING |
| H-03 | Board run: normal capture | PENDING |
| H-04 | Board run: stalled consumer | PENDING |
| H-05 | Board run: read/DMA failure | PENDING |
| H-06 | Board run: shutdown | PENDING |
| H-07 | Measurements for each run: mutex wait and hold times, sample age at pop, queue high-water mark (`eas_stats.high_water`), loss and capture deadline misses, reported with board, SDK version, task priorities and run duration | PENDING |

Adapter notes for H-02, from the transport's input contract. The adapter keeps a free-running
32-bit count of lost samples, incremented from the receive-queue overflow callback. It reads the
count immediately before and after each read and passes both in `eas_block_info`. If the count
moved during the read, the loss may lie inside the block, and the transport faults. A failed
read goes to `eas_fault`, and shutdown calls `eas_finish` after the capture task has exited.

## Product-adoption gates

| ID | Gate (from issue #2) | Status |
| --- | --- | --- |
| P-01 | Adoption stays gated on preserving Sound Guardian's independent two-second history and its structured loss/fault events | PENDING |
| P-02 | CommonGround coverage coordinated with jasoneplumb/commonground#70 and jasoneplumb/commonground-device#61: before any product path switches, an injected gap survives capture → ASR → journal → conversation state → query, including a fixture where the gap hides dissent or negation | PENDING |
