/* Capacity-one projection of construction, rollback and worker retirement. */
#include <assert.h>
#include <genmc.h>
#include <pthread.h>
#include <stdatomic.h>

static atomic_uint reserved, live, published;

static int try_reserve(void) {
    unsigned used = atomic_load_explicit(&reserved, memory_order_relaxed);
    while (used == 0) {
        if (atomic_compare_exchange_strong_explicit(&reserved, &used, 1, memory_order_acquire,
                                                    memory_order_relaxed)) {
            return 1;
        }
    }
    return 0;
}

static void release(void) {
    assert(atomic_fetch_sub_explicit(&reserved, 1, memory_order_release) == 1);
}

static void retire(void) {
#ifdef RELEASE_BEFORE_RETIREMENT
    release();
#endif
    assert(atomic_fetch_sub_explicit(&live, 1, memory_order_relaxed) == 1);
#ifndef RELEASE_BEFORE_RETIREMENT
    release();
#endif
}

static void* submitter(void* publish) {
    if (!try_reserve()) {
        return 0;
    }
    /* TASK_BUDGET_EXPECTED_ASSERTION */
    assert(atomic_fetch_add_explicit(&live, 1, memory_order_relaxed) == 0);
    if (publish) {
        atomic_store_explicit(&published, 1, memory_order_release);
    } else {
        retire(); /* A failing constructor unwinds before returning its reservation. */
    }
    return 0;
}

static void* worker(void* unused) {
    (void)unused;
    __VERIFIER_assume(atomic_load_explicit(&published, memory_order_acquire) == 1);
    retire();
    return 0;
}

int main(void) {
    pthread_t rollback, publish, consume;
    unsigned ready = 1;
    assert(pthread_create(&rollback, 0, submitter, 0) == 0);
    assert(pthread_create(&publish, 0, submitter, &ready) == 0);
    assert(pthread_create(&consume, 0, worker, 0) == 0);
    assert(pthread_join(rollback, 0) == 0);
    assert(pthread_join(publish, 0) == 0);
    assert(pthread_join(consume, 0) == 0);
    assert(atomic_load(&reserved) == 0 && atomic_load(&live) == 0);
    return 0;
}
