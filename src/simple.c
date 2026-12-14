/*
 * Intent: freshness-first transport (issue #2, include/edge_audio/simple.h):
 * producer-side frame assembly and loss classification, a mutex-guarded
 * slot queue with oldest-first eviction, and consumer copy-out.
 *
 * Locking: t->lock guards slots/head/count/st. The producer-only fields
 * (staging, staged, lost_seen, next_position, closed) are touched by producer
 * calls alone, so eas_write, eas_finish and eas_fault must run on one thread
 * (or be externally serialized): closed is a plain field, not an atomic.
 * staging is read under the lock only while it is copied into a slot. The lock is never held across a call out of this file other than
 * memcpy/memset, and is never nested.
 */
#include <string.h>

#include "edge_audio/simple.h"

static void loss_add(eas_loss *dst, const eas_loss *src)
{
    dst->gap_samples += src->gap_samples;
    dst->gaps += src->gaps;
    dst->unknown_losses += src->unknown_losses;
    dst->partial_samples += src->partial_samples;
    dst->partials += src->partials;
    dst->evicted_frames += src->evicted_frames;
}

/* Records loss in both the pending record and the running total. */
static void record_locked(eas_transport *t, const eas_loss *l)
{
    loss_add(&t->st.pending, l);
    loss_add(&t->st.total, l);
}

/* Moves a partly assembled frame into the loss record (it can never complete
 * contiguously). Producer, under the lock. */
static void discard_partial_locked(eas_transport *t)
{
    if (t->staged == 0)
        return;
    eas_loss l = { 0 };
    l.partial_samples = t->staged;
    l.partials = 1;
    record_locked(t, &l);
    t->staged = 0;
}

/* Queues the completed staging frame. Producer, under the lock. */
static void enqueue_locked(eas_transport *t)
{
    t->staging.loss_before = t->st.pending;
    memset(&t->st.pending, 0, sizeof(t->st.pending));

    if (t->count == t->capacity) {
        /* Evict the oldest. Its loss record, plus the frame itself, now
         * precedes whichever frame becomes oldest: the next queued frame, or
         * the incoming one when capacity is 1. The evicted slot is not read
         * again; it is overwritten below as the new tail. */
        eas_loss carried = t->slots[t->head].loss_before;
        carried.evicted_frames += 1;
        t->st.total.evicted_frames += 1;
        t->head = (t->head + 1) % t->capacity;
        t->count--;
        loss_add(t->count ? &t->slots[t->head].loss_before
                          : &t->staging.loss_before,
                 &carried);
    }

    t->slots[(t->head + t->count) % t->capacity] = t->staging;
    t->count++;
    t->st.frames_assembled++;
    if (t->count > t->st.high_water)
        t->st.high_water = t->count;
}

/* Closes input: discards the trailing partial, records the fault (if any). */
static void close_input(eas_transport *t, eas_fault_kind fault, uint32_t code,
                        uint32_t rejected)
{
    ea_mutex_lock(&t->lock);
    discard_partial_locked(t);
    t->st.input_closed = 1;
    if (fault != EAS_FAULT_NONE) {
        t->st.fault = fault;
        t->st.fault_code = code;
        t->st.fault_position = t->next_position;
        t->st.samples_rejected += rejected;
    }
    ea_mutex_unlock(&t->lock);
    t->closed = 1;
}

eas_status eas_init(eas_transport *t, const eas_config *cfg)
{
    if (t == NULL)
        return EAS_ERR_ARG;
    uint32_t capacity = cfg ? cfg->capacity : 0;
    if (capacity == 0)
        capacity = EAS_DEFAULT_SLOTS;
    if (capacity > EAS_MAX_SLOTS)
        return EAS_ERR_ARG;

    memset(t, 0, sizeof(*t));
    t->capacity = capacity;
    if (cfg) {
        t->next_position = cfg->start_position;
        t->lost_seen = cfg->lost_counter_start;
    }
    /* ea_mutex_init returns void (port.h), so a failed init cannot be
     * reported here; the core's port use has the same limit. */
    ea_mutex_init(&t->lock);
    return EAS_OK;
}

void eas_deinit(eas_transport *t)
{
    if (t != NULL)
        ea_mutex_destroy(&t->lock);
}

eas_status eas_write(eas_transport *t, const int16_t *samples, uint32_t count,
                     const eas_block_info *info)
{
    if (t == NULL || (count > 0 && samples == NULL))
        return EAS_ERR_ARG;
    if (t->closed)
        return EAS_ERR_STATE;

    uint32_t known = 0;
    int unknown = 0;
    if (info != NULL) {
        /* Modulo-2^32 difference: correct across a counter wrap. */
        known = info->lost_before - t->lost_seen;
        if (known >= EAS_MAX_COUNTER_STEP || info->lost_after != info->lost_before) {
            close_input(t, EAS_FAULT_AMBIGUOUS_LOSS, 0, count);
            return EAS_ERR_FAULTED;
        }
        unknown = info->unknown_loss != 0;
    }

    /* The position after this block must stay representable. */
    if (known > UINT64_MAX - t->next_position ||
        count > UINT64_MAX - t->next_position - known) {
        close_input(t, EAS_FAULT_POSITION_LIMIT, 0, count);
        return EAS_ERR_FAULTED;
    }

    if (known > 0 || unknown) {
        eas_loss l = { 0 };
        l.gap_samples = known;
        l.gaps = known > 0;
        l.unknown_losses = (uint64_t)unknown;
        ea_mutex_lock(&t->lock);
        discard_partial_locked(t);
        record_locked(t, &l);
        ea_mutex_unlock(&t->lock);
        t->next_position += known;
    }
    if (info != NULL)
        t->lost_seen = info->lost_after;

    while (count > 0) {
        if (t->staged == 0)
            t->staging.first_sample = t->next_position;
        uint32_t room = EAS_FRAME_SAMPLES - t->staged;
        uint32_t n = count < room ? count : room;
        memcpy(&t->staging.samples[t->staged], samples, n * sizeof(int16_t));
        t->staged += n;
        t->next_position += n;
        samples += n;
        count -= n;
        if (t->staged == EAS_FRAME_SAMPLES) {
            ea_mutex_lock(&t->lock);
            enqueue_locked(t);
            ea_mutex_unlock(&t->lock);
            t->staged = 0;
        }
    }
    return EAS_OK;
}

eas_status eas_finish(eas_transport *t)
{
    if (t == NULL)
        return EAS_ERR_ARG;
    if (t->closed)
        return EAS_ERR_STATE;
    close_input(t, EAS_FAULT_NONE, 0, 0);
    return EAS_OK;
}

eas_status eas_fault(eas_transport *t, uint32_t code)
{
    if (t == NULL)
        return EAS_ERR_ARG;
    if (t->closed)
        return EAS_ERR_STATE;
    close_input(t, EAS_FAULT_SOURCE, code, 0);
    return EAS_OK;
}

eas_status eas_pop(eas_transport *t, eas_frame *out, eas_pop_kind *kind)
{
    if (t == NULL || out == NULL || kind == NULL)
        return EAS_ERR_ARG;
    /* The copy below must not overlap the transport (output ownership). */
    uintptr_t o = (uintptr_t)out, b = (uintptr_t)t;
    if (o < b + sizeof(*t) && b < o + sizeof(*out))
        return EAS_ERR_ARG;

    ea_mutex_lock(&t->lock);
    if (t->count > 0) {
        *out = t->slots[t->head];
        t->head = (t->head + 1) % t->capacity;
        t->count--;
        t->st.frames_delivered++;
        *kind = EAS_POP_FRAME;
    } else if (t->st.fault != EAS_FAULT_NONE) {
        *kind = EAS_POP_FAULT;
    } else if (t->st.input_closed) {
        *kind = EAS_POP_END;
    } else {
        *kind = EAS_POP_EMPTY;
    }
    ea_mutex_unlock(&t->lock);
    return EAS_OK;
}

eas_status eas_stats_get(eas_transport *t, eas_stats *out)
{
    if (t == NULL || out == NULL)
        return EAS_ERR_ARG;
    ea_mutex_lock(&t->lock);
    *out = t->st;
    out->queued = t->count;
    ea_mutex_unlock(&t->lock);
    return EAS_OK;
}
