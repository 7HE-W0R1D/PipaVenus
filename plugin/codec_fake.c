// SPDX-License-Identifier: BSD-2-Clause-Patent
// A simulated video chip for vttest.m: up to 8 units on their way, each frame ready some time after it was fed. The frame carries its stamp in
// every byte. FAKE_LOSE=n never returns frame n, FAKE_DIE=n fails from unit n on, FAKE_REFUSE=1 has no room for a session.
#include "codec.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define N 8
struct fake {unsigned w, h; struct codec_info i; uint64_t stamp[N], ready[N]; unsigned head, count; FILE *f; pthread_mutex_t l; uint64_t total;};
int fake_open_count;
static long opt(const char *n) {const char *v = getenv(n); return v ? atol(v) : -1;}
static uint64_t t(void) {return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);}
IOReturn codec_open(void **c, unsigned w, unsigned h, struct codec_info *info) {
    if (opt("FAKE_REFUSE") > 0) return kIOReturnNoResources;
    struct fake *k = calloc(1, sizeof *k);
    const uint64_t s = (w + 127u) & ~127u;
    k->w = w; k->h = h; pthread_mutex_init(&k->l, NULL);
    k->i = *info = (struct codec_info){s * (((h + 31u) & ~31u) + (((h + 1u) / 2u + 15u) & ~15u)), s, s * ((h + 31u) & ~31u)};
    if (getenv("FAKE_RECORD")) k->f = fopen(getenv("FAKE_RECORD"), "wb");
    ++fake_open_count; *c = k; return 0;
}
IOReturn codec_feed(void *c, uint64_t stamp, const void *u, size_t n) {
    struct fake *k = c; IOReturn r = 0;
    pthread_mutex_lock(&k->l);
    if (opt("FAKE_DIE") >= 0 && (long)stamp >= opt("FAKE_DIE")) r = kIOReturnIOError;
    else if (k->count == N) r = kIOReturnBusy;
    else {
        if (k->f) fwrite(u, 1, n, k->f);
        if ((long)stamp != opt("FAKE_LOSE")) {const unsigned at = (k->head + k->count++) % N; k->stamp[at] = stamp; const uint64_t before = k->count > 1 ? k->ready[(at + N - 1) % N] : 0, now = t(); k->ready[at] = (before > now ? before : now) + 1000000;}
    }
    pthread_mutex_unlock(&k->l); return r;
}
IOReturn codec_next(void *c, struct codec_frame *f, void *o, size_t n) {
    struct fake *k = c; IOReturn r = kIOReturnNotReady;
    pthread_mutex_lock(&k->l);
    if (n < k->i.bytes) r = kIOReturnBadArgument;
    else if (k->count && t() >= k->ready[k->head]) {
        *f = (struct codec_frame){0, 0, k->w, k->h == 1088 ? 1080 : k->h, k->stamp[k->head], 0};
        memset(o, (int)(f->stamp & 255), k->i.colours); memset((char *)o + k->i.colours, (int)((f->stamp >> 8) + 100), k->i.bytes - k->i.colours);
        k->head = (k->head + 1) % N; --k->count; r = 0;
    }
    pthread_mutex_unlock(&k->l); return r;
}
void codec_close(void *c) {struct fake *k = c; if (k->f) fclose(k->f); --fake_open_count; pthread_mutex_destroy(&k->l); free(k);}
