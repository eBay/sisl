/*********************************************************************************
 * Modifications Copyright 2017-2019 eBay Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *    https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed
 * under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
 * CONDITIONS OF ANY KIND, either express or implied. See the License for the
 * specific language governing permissions and limitations under the License.
 *
 *********************************************************************************/
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <memory>
#include <type_traits>

namespace sisl {

// Bounded lock-free MPMC queue over a single slot array. Each slot's turn counter names the lap whose writer
// (even turn) or reader (odd turn) may use it next. write() and read() never block: they fail when the queue
// is full or empty, and also while another thread's operation on the slot they need is still in flight
// (a write can fail behind an unfinished read of the previous lap, a read behind an unfinished write).
// A zero-capacity queue is always full and empty.
template < typename T >
class BoundedMPMCQueue {
    static_assert(std::is_trivially_copyable_v< T >, "BoundedMPMCQueue requires a trivially copyable T");
    // A throw after a ticket is claimed would leave its slot's turn unadvanced and stall the queue.
    static_assert(std::is_nothrow_copy_constructible_v< T > && std::is_nothrow_copy_assignable_v< T >,
                  "BoundedMPMCQueue requires nothrow copy construction and assignment");

public:
    explicit BoundedMPMCQueue(const size_t capacity) :
            m_capacity{capacity},
            m_stride{compute_stride(capacity)},
            m_slots{std::make_unique_for_overwrite< Slot[] >(capacity + 2 * kSlotPadding)} {}

    bool write(const T& value) {
        if (m_capacity == 0) { return false; }
        auto ticket = m_push_ticket.load(std::memory_order_acquire);
        while (true) {
            auto& slot = slot_for(ticket);
            const auto t = turn_for(ticket);
            if (slot.turn.load(std::memory_order_acquire) == 2 * t) {
                if (m_push_ticket.compare_exchange_strong(ticket, ticket + 1)) {
                    std::construct_at(reinterpret_cast< T* >(slot.storage), value);
                    slot.turn.store(2 * t + 1, std::memory_order_release);
                    return true;
                }
            } else {
                const auto prev = ticket;
                ticket = m_push_ticket.load(std::memory_order_acquire);
                if (ticket == prev) { return false; }
            }
        }
    }

    bool read(T& out_value) {
        if (m_capacity == 0) { return false; }
        auto ticket = m_pop_ticket.load(std::memory_order_acquire);
        while (true) {
            auto& slot = slot_for(ticket);
            const auto t = turn_for(ticket);
            if (slot.turn.load(std::memory_order_acquire) == 2 * t + 1) {
                if (m_pop_ticket.compare_exchange_strong(ticket, ticket + 1)) {
                    out_value = *slot.value();
                    slot.turn.store(2 * t + 2, std::memory_order_release);
                    return true;
                }
            } else {
                const auto prev = ticket;
                ticket = m_pop_ticket.load(std::memory_order_acquire);
                if (ticket == prev) { return false; }
            }
        }
    }

    size_t sizeGuess() const {
        // Every pop counted happens after its push (push CAS, then the slot turn's release/acquire), so loading
        // pops first keeps the difference non-negative. Operations between the loads can overshoot capacity.
        const auto pops = m_pop_ticket.load(std::memory_order_acquire);
        const auto pushes = m_push_ticket.load(std::memory_order_acquire);
        return std::min(static_cast< size_t >(pushes - pops), m_capacity);
    }

private:
    static constexpr size_t kFalseSharingRange{128};

    struct Slot {
        std::atomic< uint32_t > turn{0};
        alignas(T) std::byte storage[sizeof(T)];

        T* value() { return std::launder(reinterpret_cast< T* >(storage)); }
    };

    // Spare slots at both ends keep the used ones off cache lines shared with neighbouring allocations.
    static constexpr size_t kSlotPadding{(kFalseSharingRange - 1) / sizeof(Slot) + 1};

    // Consecutive tickets land `stride` slots apart, so with large capacities neighbouring operations don't
    // share a cache line.
    static size_t compute_stride(const size_t capacity) {
        static constexpr size_t small_primes[]{2, 3, 5, 7, 11, 13, 17, 19, 23};
        size_t best_stride{1};
        size_t best_sep{1};
        if (capacity == 0) { return best_stride; }
        for (const size_t stride : small_primes) {
            if ((stride % capacity) == 0 || (capacity % stride) == 0) { continue; }
            size_t sep = stride % capacity;
            sep = std::min(sep, capacity - sep);
            if (sep > best_sep) {
                best_stride = stride;
                best_sep = sep;
            }
        }
        return best_stride;
    }

    Slot& slot_for(const uint64_t ticket) { return m_slots[((ticket * m_stride) % m_capacity) + kSlotPadding]; }
    // Truncated to 32 bits like Slot::turn, so both wrap together.
    uint32_t turn_for(const uint64_t ticket) const { return static_cast< uint32_t >(ticket / m_capacity); }

    const size_t m_capacity;
    const size_t m_stride;
    std::unique_ptr< Slot[] > m_slots;
    alignas(kFalseSharingRange) std::atomic< uint64_t > m_push_ticket{0};
    alignas(kFalseSharingRange) std::atomic< uint64_t > m_pop_ticket{0};
};

} // namespace sisl
