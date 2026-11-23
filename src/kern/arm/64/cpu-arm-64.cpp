//----------------------------------------------------------------------
INTERFACE [arm && arm_v8plus]:

#include "alternatives.h"

EXTENSION class Cpu
{
public:
  enum Scr_bits
  {
    Scr_ns   = 1UL <<  0, ///< Non-Secure mode
    Scr_irq  = 1UL <<  1, ///< IRQ to EL3
    Scr_fiq  = 1UL <<  2, ///< FIQ to EL3
    Scr_ea   = 1UL <<  3, ///< External Abort and SError to EL3
    Scr_smd  = 1UL <<  7, ///< SMC disable
    Scr_hce  = 1UL <<  8, ///< HVC enable at EL1, EL2, and EL3
    Scr_sif  = 1UL <<  9, ///< Secure instruction fetch enable
    Scr_rw   = 1UL << 10, ///< EL2 / EL1 is AArch64
    Scr_st   = 1UL << 11, ///< Trap Secure EL1 access to timer to EL3
    Scr_twi  = 1UL << 12, ///< Trap WFI to EL3
    Scr_twe  = 1UL << 13, ///< Trap WFE to EL3
    Scr_apk  = 1UL << 16, ///< Do not trap on Pointer Authentication key accesses
    Scr_api  = 1UL << 17, ///< Do not trap on Pointer Authentication instructions
    Scr_eel2 = 1UL << 18, ///< Secure EL2 enable
  };

  static constexpr Unsigned64 Sctlr_sa      = 1UL << 3;
  static constexpr Unsigned64 Sctlr_sa0     = 1UL << 4;
  static constexpr Unsigned64 Sctlr_cp15ben = 1UL << 5;
  static constexpr Unsigned64 Sctlr_itd     = 1UL << 7;
  static constexpr Unsigned64 Sctlr_sed     = 1UL << 8;
  static constexpr Unsigned64 Sctlr_uma     = 1UL << 9;
  static constexpr Unsigned64 Sctlr_dze     = 1UL << 14;
  static constexpr Unsigned64 Sctlr_uct     = 1UL << 15;
  static constexpr Unsigned64 Sctlr_ntwi    = 1UL << 16;
  static constexpr Unsigned64 Sctlr_ntwe    = 1UL << 18;
  static constexpr Unsigned64 Sctlr_wxn     = 1UL << 19;
  static constexpr Unsigned64 Sctlr_e0e     = 1UL << 24;
  static constexpr Unsigned64 Sctlr_uci     = 1UL << 26;
  static constexpr Unsigned64 Sctlr_el1_res =
    (1UL << 11) | (1UL << 20) | (3UL << 22) | (3UL << 28);

  static constexpr Unsigned64 Sctlr_el1_generic = Sctlr_c
                                                | Sctlr_cp15ben
                                                | Sctlr_i
                                                | Sctlr_dze
                                                | Sctlr_uct
                                                | Sctlr_uci
                                                | Sctlr_el1_res;

  enum : Mword
  {
    Cptr_el2_generic    = 0x33ffUL, // Reserved(RES1): 0-9, 12-13
    Cptr_el2_tfp        = 1UL << 10, // Trap advanced SIMD and floating-point
    Cptr_el2_tta        = 1UL << 20, // Trap accesses to trace registers

    // Trap advanced SIMD and floating-point instructions at both EL0 and EL1.
    Cpacr_el1_fpen_full = 3UL << 20,
  };

  enum : Mword
  {
    Vtcr_nsa = 1UL << 30,
    Vtcr_msa = 1UL << 31,
  };

  static bool has_aarch32_el1()
  {
    Mword pfr0;
    asm ("mrs %0, ID_AA64PFR0_EL1": "=r" (pfr0));
    return pfr0 & 0x20;
  }

  static bool has_ras()
  {
    Mword pfr0;
    asm ("mrs %0, ID_AA64PFR0_EL1": "=r" (pfr0));
    return (pfr0 >> 28) & 0xf;
  }

  struct boot_cpu_has_vmsa : public Alternative_static_functor<boot_cpu_has_vmsa>
  {
    // See Armv8-R AArch64 supplement (ARM DDI 0600A)
    static bool probe()
    {
      Mword mmfr0;
      asm ("mrs %0, ID_AA64MMFR0_EL1": "=r" (mmfr0));
      unsigned msa = (mmfr0 >> 48) & 0x0fU;
      unsigned msa_frac = (mmfr0 >> 52) & 0x0fU;
      return msa == 0 || (msa == 0xf && msa_frac == 2);
    }
  };

  struct boot_cpu_has_sme : public Alternative_static_functor<boot_cpu_has_sme>
  {
    static bool probe()
    {
      Mword pfr1;
      asm ("mrs %0, ID_AA64PFR1_EL1": "=r" (pfr1));
      return ((pfr1 >> 24) & 0xf) > 0;
    }
  };
};

//----------------------------------------------------------------------
INTERFACE [arm && !arm_sve]:

EXTENSION class Cpu
{
public:
  enum : Mword
  {
    // When we run at EL2 we have to make sure that CPACR_EL1.FPEN is 3 when
    // user-mode runs with HCR.TGE = 1, otherwise we get undefined instruction
    // exceptions instead of FPU traps into EL2.
    Cpacr_el1_generic_hyp = Cpacr_el1_fpen_full,
  };
};

//----------------------------------------------------------------------
INTERFACE [arm && arm_sve]:

EXTENSION class Cpu
{
public:
  enum : Mword
  {
    Cptr_el3_ez            = 1UL << 8, // Do not trap SVE instructions.

    Cptr_el2_tz            = 1UL << 8, // Trap SVE instructions.

    // Trap advanced SVE instructions at both EL0 and EL1.
    Cpacr_el1_zen_full     = 3UL << 16,
    // When we run at EL2 we have to make sure that CPACR_EL1.FPEN is 3 and
    // CPACR_EL1.ZEN is 3 when user-mode runs with HCR.TGE = 1, otherwise we get
    // undefined instruction exceptions instead of FPU/SVE traps into EL2.
    Cpacr_el1_generic_hyp  = Cpacr_el1_zen_full | Cpacr_el1_fpen_full,

    Zcr_vl_128             = 0,
    Zcr_vl_2048            = 15,
    Zcr_vl_max             = Zcr_vl_2048,
    Zcr_vl_mask            = 0xf,
  };
};


//--------------------------------------------------------------------------
IMPLEMENTATION [arm && !cpu_virt]:

EXTENSION class Cpu
{
public:
  static constexpr Unsigned64 Sctlr_generic = Sctlr_el1_generic
                                            | Sctlr_m
                                            | (Config::Sctlr_use_alignment_check
                                                ? Sctlr_a : 0);
  enum : Unsigned64
  {
    Scr_default_bits = Scr_ns | Scr_rw | Scr_smd,
  };
};

PRIVATE inline
unsigned
Cpu::asid_bits() const
{ return (_cpu_id._mmfr[0] & 0xf0U) == 0x20 ? 16 : 8; }

IMPLEMENT_OVERRIDE
void
Cpu::init_supervisor_mode(bool is_boot_cpu)
{
  extern char exception_vector[];
  asm volatile ("msr VBAR_EL1, %0" : : "r"(&exception_vector));

  if (is_boot_cpu)
    Mem_unit::set_asid_bits(asid_bits());
  else if (asid_bits() < Mem_unit::asid_bits())
    panic("ASID size too small: HW provides %d bits, kernel uses %d bits!",
          asid_bits(), Mem_unit::asid_bits());
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && cpu_virt]:

EXTENSION class Cpu
{
public:
  enum : Unsigned64
  {
    Scr_default_bits = Scr_ns | Scr_rw | Scr_smd | Scr_hce,
  };

  static constexpr Unsigned64 Hcr_must_set_bits = Hcr_vm | Hcr_swio | Hcr_ptw
                                                | Hcr_amo | Hcr_imo | Hcr_fmo
                                                | Hcr_tidcp | Hcr_tsc | Hcr_tactlr
                                                | Hcr_tlor | Hcr_terr | Hcr_tea;

  enum : Unsigned64
  {
    /**
     * HCR value to be used for the VMM.
     *
     * The AArch64 VMM is currently running in EL1.
     */
    Hcr_host_bits = Hcr_must_set_bits | Hcr_rw | Hcr_dc,

    /**
     * HCR value to be used for normal threads.
     *
     * On AArch64 (with virtualization support) they can choose to run in EL1
     * or EL0. When running at EL1, HCR.TGE=0.
     */
    Hcr_non_vm_bits_el0 = Hcr_must_set_bits | Hcr_rw | Hcr_dc | Hcr_tsw
                          | Hcr_ttlb | Hcr_tvm | Hcr_trvm | Hcr_tge,
  };

  static constexpr Unsigned64 Sctlr_res =
    (3UL << 4) | (1UL << 11) | (1UL << 16) | (1UL << 18) | (3UL << 22) | (3UL << 28);

  static constexpr Unsigned64 Sctlr_generic = Sctlr_m
                                            | (Config::Sctlr_use_alignment_check
                                               ? Sctlr_a : 0)
                                            | Sctlr_c
                                            | Sctlr_i
                                            | Sctlr_res;

  enum
  {
    /**
     * Debug and performance monitor traps to EL2.
     *
     * Mdcr_tda, Mdcr_tdosa and Mdcr_tdra trap accesses from EL0/EL1 to the
     * debug registers. The debug registers are not context-switched, which
     * relies on these traps.
     *
     * Mdcr_tpmcr and Mdcr_tpm trap the performance monitors. They are left
     * out for CONFIG_PERF_CNT_USER: then contexts at EL1 and, through
     * PMUSERENR_EL0.EN, at EL0 have read and write access to the performance
     * monitors. The counters are not context-switched, so a context can read
     * and modify counters used by other contexts.
     *
     * Mdcr_tde is not set, unlike on AArch32. For contexts running with
     * HCR_EL2.TGE=1, it is treated as set, so their debug exceptions are taken
     * to EL2. Debug exceptions of contexts running with TGE=0 (VMs, EL1
     * threads) are taken to EL1.
     */
    Mdcr_bits = (TAG_ENABLED(perf_cnt_user) ? 0 : (Mdcr_tpmcr | Mdcr_tpm))
                | Mdcr_tda | Mdcr_tdosa | Mdcr_tdra | Mdcr_tpms | Mdcr_ttrf
  };
};

PRIVATE inline
unsigned
Cpu::vmid_bits() const
{ return (_cpu_id._mmfr[1] & 0xf0U) == 0x20 ? 16 : 8; }

PRIVATE inline
void
Cpu::init_hyp_mode_common(bool is_boot_cpu)
{
  extern char exception_vector[];

  init_ras(is_boot_cpu);

  if (is_boot_cpu)
    Mem_unit::set_asid_bits(vmid_bits());
  else if (vmid_bits() < Mem_unit::asid_bits())
    panic("VMID size too small: HW provides %d bits, kernel uses %d bits!",
          vmid_bits(), Mem_unit::asid_bits());

  asm volatile ("msr VBAR_EL2, %x0" : : "r"(&exception_vector));
  asm volatile ("msr VTCR_EL2, %x0" : : "r"(vtcr_bits()));

  Mword mdcr;
  if (has_pmuv3())
    {
      Mword pmcr;
      asm volatile ("mrs %0, PMCR_EL0" : "=r"(pmcr));
      mdcr = (pmcr >> 11) & 0x1f;
    }
  else
    {
      asm volatile ("mrs %0, MDCR_EL2" : "=r"(mdcr));
      mdcr &= 0x1f; // keep HPMN reset value
    }
  mdcr |= Mdcr_bits;
  asm volatile ("msr MDCR_EL2, %x0" : : "r"(mdcr));

  asm volatile ("msr SCTLR_EL1, %x0" : : "r"(Sctlr_el1_generic));
  hcr(Hcr_non_vm_bits_el0);
  asm volatile ("msr HSTR_EL2, %x0" : : "r" (Hstr_non_vm));

  Mem::dsb();
  Mem::isb();

  // HCPTR
  asm volatile("msr CPTR_EL2, %x0" : : "r" (Cptr_el2_generic | Cptr_el2_tta));
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && cpu_virt && mmu]:

#include "paging.h"

EXTENSION class Cpu
{
public:
  enum : Mword
  {
    Vtcr_usr_mask = 0,
  };
};

PUBLIC static inline NEEDS["paging.h"]
unsigned long
Cpu::vtcr_bits()
{
  return (1UL << 31) // RES1
         | (Page::Tcr_attribs << 8)
         | Page::vtcr_bits(pa_range());
}

IMPLEMENT_OVERRIDE
void
Cpu::init_hyp_mode(bool is_boot_cpu)
{
  if constexpr (TAG_ENABLED(arm_pt40_only))
    if (phys_bits() > 40)
      panic("Need to use a 4-level page-table on this system (ARM_PT48*).");
  if constexpr (TAG_ENABLED(arm_pt48_only))
    if (phys_bits() <= 40)
      panic("Need to use a 3-level page-table on this system (ARM_PT40*).");

  if (is_boot_cpu)
    {
      unsigned ptab_level = 3;
      if (Cpubits::Pt4())
        ptab_level = 4;
      printf("Using %u-level page tables with PA range of %u bits.\n",
             ptab_level, phys_bits());
    }

  init_hyp_mode_common(is_boot_cpu);
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && mpu && !cpu_virt]:

PUBLIC static
void
Cpu::init_sctlr()
{
  Mem::dsb();
  asm volatile("msr SCTLR_EL1, %x[control]" : : [control] "r" (Sctlr_generic));
  Mem::isb();
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && mpu && cpu_virt]:

EXTENSION class Cpu
{
public:
  enum : Mword
  {
    Vtcr_usr_mask = Vtcr_msa | Vtcr_nsa,
  };
};

PUBLIC static inline
unsigned long
Cpu::vtcr_bits()
{
  return 0; // PMSA@EL1 by default
}

IMPLEMENT_OVERRIDE
void
Cpu::init_hyp_mode(bool is_boot_cpu)
{
  asm volatile ("msr S3_4_C2_C6_2, %0" : : "r"(1UL << 31)); // VSTCR_EL2
  init_hyp_mode_common(is_boot_cpu);
}

PUBLIC static
void
Cpu::init_sctlr()
{
  Mem::dsb();
  asm volatile("msr SCTLR_EL2, %x[control]" : : [control] "r" (Sctlr_generic));
  Mem::isb();
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm]:

#include "cpubits.h"
#include "cpudefs.h"

PUBLIC static inline
bool
Cpu::has_generic_timer()
{ return true; }

PUBLIC inline
bool
Cpu::has_sve() const
{ return ((_cpu_id._pfr[0] >> 32) & 0xf) == 1; }

IMPLEMENT_OVERRIDE inline
bool
Cpu::has_pmuv1() const
{
  unsigned pmuv = (_cpu_id._dfr0 >> 8) & 0xf;
  return pmuv >= 1 && pmuv != 0xf;
}

IMPLEMENT_OVERRIDE inline
bool
Cpu::has_pmuv2() const
{
  unsigned pmuv = (_cpu_id._dfr0 >> 8) & 0xf;
  return pmuv >= 1 && pmuv != 0xf;
}

IMPLEMENT_OVERRIDE inline
bool
Cpu::has_pmuv3() const
{
  unsigned pmuv = (_cpu_id._dfr0 >> 8) & 0xf;
  return pmuv >= 1 && pmuv != 0xf;
}

PUBLIC static inline NEEDS["cpudefs.h"]
Mword
Cpu::midr()
{
  return Cpudefs::midr();
}

PUBLIC static inline
Mword
Cpu::mpidr()
{
  Mword mpid;
  asm volatile("mrs %0, mpidr_el1" : "=r"(mpid));
  return mpid;
}

IMPLEMENT
void
Cpu::id_init()
{
  __asm__("mrs %0, ID_AA64PFR0_EL1": "=r" (_cpu_id._pfr[0]));
  __asm__("mrs %0, ID_AA64PFR1_EL1": "=r" (_cpu_id._pfr[1]));
  __asm__("mrs %0, S3_0_C0_C4_2": "=r" (_cpu_id._pfr[2])); // ID_AA64PFR2_EL1
  __asm__("mrs %0, ID_AA64DFR0_EL1": "=r" (_cpu_id._dfr0));
  __asm__("mrs %0, ID_AA64AFR0_EL1": "=r" (_cpu_id._afr0));
  __asm__("mrs %0, ID_AA64MMFR0_EL1": "=r" (_cpu_id._mmfr[0]));
  __asm__("mrs %0, ID_AA64MMFR1_EL1": "=r" (_cpu_id._mmfr[1]));
  __asm__("mrs %0, ID_AA64MMFR2_EL1": "=r" (_cpu_id._mmfr[2]));
  __asm__("mrs %0, S3_0_C0_C7_3" : "=r" (_cpu_id._mmfr[3])); // ID_AA64MMFR3_EL1
  __asm__("mrs %0, S3_0_C0_C7_4" : "=r" (_cpu_id._mmfr[4])); // ID_AA64MMFR4_EL1
}

IMPLEMENT
void Cpu::early_init()
{
  early_init_platform();

  Mem_unit::flush_cache();
}

PUBLIC static inline
void
Cpu::enable_dcache()
{
  Mword r;
  asm volatile("mrs     %x0, SCTLR_EL1 \n"
               "orr     %x0, %x0, %x1  \n"
               "msr     SCTLR_EL1, %x0 \n"
               : "=&r" (r) : "r" (Sctlr_c | Sctlr_i));
}

PUBLIC static inline
void
Cpu::disable_dcache()
{
  Mword r;
  asm volatile("mrs     %x0, SCTLR_EL1 \n"
               "bic     %x0, %x0, %x1  \n"
               "msr     SCTLR_EL1, %x0 \n"
               : "=&r" (r) : "r" (Sctlr_c | Sctlr_i));
}

PUBLIC static inline
unsigned
Cpu::pa_range()
{
  Mword id_aa64mmfr0_el1;
  asm("mrs %0, S3_0_C0_C7_0" : "=r"(id_aa64mmfr0_el1));
  return id_aa64mmfr0_el1 & 0x0fU;
}

PUBLIC static inline NEEDS["cpubits.h"]
unsigned
Cpu::phys_bits()
{
  return Cpubits::pa_range_bits[pa_range()];
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && arm_v8plus]:

PUBLIC static inline
Unsigned64
Cpu::hcr()
{
  Unsigned64 r;
  asm volatile ("mrs %0, HCR_EL2" : "=r"(r));
  return r;
}

PUBLIC static inline
void
Cpu::hcr(Unsigned64 hcr)
{
  asm volatile ("msr HCR_EL2, %0" : : "r"(hcr));
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && arm_v8 && arm_sve]:

PUBLIC static inline
unsigned
Cpu::sve_vl()
{
  Mword vl;
  asm volatile (".arch_extension sve    \n"
                "rdvl %0, #1            \n"
                ".arch_extension nosve  \n"
                : "=r"(vl));
  // rdvl returns the vector length in bytes, but we measure the vector length
  // in quad-words (128-bits).
  return vl / 16;
}

PUBLIC static inline
Mword
Cpu::zcr_el1()
{
  Unsigned64 r;
  asm volatile (".arch_extension sve    \n"
                "mrs %0, ZCR_EL1        \n"
                ".arch_extension nosve  \n"
                : "=r"(r));
  return r;
}

PUBLIC static inline
void
Cpu::zcr_el1(Unsigned64 zcr)
{
  asm volatile (".arch_extension sve    \n"
                "msr ZCR_EL1, %0        \n"
                ".arch_extension nosve  \n"
                : : "r"(zcr));
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && arm_v8 && arm_sve && cpu_virt]:

PUBLIC static inline
Mword
Cpu::zcr()
{
  Unsigned64 r;
  asm volatile (".arch_extension sve    \n"
                "mrs %0, ZCR_EL2        \n"
                ".arch_extension nosve  \n"
               : "=r"(r));
  return r;
}

PUBLIC static inline
void
Cpu::zcr(Unsigned64 zcr)
{
  asm volatile (".arch_extension sve    \n"
                "msr ZCR_EL2, %0        \n"
                ".arch_extension nosve  \n"
                : : "r"(zcr));
}

//--------------------------------------------------------------------------
IMPLEMENTATION [arm && arm_v8 && arm_sve && !cpu_virt]:

PUBLIC static inline
Mword
Cpu::zcr()
{
  return zcr_el1();
}

PUBLIC static inline
void
Cpu::zcr(Unsigned64 zcr)
{
  return zcr_el1(zcr);
}
