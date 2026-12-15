// Two transfers in opposite directions take the same locks in a different order.
#include <mutex>
#include <thread>

struct Account {
    std::mutex mutex;
    int balance = 100;
};

void transfer(Account& from, Account& to, int amount) {
    std::lock_guard first(from.mutex);
    std::lock_guard second(to.mutex);
    from.balance -= amount;
    to.balance += amount;
}

int main() {
    Account alice, bob;
    std::thread a([&] { transfer(alice, bob, 10); });
    std::thread b([&] { transfer(bob, alice, 20); });
    a.join();
    b.join();
}
