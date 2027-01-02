/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Copy-on-write address spaces without fork(): each case runs a kernel thread
// in a clone of this program's address space.

#include <osv/kernel_config_fork.h>
#include <stdio.h>

#if !CONF_fork
int main()
{
    printf("SKIP: tst-address-space requires CONF_fork\n");
    return 0;
}
#else

#include <bsd/porting/netport.h>
#include <bsd/porting/synch.h>
#include <osv/clock.hh>
#include <osv/condvar.h>
#include <osv/mempool.hh>
#include <osv/mmu.hh>
#include <osv/rcu.hh>
#include <osv/rwlock.h>
#include <osv/sched.hh>
#include <osv/semaphore.hh>
#include <osv/waitqueue.hh>
#include <atomic>
#include <dlfcn.h>
#include <fcntl.h>
#include <functional>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#include <vector>

static const size_t PG = 4096, MB = 1 << 20;
static int failures;
static volatile int global;

static void expect(bool ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

static char *map(size_t size, int flags, int fd = -1)
{
    return static_cast<char *>(mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                    flags | (fd < 0 ? MAP_ANONYMOUS : 0), fd, 0));
}

static bool all(const char *p, size_t size, char c)
{
    for (size_t i = 0; i < size; i += PG) {
        if (p[i] != c) {
            return false;
        }
    }
    return true;
}

// A thread that runs @f in a clone made now.
static sched::thread *start_clone(std::function<void ()> f)
{
    auto as = mmu::clone_address_space();
    auto t = sched::thread::make(f, sched::thread::attr().name("clone"));
    t->set_address_space(as);
    mmu::as_release(as);
    t->start();
    return t;
}

static void finish(sched::thread *t)
{
    t->join();
    delete t;
}

// What a clone sees and changes is passed back in here.
struct result { std::atomic<int> step{0}; bool ok[4] = {}; };

static void until(result &r, int step)
{
    while (r.step != step) {
        sched::thread::yield();
    }
}

static void test_private(result &r)
{
    const size_t size = 4 * MB;
    char *p = map(size, MAP_PRIVATE), *ro = map(size, MAP_PRIVATE), *gone = map(size, MAP_PRIVATE);
    memset(p, 'o', size);
    memset(ro, 'o', size);
    memset(gone, 'o', size);
    mprotect(ro, size, PROT_READ);
    global = 1;
    auto t = start_clone([&r, p, ro, gone] {
        memset(p, 'c', size);
        global = 2;
        r.step = 1;
        until(r, 2);
        r.ok[0] = all(p, size, 'c') && global == 2;
        r.ok[1] = all(ro, size, 'o');
        r.ok[2] = all(gone, size, 'o');
    });
    until(r, 1);
    expect(all(p, size, 'o') && global == 1, "we don't see a clone's writes to private memory");
    memset(p, 'p', size);
    global = 3;
    mprotect(ro, size, PROT_READ | PROT_WRITE);
    memset(ro, 'p', size);
    munmap(gone, size);
    for (int i = 0; i < 64; i++) {
        memset(map(MB, MAP_PRIVATE), 'x', MB);
    }
    r.step = 2;
    finish(t);
    expect(r.ok[0], "a clone doesn't see ours");
    expect(r.ok[1], "nor ours to memory that was read-only when it was made");
    expect(r.ok[2], "a clone keeps memory that we unmap");
    munmap(p, size);
    munmap(ro, size);
}

static void test_shared(result &r)
{
    const size_t size = 4 * MB;
    char *p = map(size, MAP_SHARED);
    p[0] = 'o';                       // the other pages are touched later
    auto t = start_clone([&r, p] {
        memset(p, 'c', size);
        r.step = 1;
        until(r, 2);
        r.ok[0] = all(p, size, 'c');  // we unmapped it
        char *mine = map(PG, MAP_SHARED);
        r.ok[1] = mine[0] == 0;
        munmap(p, MB);
        r.ok[2] = all(p + MB, size - MB, 'c');
    });
    until(r, 1);
    expect(all(p, size, 'c'), "a clone's writes to MAP_SHARED memory reach us");
    munmap(p, size);
    for (int i = 0; i < 64; i++) {
        memset(map(MB, MAP_PRIVATE), 'x', MB);
    }
    r.step = 2;
    finish(t);
    expect(r.ok[0], "a clone keeps MAP_SHARED memory that we unmap");
    expect(r.ok[1], "new MAP_SHARED memory is zero");
    expect(r.ok[2], "unmapping a part leaves the rest");

    p = map(4 * PG, MAP_SHARED);
    memset(p, 'm', 4 * PG);
    p = static_cast<char *>(mremap(p, 4 * PG, 8 * MB, MREMAP_MAYMOVE));
    expect(p != MAP_FAILED && all(p, 4 * PG, 'm') && p[8 * MB - 1] == 0,
           "MAP_SHARED memory can grow");
}

// A file shorter than a page is not in the page cache.
static void test_file(result &r, size_t size)
{
    const char *path = "/tmp/tst-address-space";
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    static char block[4 * PG];
    memset(block, 'f', sizeof(block));
    if (write(fd, block, size) != (ssize_t)size) {
        expect(false, "write()");
    }
    char *shared = map(size, MAP_SHARED, fd), *priv = map(size, MAP_PRIVATE, fd);
    finish(start_clone([&r, shared, priv, size] {
        r.ok[0] = priv[size - 1] == 'f';
        shared[size - 1] = 'c';
    }));
    char c = 0;
    msync(shared, size, MS_SYNC);
    expect(r.ok[0], "a clone reads a file mapping that nobody had touched");
    expect(shared[size - 1] == 'c' && pread(fd, &c, 1, size - 1) == 1 && c == 'c',
           "its write to a MAP_SHARED file reaches us and the file");
    munmap(shared, size);
    munmap(priv, size);
    close(fd);
    unlink(path);
}

static long free_kib()
{
    struct sysinfo si;
    sysinfo(&si);
    return si.freeram * si.mem_unit / 1024;
}

static void test_memory()
{
    const size_t size = 8 * MB;
    char *p = map(size, MAP_PRIVATE);
    long before = 0;
    // Free memory goes up and down by some MiB, so it takes this many.
    for (int i = 0; i < 44; i++) {
        memset(p, i, size);
        finish(start_clone([p] {
            memset(p, 'c', size);
            memset(map(size, MAP_PRIVATE), 'n', size);
            memset(map(size, MAP_SHARED), 's', size);
        }));
        if (i == 3) {
            before = free_kib();
        }
    }
    long lost = (before - free_kib()) / 40;
    printf("lost %ld KiB a clone\n", lost);
    expect(lost < 512, "a clone gives its memory back");
    munmap(p, size);
}

// A library that we load after the clone was made.  The clone has memory of
// its own there, and must not take it for the library.
// The kernel maps memory after the clone was made, in the last part of the
// address range for large malloc() blocks, where there is nothing yet.
static void test_kernel_memory(result &r)
{
    auto p = reinterpret_cast<char *>(mmu::large_malloc_area_end - 2 * MB);
    auto t = start_clone([&r, p] {
        r.step = 1;
        until(r, 2);
        r.ok[0] = all(p, 4 * PG, 'k');
    });
    until(r, 1);
    mmu::vpopulate(p, 4 * PG);
    memset(p, 'k', 4 * PG);
    r.step = 2;
    finish(t);
    expect(r.ok[0], "a clone has what the kernel maps later");
    mmu::vdepopulate(p, 4 * PG);
    mmu::vcleanup(p, 4 * PG);
}

static void test_library(result &r)
{
    const char *path = "/tests/lib-misc-tls.so", *name = "external_library";
    Dl_info info = {};
    void *h = dlopen(path, RTLD_NOW);
    void *f = h ? dlsym(h, name) : nullptr;
    if (!f || !dladdr(f, &info)) {
        expect(false, "dlopen()");
        return;
    }
    dlclose(h);
    auto base = static_cast<char *>(info.dli_fbase);
    auto t = start_clone([&r, base, f, name] {
        mmap(base, 4 * PG, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        memset(base, 'c', 4 * PG);
        r.step = 1;
        until(r, 2);
        Dl_info i = {};
        r.ok[0] = !dlsym(RTLD_DEFAULT, name) && !dladdr(f, &i);
    });
    until(r, 1);
    h = dlopen(path, RTLD_NOW);
    if (dlsym(h, name) != f) {
        printf("the library is at another address now\n");
    }
    r.step = 2;
    finish(t);
    expect(r.ok[0], "a clone doesn't have a library that we load later");
    dlclose(h);
}

// Waiting in one address space and waking from another.  The waiter's stack is
// not mapped in the other one, or has other memory there, so a waker that finds
// anything of it on that stack fails at once.

// Run @f on a thread whose stack only the current address space has.
static void on_own_stack(std::function<void ()> f)
{
    pthread_t t;
    pthread_create(&t, nullptr, [] (void *p) -> void * {
        (*static_cast<std::function<void ()> *>(p))();
        return nullptr;
    }, &f);
    pthread_join(t, nullptr);
}

static void pause_ms(int ms)
{
    auto end = osv::clock::uptime::now() + std::chrono::milliseconds(ms);
    while (osv::clock::uptime::now() < end) {
        sched::thread::yield();
    }
}

// With a second argument, run only the waits it names.
static const char *only;

static void test_wait(const char *what, std::function<void ()> wait, std::function<void ()> wake)
{
    if (only && !strstr(what, only)) {
        return;
    }
    auto t = start_clone([wait] { on_own_stack(wait); });
    pause_ms(50);
    wake();
    finish(t);
    t = start_clone([wake] { pause_ms(50); wake(); });
    wait();
    finish(t);
    printf("PASS: %s\n", what);
}

static void test_waits()
{
    struct objects {
        mutex lock, lock2;
        rwlock rw;
        semaphore sem{0};
        waitqueue queue;
        condvar cond;
        struct mtx bsd_mtx;
        int channel;
        std::atomic<int> go{0};
    };
    auto &o = *new objects;
    mtx_init(&o.bsd_mtx, "test", nullptr, 0);

    // The waker holds the lock before the waiter starts.
    using op = std::function<void ()>;
    auto contend = [&o] (const char *what, op lock, op unlock, op lock_first, op unlock_first) {
        if (only && !strstr(what, only)) {
            return;
        }
        lock_first();
        auto t = start_clone([lock, unlock] {
            on_own_stack([lock, unlock] { lock(); unlock(); });
        });
        pause_ms(50);
        unlock_first();
        finish(t);
        o.go = 0;
        t = start_clone([&o, lock_first, unlock_first] {
            lock_first();
            o.go = 1;
            pause_ms(50);
            unlock_first();
        });
        while (!o.go) {
            sched::thread::yield();
        }
        lock();
        unlock();
        finish(t);
        printf("PASS: %s\n", what);
    };
    op lock = [&o] { o.lock.lock(); }, unlock = [&o] { o.lock.unlock(); };
    contend("mutex", lock, unlock, lock, unlock);
    op rlock = [&o] { o.rw.rlock(); }, runlock = [&o] { o.rw.runlock(); };
    op wlock = [&o] { o.rw.wlock(); }, wunlock = [&o] { o.rw.wunlock(); };
    contend("rwlock-reader", rlock, runlock, wlock, wunlock);
    contend("rwlock-writer", wlock, wunlock, rlock, runlock);

    test_wait("semaphore", [&o] { o.sem.wait(); }, [&o] { o.sem.post(); });
    test_wait("condvar", [&o] { WITH_LOCK(o.lock) { o.cond.wait(o.lock); } },
              [&o] { WITH_LOCK(o.lock) { o.cond.wake_all(); } });
    test_wait("waitqueue", [&o] { WITH_LOCK(o.lock2) { o.queue.wait(o.lock2); } },
              [&o] { WITH_LOCK(o.lock2) { o.queue.wake_all(o.lock2); } });
    test_wait("msleep", [&o] {
                  mtx_lock(&o.bsd_mtx);
                  msleep(&o.channel, &o.bsd_mtx, 0, "test", 0);
                  mtx_unlock(&o.bsd_mtx);
              },
              [&o] { mtx_lock(&o.bsd_mtx); wakeup(&o.channel); mtx_unlock(&o.bsd_mtx); });
}

// Timers on the stacks of threads that sleep, while every CPU takes timer
// interrupts in another address space.
static void test_timers()
{
    auto sleeps = [] {
        for (int i = 0; i < 200; i++) {
            usleep(i % 7 * 100);
        }
    };
    std::vector<sched::thread *> clones;
    for (int i = 0; i < 4; i++) {
        clones.push_back(start_clone([sleeps] {
            on_own_stack(sleeps);
            pause_ms(50);
        }));
    }
    sleeps();
    for (auto t : clones) {
        finish(t);
    }
    printf("PASS: timers\n");
}

// rcu_defer() waits when its queue is full, and the RCU thread of the CPU, in
// address space 0, wakes it.
static void test_rcu_defer()
{
    auto n = new std::atomic<int>(0);
    const int calls = 200000;
    finish(start_clone([n] {
        on_own_stack([n] {
            for (int i = 0; i < calls; i++) {
                osv::rcu_defer([] (std::atomic<int> *n) { ++*n; }, n);
            }
            osv::rcu_synchronize();
        });
        osv::rcu_flush();
    }));
    expect(*n == calls, "rcu_defer() with a full queue");
}

// A thread that waits for memory, which the reclaimer's thread, in address
// space 0, wakes once this shrinker has given some back.
static void test_reclaimer()
{
    class test_shrinker : public memory::shrinker {
    public:
        test_shrinker() : shrinker("test") {
            for (auto &b : blocks) {
                b = malloc(MB);
            }
        }
        virtual size_t request_memory(size_t, bool) override {
            if (called) {
                return 0;
            }
            // Let the thread use up what is left, and wait.  If it starts to
            // wait only after this returns 0, OSv takes that for the end.
            pause_ms(200);
            called = true;
            for (auto &b : blocks) {
                free(b);
            }
            return sizeof(blocks) / sizeof(*blocks) * MB;
        }
        void *blocks[128];
        std::atomic<bool> called{false};
    };
    auto s = new test_shrinker;
    finish(start_clone([s] {
        on_own_stack([s] {
            void *all = nullptr;
            while (!s->called) {
                auto p = static_cast<void **>(malloc(MB));
                *p = all;
                all = p;
            }
            while (all) {
                auto p = static_cast<void **>(all);
                all = *p;
                free(p);
            }
        });
    }));
    s->deactivate_shrinker();
    printf("PASS: a thread waits for memory\n");
}

static const struct {
    const char *name;
    void (*run)(result &r);
} tests[] = {
    {"private", test_private},
    {"shared", test_shared},
    {"small-file", [] (result &r) { test_file(r, 100); }},
    {"file", [] (result &r) { test_file(r, 4 * PG); }},
    {"memory", [] (result &) { test_memory(); }},
    {"kernel-memory", test_kernel_memory},
    {"library", test_library},
    {"waits", [] (result &) { test_waits(); }},
    {"timers", [] (result &) { test_timers(); }},
    {"rcu-defer", [] (result &) { test_rcu_defer(); }},
    {"reclaimer", [] (result &) { test_reclaimer(); }},
};

// Runs all tests, or the one that the argument names.
int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    only = argc > 2 ? argv[2] : nullptr;
    for (auto &t : tests) {
        if (argc < 2 || !strcmp(argv[1], t.name)) {
            // malloc() memory is the same in every address space.
            t.run(*new result);
        }
    }
    printf("SUMMARY: %d failures\n", failures);
    return failures != 0;
}
#endif
