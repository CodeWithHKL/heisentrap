// Two deposits read the same old balance, so one of them is lost.
#include <cassert>
#include <thread>

int balance = 0;

void deposit(int amount) {
    int current = balance;
    balance = current + amount;
}

int main() {
    std::thread a(deposit, 100);
    std::thread b(deposit, 50);
    a.join();
    b.join();
    assert(balance == 150);
}
