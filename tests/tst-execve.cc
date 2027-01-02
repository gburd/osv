/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * Regression test for execve() launching a program in a fresh ELF namespace
 * (see documentation/fork.md).  Covers the two independent facts that the
 * original execve() new-namespace path broke:
 *   1. a successful execve() actually LAUNCHES the target program, and
 *   2. after the exec'd program exits, control returns/reaps cleanly and OSv
 *      is able to shut down (the fork-child app_runtime leak used to hang it).
 * Requires CONF_fork (execve is a stub otherwise).
 */
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/wait.h>
#include <cstdio>
#include <cerrno>
#include <cstring>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

// Not inlined, because a child has its own errno on OSv, at another address than
// the one that the compiler can have kept from before the fork().
__attribute__((noinline)) static bool gets_errors()
{
    int fd = open("/tmp/tst-execve", O_CREAT | O_TRUNC | O_WRONLY, 0755);
    if (write(fd, "#!/bin/sh\n", 10) != 10 || close(fd)) {
        return false;
    }
    char *const text[] = { (char*)"/tmp/tst-execve", nullptr };
    char *const none[] = { (char*)"/tests/does-not-exist.so", nullptr };
    if (execve(text[0], text, nullptr) != -1 || errno != ENOEXEC ||
        execve(none[0], none, nullptr) != -1 || errno != ENOENT) {
        return false;
    }
    // On OSv only the first thread of a child can do it.
    pthread_t t;
    void *ret = nullptr;
    pthread_create(&t, nullptr, [] (void *) -> void * {
        char *const argv[] = { (char*)"/tests/payload-exit7.so", nullptr };
        return execve(argv[0], argv, nullptr) == -1 && errno == EAGAIN ? &failures : nullptr;
    }, nullptr);
    pthread_join(t, &ret);
    return ret != nullptr;
}

int main()
{
    printf("=== tst-execve ===\n"); fflush(stdout);

    // fork()/execve() are opt-in (CONFIG_fork). When off, fork() returns
    // -1/ENOSYS; skip cleanly so the default test suite stays green.
    errno = 0;
    pid_t probe = fork();
    if (probe == -1 && errno == ENOSYS) {
        printf("SKIP: fork()/execve() not enabled (CONFIG_fork off)\n");
        printf("=== tst-execve done: 0 failures ===\n"); fflush(stdout);
        return 0;
    }
    if (probe == 0) {
        _exit(0);   // probe fork's child
    }
    if (probe > 0) {
        int st = 0; waitpid(probe, &st, 0);   // reap the probe child
    }
    // execve() a real payload from a fork child; a successful exec never
    // returns, so if it returns the exec FAILED (child exits 99).  The payload
    // (/tests/payload-exit7.so) prints a marker and exit(7)s.
    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = { (char*)"/tests/payload-exit7.so", nullptr };
        char *const envp[] = { nullptr };
        execve(argv[0], argv, envp);
        _exit(99);   // execve returned => it failed to launch the program
    }
    int status = 0;
    pid_t w = waitpid(pid, &status, 0);
    CHECK(w == pid, "waitpid() reaps the exec'd child");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7,
          "execve launched the payload and its exit code (7) was reaped");

    // A child that can't run a file gets an error, and goes on.
    pid = fork();
    if (pid == 0) {
        _exit(gets_errors() ? 0 : 1);
    }
    w = waitpid(pid, &status, 0);
    CHECK(w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "execve in a child of a file that is no program returns ENOEXEC");
    unlink("/tmp/tst-execve");

    // execve() of a missing path must fail cleanly with ENOENT (not crash).
    char *const bad[] = { (char*)"/tests/does-not-exist.so", nullptr };
    errno = 0;
    int rc = execve(bad[0], bad, nullptr);
    CHECK(rc == -1 && errno == ENOENT,
          "execve of a missing path returns -1/ENOENT");

    printf("=== tst-execve done: %d failures ===\n", failures); fflush(stdout);
    return failures == 0 ? 0 : 1;
}
