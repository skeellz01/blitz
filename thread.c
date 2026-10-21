// The downloader uses separate pools for scheduling, file coordination, and
// transfer work, so a coordinator can join its workers without occupying their pool.
//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef _WIN32
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "thread.h"
#include <errno.h>
#include <time.h>

#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#include <process.h>

typedef HANDLE thread_handle_t;
typedef SRWLOCK thread_mutex_t;
typedef CONDITION_VARIABLE thread_condition_t;
#else
#include <pthread.h>

typedef pthread_t thread_handle_t;
typedef pthread_mutex_t thread_mutex_t;
typedef pthread_cond_t thread_condition_t;
#endif

// Only the test target replaces allocation and worker creation with fault hooks.
#ifdef BLITZ_THREAD_TESTING
#include "tests/thread_test_hooks.h"
#define pool_calloc thread_test_calloc
#define pool_malloc thread_test_malloc
#define pool_free thread_test_free
#else
#define pool_calloc calloc
#define pool_malloc malloc
#define pool_free free
#endif

typedef struct thread_task {
    void (*function)(void *);
    void *argument;
    struct thread_task *next;
} thread_task_t;

struct thread_pool {
    thread_handle_t *threads;
    size_t thread_count;
    thread_mutex_t lock;
    thread_condition_t work_available;
    thread_condition_t all_done;
    thread_task_t *head;
    thread_task_t *tail;
    size_t active_count;
    int stopping;
};

// Once initialized, synchronization must succeed. Continuing after a failed
// lock, wait, or join could corrupt the queue or free memory a worker still uses.
static void check_sync(int succeeded) {
    if (!succeeded) {
        abort();
    }
}

struct thread_sync {
    thread_mutex_t lock;
    thread_condition_t changed;
};

thread_sync_t* thread_sync_create(void) {
    thread_sync_t *sync = malloc(sizeof(thread_sync_t));
    if (sync == NULL) return NULL;
#ifdef _WIN32
    InitializeSRWLock(&sync->lock);
    InitializeConditionVariable(&sync->changed);
#else
    if (pthread_mutex_init(&sync->lock, NULL) != 0) {
        free(sync);
        return NULL;
    }
    pthread_condattr_t attributes;
    int initialized = pthread_condattr_init(&attributes) == 0;
#ifndef __APPLE__
    if (initialized && pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC) != 0) {
        pthread_condattr_destroy(&attributes);
        initialized = 0;
    }
#endif
    int created = initialized && pthread_cond_init(&sync->changed, &attributes) == 0;
    if (initialized) pthread_condattr_destroy(&attributes);
    if (!created) {
        pthread_mutex_destroy(&sync->lock);
        free(sync);
        return NULL;
    }
#endif
    return sync;
}

void thread_sync_destroy(thread_sync_t *sync) {
    if (sync == NULL) return;
#ifndef _WIN32
    check_sync(pthread_cond_destroy(&sync->changed) == 0);
    check_sync(pthread_mutex_destroy(&sync->lock) == 0);
#endif
    free(sync);
}

void thread_sync_lock(thread_sync_t *sync) {
#ifdef _WIN32
    AcquireSRWLockExclusive(&sync->lock);
#else
    check_sync(pthread_mutex_lock(&sync->lock) == 0);
#endif
}

void thread_sync_unlock(thread_sync_t *sync) {
#ifdef _WIN32
    ReleaseSRWLockExclusive(&sync->lock);
#else
    check_sync(pthread_mutex_unlock(&sync->lock) == 0);
#endif
}

void thread_sync_wait(thread_sync_t *sync) {
#ifdef _WIN32
    check_sync(SleepConditionVariableSRW(&sync->changed, &sync->lock, INFINITE, 0));
#else
    check_sync(pthread_cond_wait(&sync->changed, &sync->lock) == 0);
#endif
}

// Relative/monotonic waits keep scheduler deadlines stable when wall-clock
// time changes. Waking still requires the caller to recheck its protected predicate.
int thread_sync_wait_for(thread_sync_t *sync, uint32_t milliseconds) {
#ifdef _WIN32
    DWORD timeout = milliseconds == INFINITE ? INFINITE - 1 : milliseconds;
    if (SleepConditionVariableSRW(&sync->changed, &sync->lock, timeout, 0)) return 0;
    check_sync(GetLastError() == ERROR_TIMEOUT);
    return 1;
#else
    struct timespec deadline;
#ifdef __APPLE__
    deadline.tv_sec = milliseconds / 1000;
    deadline.tv_nsec = (long) (milliseconds % 1000) * 1000000;
    int result = pthread_cond_timedwait_relative_np(&sync->changed, &sync->lock, &deadline);
#else
    check_sync(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
    deadline.tv_sec += milliseconds / 1000;
    deadline.tv_nsec += (long) (milliseconds % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
    int result = pthread_cond_timedwait(&sync->changed, &sync->lock, &deadline);
#endif
    check_sync(result == 0 || result == ETIMEDOUT);
    return result == ETIMEDOUT;
#endif
}

void thread_sync_broadcast(thread_sync_t *sync) {
#ifdef _WIN32
    WakeAllConditionVariable(&sync->changed);
#else
    check_sync(pthread_cond_broadcast(&sync->changed) == 0);
#endif
}

static void pool_lock(thread_pool_t *pool) {
#ifdef _WIN32
    AcquireSRWLockExclusive(&pool->lock);
#else
    check_sync(pthread_mutex_lock(&pool->lock) == 0);
#endif
}

static void pool_unlock(thread_pool_t *pool) {
#ifdef _WIN32
    ReleaseSRWLockExclusive(&pool->lock);
#else
    check_sync(pthread_mutex_unlock(&pool->lock) == 0);
#endif
}

static void condition_wait(thread_pool_t *pool, thread_condition_t *condition) {
    // Waiting releases the lock while asleep and reacquires it before returning.
#ifdef _WIN32
    check_sync(SleepConditionVariableSRW(condition, &pool->lock, INFINITE, 0));
#else
    check_sync(pthread_cond_wait(condition, &pool->lock) == 0);
#endif
}

static void condition_signal(thread_condition_t *condition) {
#ifdef _WIN32
    WakeConditionVariable(condition);
#else
    check_sync(pthread_cond_signal(condition) == 0);
#endif
}

static void condition_broadcast(thread_condition_t *condition) {
#ifdef _WIN32
    WakeAllConditionVariable(condition);
#else
    check_sync(pthread_cond_broadcast(condition) == 0);
#endif
}

static void thread_pool_run(thread_pool_t *pool) {
    pool_lock(pool);

    for (;;) {
        // Always recheck: waking up does not guarantee that work is available.
        while (pool->head == NULL && !pool->stopping) {
            condition_wait(pool, &pool->work_available);
        }

        // During shutdown, keep taking tasks until the queue has been drained.
        if (pool->head == NULL && pool->stopping) {
            break;
        }

        thread_task_t *task = pool->head;
        pool->head = task->next;
        if (pool->head == NULL) {
            pool->tail = NULL;
        }
        pool->active_count++;
        pool_unlock(pool);

        // Call user code without holding the queue lock so workers run in parallel.
        void (*function)(void *) = task->function;
        void *argument = task->argument;
        pool_free(task);
        function(argument);

        pool_lock(pool);
        pool->active_count--;
        if (pool->head == NULL && pool->active_count == 0) {
            condition_broadcast(&pool->all_done);
        }
    }

    pool_unlock(pool);
}

// Native thread entry points have different return types and calling conventions.
#ifdef _WIN32
static unsigned __stdcall thread_pool_worker(void *argument) {
    thread_pool_run(argument);
    return 0;
}
#else
static void* thread_pool_worker(void *argument) {
    thread_pool_run(argument);
    return NULL;
}
#endif

static int worker_start(thread_pool_t *pool, size_t index) {
#ifdef BLITZ_THREAD_TESTING
    if (thread_test_fail_worker()) {
        return -1;
    }
#endif

#ifdef _WIN32
    uintptr_t handle = _beginthreadex(NULL, 0, thread_pool_worker, pool, 0, NULL);
    if (handle == 0) {
        return -1;
    }
    pool->threads[index] = (HANDLE) handle;
    return 0;
#else
    return pthread_create(&pool->threads[index], NULL, thread_pool_worker, pool);
#endif
}

thread_pool_t* thread_pool_create(size_t worker_count) {
    if (worker_count == 0 || worker_count > SIZE_MAX / sizeof(thread_handle_t)) {
        return NULL;
    }

    thread_pool_t *pool = pool_calloc(1, sizeof(thread_pool_t));
    if (pool == NULL) {
        return NULL;
    }

    pool->threads = pool_calloc(worker_count, sizeof(thread_handle_t));
    if (pool->threads == NULL) {
        pool_free(pool);
        return NULL;
    }

#ifdef _WIN32
    InitializeSRWLock(&pool->lock);
    InitializeConditionVariable(&pool->work_available);
    InitializeConditionVariable(&pool->all_done);
#else
    // Unwind only resources that were successfully initialized.
    if (pthread_mutex_init(&pool->lock, NULL) != 0) {
        goto free_pool;
    }
    if (pthread_cond_init(&pool->work_available, NULL) != 0) {
        goto destroy_lock;
    }
    if (pthread_cond_init(&pool->all_done, NULL) != 0) {
        goto destroy_work_available;
    }
#endif

    for (size_t i = 0; i < worker_count; i++) {
        if (worker_start(pool, i) != 0) {
            // thread_count tracks only live workers, including on partial failure.
            thread_pool_destroy(pool);
            return NULL;
        }
        pool->thread_count++;
    }

    return pool;

#ifndef _WIN32
destroy_work_available:
    check_sync(pthread_cond_destroy(&pool->work_available) == 0);
destroy_lock:
    check_sync(pthread_mutex_destroy(&pool->lock) == 0);
free_pool:
    pool_free(pool->threads);
    pool_free(pool);
    return NULL;
#endif
}

// Allocate before locking, then recheck shutdown under the queue lock. A
// rejected submission leaves the task argument owned by its caller.
int thread_pool_submit(thread_pool_t *pool, void (*task)(void *), void *argument) {
    if (pool == NULL || task == NULL) {
        return -1;
    }

    thread_task_t *entry = pool_malloc(sizeof(thread_task_t));
    if (entry == NULL) {
        return -1;
    }
    entry->function = task;
    entry->argument = argument;
    entry->next = NULL;

    pool_lock(pool);
    if (pool->stopping) {
        pool_unlock(pool);
        pool_free(entry);
        return -1;
    }

    if (pool->tail == NULL) {
        pool->head = entry;
    } else {
        pool->tail->next = entry;
    }
    pool->tail = entry;
    condition_signal(&pool->work_available);
    pool_unlock(pool);
    return 0;
}

int thread_pool_wait(thread_pool_t *pool) {
    if (pool == NULL) {
        return -1;
    }

    pool_lock(pool);
    // An empty queue alone is not enough: a worker may still be running a task.
    while (pool->head != NULL || pool->active_count != 0) {
        condition_wait(pool, &pool->all_done);
    }
    pool_unlock(pool);
    return 0;
}

void thread_pool_destroy(thread_pool_t *pool) {
    if (pool == NULL) {
        return;
    }

    pool_lock(pool);
    pool->stopping = 1;
    condition_broadcast(&pool->work_available);
    pool_unlock(pool);

    // Join individually so Windows pools are not limited by WaitForMultipleObjects.
    for (size_t i = 0; i < pool->thread_count; i++) {
#ifdef _WIN32
        check_sync(WaitForSingleObject(pool->threads[i], INFINITE) == WAIT_OBJECT_0);
        check_sync(CloseHandle(pool->threads[i]));
#else
        check_sync(pthread_join(pool->threads[i], NULL) == 0);
#endif
    }

#ifndef _WIN32
    check_sync(pthread_cond_destroy(&pool->all_done) == 0);
    check_sync(pthread_cond_destroy(&pool->work_available) == 0);
    check_sync(pthread_mutex_destroy(&pool->lock) == 0);
#endif
    pool_free(pool->threads);
    pool_free(pool);
}
