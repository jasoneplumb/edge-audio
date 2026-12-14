/*
 * Intent: opt-in freshness-first capture transport (issue #2): one producer,
 * one consumer, a few preallocated 20 ms frame slots, oldest-first eviction,
 * explicit loss accounting. Separate build target (edgeaudio_simple) with its
 * own eas_ prefix; it shares only the platform port (port.h) with the core.
 *
 * Written from the issue text and SPEC.md; it is not the SPEC.md stream API
 * and makes no SPEC.md conformance claim. ACCEPTANCE.md lists what is
 * verified on the host and what still needs a board.
 *
 * Format: 16 kHz mono PCM16 (host-endian int16), 320 samples per frame.
 *
 * Threading: eas_write, eas_finish and eas_fault are producer calls and must
 * not run concurrently with each other, so call them from one thread (or
 * serialize them externally; the closed flag they share is not atomic).
 * eas_pop and eas_stats_get may run on any other thread. eas_init and eas_deinit must not race with anything.
 * One mutex guards the queue, the loss records and the statistics. It is held
 * only to copy one frame into a slot (producer) or out of a slot into caller
 * storage (consumer), or to update counters; no pointer to a slot ever leaves
 * the transport. Neither side waits for the other beyond that hold.
 *
 * Positions: every frame carries the source position of its first sample.
 * Positions advance by every sample written and by every known-duration gap,
 * so for consecutive delivered frames P and F
 *
 *   F.first_sample - P.first_sample - EAS_FRAME_SAMPLES
 *     == F.loss_before.gap_samples + F.loss_before.partial_samples
 *        + F.loss_before.evicted_frames * EAS_FRAME_SAMPLES
 *
 * and for the first delivered frame the same holds with P ending at
 * start_position. An unknown-duration loss adds nothing to the position:
 * after one (loss_before.unknown_losses > 0) positions are lower bounds on
 * the true source position.
 */
#ifndef EDGE_AUDIO_SIMPLE_H
#define EDGE_AUDIO_SIMPLE_H

#include <stdint.h>

#include "edge_audio/port.h"

#define EAS_SAMPLE_RATE_HZ 16000u
#define EAS_FRAME_SAMPLES  320u /* 20 ms at 16 kHz */
#define EAS_MAX_SLOTS      4u
#define EAS_DEFAULT_SLOTS  EAS_MAX_SLOTS

/* A lost-sample counter step at or above this is treated as the counter
 * having moved backwards (or by an implausible amount): the loss cannot be
 * positioned, so the transport faults. */
#define EAS_MAX_COUNTER_STEP 0x80000000u

typedef enum {
    EAS_OK = 0,
    EAS_ERR_ARG,    /* NULL pointer, bad capacity, or output inside the transport */
    EAS_ERR_STATE,  /* input already closed by eas_finish or a fault */
    EAS_ERR_FAULTED /* this call faulted the transport (see eas_stats.fault) */
} eas_status;

typedef enum {
    EAS_POP_FRAME = 0, /* *out holds the oldest queued frame */
    EAS_POP_EMPTY,     /* nothing queued; input still open */
    EAS_POP_END,       /* drained after eas_finish */
    EAS_POP_FAULT      /* drained after a fault (terminal) */
} eas_pop_kind;

typedef enum {
    EAS_FAULT_NONE = 0,
    EAS_FAULT_SOURCE,         /* producer reported a read/DMA failure (eas_fault) */
    EAS_FAULT_AMBIGUOUS_LOSS, /* loss that cannot be positioned relative to a block */
    EAS_FAULT_POSITION_LIMIT  /* the source position would pass UINT64_MAX */
} eas_fault_kind;

/* Loss between two points of the stream. Counters are 64-bit and cannot wrap
 * in any realistic run (2^64 samples is ~36 million years at 16 kHz). */
typedef struct {
    uint64_t gap_samples;     /* samples lost in known-duration gaps */
    uint64_t gaps;            /* known-duration gap reports */
    uint64_t unknown_losses;  /* unknown-duration loss reports */
    uint64_t partial_samples; /* samples of incomplete frames discarded */
    uint64_t partials;        /* incomplete frames discarded (gap, loss, shutdown) */
    uint64_t evicted_frames;  /* complete frames evicted, oldest first */
} eas_loss;

typedef struct {
    uint64_t first_sample; /* source position of samples[0] */
    eas_loss loss_before;  /* lost since the previous delivered frame */
    int16_t  samples[EAS_FRAME_SAMPLES];
} eas_frame;

typedef struct {
    uint32_t capacity;           /* slots, 1..EAS_MAX_SLOTS; 0 = EAS_DEFAULT_SLOTS */
    uint64_t start_position;     /* source position of the first sample */
    uint32_t lost_counter_start; /* current value of the source's lost-sample counter */
} eas_config;

/* Loss information for one block. The source keeps a free-running 32-bit
 * count of samples it lost (e.g. bytes overwritten in a receive-queue
 * overflow / 2) and reads it immediately before and after acquiring the block.
 * The transport takes differences modulo 2^32, so the counter may wrap.
 *   - lost_before moved since the previous block: a known gap before the block.
 *   - lost_after != lost_before: samples were lost while the block was being
 *     acquired, possibly inside it; the gap cannot be positioned, so the
 *     block is rejected and the transport faults (EAS_FAULT_AMBIGUOUS_LOSS).
 *   - unknown_loss: samples were lost before the block, count unknown
 *     (e.g. a recovered read timeout); recorded, and the position does not
 *     advance for it. */
typedef struct {
    uint32_t lost_before;
    uint32_t lost_after;
    uint8_t  unknown_loss;
} eas_block_info;

typedef struct {
    uint64_t       frames_assembled; /* complete frames queued */
    uint64_t       frames_delivered; /* frames returned by eas_pop */
    uint64_t       samples_rejected; /* samples of a block that faulted */
    eas_loss       total;            /* every loss ever recorded */
    eas_loss       pending;          /* recorded but not yet attached to a frame */
    uint32_t       queued;           /* frames in the queue now */
    uint32_t       high_water;       /* most frames ever queued at once */
    uint8_t        input_closed;     /* eas_finish or a fault has run */
    eas_fault_kind fault;
    uint32_t       fault_code;       /* eas_fault's code; 0 for internal faults */
    uint64_t       fault_position;   /* next source position when the fault hit;
                                        accounting stops here (a rejected block
                                        and the loss it reports are not
                                        recorded beyond samples_rejected) */
} eas_stats;

/* Caller-allocated (static storage works); every field is private. */
typedef struct {
    ea_mutex  lock;
    /* guarded by lock */
    eas_frame slots[EAS_MAX_SLOTS];
    uint32_t  capacity;
    uint32_t  head;
    uint32_t  count;
    eas_stats st;
    /* producer-only */
    eas_frame staging;
    uint32_t  staged;
    uint32_t  lost_seen;
    uint64_t  next_position;
    uint8_t   closed;
} eas_transport;

/* cfg may be NULL (defaults: EAS_DEFAULT_SLOTS, position 0, counter 0). */
eas_status eas_init(eas_transport *t, const eas_config *cfg);
void       eas_deinit(eas_transport *t);

/* Producer. Appends count samples (any count, including 0) after applying
 * info's loss report (info may be NULL: no loss). A gap or loss discards a
 * partly assembled frame, counted in partial_samples. Each completed frame is
 * queued; with the queue full the oldest frame is evicted and its loss record
 * moves to the frame that becomes oldest. */
eas_status eas_write(eas_transport *t, const int16_t *samples, uint32_t count,
                     const eas_block_info *info);
/* Producer shutdown: closes input; a trailing partial frame is discarded and
 * counted in pending. Queued frames stay poppable, then EAS_POP_END. */
eas_status eas_finish(eas_transport *t);
/* Producer: terminal source failure (e.g. a failed read). As eas_finish, but
 * the queue drains to EAS_POP_FAULT with fault = EAS_FAULT_SOURCE. */
eas_status eas_fault(eas_transport *t, uint32_t code);

/* Consumer, non-blocking. Copies the oldest frame into *out, which must be
 * caller-owned storage outside the transport. */
eas_status eas_pop(eas_transport *t, eas_frame *out, eas_pop_kind *kind);
eas_status eas_stats_get(eas_transport *t, eas_stats *out);

#endif /* EDGE_AUDIO_SIMPLE_H */
