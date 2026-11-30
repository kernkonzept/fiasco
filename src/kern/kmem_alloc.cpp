INTERFACE:

#include <auto_quota.h>
#include <cxx/slist>

#include "config.h"
#include "spin_lock.h"
#include "lock_guard.h"
#include "initcalls.h"
#include "mem_region.h"
#include "global_data.h"

class Buddy_alloc;
class Mem_region_map_base;
class Kip;
class Mem_desc;

template<typename Q> class Kmem_q_alloc;

class Kmem_alloc
{
  friend class Kmem_alloc_tester;

  using Free_regions_map = Mem_region_map<64>;

public:
  Kmem_alloc() FIASCO_INIT;
  typedef Buddy_alloc Alloc;

  Address to_phys(void *v) const;

private:
  /**
   * Validate free memory region.
   *
   * The default implementation will always return true. A platform can
   * override the method to constrain the allowed heap region.
   */
  static bool validate_free_region(Kip const *kip, unsigned long *start,
                                   unsigned long *end);

  typedef Spin_lock<> Lock;

  /**
   * Start address fixup of a memory descriptor.
   *
   * We use this for permanent memory allocation directly from the memory
   * descriptors. The start address of a memory descriptor needs to be fixed up
   * temporarily for the purpose of the kernel memory initialization.
   *
   * Since the memory descriptor cannot be altered directly, this structure
   * stores an updated value of the start address of a memory descriptor from
   * which some memory has been allocated.
   */
  struct Fixup
  {
    Mem_desc const *md;  /**< Memory descriptor to fixup. */
    unsigned long start; /**< Fixup start address. */
  };

  /**
   * Number of memory descriptor fixups.
   *
   * Most architectures need just one fixup. On x86, since we allocate the
   * freemap and the TSSs, we might potentially need two fixups.
   */
  enum : size_t { Nr_fixups = 2 };

  static Global_data<Fixup[Nr_fixups]> _fixups;
  static Global_data<Lock> lock;
  static Global_data<Alloc *> a;
  static Global_data<unsigned long> _orig_free;
  static Global_data<Kmem_alloc *> _alloc;
};

class Kmem_alloc_reaper : public cxx::S_list_item
{
  size_t (*_reap)(bool desperate);

private:
  typedef cxx::S_list_bss<Kmem_alloc_reaper> Reaper_list;
  static Global_data<Reaper_list> mem_reapers;
};

template<typename Q>
class Kmem_q_alloc
{
public:
  Kmem_q_alloc(Q *q, Kmem_alloc *a) : _a(a), _q(q) {}
  bool valid() const { return _a && _q; }
  void *alloc(Bytes size) const
  {
    Auto_quota<Q> q(_q, size);
    if (!q) [[unlikely]]
      return nullptr;

    void *b;
    if (!(b = _a->alloc(size))) [[unlikely]]
      return nullptr;

    q.release();
    return b;
  }

  void free(void *block, Bytes size) const
  {
    _a->free(size, block);
    _q->free(size);
  }

  template<typename V>
  Phys_mem_addr::Value to_phys(V v) const
  { return _a->to_phys(v); }

private:
  Kmem_alloc *_a;
  Q *_q;
};

IMPLEMENTATION:

#include "kasan.h"
#include <cassert>

#include "atomic.h"
#include "kip.h"
#include "koptions.h"
#include "mem_layout.h"
#include "mem_region.h"
#include "buddy_alloc.h"
#include "panic.h"
#include "static_init.h"
#include "warn.h"

static DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<Static_object<Kmem_alloc>> al;

static DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<Kmem_alloc::Alloc> _a;

DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<Kmem_alloc::Fixup[Kmem_alloc::Nr_fixups]> Kmem_alloc::_fixups;

DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<Kmem_alloc::Alloc *> Kmem_alloc::a(&_a);

DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<unsigned long> Kmem_alloc::_orig_free;

DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<Kmem_alloc::Lock> Kmem_alloc::lock;

DEFINE_GLOBAL_PRIO(BOOTSTRAP_INIT_PRIO)
Global_data<Kmem_alloc *> Kmem_alloc::_alloc;

/**
 * Allocate physical memory before the buddy allocator initialization.
 *
 * This method is used to permanently allocate the physical memory for the buddy
 * allocator freemap, for the TSSs on x86 and potentially other permanent kernel
 * structures. Since these structures are never freed, they do not have to
 * influence the run-time allocation.
 *
 * The memory is allocated directly from the memory descriptors which are fixed
 * up appropriately. If the allocation fails, the method panics.
 *
 * \note This method can be called only before the buddy allocator
 *       initialization.
 *
 * \param size       Size of the structure to allocate.
 * \param alignment  Alignment order of the structure to allocate (log2).
 *
 * \return Physical address of the allocated structure.
 */
PRIVATE static FIASCO_INIT
Address
Kmem_alloc::permanent_alloc(size_t size, Order alignment = Order(0))
{
  for (auto &md: Kip::k()->mem_descs_a())
    {
      if (md.type() != Mem_desc::Kernel_tmp)
        continue;

      unsigned long start = fixup_start(md);
      unsigned long span = fixup_size(md);

      if (span < size)
        continue;

      unsigned long start_aligned
        = cxx::ceil_lsb(start, cxx::int_value<Order>(alignment));
      unsigned long gap = start_aligned - start;

      if (gap >= span)
        continue;

      if (gap + size > span)
        continue;

      if (gap + size < span)
        set_fixup_start(md, start + gap + size);
      else
        {
          md.type(Mem_desc::Reserved);
          md.ext_type(Mem_desc::Reserved_heap);
        }

      return start_aligned;
    }

  panic("Unable to allocate %zu bytes of physical memory", size);
}

/**
 * Get memory descriptor start address with a fixup.
 *
 * \param md  Memory descriptor.
 *
 * \return Memory descriptor start address (potentially fixed up).
 */
PRIVATE static FIASCO_INIT
unsigned long
Kmem_alloc::fixup_start(Mem_desc const &md)
{
  assert(md.type() == Mem_desc::Kernel_tmp);

  /* Look for an existing fixup. */
  for (unsigned int i = 0; i < Nr_fixups; ++i)
    if (_fixups[i].md == &md)
      return _fixups[i].start;

  /* No fixup found, return original memory descriptor start. */
  return md.start();
}

/**
 * Set memory descriptor start address fixup.
 *
 * If there is no space to store the memory descriptor fixup, the method
 * panics.
 *
 * \param md     Memory descriptor.
 * \param start  Fixup value of the start address.
 */
PRIVATE static FIASCO_INIT
void
Kmem_alloc::set_fixup_start(Mem_desc const &md, unsigned long start)
{
  assert(md.type() == Mem_desc::Kernel_tmp);

  /* Look for an existing fixup to update. */
  for (unsigned int i = 0; i < Nr_fixups; ++i)
    {
      if (_fixups[i].md == &md)
        {
          _fixups[i].start = start;
          return;
        }

      /*
       * Fixups are never removed. Therefore if we encounter an unused fixup
       * slot, we can be sure that we have already examined all existing
       * fixups. We create a new fixup in that case.
       */
      if (_fixups[i].md == nullptr)
        {
          _fixups[i].md = &md;
          _fixups[i].start = start;
          return;
        }
    }

  panic("Insufficient number of kernel memory fixup slots");
}

/**
 * Get memory descriptor size with a fixup.
 *
 * \param md  Memory descriptor.
 *
 * \return Memory descriptor size (potentially fixed up).
 */
PRIVATE static FIASCO_INIT
unsigned long
Kmem_alloc::fixup_size(Mem_desc const &md)
{
  assert(md.type() == Mem_desc::Kernel_tmp);

  /* Look for an existing fixup. */
  for (unsigned int i = 0; i < Nr_fixups; ++i)
    if (_fixups[i].md == &md)
      return md.end() - _fixups[i].start + 1;

  /* No fixup found, return original memory descriptor size. */
  return md.size();
}

PUBLIC static inline NEEDS[<cassert>]
Kmem_alloc *
Kmem_alloc::allocator()
{
  assert (_alloc /* uninitialized use of Kmem_alloc */);
  return _alloc;
}

PUBLIC template<typename Q> static inline NEEDS[<cassert>]
Kmem_q_alloc<Q>
Kmem_alloc::q_allocator(Q *quota)
{
  assert (_alloc /* uninitialized use of Kmem_alloc */);
  return Kmem_q_alloc<Q>(quota, _alloc);
}

PROTECTED static
void
Kmem_alloc::allocator(Kmem_alloc *a)
{
  _alloc = a;
}

PUBLIC static FIASCO_INIT
void
Kmem_alloc::init()
{
  al.construct();
  Kmem_alloc::allocator(al);
}

PUBLIC static
bool
Kmem_alloc::ready()
{
  return _alloc != nullptr;
}

PUBLIC inline //NEEDS [Kmem_alloc::alloc]
void *
Kmem_alloc::alloc(Order o)
{
  return alloc(Bytes(1) << o);
}

PUBLIC inline //NEEDS [Kmem_alloc::free]
void
Kmem_alloc::free(Order o, void *p)
{
  free(Bytes(1) << o, p);
}

PUBLIC template<typename T> inline
T *
Kmem_alloc::alloc_array(unsigned elems)
{
  return new (this->alloc(Bytes(sizeof(T) * elems))) T[elems];
}

PUBLIC template<typename T> inline
void
Kmem_alloc::free_array(T *b, unsigned elems)
{
  for (unsigned i = 0; i < elems; ++i)
    b[i].~T();
  this->free(Bytes(sizeof(T) * elems), b);
}

/**
 * Size of the buddy block that holds an allocation of `sz` bytes.
 */
PRIVATE static inline
unsigned long
Kmem_alloc::block_size(unsigned long sz)
{
  unsigned long b = Alloc::Min_size;
  while (b < sz)
    b <<= 1;
  return b;
}

PUBLIC
void *
Kmem_alloc::alloc(Bytes size)
{
  const size_t sz = cxx::int_value<Bytes>(size);
  assert(sz >= 8 /* NEW INTERFACE PARANOIA */);
  void* ret;

  {
    auto guard = lock_guard(&lock);
    ret = a->alloc(sz);
  }

  if (!ret)
    {
      Kmem_alloc_reaper::morecore (/* desperate= */ true);

      auto guard = lock_guard(&lock);
      flush_quarantine_locked();
      ret = a->alloc(sz);
    }

  if (!ret) [[unlikely]]
    WARNX(Error, "Out of memory requesting 0x%lx bytes!\n",
          cxx::int_value<Bytes>(size));
  else
    kasan_alloc(ret, sz);

  return ret;
}

PUBLIC
void
Kmem_alloc::free(Bytes size, void *page)
{
  const size_t sz = cxx::int_value<Bytes>(size);
  assert(sz >= 8 /* NEW INTERFACE PARANOIA */);
  release(page, sz, reinterpret_cast<Address>(__builtin_return_address(0)));
}

IMPLEMENT_DEFAULT static inline NEEDS["mem_layout.h"]
Address
Kmem_alloc::to_phys(void *v) const
{
  return Mem_layout::pmem_to_phys(v);
}

IMPLEMENT_DEFAULT static inline
bool
Kmem_alloc::validate_free_region(Kip const *, unsigned long *, unsigned long *)
{ return true; }

/**
 * Create map entries for all regions which could be used for kernel memory.
 *
 * This is actually the difference quantity of memory used for kernel memory --
 * either Mem_desc::Conventional (Config::kmem_descs=false) or Mem_desc::Kmem
 * (Config::kmem_descs=true) and -- all unusable memory regions.
 *
 * \param kip        The KIP.
 * \param[out] map   The map containing the difference quantity of RAM to be
 *                   used for kernel memory and unusable memory regions.
 * \param alignment  The required kernel memory alignment.
 *
 * \returns  The amount of detected conventional memory in bytes. The amount of
 *           actually usable memory is smaller if any unusable region overlaps
 *           conventional memory.
 */
PRIVATE static FIASCO_INIT
unsigned long
Kmem_alloc::create_free_map(Kip const *kip, Mem_region_map_base *map,
                            unsigned long alignment = Config::PAGE_SIZE)
{
  unsigned long available_size = 0;

  for (auto const &md: kip->mem_descs_a())
    {
      if (!md.valid() || md.is_virtual())
        continue;

      unsigned long s = md.start();
      unsigned long e = md.end();

      switch (md.type())
        {
        case Mem_desc::Kmem:
          if (!Config::kmem_descs)
            break;
          [[fallthrough]];
        case Mem_desc::Conventional:
          s = (s + alignment - 1) & ~(alignment - 1);
          e = ((e + 1) & ~(alignment - 1)) - 1;
          if (e <= s)
            break;
          if (!validate_free_region(kip, &s, &e))
            break;
          if (md.type() == Mem_desc::Conventional)
            {
              available_size += e - s + 1;
              if (Config::kmem_descs)
                break;
            }
          if (!map->add(Mem_region(s, e)))
            panic("Kmem_alloc::create_free_map(): memory map too small");
          break;
        case Mem_desc::Reserved:
        case Mem_desc::Dedicated:
        case Mem_desc::Shared:
        case Mem_desc::Arch:
        case Mem_desc::Bootloader:
          s = s & ~(alignment - 1);
          e = ((e + alignment) & ~(alignment - 1)) - 1;
          if (!map->sub(Mem_region(s, e)))
            panic("Kmem_alloc::create_free_map(): memory map too small");
          break;
        default:
          break;
        }
    }

  return available_size;
}

PRIVATE static FIASCO_INIT
unsigned long
Kmem_alloc::determine_kmem_alloc_size(unsigned long available_size,
                                      unsigned long alignment = Config::PAGE_SIZE)
{
  // sanity check whether the KIP has been filled out, number is arbitrary
  if (available_size < 1 << 18)
    panic("Kmem_alloc: No kernel memory available (%ld)\n", available_size);

  unsigned long alloc_size = Koptions::o()->kmemsize << 10;
  if (!alloc_size)
    alloc_size = Config::kmem_size(available_size);

  alloc_size = (alloc_size + alignment - 1) & ~(alignment - 1);

  printf("Reserved %lu %ciB as kernel memory.\n",
         alloc_size >> 20 ?: alloc_size >> 10, alloc_size >> 20 ? 'M' : 'K');
  return alloc_size;
}

PRIVATE static FIASCO_INIT
void
Kmem_alloc::setup_kmem_from_kip_md_tmp(unsigned long freemap_size,
                                       Address min_addr_kern)
{
  enum { DebugKmemSetup = 0 };
  if constexpr (DebugKmemSetup)
    printf("Kmem_alloc: buddy freemap needs %lu bytes\n", freemap_size);

  Address freemap_addr = permanent_alloc(freemap_size);
  Address freemap_addr_kern = Mem_layout::phys_to_pmem(freemap_addr);

  // Strictly speaking this is not necessary but it also doesn't make sense to
  // initialize the lower boundary of the kernel memory at the buddy freemap.
  if (min_addr_kern == freemap_addr_kern)
    min_addr_kern += freemap_size;

  if constexpr (DebugKmemSetup)
    printf("Kmem_alloc: allocator base = %014lx\n",
           Kmem_alloc::Alloc::calc_base_addr(min_addr_kern));

  a->init(min_addr_kern);
  a->setup_free_map(reinterpret_cast<unsigned long *>(freemap_addr_kern),
                    freemap_size);

  // Add all KIP memory regions marked as "Kernel_tmp" to kernel memory.
  for (auto &md: Kip::k()->mem_descs_a())
    {
      if (md.type() != Mem_desc::Kernel_tmp)
        continue;

      unsigned long start = fixup_start(md);
      unsigned long size = fixup_size(md);
      Address kern = Mem_layout::phys_to_pmem(start);

      if constexpr (DebugKmemSetup)
        printf("  Kmem_alloc: block %014lx(%014lx) size=%lx\n",
               kern, start, size);
      else if (Config::kmem_descs)
        printf("  Reserved %lu %ciB at phys %014lx-%014lx\n",
               md.size() >> 20 ?: md.size() >> 10, md.size() >> 20 ? 'M' : 'K',
               md.start(), md.end());

      Kasan::poison(reinterpret_cast<void *>(kern), size, Kasan::Kmem_free);
      a->add_mem(reinterpret_cast<void *>(kern), size);
      md.type(Mem_desc::Reserved);
      md.ext_type(Mem_desc::Reserved_heap);
      _orig_free += size;
    }
}

PUBLIC template< typename Q >
inline
void *
Kmem_alloc::q_alloc(Q *quota, Order order)
{
  Auto_quota<Q> q(quota, order);
  if (!q) [[unlikely]]
    return nullptr;

  void *b = alloc(order);
  if (!b) [[unlikely]]
    return nullptr;

  q.release();
  return b;
}

PUBLIC template< typename Q >
inline
void *
Kmem_alloc::q_alloc(Q *quota, Bytes size)
{
  Auto_quota<Q> q(quota, size);
  if (!q) [[unlikely]]
    return nullptr;

  void *b;
  if (!(b = alloc(size))) [[unlikely]]
    return nullptr;

  q.release();
  return b;
}


PUBLIC inline NEEDS["mem_layout.h"]
void Kmem_alloc::free_phys(Order o, Address p)
{
  Address va = Mem_layout::phys_to_pmem(p);
  if (va != ~0UL)
    free(o, reinterpret_cast<void *>(va));
}

PUBLIC template< typename Q >
inline
void
Kmem_alloc::q_free_phys(Q *quota, Order order, Address obj)
{
  free_phys(order, obj);
  quota->free(Bytes(1) << order);
}

PUBLIC template< typename Q >
inline
void
Kmem_alloc::q_free(Q *quota, Order order, void *obj)
{
  free(order, obj);
  quota->free(Bytes(1) << order);
}

PUBLIC template< typename Q >
inline
void
Kmem_alloc::q_free(Q *quota, Bytes size, void *obj)
{
  free(size, obj);
  quota->free(size);
}

PUBLIC static inline
unsigned long
Kmem_alloc::orig_free()
{
  return _orig_free;
}


DEFINE_GLOBAL
Global_data<Kmem_alloc_reaper::Reaper_list> Kmem_alloc_reaper::mem_reapers;

PUBLIC inline NEEDS["atomic.h"]
Kmem_alloc_reaper::Kmem_alloc_reaper(size_t (*reap)(bool desperate))
: _reap(reap)
{
  mem_reapers->add(this, cas<cxx::S_list_item *>);
}

PUBLIC static
size_t
Kmem_alloc_reaper::morecore(bool desperate = false)
{
  size_t freed = 0;

  for (Reaper_list::Const_iterator reaper = mem_reapers->begin();
       reaper != mem_reapers->end(); ++reaper)
    freed += reaper->_reap(desperate);

  return freed;
}

//----------------------------------------------------------------------------
IMPLEMENTATION [debug || jdb_kmem_stats]:

PUBLIC
void
Kmem_alloc::debug_dump()
{
  a->dump();

  unsigned long free = a->avail();
  printf("Used %llu%%, %lu KiB out of %lu KiB of Kmem\n",
         100ULL * (_orig_free - free) / _orig_free,
         (_orig_free - free + 1023) / 1024, (_orig_free + 1023) / 1024);
}

//----------------------------------------------------------------------------
IMPLEMENTATION [!kasan]:

PRIVATE static inline
void
Kmem_alloc::init_kasan(Address, Address)
{}

PRIVATE static inline
void
Kmem_alloc::kasan_alloc(void *, size_t)
{}

PRIVATE static inline
void
Kmem_alloc::flush_quarantine_locked()
{}

PRIVATE static inline
void
Kmem_alloc::release(void *page, size_t sz, Address)
{
  auto guard = lock_guard(&lock);
  a->free(page, sz);
}

//----------------------------------------------------------------------------
INTERFACE [kasan]:

EXTENSION class Kmem_alloc
{
  /// Freed block in the quarantine; the link is kept in the block itself.
  struct Quarantined
  {
    Quarantined *next;
    unsigned long size;
  };

  /// The quarantine holds at most 1/2^Quarantine_shift of the kernel memory.
  enum : unsigned { Quarantine_shift = 5 };

  static Global_data<Address> _kasan_start;
  static Global_data<unsigned long> _kasan_size;
  static Global_data<unsigned char *> _kasan_orders;
  static Global_data<Quarantined *> _q_head;
  static Global_data<Quarantined *> _q_tail;
  static Global_data<unsigned long> _q_bytes;
  static Global_data<unsigned long> _q_limit;
};

//----------------------------------------------------------------------------
IMPLEMENTATION [kasan]:

#include <cstring>
#include "kasan.h"
#include "mem_layout.h"

DEFINE_GLOBAL Global_data<Address> Kmem_alloc::_kasan_start;
DEFINE_GLOBAL Global_data<unsigned long> Kmem_alloc::_kasan_size;
DEFINE_GLOBAL Global_data<unsigned char *> Kmem_alloc::_kasan_orders;
DEFINE_GLOBAL Global_data<Kmem_alloc::Quarantined *> Kmem_alloc::_q_head;
DEFINE_GLOBAL Global_data<Kmem_alloc::Quarantined *> Kmem_alloc::_q_tail;
DEFINE_GLOBAL Global_data<unsigned long> Kmem_alloc::_q_bytes;
DEFINE_GLOBAL Global_data<unsigned long> Kmem_alloc::_q_limit;

/**
 * Allocate the KASAN shadow for the kernel memory [start, end) and start
 * checking.
 *
 * Must be called after the kernel memory is mapped and before the buddy
 * allocator gets it: the shadow is taken from the kernel memory itself, so
 * it is reachable through the kernel memory mapping.
 */
PRIVATE static FIASCO_INIT
void
Kmem_alloc::init_kasan(Address start, Address end)
{
  unsigned long size = Kasan::shadow_size(end - start);
  size = (size + Config::PAGE_SIZE - 1) & ~(Config::PAGE_SIZE - 1);

  // Behind the shadow: one byte per smallest buddy block for the size of
  // allocated blocks. Both come from one allocation because the number of
  // memory descriptor fixups is limited, and the total is rounded up to
  // pages so that later permanent allocations (e.g., the buddy free map)
  // stay aligned.
  unsigned long orders = (end - start) / Alloc::Min_size + 1;
  unsigned long total = (size + orders + Config::PAGE_SIZE - 1)
                        & ~(Config::PAGE_SIZE - 1);
  Address shadow = permanent_alloc(total, Order(Config::PAGE_SHIFT));
  void *o = reinterpret_cast<void *>(Mem_layout::phys_to_pmem(shadow + size));
  memset(o, 0, orders);
  _kasan_orders = static_cast<unsigned char *>(o);
  _kasan_start = start;
  _kasan_size = end - start;
  _q_limit = (end - start) >> Quarantine_shift;

  Kasan::init(reinterpret_cast<void *>(Mem_layout::phys_to_pmem(shadow)),
              start, end - start);
}

/**
 * Size-table entry for a block starting at `p`, nullptr if `p` is not
 * covered.
 *
 * The entry holds the order (relative to Alloc::Min_size) plus one of the
 * allocated block starting at `p`, 0 if no allocated block starts there.
 */
PRIVATE static inline
unsigned char *
Kmem_alloc::kasan_order_slot(void const *p)
{
  Address offs = reinterpret_cast<Address>(p) - _kasan_start;
  if (!_kasan_orders || offs >= _kasan_size)
    return nullptr;
  return _kasan_orders + offs / Alloc::Min_size;
}

PRIVATE static inline
unsigned char
Kmem_alloc::kasan_order(unsigned long block)
{
  unsigned char o = 0;
  while ((Alloc::Min_size << o) < block)
    ++o;
  return o;
}

/**
 * Make a new allocation of `sz` bytes accessible, the rest of its block
 * becomes a redzone.
 */
PRIVATE static
void
Kmem_alloc::kasan_alloc(void *p, size_t sz)
{
  unsigned long bs = block_size(sz);
  Kasan::unpoison(p, sz);
  Kasan::poison(static_cast<char *>(p) + sz, bs - sz, Kasan::Kmem_redzone);
  if (unsigned char *o = kasan_order_slot(p))
    *o = kasan_order(bs) + 1;
}

/**
 * Free a block for real: the oldest block of the quarantine.
 */
PRIVATE static
void
Kmem_alloc::quarantine_pop_locked()
{
  Quarantined *q = _q_head;
  _q_head = q->next;
  if (!_q_head)
    _q_tail = nullptr;
  _q_bytes = _q_bytes - block_size(q->size);
  a->free(q, q->size);
}

/**
 * Free all blocks in the quarantine, e.g., because memory is short.
 */
PRIVATE static
void
Kmem_alloc::flush_quarantine_locked()
{
  while (_q_head)
    quarantine_pop_locked();
}

/**
 * Check a free of `sz` bytes at `page` and put the block into the
 * quarantine.
 *
 * Invalid frees (double free, a pointer that is not the start of an
 * allocated block, a size that does not match the allocated block) are
 * reported and the block is not freed. Valid blocks stay inaccessible in the
 * quarantine for a while before they are returned to the buddy allocator, so
 * that accesses after the free are detected also when the memory would
 * have been reused right away.
 */
PRIVATE static
void
Kmem_alloc::release(void *page, size_t sz, Address ip)
{
  unsigned long bs = block_size(sz);
  unsigned char *o = kasan_order_slot(page);
  if (!o)
    {
      auto guard = lock_guard(&lock);
      a->free(page, sz);
      return;
    }

  char const *err = nullptr;
  unsigned long allocated = 0;
  if (reinterpret_cast<Address>(page) & (bs - 1))
    err = "invalid free (not an allocated Kmem_alloc block)";
  else if (!*o)
    err = Kasan::shadow(page) == Kasan::Kmem_freed
          ? "double free (Kmem_alloc block)"
          : "invalid free (not an allocated Kmem_alloc block)";
  else if (*o != kasan_order(bs) + 1)
    {
      err = "free with wrong size (Kmem_alloc block)";
      allocated = Alloc::Min_size << (*o - 1);
    }

  if (err) [[unlikely]]
    {
      Kasan::report_free(err, page, sz, ip, allocated);
      return;
    }

  *o = 0;
  Kasan::poison(page, bs, Kasan::Kmem_freed);

  auto guard = lock_guard(&lock);
  if (!Kasan::quarantine())
    {
      a->free(page, sz);
      return;
    }

  Quarantined *q = static_cast<Quarantined *>(page);
  q->next = nullptr;
  q->size = sz;
  if (_q_tail)
    _q_tail->next = q;
  else
    _q_head = q;
  _q_tail = q;
  _q_bytes = _q_bytes + bs;

  while (_q_bytes > _q_limit)
    quarantine_pop_locked();
}
