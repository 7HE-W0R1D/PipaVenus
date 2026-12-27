// SPDX-License-Identifier: BSD-2-Clause-Patent
// venusfw FILE: hands the video codec's firmware (venus.mbn) to the kernel (kern.pipa_venus_fw), once per startup, as root.
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: venusfw FILE\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    long bytes = ftell(f);
    rewind(f);
    void *data = bytes > 0 ? malloc((size_t)bytes) : NULL;
    if (!data || fread(data, 1, (size_t)bytes, f) != (size_t)bytes) { fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
    fclose(f);
    if (sysctlbyname("kern.pipa_venus_fw", NULL, NULL, data, (size_t)bytes)) { perror("kern.pipa_venus_fw"); return 1; }
    printf("%ld bytes given to the kernel\n", bytes);
    return 0;
}
