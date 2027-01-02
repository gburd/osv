/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <unistd.h>
#include <errno.h>
#include <osv/kernel_config_fork.h>

#if !CONF_fork
// Without fork() support, execve() keeps its historical stub behavior.
#include <osv/stubbing.hh>
#include "../libc.hh"
int execve(const char *path, char *const argv[], char *const envp[])
{
    WARN_STUBBED();
    return libc_error(ENOEXEC);
}
#else
#include <string>
#include <vector>
#include <unordered_map>
#include <osv/app.hh>
#include <osv/stubbing.hh>
#include "../libc.hh"
#include <osv/fork.hh>
#include <osv/align.hh>
#include <osv/debug.hh>
#include <osv/elf.hh>
#include <osv/mmu.hh>
#include <osv/sched.hh>
#include <fs/fs.hh>

// execve() on OSv.
//
// OSv is a single-address-space unikernel: there is no separate process image
// to replace.  We approximate execve() by launching the requested program as a
// new OSv "application" in a fresh ELF namespace (its own set of globals, the
// closest OSv has to a fresh address space) via osv::application::run(), and
// then ending the calling thread so it does not return to the old program --
// matching the Linux contract that a successful execve() never returns.
//
// This makes the common fork()+execve() idiom work: the fork child calls
// execve(), which starts the new program and the child thread becomes that
// program's driver.  The parent is unaffected (it is a different thread) and
// can waitpid() on the child.
//
// Limitations (documented in documentation/fork.md): the old program's global
// state is not torn down the way a real address-space replacement would; the
// new program runs in its own ELF namespace but shares the kernel heap.

// A program runs in address space 0, like any other that OSv starts.
struct program_args {
    std::string path;
    std::vector<std::string> args;
    std::unordered_map<std::string, std::string> env;
    bool have_env;
};

static void run_and_exit(program_args *a)
{
    osv::shared_app_t app;
    try {
        app = osv::application::run(a->path, a->args, true, a->have_env ? &a->env : nullptr);
    } catch (const osv::launch_error &e) {
        // For example, a library that the program needs is missing.
        debugf("execve: %s\n", e.what());
    }
    delete a;
    if (!app) {
        _exit(127);
    }
    int rc = app->join();
    app.reset();   // see execve()
    _exit(rc);
}

// The first thing that runs on the thread's own stack.
static void leave_address_space(program_args *a)
{
    auto t = sched::thread::current();
    t->set_running_stack_info({});
    // If this was the last thread there, this frees the stack we come from.
    t->set_address_space(mmu::kernel_address_space());
    run_and_exit(a);
}

// Run a program in place of a fork child.  The child's first thread runs on a
// stack that only the child's address space has, so it has to change to the
// stack that it was made with, which is in the kernel's heap.  There is no way
// back to the caller after that, so first check whatever can be checked.
// Returns an errno.
static int exec_in_child(std::unique_ptr<program_args> a)
{
    auto t = sched::thread::current();
    auto stack = t->get_stack_info();
    if (stack.begin == t->get_running_stack_info().begin) {
        // Another thread of the child, which has no such stack.
        return EAGAIN;
    }
    {
        auto f = fileref_from_fname(a->path);
        if (!f) {
            return errno;
        }
        try {
            elf::file(*elf::get_program(), f, a->path);
        } catch (const osv::invalid_elf_error &e) {
            return ENOEXEC;
        }
    }
    osv::fork::forget_address_space(getpid());
    auto sp = align_down(static_cast<char*>(stack.begin) + stack.size, 16);
    asm volatile("mov %0, %%rsp \n\t"
                 "xor %%ebp, %%ebp \n\t"
                 "call *%1 \n\t"
                 : : "r"(sp), "r"(leave_address_space), "D"(a.release())
                 : "memory");
    __builtin_unreachable();
}

extern "C"
int execve(const char *path, char *const argv[], char *const envp[])
{
    if (!path || !argv) {
        return libc_error(EFAULT);
    }

    std::vector<std::string> args;
    for (char *const *a = argv; *a; a++) {
        args.push_back(*a);
    }
    if (args.empty()) {
        // Linux requires argv to have at least argv[0]; be lenient and use path.
        args.push_back(path);
    }

    std::unordered_map<std::string, std::string> env;
    if (envp) {
        for (char *const *e = envp; *e; e++) {
            std::string kv(*e);
            auto eq = kv.find('=');
            if (eq != std::string::npos) {
                env[kv.substr(0, eq)] = kv.substr(eq + 1);
            }
        }
    }

    if (mmu::current_address_space() != mmu::kernel_address_space()) {
        return libc_error(exec_in_child(std::unique_ptr<program_args>(
                new program_args{path, std::move(args), std::move(env), envp != nullptr})));
    }

    osv::shared_app_t child;
    try {
        // new_program=true => fresh ELF namespace, so the exec'd program gets
        // its own globals rather than colliding with the caller's.
        child = osv::application::run(path, args, true,
                                      envp ? &env : nullptr);
    } catch (const osv::invalid_elf_error &e) {
        // The file exists but is not a loadable ELF -> ENOEXEC, as on Linux.
        return libc_error(ENOEXEC);
    } catch (const osv::launch_error &e) {
        // Could not open/load the target at all -> ENOENT (file not found),
        // rather than reporting every launch failure inaccurately.
        return libc_error(ENOENT);
    }

    // A successful execve() does not return to the caller.  Join the child app
    // (run it to completion on this thread) and then exit with its return code,
    // so this thread never re-enters the old program.  _exit() does not
    // unwind, so drop the application first: that unloads the program and
    // frees its ELF namespace for the next exec.
    int rc = child->join();
    child.reset();
    _exit(rc);
    // not reached
    return 0;
}
#endif // CONF_fork
