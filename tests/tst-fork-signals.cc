/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A signal handler runs in the process that the signal is for, and changes the
// memory of that process.

#include "tst-fork-cases.hh"
#include <signal.h>
#include <sys/time.h>

static volatile int caught;

static void handler(int)
{
    caught = 1;
}

static bool sigchld()
{
    caught = 0;
    signal(SIGCHLD, handler);
    bool ok = in_child([] { return true; }) == 0 && until(&caught, 1);
    signal(SIGCHLD, SIG_DFL);
    return ok;
}
static bool sigchld_in_child() { return in_child(sigchld) == 0; }

static bool itimer()
{
    signal(SIGALRM, handler);
    struct itimerval t = {{0, 20000}, {0, 20000}}, off = {};
    setitimer(ITIMER_REAL, &t, nullptr);
    bool ok = true;
    for (int i = 0; i < 3; i++) {
        caught = 0;
        ok = until(&caught, 1) && ok;
    }
    setitimer(ITIMER_REAL, &off, nullptr);
    return ok;
}
static bool itimer_in_child() { return in_child(itimer) == 0; }

static bool kill_self()
{
    return in_child([] {
        signal(SIGUSR1, handler);
        return kill(getpid(), SIGUSR1) == 0 && until(&caught, 1);
    }) == 0;
}

static bool kill_parent()
{
    caught = 0;
    signal(SIGUSR1, handler);
    return in_child([] { return kill(getppid(), SIGUSR1) == 0; }) == 0 && until(&caught, 1);
}
static bool kill_parent_in_child() { return in_child(kill_parent) == 0; }

static bool kill_child()
{
    signal(SIGUSR1, handler);
    pid_t pid = fork();
    if (pid == 0) {
        caught = 0;
        shared[0] = 1;
        _exit(!until(&caught, 1));
    }
    return until(&shared[0], 1) && kill(pid, SIGUSR1) == 0 && reap(pid) == 0;
}

static bool wait_for_sigchld()
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, nullptr);
    signal(SIGCHLD, handler);
    pid_t pid = fork();
    if (pid == 0) {
        usleep(200000);
        _exit(0);
    }
    int sig = 0;
    bool ok = sigwait(&set, &sig) == 0 && sig == SIGCHLD && reap(pid) == 0;
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    signal(SIGCHLD, SIG_DFL);
    return ok;
}
static bool wait_for_sigchld_in_child() { return in_child(wait_for_sigchld) == 0; }

static bool pids()
{
    int us = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        shared[0] = getpid();
        _exit(getppid() != us || getpgid(getpid()) < 0 || getsid(getpid()) < 0);
    }
    return reap(pid) == 0 && shared[0] == pid && getpid() == us;
}

// wait() doesn't return a child of a child that exited.
static bool orphan()
{
    int status = in_child([] {
        if (fork() == 0) {
            usleep(200000);
            _exit(0);
        }
        return true;
    });
    usleep(400000);
    return status == 0 && waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD;
}

int main(int argc, char **argv)
{
    static const fork_case cases[] = {
        {"sigchld", sigchld},
        {"sigchld-in-child", sigchld_in_child},
        {"itimer-in-child", itimer_in_child},
        {"kill-self", kill_self},
        {"kill-parent", kill_parent},
        {"kill-parent-in-child", kill_parent_in_child},
        {"kill-child", kill_child},
        {"sigwait", wait_for_sigchld},
        {"sigwait-in-child", wait_for_sigchld_in_child},
        {"pids", pids},
        {"orphan", orphan},
    };
    return run_cases(cases, argc, argv);
}
