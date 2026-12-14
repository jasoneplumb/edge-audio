/*
 * Intent: single-threaded host tests for the freshness-first transport
 * (include/edge_audio/simple.h; ACCEPTANCE.md A-01..A-08): overflow order and
 * accounting, frame assembly across block sizes, output ownership, known
 * gaps, discarded partials, unknown-duration loss, ambiguous-loss faults,
 * counter wrap, and shutdown drain to END or the terminal fault.
 */
#include <stdint.h>

#include "edge_audio/simple.h"
#include "support/test.h"

#define FS EAS_FRAME_SAMPLES

/* Sample value as a function of source position: any frame's contents can
 * be checked against its first_sample. */
static int16_t pattern(uint64_t pos)
{
    return (int16_t)(uint16_t)(pos * 2654435761u >> 7);
}

static void fill(int16_t *buf, uint32_t n, uint64_t pos)
{
    for (uint32_t i = 0; i < n; i++)
        buf[i] = pattern(pos + i);
}

static int frame_matches(const eas_frame *f)
{
    for (uint32_t i = 0; i < FS; i++)
        if (f->samples[i] != pattern(f->first_sample + i))
            return 0;
    return 1;
}

static void init_cap(eas_transport *t, uint32_t capacity)
{
    eas_config cfg = { capacity, 0, 0 };
    EA_CHECK_EQ(eas_init(t, &cfg), EAS_OK);
}

/* Writes n samples continuing at pos (pattern-filled), no loss. */
static eas_status write_at(eas_transport *t, uint64_t pos, uint32_t n)
{
    static int16_t buf[4 * FS];
    fill(buf, n, pos);
    return eas_write(t, buf, n, NULL);
}

static void write_constant_frame(eas_transport *t, int16_t v)
{
    int16_t buf[FS];
    for (uint32_t i = 0; i < FS; i++)
        buf[i] = v;
    EA_CHECK_EQ(eas_write(t, buf, FS, NULL), EAS_OK);
}

static int loss_is_zero(const eas_loss *l)
{
    return l->gap_samples == 0 && l->gaps == 0 && l->unknown_losses == 0 &&
           l->partial_samples == 0 && l->partials == 0 && l->evicted_frames == 0;
}

static eas_pop_kind pop(eas_transport *t, eas_frame *f)
{
    eas_pop_kind k = EAS_POP_EMPTY;
    EA_CHECK_EQ(eas_pop(t, f, &k), EAS_OK);
    return k;
}

static void init_validates_config(void)
{
    eas_transport t;
    eas_config cfg = { EAS_MAX_SLOTS + 1, 0, 0 };
    EA_CHECK_EQ(eas_init(NULL, NULL), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_ERR_ARG);

    EA_CHECK_EQ(eas_init(&t, NULL), EAS_OK); /* defaults */
    for (uint32_t i = 0; i < EAS_DEFAULT_SLOTS + 2; i++)
        EA_CHECK_EQ(write_at(&t, (uint64_t)i * FS, FS), EAS_OK);
    eas_stats st;
    EA_CHECK_EQ(eas_stats_get(&t, &st), EAS_OK);
    EA_CHECK_EQ(st.queued, EAS_DEFAULT_SLOTS);
    EA_CHECK_EQ(st.high_water, EAS_DEFAULT_SLOTS);
    eas_deinit(&t);

    cfg.capacity = 0; /* 0 = default */
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_OK);
    eas_deinit(&t);
}

/* A-01: capacity 3, A/B/C/D in → B/C/D out, one eviction. */
static void overflow_order_and_accounting(void)
{
    eas_transport t;
    init_cap(&t, 3);
    write_constant_frame(&t, 'A');
    write_constant_frame(&t, 'B');
    write_constant_frame(&t, 'C');
    write_constant_frame(&t, 'D');

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.samples[0], 'B');
    EA_CHECK_EQ(f.samples[FS - 1], 'B');
    EA_CHECK_EQ(f.first_sample, FS);
    EA_CHECK_EQ(f.loss_before.evicted_frames, 1);
    EA_CHECK_EQ(f.loss_before.gap_samples, 0);
    EA_CHECK_EQ(f.loss_before.partial_samples, 0);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.samples[0], 'C');
    EA_CHECK_EQ(f.first_sample, 2 * FS);
    EA_CHECK(loss_is_zero(&f.loss_before));
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.samples[0], 'D');
    EA_CHECK_EQ(f.first_sample, 3 * FS);
    EA_CHECK(loss_is_zero(&f.loss_before));
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_EMPTY);

    eas_stats st;
    EA_CHECK_EQ(eas_stats_get(&t, &st), EAS_OK);
    EA_CHECK_EQ(st.frames_assembled, 4);
    EA_CHECK_EQ(st.frames_delivered, 3);
    EA_CHECK_EQ(st.total.evicted_frames, 1);
    EA_CHECK_EQ(st.high_water, 3);
    EA_CHECK_EQ(st.queued, 0);
    EA_CHECK(loss_is_zero(&st.pending));
    eas_deinit(&t);
}

/* A-01: a stalled consumer gets the newest frames, with every evicted frame
 * counted on the first one it receives. */
static void stalled_consumer_gets_newest(void)
{
    eas_transport t;
    init_cap(&t, 4);
    for (uint32_t i = 0; i < 100; i++)
        EA_CHECK_EQ(write_at(&t, (uint64_t)i * FS, FS), EAS_OK);

    eas_frame f;
    for (uint32_t i = 96; i < 100; i++) {
        EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
        EA_CHECK_EQ(f.first_sample, (uint64_t)i * FS);
        EA_CHECK(frame_matches(&f));
        EA_CHECK_EQ(f.loss_before.evicted_frames, i == 96 ? 96 : 0);
    }
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_EMPTY);
    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.total.evicted_frames, 96);
    EA_CHECK_EQ(st.frames_assembled, st.frames_delivered + st.total.evicted_frames);
    eas_deinit(&t);
}

/* A-01: an evicted frame's own loss record is not lost with it — it moves to
 * the frame that becomes oldest (capacity 2 and capacity 1). */
static void eviction_carries_loss(void)
{
    eas_transport t;
    init_cap(&t, 2);
    eas_block_info gap30 = { 30, 30, 0 };
    int16_t buf[FS];

    EA_CHECK_EQ(write_at(&t, 0, FS), EAS_OK);              /* A @0 */
    fill(buf, FS, FS + 30);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &gap30), EAS_OK);   /* B @350 */
    EA_CHECK_EQ(write_at(&t, 2 * FS + 30, FS), EAS_OK);    /* C @670, evicts A */
    EA_CHECK_EQ(write_at(&t, 3 * FS + 30, FS), EAS_OK);    /* D @990, evicts B */

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 2 * FS + 30);
    EA_CHECK(frame_matches(&f));
    EA_CHECK_EQ(f.loss_before.evicted_frames, 2);
    EA_CHECK_EQ(f.loss_before.gap_samples, 30);
    EA_CHECK_EQ(f.loss_before.gaps, 1);
    /* Position identity against start_position (0). */
    EA_CHECK_EQ(f.first_sample, f.loss_before.gap_samples +
                                f.loss_before.partial_samples +
                                f.loss_before.evicted_frames * FS);
    eas_deinit(&t);

    init_cap(&t, 1);
    eas_block_info gap5 = { 5, 5, 0 };
    fill(buf, FS, 5);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &gap5), EAS_OK);    /* @5 */
    EA_CHECK_EQ(write_at(&t, FS + 5, FS), EAS_OK);         /* @325 evicts @5 */
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, FS + 5);
    EA_CHECK_EQ(f.loss_before.gap_samples, 5);
    EA_CHECK_EQ(f.loss_before.evicted_frames, 1);
    EA_CHECK(frame_matches(&f));
    eas_deinit(&t);
}

/* A-02: frames assemble across arbitrary block sizes with exact positions. */
static void assembles_across_block_sizes(void)
{
    static const uint32_t sizes[] = { 1, 7, 312, 0, 320, 321, 959, 1, 2 * FS + 3, 17 };
    eas_transport t;
    eas_config cfg = { 4, 1000, 0 }; /* non-zero start position */
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_OK);

    uint64_t pos = 1000, expect = 1000, total = 0;
    eas_frame f;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        EA_CHECK_EQ(write_at(&t, pos, sizes[i]), EAS_OK);
        pos += sizes[i];
        total += sizes[i];
        while (pop(&t, &f) == EAS_POP_FRAME) {
            EA_CHECK_EQ(f.first_sample, expect);
            EA_CHECK(frame_matches(&f));
            EA_CHECK(loss_is_zero(&f.loss_before));
            expect += FS;
        }
    }
    EA_CHECK_EQ(expect - 1000, total / FS * FS);
    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.frames_assembled, total / FS);
    EA_CHECK_EQ(st.total.evicted_frames, 0);

    EA_CHECK_EQ(eas_write(&t, NULL, 0, NULL), EAS_OK); /* empty block */
    EA_CHECK_EQ(eas_write(&t, NULL, 1, NULL), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_write(NULL, NULL, 0, NULL), EAS_ERR_ARG);
    eas_deinit(&t);
}

/* A-03: pop copies into caller storage; neither side aliases the other. */
static void output_is_caller_owned(void)
{
    eas_transport t;
    init_cap(&t, 2);
    EA_CHECK_EQ(write_at(&t, 0, FS), EAS_OK);
    EA_CHECK_EQ(write_at(&t, FS, FS), EAS_OK);

    eas_frame first, second;
    EA_CHECK_EQ(pop(&t, &first), EAS_POP_FRAME);
    /* Scribbling on the caller's copy does not reach the queued frames. */
    for (uint32_t i = 0; i < FS; i++)
        first.samples[i] = 0;
    EA_CHECK_EQ(pop(&t, &second), EAS_POP_FRAME);
    EA_CHECK_EQ(second.first_sample, FS);
    EA_CHECK(frame_matches(&second));

    /* Reusing (and evicting) every slot does not change a frame already
     * copied out. */
    for (uint32_t i = 2; i < 8; i++)
        EA_CHECK_EQ(write_at(&t, (uint64_t)i * FS, FS), EAS_OK);
    EA_CHECK_EQ(second.first_sample, FS);
    EA_CHECK(frame_matches(&second));

    /* The output must not lie inside the transport. */
    eas_pop_kind k;
    EA_CHECK_EQ(eas_pop(&t, &t.slots[0], &k), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(&t, (eas_frame *)(void *)&t, &k), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(&t, &t.staging, &k), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(&t, NULL, &k), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(&t, &first, NULL), EAS_ERR_ARG);
    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.queued, 2); /* rejected pops took nothing */
    eas_deinit(&t);
}

/* A-04: a known gap mid-frame discards the partial; both are reported and
 * the position skips the gap. */
static void known_gap_discards_partial(void)
{
    eas_transport t;
    init_cap(&t, 4);
    EA_CHECK_EQ(write_at(&t, 0, FS), EAS_OK);       /* frame @0 */
    EA_CHECK_EQ(write_at(&t, FS, 100), EAS_OK);     /* partial @320..419 */

    int16_t buf[FS];
    eas_block_info gap50 = { 50, 50, 0 };
    fill(buf, FS, FS + 100 + 50);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &gap50), EAS_OK); /* frame @470 */

    /* Gap exactly on a frame boundary: no partial. */
    eas_block_info gap8 = { 58, 58, 0 };
    fill(buf, FS, 2 * FS + 150 + 8);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &gap8), EAS_OK);  /* frame @798 */

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 0);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, FS + 150);
    EA_CHECK(frame_matches(&f));
    EA_CHECK_EQ(f.loss_before.gap_samples, 50);
    EA_CHECK_EQ(f.loss_before.gaps, 1);
    EA_CHECK_EQ(f.loss_before.partial_samples, 100);
    EA_CHECK_EQ(f.loss_before.partials, 1);
    EA_CHECK_EQ(f.loss_before.unknown_losses, 0);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 2 * FS + 158);
    EA_CHECK(frame_matches(&f));
    EA_CHECK_EQ(f.loss_before.gap_samples, 8);
    EA_CHECK_EQ(f.loss_before.partials, 0);

    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.total.gap_samples, 58);
    EA_CHECK_EQ(st.total.gaps, 2);
    EA_CHECK_EQ(st.total.partial_samples, 100);
    eas_deinit(&t);
}

/* A-04: unknown-duration loss is reported, discards the partial, and does
 * not advance the position (positions after it are lower bounds). */
static void unknown_loss_is_reported(void)
{
    eas_transport t;
    init_cap(&t, 4);
    EA_CHECK_EQ(write_at(&t, 0, 200), EAS_OK);
    int16_t buf[FS];
    eas_block_info unk = { 0, 0, 1 };
    fill(buf, FS, 200);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &unk), EAS_OK);

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 200);
    EA_CHECK(frame_matches(&f));
    EA_CHECK_EQ(f.loss_before.unknown_losses, 1);
    EA_CHECK_EQ(f.loss_before.partial_samples, 200);
    EA_CHECK_EQ(f.loss_before.gap_samples, 0);

    /* Known and unknown loss reported together are both recorded. */
    eas_block_info both = { 12, 12, 1 };
    fill(buf, FS, 200 + FS + 12);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &both), EAS_OK);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 200 + FS + 12);
    EA_CHECK_EQ(f.loss_before.unknown_losses, 1);
    EA_CHECK_EQ(f.loss_before.gap_samples, 12);
    eas_deinit(&t);
}

/* A-05: loss that cannot be positioned faults; queued frames still drain,
 * then the terminal fault. */
static void ambiguous_loss_faults(void)
{
    eas_transport t;
    init_cap(&t, 4);
    EA_CHECK_EQ(write_at(&t, 0, 2 * FS + 40), EAS_OK);

    int16_t buf[FS];
    fill(buf, FS, 2 * FS + 40);
    eas_block_info moved = { 0, 3, 0 }; /* counter moved during the read */
    EA_CHECK_EQ(eas_write(&t, buf, FS, &moved), EAS_ERR_FAULTED);
    EA_CHECK_EQ(eas_write(&t, buf, FS, NULL), EAS_ERR_STATE);
    EA_CHECK_EQ(eas_finish(&t), EAS_ERR_STATE);
    EA_CHECK_EQ(eas_fault(&t, 1), EAS_ERR_STATE);

    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.fault, EAS_FAULT_AMBIGUOUS_LOSS);
    EA_CHECK_EQ(st.fault_position, 2 * FS + 40);
    EA_CHECK_EQ(st.samples_rejected, FS);
    EA_CHECK_EQ(st.pending.partial_samples, 40); /* trailing partial */
    EA_CHECK(st.input_closed);

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 0);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, FS);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FAULT);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FAULT); /* terminal, repeatable */
    eas_deinit(&t);

    /* A counter that moves backwards cannot be positioned either. */
    eas_config cfg = { 4, 0, 100 };
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_OK);
    eas_block_info back = { 99, 99, 0 };
    EA_CHECK_EQ(eas_write(&t, buf, FS, &back), EAS_ERR_FAULTED);
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.fault, EAS_FAULT_AMBIGUOUS_LOSS);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FAULT);
    eas_deinit(&t);
}

/* A-05: a faulted block's known gap is not added to total (documented in
 * simple.h: accounting stops at fault_position). */
static void faulted_block_gap_not_totaled(void)
{
    eas_transport t;
    init_cap(&t, 4);
    int16_t buf[FS];
    fill(buf, FS, 10);
    eas_block_info gap = { 10, 10, 0 };
    EA_CHECK_EQ(eas_write(&t, buf, FS, &gap), EAS_OK);

    eas_stats st;
    EA_CHECK_EQ(eas_stats_get(&t, &st), EAS_OK);
    EA_CHECK_EQ(st.total.gap_samples, 10);
    EA_CHECK_EQ(st.total.gaps, 1);

    /* 15 known samples precede the block, but the counter also moved inside
     * it: the whole report is rejected and none of it reaches total. */
    eas_block_info faulted = { 25, 30, 0 };
    EA_CHECK_EQ(eas_write(&t, buf, FS, &faulted), EAS_ERR_FAULTED);
    EA_CHECK_EQ(eas_stats_get(&t, &st), EAS_OK);
    EA_CHECK_EQ(st.total.gap_samples, 10);
    EA_CHECK_EQ(st.total.gaps, 1);
    EA_CHECK_EQ(st.samples_rejected, FS);
    EA_CHECK_EQ(st.fault_position, 10 + FS);
    eas_deinit(&t);
}

/* A-04: one block reporting both a known gap and an unknown-duration loss,
 * with the interrupted partial: every counter moves once, total matches the
 * frame's record, and the gap (not the unknown loss) advances the position. */
static void gap_and_unknown_loss_in_one_block(void)
{
    eas_transport t;
    init_cap(&t, 4);
    EA_CHECK_EQ(write_at(&t, 0, 50), EAS_OK);
    int16_t buf[FS];
    fill(buf, FS, 50 + 7);
    eas_block_info both = { 7, 7, 1 };
    EA_CHECK_EQ(eas_write(&t, buf, FS, &both), EAS_OK);

    eas_stats st;
    EA_CHECK_EQ(eas_stats_get(&t, &st), EAS_OK);
    EA_CHECK_EQ(st.total.gaps, 1);
    EA_CHECK_EQ(st.total.gap_samples, 7);
    EA_CHECK_EQ(st.total.unknown_losses, 1);
    EA_CHECK_EQ(st.total.partials, 1);
    EA_CHECK_EQ(st.total.partial_samples, 50);
    EA_CHECK(loss_is_zero(&st.pending));

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 50 + 7);
    EA_CHECK(frame_matches(&f));
    EA_CHECK_EQ(f.loss_before.gaps, 1);
    EA_CHECK_EQ(f.loss_before.gap_samples, 7);
    EA_CHECK_EQ(f.loss_before.unknown_losses, 1);
    EA_CHECK_EQ(f.loss_before.partials, 1);
    EA_CHECK_EQ(f.loss_before.partial_samples, 50);
    eas_deinit(&t);
}

/* A-12: NULL arguments are rejected per the header contract; eas_deinit(NULL)
 * is a no-op. */
static void null_arguments(void)
{
    eas_transport t;
    init_cap(&t, 2);
    eas_stats st;
    eas_frame f;
    eas_pop_kind k;
    EA_CHECK_EQ(eas_stats_get(NULL, &st), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_stats_get(&t, NULL), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(NULL, &f, &k), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(&t, NULL, &k), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_pop(&t, &f, NULL), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_finish(NULL), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_fault(NULL, 1), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_write(NULL, NULL, 0, NULL), EAS_ERR_ARG);
    EA_CHECK_EQ(eas_write(&t, NULL, 1, NULL), EAS_ERR_ARG);
    eas_deinit(NULL);
    eas_deinit(&t);
}

/* A-06: the source's 32-bit lost-sample counter may wrap; the 64-bit
 * position may not. */
static void counters_guarded_against_wrap(void)
{
    eas_transport t;
    eas_config cfg = { 4, 0, UINT32_MAX - 9 };
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_OK);
    int16_t buf[FS];
    eas_block_info wrapped = { 10, 10, 0 }; /* 20 samples lost across the wrap */
    fill(buf, FS, 20);
    EA_CHECK_EQ(eas_write(&t, buf, FS, &wrapped), EAS_OK);
    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, 20);
    EA_CHECK_EQ(f.loss_before.gap_samples, 20);
    EA_CHECK(frame_matches(&f));
    /* Largest accepted step, then one that reads as backwards. */
    eas_block_info big = { 10 + EAS_MAX_COUNTER_STEP - 1, 10 + EAS_MAX_COUNTER_STEP - 1, 0 };
    EA_CHECK_EQ(eas_write(&t, NULL, 0, &big), EAS_OK);
    eas_block_info over = { big.lost_before + EAS_MAX_COUNTER_STEP,
                            big.lost_before + EAS_MAX_COUNTER_STEP, 0 };
    EA_CHECK_EQ(eas_write(&t, NULL, 0, &over), EAS_ERR_FAULTED);
    eas_deinit(&t);

    /* Position limit: the block that would pass UINT64_MAX faults. */
    cfg.start_position = UINT64_MAX - 400;
    cfg.lost_counter_start = 0;
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_OK);
    EA_CHECK_EQ(write_at(&t, UINT64_MAX - 400, FS), EAS_OK);
    EA_CHECK_EQ(write_at(&t, UINT64_MAX - 80, FS), EAS_ERR_FAULTED);
    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.fault, EAS_FAULT_POSITION_LIMIT);
    EA_CHECK_EQ(st.fault_position, UINT64_MAX - 80);
    EA_CHECK_EQ(st.samples_rejected, FS);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, UINT64_MAX - 400);
    EA_CHECK(frame_matches(&f));
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FAULT);
    eas_deinit(&t);

    /* ... and so does a known gap that would. */
    EA_CHECK_EQ(eas_init(&t, &cfg), EAS_OK);
    eas_block_info huge = { 401, 401, 0 };
    EA_CHECK_EQ(eas_write(&t, NULL, 0, &huge), EAS_ERR_FAULTED);
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.fault, EAS_FAULT_POSITION_LIMIT);
    eas_deinit(&t);
}

/* A-07: shutdown drains complete frames, accounts for the trailing partial,
 * then END. */
static void finish_drains_then_end(void)
{
    eas_transport t;
    init_cap(&t, 4);
    EA_CHECK_EQ(write_at(&t, 0, 3 * FS + 100), EAS_OK);
    EA_CHECK_EQ(eas_finish(&t), EAS_OK);
    EA_CHECK_EQ(eas_finish(&t), EAS_ERR_STATE);
    EA_CHECK_EQ(write_at(&t, 3 * FS + 100, FS), EAS_ERR_STATE);

    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.pending.partial_samples, 100);
    EA_CHECK_EQ(st.pending.partials, 1);
    EA_CHECK_EQ(st.total.partial_samples, 100);
    EA_CHECK_EQ(st.fault, EAS_FAULT_NONE);
    EA_CHECK_EQ(st.queued, 3);

    eas_frame f;
    for (uint32_t i = 0; i < 3; i++) {
        EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
        EA_CHECK_EQ(f.first_sample, (uint64_t)i * FS);
    }
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_END);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_END);
    eas_deinit(&t);

    /* Loss recorded after the last complete frame stays visible at END. */
    init_cap(&t, 4);
    eas_block_info gap7 = { 7, 7, 0 };
    EA_CHECK_EQ(eas_write(&t, NULL, 0, &gap7), EAS_OK);
    EA_CHECK_EQ(eas_finish(&t), EAS_OK);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_END);
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.pending.gap_samples, 7);
    EA_CHECK_EQ(st.pending.partials, 0);
    eas_deinit(&t);
}

/* A-08: a source fault drains complete frames, accounts for the trailing
 * partial, then surfaces the fault and its code. */
static void source_fault_drains_then_fault(void)
{
    eas_transport t;
    init_cap(&t, 4);
    EA_CHECK_EQ(write_at(&t, 0, 2 * FS + 5), EAS_OK);
    EA_CHECK_EQ(eas_fault(&t, 0x107), EAS_OK);
    EA_CHECK_EQ(write_at(&t, 2 * FS + 5, FS), EAS_ERR_STATE);

    eas_stats st;
    eas_stats_get(&t, &st);
    EA_CHECK_EQ(st.fault, EAS_FAULT_SOURCE);
    EA_CHECK_EQ(st.fault_code, 0x107);
    EA_CHECK_EQ(st.fault_position, 2 * FS + 5);
    EA_CHECK_EQ(st.pending.partial_samples, 5);
    EA_CHECK_EQ(st.samples_rejected, 0);

    eas_frame f;
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FRAME);
    EA_CHECK_EQ(f.first_sample, FS);
    EA_CHECK_EQ(pop(&t, &f), EAS_POP_FAULT);
    eas_deinit(&t);
}

int main(void)
{
    EA_RUN(init_validates_config);
    EA_RUN(overflow_order_and_accounting);
    EA_RUN(stalled_consumer_gets_newest);
    EA_RUN(eviction_carries_loss);
    EA_RUN(assembles_across_block_sizes);
    EA_RUN(output_is_caller_owned);
    EA_RUN(known_gap_discards_partial);
    EA_RUN(unknown_loss_is_reported);
    EA_RUN(ambiguous_loss_faults);
    EA_RUN(faulted_block_gap_not_totaled);
    EA_RUN(gap_and_unknown_loss_in_one_block);
    EA_RUN(null_arguments);
    EA_RUN(counters_guarded_against_wrap);
    EA_RUN(finish_drains_then_end);
    EA_RUN(source_fault_drains_then_fault);
    return EA_TEST_SUMMARY();
}
