INTERFACE[ia32 || amd64]:

#include "std_macros.h"
#include "types.h"

IMPLEMENTATION[ia32 || amd64]:

#include "irq.h"
#include "logdefs.h"
#include "thread.h"

/**
 * Hardware interrupt entry point.
 *
 * Called with interrupts disabled. Pass execution to the corresponding
 * Irq_base::hit() method.
 *
 * \param irqobj  Hardware-interrupt object.
 */
extern "C" FIASCO_FASTCALL
void
irq_interrupt(Mword irqobj, Mword)
{
  Thread::assert_irq_entry();
  CNT_IRQ;

  Thread::on_enter_irq_from_tickless();

  Irq_base *irq = reinterpret_cast<Irq_base *>(irqobj);
  irq->log();
  irq->hit(nullptr);
}
