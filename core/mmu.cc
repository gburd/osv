/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/mmu.hh>
#include <osv/mempool.hh>
#include <osv/elf.hh>
#include <osv/pid.h>
#include <limits>
#include <osv/sched.hh>
#include "processor.hh"
#include <osv/debug.hh>
#include "exceptions.hh"
#include <string.h>
#include <unistd.h>
#include <iterator>
#include "libc/signal.hh"
#include <osv/align.hh>
#include <osv/ilog2.hh>
#include <osv/prio.hh>
#include <safe-ptr.hh>
#include "fs/vfs/vfs.h"
#include <osv/error.h>
#include <sys/mman.h>
#include <osv/trace.hh>
#include <stack>
#include <fs/fs.hh>
#include <osv/file.h>
#include "dump.hh"
#include <osv/rcu.hh>
#include <osv/rwlock.h>
#include <algorithm>
#include <numeric>
#include <set>
#include <vector>

#include <osv/kernel_config_memory_debug.h>
#include <osv/kernel_config_lazy_stack.h>
#include <osv/kernel_config_lazy_stack_invariant.h>
#include <osv/kernel_config_memory_jvm_balloon.h>
#include <osv/pagecache.hh>

// FIXME: Without this pragma, we get a lot of warnings that I don't know
// how to explain or fix. For now, let's just ignore them :-(
#pragma GCC diagnostic ignored "-Wstringop-overflow"

extern void* elf_start;
extern size_t elf_size;

extern const char text_start[], text_end[];

namespace mmu {

#if CONF_lazy_stack
// We need to ensure that lazy stack is populated deeply enough (2 pages)
// for all the cases when the vma_list_mutex is taken for write to prevent
// page faults triggered on stack. The page-fault handling logic would
// attempt to take same vma_list_mutex fo read and end up with a deadlock.
#define PREVENT_STACK_PAGE_FAULT \
    arch::ensure_next_two_stack_pages();
#else
#define PREVENT_STACK_PAGE_FAULT
#endif

struct vma_range_compare {
    bool operator()(const vma_range& a, const vma_range& b) const {
        return a.start() < b.start();
    }
};

typedef std::set<vma_range, vma_range_compare> vma_range_set_type;

//Set of all vma ranges - both linear and non-linear ones
__attribute__((init_priority((int)init_prio::vma_range_set)))
vma_range_set_type vma_range_set;
rwlock_t vma_range_set_mutex;

struct linear_vma_compare {
    bool operator()(const linear_vma* a, const linear_vma* b) const {
        return a->_virt_addr < b->_virt_addr;
    }
};

__attribute__((init_priority((int)init_prio::linear_vma_set)))
std::set<linear_vma*, linear_vma_compare> linear_vma_set;
rwlock_t linear_vma_set_mutex;

namespace bi = boost::intrusive;

class vma_compare {
public:
    bool operator ()(const vma& a, const vma& b) const {
        return a.addr() < b.addr();
    }
};

constexpr uintptr_t lower_vma_limit = 0x0;
constexpr uintptr_t upper_vma_limit = 0x400000000000;

typedef boost::intrusive::set<vma,
                              bi::compare<vma_compare>,
                              bi::member_hook<vma,
                                              bi::set_member_hook<>,
                                              &vma::_vma_list_hook>,
                              bi::optimize_size<true>
                              > vma_list_base;

struct vma_list_type : vma_list_base {
    // @ranges is the set of ranges that goes with this list.
    vma_list_type(vma_range_set_type *ranges = &vma_range_set,
                  rwlock_t *ranges_mutex = &vma_range_set_mutex) {
        // insert markers for the edges of allocatable area
        // simplifies searches
        auto lower_edge = new anon_vma(addr_range(lower_vma_limit, lower_vma_limit), 0, 0);
        insert(*lower_edge);
        auto upper_edge = new anon_vma(addr_range(upper_vma_limit, upper_vma_limit), 0, 0);
        insert(*upper_edge);

        WITH_LOCK(ranges_mutex->for_write()) {
            ranges->insert(vma_range(lower_edge));
            ranges->insert(vma_range(upper_edge));
        }
    }
};

__attribute__((init_priority((int)init_prio::vma_list)))
vma_list_type vma_list;

// protects vma list and page table modifications.
// anything that may add, remove, split vma, zaps pte or changes pte permission
// should hold the lock for write
rwlock_t vma_list_mutex;

#if CONF_fork
// The address spaces of fork children.
//
// An address_space has a page table and a list of mappings.  Address space 0
// is the one OSv boots with: it has the page table of arch/x64/mmu.cc and the
// global vma_list, and the kernel and the first application run in it.
//
// The top-level page table has 512 slots of 512 GiB each:
//   slot 0         OSv's code and data (mapped at 1 GiB)
//   slots 1-127    the application: ELF objects from slot 32, mmap() from 64
//   slots 128-511  the kernel's linear map, its heap and devices
// Only slots 1-127 can differ between address spaces.  The others hold the
// same entries in all of them.
constexpr unsigned pml4_app_first = 1;
constexpr unsigned pml4_app_last = 127;

struct address_space {
    vma_list_type *vmas;
    rwlock_t *vmas_mutex;
    vma_range_set_type *ranges;
    rwlock_t *ranges_mutex;
    // The entry that points to the top-level table.
    pt_element<4> *top;
    // See as_hold().
    std::atomic<unsigned> users{1};
    process_ids ids{OSV_PID, OSV_PID};
    mutex kept_lock;
    std::unordered_map<void *, std::shared_ptr<void>> kept;
    // See elf::object::visible_here().
    u64 elf_loads = std::numeric_limits<u64>::max();
    // The CPUs that may hold TLB entries of this address space.
    std::atomic<u64> cpu_mask[sched::max_cpus / 64] = {};

    // What a child owns, and the members above point to.
    std::unique_ptr<vma_range_set_type> owned_ranges;
    std::unique_ptr<rwlock_t> owned_ranges_mutex;
    std::unique_ptr<vma_list_type> owned_vmas;
    std::unique_ptr<rwlock_t> owned_mutex;
    pt_element<4> owned_top;

    address_space(vma_list_type *vmas, rwlock_t *vmas_mutex,
                  vma_range_set_type *ranges, rwlock_t *ranges_mutex,
                  pt_element<4> *top)
        : vmas(vmas), vmas_mutex(vmas_mutex), ranges(ranges)
        , ranges_mutex(ranges_mutex), top(top) {}

    // A child with the top-level table @pml4 and no mappings yet.
    explicit address_space(phys pml4)
        : owned_ranges(new vma_range_set_type())
        , owned_ranges_mutex(new rwlock_t())
        , owned_vmas(new vma_list_type(owned_ranges.get(), owned_ranges_mutex.get()))
        , owned_mutex(new rwlock_t())
        , owned_top(make_intermediate_pte(hw_ptep<4>::force(&owned_top), pml4))
    {
        vmas = owned_vmas.get();
        vmas_mutex = owned_mutex.get();
        ranges = owned_ranges.get();
        ranges_mutex = owned_ranges_mutex.get();
        top = &owned_top;
    }
};

// The entry of address space 0 (see arch/x64/mmu.cc).
pt_element<4> *kernel_pml4();

__attribute__((init_priority((int)init_prio::vma_list)))
static address_space kernel_as{&vma_list, &vma_list_mutex, &vma_range_set,
                               &vma_range_set_mutex, kernel_pml4()};

address_space *kernel_address_space()
{
    return &kernel_as;
}

address_space *current_address_space()
{
    // Early in the boot there is no current thread.
    auto t = sched::thread::current();
    return t ? t->address_space() : &kernel_as;
}

phys pt_root_phys(address_space *as)
{
    return as->top->next_pt_addr();
}

pt_element<4> *current_pt_root()
{
    // Address space 0's constructor may not have run yet.
    auto as = current_address_space();
    return as == &kernel_as ? kernel_pml4() : as->top;
}

process_ids &address_space_ids(address_space *as)
{
    return as->ids;
}

void as_keep(std::shared_ptr<void> p)
{
    auto as = current_address_space();
    SCOPE_LOCK(as->kept_lock);
    as->kept.emplace(p.get(), p);
}

void as_drop(void *p)
{
    auto as = current_address_space();
    std::shared_ptr<void> dropped;
    SCOPE_LOCK(as->kept_lock);
    auto it = as->kept.find(p);
    if (it != as->kept.end()) {
        dropped = std::move(it->second);
        as->kept.erase(it);
    }
}

u64 visible_elf_loads()
{
    return current_address_space()->elf_loads;
}

std::atomic<u64> *as_cpu_mask(address_space *as)
{
    return as->cpu_mask;
}

// How many address spaces map a page frame of private memory, by page frame
// number, or 0 if no clone has shared it yet.  Whoever drops the last mapping
// owns the frame, and can write it in place or free it.  Frames of the page
// cache (pte_pagecache) and of shared memory (pte_shared) are not counted.
// There is no table until the first clone_address_space().
static std::atomic<std::atomic<uint32_t> *> cow_mappers{nullptr};
static size_t cow_mappers_size;
static uintptr_t phys_mem_end;

static std::atomic<uint32_t> *cow_count(phys pa)
{
    auto t = cow_mappers.load(std::memory_order_acquire);
    size_t pfn = pa >> page_size_shift;
    return t && pfn < cow_mappers_size ? &t[pfn] : nullptr;
}

// Count one more mapping of the frame at @pa.  The caller holds the vma lock for
// write.
static void cow_get(phys pa)
{
    auto c = cow_count(pa);
    if (!c->load(std::memory_order_relaxed)) {
        // Only the caller's address space maps it.
        c->store(2, std::memory_order_relaxed);
    } else {
        auto n = c->fetch_add(1, std::memory_order_relaxed);
        assert(n != std::numeric_limits<uint32_t>::max());
    }
}

// True if only the current address space maps the frame of the copy-on-write
// page @pte.  That can't change while the caller holds the vma lock for write.
static bool cow_sole_owner(pt_element<0> pte)
{
    auto n = cow_count(pte.addr())->load(std::memory_order_acquire);
    assert(n);
    return n == 1;
}

// Drop the mapping @pte of a frame.  Returns true if another address space
// still maps it, and false if it is now the caller's.
static bool cow_put(pt_element<0> pte)
{
    auto c = cow_count(pte.addr());
    if (!c || !c->load(std::memory_order_acquire)) {
        assert(!pte_is_cow(pte));
        return false;
    }
    auto n = c->fetch_sub(1, std::memory_order_acq_rel);
    assert(n);
    return n > 1;
}

static bool pte_is_private(pt_element<0> pte)
{
    return !pte.sw_bit(pte_pagecache) && !pte.sw_bit(pte_shared);
}

// The mappings of the current thread's address space.
static inline vma_list_type &cur_vma_list()
{
    return *current_address_space()->vmas;
}
static inline rwlock_t &cur_vma_list_mutex()
{
    return *current_address_space()->vmas_mutex;
}
static inline vma_range_set_type &cur_vma_range_set()
{
    return *current_address_space()->ranges;
}
static inline rwlock_t &cur_vma_range_set_mutex()
{
    return *current_address_space()->ranges_mutex;
}
#else
static inline vma_list_type &cur_vma_list() { return vma_list; }
static inline rwlock_t &cur_vma_list_mutex() { return vma_list_mutex; }
static inline vma_range_set_type &cur_vma_range_set() { return vma_range_set; }
static inline rwlock_t &cur_vma_range_set_mutex() { return vma_range_set_mutex; }
#endif

// A mutex serializing modifications to the high part of the page table
// (linear map, etc.) which are not part of vma_list.
mutex page_table_high_mutex;

// 1's for the bits provided by the pte for this level
// 0's for the bits provided by the virtual address for this level
phys pte_level_mask(unsigned level)
{
    auto shift = level * ilog2_roundup_constexpr(pte_per_page)
        + ilog2_roundup_constexpr(page_size);
    return ~((phys(1) << shift) - 1);
}

#ifdef __x86_64__
static void *elf_phys_start = (void*)OSV_KERNEL_BASE;
#endif

#ifdef __aarch64__
void *elf_phys_start;
extern "C" u64 kernel_vm_shift;
#endif

void* phys_to_virt(phys pa)
{
    void* phys_addr = reinterpret_cast<void*>(pa);
    if ((phys_addr >= elf_phys_start) && (phys_addr < elf_phys_start + elf_size)) {
#ifdef __x86_64__
        return (void*)(phys_addr + OSV_KERNEL_VM_SHIFT);
#endif
#ifdef __aarch64__
        return (void*)(phys_addr + kernel_vm_shift);
#endif
    }

    return phys_mem + pa;
}

phys virt_to_phys_pt(void* virt);

phys virt_to_phys(void *virt)
{
    if ((virt >= elf_start) && (virt < elf_start + elf_size)) {
#ifdef __x86_64__
        return reinterpret_cast<phys>((void*)(virt - OSV_KERNEL_VM_SHIFT));
#endif
#ifdef __aarch64__
        return reinterpret_cast<phys>((void*)(virt - kernel_vm_shift));
#endif
    }

#if CONF_memory_debug
    if (virt > debug_base) {
        return virt_to_phys_pt(virt);
    }
#endif

    // For VMA-mapped addresses (below phys_mem) and the large malloc area,
    // walk the page table.  This handles e.g. malloc_large fallback
    // allocations used as DMA buffers when physical memory is fragmented.
    if (reinterpret_cast<uintptr_t>(virt) < reinterpret_cast<uintptr_t>(phys_mem) ||
        in_large_malloc_area(virt)) {
        return virt_to_phys_pt(virt);
    }
    return reinterpret_cast<uintptr_t>(virt) & (mem_area_size - 1);
}

template <int N, typename MakePTE>
phys allocate_intermediate_level(MakePTE make_pte)
{
    phys pt_page = virt_to_phys(memory::alloc_page());
    // since the pt is not yet mapped, we don't need to use hw_ptep
    pt_element<N>* pt = phys_cast<pt_element<N>>(pt_page);
    for (auto i = 0; i < pte_per_page; ++i) {
        pt[i] = make_pte(i);
    }
    return pt_page;
}

template<int N>
void allocate_intermediate_level(hw_ptep<N> ptep, pt_element<N> org)
{
    phys pt_page = allocate_intermediate_level<N>([org](int i) {
        auto tmp = org;
        phys addend = phys(i) << page_size_shift;
        tmp.set_addr(tmp.addr() | addend, false);
        return tmp;
    });
    ptep.write(make_intermediate_pte(ptep, pt_page));
}

template<int N>
void allocate_intermediate_level(hw_ptep<N> ptep)
{
    phys pt_page = allocate_intermediate_level<N>([](int i) {
        return make_empty_pte<N>();
    });
    if (!ptep.compare_exchange(make_empty_pte<N>(), make_intermediate_pte(ptep, pt_page))) {
        memory::free_page(phys_to_virt(pt_page));
    }
}

// only 4k can be cow for now
pt_element<0> pte_mark_cow(pt_element<0> pte, bool cow)
{
    if (cow) {
        pte.set_writable(false);
    }
    pte.set_sw_bit(pte_cow, cow);
    return pte;
}

template<int N>
bool change_perm(hw_ptep<N> ptep, unsigned int perm)
{
    static_assert(pt_level_traits<N>::leaf_capable::value, "non leaf pte");
    pt_element<N> pte = ptep.read();
    unsigned int old = (pte.valid() ? perm_read : 0) |
        (pte.writable() ? perm_write : 0) |
        (pte.executable() ? perm_exec : 0);

    // Note that a COW page stays read-only whatever the caller allows, so
    // that a write to it faults and gets its copy; that alone must not make
    // it a page without access.
    bool no_access = !perm;
    if (pte_is_cow(pte)) {
        perm &= ~perm_write;
    }

    // Note: in x86, if the present bit (0x1) is off, not only read is
    // disallowed, but also write and exec. So in mprotect, if any
    // permission is requested, we must also grant read permission.
    // Linux does this too.
    pte.set_valid(true);
    pte.set_writable(perm & perm_write);
    pte.set_executable(perm & perm_exec);
    pte.set_rsvd_bit(0, no_access);
    ptep.write(pte);

#ifdef __x86_64__
    return old & ~perm;
#endif
#ifdef __aarch64__
    //TODO: This will trigger full tlb flush in slightly more cases than on x64
    //and in future we should investigate more precise and hopefully lighter
    //mechanism. But for now it will do it.
    return old != perm;
#endif
}

template<int N>
void split_large_page(hw_ptep<N> ptep)
{
}

template<>
void split_large_page(hw_ptep<1> ptep)
{
    pt_element<1> pte_orig = ptep.read();
    pte_orig.set_large(false);
    allocate_intermediate_level(ptep, pte_orig);
}

struct page_allocator {
    virtual bool map(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write) = 0;
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) = 0;
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) = 0;
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) = 0;
    virtual ~page_allocator() {}
};

unsigned long all_vmas_size()
{
    SCOPE_LOCK(cur_vma_list_mutex().for_read());
    return std::accumulate(cur_vma_list().begin(), cur_vma_list().end(), size_t(0), [](size_t s, vma& v) { return s + v.size(); });
}

void clamp(uintptr_t& vstart1, uintptr_t& vend1,
           uintptr_t min, size_t max, size_t slop)
{
    vstart1 &= ~(slop - 1);
    vend1 |= (slop - 1);
    vstart1 = std::max(vstart1, min);
    vend1 = std::min(vend1, max);
}

constexpr unsigned pt_index(uintptr_t virt, unsigned level)
{
    return pt_index(reinterpret_cast<void*>(virt), level);
}

unsigned nr_page_sizes = 2; // FIXME: detect 1GB pages

void set_nr_page_sizes(unsigned nr)
{
    nr_page_sizes = nr;
}

enum class allocate_intermediate_opt : bool {no = true, yes = false};
enum class skip_empty_opt : bool {no = true, yes = false};
enum class descend_opt : bool {no = true, yes = false};
enum class once_opt : bool {no = true, yes = false};
enum class split_opt : bool {no = true, yes = false};
enum class account_opt: bool {no = true, yes = false};

// Parameter descriptions:
//  Allocate - if "yes" page walker will allocate intermediate page if one is missing
//             otherwise it will skip to next address.
//  Skip     - if "yes" page walker will not call leaf page handler on an empty pte.
//  Descend  - if "yes" page walker will descend one level if large page range is mapped
//             by small pages, otherwise it will call huge_page() on intermediate small pte
//  Once     - if "yes" page walker will not loop over range of pages
//  Split    - If "yes" page walker will split huge pages to small pages while walking
template<allocate_intermediate_opt Allocate, skip_empty_opt Skip = skip_empty_opt::yes,
        descend_opt Descend = descend_opt::yes, once_opt Once = once_opt::no, split_opt Split = split_opt::yes>
class page_table_operation {
protected:
    template<typename T>  bool opt2bool(T v) { return v == T::yes; }
public:
    bool allocate_intermediate(void) { return opt2bool(Allocate); }
    bool skip_empty(void) { return opt2bool(Skip); }
    bool descend(void) { return opt2bool(Descend); }
    bool once(void) { return opt2bool(Once); }
    template<int N>
    bool split_large(hw_ptep<N> ptep, int level) { return opt2bool(Split); }
    unsigned nr_page_sizes(void) { return mmu::nr_page_sizes; }

    template<int N>
    pt_element<N> ptep_read(hw_ptep<N> ptep) { return ptep.read(); }

    // page() function is called on leaf ptes. Each page table operation
    // have to provide its own version.
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) { assert(0); }
    // if huge page range is covered by smaller pages some page table operations
    // may want to have special handling for level 1 non leaf pte. intermediate_page_pre()
    // is called just before descending into the next level, while intermediate_page_post()
    // is called just after.
    void intermediate_page_pre(hw_ptep<1> ptep, uintptr_t offset) {}
    void intermediate_page_post(hw_ptep<1> ptep, uintptr_t offset) {}
    // Page walker calls page() when it a whole leaf page need to be handled, but if it
    // has 2M pte and less then 2M of virt memory to operate upon and split is disabled
    // sup_page is called instead. So if you are here it means that page walker encountered
    // 2M pte and page table operation wants to do something special with sub-region of it
    // since it disabled splitting.
    void sub_page(hw_ptep<1> ptep, int level, uintptr_t offset) { return; }
};

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::large_capable::value>::type
sub_page(PageOps& pops, hw_ptep<N> ptep, int level, uintptr_t offset)
{
    pops.sub_page(ptep, level, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::large_capable::value>::type
sub_page(PageOps& pops, hw_ptep<N> ptep, int level, uintptr_t offset)
{
}

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::leaf_capable::value, bool>::type
page(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    return pops.page(ptep, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::leaf_capable::value, bool>::type
page(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    assert(0);
    return false;
}

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::large_capable::value>::type
intermediate_page_pre(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    pops.intermediate_page_pre(ptep, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::large_capable::value>::type
intermediate_page_pre(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
}

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::large_capable::value>::type
intermediate_page_post(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    pops.intermediate_page_post(ptep, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::large_capable::value>::type
intermediate_page_post(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
}

template<typename PageOp, int ParentLevel> class map_level;

template<typename PageOp>
        void map_range(uintptr_t vma_start, uintptr_t vstart, size_t size, PageOp& page_mapper, size_t slop = page_size)
{
    map_level<PageOp, 4> pt_mapper(vma_start, vstart, size, page_mapper, slop);
    pt_mapper(hw_ptep<4>::force(mmu::get_root_pt(vstart)));
    // On some architectures with weak memory model it is necessary
    // to force writes to page table entries complete and instruction pipeline
    // flushed so that new mappings are properly visible when relevant newly mapped
    // virtual memory areas are accessed right after this point.
    // So let us call arch-specific function to execute the logic above if
    // applicable for given architecture.
    synchronize_page_table_modifications();
}

template<typename PageOp, int ParentLevel> class map_level {
private:
    uintptr_t vma_start;
    uintptr_t vcur;
    uintptr_t vend;
    size_t slop;
    PageOp& page_mapper;
    static constexpr int level = ParentLevel - 1;

    friend void map_range<PageOp>(uintptr_t, uintptr_t, size_t, PageOp&, size_t);
    friend class map_level<PageOp, ParentLevel + 1>;

    map_level(uintptr_t vma_start, uintptr_t vcur, size_t size, PageOp& page_mapper, size_t slop) :
        vma_start(vma_start), vcur(vcur), vend(vcur + size - 1), slop(slop), page_mapper(page_mapper) {}
    pt_element<ParentLevel> read(const hw_ptep<ParentLevel>& ptep) const {
        return page_mapper.ptep_read(ptep);
    }
    pt_element<level> read(const hw_ptep<level>& ptep) const {
        return page_mapper.ptep_read(ptep);
    }
    hw_ptep<level> follow(hw_ptep<ParentLevel> ptep)
    {
        return hw_ptep<level>::force(phys_cast<pt_element<level>>(read(ptep).next_pt_addr()));
    }
    bool skip_pte(hw_ptep<level> ptep) {
        return page_mapper.skip_empty() && read(ptep).empty();
    }
    bool descend(hw_ptep<level> ptep) {
        return page_mapper.descend() && !read(ptep).empty() && !read(ptep).large();
    }
    template<int N>
    typename std::enable_if<N == 0>::type
    map_range(uintptr_t vcur, size_t size, PageOp& page_mapper, size_t slop,
            hw_ptep<N> ptep, uintptr_t base_virt)
    {
    }
    template<int N>
    typename std::enable_if<N == level && N != 0>::type
    map_range(uintptr_t vcur, size_t size, PageOp& page_mapper, size_t slop,
            hw_ptep<N> ptep, uintptr_t base_virt)
    {
        map_level<PageOp, level> pt_mapper(vma_start, vcur, size, page_mapper, slop);
        pt_mapper(ptep, base_virt);
    }
    void operator()(hw_ptep<ParentLevel> parent, uintptr_t base_virt = 0) {
        if (!read(parent).valid()) {
            if (!page_mapper.allocate_intermediate()) {
                return;
            }
            allocate_intermediate_level(parent);
        } else if (read(parent).large()) {
            if (page_mapper.split_large(parent, ParentLevel)) {
                // We're trying to change a small page out of a huge page (or
                // in the future, potentially also 2 MB page out of a 1 GB),
                // so we need to first split the large page into smaller pages.
                // Our implementation ensures that it is ok to free pieces of a
                // alloc_huge_page() with free_page(), so it is safe to do such a
                // split.
                split_large_page(parent);
            } else {
                // If page_mapper does not want to split, let it handle subpage by itself
                sub_page(page_mapper, parent, ParentLevel, base_virt - vma_start);
                return;
            }
        }
        auto pt = follow(parent);
        phys step = phys(1) << (page_size_shift + level * pte_per_page_shift);
        auto idx = pt_index(vcur, level);
        auto eidx = pt_index(vend, level);
        base_virt += idx * step;
        base_virt = (int64_t(base_virt) << 16) >> 16; // extend 47th bit

        do {
            auto ptep = pt.at(idx);
            uintptr_t vstart1 = vcur, vend1 = vend;
            clamp(vstart1, vend1, base_virt, base_virt + step - 1, slop);
            if (unsigned(level) < page_mapper.nr_page_sizes() && vstart1 == base_virt && vend1 == base_virt + step - 1) {
                uintptr_t offset = base_virt - vma_start;
                if (level) {
                    if (!skip_pte(ptep)) {
                        if (descend(ptep) || !page(page_mapper, ptep, offset)) {
                            intermediate_page_pre(page_mapper, ptep, offset);
                            map_range(vstart1, vend1 - vstart1 + 1, page_mapper, slop, ptep, base_virt);
                            intermediate_page_post(page_mapper, ptep, offset);
                        }
                    }
                } else {
                    if (!skip_pte(ptep)) {
                        page(page_mapper, ptep, offset);
                    }
                }
            } else {
                map_range(vstart1, vend1 - vstart1 + 1, page_mapper, slop, ptep, base_virt);
            }
            base_virt += step;
            ++idx;
        } while(!page_mapper.once() && idx <= eidx);
    }
};

class linear_page_mapper :
        public page_table_operation<allocate_intermediate_opt::yes, skip_empty_opt::no, descend_opt::no> {
    phys start;
    phys end;
    mattr mem_attr;
public:
    linear_page_mapper(phys start, size_t size, mattr mem_attr = mattr_default) :
        start(start), end(start + size), mem_attr(mem_attr) {}
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        phys addr = start + offset;
        assert(addr < end);
        ptep.write(make_leaf_pte(ptep, addr, mmu::perm_rwx, mem_attr));
        return true;
    }
};

template<allocate_intermediate_opt Allocate, skip_empty_opt Skip = skip_empty_opt::yes,
         account_opt Account = account_opt::no>
class vma_operation :
        public page_table_operation<Allocate, Skip, descend_opt::yes, once_opt::no, split_opt::yes> {
public:
    // returns true if tlb flush is needed after address range processing is completed.
    bool tlb_flush_needed(void) { return false; }
    // this function is called at the very end of operate_range(). vma_operation may do
    // whatever cleanup is needed here.
    void finalize(void) { return; }

    ulong account_results(void) { return _total_operated; }
    void account(size_t size) { if (this->opt2bool(Account)) _total_operated += size; }
private:
    // We don't need locking because each walk will create its own instance, so
    // while two instances can operate over the same linear address (therefore
    // all the cmpxcghs), the same instance will go linearly over its duty.
    ulong _total_operated = 0;
};

/*
 * populate() populates the page table with the entries it is (assumed to be)
 * missing to span the given virtual-memory address range, and then pre-fills
 * (using the given fill function) these pages and sets their permissions to
 * the given ones. This is part of the mmap implementation.
 */
template <account_opt T = account_opt::no>
class populate : public vma_operation<allocate_intermediate_opt::yes, skip_empty_opt::no, T> {
private:
    page_allocator* _page_provider;
    unsigned int _perm;
    bool _write;
    bool _map_dirty;
    template<int N>
    bool skip(pt_element<N> pte) {
        if (pte.empty()) {
            return false;
        }
        return !_write || pte.writable();
    }
    template<int N>
    inline pt_element<N> dirty(pt_element<N> pte) {
        pte.set_dirty(_map_dirty || _write);
        return pte;
    }
public:
    populate(page_allocator* pops, unsigned int perm, bool write = false, bool map_dirty = true) :
        _page_provider(pops), _perm(perm), _write(write), _map_dirty(map_dirty) { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        auto pte = ptep.read();
        if (skip(pte)) {
            return true;
        }

        pte = dirty(make_leaf_pte(ptep, 0, _perm));

        try {
            if (_page_provider->map(offset, ptep, pte, _write)) {
                this->account(pt_level_traits<N>::size::value);
            } else if (pt_level_traits<N>::large_capable::value && ptep.read().empty()) {
                // The provider has small pages only.
                return false;
            }
        } catch(std::exception&) {
            return false;
        }
        return true;
    }
};

template <account_opt Account = account_opt::no>
class populate_small : public populate<Account> {
public:
    populate_small(page_allocator* pops, unsigned int perm, bool write = false, bool map_dirty = true) :
        populate<Account>(pops, perm, write, map_dirty) { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        assert(!pt_level_traits<N>::large_capable::value);
        return populate<Account>::page(ptep, offset);
    }
    unsigned nr_page_sizes(void) { return 1; }
};

class splithugepages : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes, account_opt::no> {
public:
    splithugepages() { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset)
    {
        assert(!pt_level_traits<N>::large_capable::value);
        return true;
    }
    unsigned nr_page_sizes(void) { return 1; }
};

struct tlb_gather {
    static constexpr size_t max_pages = 20;
    struct tlb_page {
        void* addr;
        size_t size;
    };
    size_t nr_pages = 0;
    tlb_page pages[max_pages];
    bool push(void* addr, size_t size) {
        bool flushed = false;
        if (nr_pages == max_pages) {
            flush();
            flushed = true;
        }
        pages[nr_pages++] = { addr, size };
        return flushed;
    }
    bool flush() {
        if (!nr_pages) {
            return false;
        }
        mmu::flush_tlb_all();
        for (auto i = 0u; i < nr_pages; ++i) {
            auto&& tp = pages[i];
            if (tp.size == page_size) {
                memory::free_page(tp.addr);
            } else {
                memory::free_huge_page(tp.addr, tp.size);
            }
        }
        nr_pages = 0;
        return true;
    }
};

/*
 * Undo the operation of populate(), freeing memory allocated by populate()
 * and marking the pages non-present.
 */
template <account_opt T = account_opt::no>
class unpopulate : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes, T> {
private:
    tlb_gather _tlb_gather;
    page_allocator* _pops;
    bool do_flush = false;
public:
    unpopulate(page_allocator* pops) : _pops(pops) {}
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        auto pte = ptep.read();
        void* addr = phys_to_virt(pte.addr());
        size_t size = pt_level_traits<N>::size::value;
        // Note: we free the page even if it is already marked "not present".
        // evacuate() makes sure we are only called for allocated pages, and
        // not-present may only mean mprotect(PROT_NONE).
        if (_pops->unmap(addr, offset, ptep) && !still_mapped(pte)) {
            do_flush = !_tlb_gather.push(addr, size);
        } else {
            do_flush = true;
        }
        this->account(size);
        return true;
    }
    static bool still_mapped(pt_element<1> pte) { return false; }
#if CONF_fork
    // Drop our mapping.  Is the frame mapped in another address space?
    static bool still_mapped(pt_element<0> pte) {
        return pte_is_private(pte) && cow_put(pte);
    }
#else
    static bool still_mapped(pt_element<0> pte) { return false; }
#endif
    void intermediate_page_post(hw_ptep<1> ptep, uintptr_t offset) {
        osv::rcu_defer([](void *page) { memory::free_page(page); }, phys_to_virt(ptep.read().addr()));
        ptep.write(make_empty_pte<1>());
    }
    bool tlb_flush_needed(void) {
        return !_tlb_gather.flush() && do_flush;
    }
    void finalize(void) {}
};

class protection : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes> {
private:
    unsigned int perm;
    bool do_flush;
public:
    protection(unsigned int perm) : perm(perm), do_flush(false) { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        do_flush |= change_perm(ptep, perm);
        return true;
    }
    bool tlb_flush_needed(void) {return do_flush;}
};

template <typename T, account_opt Account = account_opt::no>
class dirty_cleaner : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes, Account> {
private:
    bool do_flush;
    T handler;
public:
    dirty_cleaner(T handler) : do_flush(false), handler(handler) {}

    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        pt_element<N> pte = ptep.read();
        if (!pte.dirty()) {
            return true;
        }
        do_flush |= true;
        pte.set_dirty(false);
        ptep.write(pte);
        handler(ptep.read().addr(), offset, pt_level_traits<N>::size::value);
        return true;
    }

    bool tlb_flush_needed(void) {return do_flush;}
    void finalize() {
        handler.finalize();
    }
};

class dirty_page_sync {
    friend dirty_cleaner<dirty_page_sync, account_opt::yes>;
    friend file_vma;
private:
    file *_file;
    f_offset _offset;
    uint64_t _size;
    struct elm {
        iovec iov;
        off_t offset;
    };
    std::stack<elm> queue;
    dirty_page_sync(file *file, f_offset offset, uint64_t size) : _file(file), _offset(offset), _size(size) {}
    void operator()(phys addr, uintptr_t offset, size_t size) {
        off_t off = _offset + offset;
        size_t len = std::min(size, _size - off);
        queue.push(elm{{phys_to_virt(addr), len}, off});
    }
    void finalize() {
        while(!queue.empty()) {
            elm w = queue.top();
            uio data{&w.iov, 1, w.offset, ssize_t(w.iov.iov_len), UIO_WRITE};
            int error = _file->write(&data, FOF_OFFSET);
            if (error) {
                throw make_error(error);
            }
            queue.pop();
        }
    }
};

class virt_to_phys_map :
        public page_table_operation<allocate_intermediate_opt::no, skip_empty_opt::yes,
        descend_opt::yes, once_opt::yes, split_opt::no> {
private:
    uintptr_t v;
    phys result;
    static constexpr phys null = ~0ull;
    virt_to_phys_map(uintptr_t v) : v(v), result(null) {}

    phys addr(void) {
        assert(result != null);
        return result;
    }
public:
    friend phys virt_to_phys_pt(void* virt);
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        assert(result == null);
        result = ptep.read().addr() | (v & ~pte_level_mask(N));
        return true;
    }
    void sub_page(hw_ptep<1> ptep, int l, uintptr_t offset) {
        assert(ptep.read().large());
        page(ptep, offset);
    }
};

class cleanup_intermediate_pages
    : public page_table_operation<
          allocate_intermediate_opt::no,
          skip_empty_opt::yes,
          descend_opt::yes,
          once_opt::no,
          split_opt::no> {
public:
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        if (!pt_level_traits<N>::large_capable::value) {
            ++live_ptes;
        }
        return true;
    }
    void intermediate_page_pre(hw_ptep<1> ptep, uintptr_t offset) {
        live_ptes = 0;
    }
    void intermediate_page_post(hw_ptep<1> ptep, uintptr_t offset) {
        if (!live_ptes) {
            auto old = ptep.read();
            auto v = phys_cast<u64*>(old.addr());
            for (unsigned i = 0; i < 512; ++i) {
                assert(v[i] == 0);
            }
            ptep.write(make_empty_pte<1>());
            osv::rcu_defer([](void *page) { memory::free_page(page); }, phys_to_virt(old.addr()));
            do_flush = true;
        }
    }
    bool tlb_flush_needed() { return do_flush; }
    void finalize() {}
    ulong account_results(void) { return 0; }
private:
    unsigned live_ptes;
    bool do_flush = false;
};

class virt_to_pte_map_rcu :
        public page_table_operation<allocate_intermediate_opt::no, skip_empty_opt::yes,
        descend_opt::yes, once_opt::yes, split_opt::no> {
private:
    virt_pte_visitor& _visitor;
    virt_to_pte_map_rcu(virt_pte_visitor& visitor) : _visitor(visitor) {}

public:
    friend void virt_visit_pte_rcu(uintptr_t, virt_pte_visitor&);
    template<int N>
    pt_element<N> ptep_read(hw_ptep<N> ptep) {
        return ptep.ll_read();
    }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        auto pte = ptep_read(ptep);
        _visitor.pte(pte);
        assert(pt_level_traits<N>::large_capable::value == pte.large());
        return true;
    }
    void sub_page(hw_ptep<1> ptep, int l, uintptr_t offset) {
        page(ptep, offset);
    }
};

template<typename T> ulong operate_range(T mapper, void *vma_start, void *start, size_t size)
{
    start = align_down(start, page_size);
    size = std::max(align_up(size, page_size), page_size);
    uintptr_t virt = reinterpret_cast<uintptr_t>(start);
    map_range(reinterpret_cast<uintptr_t>(vma_start), virt, size, mapper);

    // TODO: consider if instead of requesting a full TLB flush, we should
    // instead try to make more judicious use of INVLPG - e.g., in
    // split_large_page() and other specific places where we modify specific
    // page table entries.
    if (mapper.tlb_flush_needed()) {
        mmu::flush_tlb_all();
    }
    mapper.finalize();
    return mapper.account_results();
}

template<typename T> ulong operate_range(T mapper, void *start, size_t size)
{
    return operate_range(mapper, start, start, size);
}

phys virt_to_phys_pt(void* virt)
{
    auto v = reinterpret_cast<uintptr_t>(virt);
    auto vbase = align_down(v, page_size);
    virt_to_phys_map v2p_mapper(v);
    map_range(vbase, vbase, page_size, v2p_mapper);
    return v2p_mapper.addr();
}

void virt_visit_pte_rcu(uintptr_t virt, virt_pte_visitor& visitor)
{
    auto vbase = align_down(virt, page_size);
    virt_to_pte_map_rcu v2pte_mapper(visitor);
    WITH_LOCK(osv::rcu_read_lock) {
        map_range(vbase, vbase, page_size, v2pte_mapper);
    }
}

bool contains(uintptr_t start, uintptr_t end, vma& y)
{
    return y.start() >= start && y.end() <= end;
}

// So that we don't need to create a vma (with size, permission and alot of
// other irrelevant data) just to find an address in the vma list, we have
// the following addr_compare, which compares exactly like vma_compare does,
// except that it takes a bare uintptr_t instead of a vma.
class addr_compare {
public:
    bool operator()(const vma& x, uintptr_t y) const { return x.start() < y; }
    bool operator()(uintptr_t x, const vma& y) const { return x < y.start(); }
};

// Find the single (if any) vma which contains the given address.
// The complexity is logarithmic in the number of vmas in vma_list.
static inline vma_list_type::iterator
find_intersecting_vma(uintptr_t addr) {
    auto &vmas = cur_vma_list();
    auto vma = vmas.lower_bound(addr, addr_compare());
    if (vma->start() == addr) {
        return vma;
    }
    // Otherwise, vma->start() > addr, so we need to check the previous vma
    --vma;
    if (addr >= vma->start() && addr < vma->end()) {
        return vma;
    } else {
        return vmas.end();
    }
}

// Find the list of vmas which intersect a given address range. Because the
// vmas are sorted in vma_list, the result is a consecutive slice of vma_list,
// [first, second), between the first returned iterator (inclusive), and the
// second returned iterator (not inclusive).
// The complexity is logarithmic in the number of vmas in vma_list.
static inline std::pair<vma_list_type::iterator, vma_list_type::iterator>
find_intersecting_vmas(const addr_range& r)
{
    auto &vmas = cur_vma_list();
    if (r.end() <= r.start()) { // empty range, so nothing matches
        return {vmas.end(), vmas.end()};
    }
    auto start = vmas.lower_bound(r.start(), addr_compare());
    if (start->start() > r.start()) {
        // The previous vma might also intersect with our range if it ends
        // after our range's start.
        auto prev = std::prev(start);
        if (prev->end() > r.start()) {
            start = prev;
        }
    }
    // If the start vma is actually beyond the end of the search range,
    // there is no intersection.
    if (start->start() >= r.end()) {
        return {vmas.end(), vmas.end()};
    }
    // end is the first vma starting >= r.end(), so any previous vma (after
    // start) surely started < r.end() so is part of the intersection.
    auto end = vmas.lower_bound(r.end(), addr_compare());
    return {start, end};
}


/**
 * Change virtual memory range protection
 *
 * Change protection for a virtual memory range.  Updates page tables and VMas
 * for populated memory regions and just VMAs for unpopulated ranges.
 *
 * \return returns EACCESS/EPERM if requested permission cannot be granted
 */
static error protect(const void *addr, size_t size, unsigned int perm)
{
    uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    uintptr_t end = start + size;
    auto range = find_intersecting_vmas(addr_range(start, end));
    for (auto i = range.first; i != range.second; ++i) {
        if (i->perm() == perm)
            continue;
        int err = i->validate_perm(perm);
        if (err != 0) {
            return make_error(err);
        }
        i->split(end);
        i->split(start);
        if (contains(start, end, *i)) {
            i->protect(perm);
            i->operate_range(protection(perm));
        }
    }
    return no_error();
}

class vma_range_addr_compare {
public:
    bool operator()(const vma_range& x, uintptr_t y) const { return x.start() < y; }
    bool operator()(uintptr_t x, const vma_range& y) const { return x < y.start(); }
};

uintptr_t find_hole(uintptr_t start, uintptr_t size)
{
    bool small = size < huge_page_size;
    uintptr_t good_enough = 0;

    auto &ranges = cur_vma_range_set();
    SCOPE_LOCK(cur_vma_range_set_mutex().for_read());
    //Find first vma range which starts before the start parameter or is the 1st one
    auto p = std::lower_bound(ranges.begin(), ranges.end(), start, vma_range_addr_compare());
    if (p != ranges.begin()) {
        --p;
    }
    auto n = std::next(p);
    while (n->start() <= upper_vma_limit) { //we only go up to the upper mmap vma limit
        //See if desired hole fits between p and n vmas
        if (start >= p->end() && start + size <= n->start()) {
            return start;
        }
        //See if shifting start to the end of p makes desired hole fit between p and n
        if (p->end() >= start && n->start() - p->end() >= size) {
            good_enough = p->end();
            if (small) {
                return good_enough;
            }
            //See if huge hole fits between p and n
            if (n->start() - align_up(good_enough, huge_page_size) >= size) {
                return align_up(good_enough, huge_page_size);
            }
        }
        //If nothing worked move next in the list
        p = n;
        ++n;
    }
    if (good_enough) {
        return good_enough;
    }
    throw make_error(ENOMEM);
}

ulong evacuate(uintptr_t start, uintptr_t end)
{
    auto range = find_intersecting_vmas(addr_range(start, end));
    ulong ret = 0;
    for (auto i = range.first; i != range.second; ++i) {
        i->split(end);
        i->split(start);
        if (contains(start, end, *i)) {
            auto& dead = *i--;
            auto size = dead.operate_range(unpopulate<account_opt::yes>(dead.page_ops()));
            ret += size;
#if CONF_memory_jvm_balloon
            if (dead.has_flags(mmap_jvm_heap)) {
                memory::stats::on_jvm_heap_free(size);
            }
#endif
            cur_vma_list().erase(dead);
            WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
                cur_vma_range_set().erase(vma_range(&dead));
            }
            delete &dead;
        }
    }
    return ret;
    // FIXME: range also indicates where we can insert a new anon_vma, use it
}

static void unmap(const void* addr, size_t size)
{
    size = align_up(size, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    evacuate(start, start+size);
}

static error sync(const void* addr, size_t length, int flags)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto end = start+length;
    auto err = make_error(ENOMEM);
    auto range = find_intersecting_vmas(addr_range(start, end));
    for (auto i = range.first; i != range.second; ++i) {
        err = i->sync(std::max(start, i->start()), std::min(end, i->end()));
        if (err.bad()) {
            break;
        }
    }
    return err;
}

class uninitialized_anonymous_page_provider : public page_allocator {
private:
    virtual void* fill(void* addr, uint64_t offset, uintptr_t size) {
        return addr;
    }
    template<int N>
    bool set_pte(void *addr, hw_ptep<N> ptep, pt_element<N> pte) {
        if (!addr) {
            throw std::exception();
        }
        if (!write_pte(addr, ptep, make_empty_pte<N>(), pte)) {
            if (pt_level_traits<N>::large_capable::value) {
                memory::free_huge_page(addr, pt_level_traits<N>::size::value);
            } else {
                memory::free_page(addr);
            }
            return false;
        }
        return true;
    }
public:
    virtual bool map(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write) override {
        return set_pte(fill(memory::alloc_page(), offset, page_size), ptep, pte);
    }
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) override {
        size_t size = pt_level_traits<1>::size::value;
        return set_pte(fill(memory::alloc_huge_page(size), offset, size), ptep, pte);
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) override {
        clear_pte(ptep);
        return true;
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) override {
        clear_pte(ptep);
        return true;
    }
};

class initialized_anonymous_page_provider : public uninitialized_anonymous_page_provider {
private:
    virtual void* fill(void* addr, uint64_t offset, uintptr_t size) override {
        if (addr) {
            memset(addr, 0, size);
        }
        return addr;
    }
};

// Page provider for MAP_HUGETLB strict mode: refuses 4KB small-page fallback.
// When alloc_huge_page() fails, the level-1 map() throws (existing behaviour).
// The page walker then falls to level 0; our override returns false so
// populate_vma() does not account those bytes, letting map_anon() detect
// mapped < size and return ENOMEM to the caller.
class huge_only_page_provider : public initialized_anonymous_page_provider {
public:
    virtual bool map(uintptr_t offset, hw_ptep<0> ptep,
                     pt_element<0> pte, bool write) override {
        return false;   // reject small-page (4KB) fallback
    }
};
static huge_only_page_provider page_allocator_huge_only;
static page_allocator *page_allocator_huge_onlyp = &page_allocator_huge_only;

class map_file_page_read : public uninitialized_anonymous_page_provider {
private:
    file *_file;
    f_offset foffset;

    virtual void* fill(void* addr, uint64_t offset, uintptr_t size) override {
        if (addr) {
            iovec iovec {addr, size};
            uio data {&iovec, 1, off_t(foffset + offset), ssize_t(size), UIO_READ};
            _file->read(&data, FOF_OFFSET);
            /* zero buffer tail on a short read */
            if (data.uio_resid) {
                size_t tail = std::min(size, size_t(data.uio_resid));
                memset((char*)addr + size - tail, 0, tail);
            }
        }
        return addr;
    }
public:
    map_file_page_read(file *file, f_offset foffset) :
        _file(file), foffset(foffset) {}
    virtual ~map_file_page_read() {};
};

class map_file_page_mmap : public page_allocator {
private:
    file* _file;
    off_t _foffset;
    bool _shared;

public:
    map_file_page_mmap(file *file, off_t off, bool shared) : _file(file), _foffset(off), _shared(shared) {}
    virtual ~map_file_page_mmap() {};

    virtual bool map(uintptr_t offset, hw_ptep<0> ptep,  pt_element<0> pte, bool write) override {
        return _file->map_page(offset + _foffset, ptep, pte, write, _shared);
    }
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) override {
        return _file->map_page(offset + _foffset, ptep, pte, write, _shared);
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) override {
        return _file->put_page(addr, offset + _foffset, ptep);
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) override {
        return _file->put_page(addr, offset + _foffset, ptep);
    }
};

uintptr_t allocate(vma *v, uintptr_t start, size_t size, bool search)
{
    if (search) {
        // search for unallocated hole around start
        if (!start) {
            start = 0x200000000000ul;
        }
        start = find_hole(start, size);
    } else {
        // we don't know if the given range is free, need to evacuate it first
        evacuate(start, start+size);
    }
    v->set(start, start+size);

    cur_vma_list().insert(*v);
    WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
        cur_vma_range_set().insert(vma_range(v));
    }

    return start;
}

inline bool in_vma_range(void* addr)
{
    return addr < debug_base;
}

void vpopulate(void* addr, size_t size)
{
    assert(!in_vma_range(addr));
    WITH_LOCK(page_table_high_mutex) {
        initialized_anonymous_page_provider map;
        operate_range(populate<>(&map, perm_rwx), addr, size);
    }
}

void vdepopulate(void* addr, size_t size)
{
    assert(!in_vma_range(addr));
    WITH_LOCK(page_table_high_mutex) {
        initialized_anonymous_page_provider map;
        operate_range(unpopulate<>(&map), addr, size);
    }
}

void vcleanup(void* addr, size_t size)
{
    assert(!in_vma_range(addr));
    WITH_LOCK(page_table_high_mutex) {
        cleanup_intermediate_pages cleaner;
        operate_range(cleaner, addr, addr, size);
    }
}

static void depopulate(void* addr, size_t length)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto range = find_intersecting_vmas(addr_range(start, start + length));
    for (auto i = range.first; i != range.second; ++i) {
        i->operate_range(unpopulate<>(i->page_ops()), reinterpret_cast<void*>(start), std::min(length, i->size()));
        start += i->size();
        length -= i->size();
    }
}

static void nohugepage(void* addr, size_t length)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto range = find_intersecting_vmas(addr_range(start, start + length));
    for (auto i = range.first; i != range.second; ++i) {
        if (!i->has_flags(mmap_small)) {
            i->update_flags(mmap_small);
            i->operate_range(splithugepages(), reinterpret_cast<void*>(start), std::min(length, i->size()));
        }
        start += i->size();
        length -= i->size();
    }
}

// Re-enable huge pages for a VMA range (inverse of nohugepage).
// Clears the mmap_small flag so subsequent page faults use 2MB huge pages.
// Already-faulted 4KB pages remain mapped until evicted; new faults use huge pages.
static void hugepage(void* addr, size_t length)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto range = find_intersecting_vmas(addr_range(start, start + length));
    for (auto i = range.first; i != range.second; ++i) {
        if (i->has_flags(mmap_small)) {
            i->clear_flags(mmap_small);
        }
        start += i->size();
        length -= i->size();
    }
}

error advise(void* addr, size_t size, int advice)
{
    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(cur_vma_list_mutex().for_write()) {
        if (!ismapped(addr, size)) {
            return make_error(ENOMEM);
        }
        if (advice == advise_dontneed) {
            depopulate(addr, size);
            return no_error();
        } else if (advice == advise_nohugepage) {
            nohugepage(addr, size);
            return no_error();
        } else if (advice == advise_hugepage) {
            hugepage(addr, size);
            return no_error();
        }
        return make_error(EINVAL);
    }
}

template<account_opt Account = account_opt::no>
ulong populate_vma(vma *vma, void *v, size_t size, bool write = false)
{
    page_allocator *map = vma->page_ops();
    auto total = vma->has_flags(mmap_small) ?
        vma->operate_range(populate_small<Account>(map, vma->perm(), write, vma->map_dirty()), v, size) :
        vma->operate_range(populate<Account>(map, vma->perm(), write, vma->map_dirty()), v, size);

    // On some architectures, the cpu data and instruction caches are separate (non-unified)
    // and therefore it might be necessary to synchronize data cache with instruction cache
    // after populating vma with executable code.
    if (vma->perm() & perm_exec) {
        synchronize_cpu_caches(v, size);
    }

    return total;
}

void* map_anon(const void* addr, size_t size, unsigned flags, unsigned perm)
{
    bool search = !(flags & mmap_fixed);
    size = align_up(size, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    vma* vma;
#if CONF_fork
    // MAP_HUGETLB populates all of its memory now, and a clone counts the
    // mappings of each page, so that doesn't need an object.
    if ((flags & mmap_shared) && !(flags & mmap_huge)) {
        auto f = make_file<shared_anon_file>();
        vma = f->mmap(addr_range(start, start + size), flags, perm, 0).release();
    } else
#endif
    vma = new mmu::anon_vma(addr_range(start, start + size), perm, flags);
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());
    auto v = (void*) allocate(vma, start, size, search);
    if (flags & mmap_populate) {
        auto mapped = populate_vma<account_opt::yes>(vma, v, size);
        if ((flags & mmap_huge) && mapped < size) {
            // MAP_HUGETLB strict mode: huge page allocation failed for some pages.
            // Free the partially-mapped region and signal ENOMEM to the caller.
            // Evacuate the address actually chosen by allocate(), not the
            // requested hint (which is 0 for an unhinted mmap).
            auto allocated = reinterpret_cast<uintptr_t>(v);
            evacuate(allocated, allocated + size);
            return nullptr;
        }
    }
    return v;
}

std::unique_ptr<file_vma> default_file_mmap(file* file, addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    return std::unique_ptr<file_vma>(new file_vma(range, perm, flags, file, offset, new map_file_page_read(file, offset)));
}

std::unique_ptr<file_vma> map_file_mmap(file* file, addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    return std::unique_ptr<file_vma>(new file_vma(range, perm, flags, file, offset, new map_file_page_mmap(file, offset, flags & mmap_shared)));
}

void* map_file(const void* addr, size_t size, unsigned flags, unsigned perm,
              fileref f, f_offset offset)
{
    bool search = !(flags & mmu::mmap_fixed);
    size = align_up(size, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto *vma = f->mmap(addr_range(start, start + size), flags | mmap_file, perm, offset).release();
    void *v;
    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(cur_vma_list_mutex().for_write()) {
        v = (void*) allocate(vma, start, size, search);
        if (flags & mmap_populate) {
            populate_vma(vma, v, std::min(size, align_up(::size(f), page_size)));
        }
    }
    return v;
}

#if CONF_fork
// Copy-on-write faults.
//
// After a fork, parent and child map the same private page read-only, with
// pte_cow set.  The first write by either of them gives it a page of its own.

// The last-level page table for @addr in the current address space, and the
// index in it, or nullptr if there is none or @addr is in a 2 MiB page.  The
// caller holds the vma lock, which keeps the page tables in place.
static pt_element<0> *walk_to_leaf(uintptr_t addr, unsigned &i0_out)
{
    pt_element<4> *top = current_pt_root();
    if (top->empty()) return nullptr;
    auto pml4 = phys_cast<pt_element<3>>(top->next_pt_addr());
    unsigned i3 = pt_index(reinterpret_cast<void*>(addr), 3);
    pt_element<3> e3 = pml4[i3];
    if (e3.empty() || e3.large()) return nullptr;
    auto pdpt = phys_cast<pt_element<2>>(e3.next_pt_addr());
    unsigned i2 = pt_index(reinterpret_cast<void*>(addr), 2);
    pt_element<2> e2 = pdpt[i2];
    if (e2.empty() || e2.large()) return nullptr;
    auto pd = phys_cast<pt_element<1>>(e2.next_pt_addr());
    unsigned i1 = pt_index(reinterpret_cast<void*>(addr), 1);
    pt_element<1> e1 = pd[i1];
    if (e1.empty() || e1.large()) return nullptr;
    auto pt = phys_cast<pt_element<0>>(e1.next_pt_addr());
    i0_out = pt_index(reinterpret_cast<void*>(addr), 0);
    return pt;
}

// Make the copy-on-write page at @addr writable.  If another address space maps
// its frame, or the frame is a shared object's, copy it.  The caller holds the
// vma lock for write.
static void copy_cow_page(uintptr_t addr)
{
    unsigned i;
    auto pt = walk_to_leaf(addr, i);
    pt_element<0> old = pt[i];
    pt_element<0> pte = pte_mark_cow(old, false);
    bool counted = !old.sw_bit(pte_shared);
    bool copy = !counted || !cow_sole_owner(old);
    if (copy) {
        void *page = memory::alloc_page();
        memcpy(page, phys_to_virt(old.addr()), page_size);
        pte.set_sw_bit(pte_shared, false);
        pte.set_addr(virt_to_phys(page), false);
    }
    pte.set_writable(true);
    pt[i] = pte;
    flush_tlb_as(current_address_space(), addr, page_size);
    // The others can have dropped the frame meanwhile.
    if (copy && counted && !cow_put(old)) {
        memory::free_page(phys_to_virt(old.addr()));
    }
}

// Cloning an address space.

// A set of address ranges.  The clone looks up every page that the parent maps,
// so the ranges are sorted, and the last match is remembered: a large mapping
// is many pages in a row.
class range_set {
public:
    void add(uintptr_t start, uintptr_t end) {
        _v.push_back({start, end});
    }
    // Call after the last add().
    void sort() {
        std::sort(_v.begin(), _v.end());
        size_t n = 0;
        for (auto &r : _v) {
            if (n && r.first <= _v[n - 1].second) {
                _v[n - 1].second = std::max(_v[n - 1].second, r.second);
            } else {
                _v[n++] = r;
            }
        }
        _v.resize(n);
    }
    bool contains(uintptr_t va) {
        if (va < _last.first || va >= _last.second) {
            auto it = std::upper_bound(_v.begin(), _v.end(), va,
                [] (uintptr_t a, const range &r) { return a < r.first; });
            if (it == _v.begin() || va >= (--it)->second) {
                return false;
            }
            _last = *it;
        }
        return true;
    }
private:
    using range = std::pair<uintptr_t, uintptr_t>;
    std::vector<range> _v;
    range _last{1, 0};
};

// OSv runs kernel code on the application's stacks with interrupts off, where a
// page fault is not allowed.  So the stack of a running thread must never be
// copy-on-write in its own address space.
struct clone_ranges {
    range_set shared;
    // The data of the filesystem drivers.
    range_set drivers;
    // The stacks of the parent's other threads.
    range_set stacks;
    // The stack of the thread that clones.  The child gets a copy at the same
    // addresses, for its first thread to run on.
    range_set own_stack;
};

// Copy a page table of the parent, with all tables below it.  @va is the first
// address that it covers.  The caller holds the vma lock for write, and has to
// flush the TLBs.
template<int N>
static void clone_table(pt_element<N> *from, pt_element<N> *to, uintptr_t va,
                        clone_ranges &ranges, unsigned first = 0,
                        unsigned end = pte_per_page)
{
    for (unsigned i = first; i < end; i++) {
        if (from[i].empty()) {
            continue;
        }
        if (from[i].large()) {
            // Each 4 KiB page is copied by itself later.
            split_large_page(hw_ptep<N>::force(&from[i]));
            assert(!from[i].large());
        }
        void *table = memory::alloc_page();
        memset(table, 0, page_size);
        clone_table<N - 1>(phys_cast<pt_element<N - 1>>(from[i].next_pt_addr()),
                           static_cast<pt_element<N - 1> *>(table),
                           va + i * page_size_level(N), ranges);
        to[i] = from[i];
        to[i].set_addr(virt_to_phys(table), false);
    }
}

template<>
void clone_table<0>(pt_element<0> *from, pt_element<0> *to, uintptr_t va,
                    clone_ranges &ranges, unsigned first, unsigned end)
{
    for (unsigned i = first; i < end; i++, va += page_size) {
        pt_element<0> pte = from[i];
        if (pte.empty() || pte.sw_bit(pte_pagecache)) {
            // The page cache learns of the child's PTE after the walk.
            to[i] = pte;
        } else if (ranges.own_stack.contains(va)) {
            void *page = memory::alloc_page();
            memcpy(page, phys_to_virt(pte.addr()), page_size);
            to[i] = pte_mark_cow(pte, false);
            to[i].set_writable(true);
            to[i].set_sw_bit(pte_shared, false);
            to[i].set_addr(virt_to_phys(page), false);
        } else if (ranges.drivers.contains(va)) {
            // Never freed, so not counted.
            pte.set_sw_bit(pte_shared, true);
            to[i] = pte;
        } else {
            if (pte_is_private(pte)) {
                cow_get(pte.addr());
            }
            if (!ranges.shared.contains(va)) {
                // This includes pages that are read-only now.  If mprotect()
                // makes one writable later, it must still be copied first.
                pte = pte_mark_cow(pte, true);
                if (!ranges.stacks.contains(va)) {
                    from[i] = pte;
                }
            }
            // The side that changed a page writes it to the file.
            pte.set_dirty(false);
            to[i] = pte;
        }
    }
}

// Call @f(address, ptep) for each 4 KiB page that @as maps in @v.
template<typename F>
static void for_each_page(address_space *as, const vma &v, F f)
{
    auto pml4 = phys_cast<pt_element<3>>(as->top->next_pt_addr());
    uintptr_t va = v.start();
    while (va < v.end()) {
        void *p = reinterpret_cast<void*>(va);
        auto e3 = pml4[pt_index(p, 3)];
        auto e2 = e3.empty() ? make_empty_pte<2>()
            : phys_cast<pt_element<2>>(e3.next_pt_addr())[pt_index(p, 2)];
        auto e1 = e2.empty() ? make_empty_pte<1>()
            : phys_cast<pt_element<1>>(e2.next_pt_addr())[pt_index(p, 1)];
        if (e1.empty() || e1.large()) {
            auto size = page_size_level(e3.empty() ? 3 : e2.empty() ? 2 : 1);
            va = align_down(va, size) + size;
            continue;
        }
        auto pte = &phys_cast<pt_element<0>>(e1.next_pt_addr())[pt_index(p, 0)];
        if (!pte->empty()) {
            f(va, hw_ptep<0>::force(pte));
        }
        va += page_size;
    }
}

// Hand the PTEs of @as that map pages of the page cache to @op, which is
// pagecache::inherit_mappings() or pagecache::release_mappings().
static void for_pagecache_pages(address_space *as,
        void (*op)(dev_t, ino_t, const off_t *, hw_ptep<0> *, unsigned))
{
    std::vector<off_t> offsets;
    std::vector<hw_ptep<0>> pteps;
    for (auto &v : *as->vmas) {
        auto fv = dynamic_cast<file_vma *>(&v);
        if (!fv) {
            continue;
        }
        offsets.clear();
        pteps.clear();
        for_each_page(as, v, [&] (uintptr_t va, hw_ptep<0> ptep) {
            if (ptep.read().sw_bit(pte_pagecache)) {
                offsets.push_back(fv->offset() + (va - v.start()));
                pteps.push_back(ptep);
            }
        });
        if (!pteps.empty()) {
            op(fv->file_dev_id(), fv->file_inode(), offsets.data(), pteps.data(),
               pteps.size());
        }
    }
}

// A MAP_SHARED mapping of a file that the page cache doesn't handle (see
// vfs_file::mmap()).  Only the PTEs know its pages.
static file_vma *uncached_shared_file(vma &v)
{
    return v.has_flags(mmap_shared) && dynamic_cast<map_file_page_read *>(v.page_ops())
        ? static_cast<file_vma *>(&v) : nullptr;
}

// What the first clone needs.
static void prepare_for_clones()
{
    static mutex lock;
    SCOPE_LOCK(lock);
    if (cow_mappers.load(std::memory_order_relaxed)) {
        return;
    }
    // A clone copies the kernel's top-level entries.  The ones for memory that
    // malloc() maps page by page are created on demand, and the clones that
    // exist by then would not have them, so create them all now.  They stay.
    auto top = phys_cast<pt_element<3>>(kernel_as.top->next_pt_addr());
    for (auto va = debug_mem_area_base; va < large_malloc_area_end; va += page_size_level(3)) {
        auto entry = hw_ptep<3>::force(&top[pt_index(reinterpret_cast<void *>(va), 3)]);
        if (entry.read().empty()) {
            allocate_intermediate_level(entry);
        }
    }
    cow_mappers_size = phys_mem_end >> page_size_shift;
    cow_mappers.store(new std::atomic<uint32_t>[cow_mappers_size](), std::memory_order_release);
}

address_space *clone_address_space()
{
    prepare_for_clones();
    auto parent = current_address_space();
    auto from = phys_cast<pt_element<3>>(parent->top->next_pt_addr());
    void *table = memory::alloc_page();
    memset(table, 0, page_size);
    auto to = static_cast<pt_element<3> *>(table);
    std::copy(from, from + pml4_app_first, to);
    std::copy(from + pml4_app_last + 1, from + pte_per_page, to + pml4_app_last + 1);
    auto child = new address_space(virt_to_phys(table));
    // Before the page tables are copied: these objects are complete.
    child->elf_loads = std::min(parent->elf_loads, elf::completed_loads());

    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(parent->vmas_mutex->for_write()) {
        clone_ranges ranges;
        for (auto &v : *parent->vmas) {
            if (v.start() == v.end()) {
                continue;   // an edge marker, which the child has already
            }
            auto fv = dynamic_cast<file_vma *>(&v);
            if (uncached_shared_file(v)) {
                // A page that is first touched after this could not be found
                // by the other side, so touch all of them now.
                auto size = align_up(::size(fv->file()), page_size);
                if (size > fv->offset()) {
                    populate_vma(&v, v.addr(), std::min(v.size(), size - fv->offset()));
                }
            }
            if (v.has_flags(mmap_driver)) {
                ranges.drivers.add(v.start(), v.end());
            } else if (v.has_flags(mmap_shared)) {
                ranges.shared.add(v.start(), v.end());
            } else if (v.has_flags(mmap_stack)) {
                ranges.stacks.add(v.start(), v.end());
            }
            addr_range r(v.start(), v.end());
            vma *copy = fv ? fv->file()->mmap(r, v.flags(), v.perm(), fv->offset()).release()
                           : static_cast<vma *>(new anon_vma(r, v.perm(), v.flags()));
            child->vmas->insert(*copy);
            child->ranges->insert(vma_range(copy));
        }
        sched::with_all_threads([&] (sched::thread &t) {
            // Another address space can have other memory at these addresses.
            auto stack = t.get_running_stack_info();
            if (stack.begin && t.address_space() == parent) {
                auto start = reinterpret_cast<uintptr_t>(stack.begin);
                (&t == sched::thread::current() ? ranges.own_stack : ranges.stacks)
                    .add(start, start + stack.size);
            }
        });
        ranges.shared.sort();
        ranges.drivers.sort();
        ranges.stacks.sort();
        clone_table<3>(from, to, 0, ranges, pml4_app_first, pml4_app_last + 1);
        // Before another thread can take the lock, resolve a write fault, and
        // give the parent a new frame, no CPU may write the old one any more.  A
        // CPU that flushes later runs its idle thread, which doesn't write here.
        // Nor does an interrupt there, but only because the timers of threads
        // that don't run are off the CPU's list (see cpu::park_timers()).
        flush_tlb_all();
    }
    for_pagecache_pages(child, pagecache::inherit_mappings);
    return child;
}

// Free a page table, with all tables below it and the frames that no other
// address space maps.
template<int N>
static void free_table(pt_element<N> *table, unsigned first = 0,
                       unsigned end = pte_per_page)
{
    for (unsigned i = first; i < end; i++) {
        auto e = table[i];
        if (e.empty()) {
            continue;
        }
        if (!e.large()) {
            free_table<N - 1>(phys_cast<pt_element<N - 1>>(e.next_pt_addr()));
        } else if (!e.sw_bit(pte_shared)) {
            // The clone split those of the parent, so this one is not shared.
            memory::free_huge_page(phys_to_virt(e.addr()), page_size_level(N));
        }
    }
    memory::free_page(table);
}

template<>
void free_table<0>(pt_element<0> *table, unsigned first, unsigned end)
{
    for (unsigned i = first; i < end; i++) {
        auto e = table[i];
        if (!e.empty() && pte_is_private(e) && !cow_put(e)) {
            memory::free_page(phys_to_virt(e.addr()));
        }
    }
    memory::free_page(table);
}

// What munmap() does for a mapping without the page cache: write the pages that
// this address space changed to the file.
static void write_back(address_space *as, file_vma &v)
{
    auto file = v.file();
    off_t size = ::size(file);
    for_each_page(as, v, [&] (uintptr_t va, hw_ptep<0> ptep) {
        auto pte = ptep.read();
        off_t offset = v.offset() + (va - v.start());
        if (pte.dirty() && offset < size) {
            size_t len = std::min<off_t>(page_size, size - offset);
            iovec iov{phys_to_virt(pte.addr()), len};
            uio data{&iov, 1, offset, ssize_t(len), UIO_WRITE};
            file->write(&data, FOF_OFFSET);
        }
    });
}

static void destroy_address_space(address_space *as)
{
    for_pagecache_pages(as, pagecache::release_mappings);
    for (auto &v : *as->vmas) {
        if (auto fv = uncached_shared_file(v)) {
            write_back(as, *fv);
        }
    }
    free_table<3>(phys_cast<pt_element<3>>(as->top->next_pt_addr()),
                  pml4_app_first, pml4_app_last + 1);
    as->vmas->clear_and_dispose([] (vma *v) { delete v; });
    delete as;
}

void as_hold(address_space *as)
{
    if (as != &kernel_as) {
        as->users.fetch_add(1, std::memory_order_relaxed);
    }
}

void as_release(address_space *as)
{
    if (as != &kernel_as && as->users.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        assert(as != current_address_space());
        destroy_address_space(as);
    }
}

// A thread is about to run on [start, start + size), memory that an earlier
// clone can have made copy-on-write.
void prepare_stack(void *start, size_t size)
{
    if (!cow_mappers.load(std::memory_order_acquire)) {
        return;
    }
    auto va = align_down(reinterpret_cast<uintptr_t>(start), page_size);
    auto end = reinterpret_cast<uintptr_t>(start) + size;
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());
    for (; va < end; va += page_size) {
        unsigned i;
        auto pt = walk_to_leaf(va, i);
        if (pt && !pt[i].empty() && pte_is_cow(pt[i]) && !pt[i].sw_bit(pte_pagecache)) {
            copy_cow_page(va);
        }
    }
}
#endif

// Is the whole [start, end) range free of any vma?  Caller must hold
// vma_list_mutex for read or write.
static bool range_is_free(uintptr_t start, uintptr_t end)
{
    auto range = find_intersecting_vmas(addr_range(start, end));
    return range.first == range.second;
}

// Snapshot of the source mapping taken under the vma lock so the rest of
// mremap() can operate through the public (self-locking) primitives without
// holding vma_list_mutex across nested locking calls.
struct mremap_src {
    bool ok;          // false => source is not a single, fully-mapped vma
    unsigned perm;
    unsigned flags;
    bool is_file;
    bool tail_free;   // region immediately after the source is unmapped
    fileref file;
    f_offset offset;
};

static mremap_src inspect_mremap_src(uintptr_t start, size_t size, size_t grow)
{
    mremap_src s{};
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_read());
    auto i = find_intersecting_vma(start);
    if (i == cur_vma_list().end() ||
        i->start() > start || i->end() < start + size) {
        s.ok = false;
        return s;
    }
    s.ok = true;
    s.perm = i->perm();
    s.flags = i->flags();
    auto* fvma = dynamic_cast<file_vma*>(&*i);
    s.is_file = fvma != nullptr;
    if (fvma) {
        s.file = fvma->file();
        // offset() is the file offset of the vma's *start*; when start lies in
        // the middle of the vma the source page's offset is shifted by the
        // in-vma distance, otherwise a sub-range remap would re-derive the
        // wrong file bytes.
        s.offset = fvma->offset() + (start - i->start());
    }
    uintptr_t end = start + size;
    s.tail_free = (i->end() == end) && range_is_free(end, end + grow);
    return s;
}

// mremap(2): resize (and possibly move) an existing mapping.  Returns the new
// address on success, or MAP_FAILED with errno set.  Only a single, wholly
// mapped source vma is supported (Linux requires the old range to fall in one
// mapping too); a range spanning several vmas or a hole yields EFAULT.
//
// TODO: anon and file-backed mappings are handled; the move path preserves
// the mapping type/perm/flags (file offset for file vmas).  MREMAP_FIXED is not
// supported yet (returns EINVAL) -- add when a real caller needs it.
void* mremap(void* old_addr, size_t old_size, size_t new_size, unsigned flags)
{
    auto old_start = reinterpret_cast<uintptr_t>(old_addr);
    // Reject sizes that overflow when page-aligned, or an address range that
    // wraps, before any arithmetic uses them (align_up can wrap near SIZE_MAX,
    // which would make later range checks misjudge the source as mapped).
    if (old_size > SIZE_MAX - page_size || new_size > SIZE_MAX - page_size) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    old_size = align_up(old_size, page_size);
    new_size = align_up(new_size, page_size);
    if (old_start > SIZE_MAX - old_size || old_start > SIZE_MAX - new_size) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    if (new_size == 0 || (flags & MREMAP_FIXED)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    // old_size == 0 is only meaningful on Linux for creating a fresh mirror of
    // a shareable mapping; we do not implement that, and a zero old_size would
    // otherwise "grow" from nothing or munmap a zero-length tail.  Reject it.
    if (old_size == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    size_t grow = new_size > old_size ? new_size - old_size : 0;
    auto src = inspect_mremap_src(old_start, old_size, grow);
    if (!src.ok) {
        errno = EFAULT;
        return MAP_FAILED;
    }

    // Shrink or no-op: drop the tail in place, address is unchanged.
    if (new_size <= old_size) {
        if (new_size < old_size) {
            // The source range was verified wholly mapped above, so this cannot
            // fail with EINVAL; treat any error defensively as ENOMEM rather
            // than reporting a success that left the mapping unchanged.
            auto e = munmap(reinterpret_cast<void*>(old_start + new_size),
                            old_size - new_size);
            if (e.bad()) {
                e.to_libc();
                return MAP_FAILED;
            }
        }
        return old_addr;
    }

    // Grow.  Try to extend in place if the following region is free.
    uintptr_t old_end = old_start + old_size;
    if (src.tail_free) {
        unsigned f = (src.flags | mmap_fixed) & ~mmap_populate;
        // The tail_free result from inspect_mremap_src() was computed under a
        // read lock that has since been released; a concurrent mmap/stack
        // allocation could have taken [old_end, old_end+grow) since then.  A
        // plain mmap_fixed map would *evacuate* (destroy) whatever is now
        // there.  So re-verify the range is free while holding the write lock,
        // and only then insert the tail vma - atomically, so nothing can slip
        // in between the check and the map.  If it is no longer free, fall
        // through to the move path.
        bool grew = false;
        {
            PREVENT_STACK_PAGE_FAULT
            WITH_LOCK(cur_vma_list_mutex().for_write()) {
                if (range_is_free(old_end, old_end + grow)) {
                    addr_range tr(old_end, old_end + grow);
                    // Build the vma exactly as map_file()/map_anon() do (via
                    // the file's own mmap() for file-backed, so the correct
                    // page-ops are installed), then allocate() with
                    // search=false.  The range was verified free under this
                    // same write lock, so allocate evacuates nothing and no
                    // concurrent mapping can be clobbered.
                    mmu::vma* vma = src.is_file
                        ? src.file->mmap(tr, f | mmap_file, src.perm,
                                         src.offset + old_size).release()
                        : (mmu::vma*) new mmu::anon_vma(tr, src.perm, f);
                    allocate(vma, old_end, grow, false);
                    grew = true;
                }
            }
        }
        if (grew) {
            return old_addr;
        }
    }

    if (!(flags & MREMAP_MAYMOVE)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }

    // Move: allocate a fresh region of the new size, migrate the contents,
    // then unmap the old one.  Both mappings coexist briefly during the copy.
    // The new region goes wherever there is room, however the source was
    // placed: with mmap_fixed, map_anon(nullptr)/map_file(nullptr) would map
    // it at address 0.
    unsigned f = src.flags & ~(mmap_populate | mmap_fixed);
    if (src.is_file) {
        // A writable MAP_PRIVATE file mapping may hold COW-dirtied pages whose
        // modifications live only in this mapping's private copies.  Re-deriving
        // them from the file during the move would silently lose those writes,
        // and a naive populate+memcpy across the page-cache COW machinery
        // faults.  Until a correct private-dirty-page copy exists, refuse the
        // move rather than corrupt data.
        // TODO: copy private dirty pages across and drop this guard.
        if ((src.flags & mmap_shared) == 0 && (src.perm & perm_write)) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        // File-backed move: remap the file at the new address with the same
        // offset; the fault path re-attaches pages from the (shared) page
        // cache and serves the grown tail from the file / zero past EOF.
        void* n = map_file(nullptr, new_size, f, src.perm, src.file, src.offset);
        if (!n || n == MAP_FAILED) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
        munmap(old_addr, old_size);
        return n;
    }

    void* n = map_anon(nullptr, new_size, f | mmap_populate, src.perm);
    if (!n || n == MAP_FAILED) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    memcpy(n, old_addr, old_size);
    munmap(old_addr, old_size);
    return n;
}

bool is_linear_mapped(const void *addr, size_t size)
{
    if ((addr >= elf_start) && (addr + size <= elf_start + elf_size)) {
        return true;
    }
    return addr >= phys_mem && !in_large_malloc_area(addr);
}

// Checks if the entire given memory region is mmap()ed (in vma_list).
bool ismapped(const void *addr, size_t size)
{
    uintptr_t start = (uintptr_t) addr;
    uintptr_t end = start + size;

    auto range = find_intersecting_vmas(addr_range(start, end));
    for (auto p = range.first; p != range.second; ++p) {
        if (p->start() > start)
            return false;
        start = p->end();
        if (start >= end)
            return true;
    }
    return false;
}

// Checks if the entire given memory region is readable.
bool isreadable(void *addr, size_t size)
{
    char *end = align_up((char *)addr + size, mmu::page_size);
    char tmp;
    for (char *p = (char *)addr; p < end; p += mmu::page_size) {
        if (!safe_load(p, tmp))
            return false;
    }
    return true;
}

bool access_fault(vma& vma, unsigned int error_code)
{
    auto perm = vma.perm();
    if (mmu::is_page_fault_insn(error_code)) {
        return !(perm & perm_exec);
    }

    if (mmu::is_page_fault_write(error_code)) {
        return !(perm & perm_write);
    }

    return !(perm & perm_read);
}

TRACEPOINT(trace_mmu_vm_fault, "addr=%p, error_code=%x", uintptr_t, unsigned int);
TRACEPOINT(trace_mmu_vm_fault_sigsegv, "addr=%p, error_code=%x, %s", uintptr_t, unsigned int, const char*);
TRACEPOINT(trace_mmu_vm_fault_ret, "addr=%p, error_code=%x", uintptr_t, unsigned int);
#if CONF_lazy_stack
TRACEPOINT(trace_mmu_vm_stack_fault, "thread=%d, addr=%p, page_no=%d", unsigned int, uintptr_t, unsigned int);
#endif

static void vm_sigsegv(uintptr_t addr, int code, exception_frame* ef)
{
    void *pc = ef->get_pc();
    if (pc >= text_start && pc < text_end) {
        debug_ll("page fault outside application, addr: 0x%016lx\n", addr);
        dump_registers(ef);
        abort();
    }
    osv::handle_mmap_fault(addr, SIGSEGV, code, ef);
}

static void vm_sigbus(uintptr_t addr, exception_frame* ef)
{
    osv::handle_mmap_fault(addr, SIGBUS, BUS_ADRERR, ef);
}

#if CONF_fork
// Is this fault a write to a copy-on-write page, which the mapping allows?
// @v is the mapping of @addr.  A page outside every mapping, which only kernel
// code writes, is copied too.  A page of the page cache is not for us: the
// cache has to take the PTE off its record first, in pagecache::get().
static bool is_cow_write_fault(vma_list_type::iterator v, uintptr_t addr, exception_frame *ef)
{
    if (!is_page_fault_write(ef->get_error()) ||
            (v != cur_vma_list().end() && access_fault(*v, ef->get_error()))) {
        return false;
    }
    unsigned i;
    auto pt = walk_to_leaf(addr, i);
    return pt && !pt[i].empty() && pte_is_cow(pt[i]) && !pt[i].sw_bit(pte_pagecache);
}

static void handle_cow_write_fault(uintptr_t addr, exception_frame *ef)
{
    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(cur_vma_list_mutex().for_write()) {
        // If another thread was faster, the write doesn't fault again.
        if (is_cow_write_fault(find_intersecting_vma(addr), addr, ef)) {
            copy_cow_page(addr);
        }
    }
}
#endif

void vm_fault(uintptr_t addr, exception_frame* ef)
{
    trace_mmu_vm_fault(addr, ef->get_error());
    if (fast_sigsegv_check(addr, ef)) {
        // The page is mapped, but doesn't allow the access (or, on x64, a
        // reserved bit is set in its page table entry, a corrupt page table).
        vm_sigsegv(addr, SEGV_ACCERR, ef);
        trace_mmu_vm_fault_sigsegv(addr, ef->get_error(), "fast");
        return;
    }
#if CONF_lazy_stack
    auto stack = sched::thread::current()->get_stack_info();
    void *v_addr = reinterpret_cast<void*>(addr);
    if (v_addr >= stack.begin && v_addr < stack.begin + stack.size) {
        trace_mmu_vm_stack_fault(sched::thread::current()->id(), addr,
            ((u64)(stack.begin + stack.size - addr)) / 4096);
    }
#endif
    // The signal reports the faulting address itself, as on Linux.
    uintptr_t fault_addr = addr;
    addr = align_down(addr, mmu::page_size);
    WITH_LOCK(cur_vma_list_mutex().for_read()) {
        auto vma = find_intersecting_vma(addr);
#if CONF_fork
        // This has to be checked under the same lock as the call of
        // vma->fault() below.  For a private file mapping, that would replace
        // what the process wrote to a copy-on-write page by the file's bytes.
        if (is_cow_write_fault(vma, addr, ef)) {
            DROP_LOCK(cur_vma_list_mutex().for_read()) {
                handle_cow_write_fault(addr, ef);
            }
            trace_mmu_vm_fault_ret(addr, ef->get_error());
            return;
        }
#endif
        // find_intersecting_vma() can also return one of the empty markers
        // at the edges of the address space - the one at 0 for any address
        // in the first page - which maps nothing.
        bool mapped = vma != cur_vma_list().end() && addr < vma->end();
        if (!mapped || access_fault(*vma, ef->get_error())) {
            vm_sigsegv(fault_addr, mapped ? SEGV_ACCERR : SEGV_MAPERR, ef);
            trace_mmu_vm_fault_sigsegv(addr, ef->get_error(), "slow");
            return;
        }
        vma->fault(fault_addr, ef);
    }
    trace_mmu_vm_fault_ret(addr, ef->get_error());
}

vma::vma(addr_range range, unsigned perm, unsigned flags, bool map_dirty, page_allocator *page_ops)
    : _range(align_down(range.start(), mmu::page_size), align_up(range.end(), mmu::page_size))
    , _perm(perm)
    , _flags(flags)
    , _map_dirty(map_dirty)
    , _page_ops(page_ops)
{
}

vma::~vma()
{
}

void vma::set(uintptr_t start, uintptr_t end)
{
    _range = addr_range(align_down(start, mmu::page_size), align_up(end, mmu::page_size));
}

void vma::protect(unsigned perm)
{
    _perm = perm;
}

uintptr_t vma::start() const
{
    return _range.start();
}

uintptr_t vma::end() const
{
    return _range.end();
}

void* vma::addr() const
{
    return reinterpret_cast<void*>(_range.start());
}

uintptr_t vma::size() const
{
    return _range.end() - _range.start();
}

unsigned vma::perm() const
{
    return _perm;
}

unsigned vma::flags() const
{
    return _flags;
}

void vma::update_flags(unsigned flag)
{
    assert(cur_vma_list_mutex().wowned());
    _flags |= flag;
}

void vma::clear_flags(unsigned flag)
{
    assert(cur_vma_list_mutex().wowned());
    _flags &= ~flag;
}

bool vma::has_flags(unsigned flag)
{
    return _flags & flag;
}

template<typename T> ulong vma::operate_range(T mapper, void *addr, size_t size)
{
    return mmu::operate_range(mapper, reinterpret_cast<void*>(start()), addr, size);
}

template<typename T> ulong vma::operate_range(T mapper)
{
    void *addr = reinterpret_cast<void*>(start());
    return mmu::operate_range(mapper, addr, addr, size());
}

bool vma::map_dirty()
{
    return _map_dirty;
}

void vma::fault(uintptr_t addr, exception_frame *ef)
{
    addr = align_down(addr, page_size);
    auto hp_start = align_up(_range.start(), huge_page_size);
    auto hp_end = align_down(_range.end(), huge_page_size);
    size_t size;
    if (!has_flags(
#if CONF_memory_jvm_balloon
mmap_jvm_balloon|
#endif
mmap_small) && (hp_start <= addr && addr < hp_end)) {
        addr = align_down(addr, huge_page_size);
        size = huge_page_size;
    } else {
        size = page_size;
    }

#if CONF_memory_jvm_balloon
    auto total =
#endif
    populate_vma<account_opt::yes>(this, (void*)addr, size,
        mmu::is_page_fault_write(ef->get_error()));

#if CONF_memory_jvm_balloon
    if (_flags & mmap_jvm_heap) {
        memory::stats::on_jvm_heap_alloc(total);
    }
#endif
}

page_allocator* vma::page_ops()
{
    return _page_ops;
}

static uninitialized_anonymous_page_provider page_allocator_noinit;
static initialized_anonymous_page_provider page_allocator_init;
static page_allocator *page_allocator_noinitp = &page_allocator_noinit, *page_allocator_initp = &page_allocator_init;

anon_vma::anon_vma(addr_range range, unsigned perm, unsigned flags)
    : vma(range, perm, flags, true,
          (flags & mmap_huge)          ? page_allocator_huge_onlyp :
          (flags & mmap_uninitialized) ? page_allocator_noinitp    :
                                         page_allocator_initp)
{
}

void anon_vma::split(uintptr_t edge)
{
    if (edge <= _range.start() || edge >= _range.end()) {
        return;
    }
    vma* n = new anon_vma(addr_range(edge, _range.end()), _perm, _flags);
    set(_range.start(), edge);
    cur_vma_list().insert(*n);
    WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
        cur_vma_range_set().insert(vma_range(n));
    }
}

error anon_vma::sync(uintptr_t start, uintptr_t end)
{
    return no_error();
}

#if CONF_memory_jvm_balloon
// Balloon is backed by no pages, but in the case of partial copy, we may have
// to back some of the pages. For that and for that only, we initialize a page
// allocator. It is fine in this case to use the noinit allocator. Since this
// area was supposed to be holding the balloon object before, so the JVM will
// not count on it being initialized to any value.
jvm_balloon_vma::jvm_balloon_vma(unsigned char *jvm_addr, uintptr_t start,
                                 uintptr_t end, balloon_ptr b, unsigned perm, unsigned flags)
    : vma(addr_range(start, end), perm_rw, flags | mmap_jvm_balloon, true, page_allocator_noinitp),
      _balloon(b), _jvm_addr(jvm_addr),
      _real_perm(perm), _real_flags(flags & ~mmap_jvm_balloon), _real_size(end - start)
{
}

// IMPORTANT: This code assumes that opportunistic copying never happens during
// partial copying.  In general, this assumption is wrong. There is nothing
// that prevents the JVM from doing both at the same time from the same object.
// However, hotspot seems not to do it, which simplifies a lot our code.
//
// If that assumption fails to hold in some real life scenario (be it a hotspot
// corner case or another JVM), the assertion eff == _effective_jvm_addr will
// crash us and we will find it out.  If we need it, it is not impossible to
// handle this case: all we have to do is create a list of effective addresses
// and keep the partial counts independently.
//
// Explanation about partial copy:
//
// There are situations during which some Garbage Collectors will copy a large
// object in parallel, using various threads, each being responsible for a part
// of the object.
//
// If that happens, the simple balloon move algorithm will break. However,
// because offset 'x' in the source will always be copied to offset 'x' in the
// destination, we can still calculate the final destination object. This
// address is the _effective_jvm_addr in the code below.
//
// The problem is that we cannot open the new balloon yet. Since the JVM
// believes it is copying only a part of the object, the destination may (and
// usually will) contain valid objects, that need to be themselves moved
// somewhere else before we can install our object there.
//
// Also, we can't close the object fully when someone writes to it: because a
// part of the object is now already freed, the JVM may and will go ahead and
// copy another object to this location. To handle this case, we use the
// variable _partial_copy, which keeps track of how much data has being copied
// from this location to somewhere else. Because we know that the JVM has to
// copy the whole object, when that counter reaches the amount of bytes we
// expect in this vma, this means we can close this object (assuming no
// opportunistic copy)
//
// It is also possible that the region will be written to during partial copy.
// Although it is invalid to overwrite pieces of the object, it is perfectly
// valid to write to locations that were already copied from. This is handled
// in the fault handler itself, by mapping pages to the location that currently
// holds the balloon vma. At some point, we will create an anonymous vma in its
// place.
bool jvm_balloon_vma::add_partial(size_t partial, unsigned char *eff)
{
    if (_effective_jvm_addr) {
        assert(eff == _effective_jvm_addr);
    } else {
        _effective_jvm_addr= eff;
    }

    _partial_copy += partial;
    return _partial_copy == real_size();
}

void jvm_balloon_vma::split(uintptr_t edge)
{
    abort();
}

error jvm_balloon_vma::sync(uintptr_t start, uintptr_t end)
{
    return no_error();
}

void jvm_balloon_vma::fault(uintptr_t fault_addr, exception_frame *ef)
{
    if (memory::balloon_api && memory::balloon_api->fault(_balloon, ef, this)) {
        return;
    }
    // Can only reach this case if we are doing partial copies
    assert(_effective_jvm_addr);
    // FIXME : This will always use a small page, due to the flag check we have
    // in vma::fault. We can try to map the original worker with a huge page,
    // and try to see if we succeed. Using a huge page is harder than it seems,
    // because the JVM is not guaranteed to copy objects in huge page
    // increments - and it usually won't.  If we go ahead and map a huge page
    // subsequent copies *from* this location will not fault and we will lose
    // track of the partial copy count.
    vma::fault(fault_addr, ef);
}

jvm_balloon_vma::~jvm_balloon_vma()
{
    // it believes the objects are no longer valid. It could be the case
    // for a dangling mapping representing a balloon that was already moved
    // out.
    vma_list.erase(*this);
    WITH_LOCK(vma_range_set_mutex.for_write()) {
        vma_range_set.erase(vma_range(this));
    }
    assert(!(_real_flags & mmap_jvm_balloon));
    mmu::map_anon(addr(), size(), _real_flags, _real_perm);

    if (_effective_jvm_addr) {
        // Can't just use size(), because although rare, the source and destination can
        // have different alignments
        auto end = align_down(_effective_jvm_addr + memory::balloon_size, memory::balloon_alignment);
        auto s = end - align_up(_effective_jvm_addr, memory::balloon_alignment);
        mmu::map_jvm(_effective_jvm_addr, s, mmu::huge_page_size, _balloon);
    }
}

ulong map_jvm(unsigned char* jvm_addr, size_t size, size_t align, balloon_ptr b)
{
    auto addr = align_up(jvm_addr, align);
    auto start = reinterpret_cast<uintptr_t>(addr);

    vma* v;
    WITH_LOCK(vma_list_mutex.for_read()) {
        u64 a = reinterpret_cast<u64>(addr);
        v = &*find_intersecting_vma(a);

        // It has to be somewhere!
        assert(v != &*vma_list.end());
        assert(v->has_flags(mmap_jvm_heap) | v->has_flags(mmap_jvm_balloon));
        if (v->has_flags(mmap_jvm_balloon) && (v->addr() == addr)) {
            jvm_balloon_vma *j = static_cast<jvm_balloon_vma *>(&*v);
            if (&*j->_balloon != &*b) {
                j->_balloon = b;
            }
            return 0;
        }
    }

    auto* vma = new mmu::jvm_balloon_vma(jvm_addr, start, start + size, b, v->perm(), v->flags());

    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(vma_list_mutex.for_write()) {
        // This means that the mapping that we had before was a balloon mapping
        // that was laying around and wasn't updated to an anon mapping. If we
        // allow it to split it would significantly complicate our code, since
        // now the finishing code would have to deal with the case where the
        // bounds found in the vma are not the real bounds. We delete it right
        // away and avoid it altogether.
        auto range = find_intersecting_vmas(addr_range(start, start + size));

        for (auto i = range.first; i != range.second; ++i) {
            if (i->has_flags(mmap_jvm_balloon)) {
                jvm_balloon_vma *jvma = static_cast<jvm_balloon_vma *>(&*i);
                // If there is an effective address this means this is a
                // partial copy. We cannot close it here because the copy is
                // still ongoing. We can, though, assume that if we are
                // installing a new vma over a part of this region, that
                // particular part was already copied to in the original
                // balloon.
                //
                // FIXME: This is solvable by reducing the size of the vma and
                // keeping track of the original size. Still, we can't really
                // call the split code directly because that will delete the
                // vma and cause its termination
                if (jvma->effective_jvm_addr() != nullptr) {
                    auto end = start + size;
                    // Should have exited before the creation of the vma,
                    // just updating the balloon pointer.
                    assert(jvma->start() != start);
                    // Since we will change its position in the tree, for the sake of future
                    // lookups we need to reinsert it.
                    vma_list.erase(*jvma);
                    WITH_LOCK(vma_range_set_mutex.for_write()) {
                        vma_range_set.erase(vma_range(jvma));
                    }
                    if (jvma->start() < start) {
                        assert(jvma->partial() >= (jvma->end() - start));
                        jvma->set(jvma->start(), start);
                    } else {
                        assert(jvma->partial() >= (end - jvma->start()));
                        jvma->set(end, jvma->end());
                    }
                    vma_list.insert(*jvma);
                    WITH_LOCK(vma_range_set_mutex.for_write()) {
                        vma_range_set.insert(vma_range(jvma));
                    }
                } else {
                    // Note how v and jvma are different. This is because this one,
                    // we will delete.
                    auto& v = *i--;
                    vma_list.erase(v);
                    WITH_LOCK(vma_range_set_mutex.for_write()) {
                        vma_range_set.erase(vma_range(&v));
                    }
                    // Finish the move. In practice, it will temporarily remap an
                    // anon mapping here, but this should be rare. Let's not
                    // complicate the code to optimize it. There are no
                    // guarantees that we are talking about the same balloon If
                    // this is the old balloon
                    delete &v;
                }
            }
        }

        evacuate(start, start + size);
        vma_list.insert(*vma);
        WITH_LOCK(vma_range_set_mutex.for_write()) {
            vma_range_set.insert(vma_range(vma));
        }
        return vma->size();
    }
    return 0;
}
#endif

file_vma::file_vma(addr_range range, unsigned perm, unsigned flags, fileref file, f_offset offset, page_allocator* page_ops)
    : vma(range, perm, flags | mmap_small, !(flags & mmap_shared), page_ops)
    , _file(file)
    , _offset(offset)
{
    int err = validate_perm(perm);

    if (err != 0) {
        throw make_error(err);
    }

    struct stat st;
    err = _file->stat(&st);
    if (err != 0) {
        throw make_error(err);
    }

    _file_inode = st.st_ino;
    _file_dev_id = st.st_dev;
}

void file_vma::fault(uintptr_t addr, exception_frame *ef)
{
    // The signal reports the faulting address itself, as on Linux.
    uintptr_t fault_addr = addr;
    addr = align_down(addr, page_size);
    auto hp_start = align_up(_range.start(), huge_page_size);
    auto hp_end = align_down(_range.end(), huge_page_size);
    auto fsize = ::size(_file);
    if (offset(addr) >= fsize) {
        vm_sigbus(fault_addr, ef);
        return;
    }
    size_t size;
    if (!has_flags(mmap_small) && (hp_start <= addr && addr < hp_end) && offset(hp_end) < fsize) {
        addr = align_down(addr, huge_page_size);
        size = huge_page_size;
    } else {
        size = page_size;
    }

    populate_vma<account_opt::no>(this, (void*)addr, size,
            mmu::is_page_fault_write(ef->get_error()));
}

file_vma::~file_vma()
{
    delete _page_ops;
}

void file_vma::split(uintptr_t edge)
{
    if (edge <= _range.start() || edge >= _range.end()) {
        return;
    }
    auto off = offset(edge);
    vma *n = _file->mmap(addr_range(edge, _range.end()), _flags, _perm, off).release();
    set(_range.start(), edge);
    cur_vma_list().insert(*n);
    WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
        cur_vma_range_set().insert(vma_range(n));
    }
}

error file_vma::sync(uintptr_t start, uintptr_t end)
{
    if (!has_flags(mmap_shared))
        return make_error(ENOMEM);

    // Called when ZFS arc cache is not present.
    if (_page_ops && dynamic_cast<map_file_page_read *>(_page_ops)) {
        start = std::max(start, _range.start());
        end = std::min(end, _range.end());
        uintptr_t size = end - start;

        dirty_page_sync sync(_file.get(), _offset, ::size(_file));
        error err = no_error();
        try {
            if (operate_range(dirty_cleaner<dirty_page_sync, account_opt::yes>(sync), (void*)start, size) != 0) {
                err = make_error(sys_fsync(_file.get()));
            }
        } catch (error e) {
            err = e;
        }
        return err;
    }

    try {
        _file->sync(_offset + start - _range.start(), _offset + end - _range.start());
    } catch (error& err) {
        return err;
    }

    // A file that isn't in a filesystem, such as a shared-memory or io_uring
    // file, has nothing to fsync(); sys_fsync() would fail it with EINVAL.
    if (!_file->f_dentry) {
        return no_error();
    }
    return make_error(sys_fsync(_file.get()));
}

int file_vma::validate_perm(unsigned perm)
{
    // fail if mapping a file that is not opened for reading.
    if (!(_file->f_flags & FREAD)) {
        return EACCES;
    }
    if (perm & perm_write) {
        if (has_flags(mmap_shared) && !(_file->f_flags & FWRITE)) {
            return EACCES;
        }
    }
    // fail if prot asks for PROT_EXEC and the underlying FS was
    // mounted no-exec. A file that isn't in a filesystem (a shared-memory
    // object, an io_uring ring) has no dentry, and no mount to check.
    if (perm & perm_exec && _file->f_dentry &&
        (_file->f_dentry->d_mount->m_flags & MNT_NOEXEC)) {
        return EPERM;
    }
    return 0;
}

f_offset file_vma::offset(uintptr_t addr)
{
    return _offset + (addr - _range.start());
}

class shmat_vma : public file_vma {
public:
    shmat_vma(shm_file *f, addr_range range, unsigned perm, unsigned flags, off_t offset)
        : file_vma(range, perm, flags, f, offset, new map_file_page_mmap(f, offset, true))
        , _count(offset ? nullptr : &f->_attachments) {
        // Only the first part counts, if mprotect() splits the mapping.
        if (_count) {
            ++*_count;
        }
    }
    ~shmat_vma() {
        if (_count) {
            --*_count;
        }
    }
private:
    std::atomic<unsigned> *_count;
};

boost::intrusive_ptr<shm_file> shm_file::attached_at(const void *addr)
{
    SCOPE_LOCK(cur_vma_list_mutex().for_read());
    auto v = find_intersecting_vma(reinterpret_cast<uintptr_t>(addr));
    if (v == cur_vma_list().end() || v->addr() != addr || !v->has_flags(mmap_shmat)) {
        return nullptr;
    }
    return static_cast<shm_file *>(static_cast<file_vma &>(*v).file().get());
}

std::unique_ptr<file_vma> shm_file::mmap(addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    if (flags & mmap_shmat) {
        return std::unique_ptr<file_vma>(new shmat_vma(this, range, perm, flags, offset));
    }
    return map_file_mmap(this, range, flags, perm, offset);
}

void* shm_file::page(uintptr_t hp_off)
{
    void *addr;

    auto p = _pages.find(hp_off);
    if (p == _pages.end()) {
        addr = memory::alloc_huge_page(huge_page_size);
        if (!addr)
            throw make_error(ENOMEM);
        memset(addr, 0, huge_page_size);
        _pages.emplace(hp_off, addr);
    } else {
        addr = p->second;
    }

    return addr;
}

bool shm_file::map_page(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write, bool shared)
{
    uintptr_t hp_off = align_down(offset, huge_page_size);

    pte.set_sw_bit(pte_shared, true);
    return write_pte(static_cast<char*>(page(hp_off)) + offset - hp_off, ptep, pte);
}

bool shm_file::map_page(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write, bool shared)
{
    uintptr_t hp_off = align_down(offset, huge_page_size);

    assert(hp_off == offset);

    pte.set_sw_bit(pte_shared, true);
    return write_pte(static_cast<char*>(page(hp_off)) + offset - hp_off, ptep, pte);
}

bool shm_file::put_page(void *addr, uintptr_t offset, hw_ptep<0> ptep) {
    // Clear the PTE so the virtual mapping is removed. Return false so the
    // TLB gather does not free the physical page — shm_file::close() owns it.
    clear_pte(ptep);
    return false;
}
bool shm_file::put_page(void *addr, uintptr_t offset, hw_ptep<1> ptep) {
    clear_pte(ptep);
    return false;
}

#if CONF_fork
shared_anon_file::shared_anon_file()
    : special_file(FREAD | FWRITE, DTYPE_UNSPEC)
{
}

int shared_anon_file::stat(struct stat* buf)
{
    memset(buf, 0, sizeof(*buf));
    // No page is past the end, also after mremap() made the mapping larger.
    buf->st_size = std::numeric_limits<off_t>::max();
    return 0;
}

std::unique_ptr<file_vma> shared_anon_file::mmap(addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    auto v = map_file_mmap(this, range, flags, perm, offset);
    v->_flags = flags;   // without mmap_small
    return v;
}

// The zeroed page that @s points to.  Several threads can get here at once for
// the same slot, and then use the page of the first.
void *shared_anon_file::get_or_allocate(slot& s)
{
    void *p = s.load(std::memory_order_acquire);
    if (p) {
        return p;
    }
    void *fresh = memory::alloc_page();
    memset(fresh, 0, page_size);
    if (s.compare_exchange_strong(p, fresh, std::memory_order_acq_rel)) {
        return fresh;
    }
    memory::free_page(fresh);
    return p;
}

void *shared_anon_file::page(uintptr_t offset)
{
    uintptr_t n = offset >> page_size_shift;
    unsigned level = 0;
    while (n >> (pte_per_page_shift * (level + 1))) {
        level++;
    }
    assert(level < levels);
    slot *s = &_roots[level];
    do {
        auto node = static_cast<slot*>(get_or_allocate(*s));
        s = &node[(n >> (pte_per_page_shift * level)) % pte_per_page];
    } while (level--);
    return get_or_allocate(*s);
}

bool shared_anon_file::map_page(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write, bool shared)
{
    pte.set_sw_bit(pte_shared, true);
    return write_pte(page(offset), ptep, pte);
}

bool shared_anon_file::put_page(void *addr, uintptr_t offset, hw_ptep<0> ptep)
{
    clear_pte(ptep);
    return false;
}

void shared_anon_file::free_tree(void *node, unsigned level)
{
    for (unsigned i = 0; i < pte_per_page; i++) {
        void *p = static_cast<slot*>(node)[i].load(std::memory_order_relaxed);
        if (p && level) {
            free_tree(p, level - 1);
        } else if (p) {
            memory::free_page(p);
        }
    }
    memory::free_page(node);
}

int shared_anon_file::close()
{
    for (unsigned level = 0; level < levels; level++) {
        if (void *root = _roots[level].load(std::memory_order_acquire)) {
            free_tree(root, level);
        }
    }
    return 0;
}
#endif

// Give each shared-memory object its own inode number, so that two
// objects don't look like the same file to code that compares st_dev and
// st_ino (and in /proc/self/maps).
static std::atomic<ino_t> shm_next_ino{1};

shm_file::shm_file(size_t size, int flags)
    : special_file(flags, DTYPE_UNSPEC), _size(size), _ino(shm_next_ino++) {}

int shm_file::stat(struct stat* buf)
{
    memset(buf, 0, sizeof(*buf));
    buf->st_mode = S_IFREG;
    buf->st_uid = getuid();
    buf->st_ino = _ino;
    buf->st_size = _size;
    return 0;
}

int shm_file::truncate(off_t len)
{
    if (len < 0)
        return EINVAL;
    _size = (size_t)len;
    return 0;
}

int shm_file::close()
{
    for (auto& i : _pages) {
        memory::free_huge_page(i.second, huge_page_size);
    }
    _pages.clear();
    return 0;
}

linear_vma::linear_vma(void* virt, phys phys, size_t size, mattr mem_attr, const char* name) {
    _virt_addr = virt;
    _phys_addr = phys;
    _size = size;
    _mem_attr = mem_attr;
    _name = name;
}

linear_vma::~linear_vma() {
}

std::string sysfs_linear_maps() {
    std::string output;
    WITH_LOCK(linear_vma_set_mutex.for_read()) {
        for(auto *vma : linear_vma_set) {
            char mattr = vma->_mem_attr == mmu::mattr::normal ? 'n' : 'd';
            output += osv::sprintf("%18p %18p %12x rwxp %c %s\n",
                vma->_virt_addr, (void*)vma->_phys_addr, vma->_size, mattr, vma->_name.c_str());
        }
    }
    return output;
}

void linear_map(void* _virt, phys addr, size_t size, const char* name,
                size_t slop, mattr mem_attr)
{
    uintptr_t virt = reinterpret_cast<uintptr_t>(_virt);
    slop = std::min(slop, page_size_level(nr_page_sizes - 1));
    assert((virt & (slop - 1)) == (addr & (slop - 1)));
    linear_page_mapper phys_map(addr, size, mem_attr);
    map_range(virt, virt, size, phys_map, slop);
    auto _vma = new linear_vma(_virt, addr, size, mem_attr, name);
    WITH_LOCK(linear_vma_set_mutex.for_write()) {
       linear_vma_set.insert(_vma);
    }
    WITH_LOCK(vma_range_set_mutex.for_write()) {
       vma_range_set.insert(vma_range(_vma));
    }
}

void free_initial_memory_range(uintptr_t addr, size_t size)
{
    if (!size) {
        return;
    }
    // Most of the time the kernel code references memory using
    // virtual addresses. However some allocated system structures
    // like page tables use physical addresses.
    // For that reason we skip the very 1st page of physical memory
    // so that allocated memory areas NEVER map to physical address 0.
    if (!addr) {
        ++addr;
        --size;
    }
#if CONF_fork
    phys_mem_end = std::max(phys_mem_end, addr + size);
#endif
    memory::free_initial_memory_range(phys_cast<void>(addr), size);
}

error mprotect(const void *addr, size_t len, unsigned perm)
{
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());

    if (!ismapped(addr, len)) {
        return make_error(ENOMEM);
    }

    return protect(addr, len, perm);
}

error munmap(const void *addr, size_t length)
{
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());

    length = align_up(length, mmu::page_size);
    if (!ismapped(addr, length)) {
        return make_error(EINVAL);
    }
    sync(addr, length, 0);
    unmap(addr, length);
    return no_error();
}

error msync(const void* addr, size_t length, int flags)
{
    SCOPE_LOCK(cur_vma_list_mutex().for_read());

    if (!ismapped(addr, length)) {
        return make_error(ENOMEM);
    }
    return sync(addr, length, flags);
}

error mincore(const void *addr, size_t length, unsigned char *vec)
{
    char *end = align_up((char *)addr + length, page_size);
    char tmp;
    SCOPE_LOCK(cur_vma_list_mutex().for_read());
    if (!is_linear_mapped(addr, length) && !in_large_malloc_area(addr) &&
        !ismapped(addr, length)) {
        return make_error(ENOMEM);
    }
    for (char *p = (char *)addr; p < end; p += page_size) {
        if (safe_load(p, tmp)) {
            *vec++ = 0x01;
        } else {
            *vec++ = 0x00;
        }
    }
    return no_error();
}

std::string procfs_maps()
{
    std::string output;
    WITH_LOCK(cur_vma_list_mutex().for_read()) {
        for (auto& vma : cur_vma_list()) {
            // Skip the empty vmas that mark the edges of the list
            // (lower_vma_limit and upper_vma_limit): they aren't mappings,
            // and Linux never lists an empty range.
            if (vma.start() == vma.end()) {
                continue;
            }
            char read    = vma.perm() & perm_read  ? 'r' : '-';
            char write   = vma.perm() & perm_write ? 'w' : '-';
            char execute = vma.perm() & perm_exec  ? 'x' : '-';
            char priv    = vma.flags() & mmap_shared ? 's' : 'p';
            output += osv::sprintf("%lx-%lx %c%c%c%c ", vma.start(), vma.end(), read, write, execute, priv);
            if (vma.flags() & mmap_file) {
                const file_vma &f_vma = static_cast<file_vma&>(vma);
                unsigned dev_id_major = major(f_vma.file_dev_id());
                unsigned dev_id_minor = minor(f_vma.file_dev_id());
                // A file that isn't in a filesystem (a shared-memory
                // object, an io_uring ring) has no dentry, so no path.
                auto dentry = f_vma.file()->f_dentry.get();
                output += osv::sprintf("%08x %02x:%02x %ld %s\n", f_vma.offset(), dev_id_major, dev_id_minor, f_vma.file_inode(), dentry ? dentry_path(dentry).c_str() : "");
            } else {
                output += osv::sprintf("00000000 00:00 0\n");
            }
        }
    }
    return output;
}

}

extern "C" bool is_linear_mapped(const void *addr)
{
    return addr >= mmu::phys_mem && !mmu::in_large_malloc_area(addr);
}
