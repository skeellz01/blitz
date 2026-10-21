#include "thread.h"
#include "thread_test_hooks.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
typedef SRWLOCK test_mutex_t;
typedef CONDITION_VARIABLE test_condition_t;
static test_mutex_t hook_lock = SRWLOCK_INIT;
#else
#include <pthread.h>
typedef pthread_mutex_t test_mutex_t;
typedef pthread_cond_t test_condition_t;
static test_mutex_t hook_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

// Keep assertions enabled even when tests are built in Release mode.
#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); \
        abort(); \
    } \
} while (0)

static void test_lock(test_mutex_t *lock) {
#ifdef _WIN32
    AcquireSRWLockExclusive(lock);
#else
    CHECK(pthread_mutex_lock(lock) == 0);
#endif
}

static void test_unlock(test_mutex_t *lock) {
#ifdef _WIN32
    ReleaseSRWLockExclusive(lock);
#else
    CHECK(pthread_mutex_unlock(lock) == 0);
#endif
}

static int allocation_failure_after = -1;
static int worker_failure_after = -1;
static size_t live_allocations;

// Failure counters are changed only when submitter tasks are no longer running.
// The lock also protects allocation bookkeeping shared by workers and submitters.
// Count down individual allocations/worker starts to exercise partial startup
// cleanup deterministically rather than relying on real resource exhaustion.
static int should_fail(int *remaining) {
    if (*remaining < 0) {
        return 0;
    }
    if (*remaining == 0) {
        return 1;
    }
    (*remaining)--;
    return 0;
}

static void* test_allocate(size_t count, size_t size, int clear) {
    test_lock(&hook_lock);
    void *pointer = NULL;
    if (!should_fail(&allocation_failure_after)) {
        pointer = clear ? calloc(count, size) : malloc(size);
        if (pointer != NULL) {
            live_allocations++;
        }
    }
    test_unlock(&hook_lock);
    return pointer;
}

void* thread_test_calloc(size_t count, size_t size) {
    return test_allocate(count, size, 1);
}

void* thread_test_malloc(size_t size) {
    return test_allocate(1, size, 0);
}

void thread_test_free(void *pointer) {
    if (pointer != NULL) {
        test_lock(&hook_lock);
        CHECK(live_allocations > 0);
        live_allocations--;
        free(pointer);
        test_unlock(&hook_lock);
    }
}

int thread_test_fail_worker(void) {
    test_lock(&hook_lock);
    int fail = should_fail(&worker_failure_after);
    test_unlock(&hook_lock);
    return fail;
}

typedef struct {
    test_mutex_t lock;
    test_condition_t changed;
    size_t arrived;
    int open;
} gate_t;

static void gate_init(gate_t *gate) {
    gate->arrived = 0;
    gate->open = 0;
#ifdef _WIN32
    InitializeSRWLock(&gate->lock);
    InitializeConditionVariable(&gate->changed);
#else
    CHECK(pthread_mutex_init(&gate->lock, NULL) == 0);
    CHECK(pthread_cond_init(&gate->changed, NULL) == 0);
#endif
}

static void gate_wait(gate_t *gate) {
#ifdef _WIN32
    CHECK(SleepConditionVariableSRW(&gate->changed, &gate->lock, INFINITE, 0));
#else
    CHECK(pthread_cond_wait(&gate->changed, &gate->lock) == 0);
#endif
}

static void gate_signal(gate_t *gate) {
#ifdef _WIN32
    WakeAllConditionVariable(&gate->changed);
#else
    CHECK(pthread_cond_broadcast(&gate->changed) == 0);
#endif
}

// Wait for workers to reach the controlled boundary before asserting or
// releasing them; arbitrary sleeps cannot establish that an operation is in flight.
static void gate_wait_for_arrivals(gate_t *gate, size_t count) {
    test_lock(&gate->lock);
    while (gate->arrived < count) {
        gate_wait(gate);
    }
    test_unlock(&gate->lock);
}

static void gate_open(gate_t *gate) {
    test_lock(&gate->lock);
    gate->open = 1;
    gate_signal(gate);
    test_unlock(&gate->lock);
}

static void gate_destroy(gate_t *gate) {
#ifndef _WIN32
    CHECK(pthread_cond_destroy(&gate->changed) == 0);
    CHECK(pthread_mutex_destroy(&gate->lock) == 0);
#else
    (void) gate;
#endif
}

static void block_task(void *argument) {
    gate_t *gate = argument;
    test_lock(&gate->lock);
    gate->arrived++;
    gate_signal(gate);
    while (!gate->open) {
        gate_wait(gate);
    }
    test_unlock(&gate->lock);
}

static void increment_task(void *argument) {
    int *count = argument;
    (*count)++;
}

static int null_argument_seen;

static void null_task(void *argument) {
    CHECK(argument == NULL);
    null_argument_seen++;
}

static void test_invalid_arguments(void) {
    CHECK(thread_pool_create(0) == NULL);
    CHECK(thread_pool_create(SIZE_MAX) == NULL);
    CHECK(thread_pool_submit(NULL, null_task, NULL) == -1);
    CHECK(thread_pool_wait(NULL) == -1);
    thread_pool_destroy(NULL);

    thread_pool_t *pool = thread_pool_create(1);
    CHECK(pool != NULL);
    CHECK(thread_pool_wait(pool) == 0);
    CHECK(thread_pool_submit(pool, NULL, NULL) == -1);
    CHECK(thread_pool_submit(pool, null_task, NULL) == 0);
    CHECK(thread_pool_wait(pool) == 0);
    CHECK(null_argument_seen == 1);
    thread_pool_destroy(pool);
}

static void test_batches(void) {
    int counts[256] = {0};
    thread_pool_t *pool = thread_pool_create(4);
    CHECK(pool != NULL);
    for (int batch = 0; batch < 3; batch++) {
        for (size_t i = 0; i < 256; i++) {
            CHECK(thread_pool_submit(pool, increment_task, &counts[i]) == 0);
        }
        CHECK(thread_pool_wait(pool) == 0);
        for (size_t i = 0; i < 256; i++) {
            CHECK(counts[i] == batch + 1);
        }
    }
    thread_pool_destroy(pool);
}

static void test_parallel_workers(void) {
    gate_t gate;
    gate_init(&gate);
    thread_pool_t *pool = thread_pool_create(4);
    CHECK(pool != NULL);
    for (int i = 0; i < 4; i++) {
        CHECK(thread_pool_submit(pool, block_task, &gate) == 0);
    }
    // All four tasks must start before any can finish; serial execution deadlocks.
    gate_wait_for_arrivals(&gate, 4);
    gate_open(&gate);
    CHECK(thread_pool_wait(pool) == 0);
    thread_pool_destroy(pool);
    gate_destroy(&gate);
}

typedef struct {
    thread_pool_t *target;
    int counts[128];
} submitter_t;

static void submit_task(void *argument) {
    submitter_t *submitter = argument;
    for (size_t i = 0; i < 128; i++) {
        CHECK(thread_pool_submit(submitter->target, increment_task,
                                 &submitter->counts[i]) == 0);
    }
}

static void test_multiple_submitters(void) {
    thread_pool_t *target = thread_pool_create(4);
    thread_pool_t *producers = thread_pool_create(4);
    CHECK(target != NULL && producers != NULL);
    submitter_t submitters[4] = {0};
    for (size_t i = 0; i < 4; i++) {
        submitters[i].target = target;
        CHECK(thread_pool_submit(producers, submit_task, &submitters[i]) == 0);
    }
    // Join submitters before declaring the target's batch complete.
    thread_pool_destroy(producers);
    CHECK(thread_pool_wait(target) == 0);
    for (size_t i = 0; i < 4; i++) {
        for (size_t j = 0; j < 128; j++) {
            CHECK(submitters[i].counts[j] == 1);
        }
    }
    thread_pool_destroy(target);
}

typedef struct {
    int *next;
    int expected;
} ordered_task_t;

static void ordered_task(void *argument) {
    ordered_task_t *task = argument;
    CHECK(*task->next == task->expected);
    (*task->next)++;
}

static void test_fifo_and_shutdown(void) {
    gate_t gate;
    gate_init(&gate);
    thread_pool_t *pool = thread_pool_create(1);
    CHECK(pool != NULL);
    CHECK(thread_pool_submit(pool, block_task, &gate) == 0);
    gate_wait_for_arrivals(&gate, 1);

    int next = 0;
    ordered_task_t tasks[128];
    for (int i = 0; i < 128; i++) {
        tasks[i].next = &next;
        tasks[i].expected = i;
        CHECK(thread_pool_submit(pool, ordered_task, &tasks[i]) == 0);
    }
    // Every task is queued behind a blocked worker. Destroy must finish them all.
    gate_open(&gate);
    thread_pool_destroy(pool);
    CHECK(next == 128);
    gate_destroy(&gate);
}

static void test_creation_failures(void) {
    for (int i = 0; i < 2; i++) {
        allocation_failure_after = i;
        CHECK(thread_pool_create(4) == NULL);
        allocation_failure_after = -1;
        CHECK(live_allocations == 0);
    }
    for (int i = 0; i < 4; i++) {
        worker_failure_after = i;
        CHECK(thread_pool_create(4) == NULL);
        worker_failure_after = -1;
        CHECK(live_allocations == 0);
    }
}

static void test_submission_failure(void) {
    gate_t gate;
    gate_init(&gate);
    thread_pool_t *pool = thread_pool_create(1);
    CHECK(pool != NULL);
    CHECK(thread_pool_submit(pool, block_task, &gate) == 0);
    gate_wait_for_arrivals(&gate, 1);

    int accepted = 0;
    int rejected = 0;
    CHECK(thread_pool_submit(pool, increment_task, &accepted) == 0);
    allocation_failure_after = 0;
    CHECK(thread_pool_submit(pool, increment_task, &rejected) == -1);
    allocation_failure_after = -1;
    CHECK(thread_pool_submit(pool, increment_task, &accepted) == 0);

    gate_open(&gate);
    CHECK(thread_pool_wait(pool) == 0);
    CHECK(accepted == 2 && rejected == 0);
    thread_pool_destroy(pool);
    gate_destroy(&gate);
}

int main(void) {
    test_invalid_arguments();
    test_batches();
    test_parallel_workers();
    test_multiple_submitters();
    test_fifo_and_shutdown();
    test_creation_failures();
    test_submission_failure();
    CHECK(live_allocations == 0);
    puts("Thread pool tests passed.");
    return 0;
}
