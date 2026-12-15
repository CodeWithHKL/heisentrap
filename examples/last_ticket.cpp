// Each operation is atomic, but checking and then selling is not.
#include <atomic>
#include <cassert>
#include <thread>

std::atomic<int> tickets = 1;

void buy() {
    if (tickets > 0)
        tickets--;
}

int main() {
    std::thread a(buy), b(buy);
    a.join();
    b.join();
    assert(tickets >= 0);
}
