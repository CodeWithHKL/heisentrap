// `ready` is set without holding the mutex, so the notification can land between the
// waiter's check and its wait. Every variable is atomic or locked: there is no data race.
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

std::mutex mutex;
std::condition_variable changed;
std::atomic<bool> ready = false;

void wait_until_ready() {
    std::unique_lock lock(mutex);
    while (!ready)
        changed.wait(lock);
}

int main() {
    std::thread waiter(wait_until_ready);
    ready = true;
    changed.notify_one();
    waiter.join();
}
