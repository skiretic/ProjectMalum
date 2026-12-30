// SPDX-License-Identifier: MIT
#pragma once
/* Threads in virtual time, for host tests whose checks are about microseconds or about who comes first.
 *
 * Every thread is a real one, but only one runs at a time, and the clock moves only when the running one sleeps or
 * waits: then to the moment at which the next one is due. So the result doesn't depend on how busy the machine is,
 * and a seed gives the same order every time. A real run says nothing about a time limit if the machine can take
 * the CPU away for longer than that.
 *
 * late_ns: a thread runs again up to this much after it is due, at random, as on a busy machine.
 * Since the threads take turns, a thread sanitizer sees no races here. Those need a run with real threads. */

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class VirtualThreads {
  public:
    static constexpr uint64_t kForever = ~0ULL;

    explicit VirtualThreads(uint64_t seed = 1u, uint64_t late_ns = 0u)
        : random_(seed * 0x9e3779b97f4a7c15ULL | 1u), late_ns_(late_ns) {
        all_.push_back(std::make_unique<Thread>());
        running_ = me() = all_.back().get();
    }
    ~VirtualThreads() {
        for (auto &t : all_)
            if (t->thread.joinable()) t->thread.join();
        me() = nullptr;
    }
    VirtualThreads(const VirtualThreads &) = delete;
    VirtualThreads &operator=(const VirtualThreads &) = delete;

    uint64_t now_ns() const { return now_; }

    /* Returns the new thread's number for join(). It first runs when this one sleeps or waits. */
    size_t start(std::function<void()> body) {
        std::lock_guard held(m_);
        all_.push_back(std::make_unique<Thread>());
        Thread *t = all_.back().get();
        due(*t, now_);
        t->thread = std::thread([this, t, body = std::move(body)] {
            me() = t;
            {
                std::unique_lock turn(m_);
                t->cv.wait(turn, [&] { return running_ == t; });
            }
            body();
            std::lock_guard last(m_);
            t->ended = true;
            wake_locked(t, false);
            next_locked();
        });
        return all_.size() - 1u;
    }
    void join(size_t number) {
        Thread *t = all_[number].get();
        while (!t->ended) {
            prepare(t, kForever);
            (void)block();
        }
        t->thread.join();
    }

    void sleep_ns(uint64_t ns) {
        prepare(nullptr, now_ + ns);
        (void)block();
    }
    /* The kernel's two steps: a wake() between them counts. */
    void prepare(const void *event, uint64_t deadline_ns) {
        std::lock_guard held(m_);
        Thread &t = *me();
        t.event = event;
        t.waits = true;
        t.woken = false;
        due(t, deadline_ns);
    }
    /* False if the deadline came first. */
    bool block() {
        std::unique_lock held(m_);
        Thread &t = *me();
        next_locked();
        t.cv.wait(held, [&] { return running_ == &t; });
        t.waits = false;
        return t.woken;
    }
    void wake(const void *event, bool one) {
        std::lock_guard held(m_);
        wake_locked(event, one);
    }
    /* A place where the running thread may lose the CPU. */
    void maybe_preempt(uint64_t up_to_ns) {
        if (up_to_ns && random() % 2u) sleep_ns(random() % up_to_ns);
    }

  private:
    struct Thread {
        std::condition_variable cv;
        std::thread thread;
        const void *event = nullptr;
        uint64_t due_ns = 0u, order = 0u;
        bool waits = false, woken = false, ended = false;
    };
    static Thread *&me() {
        static thread_local Thread *t = nullptr;
        return t;
    }
    uint64_t random() {
        random_ ^= random_ << 13;
        random_ ^= random_ >> 7;
        random_ ^= random_ << 17;
        return random_;
    }
    void due(Thread &t, uint64_t at) {
        t.due_ns = at == kForever ? at : at + (late_ns_ ? random() % late_ns_ : 0u);
        t.order = ++order_;
    }
    void wake_locked(const void *event, bool one) {
        for (;;) {
            Thread *first = nullptr; /* the one that has waited longest, as in the kernel */
            for (auto &t : all_)
                if (t->waits && !t->woken && !t->ended && event && t->event == event &&
                    (!first || t->order < first->order))
                    first = t.get();
            if (!first) return;
            first->woken = true;
            due(*first, now_);
            if (one) return;
        }
    }
    void next_locked() {
        Thread *next = nullptr;
        for (auto &t : all_)
            if (!t->ended && t->due_ns != kForever &&
                (!next || t->due_ns < next->due_ns || (t->due_ns == next->due_ns && t->order < next->order)))
                next = t.get();
        if (!next) {
            std::fprintf(stderr, "FAIL: every thread waits for another one\n");
            std::fflush(stderr);
            std::_Exit(1);
        }
        if (next->due_ns > now_) now_ = next->due_ns;
        running_ = next;
        next->cv.notify_one();
    }

    std::mutex m_;
    std::vector<std::unique_ptr<Thread>> all_;
    Thread *running_ = nullptr;
    uint64_t now_ = 1000000000ULL, order_ = 0u, random_, late_ns_;
};
