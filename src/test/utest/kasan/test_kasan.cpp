/* SPDX-License-Identifier: GPL-2.0-only or License-Ref-kk-custom */

/**
 * Check that KASAN reports invalid accesses to slab objects and Kmem_alloc
 * blocks and invalid frees of them, does not report valid ones, and keeps
 * freed memory in quarantine.
 */

INTERFACE:

static char const __attribute__((unused)) *Kasan_group = "Kasan";

//---------------------------------------------------------------------------
IMPLEMENTATION:

#include "utest_fw.h"
#include "kasan.h"
#include "kmem_alloc.h"
#include "kmem_slab.h"

class Kasan_test
{
public:
  /// Read a byte; volatile so that the access is not optimized away.
  static void read(void const *p, unsigned long offset = 0)
  { (void)*(static_cast<char const volatile *>(p) + offset); }

  static void write(void *p, unsigned long offset = 0)
  { *(static_cast<char volatile *>(p) + offset) = 1; }

  /// Number of reports caused by `f`.
  template<typename F>
  static unsigned reports(F &&f)
  {
    unsigned before = Kasan::num_reports();
    f();
    return Kasan::num_reports() - before;
  }
};

extern "C" void
init_unittest()
{
  Utest_fw::tap_log->start();
  // Unit-test kernels start without quarantine, see Kasan::init().
  Kasan::quarantine(true);
  Kasan_test::test_slab();
  Kasan_test::test_kmem();
  Kasan_test::test_slab_free();
  Kasan_test::test_kmem_free();
  Utest_fw::tap_log->finish();
}

/**
 * Test slab allocation and de-allocation.
 */
PUBLIC static
void
Kasan_test::test_slab()
{
  Utest_fw::tap_log->new_test(Kasan_group, "slab",
                              "b01d9f38-4e97-49c0-9d5c-fdad7cff9559");

  // Not a multiple of the granule: the end of the object is detected also
  // without redzone (unit-test kernels).
  Kmem_slab slab(60, 4, "kasan_test");
  void *a = slab.alloc();
  void *b = slab.alloc();
  UTEST_TRUE(Utest::Assert, a && b, "Allocate slab objects");

  UTEST_EQ(Utest::Expect, 0U,
           reports([a] { write(a); read(a, 59); }),
           "Access to allocated object is not reported");
  UTEST_EQ(Utest::Expect, 1U, reports([a] { read(a, 60); }),
           "Access right behind the object is reported");

  slab.free(a);
  UTEST_EQ(Utest::Expect, 1U, reports([a] { read(a, 8); }),
           "Read of freed object is reported");
  UTEST_EQ(Utest::Expect, 1U, reports([a] { write(a, 16); }),
           "Write to freed object is reported");
  UTEST_EQ(Utest::Expect, 0U, reports([b] { read(b, 8); }),
           "Neighbouring allocated object is not reported");

  void *c = slab.alloc();
  UTEST_EQ(Utest::Expect, 0U, reports([c] { write(c, 8); }),
           "Reallocated object is accessible again");

  slab.free(b);
  slab.free(c);
}

/**
 * Test Kmem_alloc allocation and freeing.
 */
PUBLIC static
void
Kasan_test::test_kmem()
{
  Utest_fw::tap_log->new_test(Kasan_group, "kmem",
                              "4cea792d-049d-42a7-aee9-14c75de6bd24");

  auto *alloc = Kmem_alloc::allocator();
  void *p = alloc->alloc(Bytes(100));
  UTEST_TRUE(Utest::Assert, p, "Allocate Kmem block");

  UTEST_EQ(Utest::Expect, 0U, reports([p] { write(p); read(p, 99); }),
           "Access within the requested size is not reported");
  UTEST_EQ(Utest::Expect, 1U, reports([p] { read(p, 100); }),
           "Access right behind the requested size is reported");
  UTEST_EQ(Utest::Expect, 1U, reports([p] { write(p, 512); }),
           "Access to the rest of the buddy block is reported");

  alloc->free(Bytes(100), p);
  UTEST_EQ(Utest::Expect, 1U, reports([p] { read(p, 40); }),
           "Read of freed block is reported");
}

/**
 * Test slab freeing.
 */
PUBLIC static
void
Kasan_test::test_slab_free()
{
  Utest_fw::tap_log->new_test(Kasan_group, "slab_free",
                              "0f8a2124-b5d6-4213-92f6-089de567de80");

  Kmem_slab slab(40, 8, "kasan_test_free");
  void *a = slab.alloc();
  UTEST_TRUE(Utest::Assert, a, "Allocate slab object");

  UTEST_EQ(Utest::Expect, 0U, reports([&slab, a] { slab.free(a); }),
           "Valid free is not reported");
  UTEST_EQ(Utest::Expect, 1U, reports([&slab, a] { slab.free(a); }),
           "Double free is reported");

  void *objs[16];
  bool reused = false;
  for (void *&o: objs)
    {
      o = slab.alloc();
      reused |= o == a;
    }
  UTEST_FALSE(Utest::Expect, reused,
              "Freed object is not reused right away (quarantine)");

  void *b = objs[0];
  UTEST_EQ(Utest::Expect, 1U,
           reports([&slab, b] { slab.free(static_cast<char *>(b) + 8); }),
           "Free of a pointer into an object is reported");
  UTEST_EQ(Utest::Expect, 0U, reports([b] { write(b, 39); }),
           "Object stays allocated after an invalid free");

  for (void *o: objs)
    slab.free(o);
}

/**
 * Test Kmem_alloc freeing.
 */
PUBLIC static
void
Kasan_test::test_kmem_free()
{
  Utest_fw::tap_log->new_test(Kasan_group, "kmem_free",
                              "f5064e2f-880a-4318-ad09-2a3f01b18e72");

  auto *alloc = Kmem_alloc::allocator();
  void *p = alloc->alloc(Bytes(100));
  UTEST_TRUE(Utest::Assert, p, "Allocate Kmem block");
  UTEST_EQ(Utest::Expect, 0U, reports([alloc, p] { alloc->free(Bytes(100), p); }),
           "Valid free is not reported");
  UTEST_EQ(Utest::Expect, 1U, reports([alloc, p] { alloc->free(Bytes(100), p); }),
           "Double free is reported");

  void *q = alloc->alloc(Bytes(100));
  UTEST_TRUE(Utest::Assert, q, "Allocate Kmem block");
  UTEST_NE(Utest::Expect, p, q,
           "Freed block is not reused right away (quarantine)");
  alloc->free(Bytes(100), q);

  void *r = alloc->alloc(Bytes(2048));
  UTEST_TRUE(Utest::Assert, r, "Allocate Kmem block");
  UTEST_EQ(Utest::Expect, 1U, reports([alloc, r] { alloc->free(Bytes(4096), r); }),
           "Free with a larger size is reported");
  UTEST_EQ(Utest::Expect, 1U, reports([alloc, r] { alloc->free(Bytes(1024), r); }),
           "Free with a smaller size is reported");
  UTEST_EQ(Utest::Expect, 1U,
           reports([alloc, r]
                   { alloc->free(Bytes(1024), static_cast<char *>(r) + 1024); }),
           "Free of a pointer into a block is reported");
  UTEST_EQ(Utest::Expect, 0U, reports([r] { write(r, 2047); }),
           "Block stays allocated after invalid frees");
  UTEST_EQ(Utest::Expect, 0U, reports([alloc, r] { alloc->free(Bytes(2048), r); }),
           "Free with the right size is not reported");
}
