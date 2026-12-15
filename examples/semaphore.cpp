// Correct code that can still hang: libstdc++ 13's std::counting_semaphore may sleep on a
// counter value it read before spinning, and so miss the release. See the README.
#include <atomic>
#include <semaphore>
#include <thread>

std::counting_semaphore<1> slot(1);
std::atomic<int> work_done = 0;

void use_slot() {
    slot.acquire();
    for (int i = 0; i < 20; i++)
        work_done++;
    slot.release();
}

int main() {
    std::thread a(use_slot), b(use_slot);
    a.join();
    b.join();
}
