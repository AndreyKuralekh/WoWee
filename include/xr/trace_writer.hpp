#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace wowee::xr {

// Only the producer starts, submits and stops. A blocked output device
// must never hold the queue lock or cause unbounded memory growth.
template<class Row, std::size_t Capacity = 256>
class TraceWriter {
public:
    ~TraceWriter() { stop(); }

    template<class Sink>
    void start(Sink sink) {
        stop();
        pending_.reserve(Capacity);
        closing_ = false;
        thread_ = std::thread([this, consume = std::move(sink)] {
            std::vector<Row> batch;
            batch.reserve(Capacity);
            for (;;) {
                {
                    std::unique_lock guard(mutex_);
                    ready_.wait(guard, [&] { return closing_ || !pending_.empty(); });
                    if (pending_.empty()) break;
                    batch.swap(pending_);
                }
                for (const auto& row : batch) consume(row);
                batch.clear();
            }
        });
    }

    bool push(Row row) {
        bool wake;
        {
            std::lock_guard guard(mutex_);
            if (closing_ || pending_.size() == Capacity) return false;
            wake = pending_.empty();
            pending_.push_back(std::move(row));
        }
        if (wake) ready_.notify_one();
        return true;
    }

    void stop() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard guard(mutex_);
            closing_ = true;
        }
        ready_.notify_one();
        thread_.join();
    }

private:
    std::vector<Row> pending_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::thread thread_;
    bool closing_ = true;
};

} // namespace wowee::xr
