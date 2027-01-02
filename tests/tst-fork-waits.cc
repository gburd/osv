/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A process sleeps, waits with a timeout, or waits for another process.

#include "tst-fork-cases.hh"
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>

static bool sleeps()
{
    for (int i = 0; i < 100; i++) {
        usleep(1000);
    }
    return true;
}

static bool child_sleeps() { return in_child(sleeps) == 0; }

static bool both_sleep()
{
    pid_t pid = fork();
    sleeps();
    if (pid == 0) {
        _exit(0);
    }
    return reap(pid) == 0;
}

static bool times_out()
{
    int p[2], ep = epoll_create1(0);
    if (pipe(p)) {
        return false;
    }
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t c = PTHREAD_COND_INITIALIZER;
    for (int i = 0; i < 20; i++) {
        struct pollfd pfd = {p[0], POLLIN, 0};
        struct timeval tv = {0, 2000};
        struct epoll_event ev;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 2000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_mutex_lock(&m);
        int r = pthread_cond_timedwait(&c, &m, &ts);
        pthread_mutex_unlock(&m);
        if (r != ETIMEDOUT || poll(&pfd, 1, 2) || select(0, nullptr, nullptr, nullptr, &tv) ||
            epoll_wait(ep, &ev, 1, 2)) {
            return false;
        }
    }
    close(p[0]);
    close(p[1]);
    close(ep);
    return true;
}

static bool timeouts() { return in_child(times_out) == 0; }

// Runs f in n threads.
static bool in_threads(int n, void *(*f)(void *))
{
    pthread_t t[n];
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    for (auto &x : t) {
        if (pthread_create(&x, &attr, f, nullptr)) {
            _exit(1);
        }
    }
    void *failed = nullptr;
    for (auto &x : t) {
        void *r;
        pthread_join(x, &r);
        failed = r ? r : failed;
    }
    return !failed;
}

// Many threads of two processes wait with timeouts, and change CPUs.
static bool many_timeouts()
{
    auto f = [] (void *) -> void * {
        for (int i = 0; i < 20; i++) {
            if (!times_out()) {
                return &shared;
            }
        }
        return nullptr;
    };
    pid_t pid = fork();
    bool ok = in_threads(24, f);
    if (pid == 0) {
        _exit(!ok);
    }
    return reap(pid) == 0 && ok;
}

// Many threads start short sleeps together, so that some are due when the
// timer for the next one is set.
static pthread_barrier_t barrier;
static bool many_sleepers()
{
    const int n = 160;
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 400; i++) {
            usleep(1000);
        }
        _exit(0);
    }
    pthread_barrier_init(&barrier, nullptr, n);
    bool ok = in_threads(n, [] (void *) -> void * {
        for (int i = 0; i < 300; i++) {
            pthread_barrier_wait(&barrier);
            usleep(100);
        }
        return nullptr;
    });
    return reap(pid) == 0 && ok;
}

// Parent and child take turns, so that each waits for the other.
static bool semaphores()
{
    auto sem = reinterpret_cast<sem_t *>(map(PG, MAP_SHARED));
    sem_init(&sem[0], 1, 0);
    sem_init(&sem[1], 1, 0);
    pid_t pid = fork();
    for (int i = 0; i < 1000; i++) {
        sem_post(&sem[pid == 0]);
        sem_wait(&sem[pid != 0]);
    }
    if (pid == 0) {
        _exit(0);
    }
    return reap(pid) == 0;
}

static bool mutex_and_condition()
{
    struct pair {
        pthread_mutex_t m;
        pthread_cond_t c;
        int turn;
    };
    auto p = reinterpret_cast<pair *>(map(PG, MAP_SHARED));
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&p->m, &ma);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    pthread_cond_init(&p->c, &ca);
    pid_t pid = fork();
    int us = pid == 0;
    for (int i = 0; i < 1000; i++) {
        pthread_mutex_lock(&p->m);
        while (p->turn % 2 != us) {
            pthread_cond_wait(&p->c, &p->m);
        }
        p->turn++;
        pthread_cond_broadcast(&p->c);
        pthread_mutex_unlock(&p->m);
    }
    if (pid == 0) {
        _exit(0);
    }
    return reap(pid) == 0 && p->turn == 2000;
}

static bool sockets()
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {};
    socklen_t len = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, len) || listen(s, 1) ||
        getsockname(s, (struct sockaddr *)&a, &len)) {
        return false;
    }
    pid_t pid = fork();
    char c = 'x';
    if (pid == 0) {
        int t = socket(AF_INET, SOCK_STREAM, 0);
        bool ok = connect(t, (struct sockaddr *)&a, len) == 0;
        for (int i = 0; i < 100 && ok; i++) {
            ok = read(t, &c, 1) == 1 && write(t, &c, 1) == 1;
        }
        _exit(!ok);
    }
    int t = accept(s, nullptr, nullptr);
    bool ok = t >= 0;
    for (int i = 0; i < 100 && ok; i++) {
        ok = write(t, &c, 1) == 1 && read(t, &c, 1) == 1;
    }
    return reap(pid) == 0 && ok;
}

int main(int argc, char **argv)
{
    static const fork_case cases[] = {
        {"child-sleeps", child_sleeps},
        {"both-sleep", both_sleep},
        {"timeouts", timeouts},
        {"many-timeouts", many_timeouts},
        {"many-sleepers", many_sleepers},
        {"semaphores", semaphores},
        {"mutex-and-condition", mutex_and_condition},
        {"sockets", sockets},
    };
    return run_cases(cases, argc, argv);
}
