/* deck: BB_JOB_SPIN_US (src/runtime_jobspin.c) on a synthetic image holding the expected bytes:
 * no change without the switch or when any site differs; with it, the rewritten compare polls
 * again exactly while the elapsed time is at most the limit (executed, Linux x86-64). */
#define _GNU_SOURCE
#include "runtime.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { LIMIT = 0x61ec908, LIMIT_STORE = 0x32b8a95, SIZE = LIMIT + 8 };
static const uint32_t sites[] = {0x32bb634, 0x32bc31e, 0x32bd01d};

static void put_rip(unsigned char *image, uint32_t at, unsigned char a, unsigned char b, unsigned char c) {
    const int32_t disp = (int32_t)(LIMIT - (int64_t)(at + 7));
    image[at] = a; image[at + 1] = b; image[at + 2] = c;
    memcpy(image + at + 3, &disp, 4);
}
static unsigned char *make_image(void) {
    unsigned char *image = calloc(1, SIZE);
    assert(image);
    put_rip(image, LIMIT_STORE, 0x48, 0x89, 0x05);
    for (size_t i = 0; i < 3; ++i) {
        put_rip(image, sites[i], 0x48, 0x39, 0x05);
        const int32_t rel = 6; /* to the "poll again" stub in run() */
        image[sites[i] + 7] = 0x0f; image[sites[i] + 8] = 0x83;
        memcpy(image + sites[i] + 9, &rel, 4);
    }
    return image;
}
/* mov rax, rdi ; <13 patched bytes> ; mov eax, 0 ; ret ; mov eax, 1 ; ret  -> 1 = poll again */
static int run(const unsigned char *site, uint64_t elapsed) {
    unsigned char *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(code != MAP_FAILED);
    static const unsigned char head[] = {0x48, 0x89, 0xf8};
    static const unsigned char tail[] = {0xb8, 0, 0, 0, 0, 0xc3, 0xb8, 1, 0, 0, 0, 0xc3};
    memcpy(code, head, 3);
    memcpy(code + 3, site, 13);
    memcpy(code + 16, tail, sizeof(tail));
    int (*fn)(uint64_t);
    void *entry = code;
    memcpy(&fn, &entry, sizeof(fn));
    const int result = fn(elapsed);
    munmap(code, 4096);
    return result;
}

int main(void) {
    unsigned char *image = make_image(), *copy = make_image();
    unsetenv("BB_JOB_SPIN_US");
    runtime_jobspin_init(image, SIZE);
    assert(!memcmp(image, copy, SIZE));
    setenv("BB_JOB_SPIN_US", "off", 1); /* not a number: the game's own limit, never 0 */
    runtime_jobspin_init(image, SIZE);
    assert(!memcmp(image, copy, SIZE));

    setenv("BB_JOB_SPIN_US", "40", 1);
    copy[sites[2] + 8] = 0x84; /* one site differs: nothing may change */
    runtime_jobspin_init(copy, SIZE);
    for (size_t i = 0; i < 2; ++i) assert(copy[sites[i]] == 0x48 && copy[sites[i] + 1] == 0x39);

    runtime_jobspin_init(image, SIZE);
    for (size_t i = 0; i < 3; ++i) {
        const unsigned char *p = image + sites[i];
        assert(run(p, 0) == 1);
        assert(run(p, 40000) == 1);
        assert(run(p, 40001) == 0);
        assert(run(p, 1u << 31) == 0);
    }
    setenv("BB_JOB_SPIN_US", "0", 1);
    unsigned char *zero = make_image();
    runtime_jobspin_init(zero, SIZE);
    assert(run(zero + sites[0], 0) == 1 && run(zero + sites[0], 1) == 0);

    /* The report reads the game's limit once it is set. */
    const uint64_t limit = 250000;
    memcpy(zero + LIMIT, &limit, 8); /* the last image that matched */
    runtime_jobspin_report();
    printf("Job spin patch: OK\n");
    return 0;
}
