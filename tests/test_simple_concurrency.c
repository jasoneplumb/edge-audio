/*
 * Intent: threaded host tests for the freshness-first transport
 * (ACCEPTANCE.md A-09, A-10): one producer and one consumer on real threads
 * at capacity one and at the default capacity, with arbitrary block sizes,
 * injected known gaps, unknown-duration loss and a consumer that stalls.
 * Every delivered frame must be untorn, strictly ordered and fully accounted
 * for, and no write may wait on the stalled consumer beyond one frame copy.
 */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <time.h>

#include "edge_audio/simple.h"
#include "support/test.h"

#define FS EAS_FRAME_SAMPLES
#define TOTAL_SAMPLES (20000u * FS)
#define MAX_BLOCK 1000u

typedef struct {
    eas_transport t;
    uint32_t seed;
    /* producer-side truth */
    uint64_t gap_samples;
    uint64_t gaps;
    uint64_t unknown_losses;
    uint64_t written;
    long max_write_ns;
} run_ctx;

static int16_t pattern(uint64_t pos)
{
    return (int16_t)(uint16_t)(pos * 2654435761u >> 7);
}

static uint32_t next_rand(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

static long now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static void *producer(void *arg)
{
    run_ctx *c = arg;
    static int16_t buf[MAX_BLOCK]; /* one producer thread at a time */
    uint32_t s = c->seed, lost = 0;
    uint64_t pos = 0;
    while (c->written < TOTAL_SAMPLES) {
        uint32_t n = 1 + next_rand(&s) % MAX_BLOCK;
        eas_block_info info = { lost, lost, 0 };
        uint32_t r = next_rand(&s) % 64;
        if (r == 0) { /* known gap */
            uint32_t g = 1 + next_rand(&s) % 700;
            lost += g;
            info.lost_before = info.lost_after = lost;
            pos += g;
            c->gap_samples += g;
            c->gaps++;
        } else if (r == 1) { /* unknown-duration loss: position does not move */
            info.unknown_loss = 1;
            c->unknown_losses++;
        }
        for (uint32_t i = 0; i < n; i++)
            buf[i] = pattern(pos + i);
        long t0 = now_ns();
        eas_status st = eas_write(&c->t, buf, n, &info);
        long dt = now_ns() - t0;
        if (dt > c->max_write_ns)
            c->max_write_ns = dt;
        if (st != EAS_OK)
            break;
        pos += n;
        c->written += n;
    }
    eas_finish(&c->t);
    return NULL;
}

static void run(uint32_t capacity, uint32_t seed, int stall_every)
{
    static run_ctx c;
    memset(&c, 0, sizeof(c));
    c.seed = seed;
    eas_config cfg = { capacity, 0, 0 };
    EA_CHECK_EQ(eas_init(&c.t, &cfg), EAS_OK);

    pthread_t th;
    EA_CHECK_EQ(pthread_create(&th, NULL, producer, &c), 0);

    eas_frame f;
    eas_loss sum = { 0 };
    uint64_t delivered = 0, prev_end = 0, torn = 0, misordered = 0, unbalanced = 0;
    eas_pop_kind k;
    for (uint64_t iter = 0;; iter++) {
        EA_CHECK_EQ(eas_pop(&c.t, &f, &k), EAS_OK);
        if (k == EAS_POP_END || k == EAS_POP_FAULT)
            break;
        if (k == EAS_POP_EMPTY) {
            sched_yield();
            continue;
        }
        for (uint32_t i = 0; i < FS; i++)
            if (f.samples[i] != pattern(f.first_sample + i)) {
                torn++;
                break;
            }
        if (delivered > 0 && f.first_sample < prev_end)
            misordered++;
        /* Position identity from simple.h. */
        if (f.first_sample - prev_end != f.loss_before.gap_samples +
                                         f.loss_before.partial_samples +
                                         f.loss_before.evicted_frames * FS)
            unbalanced++;
        prev_end = f.first_sample + FS;
        sum.gap_samples += f.loss_before.gap_samples;
        sum.gaps += f.loss_before.gaps;
        sum.unknown_losses += f.loss_before.unknown_losses;
        sum.partial_samples += f.loss_before.partial_samples;
        sum.partials += f.loss_before.partials;
        sum.evicted_frames += f.loss_before.evicted_frames;
        delivered++;
        if (stall_every && iter % (uint64_t)stall_every == 0) {
            struct timespec nap = { 0, 2 * 1000 * 1000 }; /* consumer stalls */
            nanosleep(&nap, NULL);
        }
    }
    EA_CHECK_EQ(pthread_join(th, NULL), 0);
    EA_CHECK_EQ(k, EAS_POP_END);
    EA_CHECK_EQ(torn, 0);
    EA_CHECK_EQ(misordered, 0);
    EA_CHECK_EQ(unbalanced, 0);

    eas_stats st;
    EA_CHECK_EQ(eas_stats_get(&c.t, &st), EAS_OK);
    EA_CHECK(c.written >= TOTAL_SAMPLES); /* the producer ran to completion */
    EA_CHECK_EQ(st.queued, 0);
    EA_CHECK_EQ(st.frames_delivered, delivered);
    EA_CHECK(st.high_water <= capacity);
    /* Conservation: every assembled frame was delivered or evicted. */
    EA_CHECK_EQ(st.frames_assembled, st.frames_delivered + st.total.evicted_frames);
    /* Everything recorded reached a delivered frame or is still pending. */
    EA_CHECK_EQ(sum.gap_samples + st.pending.gap_samples, st.total.gap_samples);
    EA_CHECK_EQ(sum.gaps + st.pending.gaps, st.total.gaps);
    EA_CHECK_EQ(sum.unknown_losses + st.pending.unknown_losses, st.total.unknown_losses);
    EA_CHECK_EQ(sum.partial_samples + st.pending.partial_samples, st.total.partial_samples);
    EA_CHECK_EQ(sum.partials + st.pending.partials, st.total.partials);
    EA_CHECK_EQ(sum.evicted_frames + st.pending.evicted_frames, st.total.evicted_frames);
    /* ... and matches what the producer injected. */
    EA_CHECK_EQ(st.total.gap_samples, c.gap_samples);
    EA_CHECK_EQ(st.total.gaps, c.gaps);
    EA_CHECK_EQ(st.total.unknown_losses, c.unknown_losses);
    /* Every written sample is in a delivered frame, an evicted frame or a
     * discarded partial. */
    EA_CHECK_EQ(st.frames_assembled * FS + st.total.partial_samples, c.written);
    if (stall_every)
        EA_CHECK(st.total.evicted_frames > 0);
    /* No write waited on the stalled consumer beyond a frame copy (a loose
     * bound: scheduling noise on a loaded host, not lock hold). */
    EA_CHECK(c.max_write_ns < 100L * 1000 * 1000);
    eas_deinit(&c.t);
}

static void capacity_one_concurrency(void)
{
    run(1, 1, 0);
    run(1, 2, 64);
}

static void default_capacity_concurrency(void)
{
    run(EAS_DEFAULT_SLOTS, 3, 0);
    run(EAS_DEFAULT_SLOTS, 4, 32);
}

int main(void)
{
    EA_RUN(capacity_one_concurrency);
    EA_RUN(default_capacity_concurrency);
    return EA_TEST_SUMMARY();
}
