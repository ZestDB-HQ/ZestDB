#include "ReplicationLog.hpp"

#include <algorithm>
#include <utility>

namespace Zest {

    void ReplicationLog::activate(uint64_t nextSeq) {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (this->isActive.load()) {
            return;
        }
        this->horizon = nextSeq;
        this->next = nextSeq;
        this->isActive.store(true, std::memory_order_release);
    }

    std::deque<ReplicationEvent> ReplicationLog::deactivate() {
        std::lock_guard<std::mutex> lock(this->mtx);
        this->isActive.store(false, std::memory_order_release);
        this->bytes = 0;
        return std::exchange(this->events, {});
    }

    void ReplicationLog::push(uint64_t seq, std::string cmd) {
        this->bytes += cmd.size();
        this->events.push_back({ seq, std::move(cmd) });
        this->next = seq + 1;
        while (this->events.size() > this->capacity || (this->bytes > MAX_BYTES && this->events.size() > 1)) {
            this->bytes -= this->events.front().cmd.size();
            this->horizon = this->events.front().seq + 1;
            this->events.pop_front();
        }
    }

    bool ReplicationLog::since(uint64_t from, std::vector<ReplicationEvent>& out, size_t max) {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (!this->isActive.load() || from < this->horizon || from > this->next) {
            return false;
        }
        auto it = std::ranges::lower_bound(this->events, from, {}, &ReplicationEvent::seq);
        for (size_t size = 0; it != this->events.end() && max > 0 && size < MAX_BATCH_BYTES; ++it, --max) {
            size += it->cmd.size();
            out.push_back(*it);
        }
        return true;
    }

    uint64_t ReplicationLog::nextSeq() {
        std::lock_guard<std::mutex> lock(this->mtx);
        return this->next;
    }

    uint64_t ReplicationLog::subscribe(std::function<void()> wake, bool replica) {
        std::lock_guard<std::mutex> lock(this->subscribersMtx);
        const uint64_t id = this->nextSubscriber++;
        this->subscribers.emplace(id, Subscriber{ std::move(wake), replica });
        return id;
    }

    void ReplicationLog::unsubscribe(uint64_t id) {
        std::lock_guard<std::mutex> lock(this->subscribersMtx);
        this->subscribers.erase(id);
    }

    size_t ReplicationLog::replicaCount() {
        std::lock_guard<std::mutex> lock(this->subscribersMtx);
        return static_cast<size_t>(std::ranges::count_if(this->subscribers, [](const auto& entry) { return entry.second.replica; }));
    }

    void ReplicationLog::notify() {
        // Called outside the lock: a waker may drop the last reference to a session, whose destructor unsubscribes
        thread_local std::vector<std::function<void()>> wakers;
        {
            std::lock_guard<std::mutex> lock(this->subscribersMtx);
            for (const auto& [id, subscriber] : this->subscribers) {
                wakers.push_back(subscriber.wake);
            }
        }
        for (const auto& wake : wakers) {
            wake();
        }
        wakers.clear();
    }

} // namespace Zest
