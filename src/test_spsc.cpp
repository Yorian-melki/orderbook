// Unit tests for SPSCQueue: single-thread semantics, wrap-around, and
// two-thread stress (run under TSan in CI). Own CHECK macro: runs with NDEBUG.
#include "spsc_queue.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

using namespace orderbook;

static int g_checks = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__,       \
                         __LINE__, #cond);                                   \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#define SPSC_SLOW_BUILD 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define SPSC_SLOW_BUILD 1
#endif
#ifdef SPSC_SLOW_BUILD
static constexpr std::uint64_t kStressN = 200'000;
#else
static constexpr std::uint64_t kStressN = 20'000'000;
#endif

static_assert(alignof(SPSCQueue<int, 8>) == kCacheLine, "queue must be cache-line aligned");
static_assert(sizeof(SPSCQueue<int, 8>) >= 3 * kCacheLine, "indices and slots on separate lines");

// 1. Empty queue: pop fails and leaves the output untouched.
static void test_empty() {
    SPSCQueue<int, 8> q;
    int v = 7;
    CHECK(!q.try_pop(v));
    CHECK(v == 7);
    CHECK(q.size_approx() == 0 && q.empty_approx());
    std::puts("PASS 1  empty queue pop fails");
}

// 2. Fill to capacity exactly; the next push fails; FIFO order on pop.
static void test_full_and_fifo() {
    SPSCQueue<int, 8> q;
    for (int i = 0; i < 8; ++i) CHECK(q.try_push(i));
    CHECK(!q.try_push(99));
    CHECK(q.size_approx() == 8);
    for (int i = 0; i < 8; ++i) {
        int v = -1;
        CHECK(q.try_pop(v));
        CHECK(v == i);
    }
    int v;
    CHECK(!q.try_pop(v));
    std::puts("PASS 2  full at capacity, FIFO order");
}

// 3. Interleaved push/pop across many wrap-arounds of the ring.
static void test_wraparound() {
    SPSCQueue<std::uint64_t, 4> q;
    std::uint64_t next_in = 0, next_out = 0;
    for (int round = 0; round < 10'000; ++round) {
        int k = 1 + round % 4;  // push 1..4, pop the same number
        for (int i = 0; i < k; ++i) CHECK(q.try_push(next_in++));
        for (int i = 0; i < k; ++i) {
            std::uint64_t v;
            CHECK(q.try_pop(v));
            CHECK(v == next_out++);
        }
    }
    CHECK(q.empty_approx());
    std::puts("PASS 3  10,000 wrap-arounds keep order");
}

// 4. One producer thread, one consumer thread: every value arrives exactly
//    once and in order.
static void test_two_threads_sequence() {
    auto q = std::make_unique<SPSCQueue<std::uint64_t, 1024>>();
    std::thread prod([&] {
        for (std::uint64_t i = 0; i < kStressN; ++i)
            while (!q->try_push(i)) { /* spin */ }
    });
    std::uint64_t expected = 0, sum = 0;
    bool ordered = true;
    while (expected < kStressN) {
        std::uint64_t v;
        if (q->try_pop(v)) {
            ordered &= (v == expected);
            sum += v;
            ++expected;
        }
    }
    prod.join();
    CHECK(ordered);
    CHECK(sum == kStressN * (kStressN - 1) / 2);
    CHECK(q->empty_approx());
    std::printf("PASS 4  two threads, %llu values in order, none lost\n",
                static_cast<unsigned long long>(kStressN));
}

// 5. A 64-byte payload: a torn read (slot read before it is fully written)
//    would break the per-message checksum.
struct Msg {
    std::uint64_t seq;
    std::uint64_t words[6];
    std::uint64_t check;
};
static void test_two_threads_payload_integrity() {
    auto q = std::make_unique<SPSCQueue<Msg, 64>>();
    const std::uint64_t n = kStressN / 4;
    std::thread prod([&] {
        for (std::uint64_t i = 0; i < n; ++i) {
            Msg m{};
            m.seq = i;
            std::uint64_t c = i;
            for (int w = 0; w < 6; ++w) { m.words[w] = i * 31 + static_cast<std::uint64_t>(w); c ^= m.words[w]; }
            m.check = c;
            while (!q->try_push(m)) {}
        }
    });
    bool ok = true;
    for (std::uint64_t i = 0; i < n;) {
        Msg m;
        if (!q->try_pop(m)) continue;
        std::uint64_t c = m.seq;
        for (int w = 0; w < 6; ++w) c ^= m.words[w];
        ok &= (m.seq == i) && (c == m.check);
        ++i;
    }
    prod.join();
    CHECK(ok);
    std::printf("PASS 5  two threads, %llu 64-byte messages, no torn reads\n",
                static_cast<unsigned long long>(n));
}

// 6. Batch pop (consume_all) across threads: every value once, in order,
//    and the producer can refill slots freed by a batch.
static void test_two_threads_consume_all() {
    auto q = std::make_unique<SPSCQueue<std::uint64_t, 64>>();
    std::thread prod([&] {
        for (std::uint64_t i = 0; i < kStressN; ++i)
            while (!q->try_push(i)) { /* spin */ }
    });
    std::uint64_t expected = 0, batches = 0;
    bool ordered = true;
    while (expected < kStressN) {
        std::size_t n = q->consume_all([&](std::uint64_t& v) { ordered &= (v == expected++); });
        batches += n != 0;
    }
    prod.join();
    CHECK(ordered && expected == kStressN && q->empty_approx());
    CHECK(q->consume_all([](std::uint64_t&) {}) == 0);
    std::printf("PASS 6  consume_all: %llu values in order over %llu batches\n",
                static_cast<unsigned long long>(kStressN), static_cast<unsigned long long>(batches));
}

int main() {
    test_empty();
    test_full_and_fifo();
    test_wraparound();
    test_two_threads_sequence();
    test_two_threads_payload_integrity();
    test_two_threads_consume_all();
    std::printf("\n=== ALL 6 SPSC TESTS PASSED (%d checks) ===\n", g_checks);
    return 0;
}
