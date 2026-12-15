// The classic flaky test: sleep and hope that the worker is done.
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

int main() {
    std::atomic<bool> done = false;
    std::thread worker([&] { done = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    bool finished_in_time = done;
    worker.join();
    assert(finished_in_time);
}
