# heisentrap

![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-3.20+-064F8C?logo=cmake&logoColor=white)
![GCC](https://img.shields.io/badge/GCC-ThreadSanitizer%20pass-A42E2B?logo=gnu&logoColor=white)
![Linux](https://img.shields.io/badge/Linux-glibc-FCC624?logo=linux&logoColor=black)
![Python](https://img.shields.io/badge/Python-tests-3776AB?logo=python&logoColor=white)
![GitHub Actions](https://img.shields.io/badge/GitHub%20Actions-CI-2088FF?logo=githubactions&logoColor=white)

Finds concurrency bugs that almost never happen, then makes them happen every time.

It runs a C++ program with **one thread at a time** and chooses which thread goes next. It tries thousands of
different orders, and when one breaks the program it saves that order, shrinks it to the few context switches that
matter, and explains it line by line.

```
$ heisentrap find -- examples/lock_order
3 threads, 49 scheduling points, 39 of them with a choice
seed 9 deadlocked after 0.01 s
...
  T1
      lock_order.cpp:11      std::lock_guard first(from.mutex);             lock
  T2
      lock_order.cpp:11      std::lock_guard first(from.mutex);             lock
      lock_order.cpp:12      std::lock_guard second(to.mutex);              wait for lock
  T1
      lock_order.cpp:12      std::lock_guard second(to.mutex);              wait for lock

  Every remaining thread is stuck:
  T0 waits for another thread to finish (T1) at lock_order.cpp:21
  T1 waits for a mutex held by T2 at lock_order.cpp:12
  T2 waits for a mutex held by T1 at lock_order.cpp:12

$ heisentrap replay --times 1000 bug.trace
1000 of 1000 replays matched the recording exactly
```

## Results

Every example passed **1,000 out of 1,000** normal runs. The last columns show how many scheduling decisions the
failing run needed before and after shrinking. Measured on WSL2 (Ubuntu 24.04, g++ 13.3, 12 threads).

| Example | Bug | Normal runs failing | Found in | Decisions | After shrinking |
|---|---|---|---|---|---|
| `lost_update` | Unprotected read and write | 0 / 1000 | 0.02 s | 2 | 1 |
| `lock_order` | Deadlock | 0 / 1000 | 0.01 s | 3 | 3 |
| `missed_wakeup` | Notification sent too early | 0 / 1000 | 0.01 s | 2 | 2 |
| `stolen_item` | `if` instead of `while` around a wait | 0 / 1000 | 0.01 s | 21 | 4 |
| `last_ticket` | Check, then act, on an atomic | 0 / 1000 | 0.01 s | 4 | 3 |
| `double_free` | Broken reference count | 0 / 1000 | 0.02 s | 5 | 3 |
| `sleepy_test` | Test that sleeps and hopes | 0 / 1000 | 0.01 s | 1 | 1 |
| `torn_config` | Two fields updated separately | 0 / 1000 | 0.31 s | 1017 | 1 |
| `semaphore` | Bug in libstdc++ itself, see below | 0 / 1000 | 1.71 s | 9 | 5 |

- Each saved trace was replayed 1,000 times, and all 9,000 replays were identical.
- `correct` uses most of the standard threading library without bugs. 100,000 schedules reported nothing.

## It found a real bug in the standard library

My "correct" example kept deadlocking in one schedule out of thousands. The cause was not my code or the tool, but
`std::counting_semaphore` in libstdc++ 13:

1. Thread B calls `acquire()`, which reads the counter (1) and then spins for a while, trying to take the slot.
2. Thread A already took the slot, so every attempt fails.
3. A releases the slot. The counter goes from 0 back to 1, and A notifies, but nobody is asleep yet.
4. B gives up spinning and asks the kernel to sleep *while the counter is still 1*, the value it read in step 1.
   It is 1, so B sleeps forever although the slot is free.

A stress test **without** heisentrap, built with plain `g++ -O2`, hung in all three attempts, after 45,156, 177,546
and 396,737 rounds, each time with the slot free. It appears to be the same problem as
[GCC bug 104928](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=104928), so this is a rediscovery and not a new find.

## Build and use

Needs Linux with glibc on x86-64 (WSL works), g++, CMake and Ninja. There are no other dependencies.

```
cmake -S . -B ~/build/heisentrap -G Ninja
cmake --build ~/build/heisentrap
cd ~/build/heisentrap
./heisentrap find -- examples/torn_config
./heisentrap replay bug.trace
ctest --output-on-failure
```

For your own program, compile with `-fsanitize=thread -g`, but **link without it** and with this library instead:

```
g++ -std=c++20 -g -fsanitize=thread -c app.cpp
g++ app.o -L ~/build/heisentrap -lheisentrap -Wl,-rpath,$HOME/build/heisentrap -o app
heisentrap find -- ./app
```

Programs that were not compiled this way also work, but then switches only happen at locks, waits and other library
calls, so bugs on plain or atomic variables are missed. `heisentrap --help` lists all options.

## How it works

**Taking control.** `libheisentrap.so` is loaded first and replaces functions such as `pthread_mutex_lock`,
`pthread_cond_wait` and `nanosleep`. Locks become simple bookkeeping, since only one thread runs at a time.
`std::atomic::wait`, futures, latches and semaphores all end in a `futex` system call, so one hook covers them.

**Switching inside `balance += 100`.** `g++ -fsanitize=thread` inserts a function call before each shared memory
access. Those calls normally go to ThreadSanitizer. heisentrap provides its own versions, and every one is a chance
to switch threads.

**Choosing a schedule.** Two strategies take turns, because neither wins everywhere:

| Share of 10,000 schedules that fail | PCT | Random |
|---|---|---|
| `missed_wakeup` | **3.79%** | 0.90% |
| `last_ticket` | **7.09%** | 4.22% |
| `stolen_item` | 0.94% | **3.26%** |
| `torn_config` | 0.04% | **0.72%** |
| `semaphore` | 0.00% | **0.13%** |

[PCT](https://www.microsoft.com/en-us/research/publication/a-randomized-scheduler-with-probabilistic-guarantees-of-finding-bugs/)
gives threads random priorities and lowers the running one at a few random moments. Random switches with a
probability that differs per seed.

**Replaying.** Only decisions that differ from "keep running the same thread" are stored, as *when thread 1 reaches
its 12th step, run thread 2*. Time is virtual, address randomisation is off, and a hash of every step confirms that
a replay is identical.

**Shrinking.** [Delta debugging](https://www.st.cs.uni-saarland.de/papers/tse2002/) removes decisions while the
program still fails the same way. Steps are counted per thread, so removing one decision does not shift the others.

**Time.** Sleeps finish instantly on a virtual clock. A runnable thread can be stalled for at most 100 virtual ms
(`--max-delay`). That is enough to break a test that sleeps for 50 ms and hopes, but a 5 second timeout does not
fire without reason.

## Bugs that building it uncovered

- **errno.** Switching threads made a system call that changed `errno`, and the program then read the wrong value.
  Scheduling points now preserve it.
- **The observer effect.** Collecting stack traces takes a lock inside libgcc, which heisentrap then scheduled, so
  runs with logging differed from runs without it. The tool now steps out of control while it looks.
- **Shrinking in pairs.** "Switch away" and "switch back" often have to be removed together. Trying pairs took
  `torn_config` from 21 decisions to 1.

## Limits

- Finding nothing is not a proof. It only means that the schedules it tried were fine.
- All atomics behave as sequentially consistent, so bugs caused by weak memory ordering are not found.
- Input, network data and `std::random_device` are not recorded. A thread blocked on a pipe or socket that another
  thread must fill stops the run until it times out.
- POSIX `sem_t`, timed reader/writer locks, `pthread_cancel`, signals, `fork` and 16 byte atomics are not supported.

[rr](https://rr-project.org/) records whole processes including their input, and ThreadSanitizer detects data races
even when nothing fails. heisentrap looks for the schedule that makes a program *fail*, including bugs without any
data race, such as `last_ticket` and `missed_wakeup`.
