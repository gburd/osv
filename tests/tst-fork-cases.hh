/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Shared by the fork tests that consist of many small cases.  The cases use
// only what Linux has too, and can be built and run there.

#ifndef TST_FORK_CASES_HH
#define TST_FORK_CASES_HH

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

static const size_t PG = 4096, MB = 1 << 20;

static char *map(size_t size, int flags)
{
    return static_cast<char *>(mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                    flags | MAP_ANONYMOUS, -1, 0));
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

// Memory that the processes of a case share, zero when it starts.
static volatile int *shared;

// Wait for *p to reach v, for at most 10 s.
static bool until(volatile int *p, int v)
{
    for (int i = 0; i < 10000; i++) {
        if (*p >= v) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

static int reap(pid_t pid)
{
    int status = 0;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

// Run f in a child.  Returns the child's status, 0 if f returned true.
template<typename F>
static int in_child(F f)
{
    pid_t pid = fork();
    if (pid == 0) {
        _exit(!f());
    }
    return reap(pid);
}

static inline long free_kib()
{
    struct sysinfo si;
    sysinfo(&si);
    return si.freeram * si.mem_unit / 1024;
}

struct fork_case {
    const char *name;
    bool (*run)();
};

// Runs all cases, or the one that the argument names.
template<size_t N>
static int run_cases(const fork_case (&cases)[N], int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    pid_t probe = fork();
    if (probe < 0 && errno == ENOSYS) {
        printf("SKIP: fork() not enabled\n");
        return 0;
    }
    if (probe == 0) {
        _exit(0);
    }
    reap(probe);
    int failures = 0;
    for (auto &c : cases) {
        if (argc < 2 || !strcmp(argv[1], c.name)) {
            shared = reinterpret_cast<volatile int *>(map(PG, MAP_SHARED));
            bool ok = c.run();
            printf("%s: %s\n", ok ? "PASS" : "FAIL", c.name);
            failures += !ok;
        }
    }
    printf("SUMMARY: %d failures\n", failures);
    return failures != 0;
}

#endif
