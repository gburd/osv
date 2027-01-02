/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Mappings and stacks of processes that fork.

#include "tst-fork-cases.hh"
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/shm.h>

// A process maps memory of its own, and grows it.
static bool child_mmap()
{
    char *ours = map(64 * PG, MAP_PRIVATE);
    memset(ours, 'p', 64 * PG);
    int status = in_child([ours] {
        char *p = map(MB, MAP_PRIVATE);
        memset(p, 'c', MB);
        p = static_cast<char *>(mremap(p, MB, 8 * MB, MREMAP_MAYMOVE));
        return p != MAP_FAILED && all(p, MB, 'c') && p[8 * MB - 1] == 0 &&
            munmap(ours, 32 * PG) == 0 && mprotect(ours + 32 * PG, 32 * PG, PROT_READ) == 0;
    });
    memset(ours, 'q', 64 * PG);     // what the child did must not change this
    return status == 0;
}

// /proc/self/maps has the mappings of the process that reads it.
static bool proc_maps()
{
    if (access("/proc/self/maps", R_OK)) {
        printf("SKIP: proc-maps: no /proc here\n");
        return true;
    }
    return in_child([] {
        char want[32], line[512];
        snprintf(want, sizeof(want), "%lx-", (unsigned long)map(3 * PG, MAP_PRIVATE));
        FILE *f = fopen("/proc/self/maps", "r");
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, want, strlen(want))) {
                return true;
            }
        }
        return false;
    }) == 0;
}

// The first touch of a MAP_SHARED page comes after the fork.
static bool shared_late()
{
    char *p = map(4 * MB, MAP_SHARED);
    pid_t pid = fork();
    if (pid == 0) {
        _exit(!until(&shared[0], 1) || !all(p, 4 * MB, 'c'));
    }
    int status = in_child([p] { memset(p, 'c', 4 * MB); return true; });
    shared[0] = 1;
    return status == 0 && reap(pid) == 0 && all(p, 4 * MB, 'c');
}

// Two children map shared memory at the same address, which is not the same
// memory.  A third finds it zero.
static bool shared_siblings()
{
    pid_t pid[2];
    for (int i = 0; i < 2; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            auto p = reinterpret_cast<volatile int *>(map(PG, MAP_SHARED));
            *p = i + 1;
            shared[i] = 1;
            _exit(!until(&shared[!i], 1) || *p != i + 1);
        }
    }
    int status = reap(pid[0]) | reap(pid[1]);
    return status == 0 && in_child([] { return *map(PG, MAP_SHARED) == 0; }) == 0;
}

// A child keeps memory that its parent unmaps, and that it changes before that if
// @write is set.
static bool parent_unmaps(size_t size, int flags, int prot, bool write = false)
{
    char *p = map(size, flags);
    if (p == MAP_FAILED) {
        // Linux has no memory for MAP_HUGETLB unless it was set aside.
        printf("mmap: %s\n", strerror(errno));
        return false;
    }
    memset(p, 'p', size);
    mprotect(p, size, prot);
    pid_t pid = fork();
    if (pid == 0) {
        _exit(!until(&shared[0], 1) || !all(p, size, 'p'));
    }
    if (write) {
        mprotect(p, size, PROT_READ | PROT_WRITE);
        memset(p, 'q', size);
    }
    munmap(p, size);
    // Use the pages that this freed, if it did, as small and as huge pages.
    const size_t n = 256 * MB;
    char *q = map(n, MAP_PRIVATE), *r[64];
    memset(q, 'x', n);
    for (auto &x : r) {
        x = map(MB, MAP_PRIVATE);
        memset(x, 'x', MB);
    }
    shared[0] = 1;
    int status = reap(pid);
    munmap(q, n);
    for (auto x : r) {
        munmap(x, MB);
    }
    return status == 0;
}
// 9 MiB have both small and huge pages.
static bool private_unmap()
{
    return parent_unmaps(9 * MB, MAP_PRIVATE, PROT_READ | PROT_WRITE);
}
static bool private_write()
{
    return parent_unmaps(9 * MB, MAP_PRIVATE, PROT_READ | PROT_WRITE, true);
}
static bool read_only_unmap() { return parent_unmaps(9 * MB, MAP_PRIVATE, PROT_READ); }
static bool read_only_write() { return parent_unmaps(9 * MB, MAP_PRIVATE, PROT_READ, true); }
static bool shared_unmap() { return parent_unmaps(9 * MB, MAP_SHARED, PROT_READ | PROT_WRITE); }
static bool shared_huge_unmap()
{
    return parent_unmaps(8 * MB, MAP_SHARED | MAP_HUGETLB, PROT_READ | PROT_WRITE);
}

// The parent writes to its memory after each fork, which copies the pages.
// The originals must be freed.
static bool cow_leak()
{
    static char pages[32 * PG];
    long before = 0;
    for (int i = 0; i < 1000; i++) {
        if (in_child([] { return true; })) {
            return false;
        }
        memset(pages, i, sizeof(pages));
        if (i == 499) {
            before = free_kib();
        }
    }
    long lost = (before - free_kib()) / 500;
    printf("lost %ld KiB a fork\n", lost);
    return lost < 32;
}

// A file that is shorter than a page is not in the page cache.
static bool shared_file(size_t size)
{
    const char *path = "/tmp/tst-fork-memory";
    char buf[4 * PG];
    memset(buf, 'f', sizeof(buf));
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (write(fd, buf, size) != (ssize_t)size) {
        return false;
    }
    char *p = static_cast<char *>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    pid_t pid = fork();
    if (pid == 0) {
        p[size - 1] = 'c';
        shared[0] = 1;
        _exit(!until(&shared[1], 1));
    }
    // The child is still there, so this is its page and not the file's data.
    bool ok = until(&shared[0], 1) && p[size - 1] == 'c';
    shared[1] = 1;
    ok = reap(pid) == 0 && ok;
    munmap(p, size);
    ok = ok && pread(fd, buf, 1, size - 1) == 1 && buf[0] == 'c';
    close(fd);
    unlink(path);
    return ok;
}
static bool shared_small_file() { return shared_file(100); }
static bool shared_big_file() { return shared_file(4 * PG); }

// A child that only inherited a changed page doesn't write it to the file when
// it exits, where there can be newer data.
static bool shared_file_newer()
{
    const char *path = "/tmp/tst-fork-memory";
    char c = 'f';
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (pwrite(fd, &c, 1, 99) != 1) {
        return false;
    }
    char *p = static_cast<char *>(mmap(nullptr, 100, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    p[99] = 'p';
    pid_t pid = fork();
    if (pid == 0) {
        _exit(!until(&shared[0], 1));
    }
    munmap(p, 100);
    bool ok = pread(fd, &c, 1, 99) == 1 && c == 'p';
    c = 'n';
    ok = pwrite(fd, &c, 1, 99) == 1 && ok;
    shared[0] = 1;
    ok = reap(pid) == 0 && pread(fd, &c, 1, 99) == 1 && c == 'n' && ok;
    close(fd);
    unlink(path);
    return ok;
}

// Two children attach a segment of their own at the same address.
static bool shm_siblings()
{
    pid_t pid[2];
    for (int i = 0; i < 2; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            int id = shmget(IPC_PRIVATE, PG, IPC_CREAT | 0600);
            auto p = static_cast<volatile int *>(shmat(id, nullptr, 0));
            *p = i + 1;
            shared[i] = 1;
            bool ok = until(&shared[!i], 1) && *p == i + 1 && shmdt((void *)p) == 0;
            shared[i] = 2;
            _exit(!ok || !until(&shared[!i], 2) || shmctl(id, IPC_RMID, nullptr));
        }
    }
    return (reap(pid[0]) | reap(pid[1])) == 0;
}

// An attachment that a child inherits, and one that it leaves when it exits.
static bool shm_inherit()
{
    int id = shmget(IPC_PRIVATE, PG, IPC_CREAT | 0600);
    auto p = static_cast<volatile int *>(shmat(id, nullptr, 0));
    int status = in_child([id, p] {
        *p = 2;
        return shmdt((void *)p) == 0 && shmat(id, nullptr, 0) != (void *)-1;
    });
    struct shmid_ds ds;
    return status == 0 && *p == 2 && shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1 &&
        shmdt((void *)p) == 0 && shmctl(id, IPC_RMID, nullptr) == 0;
}

static void *wait_for_1(void *)
{
    shared[1] = 1;
    until(&shared[0], 1);
    return nullptr;
}

static void start_on(pthread_t *t, char *stack)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, stack, MB);
    shared[0] = shared[1] = 0;
    pthread_create(t, &attr, wait_for_1, nullptr);
    until(&shared[1], 1);
}

// A thread starts on memory that a child still has copy-on-write.
static bool stack_after_fork()
{
    char *stack = map(MB, MAP_PRIVATE);
    memset(stack, 's', MB);
    pid_t pid = fork();
    if (pid == 0) {
        _exit(!until(&shared[2], 1) || !all(stack, MB, 's'));
    }
    pthread_t t;
    start_on(&t, stack);
    shared[0] = 1;
    pthread_join(t, nullptr);
    shared[2] = 1;
    return reap(pid) == 0;
}

// Memory that was a thread's stack during a fork can be freed after it.
static bool stack_leak()
{
    long before = 0;
    for (int i = 0; i < 30; i++) {
        char *stack = map(4 * MB, MAP_PRIVATE);
        memset(stack, 's', 4 * MB);
        pthread_t t;
        start_on(&t, stack + 3 * MB);
        in_child([] { return true; });
        shared[0] = 1;
        pthread_join(t, nullptr);
        in_child([] { return true; });
        memset(stack, 't', 4 * MB);
        munmap(stack, 4 * MB);
        if (i == 9) {
            before = free_kib();
        }
    }
    long lost = (before - free_kib()) / 20;
    printf("lost %ld KiB a round\n", lost);
    return lost < 512;
}

// A child has memory where one of our threads has its stack.  What it writes there
// must not reach a child of its own.
static bool stack_alias()
{
    pid_t pid = fork();
    if (pid == 0) {
        char *p = map(32 * MB, MAP_PRIVATE);
        memset(p, 'c', 32 * MB);
        shared[2] = 1;
        bool ok = until(&shared[3], 1);
        pid_t child = fork();
        if (child == 0) {
            _exit(!until(&shared[4], 1) || !all(p, 32 * MB, 'c'));
        }
        memset(p, 'd', 32 * MB);
        shared[4] = 1;
        _exit(reap(child) != 0 || !ok);
    }
    until(&shared[2], 1);
    pthread_t t[8];
    for (auto &x : t) {
        pthread_create(&x, nullptr, wait_for_1, nullptr);
    }
    usleep(50000);
    shared[3] = 1;
    int status = reap(pid);
    shared[0] = 1;
    for (auto &x : t) {
        pthread_join(x, nullptr);
    }
    return status == 0;
}

// Threads start and end while another thread forks, so that a fork finds stacks
// of which the thread isn't there yet, or not any more.
static bool threads_during_fork()
{
    static volatile int stop;
    pthread_t starters[2];
    stop = 0;
    for (auto &s : starters) {
        pthread_create(&s, nullptr, [] (void *) -> void * {
            while (!stop) {
                pthread_t t[8];
                for (auto &x : t) {
                    pthread_create(&x, nullptr, [] (void *) -> void * { return nullptr; }, nullptr);
                }
                for (auto &x : t) {
                    pthread_join(x, nullptr);
                }
            }
            return nullptr;
        }, nullptr);
    }
    bool ok = true;
    for (int i = 0; i < 400; i++) {
        ok = in_child([] { return true; }) == 0 && ok;
    }
    stop = 1;
    for (auto &s : starters) {
        pthread_join(s, nullptr);
    }
    return ok;
}

// The stacks of a child's detached threads are freed in the child.
static bool detached_threads()
{
    return in_child([] {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 8 * MB);
        for (int i = 0; i < 600; i++) {
            pthread_t t;
            if (pthread_create(&t, &attr, [] (void *) -> void * { return nullptr; }, nullptr)) {
                return false;
            }
            usleep(1000);
        }
        return true;
    }) == 0;
}

int main(int argc, char **argv)
{
    static const fork_case cases[] = {
        {"child-mmap", child_mmap},
        {"proc-maps", proc_maps},
        {"shared-late", shared_late},
        {"shared-siblings", shared_siblings},
        {"private-unmap", private_unmap},
        {"private-write", private_write},
        {"read-only-unmap", read_only_unmap},
        {"read-only-write", read_only_write},
        {"shared-unmap", shared_unmap},
        {"shared-huge-unmap", shared_huge_unmap},
        {"cow-leak", cow_leak},
        {"shared-small-file", shared_small_file},
        {"shared-big-file", shared_big_file},
        {"shared-file-newer", shared_file_newer},
        {"shm-siblings", shm_siblings},
        {"shm-inherit", shm_inherit},
        {"stack-after-fork", stack_after_fork},
        {"stack-leak", stack_leak},
        {"stack-alias", stack_alias},
        {"threads-during-fork", threads_during_fork},
        {"detached-threads", detached_threads},
    };
    return run_cases(cases, argc, argv);
}
