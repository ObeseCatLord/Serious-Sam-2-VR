#undef NDEBUG
#include "common/server_watchdog.hpp"
#include <cassert>
#include <cstdio>
using namespace ss2vr;
int main() {
    ServerWatchdog dog;
    // Before the first loop step nothing is ever frozen.
    for (int i = 0; i < 1000; ++i) assert(!dog.frozen(0));
    // A running loop, then a level load of 30 s (6 checks) and on.
    assert(!dog.frozen(1));
    for (int i = 0; i < 6; ++i) assert(!dog.frozen(1));
    assert(!dog.frozen(2));
    // Stopped for good: after two minutes of checks, not before.
    for (unsigned i = 1; i < ServerWatchdog::FrozenChecks; ++i) assert(!dog.frozen(2));
    assert(dog.frozen(2));
    assert(ServerWatchdog::FrozenChecks * ServerWatchdog::CheckMs == 120000);
    // A step at any time starts the count again.
    assert(!dog.frozen(3) && !dog.frozen(3));
    std::puts("server watchdog checks passed");
}
