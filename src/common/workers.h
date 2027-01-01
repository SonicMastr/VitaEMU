// Host threads that share a list of jobs which do not depend on each other: what comes out
// is the same however many there are.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace vitaemu {

class Workers {
public:
    explicit Workers(unsigned count);  // 1: only the thread that calls run()
    ~Workers();
    Workers(const Workers&) = delete;
    Workers& operator=(const Workers&) = delete;
    Workers(Workers&&) = delete;
    Workers& operator=(Workers&&) = delete;
    unsigned count() const { return static_cast<unsigned>(threads_.size()) + 1; }
    // Calls job(worker, n) for every n below jobs and returns when all are done; throws what
    // the first of them that failed threw.
    void run(std::size_t jobs, const std::function<void(unsigned worker, std::size_t n)>& job);
    // While that is not 0 they let other threads go first between two jobs: one that wakes up when all of the
    // host's processors are busy may otherwise wait for 1 or 2 ms.
    void give_way(const std::atomic<unsigned>& to) { urgent_ = &to; }

private:
    void work(unsigned worker);
    void take(unsigned worker, std::unique_lock<std::mutex>& lock);

    std::mutex mutex_;
    std::condition_variable start_, finished_;
    const std::function<void(unsigned, std::size_t)>* job_ = nullptr;
    // Each thread takes the next job without the lock; the lock is for beginning and ending.
    std::atomic<std::size_t> next_{0};
    std::size_t jobs_ = 0, busy_ = 0;
    std::exception_ptr failure_;
    std::size_t failed_ = 0;
    const std::atomic<unsigned>* urgent_ = nullptr;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

// Host threads for work of which more turns up while it is done.
class Crew {
public:
    // count 1: only the thread that has it. urgent: is one more while they work.
    Crew(unsigned count, std::atomic<unsigned>& urgent);
    ~Crew();
    Crew(const Crew&) = delete;
    Crew& operator=(const Crew&) = delete;
    Crew(Crew&&) = delete;
    Crew& operator=(Crew&&) = delete;
    unsigned count() const { return static_cast<unsigned>(threads_.size()) + 1; }
    // From here to end() the other threads call step(worker) again and again, which says whether it found
    // something to do. They do not sleep meanwhile, so it should not be long. worker: from 1 on.
    void begin(const std::function<bool(unsigned worker)>& step);
    void end(bool wait = true);          // returns when none of them is in it, or at once
    static void pause(unsigned& times);  // for a thread that found nothing, so many times in a row

private:
    void work(unsigned worker);

    std::mutex mutex_;
    std::condition_variable start_;
    const std::function<bool(unsigned)>* step_ = nullptr;
    std::atomic<bool> open_{false};
    std::atomic<unsigned> busy_{0};
    std::atomic<unsigned>& urgent_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

}  // namespace vitaemu
