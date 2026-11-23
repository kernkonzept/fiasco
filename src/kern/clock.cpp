INTERFACE:

#include "l4_types.h"

class Clock_base
{
};

/**
 * Per-CPU clock used for determining how long a thread has been running.
 *
 * The simple implementation just uses the KIP clock. Other implementations
 * use a cheap per-CPU timer, for example the TSC on ia32.
 */
class Clock : public Clock_base
{
public:
  typedef Unsigned64 Time;

  Clock(Cpu_number cpu);

  /**
   * Determine the number of clock cycles sine the last call of this function.
   */
  Time delta();

  /**
   * Convert clock cycles into microseconds.
   *
   * This operation needs some CPU cycles, hence this operation is only
   * performed if necessary, that is, when requesting the summary information.
   *
   * \param t  Clock counter value.
   *
   * \return Corresponding microseconds.
   */
  Cpu_time us(Time t);


private:
  Counter _last_value = read_counter();

  /**
   * Read the current clock counter.
   *
   * \return Clock counter value.
   */
  Counter read_counter() const;
};

//---------------------------------------------------------------------------
INTERFACE [64bit]:

EXTENSION class Clock
{
public:
  /**
   * Clock value that never decreases.
   *
   * update() can be called concurrently on any CPU.
   */
  class Monotonic_time
  {
  public:
    Time update(Time val);

  private:
    Time _val = 0;
  };
};

//---------------------------------------------------------------------------
INTERFACE [32bit]:

#include "spin_lock.h"

EXTENSION class Clock
{
public:
  /**
   * Clock value that never decreases.
   *
   * update() can be called concurrently on any CPU.
   */
  class Monotonic_time
  {
  public:
    Time update(Time val);

  private:
    // Low word, the Spin_lock_coloc::Arch_lock bit is used by the lock
    Spin_lock_coloc<Mword> _lo;
    Unsigned32 _hi = 0;
  };
};

//---------------------------------------------------------------------------
IMPLEMENTATION:

IMPLEMENT_DEFAULT inline
Clock::Clock(Cpu_number)
{}


IMPLEMENT inline
Clock::Time
Clock::delta()
{
  Counter t = read_counter();
  Counter r = t - _last_value;
  _last_value = t;
  return Time{r};
}

//---------------------------------------------------------------------------
IMPLEMENTATION [64bit]:

#include "atomic.h"

/**
 * Raise the value to `val` if it is lower.
 *
 * \return The new value.
 */
IMPLEMENT inline NEEDS["atomic.h"]
Clock::Time
Clock::Monotonic_time::update(Time val)
{
  for (;;)
    {
      Time cur = access_once(&_val);
      if (cur >= val)
        return cur;

      if (cas_relaxed(&_val, cur, val))
        return val;
    }
}

//---------------------------------------------------------------------------
IMPLEMENTATION [32bit]:

#include "lock_guard.h"

/**
 * Raise the value to `val` if it is lower. The Spin_lock_coloc::Arch_lock bit
 * of the value is always cleared.
 *
 * \return The new value.
 */
IMPLEMENT inline NEEDS["lock_guard.h"]
Clock::Time
Clock::Monotonic_time::update(Time val)
{
  val &= ~Time{Spin_lock_coloc<Mword>::Arch_lock};

  auto g = lock_guard(_lo);
  Time cur = (Time{_hi} << 32) | _lo.get_unused();
  if (cur >= val)
    return cur;

  _lo.set_unused(static_cast<Mword>(val));
  _hi = val >> 32;
  return val;
}
