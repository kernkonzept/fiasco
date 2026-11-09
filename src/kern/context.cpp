INTERFACE:

#include "types.h"
#include "clock.h"
#include "config.h"
#include "continuation.h"
#include "fpu_state_ptr.h"
#include "globals.h"
#include "l4_types.h"
#include "member_offs.h"
#include "per_cpu_data.h"
#include "processor.h"
#include "queue.h"
#include "queue_item.h"
#include "rcupdate.h"
#include "sched_context.h"
#include "space.h"
#include "spin_lock.h"
#include "timeout.h"
#include <fiasco_defs.h>
#include <cxx/function>
#include <options.h>

class Entry_frame;
class Context;
class Kobject_iface;

class Context_ptr
{
public:
  explicit Context_ptr(Cap_index id) : _t(id) {}
  Context_ptr() = default;
  Context_ptr(Context_ptr const &o) = default;
  Context_ptr &operator = (Context_ptr const &o) = default;

  Kobject_iface *ptr(Space *, L4_fpage::Rights *) const;

  bool is_valid() const { return _t != Cap_index(~0UL); }

  // only for debugging use
  Cap_index raw() const { return _t; }

private:
  Cap_index _t;
};

template< typename T >
class Context_ptr_base : public Context_ptr
{
public:
  enum Invalid_type { Invalid };
  enum Null_type { Null };
  explicit Context_ptr_base(Invalid_type) : Context_ptr(Cap_index(~0UL)) {}
  explicit Context_ptr_base(Null_type) : Context_ptr(Cap_index(0)) {}
  explicit Context_ptr_base(Cap_index id) : Context_ptr(id) {}
  Context_ptr_base() = default;
  Context_ptr_base(Context_ptr_base<T> const &o) = default;
  template< typename X >
  Context_ptr_base(Context_ptr_base<X> const &o) : Context_ptr(o)
  {
    X *x = nullptr;
    T *t = x;
    static_cast<void>(t);
  }

  Context_ptr_base<T> &operator = (Context_ptr_base<T> const &o) = default;

  template< typename X >
  Context_ptr_base<T> &operator = (Context_ptr_base<X> const &o) &
  {
    X *x = nullptr;
    T *t = x;
    static_cast<void>(t);
    Context_ptr::operator = (o);
    return *this;
  }
};

class Context_space_ref
{
public:
  typedef Spin_lock_coloc<Space *> Space_n_lock;

private:
  Space_n_lock _s;
  Address _v;

public:
  Space *space() const { return _s.get_unused(); }
  Space_n_lock *lock() & { return &_s; }
  Address user_mode() const { return _v & 1; }
  Space *vcpu_user() const { return reinterpret_cast<Space*>(_v & ~3); }
  Space *vcpu_aware() const { return user_mode() ? vcpu_user() : space(); }

  void space(Space *s) { _s.set_unused(s); }
  void vcpu_user(Space *s) { _v = reinterpret_cast<Address>(s); }
  void user_mode(bool enable)
  {
    if (enable)
      _v |= static_cast<Address>(1);
    else
      _v &= static_cast<Address>(~1);
  }
};

/** An execution context.  A context is a runnable, schedulable activity.
    It carries along some state used by other subsystems: A lock count,
    and stack-element forward/next pointers.
 */
class Context :
  public Context_base,
  protected Rcu_item
{
  MEMBER_OFFSET();
  friend class Jdb_thread;
  friend class Jdb_thread_list;
  friend class Context_ptr;
  friend class Jdb_utcb;
  friend class Context_tester;

  struct State_request
  {
    Spin_lock<> lock;
    Mword add;
    Mword del;

    bool pending() const { return access_once(&add) || access_once(&del); }
  };

  State_request _remote_state_change;

protected:
  virtual void finish_migration() = 0;
  virtual Reschedule initiate_migration() = 0;

  void save_fpu_state_to_utcb(Trap_state const *, Utcb *);

public:
  /**
   * Encapsulate an aggregate of Context.
   *
   * Allow to get a back reference to the aggregating Context object.
   */
  class Context_member
  {
  private:
    Context_member(Context_member const &);

  public:
    Context_member() {}
    /**
     * Get the aggregating Context object.
     */
    Context *context() const;
  };

  /**
   * Deferred Request.
   *
   * Represents a request that can be queued for each Context
   * and is executed by the target context just after switching to the
   * target context.
   */
  class Drq : public Queue_item, public Context_member
  {
  public:
    struct Result
    {
      Unsigned8 v;
      CXX_BITFIELD_MEMBER(0, 0, need_resched, v);
      CXX_BITFIELD_MEMBER(1, 1, no_answer, v);
    };

    static Result done()
    { Result r; r.v = 0; return r; }

    static Result no_answer()
    { Result r; r.v = Result::no_answer_bfm_t::Mask; return r; }

    static Result need_resched()
    { Result r; r.v = Result::need_resched_bfm_t::Mask; return r; }

    static Result no_answer_resched()
    {
      Result r;
      r.v = Unsigned8{Result::no_answer_bfm_t::Mask}
            | Unsigned8{Result::need_resched_bfm_t::Mask};
      return r;
    }

    typedef Result (Request_func)(Drq *, Context *target, void *);
    enum Wait_mode { No_wait = 0, Wait = 1 };
    // enum State { Idle = 0, Handled = 1, Reply_handled = 2 };

    Request_func *func = nullptr;
    void *arg          = nullptr;
    // State state;
  };

  /**
   * Queue for deferred requests (Drq).
   *
   * A FIFO queue each Context aggregates to queue incoming Drq's
   * that have to be executed directly after switching to a context.
   */
  class Drq_q : public Queue, public Context_member
  {
  public:
    void enq(Drq *rq);
    bool dequeue(Drq *drq);
    Reschedule handle_requests();
    Reschedule execute_request(Drq *r, bool local);
  };

  /**
   * Information for setting scheduler parameters including the thread's home
   * CPU.
   */
  struct Migration
  {
    Cpu_number cpu;
    L4_sched_param const *sp;
    /**
     * The caller does not return until this variable is set to `true`
     * preventing this data structure from going out of scope.
     */
    bool caller_may_return;

    Migration() : sp(nullptr), caller_may_return(false) {}
  };

  template<typename T>
  class Ku_mem_ptr : public Context_member
  {
    MEMBER_OFFSET();

  private:
    User_ptr<T> _u;
    T *_k;

  public:
    Ku_mem_ptr() : _u(nullptr), _k(nullptr) {}
    Ku_mem_ptr(User_ptr<T> const &u, T *k) : _u(u), _k(k) {}

    void set(User_ptr<T> const &u, T *k)
    { _u = u; _k = k; }

    T *access(bool = false) const
    requires (int{Config::Access_user_mem} == Config::No_access_user_mem)
    {
      return _k;
    }

    T *access(bool is_current = false) const
    requires (int{Config::Access_user_mem} == Config::Access_user_mem_direct)
    {
      return is_current ? _u.get() : _k;
    }

    T *access(bool = false) const
    requires (int{Config::Access_user_mem} == Config::Must_access_user_mem_direct)
    {
      Cpu_number const cpu = current_cpu();

      if (cpu == context()->home_cpu()
          && Mem_space::current_mem_space(cpu) == context()->space())
        return _u.get();
      else
        return _k;
    }

    explicit operator bool() const
    { return _k != nullptr; }

    User_ptr<T> usr() const { return _u; }
    T* kern() const { return _k; }
  };

public:
  /**
   * Definition of different helping modes
   */
  enum Helping_mode
  {
    Helping,
    Not_Helping,
    Ignore_Helping
  };

  enum class Switch
  {
    Ok      = 0,
    Resched = 1,
    Failed  = 2
  };

  /**
   * Return consumed CPU time.
   * @return Consumed CPU time in usecs
   */
  Cpu_time consumed_time();

  /**
   * Registers used when returning to user mode.
   * @return user mode return registers
   */
  Entry_frame *regs() const;

  /**
   * Save certain architecture-specific userland registers only during context
   * switches, not at every kernel entry.
   *
   * Affected registers:
   * - AMD64: ds, es, fs, gs, fs_base and gs_base), stored in Context.
   *   (On x86, the segments registers are stored/restored as part of the
   *   Trap_state on kernel entry/exit.)
   * - ARM32/novirt: sp, lr (banked user registers), stored in Entry_frame.
   * - ARM64: SP_EL0, stored in Entry_frame.
   */
  void spill_user_state();

  /**
   * Restore certain architecture-specific userland registers during context
   * switches, not at every kernel exit.
   *
   * Affected registers: See spill_user_state().
   */
  void fill_user_state();

  /**
   * Copy relevant parts of the untrusted Trap_state `src` to `dst` sanitizing
   * certain security-critical fields, for example the privilege level to return
   * to.
   *
   * \note There must be no exception pending for `dst` and relevant information
   *       for pending exceptions is **not** copied from `src` to `dst`. On
   *       architectures where Continuation contains backup information of
   *       certain Return_frame members, these backup values are not touched. On
   *       architectures which store a Continuation information in `eret_work`,
   *       this member is skipped and **not initialized** in `dst`.
   */
  void copy_and_sanitize_trap_state(Trap_state *dst,
                                    Trap_state const *src) const;

  /// restore FPU state on resume from system suspend
  void restore_fpu_on_resume();

  Space * FIASCO_PURE space() const { return _space.space(); }
  Mem_space * FIASCO_PURE mem_space() const { return static_cast<Mem_space*>(space()); }

  Cpu_number home_cpu() const { return _home_cpu; }

protected:
  Cpu_number _home_cpu;

  /**
   * Update consumed CPU time during each context switch and when
   *        reading out the current thread's consumed CPU time.
   */
  void update_consumed_time();

  Mword *_kernel_sp;
  void *_utcb_handler;
  Ku_mem_ptr<Utcb> _utcb;

private:
  friend class Jdb;
  friend class Jdb_tcb;

  /// low level page table switching
  void switchin_context(Context *) asm ("switchin_context_label")
    FIASCO_FASTCALL __attribute__((used));

  /// low level fpu switching
  void switch_fpu(Context *t);

  /// low level cpu switching
  void switch_cpu(Context *t);

protected:
  Context_space_ref _space;

private:
  Context *_helper;

  // Lock state
  // how many locks does this thread hold on other threads
  // incremented in Thread::lock, decremented in Thread::clear
  // Thread::kill needs to know
  int _lock_cnt;

  // The scheduling parameters.  We would only need to keep an
  // anonymous reference to them as we do not need them ourselves, but
  // we aggregate them for performance reasons.
  Sched_context _sched_context;
  Sched_context *_sched;

  // Pointer to floating point register state
  Fpu_state_ptr _fpu_state;

  Drq _drq;
  // Queue of regular DRQs targeting this context, which are executed when
  // this context gets scheduled on its CPU.
  Drq_q _drq_q;
  // Queue of eager DRQs targeting this context, which are executed
  // directly in the remote requests IPI handler.
  Drq_q _eager_drq_q;

protected:
  // for trigger_exception
  Continuation _exc_cont;

  // Migration pending for this context. Must not be dereferenced directly, only
  // after gaining exclusive access by extracting the value with a cas operation.
  Migration *_migration;

public:
  void arch_load_vcpu_kern_state(Vcpu_state *vcpu, bool do_load);

protected:
  void arch_load_vcpu_user_state(Vcpu_state *vcpu);
  void arch_update_vcpu_state(Vcpu_state *vcpu);
  void arch_vcpu_ext_shutdown();

  // XXX Timeout for both, sender and receiver! In normal case we would have
  // to define own timeouts in Receiver and Sender but because only one
  // timeout can be set at one time we use the same timeout. The timeout
  // has to be defined here because Dirq::hit has to be able to reset the
  // timeout (Irq::_irq_thread is of type Receiver).
  Timeout *_timeout;

  struct Kernel_drq : Drq { Context *src = nullptr; };

  /**
   * Resume to userland after returning from one-shot page fault trampoline
   * handler.
   *
   * \param ts  Trap_state.
   * \param rf  Stack pointer of Return_frame of this context.
   *
   * \pre Interrupts must be disabled.
   * \pre There must be no exception pending.
   *
   * This function is actually the same as vcpu_resume().
   *
   * This function may safely assume that there is no exception pending because
   * interrupts remained disabled since entering the kernel and the continuation
   * can only be activated by the thread context itself.
   */
  [[noreturn]] static void
  resume_normal_after_pf_trampoline(Trap_state *ts, Return_frame *rf)
    asm ("resume_normal_after_pf_trampoline") FIASCO_FASTCALL;

  /**
   * Re-enter the kernel by triggering an exception.
   *
   * \param ts  Trap_state.
   *
   * \pre Interrupts must be disabled.
   * \pre There must be no exception pending.
   *
   * Sets the kernel stack pointer to the passed Trap_state and jumps to the
   * slowtrap handler.
   *
   * This function may safely assume that there is no exception pending because
   * interrupts remained disabled since entering the kernel and the continuation
   * can only be activated by the thread context itself.
   */
  [[noreturn]] static void
  resume_trigger_exception_after_pf_trampoline(Trap_state *ts)
    asm ("resume_trigger_exception_after_pf_trampoline") FIASCO_FASTCALL;

private:
  static Per_cpu<Clock> _clock;
  static Per_cpu<Context *> _kernel_ctxt;
  static Per_cpu<Kernel_drq> _kernel_drq;
};

//----------------------------------------------------------------------------
INTERFACE [!fine_grained_cputime || !sync_clock]:

EXTENSION class Context
{
private:
  // Implementation-specific consumed CPU time (TSC ticks or usecs)
  Clock::Time _consumed_time;
};

//----------------------------------------------------------------------------
INTERFACE [fine_grained_cputime && sync_clock]:

EXTENSION class Context
{
private:
  /*
   * Consumed CPU time in clock cycles, encoded as below. Read on any CPU and
   * written only by the CPU the context runs on.
   *
   * Bit 0 clear: the context is not running, the consumed time is the value
   * shifted right by one.
   *
   * Bit 0 set: the context is running, the consumed time is the value shifted
   * right by one minus the time this context was scheduled, modulo 2^63.
   * Readers on other CPUs therefore get the consumed time including the current
   * run without involving the CPU the context runs on.
   */
  Unsigned64 _encoded_consumed_time = 0;

  // Highest consumed time in clock cycles returned by consumed_time()
  Clock::Monotonic_time _reported_consumed_time;
};

//----------------------------------------------------------------------------
INTERFACE [fine_grained_cputime && sync_clock && 32bit]:

#include "seq_lock.h"

EXTENSION class Context
{
private:
  // Makes reads of _encoded_consumed_time consistent on 32-bit CPUs
  Seq_lock _encoded_consumed_time_lock;
};

//----------------------------------------------------------------------------
INTERFACE [prio_inherit]:

#include "prio_list.h"

class Pi_mutex_iface : public Prio_list_elem
{
public:
  /**
   * When a thread is killed it must invoke this callback on each PI mutex that
   * it owns.
   *
   * \param self  Owner that wants to release the mutex.
   *
   * \pre `cpu_lock` must be held.
   *
   * \note This function is a preemption point.
   */
  virtual void release_owner_on_kill(Context *self) = 0;
};

struct Pi_mutex_waiter;

EXTENSION class Context
{
public:
  inline unsigned short pi_regular_prio() const
  { return _sched_context.pi_regular_prio(); }

  inline unsigned short pi_effective_prio() const
  { return _sched_context.pi_effective_prio(); }

  inline void set_pi_effective_prio(unsigned short new_prio)
  { _sched_context.set_pi_effective_prio(new_prio); }

  inline Pi_mutex_waiter *pi_blocked_on() const
  { return _pi_blocked_on; }

  inline void set_pi_blocked_on(Pi_mutex_waiter *blocked_on)
  { _pi_blocked_on = blocked_on; }

  inline Locked_prio_list &pi_owned_mutexes()
  { return _pi_owned_mutexes; }

private:
  /// Mutex this thread is blocked on.
  Pi_mutex_waiter *_pi_blocked_on = nullptr;

  /**
   * List of all the PI mutexes this thread owns.
   *
   * Lock requirements:
   * - To access _pi_owned_mutexes, either the list's lock or the _pi_chain_lock
   *   must be held.
   * - To modify _pi_owned_mutexes, both the _pi_chain_lock and the list's lock
   *   must be held. To avoid deadlocks the lock order is important:
   *   The _pi_chain_lock has to be acquired first.
   *
   * The idea here is to enable a dying thread to iterate and eventually release
   * all the locks it owns.
   */
  Locked_prio_list/*<Pi_mutex_iface>*/ _pi_owned_mutexes;
};

INTERFACE [recover_jmpbuf]:

#include <csetjmp>

EXTENSION class Context
{
private:
  jmp_buf *_recover_jmpbuf; // setjmp buffer for page-fault recovery
};

INTERFACE [debug]:

#include "tb_entry.h"

EXTENSION class Context
{
public:
  struct Drq_log : public Tb_entry
  {
    void *func;
    Context *thread;
    Drq const *rq;
    Cpu_number target_cpu;
    enum class Type
    {
      Send, Do_send, Do_request, Send_reply, Do_reply, Done
    } type;
    bool wait;
    void print(String_buffer *buf) const;
    Group_order has_partner() const
    {
      switch (type)
        {
        case Type::Send: return Group_order::first();
        case Type::Do_send: return Group_order(1);
        case Type::Do_request: return Group_order(2);
        case Type::Send_reply: return Group_order(3);
        case Type::Do_reply: return Group_order(4);
        case Type::Done: return Group_order::last();
        }
      return Group_order::none();
    }

    Group_order is_partner(Drq_log const *o) const
    {
      if (rq != o->rq || func != o->func)
        return Group_order::none();

      return o->has_partner();
    }
  };
  static_assert(sizeof(Drq_log) <= Tb_entry::Tb_entry_size);

  struct Vcpu_log : public Tb_entry
  {
    Mword state;
    Mword ip;
    Mword sp;
    Mword space;
    Mword err;
    unsigned char type;
    unsigned char trap;
    void print(String_buffer *buf) const;
  };
  static_assert(sizeof(Vcpu_log) <= Tb_entry::Tb_entry_size);
};

// --------------------------------------------------------------------------
IMPLEMENTATION:

#include <cassert>
#include "atomic.h"
#include "cpu.h"
#include "cpu_lock.h"
#include "entry_frame.h"
#include "fpu.h"
#include "globals.h"		// current()
#include "lock_guard.h"
#include "logdefs.h"
#include "mem.h"
#include "mem_layout.h"
#include "processor.h"
#include "space.h"
#include "std_macros.h"
#include "thread_state.h"
#include "timer.h"
#include "timeout.h"

DEFINE_PER_CPU Per_cpu<Clock> Context::_clock(Per_cpu_data::Cpu_num);
DEFINE_PER_CPU Per_cpu<Context *> Context::_kernel_ctxt;
DEFINE_PER_CPU Per_cpu<Context::Kernel_drq> Context::_kernel_drq;

IMPLEMENT inline NEEDS[<cassert>]
Kobject_iface * __attribute__((nonnull(2, 3)))
Context_ptr::ptr(Space *s, L4_fpage::Rights *rights) const
{
  assert (cpu_lock.test());

  return static_cast<Obj_space*>(s)->lookup_local(_t, rights);
}



#include <cstdio>

/**
 * Initialize a context.
 *
 * After setup, a switch_exec_locked to this context results in a return to user
 * code using the return registers at regs(). The return registers are not
 * initialized however; neither is the Space to be used in thread switching.
 *
 * \pre (_kernel_sp == 0)  &&  (* (stack end) == 0)
 */
PUBLIC inline NEEDS ["atomic.h", "entry_frame.h", <cstdio>]
Context::Context()
: _kernel_sp(reinterpret_cast<Mword *>(regs())),
  // TCBs are zero initialized. Thus, members not explictly initialized can be
  // assumed to be zero-initialized, unless their default constructor does
  // something different.
  _helper(this),
  _sched_context(),
  _sched(&_sched_context)
{
  _home_cpu = Cpu::invalid();
}

PUBLIC inline
void
Context::reset_kernel_sp()
{
  _kernel_sp = reinterpret_cast<Mword *>(regs());
}


/** Destroy context.
 */
PUBLIC virtual
Context::~Context()
{}

PUBLIC inline
bool
Context::check_for_current_cpu() const
{
  Cpu_number hc = access_once(&_home_cpu);
  bool r = hc == current_cpu() || !Cpu::online(hc);
  if constexpr (0) // debug output disabled
    if (!r) [[unlikely]]
      printf("FAIL: cpu=%u (current=%u) %p current=%p\n",
             cxx::int_value<Cpu_number>(hc),
             cxx::int_value<Cpu_number>(current_cpu()),
             static_cast<void const *>(this),
             static_cast<void *>(current()));
  return r;
}


PUBLIC inline
Mword
Context::state([[maybe_unused]] bool check = false) const
{
  assert(!check || check_for_current_cpu());
  return _state;
}

PUBLIC static inline
Context*
Context::kernel_context(Cpu_number cpu)
{ return _kernel_ctxt.cpu(cpu); }

PROTECTED static inline
void
Context::kernel_context(Cpu_number cpu, Context *ctxt)
{ _kernel_ctxt.cpu(cpu) = ctxt; }


/** @name State manipulation */
//@{
//-

/**
 * Check if the context has been killed, although the actual kill operation,
 * i.e. Thread::do_kill(), might be still pending or in progress.
 *
 * @return true if this context has been killed, false otherwise.
 */
PUBLIC inline NEEDS ["thread_state.h"]
bool
Context::is_killed(bool check_cpu_local = false) const
{
  unsigned s = state(check_cpu_local);
  return s & Thread_killed;
}

/**
 * Check if the context has been killed, and the kill operation has finished.
 *
 * @return true if this context has been killed and reached its final dead
 *         state, false otherwise.
 */
PUBLIC inline NEEDS ["thread_state.h"]
bool
Context::is_killed_and_dead(bool check_cpu_local = false) const
{
  unsigned s = state(check_cpu_local);
  return (s & (Thread_dead | Thread_killed)) == (Thread_dead | Thread_killed);
}

/**
 * Atomically add bits to state flags.
 * @param bits bits to be added to state flags
 */
PUBLIC inline NEEDS ["atomic.h"]
void
Context::state_add(Mword bits)
{
  assert(check_for_current_cpu());
  local_atomic_or(&_state, bits);
}

/**
 * Add bits in state flags. Unsafe (non-atomic) and
 *        fast version -- you must hold the kernel lock when you use it.
 * @pre cpu_lock.test() == true
 * @param bits bits to be added to state flags
 */
PUBLIC inline
void
Context::state_add_dirty(Mword bits, [[maybe_unused]] bool check = true)
{
  assert(!check || check_for_current_cpu());
  _state |= bits;
}

/**
 * Atomically delete bits from state flags.
 * @param bits bits to be removed from state flags
 */
PUBLIC inline NEEDS ["atomic.h"]
void
Context::state_del(Mword bits)
{
  assert(check_for_current_cpu());
  local_atomic_and(&_state, ~bits);
}

/**
 * Delete bits in state flags. Unsafe (non-atomic) and
 *        fast version -- you must hold the kernel lock when you use it.
 * @pre cpu_lock.test() == true
 * @param bits bits to be removed from state flags
 */
PUBLIC inline
void
Context::state_del_dirty(Mword bits, [[maybe_unused]] bool check = true)
{
  assert(!check || check_for_current_cpu());
  _state &= ~bits;
}

/**
 * Atomically delete and add bits in state flags, provided the
 *        following rules apply (otherwise state is not changed at all):
 *        - Bits that are to be set must be clear in state or clear in mask
 *        - Bits that are to be cleared must be set in state
 * @param mask Bits not set in mask shall be deleted from state flags
 * @param bits Bits to be added to state flags
 * @return 1 if state was changed, 0 otherwise
 */
PUBLIC inline NEEDS ["atomic.h"]
Mword
Context::state_change_safely(Mword mask, Mword bits)
{
  assert(check_for_current_cpu());
  Mword old;

  do
    {
      old = _state;
      if ((old & bits & mask) | (~old & ~mask))
        return 0;
    }
  while (!local_cas(&_state, old, (old & mask) | bits));

  return 1;
}

/**
 * Atomically delete and add bits in state flags.
 * @param mask bits not set in mask shall be deleted from state flags
 * @param bits bits to be added to state flags
 */
PUBLIC inline NEEDS ["atomic.h"]
Mword
Context::state_change(Mword mask, Mword bits)
{
  assert(check_for_current_cpu());
  return local_atomic_change(&_state, mask, bits);
}

/**
 * Delete and add bits in state flags. Unsafe (non-atomic) and
 *        fast version -- you must hold the kernel lock when you use it.
 * @pre cpu_lock.test() == true
 * @param mask Bits not set in mask shall be deleted from state flags
 * @param bits Bits to be added to state flags
 */
PUBLIC inline
void
Context::state_change_dirty(Mword mask, Mword bits,
                            [[maybe_unused]] bool check = true)
{
  assert(!check || check_for_current_cpu());
  _state &= mask;
  _state |= bits;
}

//@}
//-


PUBLIC inline
Context_space_ref *
Context::space_ref() &
{ return &_space; }

PUBLIC inline
Space *
Context::vcpu_aware_space() const
{ return _space.vcpu_aware(); }

IMPLEMENT_DEFAULT inline NEEDS["cpu.h", "entry_frame.h"]
Entry_frame *
Context::regs() const
{
  return reinterpret_cast<Entry_frame *>
    (Cpu::stack_align(reinterpret_cast<Mword>(this) + Size)) - 1;
}

/** Lock count.
    @return lock count
 */
PUBLIC inline
int
Context::lock_cnt() const
{
  return _lock_cnt;
}

/**
 * Switch active timeslice of this Context.
 * @param next Sched_context to switch to
 */
PUBLIC
void
Context::switch_sched(Sched_context *next, Sched_context::Ready_queue *queue)
{
  queue->switch_sched(sched(), next);
  set_sched(next);
}

/**
 * Select a different context for running and activate it.
 */
PUBLIC
void
Context::schedule()
{
  auto guard = lock_guard(cpu_lock);
  assert (!Sched_context::rq.current().schedule_in_progress);

  // we give up the CPU as a helpee, so we have no helper anymore
  if (helper() != this) [[unlikely]]
    set_helper(Not_Helping);

  // if we are a thread on a foreign CPU we must ask the kernel context to
  // schedule for us
  Cpu_number current_cpu = ::current_cpu();
  while (current_cpu != access_once(&_home_cpu)) [[unlikely]]
    {
      Context *kc = Context::kernel_context(current_cpu);
      assert (this != kc);

      // flag that we need to schedule
      kc->state_add_dirty(Thread_need_resched);
      switch (switch_exec_locked(kc, Ignore_Helping))
        {
        case Switch::Ok:
          return;
        case Switch::Resched:
          current_cpu = ::current_cpu();
          continue;
        case Switch::Failed:
          assert (false);
          continue;
        }
    }

  // now, we are sure that a thread on its home CPU calls schedule.
  CNT_SCHEDULE;

  // Ensure only the current thread calls schedule
  assert (this == current());

  Sched_context::Ready_queue *rq = &Sched_context::rq.current();

  // Enqueue current thread into ready-list to schedule correctly
  update_ready_list();

  // Select a thread for scheduling.
  Context *next_to_run;

  for (;;)
    {
      next_to_run = rq->next_to_run()->context();

      // Ensure ready-list sanity
      assert (next_to_run);

      if (!(next_to_run->state() & Thread_ready_mask)) [[unlikely]]
        rq->ready_dequeue(next_to_run->sched());
      else switch (schedule_switch_to_locked(next_to_run))
        {
        case Switch::Ok:      return;   // ok worked well
        case Switch::Failed:  break;    // not migrated, need preemption point
        case Switch::Resched:
          {
            Cpu_number n = ::current_cpu();
            if (n != current_cpu)
              {
                current_cpu = n;
                rq = &Sched_context::rq.current();
              }
          }
          continue; // may have been migrated...
        }

      rq->schedule_in_progress = this;
      Proc::preemption_point();
      if (current_cpu == ::current_cpu()) [[likely]]
        rq->schedule_in_progress = nullptr;
      else
        return; // we got migrated and selected on our new CPU, so we may run
    }
}


PUBLIC inline
void
Context::schedule_if(bool s)
{
  if (!s || Sched_context::rq.current().schedule_in_progress)
    return;

  schedule();
}

/**
 * Return Context's Sched_context
 * @return Sched_context
 */
PUBLIC inline
Sched_context *
Context::sched_context() &
{
  return &_sched_context;
}

/**
 * Return Context's currently active Sched_context.
 * @return Active Sched_context
 */
PUBLIC inline
Sched_context *
Context::sched() const
{
  return _sched;
}

/**
 * Set Context's currently active Sched_context.
 * @param sched Sched_context to be activated
 */
PROTECTED inline
void
Context::set_sched(Sched_context * const sched)
{
  _sched = sched;
}

// queue operations

// XXX for now, synchronize with global kernel lock
//-

/**
 * Enqueue current() if ready to fix up ready-list invariant.
 */
PRIVATE inline
void
Context::update_ready_list()
{
  assert (this == current());

  if ((state() & Thread_ready_mask) && sched()->left())
    Sched_context::rq.current().ready_enqueue(sched());
}

/**
 * Check if Context is in ready-list.
 * @return 1 if thread is in ready-list, 0 otherwise
 */
PUBLIC inline
bool
Context::in_ready_list() const
{
  return sched()->in_ready_list();
}


/**
 * Activate a newly created thread.
 *
 * This function sets a new thread onto the ready list and switches to
 * the thread if it can preempt the currently running thread.
 */
PUBLIC
void
Context::activate()
{
  auto guard = lock_guard(cpu_lock);
  if (xcpu_state_change(~0UL, Thread_ready, true) == Reschedule::Yes)
    current()->switch_to_locked(this);
}


/** Helper.  Context that helps us by donating its time to us. It is
    set by switch_exec() if the calling thread says so.
    @return context that helps us and should be activated after freeing a lock.
*/
PUBLIC inline
Context *
Context::helper() const
{
  return _helper;
}


PUBLIC inline
void
Context::set_helper(Helping_mode const mode)
{
  switch (mode)
    {
    case Helping:
      _helper = current();
      break;
    case Not_Helping:
      _helper = this;
      break;
    case Ignore_Helping:
      // don't change _helper value
      break;
    }
}

PUBLIC inline
void
Context::set_kernel_sp(Mword * const esp)
{
  _kernel_sp = esp;
}

PUBLIC inline
Fpu_state_ptr &
Context::fpu_state() &
{
  return _fpu_state;
}


/**
 * Switch scheduling context and execution context.
 * @param t Destination thread whose scheduling context and execution context
 *          should be activated.
 */
PROTECTED [[nodiscard]] inline NEEDS [<cassert>, Context::switch_handle_drq]
Context::Switch
Context::schedule_switch_to_locked(Context *t)
{
   // Must be called with CPU lock held
  assert (cpu_lock.test());

  Sched_context::Ready_queue &rq = Sched_context::rq.current();
  // Switch to destination thread's scheduling context
  if (rq.current_sched() != t->sched())
    rq.set_current_sched(t->sched());

  if (t == this) [[unlikely]]
    {
      if constexpr (Config::Fine_grained_cputime && !TAG_ENABLED(sync_clock))
        update_consumed_time();
      return switch_handle_drq();
    }

  return switch_exec_locked(t, Not_Helping);
}

/**
 * Attempt to switch to the target context and reschedule on failure.
 *
 * \param t  Target context to switch to.
 *
 * \pre The CPU lock must be held (hence the _locked suffix).
 */
PUBLIC inline NEEDS [Context::schedule_switch_to_locked]
void
Context::switch_to_locked(Context *t)
{
  if (schedule_switch_to_locked(t) != Switch::Ok) [[unlikely]]
    schedule();
}

/**
 * Deblock and switch to the target context.
 *
 * Deblock the target context's scheduling context and switch to the target
 * context if it can preempt the current context.
 *
 * \param to  Target context to be deblocked and switched to.
 *
 * \returns Whether the target context preempted the current context, i.e. a
 *          switch to the target context was attempted.
 */
PUBLIC inline NEEDS [Context::switch_to_locked]
bool
Context::deblock_and_schedule(Context *to)
{
  if (Sched_context::rq.current().deblock(to->sched(), sched(), true)
        == Reschedule::Yes)
    {
      switch_to_locked(to);
      return true;
    }

  return false;
}


/**
 * Switch to a specific different execution context.
 *        If that context is currently locked, switch to its locker instead
 *        (except if current() is the locker)
 * @pre current() == this  &&  current() != t
 * @param t thread that shall be activated.
 * @param mode helping mode; we either help, don't help or leave the
 *             helping state unchanged
 */
PUBLIC
[[nodiscard]] Context::Switch
Context::switch_exec_locked(Context *t, enum Helping_mode mode)
{
  // Must be called with CPU lock held
  assert (t);
  assert (cpu_lock.test());
  assert (current() != t);
  assert (current() == this);

  // Is t temporarily running on a foreign CPU, due to being helped?
  if (t->running_on_different_cpu()) [[unlikely]]
    {
      // When t currently executes on a foreign CPU, it must of course not
      // execute on its home CPU at the same time. Let the switch fail, and
      // retry when t gets scheduled again.
      if (!t->in_ready_list())
        Sched_context::rq.current().ready_enqueue(t->sched());
      return Switch::Failed;
    }

  LOG_CONTEXT_SWITCH;
  CNT_CONTEXT_SWITCH;

  return _switch_exec_common(t, mode);
}

PUBLIC
Context::Switch
Context::switch_exec_helping(Context *t, Mword const *lock, Mword val)
{
  // Must be called with CPU lock held
  assert (t);
  assert (cpu_lock.test());
  assert (current() != t);
  assert (current() == this);

  // we actually hold locks
  if (!t->need_help(lock, val))
    return Switch::Failed;

  LOG_CONTEXT_SWITCH;

  return _switch_exec_common(t, Helping);
}

/**
 * Implements the actual execution context switch, which is the same for both
 * switch_exec_locked() and switch_exec_helping(), as they only differ in the
 * conditions that must be satisfied for the switch to take place.
 *
 * \note Must not be called directly, only via `switch_exec_locked()` or
 *       `switch_exec_helping()`.
 */
PRIVATE
Context::Switch
Context::_switch_exec_common(Context *t, Helping_mode mode)
{
  // Can only switch to ready threads!
  // Do not require CPU locality here when accessing thread state, as t may
  // temporarily execute on a foreign CPU due being helped.
  if (!(t->state(false) & Thread_ready_mask)) [[unlikely]]
    {
      assert (state(false) & Thread_ready_mask);
      return Switch::Failed;
    }

  // Ensure kernel stack pointer is non-null if thread is ready
  assert (t->_kernel_sp);

  if (get_current_cpu() == home_cpu()) [[likely]]
    update_ready_list();

  t->set_helper(mode);
  t->set_current_cpu(get_current_cpu());
  switch_fpu(t);
  switch_consumed_time(t);
  switch_cpu(t);
  return switch_handle_drq();
}

PUBLIC inline
Context::Ku_mem_ptr<Utcb> const &
Context::utcb() const &
{ return _utcb; }

PUBLIC inline
Context::Ku_mem_ptr<Utcb> const &
Context::utcb() const && = delete;

IMPLEMENT inline NEEDS["globals.h"]
Context *
Context::Context_member::context() const
{ return context_of(this); }

IMPLEMENT inline NEEDS["lock_guard.h", <cassert>]
void
Context::Drq_q::enq(Drq *rq)
{
  assert(cpu_lock.test());
  auto guard = lock_guard(q_lock());
  enqueue(rq);
}

IMPLEMENT inline NEEDS["logdefs.h"]
Reschedule
Context::Drq_q::execute_request(Drq *r, bool local)
{
  Reschedule need_resched = Reschedule::No;
  Context *const self = context();
  if constexpr (0)
    printf("CPU[%2u:%p]: context=%p: handle request for %p (func=%p, arg=%p)\n",
           cxx::int_value<Cpu_number>(current_cpu()),
           static_cast<void *>(current()), static_cast<void *>(context()),
           static_cast<void *>(r->context()), reinterpret_cast<void *>(r->func),
           static_cast<void *>(r->arg));
  if (r->context() == self)
    {
      LOG_TRACE("DRQ handling", "drq", current(), Drq_log,
          l->type = Drq_log::Type::Do_reply;
          l->rq = r;
          l->func = reinterpret_cast<void *>(r->func);
          l->thread = r->context();
          l->target_cpu = current_cpu();
          l->wait = 0;
      );
      //LOG_MSG_3VAL(current(), "hrP", current_cpu(), (Mword)r->context(), (Mword)r->func);
      self->state_change_dirty(~Thread_drq_wait, Thread_ready);
      need_resched |= self->handle_remote_state_change();
      need_resched |= Reschedule::if_zero(self->state() & Thread_ready_mask);
    }
  else
    {
      LOG_TRACE("DRQ handling", "drq", current(), Drq_log,
          l->type = Drq_log::Type::Do_request;
          l->rq = r;
          l->func = reinterpret_cast<void *>(r->func);
          l->thread = r->context();
          l->target_cpu = current_cpu();
          l->wait = 0;
      );

      Drq::Result answer = Drq::done();
      if (r->func != nullptr) [[likely]]
        {
          need_resched |= self->handle_remote_state_change();
          answer = r->func(r, self, r->arg);
        }

      need_resched |= Reschedule::when(answer.need_resched());

      // enqueue answer
      if (!(answer.no_answer()))
        {
          Context *c = r->context();
          if (local)
            {
              c->state_change_dirty(~Thread_drq_wait, Thread_ready);
              return need_resched;
            }
          else
            need_resched |= c->enqueue_drq(r, false);
        }
    }
  return need_resched;
}

IMPLEMENT inline NEEDS["lock_guard.h"]
bool
Context::Drq_q::dequeue(Drq *drq)
{
  auto guard = lock_guard(q_lock());
  if (!drq->queued())
    return false;
  return Queue::dequeue(drq);
}

IMPLEMENT inline NEEDS["mem.h", "lock_guard.h"]
Reschedule
Context::Drq_q::handle_requests()
{
  if constexpr (0)
    printf("CPU[%2u:%p]: > Context::Drq_q::handle_requests() context=%p\n",
           cxx::int_value<Cpu_number>(current_cpu()),
           static_cast<void *>(current()), static_cast<void *>(context()));
  Reschedule need_resched = Reschedule::No;
  while (1)
    {
      Queue_item *qi;
        {
          auto guard = lock_guard(q_lock());
          qi = first();
          if (!qi)
            return need_resched;

          check (Queue::dequeue(qi));
        }

      Drq *r = static_cast<Drq*>(qi);
      if constexpr (0)
        printf("CPU[%2u:%p]: context=%p: handle request for %p (func=%p, arg=%p)\n",
               cxx::int_value<Cpu_number>(current_cpu()),
               static_cast<void *>(current()), static_cast<void *>(context()),
               static_cast<void *>(r->context()), reinterpret_cast<void *>(r->func),
               static_cast<void *>(r->arg));
      need_resched |= execute_request(r, false);
    }
}

/**
 * Check for pending DRQs.
 *
 * \return true if there are DRQs pending, false if not.
 */
PUBLIC inline
bool
Context::drq_pending() const
{ return _drq_q.first(); }

/**
 * Check for pending eager DRQs.
 *
 * \return true if there are eager DRQs pending, false if not.
 */
PUBLIC inline
bool
Context::eager_drq_pending() const
{ return _eager_drq_q.first(); }

PUBLIC inline NEEDS["thread_state.h"]
void
Context::try_finish_migration()
{
  if (state() & Thread_finish_migration)
    {
      state_del_dirty(Thread_finish_migration);
      finish_migration();
    }
}


/**
 * Handle all pending DRQs for this context.
 *
 * \pre The CPU lock must be held: `cpu_lock.test()`
 * \pre The context must be either on the current CPU or on an offline CPU:
 *      `current_cpu() == home_cpu() || !Cpu::online(home_cpu())`
 * \pre If `!Cpu::online(home_cpu())`, the lock of the home CPU's _pending_rqq
 *      must be held: `_pending_rqq.cpu(home_cpu()).q_lock()->is_locked()`
 *
 * \retval Reschedule::Yes if a reschedule is necessary (ready queue changed).
 * \retval Reschedule::No  if no reschedule is necessary.
 */
PUBLIC //inline
Reschedule
Context::handle_drq()
{

  assert(check_for_current_cpu());
  assert(cpu_lock.test());

  Reschedule resched = Reschedule::No;
  Mword st = state();
  if (st & Thread_switch_hazards) [[unlikely]]
    {
      state_del_dirty(Thread_switch_hazards);
      if (st & Thread_finish_migration)
        finish_migration();

      resched |= Reschedule::if_not_zero(st & Thread_need_resched);
    }

  Mem::barrier();
  // Handling eager DRQs here is necessary for certain edge cases, e.g.
  // migrations, where the _pending_rq of a thread is removed from the
  // _pending_rqq, and we rely on handle_drq() to ensure that pending
  // DRQs are executed.
  if (eager_drq_pending())
    resched |= _eager_drq_q.handle_requests();

  if (drq_pending())
    resched |= _drq_q.handle_requests();

  state_del_dirty(Thread_drq_ready);
  resched |= Reschedule::if_zero(state() & Thread_ready_mask);
  return resched;
}

PRIVATE inline
Context::Switch
Context::switch_handle_drq()
{
  if (home_cpu() == get_current_cpu()) [[likely]]
    {
      if (handle_drq() == Reschedule::Yes) [[unlikely]]
        return Switch::Resched;
    }

  return Switch::Ok;
}

/**
 * Get the queue item of the context.
 *
 * \return The queue item of the context.
 *
 * The queue item can be used to enqueue the context to a Queue.
 * a context must be in at most one queue at a time.
 * To figure out the context corresponding to a queue item
 * context_of() can be used.
 */
PUBLIC inline
Queue_item *
Context::queue_item()
{
  return &_drq;
}

/**
 * Apply remote state change.
 *
 * \return Whether reschedule is necessary.
 */
PROTECTED inline NEEDS[Context::handle_remote_state_change_pi_resched]
Reschedule
Context::handle_remote_state_change()
{
  if (!_remote_state_change.pending())
    return Reschedule::No;

  Mword add, del;
    {
      auto guard = lock_guard(_remote_state_change.lock);
      add = access_once(&_remote_state_change.add);
      del = access_once(&_remote_state_change.del);
      _remote_state_change.add = 0;
      _remote_state_change.del = 0;
    }

  Reschedule need_resched = handle_remote_state_change_pi_resched(&add);
  state_change_dirty(~del, add);
  return need_resched;
}

/**
 * Set a new home CPU for the context.
 *
 * \pre The context must be either on the current CPU or on an offline CPU:
 *      `current_cpu() == home_cpu() || !Cpu::online(home_cpu())`
 * \pre The `_pending_rqq` lock of the context's current home CPU must be held,
 *       as that is what protects the home CPU of a context. The only exception
 *       are the per-CPU kernel threads, which get their home CPU set once on
 *       creation.
 *
 * \param cpu  The new home CPU.
 *
 * \note This function needs to be public for technical reasons, but should only
 *       be used by the thread migration and destruction code.
 */
PUBLIC inline
void
Context::set_home_cpu(Cpu_number cpu)
{
  auto guard = lock_guard(_remote_state_change.lock);

  if (_remote_state_change.pending())
    {
      Mword add = access_once(&_remote_state_change.add);
      Mword del = access_once(&_remote_state_change.del);
      _remote_state_change.add = 0;
      _remote_state_change.del = 0;
      state_change_dirty(~del, add);
    }

  write_now(&_home_cpu, cpu);
}


/**
 * Queue a DRQ for changing the contexts state.
 *
 * \param mask bit mask for the state (state &= mask).
 * \param add bits to add to the state (state |= add).
 * \retval Reschedule::Yes if a reschedule is necessary (a de-blocked scheduling
 *                         context can preempt the currently running scheduling
 *                         context) -- this can only happen if `add` has any bit
 *                         of `Thread_ready_mask` set.
 * \retval Reschedule::No  if no reschedule is necessary.
 *
 * This function must be used to change the state of contexts that are
 * potentially running on a different CPU.
 */
PUBLIC inline NEEDS[Context::pending_rqq_enqueue, "thread_state.h"]
Reschedule
Context::xcpu_state_change(Mword mask, Mword add, bool lazy_q = false)
{
  Cpu_number current_cpu = ::current_cpu();
  if (access_once(&_home_cpu) != current_cpu) [[unlikely]]
    {
      auto guard = lock_guard(_remote_state_change.lock);
      if (access_once(&_home_cpu) != current_cpu) [[likely]]
        {
          _remote_state_change.add = (_remote_state_change.add & mask) | add;
          _remote_state_change.del = (_remote_state_change.del & ~add)  | ~mask;
          guard.reset();
          pending_rqq_enqueue();
          return Reschedule::No;
        }
    }

  state_change_dirty(mask, add);
  if (add & Thread_ready_mask)
    return Sched_context::rq.current().deblock(sched(), current()->sched(), lazy_q);
  return Reschedule::No;
}


/**
 * Initiate a DRQ for the context.
 *
 * \param drq   The DRQ request to enqueue (typically the `Context::_drq` member
 *              of the sending context).
 * \param func  The DRQ handler.
 * \param arg   The argument for the DRQ handler.
 * \param wait  On `Drq::Wait`, this function waits for the result of DRQ
 *              handler; on `Drq::No_wait`, this function returns after the DRQ
 *              was enqueued and the DRQ handler is executed asynchronously.
 * \param eager If true, execute the DRQ eagerly, i.e. directly in the remote
 *              requests IPI handler.
 *              If false, execute the DRQ in the context of the target context
 *              when it gets scheduled on its CPU.
 *
 * DRQs are requests that any context can queue to any other context. DRQs are
 * the basic mechanism to initiate actions on remote CPUs in an MP system,
 * however, are also allowed locally.
 * DRQ handlers of pending DRQs are executed by Context::handle_drq() in the
 * context of the target context. Context::handle_drq() is basically called
 * after switching to a context in Context::switch_exec_locked().
 *
 * This function enqueues a DRQ and blocks the current context for a reply DRQ.
 *
 * \pre         Interrupts must be disabled.
 * \pre         The DRQ request must not belong to the target context, i.e.
 *              `drq.context() != this`.
 *
 * \post        If `wait == Drq::Wait`, this function might wait for a remote
 *              DRQ reply and must therefore be considered a potential
 *              preemption point.
 */
PUBLIC inline NEEDS[Context::enqueue_drq, "logdefs.h", "thread_state.h"]
void
Context::drq(Drq *drq, Drq::Request_func *func, void *arg,
             Drq::Wait_mode wait = Drq::Wait, bool eager = false)
{
  if constexpr (0)
    printf("CPU[%2u:%p]: > Context::drq(this=%p, func=%p, arg=%p)\n",
           cxx::int_value<Cpu_number>(current_cpu()),
           static_cast<void *>(current()), static_cast<void *>(this),
           reinterpret_cast<void *>(func), static_cast<void *>(arg));
  Context *cur = current();
  LOG_TRACE("DRQ handling", "drq", cur, Drq_log,
      l->type = Drq_log::Type::Send;
      l->rq = drq;
      l->func = reinterpret_cast<void *>(func);
      l->thread = this;
      l->target_cpu = home_cpu();
      l->wait = wait;
  );
  assert(wait != Drq::Wait || !(cur->state() & Thread_drq_ready) || cur->home_cpu() == home_cpu());
  assert((wait != Drq::Wait && drq != &_drq) || !(cur->state() & Thread_drq_wait));
  assert(!drq->queued());
  assert(drq->context() != this);

  drq->func = func;
  drq->arg = arg;
  if (wait == Drq::Wait)
    cur->state_add_dirty(Thread_drq_wait);

  enqueue_drq(drq, eager);

  while (wait == Drq::Wait && cur->state() & Thread_drq_wait)
    {
      cur->state_del_dirty(Thread_ready_mask);
      cur->schedule();
    }

  LOG_TRACE("DRQ handling", "drq", cur, Drq_log,
      l->type = Drq_log::Type::Done;
      l->rq = drq;
      l->func = reinterpret_cast<void *>(func);
      l->thread = this;
      l->target_cpu = home_cpu();
      l->wait = wait;
  );
}

PUBLIC
Reschedule
Context::kernel_context_drq(Drq::Request_func *func, void *arg)
{
  if (home_cpu() == get_current_cpu()) [[likely]]
    update_ready_list();

  Context *kc = kernel_context(current_cpu());
  if (current() == kc)
    return Reschedule::when(func(nullptr, kc, arg).need_resched());

  Kernel_drq *mdrq = new (&_kernel_drq.current()) Kernel_drq;

  mdrq->src = this;
  mdrq->func  = func;
  mdrq->arg   = arg;
  kc->_drq_q.enq(mdrq);
  return Reschedule::when(schedule_switch_to_locked(kc) != Switch::Ok);
}

/**
 * Initiate a DRQ for this context with the DRQ item of the current context.
 *
 * \see `Context::drq`
 */
PUBLIC inline NEEDS[Context::drq]
void
Context::drq(Drq::Request_func *func, void *arg,
             Drq::Wait_mode wait = Drq::Wait, bool eager = false)
{ return drq(&current()->_drq, func, arg, wait, eager); }

/**
 * Abort a DRQ initiated by this context.
 *
 * Check if the DRQ item of this context, the DRQ sender, is still enqueued
 * in the DRQ queue of another context, the receiver. If yes, abort the DRQ by
 * dequeuing the DRQ item from the queue of the receiver.
 *
 * \return true if DRQ was aborted, false otherwise.
 */
PUBLIC
bool
Context::abort_drq()
{
  // First check if our DRQ item is still queued, because `Queue::dequeue()`
  // does not reset the queue pointer of Queue_item.
  if (!_drq.queued())
    return false;

  // We enqueued the DRQ item in the receiver's DRQ queue. So if we observe that
  // it is still enqueued, even heuristically without holding the queue's lock,
  // we know that at least the receiver is still alive and thus it is safe to
  // try to dequeue the DRQ from its DRQ queue.
  Drq_q *queue = static_cast<Drq_q *>(_drq.queue());

  // If our DRQ item is queued in our own DRQ queue, we know that the DRQ was
  // already executed by the receiver and the response is pending.
  if (queue == &this->_drq_q)
    return false;

  // Otherwise the queue we observed must be the receiver's queue, so we try
  // to dequeue the DRQ from that queue. If it succeeds, we successfully
  // aborted the DRQ, otherwise the receiver is currently executing the DRQ
  // and we have to wait for its response.
  // Note that we do not remove the receiver context from `_pending_rqq`, since
  // that would be racy anyway. The receiver might wake up to an empty DRQ
  // queue, but gracefully handles it.
  return queue->dequeue(&_drq);
}

IMPLEMENT_DEFAULT inline
void
Context::arch_load_vcpu_kern_state(Vcpu_state *, bool)
{}

IMPLEMENT_DEFAULT inline
void
Context::arch_load_vcpu_user_state(Vcpu_state *)
{}

IMPLEMENT_DEFAULT inline
void
Context::arch_vcpu_ext_shutdown()
{}

IMPLEMENT_DEFAULT inline
void
Context::arch_update_vcpu_state(Vcpu_state *)
{}

IMPLEMENT_DEFAULT inline
void
Context::copy_and_sanitize_trap_state(Trap_state *dst,
                                      Trap_state const *src) const
{ dst->copy_and_sanitize(src); }

IMPLEMENT_DEFAULT inline
void
Context::save_fpu_state_to_utcb(Trap_state const *, Utcb *)
{}

//----------------------------------------------------------------------------
IMPLEMENTATION [recover_jmpbuf]:

PUBLIC inline void Context::set_recover_jmpbuf(jmp_buf *b)
{ _recover_jmpbuf = b; }

PUBLIC inline void Context::clear_recover_jmpbuf()
{ _recover_jmpbuf = nullptr; }

PROTECTED inline void Context::longjmp_recover_jmpbuf()
{
  if (_recover_jmpbuf)
    longjmp(*_recover_jmpbuf, 1);
}

//----------------------------------------------------------------------------
IMPLEMENTATION [!recover_jmpbuf]:

PROTECTED inline void Context::longjmp_recover_jmpbuf() {}
PROTECTED inline void Context::clear_recover_jmpbuf() {}

//----------------------------------------------------------------------------
IMPLEMENTATION [!mp]:

#include "warn.h"

PRIVATE inline
void
Context::handle_lock_holder_preemption()
{}

/** Increment lock count.
    @post lock_cnt() > 0 */
PUBLIC inline
void
Context::inc_lock_cnt()
{
  ++_lock_cnt;
}

/** Decrement lock count.
    @pre lock_cnt() > 0
 */
PUBLIC inline
void
Context::dec_lock_cnt()
{
  --_lock_cnt;
}

PRIVATE inline
bool
Context::running_on_different_cpu()
{ return false; }

PRIVATE inline
bool
Context::need_help(Mword const *, Mword)
{ return true; }


PRIVATE inline
void
Context::pending_rqq_enqueue()
{
  if (!Cpu::online(home_cpu()))
    handle_remote_state_change();
}

PUBLIC
Reschedule
Context::enqueue_drq(Drq *rq, bool)
{
  assert (cpu_lock.test());

  LOG_TRACE("DRQ handling", "drq", current(), Drq_log,
      l->type = rq->context() == this
                                 ? Drq_log::Type::Send_reply
                                 : Drq_log::Type::Do_send;
      l->func = reinterpret_cast<void*>(rq->func);
      l->thread = this;
      l->target_cpu = home_cpu();
      l->wait = 0;
      l->rq = rq;
  );

  Reschedule do_sched = _drq_q.execute_request(rq, true);
  if (   access_once(&_home_cpu) == current_cpu()
      && (state() & Thread_ready_mask) && !in_ready_list())
    {
      Sched_context::rq.current().ready_enqueue(sched());
      return Reschedule::Yes;
    }
  return do_sched;
}

PUBLIC inline
void
Context::rcu_wait()
{
  // The UP case does not need to block for the next grace period, because
  // the CPU is always in a quiescent state when the interrupts where enabled
}

//----------------------------------------------------------------------------
INTERFACE [mp]:

#include "queue.h"
#include "queue_item.h"

EXTENSION class Context
{
private:
  friend class Switch_lock;
  friend class Locks_test;

  /**
   * The running-under-lock state machine.
   *
   * This state machine handles state transitions for the
   * Context::_running_under_lock variable to ensure correct multi-
   * processor helping semantics.
   *
   * We use three states:
   * 1. `Not_running` --- The thread is not running on a foreign CPU. However,
   *    it might be running on its home CPU without holding any helping lock.
   * 2. `Trying` --- A thread on a foreign CPU has the intention to start
   *    helping but has yet to evaluate if this thread owns the desired lock.
   * 3. `Running` --- This thread is running on a CPU while usually holding
   *    at least one helping lock.
   */
  class Running_under_lock
  {
    friend class Locks_test; // Locks_test::test_switch_lock_acquire_free()

    // FIXME: could be a byte, but nee cas byte for that
    enum State : Mword
    {
      Not_running = 0,
      Trying      = 1,
      Running     = 2,
    };

    State _s;

  public:
    /**
     * Atomic transition from `Not_running` to `Trying`.
     *
     * \retval true, on success. This means no other thread is currently
     *         helping or trying to help. However, the thread might
     *         currently execute on its home CPU.
     * \retval false, another thread is currently helping or trying to help.
     *         This means the helper shall retry to grab the helping lock.
     *
     * Must be used by a potential helper thread before double checking
     * if this thread owns the desired lock. If yes, then
     * Running_under_lock::help() must be called before helping starts.
     * If no, Running_under_lock::reset() must be called.
     */
    bool try_to_help()
    {
      if (_s != Not_running)
        return false; // either running or already trying

      bool ret = cas(&_s, Not_running, Trying);
      if (ret)
        Mem::mp_acquire();
      return ret;
    }

    /**
     * Atomic transition from `Not_running` to `Running`.
     *
     * \pre Must be called by the current thread on its own
     *      `_running_under_lock` member only.
     *
     * \retval true, on success. This means no other thread is currently
     *         helping or trying to help.
     * \retval false, another thread is currently trying to help. This means
     *         the caller must wait before grabbing the first lock until the
     *         potential helper aborted its helping.
     */
    bool try_dispatch()
    {
      if (access_once(&_s) != Not_running)
        return false;

      bool ret = cas(&_s, Not_running, Running);
      if (ret)
        Mem::mp_acquire();
      return ret;
    }

    /**
     * Transition from Trying to Running.
     *
     * Before calling this method Running_under_lock::try_to_help() must
     * have returned success.
     */
    void help() { write_now(&_s, Running); }

    /**
     * Dirty transition to Not_running.
     *
     * This method is to be used to abort an unsuccessful attempt to help
     * or after clearing the last lock when running on the home CPU.
     */
    void reset()
    {
      Mem::mp_release();
      write_now(&_s, Not_running);
    }

    /**
     * Safe transition from Running to Not_running.
     *
     * This method has to be used to safely mark a thread as not running
     * in the preemption code (after switching away from this thread).
     */
    void preempt()
    {
      if (_s == Running)
        {
          Mem::mp_release();
          write_now(&_s, Not_running);
        }
    }

    /// Check the current running under lock state.
    explicit operator bool () const { return _s != Not_running; }
  };

  /**
   * Synchronization variable for multi-processor helping.
   *
   * This variable in combination with the _lock_cnt variable is used to
   * synchronize dispatching of this context during cross-processor helping.
   */
  Running_under_lock _running_under_lock;

protected:

  /**
   * Request queue for per-CPU pending requests.
   *
   * Used for cross-CPU migration, cross-CPU state change (xcpu_state_change()),
   * and cross-CPU DRQ execution (Context::enqueue_drq()).
   */
  class Pending_rqq : public Queue
  {
  public:
    Reschedule handle_requests(Context **);
  };

  class Pending_rq : public Queue_item, public Context_member
  {} _pending_rq;

  static Per_cpu<Pending_rqq> _pending_rqq;
};

//----------------------------------------------------------------------------
IMPLEMENTATION [mp]:

#include "cpu_call.h"
#include "globals.h"
#include "ipi.h"
#include "lock_guard.h"
#include "mem.h"

DEFINE_PER_CPU Per_cpu<Context::Pending_rqq> Context::_pending_rqq;

PRIVATE inline
void
Context::handle_lock_holder_preemption()
{
  assert (current() != this);
  _running_under_lock.preempt();
}

/** Increment lock count.
    @post lock_cnt() > 0 */
PUBLIC inline
void
Context::inc_lock_cnt()
{
  write_now(&_lock_cnt, _lock_cnt + 1);
}

/** Decrement lock count.
    @pre lock_cnt() > 0
 */
PUBLIC inline
void
Context::dec_lock_cnt()
{
  int ncnt = _lock_cnt - 1;
  write_now(&_lock_cnt, ncnt);
  if (ncnt == 0 && home_cpu() == current_cpu()) [[likely]]
    {
      Mem::mp_wmb();
      _running_under_lock.reset();
    }
}

PRIVATE inline
bool
Context::running_on_different_cpu()
{
  if (access_once(&_lock_cnt) == 0
      && !access_once(&_running_under_lock)) [[likely]]
    return false;

  if (!_running_under_lock.try_dispatch()) [[unlikely]]
    return true;

  if (access_once(&_lock_cnt) == 0) [[unlikely]]
    _running_under_lock.reset();

  return false;
}

PRIVATE inline
bool
Context::need_help(Mword const *lock, Mword val)
{
  if (!_running_under_lock.try_to_help()) [[unlikely]]
    return false;

  // double check if the lock is held by us
  if (access_once(&_lock_cnt) != 0 && access_once(lock) == val) [[likely]]
    {
      _running_under_lock.help();
      return true;
    }

  _running_under_lock.reset();
  return false;
}

/**
 * Wakeup all contexts with pending DRQs.
 *
 * This function wakes up all context from the pending queue.
 */
IMPLEMENT
Reschedule
Context::Pending_rqq::handle_requests(Context **mq)
{
  //LOG_MSG_3VAL(current(), "phq", current_cpu(), 0, 0);
  if constexpr (0) // Intentionally disabled, only used for diagnostics
    printf("CPU[%2u:%p]: Context::Pending_rqq::handle_requests() this=%p\n",
           cxx::int_value<Cpu_number>(current_cpu()),
           static_cast<void *>(current()), static_cast<void *>(this));
  Reschedule resched = Reschedule::No;
  Context *curr = current();
  while (1)
    {
      Context *c;
        {
          auto guard = lock_guard(q_lock());
          Queue_item *qi = first();
          if (!qi)
            return resched;

          check (dequeue(qi));
          c = static_cast<Context::Pending_rq *>(qi)->context();
        }

      assert(c->check_for_current_cpu());

      resched |= c->handle_remote_state_change();
      if (c->_migration != nullptr) [[unlikely]]
        {
          // if the currently executing thread shall be migrated we must defer
          // this until we have handled the whole request queue, otherwise we
          // would miss the remaining requests or execute them on the wrong CPU.
          if (c != curr)
            {
              // we can directly migrate the thread...
              resched |= c->initiate_migration();

              Cpu_number const cpu = current_cpu();
              // if migrated away skip the resched test below
              if (access_once(&c->_home_cpu) != cpu)
                continue;
            }
          else
            *mq = c;
        }
      else
        c->try_finish_migration();

      if (c->eager_drq_pending())
        c->_eager_drq_q.handle_requests();

      if (c->drq_pending()) [[likely]]
        {
          if (c != curr) [[likely]]
            c->state_add_dirty(Thread_drq_ready);
          else
            resched |= c->handle_drq();
        }

      if (c != curr && (c->state() & Thread_ready_mask)) [[likely]]
        {
          Sched_context *cs = (curr->home_cpu() == curr->get_current_cpu())
                            ? curr->sched()
                            : nullptr;

          resched |= Sched_context::rq.current().deblock(c->sched(), cs);
        }
    }
}

PUBLIC static inline NEEDS["cpu_call.h"]
bool
Context::take_cpu_offline(bool drain_rqq = false)
{
  assert(!Proc::interrupts());

  Cpu_number cpu = current_cpu();

  for (;;)
    {
      auto &q = _pending_rqq.current();

        {
          auto guard = lock_guard(q.q_lock());

          if (!q.first())
            {
              Cpu::cpus.current().set_offline();
              break;
            }

          if (!drain_rqq)
            return false;
        }

      // Pending_rqq::handle_requests must be called without the
      // queue lock held.
      Context *migration_q = nullptr;
      q.handle_requests(&migration_q);
      // assume we run from the idle thread, and the idle thread does
      // never migrate so `migration_q` must be 0
      assert (!migration_q);
    }

  Mem::mp_mb();

  // As the interrupts are disabled (this is acceptable as this function is
  // called during system suspend only), the loop safely drains all the RCU
  // queues of the current CPU without race conditions. And the enter_idle()
  // does safely remove the CPU from the list of active CPUs.
  while (Rcu::has_pending_work(cpu))
    {
      Rcu::do_pending_work(cpu);
      Proc::pause();
    }
  Rcu::enter_idle(cpu);

  Cpu_call::handle_global_requests();

  return true;
}

PUBLIC static inline
void
Context::take_cpu_online()
{
  assert(!Proc::interrupts());

    {
      // DRQ execution on offline CPUs and thread migrations are synchronized
      // through the lock of the CPU's _pending_rqq. Thus we must call
      // set_online() under that lock.
      auto guard = lock_guard(_pending_rqq.current().q_lock());
      Cpu::cpus.current().set_online();
    }

  Rcu::leave_idle(current_cpu());
}

PRIVATE
void
Context::pending_rqq_enqueue()
{
  bool ipi = false;
  // read cpu again we may've been migrated meanwhile
  Cpu_number cpu = access_once(&_home_cpu);
  Queue &q = Context::_pending_rqq.cpu(cpu);

    {
      auto guard = lock_guard(q.q_lock());

      // migrated between getting the lock and reading the CPU, so the
      // new CPU is responsible for executing our request
      if (access_once(&_home_cpu) != cpu)
        return;

      if (!Cpu::online(cpu))
        {
          handle_remote_state_change();
          return;
        }

      if (!_pending_rq.queued())
        {
          if (!q.first())
            ipi = true;

          q.enqueue(&_pending_rq);
        }
    }

  if (ipi)
    Ipi::send(Ipi::Request, current_cpu(), cpu);
}

/**
 * Execute given DRQ for this context, must be on current or offline CPU.
 *
 * \param rq           DRQ to execute.
 * \param offline_cpu  Whether home CPU of context is an offline CPU.
 *
 * \pre The context must be either on the current CPU or on an offline CPU:
 *      `home_cpu() == current_cpu() || offline_cpu`
 * \pre If offline_cpu is true, the lock of the home CPU's _pending_rqq must be
 *      held: `_pending_rqq.cpu(home_cpu()).q_lock()->is_locked()`
 *
 * \retval Reschedule::Yes if a reschedule is necessary (ready queue changed).
 * \retval Reschedule::No  if no reschedule is necessary.
 *
 * \post The DRQ function might be preemptible for local DRQ execution, i.e.
 *       `home_cpu() == current_cpu()`, in that case the home CPU can change.
 */
PRIVATE inline
Reschedule
Context::_execute_drq(Drq *rq, bool offline_cpu = false)
{
  Reschedule do_sched = _drq_q.execute_request(rq, true);

  // The DRQ function executed above might be preemptible in the case
  // of local execution. For example the IRQ shortcut in
  // Irq_sender::handle_remote_hit().
  if (!offline_cpu && home_cpu() != current_cpu()) [[unlikely]]
    return Reschedule::No;

  if (!in_ready_list() && (state(false) & Thread_ready_mask))
    {
      if (offline_cpu) [[unlikely]]
        Sched_context::rq.cpu(home_cpu()).ready_enqueue(sched());
      else
        Sched_context::rq.current().ready_enqueue(sched());
      return Reschedule::Yes;
    }

  return do_sched;
}

/**
 * Dequeue given DRQ from DRQ queue of this context, must be on current or
 * offline CPU, update the context's DRQ ready state and execute the DRQ.
 *
 * \param rq           DRQ to execute.
 * \param offline_cpu  Whether home CPU of context is an offline CPU.
 * \pre The context must be either on the current CPU or on an offline CPU:
 *      `home_cpu() == current_cpu() || offline_cpu`
 * \pre if (offline_cpu) _pending_rqq.cpu(home_cpu()).q_lock() must be held.
 *
 * \retval Reschedule::Yes if a reschedule is necessary (ready queue changed).
 * \retval Reschedule::No  if no reschedule is necessary.
 *
 * \post The DRQ function might be preemptible for local DRQ execution, i.e.
 *       `home_cpu() == current_cpu()`, in that case the home CPU can change.
 */
PRIVATE inline
Reschedule
Context::_deq_exec_drq(Drq *rq, bool offline_cpu = false)
{
  if (!_drq_q.dequeue(rq) && !_eager_drq_q.dequeue(rq))
    {
      if (!drq_pending())
        {
          // Always clear Thread_drq_ready, even if no DRQ is pending, because
          // it might still be set if the DRQ was aborted in the meantime.
          if (state(false) & Thread_drq_ready) [[unlikely]]
            state_del_dirty(Thread_drq_ready);
        }

      return Reschedule::No; // already handled
    }

  if (!drq_pending())
    {
      if (state(false) & Thread_drq_ready) [[unlikely]]
        state_del_dirty(Thread_drq_ready);
    }

  return _execute_drq(rq, offline_cpu);
}

PUBLIC
Reschedule
Context::enqueue_drq(Drq *rq, bool eager)
{
  assert (cpu_lock.test());

  Cpu_number cpu = access_once(&_home_cpu);
  Cpu_number current_cpu = ::current_cpu();

  LOG_TRACE("DRQ handling", "drq", current(), Drq_log,
      l->type = rq->context() == this
                                 ? Drq_log::Type::Send_reply
                                 : Drq_log::Type::Do_send;
      l->func = reinterpret_cast<void*>(rq->func);
      l->thread = this;
      l->target_cpu = cpu;
      l->wait = 0;
      l->rq = rq;
  );

  if (cpu == current_cpu) [[unlikely]]
    return _execute_drq(rq);

  if (eager)
    _eager_drq_q.enq(rq);
  else
    _drq_q.enq(rq);

  // re-read the cpu number, we may have been migrated. We need to be sure to
  // signal the right CPU that there is work for us.
  cpu = access_once(&_home_cpu);

  // check if we migrated to the current_cpu, in this case we have to execute
  // the DRQ directly
  if (cpu == current_cpu) [[unlikely]]
    return _deq_exec_drq(rq);

  bool ipi = false;

    {
      Queue &q = Context::_pending_rqq.cpu(cpu);
      auto guard = lock_guard(q.q_lock());

      // migrated between getting the lock and reading the CPU, so the
      // new CPU is responsible for executing our request
      if (access_once(&_home_cpu) != cpu)
        return Reschedule::No;

      if (!Cpu::online(cpu)) [[unlikely]]
        return _deq_exec_drq(rq, true);

      if (!_pending_rq.queued())
        {
          if (!q.first())
            ipi = true;

          q.enqueue(&_pending_rq);
        }
    }

  if (ipi)
    Ipi::send(Ipi::Request, current_cpu, cpu);

  return Reschedule::No;
}

/**
 * Block and wait for the next grace period.
 */
PUBLIC inline NEEDS["cpu_lock.h", "lock_guard.h"]
void
Context::rcu_wait()
{
  auto guard = lock_guard(cpu_lock);
  state_change_dirty(~Thread_ready, Thread_rcu_wait);
  Rcu::call(this, &rcu_unblock);
  while (state() & Thread_rcu_wait)
    {
      state_del_dirty(Thread_ready);
      schedule();
    }
}

PRIVATE static
Reschedule
Context::rcu_unblock(Rcu_item *i)
{
  assert(cpu_lock.test());
  return static_cast<Context*>(i)->xcpu_state_change(~Thread_rcu_wait, Thread_ready);
}

// ------------------------------------------------------------------------
IMPLEMENTATION [jdb && (!fine_grained_cputime || !sync_clock)]:

/**
 * Return consumed CPU time for the kernel debugger, see consumed_time().
 */
PUBLIC inline
Cpu_time
Context::consumed_time_jdb()
{ return consumed_time(); }

// ------------------------------------------------------------------------
IMPLEMENTATION [!fine_grained_cputime || !sync_clock]:

/**
 * Add to consumed CPU time.
 * @param quantum Implementation-specific time quantum (TSC ticks or usecs)
 */
PUBLIC inline
void
Context::consume_time(Clock::Time quantum)
{
  _consumed_time += quantum;
}

/**
 * Update consumed CPU time during each context switch and when reading out the
 * current thread's consumed CPU time.
 */
IMPLEMENT inline NEEDS ["cpu.h"]
void
Context::update_consumed_time()
{
  if constexpr (Config::Fine_grained_cputime)
    consume_time(_clock.current().delta());
}

IMPLEMENT inline NEEDS ["config.h", "cpu.h"]
Cpu_time
Context::consumed_time()
{
  if constexpr (Config::Fine_grained_cputime)
    return _clock.cpu(home_cpu()).us(_consumed_time);

  return _consumed_time;
}

PRIVATE inline NEEDS [Context::update_consumed_time]
void
Context::switch_consumed_time(Context *)
{ update_consumed_time(); }

PROTECTED inline
void
Context::start_consumed_time()
{}

// ------------------------------------------------------------------------
IMPLEMENTATION [jdb && fine_grained_cputime && sync_clock]:

/**
 * Return consumed CPU time for the kernel debugger.
 *
 * Unlike consumed_time() it never waits for the CPU the context runs on,
 * which the debugger may have stopped in the middle of an update.
 */
PUBLIC inline NEEDS ["cpu.h", Context::consumed_cycles,
                     Context::read_encoded_consumed_time_jdb]
Cpu_time
Context::consumed_time_jdb()
{
  return _clock.cpu(home_cpu())
    .us(consumed_cycles(read_encoded_consumed_time_jdb()));
}

// ------------------------------------------------------------------------
IMPLEMENTATION [jdb && fine_grained_cputime && sync_clock && 64bit]:

/**
 * Do the same as any reader.
 */
PRIVATE inline
Unsigned64
Context::read_encoded_consumed_time_jdb() const
{ return read_encoded_consumed_time(); }

// ------------------------------------------------------------------------
IMPLEMENTATION [jdb && fine_grained_cputime && sync_clock && 32bit]:

/**
 * Read the encoded consumed time without a Seq_lock. For 32-bit, the halves
 * may be from different updates when the debugger stopped the writer in
 * between.
 */
PRIVATE inline
Unsigned64
Context::read_encoded_consumed_time_jdb() const
{ return read_encoded_consumed_time(); }

// ------------------------------------------------------------------------
IMPLEMENTATION [fine_grained_cputime && sync_clock]:

/**
 * Nothing to do.
 */
PUBLIC inline
void
Context::consume_time(Clock::Time)
{}

/**
 * Nothing to do, _encoded_consumed_time is always up to date.
 */
IMPLEMENT inline
void
Context::update_consumed_time()
{}

// consumed_cycles() can return a value that is too high when the context stops
// on its CPU at the same timeas being read. A later call then reads the lower
// stored value. _reported_consumed_time keeps the returned value from
// decreasing.
IMPLEMENT inline NEEDS ["cpu.h", Context::consumed_cycles,
                        Context::read_encoded_consumed_time]
Cpu_time
Context::consumed_time()
{
  Clock::Time c;

  do
    {
      c = consumed_cycles(read_encoded_consumed_time());

      // If c == ~0, the counter value was older than the start of the current
      // run. The repeated read fails again only if the context starts another
      // run in between.
    }
  while (c == ~Clock::Time{0});

  return _clock.cpu(home_cpu()).us(_reported_consumed_time.update(c));
}

/**
 * Stop the consumed CPU time of this context and start the one of `t`.
 */
PRIVATE inline NEEDS [Context::start_running, Context::stop_running]
void
Context::switch_consumed_time(Context *t)
{
  Clock::Time now = _clock.current().read_counter();
  stop_running(now);
  t->start_running(now);
}

/**
 * Start the consumed CPU time of the current context of a starting CPU.
 */
PROTECTED inline NEEDS [Context::start_running]
void
Context::start_consumed_time()
{ start_running(_clock.current().read_counter()); }

/**
 * Mark the context as running since `now`.
 */
PRIVATE inline NEEDS [Context::write_encoded_consumed_time]
void
Context::start_running(Clock::Time now)
{
  Clock::Time consumed = _encoded_consumed_time >> 1;
  write_encoded_consumed_time(((consumed - now) << 1) | 1);
}

/**
 * Mark the context as not running since `now`.
 *
 * There is a race here where a reader may use a more recent now with the still
 * running state. The error is expected to be small (this code is executed with
 * interrupts disabled), and avoiding it incurs undue overhead.
 */
PRIVATE inline NEEDS [Context::write_encoded_consumed_time]
void
Context::stop_running(Clock::Time now)
{
  Clock::Time consumed = (_encoded_consumed_time >> 1) + now;
  write_encoded_consumed_time(consumed << 1);
}

/**
 * Return the consumed clock cycles including the current run, based on the
 * provided encoded consumed time.
 *
 * Can be called on any CPU.
 */
PRIVATE inline
Clock::Time
Context::consumed_cycles(Unsigned64 w) const
{
  if (!(w & 1))
    return w >> 1;

  // The counter can be read before w. If the context started its run after
  // that, the sum can be negative. The arithmetic shift extends the sign of the
  // stored difference to bit 63.
  Unsigned64 consumed = static_cast<Unsigned64>(static_cast<Signed64>(w) >> 1)
                        + _clock.current().read_counter();
  return (consumed >> 63) ? ~Unsigned64{0} : consumed;
}

// ------------------------------------------------------------------------
IMPLEMENTATION [fine_grained_cputime && sync_clock && 64bit]:

PRIVATE inline
void
Context::write_encoded_consumed_time(Unsigned64 w)
{ atomic_store_relaxed(&_encoded_consumed_time, w); }

PRIVATE inline
Unsigned64
Context::read_encoded_consumed_time() const
{ return atomic_load_relaxed(&_encoded_consumed_time); }

// ------------------------------------------------------------------------
IMPLEMENTATION [fine_grained_cputime && sync_clock && 32bit]:

PRIVATE inline
void
Context::write_encoded_consumed_time(Unsigned64 w)
{
  _encoded_consumed_time_lock.lock_write();
  write_now(&_encoded_consumed_time, w);
  _encoded_consumed_time_lock.unlock_write();
}

PRIVATE inline
Unsigned64
Context::read_encoded_consumed_time() const
{
  return _encoded_consumed_time_lock.read(
    [&]() { return access_once(&_encoded_consumed_time); });
}

// ------------------------------------------------------------------------
IMPLEMENTATION [tickless_idle]:

#include "rcupdate.h"
#include "mem_space.h"
#include "timeslice_timeout.h"
#include "tlbs.h"

/**
 * Prepare the local CPU to enter tickless idle mode.
 *
 * \note The function can be called repeatedly, regardless of whether the CPU is
 *       already in tickless idle mode or not.

 * \param cpu  The local CPU that prepares for tickless idle mode.
 *
 * \retval true if the local CPU is ready for tickless idle.
 * \retval false if the local CPU is not ready for tickless idle.
 */
PROTECTED static
bool
Context::enter_tickless_idle(Cpu_number cpu = current_cpu())
{
  if (Rcu::has_pending_work(cpu))
    return false;

  Rcu::enter_idle(cpu);
  Mem_space::disable_tlb(cpu);
  Tlb::flush_all_cpu(cpu);

  if (Config::scheduler_one_shot())
    {
      // Reprogram the one-shot timer ignoring the idle thread's timeslice
      // timeout and without the Rcu_grace_period limit.
      Timeout_q::timeout_queue.cpu(cpu).update_timer(Timer::Infinite_timeout,
                                                     timeslice_timeout.cpu(cpu));
    }

  return true;
}

/**
 * Let the local CPU leave tickless idle mode.
 *
 * \note The CPU does not need to be in tickless idle mode to call this function.
 *
 * \param cpu  The local CPU that leaves tickless idle mode.
 */
PROTECTED static
void
Context::leave_tickless_idle(Cpu_number cpu = current_cpu())
{
  if (Rcu::suspended_from_rcu(cpu))
    {
      if (Config::scheduler_one_shot())
        {
          // Reprogram the one-shot timer with the Rcu_grace_period limit.
          Unsigned64 next_rcu = Timer::system_clock() + Config::Rcu_grace_period;
          Timeout_q::timeout_queue.cpu(cpu).update_timer(next_rcu);
        }

      Mem_space::enable_tlb(cpu);
      Mem_space::reload_current();
      Rcu::leave_idle(cpu);
    }
}

//----------------------------------------------------------------------------
IMPLEMENTATION [!prio_inherit]:

PRIVATE inline
Reschedule
Context::handle_remote_state_change_pi_resched(Mword *)
{
  return Reschedule::No;
}

PROTECTED inline
void
Context::release_owned_pi_mutexes()
{}

//----------------------------------------------------------------------------
IMPLEMENTATION [prio_inherit]:

PRIVATE inline
Reschedule
Context::handle_remote_state_change_pi_resched(Mword *add)
{
  if (*add & Thread_pi_resched) [[unlikely]]
    {
      *add &= ~Thread_pi_resched;

      // Do we need to acquire lock here when accessing pi_effective_prio() to
      // ensure it is up to date?
      // I don't think so, having acquire _remote_state_change.lock in
      // handle_remote_state_change() should be sufficient, since whenever
      // someone else changes our prio, they need to call xcpu_pi_update_prio().
      // For that they take that lock, thus making the changed prio visible to us.
      ready_queue_update_prio(pi_effective_prio());
      return Reschedule::when(dominates_current());
    }

  return Reschedule::No;
}

PUBLIC inline
void
Context::ready_queue_update_prio(unsigned short prio)
{
  // Must only be done on home CPU or in DRQ context of thread.
  assert(home_cpu() == current_cpu() || !Cpu::online(home_cpu()));
  // Currently always the case (the multi sched context feature is inactive).
  assert(sched() == sched_context());

  Sched_context *sched = sched_context();
  if (!sched->in_ready_list()) [[unlikely]]
    {
      sched->set_prio(prio);
      return;
    }

  auto &rq = Sched_context::rq.cpu(home_cpu());
  rq.ready_dequeue(sched);
  sched->set_prio(prio);
  // NOTE: Always enqueues to the front.
  rq.ready_enqueue(sched);
}

/**
 * Check whether this context dominates the scheduling context currently
 * executing on the current CPU.
 *
 * \note Derived from Sched_context::Ready_queue::deblock.
 */
PUBLIC inline
bool
Context::dominates_current()
{
  Cpu_number const cpu = current_cpu();
  if (access_once(&_home_cpu) != cpu) [[likely]]
    return false;

  auto &rq = Sched_context::rq.current();
  Sched_context *sc = sched_context();
  Sched_context *cs = rq.current_sched();
  Sched_context *crs = current()->sched();

  if (sc == cs)
    return !crs || sc->dominates(crs);

  return (!cs || sc->dominates(cs)) && (!crs || sc->dominates(crs));
}

/**
 * Update the ready queue with new effective PI priority of the thread.
 *
 * \param prio        Effective priority, read while holding _pi_chain_lock.
                      Only used if context's home CPU is the current CPU.
 * \param make_ready  Transition context from Thread_pi_mutex_wait to Thread_ready.
 *
 * \returns True if a reschedule is necessary (a de-blocked or re-prioritized
 *          scheduling context can preempt the currently running scheduling
 *          context).
 *
 * \note This function is a preemption point if make_ready=true.
 *
 * This function must be used to update the prio of contexts that are
 * potentially running on a different CPU.
 *
 * The invariant ensuring that the effective PI priority is always up-to-date,
 * even though xcpu_pi_update_prio() is invoked without holding the
 * _pi_chain_lock:
 *   - If home CPU is current CPU, there must be no preemption between reading
 *     the effective prio (under _pi_chain_lock) and invoking
 *     xcpu_pi_update_prio(). This ensures that the xcpu_pi_update_prio() call
 *     following a concurrent update of the context's effective prio from a
 *     remote CPU is guaranteed to be applied only AFTER our call.
 *   - If home CPU is a remote CPU, then the _remote_state_change.lock ensures
 *     that the updated effective prio is observable in
 *     `Context::handle_remote_state_change()`.
 */
PUBLIC inline NEEDS[Context::pending_rqq_enqueue, "thread_state.h"]
Reschedule
Context::xcpu_pi_update_prio(unsigned short prio, bool make_ready = false)
{
  Cpu_number current_cpu = ::current_cpu();
  if (access_once(&_home_cpu) != current_cpu) [[unlikely]]
    {
      auto guard = lock_guard(_remote_state_change.lock);
      if (access_once(&_home_cpu) != current_cpu) [[likely]]
        {
          Mword add = Thread_pi_resched;
          Mword del = 0;
          if (make_ready)
            {
              add |= Thread_ready;
              del |= Thread_pi_mutex_wait;
            }
          _remote_state_change.add |= add;
          _remote_state_change.del = (_remote_state_change.del & ~add) | del;
          guard.reset();
          pending_rqq_enqueue();
          return Reschedule::No;
        }
    }

  ready_queue_update_prio(prio);

  if (make_ready)
    {
      state_change_dirty(~Thread_pi_mutex_wait, Thread_ready);
      return Sched_context::rq.current().deblock(sched(), current()->sched(),
                                                 false);
    }
  else
    return Reschedule::when(dominates_current());
}

/**
 * Release mutexes owned by a thread when the thread gets killed.
 *
 * \pre `cpu_lock` must be held.
 *
 * \note This function is a preemption point.
 */
PROTECTED
void
Context::release_owned_pi_mutexes()
{
  for (;;)
    {
      Pi_mutex_iface *pi_mutex;
        {
          auto g = lock_guard(_pi_owned_mutexes.lock());
          Prio_list_elem *elem = _pi_owned_mutexes.first();
          if (!elem)
            return;

          pi_mutex = static_cast<Pi_mutex_iface *>(elem);
        }

      // Actually removing the mutexes is done under _pi_chain_lock. This works
      // because once we see a Pi_mutex in our owned_mutexes list, we as the
      // owner are the only one that can release it. So we know that a mutex
      // will never vanish, only new ones can appear, due to someone declaring
      // us as fast path owner.
      pi_mutex->release_owner_on_kill(this);

      Proc::preemption_point();
    }
}

//----------------------------------------------------------------------------
IMPLEMENTATION [fpu && lazy_fpu]:

#include "fpu.h"

PUBLIC inline NEEDS ["fpu.h"]
void
Context::spill_fpu()
{
  // If we own the FPU, we should never be getting an "FPU unavailable" trap
  assert (Fpu::fpu.current().owner() == this);
  assert (state() & Thread_fpu_owner);
  assert (fpu_state().valid());

  // Save the FPU state of the previous FPU owner (lazy) if applicable
  Fpu::save_state(fpu_state().get());
  state_del_dirty(Thread_fpu_owner);
}

/**
 * When switching away from the FPU owner, disable the FPU to cause
 * the next FPU access to trap.
 * When switching back to the FPU owner, enable the FPU so we don't
 * get an FPU trap on FPU access.
 */
IMPLEMENT inline NEEDS ["fpu.h"]
void
Context::switch_fpu(Context *t)
{
  Fpu &f = Fpu::fpu.current();
  if (f.is_owner(this))
    f.disable();
  else if (f.is_owner(t) && !(t->state() & Thread_vcpu_fpu_disabled))
    f.enable();
}

PUBLIC inline NEEDS["fpu.h"]
void
Context::spill_fpu_if_owner()
{
  // spill FPU state into memory before migration
  if (!(state() & Thread_fpu_owner))
    return;

  Fpu &f = Fpu::fpu.current();

  if (current() != this)
    f.enable();

  spill_fpu();
  f.set_owner(nullptr);
  f.disable();
}

PUBLIC static
void
Context::spill_current_fpu()
{
  Fpu &f = Fpu::fpu.current();
  if (f.owner())
    {
      f.enable();
      f.owner()->spill_fpu();
      f.set_owner(nullptr);
      f.disable();
    }
}


PUBLIC inline NEEDS["fpu.h"]
void
Context::release_fpu_if_owner()
{
  // If this context owns the FPU, no one owns it now
  Fpu &f = Fpu::fpu.current();
  if (f.is_owner(this))
    {
      f.set_owner(nullptr);
      f.disable();
    }
}

IMPLEMENT inline
void
Context::restore_fpu_on_resume()
{}

//----------------------------------------------------------------------------
IMPLEMENTATION [fpu && !lazy_fpu]:

#include "fpu.h"

PUBLIC inline NEEDS ["fpu.h"]
void
Context::spill_fpu()
{
  assert (fpu_state().valid());

  // Save the FPU state of the previous FPU owner
  Fpu::save_state(fpu_state().get());
}

IMPLEMENT inline NEEDS ["fpu.h"]
void
Context::switch_fpu(Context *t)
{
  Fpu &f = Fpu::fpu.current();

  if (state() & Thread_vcpu_fpu_disabled)
    f.enable();

  spill_fpu();
  f.restore_state(t->fpu_state().get());

  if (t->state() & Thread_vcpu_fpu_disabled)
    f.disable();
}

PUBLIC inline
void
Context::spill_fpu_if_owner()
{
  if (current() != this)
    return;

  spill_fpu();
}

PUBLIC static
void
Context::spill_current_fpu()
{
  current()->spill_fpu();
}

PUBLIC inline
void
Context::release_fpu_if_owner()
{}

IMPLEMENT
void
Context::restore_fpu_on_resume()
{
  Fpu &f = Fpu::fpu.current();
  f.restore_state(current()->fpu_state().get());
}

//----------------------------------------------------------------------------
IMPLEMENTATION [!fpu]:

PUBLIC inline
void
Context::spill_fpu_if_owner()
{}

PUBLIC static
void
Context::spill_current_fpu()
{}

PUBLIC inline
void
Context::spill_fpu()
{}

PUBLIC inline
void
Context::release_fpu_if_owner()
{}

IMPLEMENT inline
void
Context::switch_fpu(Context *)
{}

IMPLEMENT inline
void
Context::restore_fpu_on_resume()
{}

//----------------------------------------------------------------------------
INTERFACE [debug]:

#include "tb_entry.h"

/** logged context switch. */
class Tb_entry_ctx_sw : public Tb_entry
{
public:
  using Tb_entry::_ip;

  Context const *dst;		///< switcher target
  Address kernel_ip;
  Mword lock_cnt;
  Space const *from_space;
  Sched_context const *from_sched;
  Mword from_prio;
  void print(String_buffer *buf) const;
};
static_assert(sizeof(Tb_entry_ctx_sw) <= Tb_entry::Tb_entry_size);


// --------------------------------------------------------------------------
IMPLEMENTATION [debug]:

#include "kobject_dbg.h"
#include "string_buffer.h"

PUBLIC inline
Mword *
Context::get_kernel_sp() const
{
  return _kernel_sp;
}

IMPLEMENT
void
Context::Drq_log::print(String_buffer *buf) const
{
  static char const *const _types[] =
    { "send", "do send", "do request", "send reply", "do reply", "done" };

  char const *t = "unk";
  if (static_cast<unsigned>(type) < cxx::size(_types))
    t = _types[static_cast<unsigned>(type)];

  buf->printf("%s(%s) rq=%p to ctxt=%lx/%p (func=%p) cpu=%u",
      t, wait ? "wait" : "no-wait", static_cast<void const *>(rq),
      Kobject_dbg::pointer_to_id(thread), static_cast<void *>(thread), func,
      cxx::int_value<Cpu_number>(target_cpu));
}

// context switch
IMPLEMENT
void
Tb_entry_ctx_sw::print(String_buffer *buf) const
{
  Context *sctx = nullptr;
  Mword sctxid = ~0UL;
  Mword dst;

  sctx = from_sched->context();
  sctxid = Kobject_dbg::pointer_to_id(sctx);

  dst = Kobject_dbg::pointer_to_id(this->dst);

  if (sctx != ctx())
    buf->printf("(%lx)", sctxid);

  buf->printf(" ==> %lx ", dst);

  if (lock_cnt)
    buf->printf("(lck %lu)", lock_cnt);

  buf->printf(" krnl " L4_PTR_FMT " @ " L4_PTR_FMT, kernel_ip, _ip);
}


