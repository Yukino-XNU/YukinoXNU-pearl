/* SPDX-License-Identifier: MIT */
/* Host test for build/pearl-audio/core.h (PearlAudio.driver logic). */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "../pearl-audio/core.h"

static struct pearl_hal_ring ring;

static void test_convert(void)
{
    assert(pearl_hal_s16(0.0f) == 0);
    assert(pearl_hal_s16(1.0f) == 32767);
    assert(pearl_hal_s16(2.5f) == 32767);
    assert(pearl_hal_s16(-1.0f) == -32768);
    assert(pearl_hal_s16(-7.0f) == -32768);
    assert(pearl_hal_s16(0.5f) == 16384);   /* 16383.5 rounds away from 0 */
    assert(pearl_hal_s16(-0.5f) == -16384);
    float nan = __builtin_nanf("");
    assert(pearl_hal_s16(nan) == 0);
}

static void test_ring_basic(void)
{
    float in[2 * 4] = {0.5f, -0.5f, 1.0f, -1.0f, 0, 0, 0.25f, -0.25f};
    int16_t out[2 * 8];
    pearl_hal_ring_reset(&ring);
    assert(pearl_hal_ring_pop(&ring, out, 8) == 0);
    assert(pearl_hal_ring_push(&ring, in, 4) == 4);
    assert(pearl_hal_ring_pop(&ring, out, 3) == 3);
    assert(out[0] == 16384 && out[1] == -16384 && out[2] == 32767 && out[3] == -32768);
    assert(pearl_hal_ring_pop(&ring, out, 8) == 1);
    assert(out[0] == 8192 && out[1] == -8192);
    assert(atomic_load(&ring.dropped) == 0);
}

static void test_ring_full_drops_without_blocking(void)
{
    static float in[2 * PEARL_HAL_RING_FRAMES];
    static int16_t out[2 * PEARL_HAL_RING_FRAMES];
    pearl_hal_ring_reset(&ring);
    assert(pearl_hal_ring_push(&ring, in, PEARL_HAL_RING_FRAMES - 10) == PEARL_HAL_RING_FRAMES - 10);
    assert(pearl_hal_ring_push(&ring, in, 30) == 10);
    assert(atomic_load(&ring.dropped) == 20);
    assert(pearl_hal_ring_push(&ring, in, 1) == 0);
    assert(pearl_hal_ring_pop(&ring, out, PEARL_HAL_RING_FRAMES) == PEARL_HAL_RING_FRAMES);
}

static void test_ring_wraps_and_counter_overflow(void)
{
    float in[2 * 100];
    int16_t out[2 * 100];
    pearl_hal_ring_reset(&ring);
    /* Start near the 32-bit wrap of head/tail. */
    atomic_store(&ring.head, UINT32_MAX - 40);
    atomic_store(&ring.tail, UINT32_MAX - 40);
    for (int round = 0; round < 300; round++) {
        for (int i = 0; i < 100; i++) {
            in[2 * i] = (float)((round * 100 + i) % 1000) / 1000.0f;
            in[2 * i + 1] = -in[2 * i];
        }
        assert(pearl_hal_ring_push(&ring, in, 100) == 100);
        assert(pearl_hal_ring_pop(&ring, out, 100) == 100);
        for (int i = 0; i < 100; i++) {
            assert(out[2 * i] == pearl_hal_s16(in[2 * i]));
            assert(out[2 * i + 1] == pearl_hal_s16(in[2 * i + 1]));
        }
    }
}

/* One producer and one consumer thread: every frame arrives once, in order. */
#define STRESS_FRAMES 2000000U
static void *producer(void *unused)
{
    (void)unused;
    float in[2 * 64];
    uint32_t sent = 0;
    while (sent < STRESS_FRAMES) {
        uint32_t n = STRESS_FRAMES - sent < 64 ? STRESS_FRAMES - sent : 64;
        for (uint32_t i = 0; i < n; i++) {
            in[2 * i] = (float)((sent + i) % 30000) / 32767.0f;
            in[2 * i + 1] = 0;
        }
        uint32_t put = 0;
        while (put < n) /* the test retries; the driver drops instead */
            put += pearl_hal_ring_push(&ring, in + 2 * put, n - put);
        sent += n;
    }
    return NULL;
}

static void test_threads(void)
{
    pthread_t t;
    int16_t out[2 * 512];
    uint32_t got = 0;
    pearl_hal_ring_reset(&ring);
    assert(pthread_create(&t, NULL, producer, NULL) == 0);
    while (got < STRESS_FRAMES) {
        uint32_t n = pearl_hal_ring_pop(&ring, out, 512);
        for (uint32_t i = 0; i < n; i++) {
            int expect = pearl_hal_s16((float)((got + i) % 30000) / 32767.0f);
            assert(out[2 * i] == expect && out[2 * i + 1] == 0);
        }
        got += n;
    }
    pthread_join(t, NULL); /* retried pushes count as drops; data is exact */
}

static void test_clock(void)
{
    struct pearl_hal_clock c = {1000, 0, 100.0};
    double sample;
    uint64_t host;
    pearl_hal_clock_zero(&c, 1050, &sample, &host);
    assert(sample == 0.0 && host == 1000);
    pearl_hal_clock_zero(&c, 1100, &sample, &host);
    assert(sample == PEARL_HAL_PERIOD_FRAMES && host == 1100);
    pearl_hal_clock_zero(&c, 1150, &sample, &host);
    assert(sample == PEARL_HAL_PERIOD_FRAMES && host == 1100);
    /* At most one period per call: the HAL polls and catches up. */
    pearl_hal_clock_zero(&c, 1550, &sample, &host);
    assert(sample == 2.0 * PEARL_HAL_PERIOD_FRAMES && host == 1200);
}

int main(void)
{
    test_convert();
    test_ring_basic();
    test_ring_full_drops_without_blocking();
    test_ring_wraps_and_counter_overflow();
    test_threads();
    test_clock();
    puts("pearl_audio_hal_test: ok");
    return 0;
}
