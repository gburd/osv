/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * fork_thread(): create the thread of a fork child.  It resumes in fork()'s
 * caller, with fork() returning 0, and with the registers that the caller had.
 *
 * It also runs at the addresses of the caller's stack, where the child's address
 * space has a copy of it (see clone_address_space()).  On a stack at other
 * addresses, the saved frame pointers, and any pointer to a local variable,
 * would still point into the parent's stack.
 */

#include "arch.hh"
#include "tls-switch.hh"
#include <errno.h>
#include <string.h>
#include <cstdlib>
#include <osv/sched.hh>
#include <osv/fork.hh>

// Prepares the child thread for user code (defined in libc/pthread.cc).
extern "C" void __osv_fork_child_start();

sched::thread *fork_thread(const osv::fork_resume_ctx &ctx)
{
    auto parent = sched::thread::current();
    auto parent_pinned_cpu = parent->pinned() ? sched::cpu::current() : nullptr;
    auto stack = parent->get_running_stack_info();
    auto sp = reinterpret_cast<char*>(ctx.rsp);
    if (sp < stack.begin || sp > static_cast<char*>(stack.begin) + stack.size) {
        return nullptr;
    }

    // The child has a TLS block of OSv's own, as any thread.  But if the
    // application has set a thread pointer with arch_prctl(), as glibc does, the
    // child shares that with its parent.
    u64 parent_app_tcb = parent->get_app_tcb();

    auto t = sched::thread::make([ctx, parent_app_tcb] {
        // Only override the child's own (fresh) TLS if the parent had installed
        // an app TCB via arch_prctl; otherwise keep the child's private OSv TCB.
        if (parent_app_tcb) {
            arch::set_fsbase(parent_app_tcb);
        }
        __osv_fork_child_start();
        // Restore the caller's callee-saved registers and stack pointer and
        // resume in fork()'s caller with return value 0.  All loads are based
        // off rax, which holds the address of a local copy of the context and
        // is not one of the restored registers, and rsp is loaded last, so the
        // sequence never clobbers its own base.  The offsets match struct
        // fork_resume_ctx { rbx, rbp, r12, r13, r14, r15, rsp, rip }.
        osv::fork_resume_ctx c = ctx;
        asm volatile
          ("movq %0, %%rax        \n\t"  // rax = &c
           "movq  0(%%rax), %%rbx \n\t"
           "movq  8(%%rax), %%rbp \n\t"
           "movq 16(%%rax), %%r12 \n\t"
           "movq 24(%%rax), %%r13 \n\t"
           "movq 32(%%rax), %%r14 \n\t"
           "movq 40(%%rax), %%r15 \n\t"
           "movq 56(%%rax), %%rcx \n\t"  // rcx = the return address
           "movq 48(%%rax), %%rsp \n\t"  // the caller's rsp
           "xorq %%rax, %%rax     \n\t"  // fork() returns 0 in the child
           "jmpq *%%rcx           \n\t"  // resume in fork()'s caller
           : : "r"(&c) : "rax", "rcx", "memory");
    }, sched::thread::attr().
        // The stack has the default size, since execve() runs on it.
        // Detached: nobody join()s the fork child (the parent reaps it via the
        // pid registry / waitpid, not sched::thread::join).  A detached thread
        // is handed to the reaper on completion, which runs our set_cleanup()
        // (disposing the thread object, releasing its application_runtime
        // reference).  Without this the thread object
        // (and its app_runtime shared_ptr) would leak and OSv would hang at
        // shutdown -- see the cleanup comment in libc/process/fork.cc.
        detached(),
        false,
        true);
    t->set_app_tcb(parent->get_app_tcb());
    t->set_running_stack_info(stack);
    if (parent_pinned_cpu) {
        t->pin(parent_pinned_cpu);
    }
    return t;
}
