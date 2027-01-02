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
#include <sys/wait.h>
#include <pthread.h>
#include <signal.h>
#include <cstdio>
#include <cerrno>
#include <cstring>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static void *wait_2s(void *)
{
    sleep(2);
    return nullptr;
}

static void *exit_5(void *)
{
    _exit(5);
}

// Call exit() in a second thread, while the first waits for a third.  OSv keeps a
// program loaded until all of its threads have ended and been joined, if they
// aren't detached.
static int exit_in_thread()
{
    pthread_t waiter, t;
    pthread_create(&waiter, nullptr, wait_2s, nullptr);
    pthread_create(&t, nullptr, exit_5, nullptr);
    pthread_detach(t);
    pthread_join(waiter, nullptr);
    return 6;
}

// Run this program in a fork child, with an argument if @how is set, and return
// the child's status.
static int exec_self(const char *how)
{
    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = { (char*)"/tests/tst-execve.so", (char*)how, nullptr };
        execve(argv[0], argv, nullptr);
        _exit(99);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    return status;
}

// The handler runs in a new thread of this program, with its thread-local
// variables, and not in one of the program that ended.
static volatile int sigchlds;
static __thread volatile int one = 1;
static void on_sigchld(int)
{
    sigchlds = sigchlds + one;
}

int main(int argc, char **argv)
{
    if (argc > 1) {   // see exec_self()
        return strcmp(argv[1], "thread") ? 4 : exit_in_thread();
    }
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
    signal(SIGCHLD, on_sigchld);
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

    // A program can end in other ways than exit() in its first thread, which the
    // payload does.  Its status is the child's, and the parent gets SIGCHLD.
    status = exec_self("return");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 4, "a program returns from main()");
    status = exec_self("thread");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 5, "a thread of a program calls exit()");
    for (int i = 0; i < 1000 && sigchlds < 3; i++) {
        usleep(1000);
    }
    CHECK(sigchlds == 3, "the parent got one SIGCHLD for each");
    signal(SIGCHLD, SIG_DFL);

    // The same without execve().
    pid = fork();
    if (pid == 0) {
        _exit(exit_in_thread());
    }
    w = waitpid(pid, &status, 0);
    CHECK(w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 5,
          "a thread of a fork child calls exit()");

    // The handler belongs to the parent, which can be a fork child itself.  All
    // processes share the handlers, so it is removed before this child ends too.
    pid = fork();
    if (pid == 0) {
        signal(SIGCHLD, [](int) { signal(SIGCHLD, SIG_DFL); _exit(one + 7); });
        exec_self("return");
        sleep(2);
        _exit(1);
    }
    w = waitpid(pid, &status, 0);
    CHECK(w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 8,
          "a fork child's SIGCHLD handler calls exit()");
    signal(SIGCHLD, SIG_DFL);

    // execve() of a missing path must fail cleanly with ENOENT (not crash).
    char *const bad[] = { (char*)"/tests/does-not-exist.so", nullptr };
    errno = 0;
    int rc = execve(bad[0], bad, nullptr);
    CHECK(rc == -1 && errno == ENOENT,
          "execve of a missing path returns -1/ENOENT");

    printf("=== tst-execve done: %d failures ===\n", failures); fflush(stdout);
    return failures == 0 ? 0 : 1;
}
