// `if` where `while` is needed: another consumer can take the item first.
#include <cassert>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>

std::mutex mutex;
std::condition_variable not_empty;
std::queue<int> items;

void consume() {
    std::unique_lock lock(mutex);
    if (items.empty())
        not_empty.wait(lock);
    assert(!items.empty());
    items.pop();
}

void produce(int item) {
    std::lock_guard lock(mutex);
    items.push(item);
    not_empty.notify_one();
}

int main() {
    std::thread a(consume), b(consume);
    produce(1);
    produce(2);
    a.join();
    b.join();
}
