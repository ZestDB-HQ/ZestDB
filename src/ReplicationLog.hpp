#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Zest {

    /// One write as a replica applies it: its WAL command and sequence number.
    struct ReplicationEvent {
        uint64_t seq;
        std::string cmd;
    };

    /// `expired <key>`: the only event that is not a WAL record. It tells the observers that a key has expired.
    static constexpr std::string_view EXPIRED = "expired ";

    /// The last `capacity` writes, or fewer past MAX_BYTES, shared by every replica sender and observer, which each keep their own cursor.
    ///
    /// Inactive (and free) until a replica or an observer needs it, and again once none has for long. While active, every WAL record is kept here too, in sequence
    /// order: the caller holds lock() from the numbering of the record to push().
    class ReplicationLog {
    public:
        explicit ReplicationLog(size_t maxEvents)
            : capacity(maxEvents) {
        }

        bool active() const {
            return this->isActive.load(std::memory_order_acquire);
        }

        /// Starts keeping the writes numbered from `nextSeq`. No write may be logged meanwhile (the caller holds every
        /// shard's write order lock).
        void activate(uint64_t nextSeq);

        /// Stops keeping the writes, until the next activate(). No write may be logged meanwhile. @return the events it held, for
        /// the caller to free without a lock.
        std::deque<ReplicationEvent> deactivate();

        std::mutex& lock() {
            return this->mtx;
        }

        /// Keeps one event, dropping the oldest beyond the capacity or MAX_BYTES; the caller holds lock().
        void push(uint64_t seq, std::string cmd);

        /// Up to `max` events from sequence `from` on, appended to `out`. Fewer once they take MAX_BATCH_BYTES.
        /// @return false if the log cannot serve `from`: older events were dropped or never kept, or `from` is past the
        ///         last numbered write. The replica then needs a full sync.
        bool since(uint64_t from, std::vector<ReplicationEvent>& out, size_t max);

        /// The sequence number of the next write.
        uint64_t nextSeq();

        /// Registers `wake`, called after each new event (it must only schedule work, not do it). @return its id.
        uint64_t subscribe(std::function<void()> wake, bool replica = true);
        void unsubscribe(uint64_t id);
        /// The replicas streaming from this log (the observers are not counted).
        size_t replicaCount();
        /// Calls every subscriber; ZestDB calls it after push(), once lock() is released.
        void notify();

    private:
        static constexpr size_t MAX_BYTES = size_t{ 256 } * 1024 * 1024;
        static constexpr size_t MAX_BATCH_BYTES = size_t{ 16 } * 1024 * 1024; // copied under the lock, for each reader

        const size_t capacity;
        size_t bytes = 0; // of the commands in `events`
        std::atomic<bool> isActive{ false };
        std::mutex mtx;
        std::deque<ReplicationEvent> events; // in sequence order; seqs may skip a number taken by a failed WAL write
        uint64_t horizon = 0;                // every successful write numbered from here on is in `events`
        uint64_t next = 0;                   // one past the last kept event, or `horizon`

        struct Subscriber {
            std::function<void()> wake;
            bool replica;
        };

        std::mutex subscribersMtx;
        std::unordered_map<uint64_t, Subscriber> subscribers;
        uint64_t nextSubscriber = 1;
    };

} // namespace Zest
