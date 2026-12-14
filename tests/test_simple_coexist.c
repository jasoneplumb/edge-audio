/*
 * Intent: the simple transport (edgeaudio_simple, eas_ prefix) and the core
 * stream API (edgeaudio, ea_ prefix) compile into and run in one binary with
 * no symbol or type clash (ACCEPTANCE.md A-11).
 */
#include "edge_audio/edge_audio.h"
#include "edge_audio/version.h"
#include "edge_audio/simple.h"
#include "support/test.h"

static void both_apis_in_one_binary(void)
{
    eas_transport t;
    EA_CHECK_EQ(eas_init(&t, NULL), EAS_OK);
    int16_t buf[EAS_FRAME_SAMPLES] = { 0 };
    EA_CHECK_EQ(eas_write(&t, buf, EAS_FRAME_SAMPLES, NULL), EAS_OK);
    eas_frame f;
    eas_pop_kind k;
    EA_CHECK_EQ(eas_pop(&t, &f, &k), EAS_OK);
    EA_CHECK_EQ(k, EAS_POP_FRAME);
    eas_deinit(&t);

    EA_CHECK(ea_version() != NULL);
    EA_CHECK_EQ(EAS_FRAME_SAMPLES, EA_FRAME_SAMPLES(EAS_SAMPLE_RATE_HZ));
}

int main(void)
{
    EA_RUN(both_apis_in_one_binary);
    return EA_TEST_SUMMARY();
}
