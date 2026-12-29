#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <math.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint64_t compute_kernel(uint64_t iters, uint64_t seed) {
    uint64_t a = seed ^ 0x9e3779b97f4a7c15ULL;
    uint64_t b = seed + 0xbf58476d1ce4e5b9ULL;
    double x = 1.0000001 + (seed & 7) * 1e-6;
    double y = 0.9999999;
    for (uint64_t i = 0; i < iters; i++) {
        a ^= (a << 13); a ^= (a >> 7); a ^= (a << 17);
        b = (b * 6364136223846793005ULL + 1442695040888963407ULL) ^ a;
        x = x * y + 0.00000025;
        y = y * 0.99999999 + 0.00000001;
    }
    return a ^ b ^ (uint64_t)(x * 1e9);
}

typedef struct { int cpu; uint64_t iters; uint64_t res; } work_t;
static void *worker(void *arg) {
    work_t *w = (work_t *)arg;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(w->cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
    w->res = compute_kernel(w->iters, (uint64_t)w->cpu + 1);
    return NULL;
}

int main(void) {
    const uint64_t ITERS = 40000000ULL;
    /* 1. Single-core Prime (CPU7) */
    work_t w7 = { .cpu = 7, .iters = ITERS };
    double t0 = now_sec();
    worker(&w7);
    double dt_sc = now_sec() - t0;

    /* 2. Multi-core (all 8 CPUs) */
    pthread_t th[8];
    work_t w[8];
    t0 = now_sec();
    for (int i = 0; i < 8; i++) {
        w[i].cpu = i; w[i].iters = ITERS;
        pthread_create(&th[i], NULL, worker, &w[i]);
    }
    uint64_t sink = w7.res;
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], NULL);
        sink ^= w[i].res;
    }
    double dt_mc = now_sec() - t0;

    /* 3. Real DRAM STREAM-Triad Bandwidth (64 MB on CPU7, volatile sink) */
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(7, &set);
    sched_setaffinity(0, sizeof(set), &set);
    size_t count = (64 * 1024 * 1024) / sizeof(uint64_t);
    uint64_t *a = aligned_alloc(64, count * sizeof(uint64_t));
    uint64_t *b = aligned_alloc(64, count * sizeof(uint64_t));
    for (size_t i = 0; i < count; i++) { a[i] = i ^ 0x5a5a5a5aULL; b[i] = 0; }
    t0 = now_sec();
    for (int r = 0; r < 8; r++) {
        for (size_t i = 0; i < count; i += 4) {
            b[i]   = a[i]   + 3;
            b[i+1] = a[i+1] + 3;
            b[i+2] = a[i+2] + 3;
            b[i+3] = a[i+3] + 3;
        }
        sink ^= b[(size_t)r * 1024];
        a[r] ^= sink;
    }
    double dt_mem = now_sec() - t0;
    double mbps = (8.0 * (double)count * sizeof(uint64_t) * 2.0 / (1024.0 * 1024.0)) / dt_mem;
    free(a); free(b);

    /* 4. Kernel Syscall + Pipe Roundtrip Latency (measures ThinLTO + scheduler/VFS overhead) */
    int pfd[2];
    pipe(pfd);
    char ch = 1;
    const int SYSCALLS = 100000;
    t0 = now_sec();
    for (int i = 0; i < SYSCALLS; i++) {
        if (write(pfd[1], &ch, 1) != 1) break;
        if (read(pfd[0], &ch, 1) != 1) break;
    }
    double dt_pipe = now_sec() - t0;
    close(pfd[0]); close(pfd[1]);
    double pipe_us = (dt_pipe * 1e6) / SYSCALLS;

    printf("SC_CPU7_MS=%.1f SC_SCORE=%.1f MC_8CORE_MS=%.1f MC_SCORE=%.1f DRAM_BW_MBPS=%.1f PIPE_US=%.3f SINK=%llx\n",
           dt_sc * 1000.0, 10000.0 / dt_sc,
           dt_mc * 1000.0, (8.0 * 10000.0) / dt_mc,
           mbps, pipe_us, (unsigned long long)sink);
    return 0;
}
