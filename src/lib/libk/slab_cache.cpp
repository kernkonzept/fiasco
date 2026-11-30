INTERFACE:

#include "globalconfig.h"
#include <spin_lock.h>
#include <cxx/hlist>
#include <cxx/slist>
#include <auto_quota.h>

// The anonymous slab allocator.  You can specialize this allocator by
// providing your own initialization functions and your own low-level
// allocation functions.

class Slab : public cxx::H_list_item
{
public:
  enum
  {
    Min_obj_align = alignof(cxx::S_list_item),
    Min_obj_size  = sizeof(cxx::S_list_item),
  };

private:
  Slab(const Slab&);	// copy constructors remain undefined

  typedef cxx::S_list_item Slab_entry;
  typedef cxx::S_list<Slab_entry> Free_list;

  Free_list _free;
  unsigned short _elems;
  unsigned short _in_use;
};

class Slab_cache
{
public:
  enum
  {
    Min_obj_align = Slab::Min_obj_align,
    Min_obj_size  = Slab::Min_obj_size,
  };

  /**
   * Minimum alignment of entries and size of the redzone behind each object.
   * KASAN tracks memory in 8-byte granules, neighbouring entries must not
   * share a granule. The redzone catches accesses behind the object; it is
   * only added for caches with small alignment, where it is cheap.
   */
  enum : unsigned
  {
    Min_entry_alignment = TAG_ENABLED(kasan) ? 8 : 1,
    // The allocator unit tests expect the layout without redzones.
    Redzone = TAG_ENABLED(kasan && !unit_test) ? 16 : 0,
  };

  /// Size of an entry without redzone.
  static constexpr unsigned plain_entry_size(unsigned elem_size,
                                             unsigned alignment)
  {
    if (alignment < 1)
      alignment = 1;
    return (elem_size + alignment - 1) & ~(alignment - 1);
  }

  static constexpr unsigned entry_size(unsigned elem_size, unsigned alignment)
  {
    unsigned redzone = alignment <= Redzone ? unsigned{Redzone} : 0U;
    if (alignment < Min_entry_alignment)
      alignment = Min_entry_alignment;
    return (elem_size + redzone + alignment - 1) & ~(alignment - 1);
  }

protected:
  friend class Slab;
  friend class Slab_cache_tester;
  friend struct Factory_test;

  // Low-level allocator functions:

  // Allocate/free a block.  "size" is always a multiple of PAGE_SIZE.
  virtual void *block_alloc(unsigned long size, unsigned long alignment) = 0;
  virtual void block_free(void *block, unsigned long size) = 0;

private:
  Slab_cache() = delete;
  Slab_cache(const Slab_cache&) = delete;

  //
  // data declaration follows
  //

  typedef cxx::H_list<Slab> Slab_list;
  Slab_list _full;    ///< List of full slabs
  Slab_list _partial; ///< List of partially filled slabs
  Slab_list _empty;   ///< List of empty slabs


  unsigned long _slab_size;
  unsigned _entry_size, _elem_num;
  unsigned _num_empty;
  typedef Spin_lock<> Lock;
  Lock lock;
  char const *_name;
};

//---------------------------------------------------------------------------
INTERFACE [kasan]:

EXTENSION class Slab_cache
{
  /// Freed entry in the quarantine; the link is kept in the entry itself.
  struct Quarantined
  {
    Quarantined *next;
  };

  /// Each cache keeps up to this many bytes of freed entries in quarantine.
  enum : unsigned long { Quarantine_bytes = 32UL << 10 };

  unsigned _obj_size;    ///< Accessible part of an entry.
  unsigned _quota_size;  ///< Entry size without KASAN, charged to quotas.
  Quarantined *_q_head = nullptr;
  Quarantined *_q_tail = nullptr;
  unsigned long _q_bytes = 0;
};


IMPLEMENTATION:

#include "kasan.h"
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <lock_guard.h>

// default deallocator must not be called -- must use explicit destruction
inline NOEXPORT
void
Slab::operator delete(void * /*block*/) = delete;

PUBLIC
Slab::Slab(unsigned elems, unsigned entry_size, void *mem)
: _elems(elems), _in_use(0)
{
  // Compute pointer to first data element, now taking into account
  // the latest colorization offset
  char *data = static_cast<char *>(mem);

  // Initialize the cache elements
  for (unsigned i = elems; i > 0; --i)
    {
      Slab_entry *e = reinterpret_cast<Slab_entry *>(data);
      _free.push_front(e);
      data += entry_size;
    }
}

PUBLIC
void *
Slab::alloc()
{
  Slab_entry *e = _free.pop_front();

  if (! e)
    return nullptr;

  ++_in_use;
  return e;
}

PUBLIC
void
Slab::free(void *entry)
{
  _free.add(static_cast<Slab_entry *>(entry));

  assert(_in_use);
  --_in_use;
}

PUBLIC
inline bool
Slab::is_empty() const
{
  return _in_use == 0;
}

PUBLIC
inline bool
Slab::is_full() const
{
  return _in_use == _elems;
}

PUBLIC
inline unsigned
Slab::in_use() const
{
  return _in_use;
}

PUBLIC
inline void *
Slab::operator new(size_t, void *block) noexcept
{
  // slabs must be size-aligned so that we can compute their addresses
  // from element addresses
  return block;
}

//
// Slab_cache
//
PUBLIC inline
Slab_cache::Slab_cache(unsigned elem_size,
                       unsigned alignment,
                       char const *name,
                       unsigned long min_size,
                       unsigned long max_size)
: _entry_size(entry_size(elem_size, alignment)), _num_empty(0), _name (name)
{
  for (_slab_size = min_size;
      (_slab_size - sizeof(Slab)) / _entry_size < 8 && _slab_size < max_size;
      _slab_size <<= 1)
    ;

  _elem_num = (_slab_size - sizeof(Slab)) / _entry_size;
  kasan_init(elem_size, alignment);
}

//
// Slab_cache
//
PUBLIC inline
Slab_cache::Slab_cache(unsigned long slab_size,
                       unsigned elem_size,
                       unsigned alignment,
                       char const *name)
: _slab_size(slab_size), _entry_size(entry_size(elem_size, alignment)),
  _num_empty(0), _name (name)
{
  _elem_num = (_slab_size - sizeof(Slab)) / _entry_size;
  kasan_init(elem_size, alignment);
}

PUBLIC
virtual
Slab_cache::~Slab_cache()
{
  // the derived class should call destroy() before deleting us.
}

PROTECTED inline
void
Slab_cache::destroy()	// descendant should call this in destructor
{
  flush_quarantine();

  while (auto *s = _empty.front())
    {
      _empty.remove(s);
      s->~Slab();
      block_free(reinterpret_cast<char *>(s + 1) - _slab_size, _slab_size);
      --_num_empty;
    }

  // The caller should have called Slab_cache::free() on all slab items. This
  // would free all full and all partially-allocated slabs.
  assert(_partial.empty());
  assert(_full.empty());
}

PRIVATE inline NOEXPORT
Slab *
Slab_cache::get_available_locked()
{
  Slab *s = _partial.front();
  if (s)
    return s;

  s = _empty.front();
  if (s)
    {
      --_num_empty;
      _empty.remove(s);
      _partial.add(s);
    }

  return s;
}

PUBLIC
void *
Slab_cache::alloc()	// request initialized member from cache
{
  void *unused_block = nullptr;
  void *ret;
    {
      auto guard = lock_guard(lock);

      Slab *s = get_available_locked();

      if (!s) [[unlikely]]
	{
	  guard.reset();

	  char *m = static_cast<char*>(block_alloc(_slab_size, _slab_size));
	  Slab *new_slab = nullptr;
          if (m)
            {
              new_slab
                = new (m + _slab_size - sizeof(Slab)) Slab(_elem_num, _entry_size, m);
              Kasan::poison(m, _elem_num * _entry_size, Kasan::Slab_free);
            }

	  guard = lock_guard(lock);

	  // retry gettin a slab that might be allocated by a different
	  // CPU meanwhile
	  s = get_available_locked();

	  if (!s)
	    {
	      // real OOM
	      if (!m)
		return nullptr;

	      _partial.add(new_slab);
	      s = new_slab;
	    }
	  else
	    unused_block = m;
	}

      ret = s->alloc();
      assert(ret);

      if (s->is_full())
	{
	  cxx::H_list<Slab>::remove(s);
	  _full.add(s);
	}
    }

  if (unused_block)
    block_free(unused_block, _slab_size);

  kasan_alloc(ret);
  return ret;
}

PUBLIC template< typename Q >
inline NEEDS[Slab_cache::quota_size]
void *
Slab_cache::q_alloc(Q *quota)
{
  Auto_quota<Q> q(quota, quota_size());
  if (!q) [[unlikely]]
    return nullptr;

  void *r;
  if (!(r=alloc())) [[unlikely]]
    return nullptr;

  q.release();
  return r;
}

PUBLIC
void
Slab_cache::free(void *cache_entry) // return initialized member to cache
{
  if (!kasan_free(cache_entry,
                  reinterpret_cast<Address>(__builtin_return_address(0))))
    return;

  Slab *to_free = nullptr;
    {
      auto guard = lock_guard(lock);
      cache_entry = quarantine_locked(cache_entry);
      if (cache_entry)
        to_free = free_locked(cache_entry);
    }

  if (to_free)
    {
      to_free->~Slab();
      block_free(reinterpret_cast<char *>(to_free + 1) - _slab_size, _slab_size);
    }
}

/**
 * Return `cache_entry` to its slab.
 *
 * \return The slab if it became empty and shall be freed, nullptr otherwise.
 */
PRIVATE
Slab *
Slab_cache::free_locked(void *cache_entry)
{
  Slab *s = reinterpret_cast<Slab *>
    ((reinterpret_cast<unsigned long>(cache_entry) & ~(_slab_size - 1))
     + _slab_size - sizeof(Slab));

  bool was_full = s->is_full();

  s->free(cache_entry);

  if (was_full)
    {
      cxx::H_list<Slab>::remove(s);
      _partial.add(s);
    }
  else if (s->is_empty())
    {
      cxx::H_list<Slab>::remove(s);
      if (_num_empty < 2)
        {
          _empty.add(s);
          ++_num_empty;
        }
      else
        return s;
    }

  return nullptr;
}

PUBLIC template< typename Q >
inline NEEDS[Slab_cache::quota_size]
void
Slab_cache::q_free(Q *quota, void *obj)
{
  free(obj);
  quota->free(quota_size());
}

PUBLIC
unsigned long
Slab_cache::reap()		// request that cache returns memory to system
{
  Slab *s;
  unsigned long sz = 0;

  flush_quarantine();

  for (;;)
    {
	{
	  auto guard = lock_guard(lock);

	  s = _empty.front();
	  // nothing to free
	  if (!s)
	    break;

          --_num_empty;
	  cxx::H_list<Slab>::remove(s);
	}

      // explicitly call destructor to delete s;
      s->~Slab();
      block_free(reinterpret_cast<char *>(s + 1) - _slab_size, _slab_size);
      sz += _slab_size;
    }

  return sz;
}

// ------------------------------------------------------------------------
IMPLEMENTATION[!kasan]:

// Not inline: called from inline functions of the interface.
PRIVATE
void
Slab_cache::kasan_init(unsigned, unsigned)
{}

PRIVATE inline
void
Slab_cache::kasan_alloc(void *)
{}

PRIVATE inline
bool
Slab_cache::kasan_free(void *, Address)
{ return true; }

PRIVATE inline
void *
Slab_cache::quarantine_locked(void *cache_entry)
{ return cache_entry; }

// Not inline: called from inline functions of the interface.
PRIVATE
void
Slab_cache::flush_quarantine()
{}

PRIVATE inline
unsigned
Slab_cache::quota_size() const
{ return _entry_size; }

// ------------------------------------------------------------------------
IMPLEMENTATION[kasan]:

PRIVATE
void
Slab_cache::kasan_init(unsigned elem_size, unsigned alignment)
{
  _obj_size = elem_size;
  _quota_size = plain_entry_size(elem_size, alignment);

  // A cache with a given slab size may not have room for the redzone.
  if (!_elem_num)
    {
      _entry_size = plain_entry_size(elem_size, alignment < Min_entry_alignment
                                                ? unsigned{Min_entry_alignment}
                                                : alignment);
      _elem_num = (_slab_size - sizeof(Slab)) / _entry_size;
    }
}

/**
 * Make a new allocation accessible, the rest of the entry is a redzone.
 */
PRIVATE inline
void
Slab_cache::kasan_alloc(void *entry)
{
  Kasan::unpoison(entry, _obj_size);
  Kasan::poison(static_cast<char *>(entry) + _obj_size,
                _entry_size - _obj_size, Kasan::Slab_redzone);
}

/**
 * Check a free of `entry`.
 *
 * \retval true   The free is valid, `entry` is now inaccessible.
 * \retval false  Double free or invalid pointer (reported), do not free.
 */
PRIVATE
bool
Slab_cache::kasan_free(void *entry, Address ip)
{
  if (!Kasan::checked(entry))
    return true;

  Address a = reinterpret_cast<Address>(entry);
  Address offs = a & (_slab_size - 1);
  char const *err = nullptr;
  unsigned char s = Kasan::shadow(entry);
  if (offs % _entry_size || offs / _entry_size >= _elem_num)
    err = "invalid free (not a slab object of this cache)";
  else if (s == Kasan::Slab_freed)
    err = "double free (slab object)";
  else if (s == Kasan::Slab_free)
    err = "invalid free (slab object was never allocated)";
  else if (s >= 0x80)
    err = "invalid free (not a slab object of this cache)";

  if (err) [[unlikely]]
    {
      Kasan::report_free(err, entry, 0, ip);
      return false;
    }

  Kasan::poison(entry, _entry_size, Kasan::Slab_freed);
  return true;
}

/**
 * Put `cache_entry` into the quarantine.
 *
 * \return The oldest entry if the quarantine is full, it is to be freed
 *         now; nullptr otherwise.
 */
PRIVATE
void *
Slab_cache::quarantine_locked(void *cache_entry)
{
  if (!Kasan::quarantine())
    return cache_entry;

  Quarantined *q = static_cast<Quarantined *>(cache_entry);
  q->next = nullptr;
  if (_q_tail)
    _q_tail->next = q;
  else
    _q_head = q;
  _q_tail = q;
  _q_bytes += _entry_size;

  if (_q_bytes <= Quarantine_bytes)
    return nullptr;

  q = _q_head;
  _q_head = q->next;
  if (!_q_head)
    _q_tail = nullptr;
  _q_bytes -= _entry_size;
  return q;
}

/**
 * Free all entries of the quarantine, e.g., because memory is short.
 */
PRIVATE
void
Slab_cache::flush_quarantine()
{
  for (;;)
    {
      Slab *to_free = nullptr;
        {
          auto guard = lock_guard(lock);
          Quarantined *q = _q_head;
          if (!q)
            return;

          _q_head = q->next;
          if (!_q_head)
            _q_tail = nullptr;
          _q_bytes -= _entry_size;
          to_free = free_locked(q);
        }

      if (to_free)
        {
          to_free->~Slab();
          block_free(reinterpret_cast<char *>(to_free + 1) - _slab_size,
                     _slab_size);
        }
    }
}

PRIVATE inline
unsigned
Slab_cache::quota_size() const
{ return _quota_size; }

// ------------------------------------------------------------------------
IMPLEMENTATION[debug]:

#include <cstdio>

PUBLIC
void
Slab_cache::debug_dump()
{
  printf ("%s: %lu-KiB slabs (elems per slab=%u ",
	  _name, _slab_size / 1024, _elem_num);

  unsigned count = 0, total = 0, total_elems = 0;
  for (Slab_list::Const_iterator s = _full.begin(); s != _full.end(); ++s)
    {
      if (!s->is_full())
	printf ("\n*** wrongly-enqueued full slab found\n");

      ++count;
      total_elems += s->in_use();
    }

  total += count;

  printf ("%u full, ", count);

  count = 0;
  for (Slab_list::Const_iterator s = _partial.begin(); s != _partial.end(); ++s)
    {
      if (s->is_full() || s->is_empty())
	printf ("\n*** wrongly-enqueued full slab found\n");

      count++;
      total_elems += s->in_use();
    }

  total += count;

  printf ("%u used, ", count);

  count = 0;
  for (Slab_list::Const_iterator s = _empty.begin(); s != _empty.end(); ++s)
    {
      if (! s->is_empty())
	printf ("\n*** wrongly-enqueued nonempty slab found\n");
      count++;
    }

  unsigned total_used = total;
  total += count;

  printf ("%u empty = %u total) = %lu KiB,\n  %u elems (size = %u)",
          count, total, total * _slab_size / 1024, total_elems, _entry_size);

  if (total_elems)
    printf (", overhead = %lu B (%lu B)  = %lu%% (%lu%%) \n",
	    total * _slab_size - total_elems * _entry_size,
	    total_used * _slab_size - total_elems * _entry_size,
	    100 - total_elems * _entry_size * 100U / (total * _slab_size),
	    100 - total_elems * _entry_size * 100U / (total_used * _slab_size));
  else
    printf ("\n");
}
