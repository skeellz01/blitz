#ifndef BLITZ_THREAD_TEST_HOOKS_H
#define BLITZ_THREAD_TEST_HOOKS_H

#include <stddef.h>

// Linked only into thread_tests; production uses the real operations directly.
void* thread_test_calloc(size_t count, size_t size);
void* thread_test_malloc(size_t size);
void thread_test_free(void *pointer);
int thread_test_fail_worker(void);

#endif //BLITZ_THREAD_TEST_HOOKS_H
