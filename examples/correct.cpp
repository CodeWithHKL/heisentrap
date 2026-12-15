// No bugs here. heisentrap must never report one, whatever schedule it tries.
// std::counting_semaphore is left out on purpose: see semaphore.cpp.
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <future>
#include <latch>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

class BoundedQueue {
public:
    void push(int item) {
        std::unique_lock lock(mutex_);
        not_full_.wait(lock, [&] { return items_.size() < 2; });
        items_.push(item);
        not_empty_.notify_one();
    }
    int pop() {
        std::unique_lock lock(mutex_);
        not_empty_.wait(lock, [&] { return !items_.empty(); });
        int item = items_.front();
        items_.pop();
        not_full_.notify_one();
        return item;
    }

private:
    std::mutex mutex_;
    std::condition_variable not_empty_, not_full_;
    std::queue<int> items_;
};

int slow_constant() {
    static int value = [] {
        std::this_thread::yield();
        return 7;
    }();
    return value;
}

void test_queue() {
    BoundedQueue queue;
    std::atomic<int> sum = 0;
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; i++) {
        threads.emplace_back([&] { for (int n = 1; n <= 4; n++) queue.push(n); });
        threads.emplace_back([&] { for (int n = 1; n <= 4; n++) sum += queue.pop(); });
    }
    for (auto& thread : threads) thread.join();
    assert(sum == 20);
}

void test_other_primitives() {
    std::shared_mutex shared;
    int value = 0;
    std::once_flag once;
    std::latch finished(3);
    auto add = [&] {
        std::call_once(once, [&] { value = 10; });
        { std::unique_lock lock(shared); value += slow_constant(); }
        { std::shared_lock lock(shared); assert(value >= 17); }
        finished.count_down();
    };
    std::jthread a(add), b(add), c(add);
    finished.wait();
    std::shared_lock lock(shared);
    assert(value == 31);
}

void test_time() {
    // A generous timeout must not fire while the other thread only has quick work left.
    std::promise<int> promise;
    auto future = promise.get_future();
    std::jthread setter([&] { promise.set_value(42); });
    assert(future.wait_for(5s) == std::future_status::ready);
    assert(future.get() == 42);

    // Spinning must not hang, and the clock must agree with sleeps.
    std::atomic<bool> flag = false;
    auto before = std::chrono::steady_clock::now();
    std::jthread sleeper([&] { std::this_thread::sleep_for(20ms); flag = true; });
    while (!flag) {}
    assert(std::chrono::steady_clock::now() - before >= 20ms);
}

void test_special_mutexes() {
    std::recursive_mutex recursive;
    std::lock_guard one(recursive);
    std::lock_guard two(recursive);
    std::timed_mutex timed;
    std::lock_guard hold(timed);
    std::jthread([&] { assert(!timed.try_lock_for(1ms)); });
}

int main() {
    test_queue();
    test_other_primitives();
    test_time();
    test_special_mutexes();
}
