#pragma once

#define INIT_WORKLOAD_STR(x) #x
#define INIT_WORKLOAD_SECTION(name, priority) \
  name "." INIT_WORKLOAD_STR(priority)

/* Store a pointer to `function` into the section `name`.`priority`. */
#define INIT_WORKLOAD_ENTRY(name, priority, function)                     \
  extern "C" void function();                                             \
  static void (* const init_workload_##function)()                        \
    __attribute__((section(INIT_WORKLOAD_SECTION(name, priority)), used)) \
    = function

/**
 * Mark this function as workload for the boot CPU.
 *
 * \param priority  Priority of the function: A higher priority indicated by a
 *                  lower number means earlier execution. A lower priority
 *                  indicated by a higher number means later execution. The
 *                  standard workload uses INIT_WORKLOAD_PRIO_STD. The priority
 *                  is appended to the section name and the SORT_BY_INIT_PRIO()
 *                  linker script command instructs the linker to sort the
 *                  function pointers accordingly.
 * \param function  Function to be called.
 *
 * This function is called from Kernel_thread::init_workload().
 */
#define INIT_WORKLOAD(priority, function) \
  INIT_WORKLOAD_ENTRY(".init_workload", priority, function)

/**
 * Mark this function as workload for an application CPU.
 *
 * \param priority  Same meaning as with INIT_WORKLOAD.
 * \param function  Function to be called.
 *
 * This function is called from App_cpu_thread::init_workload().
 */
#define INIT_WORKLOAD_APP_CPU(priority, function) \
  INIT_WORKLOAD_ENTRY(".init_workload_app_cpu", priority, function)

/**
 * Initialization priority of the standard kernel workload.
 *
 * Use a number > 0 so that other workloads may be created before.
 */
#define INIT_WORKLOAD_PRIO_STD                  10

/**
 * Initialization priority of the unit tests.
 *
 * If unit tests are active, the standard kernel workload is not created!
 * Usually no other workload is executed after a unit test.
 */
#define INIT_WORKLOAD_PRIO_UNIT_TEST            99
