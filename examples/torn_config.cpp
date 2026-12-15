// A reload replaces two related fields one at a time. Only a reader that arrives exactly
// between those two writes sees a mismatch, and both threads do plenty of other work.
#include <atomic>
#include <cassert>
#include <thread>

std::atomic<int> host_version = 1;
std::atomic<int> port_version = 1;

int work(int rounds) {
    std::atomic<int> total = 0;
    for (int i = 0; i < rounds; i++)
        total += i;
    return total;
}

void reload() {
    work(1000);
    host_version = 2;
    port_version = 2;
    work(1000);
}

void connect_to_server() {
    work(1000);
    int port = port_version;
    int host = host_version;
    assert(host == port);
    work(1000);
}

int main() {
    std::thread a(reload), b(connect_to_server);
    a.join();
    b.join();
}
