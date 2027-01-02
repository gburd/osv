/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Libraries, in processes that fork.

#include "tst-fork-cases.hh"
#include <dlfcn.h>
#include <stdexcept>

static const char *path = "/tests/lib-misc-tls.so", *name = "external_library";

static bool can_throw()
{
    try {
        throw std::runtime_error("test");
    } catch (const std::exception &) {
        return true;
    }
}

static bool use(void *h)
{
    auto f = h ? reinterpret_cast<void (*)(int)>(dlsym(h, name)) : nullptr;
    Dl_info info;
    if (!f || !dladdr(reinterpret_cast<void *>(f), &info)) {
        return false;
    }
    f(1);
    return true;
}

static bool load_and_use()
{
    void *h = dlopen(path, RTLD_NOW);
    return use(h) && dlclose(h) == 0;
}

// Once this has run, the other cases load the library at the same address.
static bool no_child()
{
    return load_and_use() && load_and_use();
}

// Or @otherwise if there is no /proc.
static bool is_mapped(bool otherwise)
{
    char line[512];
    bool found = false;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) {
        return otherwise;
    }
    while (fgets(line, sizeof(line), f)) {
        found = strstr(line, "lib-misc-tls") || found;
    }
    fclose(f);
    return found;
}

// A child can use a library that is loaded, and keep it.  When the child has
// ended, nothing of the library is left.
static bool loaded_before()
{
    void *h = dlopen(path, RTLD_NOW);
    pid_t pid = fork();
    if (pid == 0) {
        void *ours = dlopen(path, RTLD_NOW);
        bool ok = use(h) && dlclose(h) == 0 && use(ours);
        shared[0] = 1;
        ok = until(&shared[1], 1) && use(ours) && can_throw() && ok;
        _exit(!ok || dlclose(ours));
    }
    bool ok = until(&shared[0], 1) && use(h) && is_mapped(true) && dlclose(h) == 0;
    shared[1] = 1;
    ok = reap(pid) == 0 && ok;
    for (int i = 0; i < 1000 && is_mapped(false); i++) {
        usleep(1000);
    }
    return ok && !is_mapped(false) && load_and_use();
}

// A child doesn't have a library that its parent loads later.  It can have
// memory of its own at the addresses of it.
static bool loaded_after()
{
    void *h = dlopen(path, RTLD_NOW);
    void *f = dlsym(h, name);
    Dl_info info;
    dladdr(f, &info);
    dlclose(h);
    auto base = static_cast<char *>(info.dli_fbase);
    pid_t pid = fork();
    if (pid == 0) {
        // No more than the library had: other things can follow it.
        mmap(base, 4 * PG, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        memset(base, 'c', 4 * PG);
        shared[0] = 1;
        until(&shared[1], 1);
        _exit(dlsym(RTLD_DEFAULT, name) || dladdr(f, &info) || !can_throw() ||
              !all(base, 4 * PG, 'c'));
    }
    until(&shared[0], 1);
    h = dlopen(path, RTLD_NOW);
    if (dlsym(h, name) != f) {
        printf("the library is at another address now\n");
    }
    shared[1] = 1;
    return reap(pid) == 0 && use(h) && dlclose(h) == 0;
}

// A child can't load a library on OSv, but must get an error for it.
static bool load_in_child()
{
    return in_child([] {
        void *h = dlopen(path, RTLD_NOW);
        return h ? use(h) : dlerror() != nullptr;
    }) == 0 && load_and_use();
}

int main(int argc, char **argv)
{
    static const fork_case cases[] = {
        {"no-child", no_child},
        {"loaded-before", loaded_before},
        {"loaded-after", loaded_after},
        {"load-in-child", load_in_child},
    };
    return run_cases(cases, argc, argv);
}
