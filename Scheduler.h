#pragma once
// ============================================================================
// Scheduler.h  -  Week 2, stage 2
// One worker thread that runs tasks after a delay, in time order.
//
// The acceptor uses it to send partial fills a little after the ack, the way a
// real exchange answers over time. It runs on its OWN thread, so it never
// blocks a QuickFIX callback.
//
// Rules (same as everywhere in this project):
//   * A task must not hold a mutex while it calls Session::sendToTarget.
//   * Pending tasks are dropped when the Scheduler is destroyed.
// ============================================================================

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

class Scheduler {
    using Clock = std::chrono::steady_clock;

    struct Task {
        Clock::time_point when;
        std::function<void()> fn;
        bool operator>(const Task& o) const { return when > o.when; }
    };

    std::priority_queue<Task, std::vector<Task>, std::greater<Task>> q_;   // earliest first
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread th_;            // declared LAST: it starts in the constructor and uses the members above

    void run() {
        std::unique_lock<std::mutex> lk(m_);
        while (!stop_) {
            if (q_.empty()) { cv_.wait(lk); continue; }
            auto when = q_.top().when;
            if (Clock::now() < when) { cv_.wait_until(lk, when); continue; }
            Task t = q_.top();
            q_.pop();
            lk.unlock();                       // never run a task while holding our lock
            try { t.fn(); }
            catch (...) {}     // last resort: tasks do their own error handling
            lk.lock();
        }
    }

public:
    Scheduler() : th_([this] { run(); }) {}

    ~Scheduler() {
        { std::lock_guard<std::mutex> lk(m_); stop_ = true; }
        cv_.notify_all();
        th_.join();
    }

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    void schedule(int delayMs, std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lk(m_);
            q_.push(Task{ Clock::now() + std::chrono::milliseconds(delayMs), std::move(fn) });
        }
        cv_.notify_one();
    }
};