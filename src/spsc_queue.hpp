#ifndef SPSC_QUEUE_HPP
#define SPSC_QUEUE_HPP

// Bounded lock-free single-producer / single-consumer ring buffer.
//
// Exactly one thread may call try_push() and exactly one (other) thread may
// call try_pop(). No locks, no CAS: each index is written by one thread only,
// so plain atomic loads/stores with acquire/release ordering are enough.
//
// Memory ordering:
//   producer: writes slot, then tail_.store(release)  -> publishes the slot
//   consumer: tail_.load(acquire) then reads slot     -> sees the slot write
//   consumer: reads slot, then head_.store(release)   -> frees the slot
//   producer: head_.load(acquire) then overwrites slot -> read happened first
//
// False sharing: head_ (written by the consumer) and tail_ (written by the
// producer) sit on different cache lines. Each side also keeps a private
// cached copy of the other side's index and only re-reads the shared atomic
// when the cached value says the queue looks full (producer) or empty
// (consumer). In steady state this removes most cross-core cache-line
// transfers of the index that the thread does not own.
//
// Capacity must be a power of two; indices grow without bound (uint64_t never
// wraps in practice) and are masked to find the slot.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace orderbook {

// Apple M1/M2 report a 128-byte cache line (sysctl hw.cachelinesize) and pair
// adjacent lines in prefetch; x86 uses 64 bytes but adjacent-line prefetch
// makes 128 a safe choice there too. We pad to 128 everywhere.
inline constexpr std::size_t kCacheLine = 128;

template <typename T, std::size_t Capacity, std::size_t Align = kCacheLine>
class SPSCQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two");
    static_assert(std::is_nothrow_copy_assignable_v<T> || std::is_nothrow_move_assignable_v<T>,
                  "T must be nothrow assignable");
    static_assert(std::is_default_constructible_v<T>, "T must be default constructible");

public:
    static constexpr std::size_t capacity() { return Capacity; }

    // Producer only. Returns false if the queue is full (nothing written).
    bool try_push(const T& value) noexcept {
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed); // own index
        if (tail - head_cache_ == Capacity) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ == Capacity) return false;
        }
        slots_[tail & kMask] = value;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Returns false if the queue is empty (out untouched).
    bool try_pop(T& out) noexcept {
        const std::uint64_t head = head_.load(std::memory_order_relaxed); // own index
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return false;
        }
        out = std::move(slots_[head & kMask]);
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Approximate when called concurrently; exact when both threads are idle.
    // Batch pop: take every element published so far, call f(T&) on each in
    // place, then free all their slots with ONE release store. Saves one
    // shared-index write (and the cache-line transfer it causes) per element
    // when the consumer is behind. Returns the number consumed (0 if empty).
    // f must not call back into this queue.
    template <typename F>
    std::size_t consume_all(F&& f) noexcept(noexcept(f(std::declval<T&>()))) {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return 0;
        }
        const std::uint64_t end = tail_cache_;
        for (std::uint64_t i = head; i != end; ++i) f(slots_[i & kMask]);
        head_.store(end, std::memory_order_release);
        return static_cast<std::size_t>(end - head);
    }

    std::size_t size_approx() const noexcept {
        return static_cast<std::size_t>(tail_.load(std::memory_order_acquire) -
                                        head_.load(std::memory_order_acquire));
    }
    bool empty_approx() const noexcept { return size_approx() == 0; }

private:
    static constexpr std::uint64_t kMask = Capacity - 1;

    // Consumer-owned line: its index + its cached view of the producer index.
    alignas(Align) std::atomic<std::uint64_t> head_{0};
    std::uint64_t tail_cache_ = 0;
    // Producer-owned line.
    alignas(Align) std::atomic<std::uint64_t> tail_{0};
    std::uint64_t head_cache_ = 0;
    // Slot storage starts on its own line so the indices never share with it.
    alignas(Align) T slots_[Capacity]{};
};

} // namespace orderbook

#endif // SPSC_QUEUE_HPP
