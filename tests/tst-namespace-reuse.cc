/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Programs started one after another, each in a new ELF namespace, must not
// run out of namespaces: a namespace is free again once its program is gone,
// when the program failed to start, when it was loaded but never run, and
// when it ran and was joined.  Each case uses more namespaces than the 2046
// that can be in use at once.

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <osv/run.hh>

static constexpr int programs = 2100;

// Launch a missing file in a new namespace, which must throw launch_error.
static bool failed_launches()
{
    std::vector<std::string> args{"/tests/no-such-program.so"};
    for (int i = 0; i < programs; i++) {
        bool thrown = false;
        try {
            osv::run(args[0], args, nullptr, true);
        } catch (const osv::launch_error &e) {
            thrown = true;
        }
        if (!thrown) {
            printf("FAIL: launch %d of a missing file did not throw\n", i);
            return false;
        }
    }
    return true;
}

// Load a program in a new namespace and destroy its application without
// starting it, so its main() and its objects' init functions never run.
static bool unstarted_programs()
{
    std::vector<std::string> args{"/tests/payload-env.so"};
    for (int i = 0; i < programs; i++) {
        auto app = std::make_shared<osv::application>(args[0], args, true);
        if (!app->lib()) {
            printf("FAIL: program %d was not loaded\n", i);
            return false;
        }
    }
    return true;
}

// Run a program in a new namespace, joined and released before the next.
static bool joined_programs()
{
    std::vector<std::string> args{"/tests/payload-env.so"};
    for (int i = 0; i < programs; i++) {
        int ret = -1;
        auto app = osv::run(args[0], args, &ret, true);
        if (!app || ret != 0) {
            printf("FAIL: program %d: %s, return code %d\n", i,
                   app ? "ran" : "did not start", ret);
            return false;
        }
    }
    return true;
}

int main()
{
    int failures = 0;
    if (failed_launches()) {
        printf("PASS: %d failed launches in new namespaces\n", programs);
    } else {
        failures++;
    }
    if (unstarted_programs()) {
        printf("PASS: %d programs loaded in new namespaces and never run\n",
               programs);
    } else {
        failures++;
    }
    if (joined_programs()) {
        printf("PASS: %d programs in new namespaces\n", programs);
    } else {
        failures++;
    }
    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
