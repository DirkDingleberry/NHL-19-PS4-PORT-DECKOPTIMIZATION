/* deck (NHL 19 v1.60): BB_JOB_SPIN_US, how long the game's job workers poll before they sleep.
 *
 * The four "General Job" threads run EA's job loop (+0x32bc800..+0x32bd550). When the queue's
 * try-pop (+0x32b5960) finds nothing, a worker reads sceKernelGetProcessTimeCounter and polls
 * again, with no pause instruction, until the time since its last job passes a limit in
 * +0x61ec908; then it sleeps on its semaphore. The job manager sets that limit at start
 * (+0x32b8a95) from a float in its settings, 0.25 ms by default (+0x32b4bf2), in counter units
 * (ns here: the port's counter frequency is 1 GHz). Three loops compare against it:
 *
 *   +0x32bb634, +0x32bc31e, +0x32bd01d:  cmp [rip -> +0x61ec908], rax ; jae <poll again>
 *
 * On the Steam Deck the polling took about a quarter of the workers' ~1.9 cores (sampling
 * profile, docs/deck/12-slow-stretches.md), and CPU and GPU share one 15 W budget.
 *
 * BB_JOB_SPIN_US=<n> (0-100000) rewrites each compare to a fixed limit of n us:
 *
 *   cmp rax, n*1000 ; nop ; jbe <poll again>      (same 13 bytes, same jump target)
 *
 * "poll again while elapsed <= n" is the original test with the game's limit replaced. Every
 * site, and the store that sets the limit, must hold exactly the expected bytes, else nothing
 * changes. Unset, empty or not a number (BB_JOB_SPIN_US=off): the game's own limit, which is
 * printed once the game has set it. run.sh sets 50 for NHL 19 on Linux. */
#define _GNU_SOURCE
#include "runtime.h"
#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LIMIT = 0x61ec908, LIMIT_STORE = 0x32b8a95, SITE_BYTES = 13 };
static const uint32_t sites[] = {0x32bb634, 0x32bc31e, 0x32bd01d};
static const unsigned char *limit_at;
static int limit_reported;

static int32_t rip_target(uint32_t instruction_end) { return (int32_t)(LIMIT - (int64_t)instruction_end); }

/* cmp [rip+d], rax (48 39 05 d32) followed by jae rel32 (0f 83 r32). */
static int site_matches(const unsigned char *image, uint32_t site) {
    const unsigned char *p = image + site;
    int32_t disp;
    memcpy(&disp, p + 3, 4);
    return p[0] == 0x48 && p[1] == 0x39 && p[2] == 0x05 && disp == rip_target(site + 7) && p[7] == 0x0f && p[8] == 0x83;
}

void runtime_jobspin_init(unsigned char *image, uint64_t size) {
    if (size < LIMIT + 8) return;
    /* mov [rip+d], rax (48 89 05 d32): where the job manager stores its limit. */
    const unsigned char *store = image + LIMIT_STORE;
    int32_t disp;
    memcpy(&disp, store + 3, 4);
    if (store[0] != 0x48 || store[1] != 0x89 || store[2] != 0x05 || disp != rip_target(LIMIT_STORE + 7)) return;
    for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); ++i)
        if (!site_matches(image, sites[i])) return;
    limit_at = image + LIMIT;
    const char *env = getenv("BB_JOB_SPIN_US");
    if (!env || !isdigit((unsigned char)*env)) {
        printf("Job spin (deck): the game's own limit (BB_JOB_SPIN_US=<us> caps it)\n");
        return;
    }
    unsigned long us = strtoul(env, NULL, 10);
    if (us > 100000) us = 100000;
    const int32_t limit_ns = (int32_t)(us * 1000);
    for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); ++i) {
        unsigned char *p = image + sites[i];
        p[0] = 0x48; p[1] = 0x3d;           /* cmp rax, imm32 (sign-extended; at most 1e8) */
        memcpy(p + 2, &limit_ns, 4);
        p[6] = 0x90;                        /* nop */
        p[8] = 0x86;                        /* jae -> jbe, rel32 at p+9 unchanged */
    }
    printf("Job spin (deck): job workers poll at most %lu us for work before they sleep (BB_JOB_SPIN_US)\n", us);
}

/* With the wait report (frame stats): the limit the game set, once. */
void runtime_jobspin_report(void) {
    if (!limit_at || limit_reported) return;
    uint64_t limit;
    memcpy(&limit, limit_at, 8);
    if (!limit) return;
    limit_reported = 1;
    printf("Job spin (deck): the game's own limit is %.1f us%s\n", limit / 1000.0,
           getenv("BB_JOB_SPIN_US") && isdigit((unsigned char)*getenv("BB_JOB_SPIN_US")) ? " (replaced by BB_JOB_SPIN_US)" : "");
}
