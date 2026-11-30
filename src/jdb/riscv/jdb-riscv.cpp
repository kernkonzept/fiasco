IMPLEMENTATION [riscv]:

#include "ipi.h"
#include "timer.h"
#include "timer_tick.h"

STATIC_INITIALIZE_P(Jdb, JDB_INIT_PRIO);

DEFINE_PER_CPU static Per_cpu<Proc::Status> jdb_irq_state;
DEFINE_PER_CPU static Per_cpu<Mword> jdb_sie_seie;

// disable interrupts before entering the kernel debugger
IMPLEMENT
void
Jdb::save_disable_irqs(Cpu_number cpu)
{
  jdb_irq_state.cpu(cpu) = Proc::cli_save();
  Timer_tick::disable(cpu);
  // A pending external interrupt would end each WFI in JDB immediately.
  jdb_sie_seie.cpu(cpu) = csr_read_clear(sie, Cpu::Sie_seie) & Cpu::Sie_seie;
}

// restore interrupts after leaving the kernel debugger
IMPLEMENT
void
Jdb::restore_irqs(Cpu_number cpu)
{
  csr_set(sie, jdb_sie_seie.cpu(cpu));
  Timer_tick::enable(cpu);
  resend_pending_ipis(cpu);
  Proc::sti_restore(jdb_irq_state.cpu(cpu));
}

/**
 * Wait for an enabled interrupt without handling it.
 *
 * Clear the software interrupt so that the next WFI waits again. The IPI
 * messages stay pending, resend_pending_ipis() raises the software interrupt
 * again when leaving JDB.
 */
PRIVATE static inline
void
Jdb::wait_for_interrupt()
{
  Proc::halt();
  Cpu::clear_software_interrupt();
}

/**
 * Sleep until the next JDB timer tick or an IPI while waiting for input.
 */
PRIVATE static
void
Jdb::_wait_for_input()
{
  Timer::next_interval();
  wait_for_interrupt();
}

IMPLEMENT inline
void
Jdb::enter_trap_handler(Cpu_number)
{}

IMPLEMENT inline
void
Jdb::leave_trap_handler(Cpu_number)
{}

IMPLEMENT inline
bool
Jdb::handle_conditional_breakpoint(Cpu_number, Jdb_entry_frame *)
{ return false; }

IMPLEMENT
void
Jdb::handle_nested_trap(Jdb_entry_frame *e)
{
  printf("Trap in JDB: IP:%08lx Cause=%08lx Status=%08lx\n",
         e->ip(), e->cause, e->status);
}

IMPLEMENT inline
bool
Jdb::test_checksums()
{ return true; }

static
bool
Jdb::handle_special_cmds(int)
{ return 1; }

PUBLIC static FIASCO_INIT FIASCO_NOINLINE
void
Jdb::init()
{
  Thread::nested_trap_handler = &enter_jdb;
  Kconsole::console()->register_console(push_cons());
  Jdb_core::wait_for_input = _wait_for_input;
}

PRIVATE static
unsigned char *
Jdb::access_mem_task(Jdb_address addr, bool write)
{
  if (!Cpu::is_canonical_address(addr.addr()))
    return nullptr;

  Address phys;

  if (addr.is_kmem())
    {
      phys = Kmem::kdir->virt_to_phys(addr.addr());

      if (phys == Invalid_address)
        return nullptr;
    }
  else if (!addr.is_phys())
    {
      phys = addr.space()->virt_to_phys_s0(addr.virt());

      if (phys == Invalid_address)
        return nullptr;
    }
  else
    phys = addr.phys();

  // Pmem is mapped rw, so no need to remap in tmp area.
  Address pmem_addr = Mem_layout::phys_to_pmem(phys);
  if (Mem_layout::in_pmem(pmem_addr))
  {
    auto pte = Kmem::kdir->walk(Virt_addr(pmem_addr));
    if (pte.is_valid() && (!write || pte.attribs().rights & Page::Rights::W()))
      return reinterpret_cast<unsigned char *>(pmem_addr);
  }

  auto pte = Kmem::kdir->walk(Virt_addr(Mem_layout::Jdb_tmp_map_area),
                              Kpdir::super_level(), false,
                              Kmem_alloc::q_allocator(Ram_quota::root.unwrap()));

  if (!pte.is_valid()
      || pte.page_addr() != cxx::mask_lsb(phys, pte.page_order()))
    {
      pte.set_page(Phys_mem_addr(cxx::mask_lsb(phys, pte.page_order())),
                   Page::Attr::space_local(Page::Rights::RW()));

      Mem_unit::tlb_flush();
    }

  return reinterpret_cast<unsigned char *>(
    Mem_layout::Jdb_tmp_map_area + cxx::get_lsb(phys, pte.page_order()));
}

PUBLIC static
int
Jdb::is_adapter_memory(Jdb_address)
{
  return 0;
}

PUBLIC static inline
void
Jdb::enter_getchar()
{}

PUBLIC static inline
void
Jdb::leave_getchar()
{}

//----------------------------------------------------------------------------
IMPLEMENTATION [riscv && mp]:

#include "warn.h"

static
void
Jdb::send_nmi(Cpu_number cpu)
{
  printf("send_nmi to %d not implemented!\n", cxx::int_value<Cpu_number>(cpu));
}

IMPLEMENT_OVERRIDE template<typename T> inline NEEDS["ipi.h"]
void
Jdb::set_monitored_address(T *dest, T val)
{
  *const_cast<T volatile *>(dest) = val;
  Mem::mp_wmb();

  // The other CPUs wait in WFI for the update.
  for (Cpu_number c : Cpu::online_mask())
    if (c != Proc::cpu())
      Ipi::wakeup(c);
}

IMPLEMENT_OVERRIDE template<typename T> inline
T
Jdb::monitor_address(Cpu_number, T volatile const *addr)
{
  return *addr;
}

IMPLEMENT_OVERRIDE
void
Jdb::other_cpu_halt_in_jdb()
{
  wait_for_interrupt();
}

IMPLEMENT_OVERRIDE inline NEEDS["ipi.h"]
void
Jdb::wakeup_other_cpus_from_jdb(Cpu_number c)
{
  Ipi::wakeup(c);
}

PRIVATE static inline NEEDS["ipi.h"]
void
Jdb::resend_pending_ipis(Cpu_number cpu)
{
  if (Ipi::pending(cpu))
    Cpu::raise_software_interrupt();
}

//----------------------------------------------------------------------------
IMPLEMENTATION [riscv && !mp]:

PRIVATE static inline
void
Jdb::resend_pending_ipis(Cpu_number)
{}
