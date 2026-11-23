/* -*- c -*- */

#include "kernel.ld.inc"
#include "kip_offsets.h"

/* This file defines the construction of the kernel's virtual address
   space. Has to be kept in sync with
   src/kern/arm/{32,64}/mem_layout_-arm-*.cpp! */
#if !defined(CONFIG_MMU)
virt_address       = kernel_load_addr;
#elif defined CONFIG_BIT32
virt_address       = 0xf0000000;
#elif defined CONFIG_CPU_VIRT
virt_address       = 0x0000ffff40000000;
#else
virt_address       = 0xffff000080000000;
#endif
phys_offset        = virt_address - kernel_load_addr;

#if defined CONFIG_BIT32
OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm",
              "elf32-littlearm")
OUTPUT_ARCH(arm)
#elif defined CONFIG_BIT64
OUTPUT_FORMAT("elf64-littleaarch64", "elf64-bigaarch64",
              "elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
#else
# error Either CONFIG_BIT32 or CONFIG_BIT64 must be set
#endif

#if defined CONFIG_BIT32 && !defined CONFIG_CPU_VIRT && defined CONFIG_MMU
# define NEED_EXCPT
#endif

#if defined CONFIG_MMU
# define PAGE_ALIGN 4K
#else
# define PAGE_ALIGN 64  // MPU region boundary
#endif

ENTRY(_start)

PHDRS {
  bstrap PT_LOAD;
  kip PT_LOAD;
  koptions PT_LOAD;
  tramp_data PT_LOAD;
  tramp_text PT_LOAD;
  ktext PT_LOAD;
  kdata PT_LOAD;
#if defined NEED_EXCPT
  excpt PT_LOAD;
#endif
  kidata PT_LOAD;
#if defined(CONFIG_MMU)
  dyn PT_DYNAMIC;
#endif
  l4_kip 0x10;
  l4_koptions 0x11;
}

EXTERN(_start_kernel)
ASSERT(DEFINED(_start_kernel), "invalid _start_kernel address")

SECTIONS {


  /DISCARD/ : {			/* Exit code and data		*/
		*(.exitcall.exit)
                *(.bootstrap.dropped*)
	      }
	
  . = kernel_load_addr + 0x1000;
	
  .text kernel_load_addr + 0x1000 : {
    MWORD(_start_kernel)
    MWORD(my_kernel_info_page)
    MWORD(_kernel_image_start - phys_offset)
    MWORD(_initcall_end - phys_offset)
    MWORD(kernel_load_addr)
    KEEP(*(.bootstrap.info))
    ASSERT (ABSOLUTE(.) == end_of_bootstrap_info, "invalid size of bootstrap.info");

    . = ABSOLUTE(start_of_loader);
    KEEP(*(.bootstrap.text))
  } :bstrap

#if defined(CONFIG_MMU)
  /* Dummy dynamic section to appear as PIE to bootstrap. The real one is in
   * .bootstrap.text. In fact, only the bootstrap stage of Fiasco is position
   * independent. The rest is always linked position dependent. This makes
   * a no-MMU kernel position dependent! */
  .dynamic : {
    QUAD(0)
    QUAD(0)
  } :bstrap :dyn

  /* Add empty stringtable for .dynamic to avoid readelf warning. */
  .dynstr : {
    BYTE(0)
  } :bstrap
#endif

  . = ALIGN(4K);
  end_of_loader = .;

  . = end_of_loader + phys_offset;

  .kip : AT (end_of_loader) {
    _kernel_image_start = .;
    _kernel_info_pages = .;
    KEEP(*(.kernel_info_page))
    ASSERT(my_kernel_info_page == _kernel_info_pages, "KIP not at its start");
    _initkip_start = .;
    KEEP(*(.initkip.version))
    KEEP(*(.initkip.features))
    KEEP(*(.initkip.features.end))
    _initkip_end = .;
    /* See KIP layout in abi/kip.cpp. The feature strings are terminated by '\0'! */
    ASSERT (_initkip_end < my_kernel_info_page + 0x800, "Kernel version strings too long");
    ASSERT(kip_time_fn_read_us_end - kip_time_fn_read_us <=
           (OFFS__KIP_SCALER_TIME_STAMP_TO_US - OFFS__KIP_FN_READ_US),
           "KIP code for reading the timer in us too long");
    ASSERT(kip_time_fn_read_us_end - kip_time_fn_read_us <=
           (OFFS__KIP_SCALER_TIME_STAMP_TO_NS - OFFS__KIP_FN_READ_NS),
           "KIP code for reading the timer in ns too long");

    . = ALIGN(4K);
    KEEP(*(.kernel_info_page.amp))
  } :kip :l4_kip

  .koptions : AT (ADDR(.koptions) - phys_offset) {
    // No-MMU kernels map the KIP with a separate region! So the kernel image
    // region actually starts from here in this case.
    _kernel_kip_end = .;
    *(.koptions)
  } :koptions :l4_koptions

  .mp_tramp_data : AT (ADDR(.mp_tramp_data) - phys_offset) {
    KEEP(*(.mp_tramp_data))
  } :tramp_data

  /*
   * With the 2M alignment begins the executable part of the kernel address
   * space.
   */
#if defined CONFIG_KERNEL_NX && defined CONFIG_BIT64
  . = ALIGN(2M);
#endif
  _rx_start = .;
  .mp_tramp_text : AT (ADDR(.mp_tramp_text) - phys_offset) {
    KEEP(*(.mp_tramp_text))
  } :tramp_text

  .text_kernel : AT (ADDR(.text_kernel) - phys_offset) {
    crt0.o(.text)
    *(.init)
    *(.text.excp .text.ivt)
    *(.text .text.* .gnu.linkonce.t.*)
    *(.glue_7t) *(.glue_7)
    *(.got .got.*)
    *(.fini)

    /*
     * As we are using 2M-PTEs, there is no point in using one for normal
     * kernel text and another one for initcalls. In our case, there is enough
     * room to put the initcalls under one PTE together with kernel text.
     */
    *(.initcall.text*)
    *(.alt_insn_replacement)

    *(.text.jdb)

    PROVIDE (_ecode = .);

    *(.rodata .rodata.* .gnu.linkonce.r.* .rodata1)
    KEEP(*(.rodata.log.*))

    DEFINE_WORKLOAD_SECTIONS

    . = ALIGN(WORD_SIZE);
    JDB_TABLE(typeinfo);

    . = ALIGN(0x40);

  } :ktext

  /* These sections need to stay separate. */
  __llvm_covmap : { KEEP(*(__llvm_covmap)) } :ktext
  __llvm_covfun : { KEEP(*(__llvm_covfun)) } :ktext
  __llvm_prf_data : { KEEP(*(__llvm_prf_data)) } :ktext
  __llvm_prf_names : { KEEP(*(__llvm_prf_names)) } :ktext

  .text_kernel_end : {
    . = ALIGN(0x40);
    _etext = .;
  } :ktext

  /*
   * This section serves the purpose of taking up the remainder of the last 2M
   * up to a new 2M boundary without taking up any space in the file (the linker
   * script can apparently do this only for writable sections). This way we tell
   * the kernel this memory (i.e. the executable part of the kernel address
   * space) is reserved and should not be used for anything.
   */
  .fill_kernel : AT (ADDR(.fill_kernel) - phys_offset) {
#if defined CONFIG_KERNEL_NX && defined CONFIG_BIT64
    . = ALIGN(2M);
#endif
  }
  _rx_end = .;

  .data_kernel : AT (ADDR(.data_kernel) - phys_offset) {
#if defined(CONFIG_DT) || defined(CONFIG_ARM_ACPI)
    DEVS
#endif
    *(.data .data.* .gnu.linkonce.d.*)
    *(.anno)

    *(.data)
    *(.gnu.linkonce.d*)
    *(.anno)
    *(.data.jdb)

#if defined(CONFIG_AMP)
    ASSERT(. == _etext, "No DATA allowed");
#endif

    *(.init.data)

    . = ALIGN(8);
    DEFINE_INIT_ARRAYS

    . = ALIGN(WORD_SIZE);
    JDB_TABLE(log);

    PROVIDE(_edata  =  .);
  } :kdata

  __llvm_prf_bits : { KEEP(*(__llvm_prf_bits)) } :kdata
  __llvm_prf_cnts : { KEEP(*(__llvm_prf_cnts)) } :kdata

  . = ALIGN(8);
  .per_cpu_data : AT (ADDR(.per_cpu_data) - phys_offset) {
    PROVIDE (_per_cpu_data_start = .);
    *(.per_cpu.data)
    . = ALIGN(8);
    PROVIDE (_per_cpu_data_end = .);
  } :kdata

  /* ARM AEABI */
  . = ALIGN(8);
  .ARM.exidx : { *(.ARM.exidx.*) }
  .ARM.extab : { *(.ARM.extab.*) }

  . = ALIGN(8);
  .bss : AT (ADDR(.bss) - phys_offset) {
    PROVIDE(__bss_start = .);
    . = ALIGN(4);
    *(.bss.kernel_page_dir)
    _per_cpu_ctor_data_start = .;
    KEEP (*(.bss.per_cpu_ctor_data))
    _per_cpu_ctor_data_end = .;
    *(.bss .bss.* COMMON .gnu.linkonce.b.*)
    *(.bss.jdb)
#if defined(CONFIG_AMP)
    ASSERT(. == __bss_start, "No BSS allowed");
#endif
    *(.init.bss)
    PROVIDE(__bss_end = .);
  } :kdata

#if defined(CONFIG_AMP)
  . = ALIGN(PAGE_ALIGN);
  .global_data : AT (ADDR(.global_data) - phys_offset) {
    PROVIDE(__global_data_start = .);
    *(.global_data)
    . = ALIGN(64);
    PROVIDE(__global_data_end = .);

    . = . + (__global_data_end - __global_data_start) * (CONFIG_MP_MAX_CPUS - 1);
  } :kdata
#endif

  __end_of_the_kernel = .;

#if defined NEED_EXCPT
  ivt_start_virt_offs = ALIGN(., 4K);
  ivt_start_phys = ALIGN(. - phys_offset, 4K);
  .excp 0xffff0000 : AT (ivt_start_phys) {
    KEEP (*(.vect)) *(.excp.text)
    *(.vect.extra)
    . = ALIGN(4K);
  } :excpt

  . = ivt_start_phys + phys_offset + SIZEOF(.excp);
#endif

  PROVIDE( _end = . );

  _initcall_start = .;
  .initcall.data : AT (ADDR(.initcall.data) - phys_offset) {
    *(.initcall.data*)
    PROVIDE (_alt_insns_begin = .);
    KEEP(*(SORT(.alt_insns)))
    PROVIDE (_alt_insns_end = .);
  } :kidata
  . = ALIGN(PAGE_ALIGN);
  _initcall_end = .;

  /DISCARD/ :{
    *(.stab .stabstr .stab.excl .stab.exclstr)
    *(.stab.index .stab.indexstr .comment)
    *(.eh_frame)
  }

}
