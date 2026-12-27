// SPDX-License-Identifier: BSD-2-Clause-Patent
// venusdec FILE.h264 WIDTH HEIGHT [md5|OUT.nv12] : decodes an Annex B stream with the video codec (service AppleAVD of PipaVenus.cpp).
// md5: one line per frame, the same sums as `ffmpeg -i FILE -pix_fmt nv12 -f framemd5 -`.
#include <CommonCrypto/CommonDigest.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static size_t start_code(const uint8_t *p, size_t n, size_t at) {
    for (; at + 3 < n; ++at) if (!p[at] && !p[at + 1] && p[at + 2] == 1) return at;
    return n;
}
// The end of the access unit that begins at `at`: before the next one's first unit that is not a further slice of this picture.
static size_t unit_end(const uint8_t *p, size_t n, size_t at) {
    int picture = 0;
    for (size_t s = start_code(p, n, at); s < n; s = start_code(p, n, s + 3)) {
        const unsigned type = p[s + 3] & 31u;
        const int slice = type == 1 || type == 5, first = slice && s + 4 < n && (p[s + 4] & 0x80);
        if (picture && (first || (!slice && type >= 6 && type <= 9))) return s > at && !p[s - 1] ? s - 1 : s;
        if (slice) picture = 1;
    }
    return n;
}
static double now(void) {return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;}
static void state(io_connect_t c) {
    uint64_t o[9]; uint32_t n = 9;
    if (!IOConnectCallScalarMethod(c, 3, NULL, 0, o, &n))
        printf("phase %llu error %lld codec %llx changes %llu in %llu out %llu references %llu fault %llx at %llx\n", o[0], (long long)o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8]);
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 4) {fprintf(stderr, "usage: venusdec FILE.h264 WIDTH HEIGHT [md5|OUT.nv12]\n"); return 2;}
    FILE *f = fopen(argv[1], "rb"), *out = NULL;
    if (!f) {perror(argv[1]); return 1;}
    fseek(f, 0, SEEK_END); const size_t bytes = (size_t)ftell(f); rewind(f);
    uint8_t *data = malloc(bytes);
    if (!data || fread(data, 1, bytes, f) != bytes) return 1;
    const int md5 = argc > 4 && !strcmp(argv[4], "md5");
    if (argc > 4 && !md5 && !(out = fopen(argv[4], "wb"))) {perror(argv[4]); return 1;}
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleAVD"));
    io_connect_t c = 0;
    kern_return_t k = s ? IOServiceOpen(s, mach_task_self(), 0, &c) : KERN_FAILURE;
    if (k) {fprintf(stderr, "open: %x (service %x; kern.pipa_venus=4 first)\n", k, s); return 1;}
    // VENUS_DEBUG="flags[,property,word,value]": flags 1 decode order, 2 log all messages, bits 8-15 leave out this property (from 1),
    // bits 16-21 the firmware's log level; property: change this one's word to value
    uint64_t in[7] = {2, strtoull(argv[2], 0, 0), strtoull(argv[3], 0, 0)};
    uint32_t given = 3;
    if (getenv("VENUS_DEBUG")) {char *p = getenv("VENUS_DEBUG"); given = 7; for (int i = 3; i < 7 && *p; ++i) {in[i] = strtoull(p, &p, 0); if (*p == ',') ++p;}}
    uint64_t info[3]; uint32_t n = 3;
    const double begun = now();
    if ((k = IOConnectCallScalarMethod(c, 0, in, given, info, &n))) {fprintf(stderr, "session: %x\n", k); return 1;}
    printf("session in %.0f ms: frame %llu bytes, stride %llu, colours at %llu\n", (now() - begun) * 1e3, info[0], info[1], info[2]);
    uint8_t *frame = NULL;
    if (posix_memalign((void **)&frame, 16384, info[0])) return 1;
    memset(frame, 0, info[0]);
    size_t at = 0; unsigned fed = 0, got = 0, damaged = 0; int ended = 0, rc = 0;
    const double t0 = now(); double last = t0, first = 0;
    for (;;) {
        int moved = 0;
        if (!ended) {
            const size_t e = at < bytes ? unit_end(data, bytes, at) : at;
            const uint64_t ts = fed;
            k = IOConnectCallMethod(c, 1, &ts, 1, e > at ? data + at : NULL, e - at, NULL, NULL, NULL, NULL);
            if (!k) {moved = 1; if (e == at) ended = 1; else {++fed; at = e;}}
            else if (k != kIOReturnBusy) {printf("feed %u (%zu bytes): %x\n", fed, e - at, k); rc = 1; break;}
        }
        uint64_t o[6]; n = 6; size_t size = info[0];
        k = IOConnectCallMethod(c, 2, NULL, 0, NULL, 0, o, &n, frame, &size);
        if (!k) {
            moved = 1;
            if (!first) first = now() - t0;
            if (o[5] & 8u) ++damaged;
            if (md5 || out) {
                CC_MD5_CTX m; uint8_t sum[16];
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                CC_MD5_Init(&m);
                for (uint64_t y = 0; y < o[3] + o[3] / 2; ++y) {
                    const uint8_t *row = y < o[3] ? frame + (o[1] + y) * info[1] + o[0] : frame + info[2] + (o[1] / 2 + y - o[3]) * info[1] + (o[0] & ~1ull);
                    if (out) fwrite(row, 1, o[2], out); else CC_MD5_Update(&m, row, (CC_LONG)o[2]);
                }
                if (md5) {CC_MD5_Final(sum, &m); printf("F %u ts %llu %llux%llu flags %llx ", got, o[4], o[2], o[3], o[5]); for (int i = 0; i < 16; ++i) printf("%02x", sum[i]); printf("\n");}
            }
            ++got;
        } else if (k == kIOReturnNoFrames) break;
        else if (k != kIOReturnNotReady) {printf("frame %u: %x\n", got, k); rc = 1; break;}
        if (moved) last = now(); else {if (now() - last > 3) {printf("nothing for 3 s\n"); rc = 1; break;} usleep(300);}
    }
    const double dt = now() - t0;
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    printf("%u units in, %u frames out, %u damaged, %.2f s = %.0f frames/s, first after %.0f ms, CPU %.2f s\n", fed, got, damaged, dt, got / dt, first * 1e3,
           u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6);
    state(c);
    IOServiceClose(c);
    return rc;
}
