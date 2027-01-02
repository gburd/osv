/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef MMU_HH
#define MMU_HH

#include "fs/fs.hh"
#include <stdint.h>
#include <boost/intrusive/set.hpp>
#include <osv/types.h>
#include <functional>
#include <osv/error.h>
#include <osv/addr_range.hh>
#include <unordered_map>
#include <memory>
#include <osv/mmu-defs.hh>
#include <osv/align.hh>
#include <osv/trace.hh>
#include <osv/kernel_config_memory_debug.h>
#include <osv/kernel_config_memory_jvm_balloon.h>
#include <osv/kernel_config_fork.h>

struct exception_frame;
#if CONF_memory_jvm_balloon
class balloon;
typedef std::shared_ptr<balloon> balloon_ptr;
#endif

/**
 * MMU namespace
 */
namespace mmu {

// when we know it was dynamically allocated
inline phys virt_to_phys_dynamic_phys(void* virt)
{
    return static_cast<char*>(virt) - phys_mem;
}

constexpr inline unsigned pt_index(void *virt, unsigned level)
{
    return (reinterpret_cast<ulong>(virt) >> (page_size_shift + level * pte_per_page_shift)) & (pte_per_page - 1);
}

struct page_allocator;

struct linear_vma {
    void* _virt_addr;
    phys _phys_addr;
    size_t _size;
    mattr _mem_attr;
    std::string _name;

    linear_vma(void* virt, phys phys, size_t size, mattr mem_attr, const char* name);
    ~linear_vma();

    uintptr_t v_start() const { return reinterpret_cast<uintptr_t>(_virt_addr); }
    uintptr_t v_end() const { return reinterpret_cast<uintptr_t>(_virt_addr + _size); }
};

class vma {
public:
    vma(addr_range range, unsigned perm, unsigned flags, bool map_dirty, page_allocator *page_ops = nullptr);
    virtual ~vma();
    void set(uintptr_t start, uintptr_t end);
    void protect(unsigned perm);
    uintptr_t start() const;
    uintptr_t end() const;
    void* addr() const;
    uintptr_t size() const;
    unsigned perm() const;
    unsigned flags() const;
    // Handle a page fault at addr, the address that faulted (not aligned).
    virtual void fault(uintptr_t addr, exception_frame *ef);
    virtual void split(uintptr_t edge) = 0;
    virtual error sync(uintptr_t start, uintptr_t end) = 0;
    virtual int validate_perm(unsigned perm) { return 0; }
    virtual page_allocator* page_ops();
    void update_flags(unsigned flag);
    void clear_flags(unsigned flag);
    bool has_flags(unsigned flag);
    template<typename T> ulong operate_range(T mapper, void *start, size_t size);
    template<typename T> ulong operate_range(T mapper);
    bool map_dirty();
    class addr_compare;
protected:
    addr_range _range;
    unsigned _perm;
    unsigned _flags;
    bool _map_dirty;
    page_allocator *_page_ops;
public:
    boost::intrusive::set_member_hook<> _vma_list_hook;
};

struct vma_range {
    const void* _vma;
    bool _is_linear;

    vma_range(const linear_vma* v) {
       _vma = v;
       _is_linear = true;
    }

    vma_range(const vma* v) {
       _vma = v;
       _is_linear = false;
    }

    uintptr_t start() const {
       if (_is_linear) {
          return static_cast<const linear_vma*>(_vma)->v_start();
       } else {
          return static_cast<const vma*>(_vma)->start();
       }
    }

    uintptr_t end() const {
       if (_is_linear) {
          return static_cast<const linear_vma*>(_vma)->v_end();
       } else {
          return static_cast<const vma*>(_vma)->end();
       }
    }
};

class anon_vma : public vma {
public:
    anon_vma(addr_range range, unsigned perm, unsigned flags);
    virtual void split(uintptr_t edge) override;
    virtual error sync(uintptr_t start, uintptr_t end) override;
};

class file_vma : public vma {
public:
    file_vma(addr_range range, unsigned perm, unsigned flags, fileref file, f_offset offset, page_allocator *page_ops);
    ~file_vma();
    virtual void split(uintptr_t edge) override;
    virtual error sync(uintptr_t start, uintptr_t end) override;
    virtual int validate_perm(unsigned perm);
    virtual void fault(uintptr_t addr, exception_frame *ef) override;
    fileref file() const { return _file; }
    f_offset offset() const { return _offset; }
    u64 file_inode() const { return _file_inode; }
    dev_t file_dev_id() const { return _file_dev_id; }
private:
    friend class shared_anon_file;
    f_offset offset(uintptr_t addr);
    fileref _file;
    f_offset _offset;
    u64 _file_inode;
    dev_t _file_dev_id;
};

#if CONF_memory_jvm_balloon
ulong map_jvm(unsigned char* addr, size_t size, size_t align, balloon_ptr b);

class jvm_balloon_vma : public vma {
public:
    jvm_balloon_vma(unsigned char *jvm_addr, uintptr_t start, uintptr_t end, balloon_ptr b, unsigned perm, unsigned flags);
    virtual ~jvm_balloon_vma();
    virtual void split(uintptr_t edge) override;
    virtual error sync(uintptr_t start, uintptr_t end) override;
    virtual void fault(uintptr_t addr, exception_frame *ef) override;
    void detach_balloon();
    unsigned char *jvm_addr() { return _jvm_addr; }
    unsigned char *effective_jvm_addr() { return _effective_jvm_addr; }
    bool add_partial(size_t partial, unsigned char *eff);
    size_t partial() { return _partial_copy; }
    // Iff we have a partial, the size may be temporarily changed. We keep it in a different
    // variable so don't risk breaking any mmu core code that relies on the derived size()
    // being the same.
    uintptr_t real_size() const { return _real_size; }
    friend ulong map_jvm(unsigned char* jvm_addr, size_t size, size_t align, balloon_ptr b);
protected:
    balloon_ptr _balloon;
    unsigned char *_jvm_addr;
private:
    unsigned char *_effective_jvm_addr = nullptr;
    uintptr_t _partial_addr = 0;
    anon_vma *_partial_vma = nullptr;
    size_t _partial_copy = 0;
    unsigned _real_perm;
    unsigned _real_flags;
    uintptr_t _real_size;
};
#endif

#if CONF_fork
// The memory of one mmap(MAP_SHARED | MAP_ANONYMOUS).  The mappings of it hold
// the only references, so it goes with the last of them, in whatever address
// space that is.  A mapping knows its offset in the object, which makes
// munmap() of a part, mprotect(), and mremap() work as for a file.
//
// Pages are allocated when they are first touched.  They are found by offset,
// in trees of 512-way nodes: _roots[0] has the first 512 pages, _roots[1] the
// others of the first 512 * 512, and so on.  Lookups and inserts take no lock,
// since pages and nodes only go away with the object.  A fault maps all 512
// pages of a 2 MiB range, as for private memory.
class shared_anon_file final : public special_file {
public:
    shared_anon_file();
    virtual int stat(struct stat* buf) override;
    virtual int close() override;
    virtual std::unique_ptr<file_vma> mmap(addr_range range, unsigned flags, unsigned perm, off_t offset) override;
    virtual bool map_page(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write, bool shared) override;
    virtual bool map_page(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write, bool shared) override { return false; }
    virtual bool put_page(void *addr, uintptr_t offset, hw_ptep<0> ptep) override;
private:
    static constexpr unsigned levels = 4;   // 2^36 pages
    using slot = std::atomic<void*>;
    void *page(uintptr_t offset);
    static void *get_or_allocate(slot& s);
    static void free_tree(void *node, unsigned level);
    slot _roots[levels] = {};
};
#endif

class shm_file final : public special_file {
    size_t _size;
    ino_t _ino;
    std::unordered_map<uintptr_t, void*> _pages;
    void* page(uintptr_t hp_off);
public:
    shm_file(size_t size, int flags);
    virtual int stat(struct stat* buf) override;
    virtual int truncate(off_t len) override;
    virtual int close() override;
    virtual std::unique_ptr<file_vma> mmap(addr_range range, unsigned flags, unsigned perm, off_t offset) override;

    virtual bool map_page(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write, bool shared) override;
    virtual bool map_page(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write, bool shared) override;
    virtual bool put_page(void *addr, uintptr_t offset, hw_ptep<0> ptep) override;
    virtual bool put_page(void *addr, uintptr_t offset, hw_ptep<1> ptep) override;
    // How often shmat() attached this, counting each address space that has it.
    unsigned attachments() const { return _attachments; }
    // The object that shmat() attached at @addr in this address space, or null.
    static boost::intrusive_ptr<shm_file> attached_at(const void *addr);
private:
    friend class shmat_vma;
    std::atomic<unsigned> _attachments{0};
};

void* map_file(const void* addr, size_t size, unsigned flags, unsigned perm,
              fileref file, f_offset offset);
void* map_anon(const void* addr, size_t size, unsigned flags, unsigned perm);
void* mremap(void* old_addr, size_t old_size, size_t new_size, unsigned flags);

error munmap(const void* addr, size_t size);
error mprotect(const void *addr, size_t size, unsigned int perm);
error msync(const void* addr, size_t length, int flags);
error mincore(const void *addr, size_t length, unsigned char *vec);
bool is_linear_mapped(const void *addr, size_t size);
bool ismapped(const void *addr, size_t size);
bool isreadable(void *addr, size_t size);
std::unique_ptr<file_vma> default_file_mmap(file* file, addr_range range, unsigned flags, unsigned perm, off_t offset);
std::unique_ptr<file_vma> map_file_mmap(file* file, addr_range range, unsigned flags, unsigned perm, off_t offset);


template<int N>
inline bool pte_is_cow(pt_element<N> pte)
{
    return false;
}

template<>
inline bool pte_is_cow(pt_element<0> pte)
{
    return pte.sw_bit(pte_cow); // only 4k pages can be cow for now
}

static TRACEPOINT(trace_clear_pte, "ptep=%p, cow=%d, pte=%x", void*, bool, uint64_t);

template<int N>
__attribute__((always_inline)) // Necessary because of issue #1029
inline pt_element<N> clear_pte(hw_ptep<N> ptep)
{
    auto old = ptep.exchange(make_empty_pte<N>());
    trace_clear_pte(ptep.release(), pte_is_cow(old), old.addr());
    return old;
}

template<int N>
inline bool clear_accessed(hw_ptep<N> ptep)
{
    pt_element<N> pte = ptep.read();
    bool accessed = pte.accessed();
    if (accessed) {
        pt_element<N> clear = pte;
        clear.set_accessed(false);
        ptep.compare_exchange(pte, clear);
    }
    return accessed;
}

template<int N>
inline bool clear_dirty(hw_ptep<N> ptep)
{
    static_assert(pt_level_traits<N>::leaf_capable::value, "non leaf pte");
    pt_element<N> pte = ptep.read();
    bool dirty = pte.dirty();
    if (dirty) {
        pt_element<N> clear = pte;
        clear.set_dirty(false);
        ptep.compare_exchange(pte, clear);
    }
    return dirty;
}

template<int N>
inline pt_element<N> make_intermediate_pte(hw_ptep<N> ptep, phys addr)
{
    static_assert(pt_level_traits<N>::intermediate_capable::value, "level 0 pte cannot be intermediate");
    return make_pte<N>(addr, false);
}

template<int N>
inline pt_element<N> make_leaf_pte(hw_ptep<N> ptep, phys addr,
                                   unsigned perm = perm_rwx,
                                   mattr mem_attr = mattr_default)
{   
    static_assert(pt_level_traits<N>::leaf_capable::value, "non leaf pte");
    return make_pte<N>(addr, true, perm, mem_attr);
}

class virt_pte_visitor {
public:
    virtual void pte(pt_element<0>) = 0;
    virtual void pte(pt_element<1>) = 0;
};

void virt_visit_pte_rcu(uintptr_t virt, virt_pte_visitor& visitor);

template<int N>
inline bool write_pte(void *addr, hw_ptep<N> ptep, pt_element<N> old_pte, pt_element<N> new_pte)
{
    new_pte.mod_addr(virt_to_phys(addr));
    return ptep.compare_exchange(old_pte, new_pte);
}

template<int N>
inline bool write_pte(void *addr, hw_ptep<N> ptep, pt_element<N> pte)
{
    pte.mod_addr(virt_to_phys(addr));
    return ptep.compare_exchange(ptep.read(), pte);
}

pt_element<0> pte_mark_cow(pt_element<0> pte, bool cow);

template <typename OutputFunc>
inline
void virt_to_phys(void* vaddr, size_t len, OutputFunc out)
{
    // VMA-mapped pages (below phys_mem) and large malloc() blocks may be
    // physically non-contiguous; walk page-by-page to produce correct
    // scatter-gather segments.
    bool page_walk = (CONF_memory_debug && vaddr >= debug_base) ||
                     (static_cast<char*>(vaddr) < phys_mem) || in_large_malloc_area(vaddr);
    if (page_walk) {
        while (len) {
            auto next = std::min(align_down(vaddr + page_size, page_size), vaddr + len);
            size_t delta = static_cast<char*>(next) - static_cast<char*>(vaddr);
            out(virt_to_phys(vaddr), delta);
            vaddr = next;
            len -= delta;
        }
    } else {
        out(virt_to_phys(vaddr), len);
    }
}

void* phys_to_virt(phys pa);

template <typename T>
T* phys_cast(phys pa)
{
    return static_cast<T*>(phys_to_virt(pa));
}

inline
bool is_page_aligned(intptr_t addr)
{
    return !(addr & (page_size-1));
}

inline
bool is_page_aligned(void* addr)
{
    return is_page_aligned(reinterpret_cast<intptr_t>(addr));
}

// The mattr type is defined differently for each architecture
// and interpreted by the architecture-specific code, and has
// an architecture-specific meaning.
// Currently mem_attr is ignored on x86_64. For aarch64 specifics see
// definitions in arch/aarch64/arch-mmu.hh
void linear_map(void* virt, phys addr, size_t size, const char* name,
                size_t slop = mmu::page_size,
                mattr mem_attr = mmu::mattr_default);

void free_initial_memory_range(uintptr_t addr, size_t size);
void switch_to_runtime_page_tables();

void set_nr_page_sizes(unsigned nr);

void vpopulate(void* addr, size_t size);
void vdepopulate(void* addr, size_t size);
void vcleanup(void* addr, size_t size);

error  advise(void* addr, size_t size, int advice);

void vm_fault(uintptr_t addr, exception_frame* ef);

#if CONF_fork
// A page table and the mappings in it.  Each thread runs in one.  The kernel
// and the first application share one, called address space 0.
struct address_space;

address_space *kernel_address_space();
// The address space of the current thread.
address_space *current_address_space();

// The physical address of an address space's top-level page table.
phys pt_root_phys(address_space *as);

// Make a copy-on-write clone of the current address space.  MAP_SHARED memory
// and the data of the filesystem drivers stay shared.  The stacks of other
// threads are copied when the child writes to them, and until then show what
// those threads write.  The caller has to as_release() the clone.
address_space *clone_address_space();

// A clone goes, with its memory, when its last user releases it.  Every thread
// is a user of the address space it is in.  Address space 0 always stays.
void as_hold(address_space *as);
void as_release(address_space *as);

// What getpid() and getppid() return in @as.
struct process_ids { int pid, parent; };
process_ids &address_space_ids(address_space *as);

// The number of elf::completed_loads() when the current address space was
// cloned from address space 0, which itself has the largest number there is.
u64 visible_elf_loads();

// Keep a reference for as long as the current address space exists, or until
// as_drop(), with the pointer.
void as_keep(std::shared_ptr<void> p);
void as_drop(void *p);

// Load the page tables of @as on this CPU.  Preemption must be off.
void load_address_space(address_space *as);

// Make the stack of a new thread writable before the thread runs.  A clone that
// was made before the thread existed can have made it copy-on-write.
void prepare_stack(void *start, size_t size);

// Flush the entries for [va, va + len) of @as on every CPU that can hold any.
void flush_tlb_as(address_space *as, uintptr_t va, size_t len);

// Bit N is set while CPU N may hold TLB entries of @as.
std::atomic<u64> *as_cpu_mask(address_space *as);

// The context switch calls this on @cpu right before it loads the page tables
// of @as.
void note_as_loaded(address_space *as, unsigned cpu);
#endif

std::string procfs_maps();
std::string sysfs_linear_maps();

unsigned long all_vmas_size();

// Synchronize cpu data and instruction caches for specified area of virtual memory
void synchronize_cpu_caches(void *v, size_t size);
}

#endif /* MMU_HH */
