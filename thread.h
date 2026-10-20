//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef BLITZ_THREAD_H
#define BLITZ_THREAD_H

#include <stddef.h>
#include <stdint.h>

// The pool's contents are private; callers only keep a pointer to it.
typedef struct thread_pool thread_pool_t;

// Lock before inspecting shared state. Wait releases the lock while asleep and
// reacquires it before returning; always recheck your condition in a loop.
typedef struct thread_sync thread_sync_t;
thread_sync_t* thread_sync_create(void);
void thread_sync_destroy(thread_sync_t *sync);
void thread_sync_lock(thread_sync_t *sync);
void thread_sync_unlock(thread_sync_t *sync);
void thread_sync_wait(thread_sync_t *sync);
// Relative monotonic timeout; returns 1 when timed out, 0 when signalled.
int thread_sync_wait_for(thread_sync_t *sync, uint32_t milliseconds);
void thread_sync_broadcast(thread_sync_t *sync);

// Create a fixed number of workers. Returns NULL if creation fails or the count is 0.
thread_pool_t* thread_pool_create(size_t worker_count);

// Queue a task: 0 means accepted, -1 means invalid input or allocation failure.
// The caller owns argument (which may be NULL) and must keep it alive until the
// task finishes. The pool never frees it, even when submission fails.
int thread_pool_submit(thread_pool_t *pool, void (*task)(void *), void *argument);

// Wait until no tasks are queued or running. Returns -1 for a NULL pool, else 0.
// Stop submitting first when using this to wait for a complete batch.
int thread_pool_wait(thread_pool_t *pool);

// Finish every accepted task, join the workers, and free the pool. NULL is allowed.
// Finish other submit/wait calls first. Callbacks must not submit new work during
// destruction, and no caller may use the pool after it has been destroyed.
void thread_pool_destroy(thread_pool_t *pool);

// Several threads may submit tasks or wait at the same time. Task callbacks must
// return normally and must not wait on or destroy the pool that is running them.
// Protect shared task data separately; the pool only protects its own queue.
// Unexpected OS lock/wait/join failures abort rather than continue with unsafe state.
//
// Example (download_chunk must have the signature void download_chunk(void *)):
// thread_pool_t *pool = thread_pool_create(4);
// if (pool != NULL) {
//     if (thread_pool_submit(pool, download_chunk, &chunk) == 0) {
//         thread_pool_wait(pool); // chunk can now be reused or released.
//     }
//     thread_pool_destroy(pool);
// }

#endif //BLITZ_THREAD_H
