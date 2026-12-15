// A reference count that is decremented and then read again in a separate step.
#include <atomic>
#include <thread>

std::atomic<int> owners = 2;
int* buffer = new int[8];

void release() {
    owners--;
    if (owners == 0)
        delete[] buffer;
}

int main() {
    std::thread a(release), b(release);
    a.join();
    b.join();
}
