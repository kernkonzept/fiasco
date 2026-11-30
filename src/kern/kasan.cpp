INTERFACE:

/*
 * Kernel address sanitizer (KASAN), generic shadow-memory variant.
 *
 * With CONFIG_KASAN, the compiler instruments every memory access in the
 * kernel with a call to __asan_load<n>_noabort() / __asan_store<n>_noabort()
 * (outline mode, -fsanitize=kernel-address). Each 8-byte granule of kernel
 * memory has one shadow byte:
 *
 *   0         all 8 bytes may be accessed
 *   1..7      only the first n bytes may be accessed
 *   >= 0x80   no byte may be accessed, the value tells why (see Code)
 *
 * Only the kernel memory managed by Kmem_alloc is covered, all other
 * addresses (kernel image, MMIO, user memory, ...) are not checked. The
 * shadow is maintained by the kernel allocators: memory handed to the buddy
 * allocator is marked free, Kmem_alloc::alloc() and Slab_cache::alloc() make
 * the allocated object accessible and the rest of the buddy block or slab
 * entry a redzone (slab entries get an extra redzone of
 * Slab_cache::Redzone bytes), and the free functions mark it freed again.
 *
 * The free functions also check their arguments and report double frees,
 * pointers that are not the start of an allocated object, and (for
 * Kmem_alloc) a size that does not match the allocation; such frees are
 * skipped. Valid frees go into a quarantine first: freed memory stays
 * inaccessible for a while before it can be allocated again, so that
 * accesses after the free are detected even if the memory would have been
 * reused right away. Kmem_alloc keeps up to 1/32 of the kernel memory, each
 * slab cache up to 32 KiB in quarantine; both are flushed when memory runs
 * short. Unit-test kernels start without quarantine because the allocator
 * tests expect freed memory to be reused right away.
 *
 * The allocators themselves, the boot code, JDB and this file are not
 * instrumented (see NOKASAN in Modules.generic).
 */

#include "types.h"

class Kasan
{
public:
  /// Shadow values for inaccessible memory.
  enum Code : unsigned char
  {
    Slab_redzone = 0xf9, ///< Rest of a slab entry beyond the object size.
    Kmem_redzone = 0xfa, ///< Rest of a buddy block beyond the requested size.
    Kmem_freed   = 0xfb, ///< Freed with Kmem_alloc::free().
    Slab_free    = 0xfc, ///< Slab object that was never allocated.
    Slab_freed   = 0xfd, ///< Freed with Slab_cache::free().
    Kmem_free    = 0xfe, ///< Free memory of the buddy allocator.
  };
};

//---------------------------------------------------------------------------
INTERFACE[kasan]:

#include "global_data.h"

EXTENSION class Kasan
{
public:
  enum : unsigned
  {
    Granule_shift = 3,
    Granule = 1U << Granule_shift,
    Max_reports = 16,
  };

  /// Width of an address in hex digits, for printf.
  static constexpr int Addr_digits = 2 * sizeof(Address);

  static void poison(void const *addr, unsigned long size, Code code);
  static void unpoison(void const *addr, unsigned long size);

private:
  static Global_data<unsigned char *> _shadow;
  static Global_data<Address> _start;
  static Global_data<Address> _size;
  static Global_data<bool> _ready;
  static Global_data<Mword> _reporting;
  static Global_data<unsigned> _reports;
  static Global_data<bool> _quarantine;
};

//---------------------------------------------------------------------------
IMPLEMENTATION[!kasan]:

PUBLIC static inline
void
Kasan::poison(void const *, unsigned long, Code)
{}

PUBLIC static inline
void
Kasan::unpoison(void const *, unsigned long)
{}

//---------------------------------------------------------------------------
IMPLEMENTATION[kasan]:

#include <cstdio>
#include <cstring>
#include "atomic.h"

DEFINE_GLOBAL Global_data<unsigned char *> Kasan::_shadow;
DEFINE_GLOBAL Global_data<Address> Kasan::_start;
DEFINE_GLOBAL Global_data<Address> Kasan::_size;
DEFINE_GLOBAL Global_data<bool> Kasan::_ready;
DEFINE_GLOBAL Global_data<Mword> Kasan::_reporting;
DEFINE_GLOBAL Global_data<unsigned> Kasan::_reports;
DEFINE_GLOBAL Global_data<bool> Kasan::_quarantine;

/**
 * Whether freed memory goes into a quarantine before it is reused.
 */
PUBLIC static inline
bool
Kasan::quarantine()
{ return _quarantine; }

/**
 * Switch the quarantine on or off. Memory already in quarantine stays there
 * until the allocator flushes it.
 */
PUBLIC static inline
void
Kasan::quarantine(bool on)
{ _quarantine = on; }

/**
 * Bytes of shadow memory needed to cover `size` bytes.
 */
PUBLIC static inline
unsigned long
Kasan::shadow_size(unsigned long size)
{ return (size + Granule - 1) >> Granule_shift; }

/**
 * Start checking accesses to [start, start + size).
 *
 * \param shadow  Kernel-virtual address of shadow_size(size) bytes.
 *
 * Everything in the range is accessible initially.
 */
PUBLIC static
void
Kasan::init(void *shadow, Address start, unsigned long size)
{
  _shadow = static_cast<unsigned char *>(shadow);
  _start = start;
  _size = size;
  memset(shadow, 0, shadow_size(size));
  // The unit tests of the allocators expect freed memory to be reused right
  // away; test_kasan switches the quarantine on for its own checks.
  _quarantine = !TAG_ENABLED(unit_test);
  _ready = true;
  // Print the last address, the end wraps to 0 on ia32.
  printf("KASAN: checking %0*lx-%0*lx, %lu KiB shadow at %p\n",
         Addr_digits, start, Addr_digits, start + size - 1,
         shadow_size(size) >> 10, shadow);
}

PRIVATE static inline
bool
Kasan::covered(Address a)
{ return a - _start < _size; }

PRIVATE static inline
unsigned char *
Kasan::shadow_of(Address a)
{ return _shadow + ((a - _start) >> Granule_shift); }

/**
 * Mark [addr, addr + size) as inaccessible.
 *
 * Only granules that lie completely within the range are marked; `addr` is
 * expected to be granule-aligned.
 */
IMPLEMENT
void
Kasan::poison(void const *addr, unsigned long size, Code code)
{
  if (!_ready || !size)
    return;

  Address a = reinterpret_cast<Address>(addr);
  if (!covered(a) || !covered(a + size - 1))
    return;

  Address first = (a + Granule - 1) & ~Address{Granule - 1};
  Address end = (a + size) & ~Address{Granule - 1};
  if (first < end)
    memset(shadow_of(first), code, (end - first) >> Granule_shift);
}

/**
 * Mark [addr, addr + size) as accessible.
 */
IMPLEMENT
void
Kasan::unpoison(void const *addr, unsigned long size)
{
  if (!_ready || !size)
    return;

  Address a = reinterpret_cast<Address>(addr);
  if (!covered(a) || !covered(a + size - 1))
    return;

  Address first = a & ~Address{Granule - 1};
  Address end = a + size;
  Address full_end = end & ~Address{Granule - 1};
  if (first < full_end)
    memset(shadow_of(first), 0, (full_end - first) >> Granule_shift);
  if (end & (Granule - 1))
    *shadow_of(full_end) = end & (Granule - 1);
}

PRIVATE static
char const *
Kasan::describe(unsigned char code)
{
  switch (code)
    {
    case Slab_redzone: return "out-of-bounds (behind slab object)";
    case Kmem_redzone: return "out-of-bounds (behind Kmem_alloc block)";
    case Kmem_freed:   return "use-after-free (Kmem_alloc block)";
    case Slab_free:    return "access to never allocated slab object";
    case Slab_freed:   return "use-after-free (slab object)";
    case Kmem_free:    return "access to free kernel memory";
    default:           return code < Granule ? "out-of-bounds"
                                             : "invalid access";
    }
}

/**
 * Return the shadow byte of the first inaccessible byte of the access, or
 * 0 if the access is fine.
 */
PRIVATE static inline
unsigned char
Kasan::bad_access(Address a, unsigned long size)
{
  for (Address p = a; p < a + size;)
    {
      unsigned char s = *shadow_of(p);
      unsigned off = p & (Granule - 1);
      if (s == 0)
        {
          p = (p & ~Address{Granule - 1}) + Granule;
          continue;
        }

      if (s >= 0x80 || off >= s)
        return s >= 0x80 ? s : (s ? s : 1);

      ++p;
    }

  return 0;
}

/**
 * Start a report with the headline `what`.
 *
 * \retval false  Reports are suppressed or another CPU is reporting, do not
 *                print anything.
 */
PRIVATE static
bool
Kasan::report_start(char const *what)
{
  // Do not check the accesses of the reporting code (printf, console), and
  // let only one CPU report at a time.
  if (!cas<Mword>(&_reporting.unwrap(), 0, 1))
    return false;

  unsigned n = _reports;
  _reports = n + 1;
  if (n >= Max_reports)
    {
      write_now(&_reporting.unwrap(), Mword{0});
      return false;
    }

  printf("\n==================================================\n"
         "KASAN: %s\n", what);
  return true;
}

/**
 * Finish a report started with report_start(): dump the shadow around `a`.
 */
PRIVATE static
void
Kasan::report_end(Address a)
{
  printf("KASAN: shadow:");
  Address g = (a & ~Address{Granule - 1}) - 4 * Granule;
  for (unsigned i = 0; i < 9; ++i, g += Granule)
    if (covered(g))
      printf(g == (a & ~Address{Granule - 1}) ? " [%02x]" : " %02x",
             *shadow_of(g));
  printf("\n==================================================\n");
  if (_reports == Max_reports)
    printf("KASAN: further reports suppressed\n");

  write_now(&_reporting.unwrap(), Mword{0});
}

PRIVATE static
void
Kasan::report(Address a, unsigned long size, bool write, Address ip,
              unsigned char code)
{
  if (!report_start(describe(code)))
    return;

  printf("KASAN: %s of size %lu at %0*lx, ip %0*lx\n",
         write ? "write" : "read", size, Addr_digits, a, Addr_digits, ip);
  report_end(a);
}

/**
 * Report an invalid call of a free function.
 *
 * \param what  Kind of error, e.g. "double free (slab object)".
 * \param p     Pointer passed to the free function.
 * \param size  Size passed to the free function (0 if it has none).
 * \param ip    Caller of the free function.
 * \param allocated  Size of the allocation if `size` does not match it.
 */
PUBLIC static
void
Kasan::report_free(char const *what, void const *p, unsigned long size,
                   Address ip, unsigned long allocated = 0)
{
  Address a = reinterpret_cast<Address>(p);
  if (!report_start(what))
    return;

  printf("KASAN: free of %0*lx", Addr_digits, a);
  if (size)
    printf(", size %lu", size);
  if (allocated)
    printf(" (allocated block of %lu bytes)", allocated);
  printf(", ip %0*lx\n", Addr_digits, ip);
  report_end(a);
}

/**
 * Shadow byte of the granule containing `p`, 0 if `p` is not checked.
 */
PUBLIC static
unsigned char
Kasan::shadow(void const *p)
{
  Address a = reinterpret_cast<Address>(p);
  if (!_ready || !covered(a))
    return 0;
  return *shadow_of(a);
}

/**
 * Whether `p` lies in the memory checked by KASAN.
 */
PUBLIC static
bool
Kasan::checked(void const *p)
{ return _ready && covered(reinterpret_cast<Address>(p)); }

PUBLIC static
void
Kasan::check_access(Address a, unsigned long size, bool write, Address ip)
{
  if (!_ready || _reporting || !covered(a))
    return;

  if (unsigned char code = bad_access(a, size)) [[unlikely]]
    report(a, size, write, ip, code);
}

PUBLIC static
unsigned
Kasan::num_reports()
{ return _reports; }

// --------------------------------------------------------------------------
// Compiler interface (outline instrumentation)

#define KASAN_ACCESS(n)                                                     \
  extern "C" void __asan_load##n##_noabort(unsigned long addr);             \
  extern "C" void __asan_load##n##_noabort(unsigned long addr)              \
  {                                                                         \
    Kasan::check_access(addr, n, false,                                     \
                 reinterpret_cast<Address>(__builtin_return_address(0)));   \
  }                                                                         \
  extern "C" void __asan_store##n##_noabort(unsigned long addr);            \
  extern "C" void __asan_store##n##_noabort(unsigned long addr)             \
  {                                                                         \
    Kasan::check_access(addr, n, true,                                      \
                 reinterpret_cast<Address>(__builtin_return_address(0)));   \
  }

KASAN_ACCESS(1)
KASAN_ACCESS(2)
KASAN_ACCESS(4)
KASAN_ACCESS(8)
KASAN_ACCESS(16)

extern "C" void __asan_loadN_noabort(unsigned long addr, unsigned long size);
extern "C" void __asan_loadN_noabort(unsigned long addr, unsigned long size)
{
  Kasan::check_access(addr, size, false,
               reinterpret_cast<Address>(__builtin_return_address(0)));
}

extern "C" void __asan_storeN_noabort(unsigned long addr, unsigned long size);
extern "C" void __asan_storeN_noabort(unsigned long addr, unsigned long size)
{
  Kasan::check_access(addr, size, true,
               reinterpret_cast<Address>(__builtin_return_address(0)));
}

/// Called before noreturn functions; only relevant for stack checking.
extern "C" void __asan_handle_no_return();
extern "C" void __asan_handle_no_return()
{}

/// Initialization-order checking of global variables is not supported.
extern "C" void __asan_before_dynamic_init(char const *);
extern "C" void __asan_before_dynamic_init(char const *)
{}

extern "C" void __asan_after_dynamic_init();
extern "C" void __asan_after_dynamic_init()
{}
