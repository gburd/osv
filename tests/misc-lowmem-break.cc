/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Cases for the reclaimer that misc-lowmem.so doesn't have.  Each needs a guest of its own, with 256 MiB:
//   rescued [<ms>]  Two threads wait.  One hard pass frees 26 MiB in two pieces: enough for the small waiter, but no piece
//                   is large enough for the other one, which needs 20 MiB.  The caches are then empty, but the thread that
//                   was woken gives back 22 MiB <ms> later (500).  "PASS" if the large waiter gets its memory.
//   exhausted       One thread uses up all memory and never frees any, so the guest must abort with "Out of memory".
//   exhausted-many  The same with 8 threads and blocks of different sizes.
//   cycling         A thread waits for 20 MiB that never come.  Another one is woken by a hard pass, keeps its 6 MiB for
//                   300 ms, gives them back to the cache, and allocates again.  "ALIVE" if the guest still runs after 10 s.
//   aligned         A thread waits for 4 MiB aligned to 4 MiB.  A free range has the size, but not the alignment.  Counts the
//                   hard passes in 5 s: "SPINS" for more than 10.
// Like misc-lowmem.so, this may only use code and data that are resident while memory is short.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <link.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <osv/align.hh>
#include <osv/mempool.hh>
#include <osv/sched.hh>

using namespace std::chrono_literals;
asm(".pushsection .note.osv-mlock, \"a\"; .long 0, 0, 0; .popsection");

static constexpr size_t KB = 1 << 10, MB = 1 << 20, minimum = 4 * MB;

// Taken from misc-lowmem.cc: run from private copies of the program's pages.
static int copy_program(struct dl_phdr_info *info, size_t, void *)
{
    static constexpr uintptr_t page = 4 * KB;
    auto self = reinterpret_cast<uintptr_t>(&copy_program);
    bool found = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        auto &ph = info->dlpi_phdr[i];
        auto start = info->dlpi_addr + ph.p_vaddr;
        found |= ph.p_type == PT_LOAD && self >= start && self < start + ph.p_memsz;
    }
    if (!found) return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        auto &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        auto start = (info->dlpi_addr + ph.p_vaddr) & ~(page - 1);
        auto end = info->dlpi_addr + ph.p_vaddr + ph.p_memsz;
        if (mprotect(reinterpret_cast<void *>(start), end - start, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) exit(1);
        for (auto a = start; a < end; a += page) { auto p = reinterpret_cast<volatile char *>(a); *p = *p; }
        __builtin___clear_cache(reinterpret_cast<char *>(start), reinterpret_cast<char *>(end));
    }
    return 1;
}

struct block { block *next; };
static block *used;
static void take() { auto b = static_cast<block *>(malloc(60 * KB)); if (!b) exit(1); b->next = used; used = b; }
static void use_memory_until(size_t level) { while (memory::stats::free() >= level) take(); }
static bool waits(sched::thread *t) { return t && t->get_status() == sched::thread::status::waiting; }

// Frees `piece` in its first hard pass, once `threads` threads wait, and nothing after that.
class piece_cache : public memory::shrinker {
public:
    piece_cache() : shrinker("pieces") {}
    size_t request_memory(size_t, bool hard) override {
        if (!hard || !armed) return 0;
        if (passes++) return 0;
        for (int i = 0; i < 5000 && !(waits(a) && (!two || waits(b))); i++) sched::thread::sleep(1ms);
        auto before = memory::stats::free();
        for (auto p : piece) if (p) memory::free_phys_contiguous_aligned(p);
        return memory::stats::free() - before;
    }
    void *piece[2] = {};
    bool two = false;
    std::atomic<bool> armed{false};
    std::atomic<sched::thread *> a{nullptr}, b{nullptr};
    std::atomic<int> passes{0};
};

static int rescued(int ms)
{
    auto cache = new piece_cache;
    cache->two = true;
    // Blocks come one below the other from the large free range.  The middle one stays in use and keeps the pieces apart.
    void *p[3];
    for (auto &x : p) x = memory::alloc_phys_contiguous_aligned(13 * MB, 4 * KB);
    auto later = memory::alloc_phys_contiguous_aligned(22 * MB, 4 * KB);
    auto lo = std::min(reinterpret_cast<uintptr_t>(p[0]), reinterpret_cast<uintptr_t>(p[2]));
    auto hi = std::max(reinterpret_cast<uintptr_t>(p[0]), reinterpret_cast<uintptr_t>(p[2]));
    if (hi - lo < 26 * MB) { printf("break: the pieces touch, nothing was tested\n"); exit(1); }
    cache->piece[0] = p[0];
    cache->piece[1] = p[2];
    std::atomic<bool> start{false}, done{false};
    std::thread large([&] {
        while (!start) sched::thread::sleep(1ms);
        cache->a = sched::thread::current();
        auto p = memory::alloc_phys_contiguous_aligned(20 * MB, 4 * KB);
        done = true;
        memory::free_phys_contiguous_aligned(p);
    });
    use_memory_until(minimum + 256 * KB);
    sched::thread::sleep(200ms);
    cache->armed = true;
    start = true;
    while (!waits(cache->a)) sched::thread::sleep(1ms);
    use_memory_until(minimum);
    printf("break: %zu KB free, the next allocation waits\n", memory::stats::free() / KB);
    cache->b = sched::thread::current();
    take();
    size_t tenth = memory::stats::total() / 10;
    printf("break: small waiter woken, %zu KB free, a tenth is %zu KB, large waiter %s\n", memory::stats::free() / KB, tenth / KB, done ? "done" : "still waits");
    if (done || memory::stats::free() < tenth) { printf("break: nothing was tested\n"); exit(1); }
    // The program goes on with its work for a while, and then gives memory back.
    sched::thread::sleep(std::chrono::milliseconds(ms));
    memory::free_phys_contiguous_aligned(later);
    // It allocates again, which starts the reclaimer below a tenth.
    use_memory_until(tenth - 256 * KB);
    for (int i = 0; i < 5000 && !done; i++) sched::thread::sleep(1ms);
    printf("break: %s, %d hard passes\n", done ? "PASS" : "FAIL, the large waiter still waits", cache->passes.load());
    exit(!done);
}

static int exhausted(int threads)
{
    static const size_t sizes[] = {60 * KB, 4 * KB, 1000, 1 * MB, 8 * KB, 60 * KB, 300 * KB, 2000};
    printf("break: using up all memory\n");
    for (int i = 1; i < threads; i++) {
        new std::thread([i] { for (;;) { auto p = static_cast<volatile char *>(malloc(sizes[i])); if (p) *p = 1; } });
    }
    for (;;) take();
}

// Gives back what the cycling thread has put into `slot`, in hard passes only.
class slot_cache : public memory::shrinker {
public:
    slot_cache() : shrinker("slot") {}
    size_t request_memory(size_t, bool hard) override {
        if (!hard || !armed) return 0;
        // The first pass lasts until both threads wait, or it would find nothing and end in oom() before any cycle.
        for (int i = 0; i < 5000 && !passes && !(waits(a) && waits(b)); i++) sched::thread::sleep(1ms);
        passes++;
        auto before = memory::stats::free();
        if (auto p = slot.exchange(nullptr)) memory::free_phys_contiguous_aligned(p);
        return memory::stats::free() - before;
    }
    std::atomic<void *> slot{nullptr};
    std::atomic<bool> armed{false};
    std::atomic<sched::thread *> a{nullptr}, b{nullptr};
    std::atomic<int> passes{0};
};

static int cycling()
{
    auto cache = new slot_cache;
    std::atomic<bool> start{false}, done{false};
    std::atomic<int> rounds{0};
    // 6 MiB is more than what is free, so this thread must wait for a hard pass in every round.
    std::thread small([&] {
        auto p = memory::alloc_phys_contiguous_aligned(6 * MB, 4 * KB);
        while (!start) sched::thread::sleep(1ms);
        cache->b = sched::thread::current();
        for (;;) {
            cache->slot = p;
            p = memory::alloc_phys_contiguous_aligned(6 * MB, 4 * KB);
            rounds++;
            sched::thread::sleep(300ms);
        }
    });
    std::thread large([&] {
        while (!start) sched::thread::sleep(1ms);
        cache->a = sched::thread::current();
        memory::alloc_phys_contiguous_aligned(20 * MB, 4 * KB);
        done = true;
    });
    sched::thread::sleep(100ms);
    use_memory_until(minimum + 256 * KB);
    sched::thread::sleep(200ms);
    use_memory_until(minimum + 64 * KB);
    printf("break: %zu KB free, two threads start to wait\n", memory::stats::free() / KB);
    cache->armed = true;
    start = true;
    for (int i = 0; i < 10; i++) {
        sched::thread::sleep(1s);
        printf("break: after %d s: %d rounds, %d hard passes\n", i + 1, rounds.load(), cache->passes.load());
    }
    int n = rounds;
    printf("break: %s, %d rounds, %d hard passes, large waiter %s\n", n > 10 ? "ALIVE" : n ? "STALLED" : "nothing was tested",
           n, cache->passes.load(), done ? "done" : "still waits");
    exit(n <= 10);
}

static int aligned()
{
    static constexpr size_t want = 4 * MB, page = 4 * KB, need = want + page;
    auto cache = new piece_cache;
    // malloc_large() needs a range in which an address that is aligned to `want` has a page before it and `want` bytes behind it.
    for (int i = 0; i < 8 && !cache->piece[0]; i++) {
        auto p = memory::alloc_phys_contiguous_aligned(need + 8 * page, page);
        auto lo = reinterpret_cast<uintptr_t>(p) - page, hi = lo + need + 9 * page;
        auto fit = align_up(lo + page, uintptr_t(want));
        memory::alloc_phys_contiguous_aligned(page, page);
        if (fit + want > hi) cache->piece[0] = p;
    }
    if (!cache->piece[0]) { printf("break: nothing was tested\n"); exit(1); }
    std::atomic<bool> start{false}, done{false};
    std::thread t([&] {
        while (!start) sched::thread::sleep(1ms);
        cache->a = sched::thread::current();
        memory::alloc_phys_contiguous_aligned(want, want);
        done = true;
    });
    use_memory_until(minimum + 256 * KB);
    sched::thread::sleep(200ms);
    cache->armed = true;
    start = true;
    printf("break: %zu KB free, the next allocation waits\n", memory::stats::free() / KB);
    sched::thread::sleep(5s);
    int n = cache->passes;
    printf("break: %s, waiter %s, %zu KB free\n", n > 10 ? "SPINS" : "no spin", done ? "done" : "still waits", memory::stats::free() / KB);
    exit(0);
}

int main(int argc, char **argv)
{
    setbuf(stdout, nullptr);
    if (argc < 2 || dl_iterate_phdr(copy_program, nullptr) != 1) { printf("break: bad start\n"); return 1; }
    std::string m = argv[1];
    if (m == "rescued") return rescued(argc > 2 ? atoi(argv[2]) : 500);
    if (m == "exhausted") return exhausted(1);
    if (m == "exhausted-many") return exhausted(8);
    if (m == "cycling") return cycling();
    if (m == "aligned") return aligned();
    printf("break: bad mode\n");
    return 1;
}
