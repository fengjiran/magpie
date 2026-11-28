/* Bounded RC11 projection of one reusable slot across two rounds. Assumes
 * each atomic wait has reached its value predicate. Does not model parking.
 */
#include <assert.h>
#include <genmc.h>
#include <pthread.h>
#include <stdatomic.h>

enum { RUNNING = 1, STOPPING = 2, STOP_GENERATION = 2 };
static atomic_uint admission, published, completed, entered;
static unsigned input, output;

static void* worker(void* unused) {
    (void)unused;
    unsigned seen = 0;
    for (unsigned round = 1; round <= 2; ++round) {
        unsigned next = atomic_load_explicit(&published, memory_order_acquire);
        __VERIFIER_assume(next != seen);
        assert(next == (seen ^ 1u));
        assert(input == round);
        output = input;
#ifdef BAD_COMPLETION
        atomic_store_explicit(&completed, next, memory_order_relaxed);
#else
        atomic_store_explicit(&completed, next, memory_order_release);
#endif
        seen = next;
    }
    __VERIFIER_assume(atomic_load_explicit(&published, memory_order_acquire) != seen);
    assert(atomic_load_explicit(&published, memory_order_relaxed) == STOP_GENERATION);
    return 0;
}

static void* caller(void* argument) {
    const unsigned round = *(const unsigned*)argument;
    if (round == 2) {
        /* Order attempts without providing a release/acquire payload edge. */
        __VERIFIER_assume(atomic_load_explicit(&entered, memory_order_relaxed) == 1);
    }
    unsigned idle = 0;
    __VERIFIER_assume(atomic_compare_exchange_strong_explicit(
        &admission, &idle, RUNNING, memory_order_acquire, memory_order_relaxed));
    atomic_store_explicit(&entered, round, memory_order_relaxed);
    input = round;
    const unsigned previous = atomic_load_explicit(&published, memory_order_relaxed);
#ifdef BAD_PUBLICATION
    atomic_store_explicit(&published, previous ^ 1u, memory_order_relaxed);
#else
    atomic_store_explicit(&published, previous ^ 1u, memory_order_release);
#endif
    __VERIFIER_assume(atomic_load_explicit(&completed, memory_order_acquire) != previous);
    assert(output == round);
    atomic_fetch_and_explicit(&admission, ~((unsigned)RUNNING), memory_order_release);
    return 0;
}

int main(void) {
    pthread_t w, a, b;
    const unsigned first = 1, second = 2;
    assert(pthread_create(&w, 0, worker, 0) == 0);
    assert(pthread_create(&a, 0, caller, (void*)&first) == 0);
    assert(pthread_create(&b, 0, caller, (void*)&second) == 0);
    __VERIFIER_assume(atomic_load_explicit(&entered, memory_order_relaxed) == 2);
    assert((atomic_fetch_or_explicit(&admission, STOPPING, memory_order_acq_rel) & STOPPING) == 0);
    __VERIFIER_assume(atomic_load_explicit(&admission, memory_order_acquire) == STOPPING);
    atomic_store_explicit(&published, STOP_GENERATION, memory_order_release);
    assert(pthread_join(a, 0) == 0);
    assert(pthread_join(b, 0) == 0);
    assert(pthread_join(w, 0) == 0);
    return 0;
}
