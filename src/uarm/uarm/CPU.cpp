//(c) uARM project    https://github.com/uARM-Palm/uARM    uARM@dmitry.gr

#include "CPU.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <unordered_map>

#include "CPEndian.h"
#include "MMU.h"
#include "MPU.h"
#include "cp15mmu.h"
#include "cp15mpu.h"
#include "cputil.h"
#include "gdbstub.h"
#include "icache.h"
#include "mem.h"
#include "memcpy.h"
#include "pace.h"
#include "patch68k.h"
#include "patch_dispatch.h"
#include "peephole.h"
#include "savestate/savestateAll.h"
#include "system_state.h"

#pragma GCC diagnostic ignored "-Wunused-but-set-parameter"

#define xstr(s) str(s)
#define str(s) #s

#define unlikely(x) __builtin_expect((x), 0)
#define likely(x) __builtin_expect((x), 1)

#define NO_SUPPORT_FCSE
#define NO_STRICT_CPU
#define NO_TRACE_PACE

#define ARM_MODE_2_REG 0x0F
#define ARM_MODE_2_WORD 0x10
#define ARM_MODE_2_LOAD 0x20
#define ARM_MODE_2_T 0x40
#define ARM_MODE_2_INV 0x80
#define ARM_MODE_2_SYSCALL 0x01

#define ARM_MODE_3_TYPE 0x30  // flag for the below 4 types
#define ARM_MODE_3_H 0x00
#define ARM_MODE_3_SH 0x10
#define ARM_MODE_3_SB 0x20
#define ARM_MODE_3_D 0x30
#define ARM_MODE_3_LOAD 0x40
#define ARM_MODE_3_INV 0x80
#define ARM_MDOE_3_PCREL 0x01

#define ARM_MODE_4_REG 0x0F
#define ARM_MODE_4_INC 0x10  // incr or decr
#define ARM_MODE_4_BFR 0x20  // before or after
#define ARM_MODE_4_WBK 0x40  // writeback?
#define ARM_MODE_4_S 0x80    // S bit set?

#define ARM_MODE_5_REG 0x0F
#define ARM_MODE_5_IS_OPTION 0x10  // is value option (as opposed to offset)
#define ARM_MODE_5_RR 0x20         // MCRR or MRCC instrs

#define REG_NO_SP 13
#define REG_NO_LR 14
#define REG_NO_PC 15

#define INJECTED_CALL_LR_MAGIC 0xfffffffc

#define EXEC_FN_PREFIX_VALUE 0x53ae0000

#define SAVESTATE_VERSION 3

#ifdef __EMSCRIPTEN__
    // Keep the optimizer from sticking its nose into our taggings scheme
    #define PREFIX_EXEC_FN(...)                                                      \
        ({                                                                           \
            uint32_t prefixedExecFn_ = (uint32_t)__VA_ARGS__ + EXEC_FN_PREFIX_VALUE; \
            __asm__("" : "+r"(prefixedExecFn_));                                     \
            (ExecFn) prefixedExecFn_;                                                \
        })
    #define ATTR_EMCC_NOINLINE __attribute__((noinline))
#else
    #define PREFIX_EXEC_FN(...) (__VA_ARGS__)
    #define ATTR_EMCC_NOINLINE
#endif

#define cpuPrvGetRegNotPC(cpu, reg) (cpu->regs[reg])

typedef void (*ExecFn)(struct ArmCpu *cpu, uint32_t instr);

/*

        coprocessors:

                                0    - DSP (pxa only)
                                0, 1 - WMMX (pxa only)
                                11   - VFP (arm standard)
                                15   - system control (arm standard)
*/

struct ArmBankedRegs {
    uint32_t R13, R14;
    uint32_t SPSR;  // usr mode doesn't have an SPSR

    template <typename T>
    void DoSaveLoad(T &chunkHelper) {
        chunkHelper.Do32(R13).Do32(R14).Do32(SPSR);
    }
};

using M68kTrapHandlerMap = std::unordered_map<uint32_t, M68kTrapHandler>;

struct ArmCpu {
    uint32_t regs[16];  // current active regs as per current mode
    uint32_t SPSR;
    uint32_t flags;
    bool Q, T, I, F;
    uint8_t M;
    bool privileged;

    uint32_t curInstrPC;

    struct ArmBankedRegs bank_usr;  // usr regs when in another mode
    struct ArmBankedRegs bank_svc;  // svc regs when in another mode
    struct ArmBankedRegs bank_abt;  // abt regs when in another mode
    struct ArmBankedRegs bank_und;  // und regs when in another mode
    struct ArmBankedRegs bank_irq;  // irq regs when in another mode
    struct ArmBankedRegs bank_fiq;  // fiq regs when in another mode
    uint32_t extra_regs[5];  // fiq regs when not in fiq mode, usr regs when in fiq mode. R8-12

    uint16_t waitingIrqs;
    uint16_t waitingFiqs;
    uint16_t waitingEventsTotal;
    uint16_t CPAR;

    struct ArmCoprocessor coproc[16];  // coprocessors

    // various other cpu config options
    uint32_t vectorBase;  // address of vector base

    uint32_t pid;  // for fcse

    uint8_t memorySystemKind;
    union {
        struct ArmMmu *mmu;
        struct ArmMpu *mpu;
    } memorySystem;

    struct icache *ic;
    struct ArmMem *mem;

    union {
        struct ArmCP15MMU *cp15mmu;
        struct ArmCP15MPU *cp15mpu;
    } cp15;

    struct PacePatch *pacePatch;
    uint32_t paceOffset;
    bool modePace;
    bool sleeping;

    struct stub *debugStub;
    struct PatchDispatch *patchDispatch;
    struct SystemState *systemState;

    uint32_t slowPath;
    uint16_t breakPaceSyscall;

    M68kTrapHandlerMap *m68kTrap0Handlers;

    template <typename T>
    void DoSaveLoad(T &chunkHelper, uint32_t version);
};

enum ImmShiftType {
    shiftTypeNoop,
    shiftTypeZero,
    shiftTypeLSL,
    shiftTypeLSR,
    shiftTypeASR,
    shiftTypeROR,
    shiftTypeRRX,
};

struct ImmShift {
    ImmShiftType type;
    uint32_t coBit;
    uint8_t shift;
};

static uint32_t *table_thumb2arm = NULL;
static bool table_conditions[256];
static ImmShift table_immShiftReg[1024];
static ImmShift table_immShiftImm[128];

static FORCE_INLINE uint32_t cpuPrvClz(uint32_t val) {
    if (!val) return 32;

    if (sizeof(int) == sizeof(uint32_t)) return __builtin_clz(val);

    if (sizeof(long) == sizeof(uint32_t)) return __builtin_clzl(val);

    if (sizeof(long long) == sizeof(uint32_t)) return __builtin_clzll(val);

    ERR("CLZ undefined");
}

static FORCE_INLINE uint32_t cpuPrvROR(uint32_t val, uint_fast8_t ror) {
    return (val >> ror) | (val << (32 - ror));
}

static FORCE_INLINE void cpuPrvSetPC(struct ArmCpu *cpu, uint32_t pc)  // with interworking
{
    const bool wasT = cpu->T;

    cpu->regs[REG_NO_PC] = pc & ~1UL;
    cpu->T = (pc & 1);

    if (cpu->T != wasT) cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);
}

template <bool wasT>
static FORCE_INLINE uint32_t cpuPrvGetReg(struct ArmCpu *cpu, uint_fast8_t reg) {
    uint32_t ret;

    ret = cpu->regs[reg];
    if (reg == REG_NO_PC) ret += wasT ? 2 : 4;

    return ret;
}

template <bool wasT, bool pc>
static FORCE_INLINE uint32_t cpuPrvGetReg(struct ArmCpu *cpu, uint_fast8_t reg) {
    if constexpr (pc)
        return cpu->regs[REG_NO_PC] + (wasT ? 2 : 4);
    else
        return cpu->regs[reg];
}

static FORCE_INLINE void cpuPrvSetRegNotPC(struct ArmCpu *cpu, uint_fast8_t reg, uint32_t val) {
    cpu->regs[reg] = val;
}

static FORCE_INLINE void cpuPrvSetReg(struct ArmCpu *cpu, uint_fast8_t reg, uint32_t val) {
    if (reg == REG_NO_PC)
        cpuPrvSetPC(cpu, val);
    else
        cpuPrvSetRegNotPC(cpu, reg, val);
}

template <bool pc>
static FORCE_INLINE void cpuPrvSetReg(struct ArmCpu *cpu, uint_fast8_t reg, uint32_t val) {
    if constexpr (pc)
        cpuPrvSetPC(cpu, val);
    else
        cpuPrvSetRegNotPC(cpu, reg, val);
}

static FORCE_INLINE struct ArmBankedRegs *cpuPrvModeToBankedRegsPtr(struct ArmCpu *cpu,
                                                                    uint_fast8_t mode) {
    switch (mode) {
        case ARM_SR_MODE_USR:
        case ARM_SR_MODE_SYS:
            return &cpu->bank_usr;

        case ARM_SR_MODE_FIQ:
            return &cpu->bank_fiq;

        case ARM_SR_MODE_IRQ:
            return &cpu->bank_irq;

        case ARM_SR_MODE_SVC:
            return &cpu->bank_svc;

        case ARM_SR_MODE_ABT:
            return &cpu->bank_abt;

        case ARM_SR_MODE_UND:
            return &cpu->bank_und;

        default:
            ERR("Invalid mode passed to cpuPrvModeToBankedRegsPtr()");
            return NULL;
    }
}

static void cpuUpdateSlowPath(struct ArmCpu *cpu) {
    if (cpu->waitingEventsTotal && !cpu->F) {
        cpuSetSlowPath(cpu, SLOW_PATH_REASON_EVENTS);
    } else {
        cpuClearSlowPath(cpu, SLOW_PATH_REASON_EVENTS);
    }

    if (cpu->sleeping) {
        cpuSetSlowPath(cpu, SLOW_PATH_REASON_SLEEP);
    } else {
        cpuClearSlowPath(cpu, SLOW_PATH_REASON_SLEEP);
    }
}

static FORCE_INLINE void cpuPrvSwitchToMode(struct ArmCpu *cpu, uint_fast8_t newMode) {
    struct ArmBankedRegs *saveTo, *getFrom;
    uint_fast8_t i, curMode;
    uint32_t tmp;

    curMode = cpu->M;
    if (curMode == newMode) return;

    if (curMode == ARM_SR_MODE_FIQ || newMode == ARM_SR_MODE_FIQ) {  // bank/unbank the fiq regs

        for (i = 0; i < 5; i++) {
            tmp = cpu->extra_regs[i];
            cpu->extra_regs[i] = cpu->regs[i + 8];
            cpu->regs[i + 8] = tmp;
        }
    }

    saveTo = cpuPrvModeToBankedRegsPtr(cpu, curMode);
    getFrom = cpuPrvModeToBankedRegsPtr(cpu, newMode);

    if (saveTo == getFrom)
        return;  // we're done if no regs to switch [this happens if we switch user<->system]

    saveTo->R13 = cpu->regs[REG_NO_SP];
    saveTo->R14 = cpu->regs[REG_NO_LR];
    saveTo->SPSR = cpu->SPSR;

    cpu->regs[REG_NO_SP] = getFrom->R13;
    cpu->regs[REG_NO_LR] = getFrom->R14;
    cpu->SPSR = getFrom->SPSR;

    cpu->M = newMode;
    cpu->privileged = cpu->M != ARM_SR_MODE_USR;
}

static FORCE_INLINE void cpuPrvSetPSRlo8(struct ArmCpu *cpu, uint_fast8_t val) {
    const bool wasT = cpu->T;

    cpuPrvSwitchToMode(cpu, val & ARM_SR_M);
    cpu->T = !!(val & ARM_SR_T);
    cpu->F = !!(val & ARM_SR_F);
    cpu->I = !!(val & ARM_SR_I);

    cpuUpdateSlowPath(cpu);
    if (cpu->T != wasT) cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);
}

static FORCE_INLINE void cpuPrvSetPSRhi8(struct ArmCpu *cpu, uint32_t val) {
    cpu->flags = val & 0xf0000000UL;
    cpu->Q = !!(val & ARM_SR_Q);
}

static FORCE_INLINE uint32_t cpuPrvMaterializeCPSR(struct ArmCpu *cpu) {
    uint32_t ret = cpu->flags;

    if (cpu->Q) ret |= ARM_SR_Q;
    if (cpu->T) ret |= ARM_SR_T;
    if (cpu->I) ret |= ARM_SR_I;
    if (cpu->F) ret |= ARM_SR_F;
    ret |= cpu->M;

    return ret;
}

uint32_t cpuGetRegExternal(struct ArmCpu *cpu, uint_fast8_t reg) {
    if (reg < 16)  // real reg
        return (reg == REG_NO_PC) ? (cpu->curInstrPC + (cpu->T ? 1 : 0)) : cpu->regs[reg];
    else if (reg == ARM_REG_NUM_CPSR)
        return cpuPrvMaterializeCPSR(cpu);
    else if (reg == ARM_REG_NUM_SPSR)
        return cpu->SPSR;
    else
        return 0;
}

void cpuSetReg(struct ArmCpu *cpu, uint_fast8_t reg, uint32_t val) {
    if (reg == ARM_REG_NUM_CPSR) {
        cpuPrvSetPSRlo8(cpu, val);
        cpuPrvSetPSRhi8(cpu, val);
    } else if (reg < 16)
        cpuPrvSetReg(cpu, reg, val);
}

#define cpuSetReg _DO_NOT_USE_cpuSetReg_IN_CPU_C_

static void cpuPrvException(struct ArmCpu *cpu, uint32_t vector_pc, uint32_t lr,
                            uint_fast8_t newLowBits)  // enters arm mode
{
    if (cpu->modePace) {
#ifdef TRACE_PACE
        fprintf(stderr, "exception in PACE %#010x %#010x\n", lr,
                cpu->paceOffset + cpu->pacePatch->enterPace);
#endif

        if (!paceSave68kState()) {
            uint32_t addr;
            bool wasWrite;
            uint_fast8_t fsr;

            paceGetMemeryFault(&addr, &wasWrite, &fsr);

            fprintf(stderr,
                    "ignoreing memory fault in PACE during save68kState: %s, addr=%#010x, "
                    "fsr=%#04x\n",
                    wasWrite ? "write" : "read", addr, fsr);
        }

        cpu->modePace = false;
        cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);
    }

    uint32_t spsr = cpuPrvMaterializeCPSR(cpu);

    cpuPrvSetPSRlo8(cpu, newLowBits);
    cpu->SPSR = spsr;
    cpu->regs[REG_NO_LR] = lr;
    cpu->regs[REG_NO_PC] = vector_pc;
}

// input addr is VA not MVA
static void cpuPrvHandleMemErr(struct ArmCpu *cpu, uint32_t addr, bool write, bool instrFetch,
                               uint_fast8_t fsr) {
// FCSE
#ifdef SUPPORT_FCSE
    if (addr < 0x02000000UL)  // report addr is MVA
        addr |= cpu->pid;
#endif

    if (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        cp15MMUSetFaultStatus(cpu->cp15.cp15mmu, addr, fsr);
    }

    if (instrFetch) {
        // handle prefetch abort (LR is addr of aborted instr + 4)
        cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_P_ABT, cpu->curInstrPC + 4,
                        ARM_SR_MODE_ABT | ARM_SR_I);
    } else {
        // handle data abort (LR is addr of aborted instr + 8)
        cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_D_ABT, cpu->curInstrPC + 8,
                        ARM_SR_MODE_ABT | ARM_SR_I);
    }
}

template <bool wasT>
static FORCE_INLINE uint32_t cpuPrvArmAdrMode_1(struct ArmCpu *cpu, uint32_t instr,
                                                bool *carryOutP) {
    uint_fast8_t v, a;
    bool co = cpu->flags & ARM_SR_C;  // be default carry out = C flag
    uint32_t ret;
    struct ImmShift *shift;

    if (instr & 0x02000000UL) {  // immed

        v = (instr >> 7) & 0x1E;
        ret = cpuPrvROR(instr & 0xFF, v);
        if (v) co = !!(ret & 0x80000000UL);
    } else {
        v = (instr >> 5) & 3;                         // get shift type
        ret = cpuPrvGetReg<wasT>(cpu, instr & 0x0F);  // get Rm

        if (instr & 0x00000010UL) {
            a = cpuPrvGetRegNotPC(cpu, (instr >> 8) & 0x0F);
            shift = table_immShiftReg + ((v << 8) | (a & 0xff));

        } else {
            a = (instr >> 7) & 0x1F;
            shift = table_immShiftImm + ((v << 5) | a);
        }

        switch (shift->type) {  // perform shifts
            case shiftTypeNoop:
                break;

            case shiftTypeLSL:  // LSL
                co = ret & shift->coBit;
                ret <<= shift->shift;
                break;

            case shiftTypeLSR:  // LSR
                co = ret & shift->coBit;
                ret >>= shift->shift;
                break;

            case shiftTypeASR:  // ASR
                co = ret & shift->coBit;
                ret = (int32_t)ret >> shift->shift;
                break;

            case shiftTypeROR:  // ROR
                co = ret & shift->coBit;
                ret = cpuPrvROR(ret, shift->shift);
                break;

            case shiftTypeZero:
                co = ret & shift->coBit;
                ret = 0;
                break;

            case shiftTypeRRX:
                a = co;
                co = ret & 1;
                ret = ret >> 1;
                if (a) ret |= 0x80000000UL;
                break;
        }
    }

    *carryOutP = co;
    return ret;
}

/*
idea:

addbefore is what to add to add to base reg before addressing, addafter is what to add after. we
ALWAYS do writeback, but if not requested by instr, it will be zero

for [Rx, 5]   baseReg = x addbefore = 5 addafter = -5
for [Rx, 5]!  baseReg = x addBefore = 0 addafter = 0
for [Rx], 5   baseReg = x addBefore = 0 addAfter = 5

t = T bit (LDR vs LDRT)

baseReg is returned in return val along with flags:


ARM_MODE_2_REG	is mask for reg
ARM_MODE_2_WORD	is flag for word access
ARM_MODE_2_LOAD	is flag for load
ARM_MODE_2_INV	is flag for invalid instructions
ARM_MODE_2_T	is flag for T


*/
static uint_fast8_t cpuPrvArmAdrModeDecode_2(uint32_t instr) {
    uint_fast8_t mode = 0;

    if (!(instr & 0x00400000UL)) mode |= ARM_MODE_2_WORD;
    if (instr & 0x00100000UL) mode |= ARM_MODE_2_LOAD;
    if (!(instr & 0x01000000UL)) {
        if (instr & 0x00200000UL) mode |= ARM_MODE_2_T;
    }

    return mode;
}

/*
same comments as for addr mode 2 apply

#define ARM_MODE_3_REG	0x0F	//flag for actual reg number used
#define ARM_MODE_3_TYPE	0x30	//flag for the below 4 types
#define ARM_MODE_3_H	0x00
#define ARM_MODE_3_SH	0x10
#define ARM_MODE_3_SB	0x20
#define ARM_MODE_3_D	0x30
#define ARM_MODE_3_LOAD	0x40
#define ARM_MODE_3_INV	0x80
*/
static uint_fast8_t cpuPrvArmAdrModeDecode_3(uint32_t instr) {
    uint_fast8_t reg = 0;

    reg = (instr >> 16) & 0x0F;

    if (!(instr & 0x00400000UL) && (instr & 0x00000F00UL))
        reg |= ARM_MODE_3_INV;  // bits 8-11 must be 1 always

    switch (((instr >> 5) & 0x3) | ((instr >> 18) & 0x04)) {
        case 0x7:  // S && H && L
            reg |= ARM_MODE_3_SH;
            reg |= ARM_MODE_3_LOAD;
            break;

        case 0x3:  // S && H && !L
            reg |= ARM_MODE_3_D;
            break;

        case 0x6:  // S && !H && L
            reg |= ARM_MODE_3_SB;
            reg |= ARM_MODE_3_LOAD;
            break;

        case 0x2:  // S && !H && !L
            reg |= ARM_MODE_3_D;
            reg |= ARM_MODE_3_LOAD;
            break;

        case 0x5:  // !S && H && L
            reg |= ARM_MODE_3_LOAD;
            break;

        case 0x1:  // !S && H && !L
            break;

        case 0x0:  // !S && !H && !L
            reg |= ARM_MODE_3_INV;
            break;
    }

#ifdef STRICT_CPU
    if ((instr & 0x00000090UL) != 0x00000090UL)
        reg |= ARM_MODE_3_INV;  // bits 4 and 7 must be 1 always

    if (!(instr & 0x01000000UL) && (instr & 0x00200000UL)) {
        if (instr & 0x00200000UL)
            reg |= ARM_MODE_3_INV;  // W must be 0 in this case, else unpredictable (in this case -
                                    // invalid instr)
    }
#endif
    return reg;
}

/*
        #define ARM_MODE_4_REG	0x0F
        #define ARM_MODE_4_INC	0x10	//incr or decr
        #define ARM_MODE_4_BFR	0x20	//after or before
        #define ARM_MODE_4_WBK	0x40	//writeback?
        #define ARM_MODE_4_S	0x80	//S bit set?
*/

static uint_fast8_t cpuPrvArmAdrModeDecode_4(uint32_t instr) {
    uint_fast8_t mode = 0;

    if (instr & 0x00200000UL) mode |= ARM_MODE_4_WBK;
    if (instr & 0x00800000UL) mode |= ARM_MODE_4_INC;
    if (instr & 0x01000000UL) mode |= ARM_MODE_4_BFR;

    return mode;
}

/*
#define ARM_MODE_5_REG		0x0F
#define ARM_MODE_5_IS_OPTION	0x10	//is value option (as opposed to offset)
#define ARM_MODE_5_RR		0x20	//MCRR or MRCC instrs
*/
static FORCE_INLINE uint_fast8_t cpuPrvArmAdrMode_5(struct ArmCpu *cpu, uint32_t instr,
                                                    uint32_t *addBeforeP, uint32_t *addAfterP,
                                                    uint8_t *optionValP) {
    uint_fast8_t reg;
    uint32_t val;

    val = instr & 0xFF;
    reg = (instr >> 16) & 0x0F;

    *addBeforeP = 0;
    *addAfterP = 0;
    *optionValP = 0;

    if (!(instr & 0x01000000UL)) {  // unindexed or postindexed

        if (instr & 0x00200000UL)  // postindexed
            *addAfterP = val;
        else {  // unindexed
            if (!(instr & 0x00800000UL))
                reg |= ARM_MODE_5_RR;  // U must be 1 for unindexed, else it is MCRR/MRCC
            *optionValP = val;
        }
    } else {  // offset or preindexed

        *addBeforeP = val;

        if (instr & 0x00200000UL)  // preindexed
            *addAfterP = val;
    }

    if (!(reg & ARM_MODE_5_IS_OPTION)) {
        if (!(instr & 0x00800000UL)) {
            *addBeforeP = -*addBeforeP;
            *addAfterP = -*addAfterP;
        }
    }
    return reg;
}

template <bool spsr>
static FORCE_INLINE void cpuPrvSetPSR(struct ArmCpu *cpu, uint_fast8_t mask, uint32_t val) {
    if constexpr (spsr)  // setting SPSR in sys or usr mode is no harm since they arent used, so
                         // just do it without any checks
        cpu->SPSR = val;
    else {
        if (cpu->privileged && (mask & 1)) cpuPrvSetPSRlo8(cpu, val);

        if (mask & 8) cpuPrvSetPSRhi8(cpu, val);
    }
}

static FORCE_INLINE bool cpuPrvSignedAdditionOverflows(int32_t a, int32_t b, int32_t sum) {
    int32_t c;

    return __builtin_add_overflow_i32(a, b, &c);
}

static FORCE_INLINE bool cpuPrvSignedSubtractionOverflows(int32_t a, int32_t b,
                                                          int32_t diff)  // diff = a - b
{
    int32_t c;

    return __builtin_sub_overflow_i32(a, b, &c);
}

static FORCE_INLINE int32_t cpuPrvMedia_signedSaturate32(int32_t sign) {
    return (sign < 0) ? -0x80000000L : 0x7fffffffl;
}

template <int memorySystemKind, int size, bool write>
static FORCE_INLINE bool cpuPrvMemOpEx(struct ArmCpu *cpu, void *buf, uint32_t vaddr,
                                       bool priviledged, uint_fast8_t *fsrP) {
    gdbStubReportMemAccess(cpu->debugStub, vaddr, size, write);

    if constexpr (size > 1) {
        if (vaddr & (size - 1)) {
            if (fsrP) *fsrP = 1;  // alignment fault;
            return false;
        }
    }

// FCSE
#ifdef SUPPORT_FCSE
    if (vaddr < 0x02000000UL) vaddr |= cpu->pid;
#endif

    uint32_t pa;
    if constexpr (memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        MMUTranslateResult translateResult =
            mmuTranslate(cpu->memorySystem.mmu, vaddr, priviledged, write);

        if (!MMU_TRANSLATE_RESULT_OK(translateResult)) {
            *fsrP = MMU_TRANSLATE_RESULT_FSR(translateResult);
            return false;
        }

        pa = MMU_TRANSLATE_RESULT_PA(translateResult);
    } else {
        if (!MPU_TEST_RESULT_OK(mpuTestAddress(cpu->memorySystem.mpu, vaddr, priviledged, write))) {
            *fsrP = 1;
            return false;
        }

        pa = vaddr;
    }

    bool ok = memAccess<size, write>(cpu->mem, pa, buf);

    if (!ok) {
        if (fsrP) *fsrP = 10;  // external abort on non-linefetch

        return false;
    }

    return true;
}

template <int size, bool write>
static FORCE_INLINE bool cpuPrvMemOpExGeneric(struct ArmCpu *cpu, void *buf, uint32_t vaddr,
                                              bool priviledged, uint_fast8_t *fsrP) {
    if (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        return cpuPrvMemOpEx<ARM_MEMORY_SYSTEM_MMU, size, write>(cpu, buf, vaddr, priviledged,
                                                                 fsrP);
    } else {
        return cpuPrvMemOpEx<ARM_MEMORY_SYSTEM_MPU, size, write>(cpu, buf, vaddr, priviledged,
                                                                 fsrP);
    }
}

// for internal use
template <int memorySystemKind, int size, bool write>
static FORCE_INLINE bool cpuPrvMemOp(struct ArmCpu *cpu, void *buf, uint32_t vaddr,
                                     bool priviledged, uint_fast8_t *fsrP) {
#ifdef __EMSCRIPTEN__
    return cpuPrvMemOpEx<memorySystemKind, size, write>(cpu, buf, vaddr, priviledged, fsrP);
#else
    if (cpuPrvMemOpEx<memorySystemKind, size, write>(cpu, buf, vaddr, priviledged, fsrP))
        return true;

    fprintf(stderr, "%c of %u bytes to 0x%08lx failed!\n", (int)(write ? 'W' : 'R'), (unsigned)size,
            (unsigned long)vaddr);

    gdbStubDebugBreakRequested(cpu->debugStub);

    return false;
#endif
}

// for internal use
template <int size, bool write>
static FORCE_INLINE bool cpuPrvMemOpGeneric(struct ArmCpu *cpu, void *buf, uint32_t vaddr,
                                            bool priviledged, uint_fast8_t *fsrP) {
#ifdef __EMSCRIPTEN__
    return cpuPrvMemOpExGeneric<size, write>(cpu, buf, vaddr, priviledged, fsrP);
#else
    if (cpuPrvMemOpExGeneric<size, write>(cpu, buf, vaddr, priviledged, fsrP)) return true;

    fprintf(stderr, "%c of %u bytes to 0x%08lx failed!\n", (int)(write ? 'W' : 'R'), (unsigned)size,
            (unsigned long)vaddr);

    gdbStubDebugBreakRequested(cpu->debugStub);

    return false;
#endif
}

// for external use
bool cpuMemOpExternal(struct ArmCpu *cpu, void *buf, uint32_t vaddr, uint_fast8_t size,
                      bool write)  // for external use
{
    if (write) {
        switch (size) {
            case 1:
                return cpuPrvMemOpExGeneric<1, true>(cpu, buf, vaddr, true, NULL);

            case 2:
                return cpuPrvMemOpExGeneric<2, true>(cpu, buf, vaddr, true, NULL);

            case 4:
                return cpuPrvMemOpExGeneric<4, true>(cpu, buf, vaddr, true, NULL);

            case 8:
                return cpuPrvMemOpExGeneric<8, true>(cpu, buf, vaddr, true, NULL);

            default:
                ERR("invalid size %i\n", size);
        }
    } else {
        switch (size) {
            case 1:
                return cpuPrvMemOpExGeneric<1, false>(cpu, buf, vaddr, true, NULL);

            case 2:
                return cpuPrvMemOpExGeneric<2, false>(cpu, buf, vaddr, true, NULL);

            case 4:
                return cpuPrvMemOpExGeneric<4, false>(cpu, buf, vaddr, true, NULL);

            case 8:
                return cpuPrvMemOpExGeneric<8, false>(cpu, buf, vaddr, true, NULL);

            default:
                ERR("invalid size %i\n", size);
        }
    }
}

static FORCE_INLINE uint64_t cpuPrv64FromHalves(uint64_t hi, uint32_t lo) {
    // better than shifting in almost all compilers
    union {
        struct {
#if __BYTE_ORDER == __LITTLE_ENDIAN
            uint32_t lo;
            uint32_t hi;
#elif __BYTE_ORDER == __BIG_ENDIAN
            uint32_t hi;
            uint32_t lo;
#else
    #error "endianness undefined"
#endif
        };
        uint64_t val;
    } t;

    t.hi = hi;
    t.lo = lo;

    return t.val;
}

static FORCE_INLINE bool cpuPrvSignedSubtractionWithPossibleCarryOverflows(
    uint32_t a, uint32_t b,
    uint32_t diff)  // diff = a - b
{
    return ((a ^ b) & (a ^ diff)) >> 31;
}

static FORCE_INLINE bool cpuPrvSignedAdditionWithPossibleCarryOverflows(uint32_t a, uint32_t b,
                                                                        uint32_t sum) {
    return ((a ^ b ^ 0x80000000UL) & (a ^ sum)) >> 31;
}

static void cpuPrvHandlePaceMemoryFault(struct ArmCpu *cpu) {
    uint32_t addr;
    bool wasWrite;
    uint_fast8_t fsr;

    paceGetMemeryFault(&addr, &wasWrite, &fsr);
    cpuPrvHandleMemErr(cpu, addr, wasWrite, false, fsr);

#ifndef __EMSCRIPTEN__
    fprintf(stderr, "memory fault in PACE %s at 0x%08x\n", wasWrite ? "writing" : "reading", addr);
#endif
}

template <int memorySystemKind, bool wasT>
static void execFn_noop(struct ArmCpu *cpu, uint32_t instr) {}

// PACE entrypoint was called from ARM: regular invocation
template <int memorySystemKind>
static void execFn_paceEnter(struct ArmCpu *cpu, uint32_t instr) {
    uint_fast8_t fsr = 0;

    for (uint8_t reg : {REG_NO_LR, 11, 10, 9, 8, 7, 6, 5, 4, 0}) {
        cpu->regs[REG_NO_SP] -= 4;

        if (!cpuPrvMemOp<memorySystemKind, 4, true>(cpu, &cpu->regs[reg], cpu->regs[REG_NO_SP],
                                                    cpu->privileged, &fsr))
            return cpuPrvHandleMemErr(cpu, cpu->regs[REG_NO_SP], true, false, fsr);
    }

    paceSetPriviledged(cpu->privileged);
    paceSetStatePtr(cpu->regs[0]);

    if (!paceLoad68kState()) return cpuPrvHandlePaceMemoryFault(cpu);

    cpu->modePace = true;
    cpu->paceOffset = cpu->curInstrPC - cpu->pacePatch->enterPace;

    cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);

#ifdef TRACE_PACE
    fprintf(stderr, "enter PACE\n");
#endif

    return;
}

// PACE execution was resumed from ARM: resume after interrupt / exception
static void execFn_paceResume(struct ArmCpu *cpu, uint32_t instr) {
    paceSetPriviledged(cpu->privileged);
    paceSetStatePtr(cpu->regs[0]);

    if (!paceLoad68kState()) return cpuPrvHandlePaceMemoryFault(cpu);

    cpu->modePace = true;
    cpu->paceOffset = cpu->curInstrPC - 4 - cpu->pacePatch->enterPace;
    cpu->regs[REG_NO_PC] = cpu->paceOffset + cpu->pacePatch->resumePace;

    cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);

#ifdef TRACE_PACE
    fprintf(stderr, "resume PACE\n");
#endif
}

// PACE was reentered after a callout
template <int memorySystemKind>
static void execFn_paceReturnFromCallout(struct ArmCpu *cpu, uint32_t instr) {
    uint_fast8_t fsr = 0;

    // restore r0 / state pointer from stack
    if (!cpuPrvMemOp<memorySystemKind, 4, false>(cpu, &cpu->regs[0], cpu->regs[REG_NO_SP],
                                                 cpu->privileged, &fsr))
        return cpuPrvHandleMemErr(cpu, cpu->regs[REG_NO_SP], false, false, fsr);

    // restore r9 / dispatch table pointer from stack
    if (!cpuPrvMemOp<memorySystemKind, 4, false>(cpu, &cpu->regs[9], cpu->regs[REG_NO_SP] + 24,
                                                 cpu->privileged, &fsr))
        return cpuPrvHandleMemErr(cpu, cpu->regs[REG_NO_SP] + 24, false, false, fsr);

    paceSetPriviledged(cpu->privileged);
    paceSetStatePtr(cpu->regs[0]);

    if (!paceLoad68kState()) return cpuPrvHandlePaceMemoryFault(cpu);

    cpu->modePace = true;
    cpu->paceOffset = cpu->curInstrPC - 8 - cpu->pacePatch->enterPace;
    cpu->regs[REG_NO_PC] = cpu->paceOffset + cpu->pacePatch->resumePace;

    cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);

#ifdef TRACE_PACE
    fprintf(stderr, "PACE return from callout\n");
#endif
}

static void execFn_peephole_ADC_udiv10(struct ArmCpu *cpu, uint32_t instr) {
    const uint32_t num = cpuPrvGetRegNotPC(cpu, 0);

    cpuPrvSetRegNotPC(cpu, 0, num / 10ul);
    cpuPrvSetRegNotPC(cpu, 1, num % 10ul);

    cpuPrvSetPC(cpu, cpuPrvGetRegNotPC(cpu, REG_NO_LR));
}

static void execFn_peephole_ADC_sdiv10(struct ArmCpu *cpu, uint32_t instr) {
    const int32_t num = cpuPrvGetRegNotPC(cpu, 0);

    cpuPrvSetRegNotPC(cpu, 0, num / 10l);
    cpuPrvSetRegNotPC(cpu, 1, num % 10l);

    cpuPrvSetPC(cpu, cpuPrvGetRegNotPC(cpu, REG_NO_LR));
}

template <int memorySystemKind>
static void execFn_peephole_ADC_memcpy(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t src = cpuPrvGetRegNotPC(cpu, 1);
    uint32_t dest = cpuPrvGetRegNotPC(cpu, 0);
    uint32_t size = cpuPrvGetRegNotPC(cpu, 2);

    // This should not be necessary, but it works around a bug where UDMH fails to
    // invalidate the cache...
    icacheInvalRange(cpu->ic, dest, size);

    MemcpyResult result;
    if constexpr (memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        memcpy_armToArm(dest, src, size, cpu->privileged, cpu->mem, cpu->memorySystem.mmu, &result);
    } else {
        memcpy_armToArm(dest, src, size, cpu->privileged, cpu->mem, cpu->memorySystem.mpu, &result);
    }

    if (!result.ok) {
        cpuPrvHandleMemErr(cpu, result.faultAddr, result.wasWrite, false, result.fsr);
    } else {
        cpuPrvSetPC(cpu, cpuPrvGetRegNotPC(cpu, REG_NO_LR));
    }
}

template <int memorySystemKind, bool wasT>
static void execFn_invalid(struct ArmCpu *cpu, uint32_t instr) {
    fprintf(stderr, "Invalid instr 0x%08lx seen at 0x%08lx with CPSR 0x%08lx\n",
            (unsigned long)instr, (unsigned long)cpu->curInstrPC,
            (unsigned long)cpuPrvMaterializeCPSR(cpu));

    cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_UND, cpu->curInstrPC + (wasT ? 2 : 4),
                    ARM_SR_MODE_UND | ARM_SR_I);
}

template <int memorySystemKind, bool wasT, bool align2>
static void execFn_b2thumb(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t ea;

    ea = instr << 8;
    ea = ((int32_t)ea) >> 7;
    ea += 4;
    if (!wasT) ea <<= 1;
    ea += cpu->curInstrPC;

    if (align2) ea += 2;
    cpu->regs[REG_NO_LR] = cpu->curInstrPC + (wasT ? 2 : 4);
    if (!cpu->T) ea |= 1UL;  // set T flag if needed

    cpuPrvSetPC(cpu, ea);
}

template <int memorySystemKind, bool wasT, bool two>
static void execFn_cp_mem2reg(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t addBefore, addAfter;
    uint_fast8_t mode, cpNo;
    uint8_t memVal8;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpNo = (instr >> 8) & 0x0F;
    mode = cpuPrvArmAdrMode_5(cpu, instr, &addBefore, &addAfter, &memVal8);

    if (cpNo >= 14) {  // cp14 and cp15 are for priviledged users only
        if (!cpu->privileged) goto invalid_instr;
    } else if (!(cpu->CPAR & (1UL << cpNo)))  // others are access-controlled by CPAR
        goto invalid_instr;

    if (mode & ARM_MODE_5_RR) {  // handle MCRR, MRCC

        if (!cpu->coproc[cpNo].twoRegF ||
            !cpu->coproc[cpNo].twoRegF(cpu, cpu->coproc[cpNo].userData, !!(instr & 0x00100000UL),
                                       (instr >> 4) & 0x0F, (instr >> 12) & 0x0F,
                                       (instr >> 16) & 0x0F, instr & 0x0F))
            goto invalid_instr;
    } else {  // handle LDC/STC

        if (!cpu->coproc[cpNo].memAccess ||
            !cpu->coproc[cpNo].memAccess(cpu, cpu->coproc[cpNo].userData, two,
                                         !!(instr & 0x00400000UL), !(instr & 0x00100000UL),
                                         (instr >> 12) & 0x0F, mode & ARM_MODE_5_REG, addBefore,
                                         addAfter, (mode & ARM_MODE_5_IS_OPTION) ? &memVal8 : NULL))
            goto invalid_instr;
    }

    return;

invalid_instr:
    execFn_invalid<memorySystemKind, wasT>(cpu, instr);
}

template <int memorySystemKind, bool wasT, bool two>
static void execFn_cp_dp(struct ArmCpu *cpu, uint32_t instr) {
    uint_fast8_t cpNo;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpNo = (instr >> 8) & 0x0F;

    if (cpNo >= 14) {  // cp14 and cp15 are for priviledged users only
        if (!cpu->privileged) goto invalid_instr;
    } else if (!(cpu->CPAR & (1UL << cpNo)))  // others are access-controlled by CPAR
        goto invalid_instr;

    if (instr & 0x00000010UL) {  // MCR[2]/MRC[2]

        if (!cpu->coproc[cpNo].regXfer ||
            !cpu->coproc[cpNo].regXfer(cpu, cpu->coproc[cpNo].userData, two,
                                       !!(instr & 0x00100000UL), (instr >> 21) & 0x07,
                                       (instr >> 12) & 0x0F, (instr >> 16) & 0x0F, instr & 0x0F,
                                       (instr >> 5) & 0x07))
            goto invalid_instr;
    } else {  // CDP

        if (!cpu->coproc[cpNo].dataProcessing ||
            !cpu->coproc[cpNo].dataProcessing(
                cpu, cpu->coproc[cpNo].userData, two, (instr >> 20) & 0x0F, (instr >> 12) & 0x0F,
                (instr >> 16) & 0x0F, instr & 0x0F, (instr >> 5) & 0x07))
            goto invalid_instr;
    }

    return;

invalid_instr:
    execFn_invalid<memorySystemKind, wasT>(cpu, instr);
}

template <int memorySystemKind, bool wasT, int tag>
static void execFn_swb(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t op1, ea, memVal32;
    bool ok;
    uint_fast8_t fsr;
    uint8_t memVal8;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    switch (tag) {
        case 0:  // SWP

            ea = cpuPrvGetRegNotPC(cpu, (instr >> 16) & 0x0F);
            ok = cpuPrvMemOp<memorySystemKind, 4, false>(cpu, &memVal32, ea, cpu->privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                return;
            }
            op1 = memVal32;
            memVal32 = cpuPrvGetRegNotPC(cpu, instr & 0x0F);
            ok = cpuPrvMemOp<memorySystemKind, 4, true>(cpu, &memVal32, ea, cpu->privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, true, false, fsr);
                return;
            }
            cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, op1);
            break;

        case 4:  // SWPB

            ea = cpuPrvGetRegNotPC(cpu, (instr >> 16) & 0x0F);
            ok = cpuPrvMemOp<memorySystemKind, 1, false>(cpu, &memVal8, ea, cpu->privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                return;
            }
            op1 = memVal8;
            memVal8 = cpuPrvGetRegNotPC(cpu, instr & 0x0F);
            ok = cpuPrvMemOp<memorySystemKind, 1, true>(cpu, &memVal8, ea, cpu->privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, true, false, fsr);
                return;
            }
            cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, op1);
            break;

        default:
            return execFn_invalid<memorySystemKind, wasT>(cpu, instr);
    }
}

template <int memorySystemKind, bool wasT, int tag, bool flags>
static void execFn_mult(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t op1, op2, res;
    uint64_t res64;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    switch (tag) {  // multiplies

        case 0:  // MUL
        case 1:

            res = 0;
#ifdef STRICT_CPU
            if (instr & 0x0000F000UL) goto invalid_instr;
#endif
            goto mul32;

        case 2:  // MLA
        case 3:

            res = cpuPrvGetRegNotPC(cpu, (instr >> 12) & 0x0F);
        mul32:
            res +=
                cpuPrvGetRegNotPC(cpu, (instr >> 8) & 0x0F) * cpuPrvGetRegNotPC(cpu, instr & 0x0F);
            cpuPrvSetRegNotPC(cpu, (instr >> 16) & 0x0F, res);
            if (flags) {  // S

                cpu->flags &= ~(ARM_SR_Z | ARM_SR_N);
                if (!res) cpu->flags |= ARM_SR_Z;
                cpu->flags |= (res & 0x80000000UL);
            }
            return;

        case 8:  // UMULL
        case 9:
        case 12:  // SMULL
        case 13:

            res64 = 0;
            goto mul64;

        case 10:  // UMLAL
        case 11:
        case 14:  // SMLAL
        case 15:

            res64 = cpuPrv64FromHalves(cpuPrvGetRegNotPC(cpu, (instr >> 16) & 0x0F),
                                       cpuPrvGetRegNotPC(cpu, (instr >> 12) & 0x0F));

        mul64:
            op1 = cpuPrvGetRegNotPC(cpu, (instr >> 8) & 0x0F);
            op2 = cpuPrvGetRegNotPC(cpu, instr & 0x0F);

            if (instr & 0x00400000UL)
                res64 += (int64_t)(int32_t)op1 * (int64_t)(int32_t)op2;
            else
                res64 += (uint64_t)(uint32_t)op1 * (uint64_t)(uint32_t)op2;

            cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, res64);
            cpuPrvSetRegNotPC(cpu, (instr >> 16) & 0x0F, res64 >> 32);

            if (flags) {  // S

                cpu->flags &= ~(ARM_SR_Z | ARM_SR_N);
                if (!res64) cpu->flags |= ARM_SR_Z;
                cpu->flags |= (res64 & 0x8000000000000000ULL) >> 32;
            }
            break;

        default:
            return execFn_invalid<memorySystemKind, wasT>(cpu, instr);
    }
}

template <int memorySystemKind, bool wasT, int mode, bool pc, bool addBefore, bool addAfter,
          bool immediate, bool negate>
static void execFn_load_store_1(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t ea, increment;
    bool ok;
    uint_fast8_t fsr, reg;
    uint16_t memVal16;
    uint8_t memVal8;
    uint32_t doubleMem[2];

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    reg = (instr >> 16) & 0x0F;

    if constexpr (addBefore || addAfter) {
        increment = immediate ? ((instr >> 4) & 0xF0) | (instr & 0x0F)
                              : cpuPrvGetRegNotPC(cpu, instr & 0x0F);

        if constexpr (negate) increment = -increment;
    }

    ea = cpuPrvGetReg<wasT, pc>(cpu, reg);
    if constexpr (addBefore) ea += increment;

    if (mode & ARM_MODE_3_LOAD) {
        switch (mode & ARM_MODE_3_TYPE) {
            case ARM_MODE_3_H:

                ok = cpuPrvMemOp<memorySystemKind, 2, false>(cpu, &memVal16, ea, cpu->privileged,
                                                             &fsr);
                if (!ok) {
                    cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                    return;
                }
                cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, memVal16);
                break;

            case ARM_MODE_3_SH:

                ok = cpuPrvMemOp<memorySystemKind, 2, false>(cpu, &memVal16, ea, cpu->privileged,
                                                             &fsr);
                if (!ok) {
                    cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                    return;
                }
                cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, (int32_t)(int16_t)memVal16);
                break;

            case ARM_MODE_3_SB:

                ok = cpuPrvMemOp<memorySystemKind, 1, false>(cpu, &memVal8, ea, cpu->privileged,
                                                             &fsr);
                if (!ok) {
                    cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                    return;
                }
                cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, (int32_t)(int8_t)memVal8);
                break;

            case ARM_MODE_3_D:

                ok = cpuPrvMemOp<memorySystemKind, 8, false>(cpu, doubleMem, ea, cpu->privileged,
                                                             &fsr);
                if (!ok) {
                    cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                    return;
                }

                cpuPrvSetRegNotPC(cpu, ((instr >> 12) & 0x0F) + 0, doubleMem[0]);
                cpuPrvSetRegNotPC(cpu, ((instr >> 12) & 0x0F) + 1, doubleMem[1]);
                break;
        }
    } else {
        switch (mode & ARM_MODE_3_TYPE) {
            case ARM_MODE_3_H:
                memVal16 = mode & ARM_MDOE_3_PCREL
                               ? cpuPrvGetReg<wasT, true>(cpu, (instr >> 12) & 0x0F)
                               : cpuPrvGetRegNotPC(cpu, (instr >> 12) & 0x0F);
                ok = cpuPrvMemOp<memorySystemKind, 2, true>(cpu, &memVal16, ea, cpu->privileged,
                                                            &fsr);
                if (!ok) {
                    cpuPrvHandleMemErr(cpu, ea, true, false, fsr);
                    return;
                }
                break;

            case ARM_MODE_3_SH:
            case ARM_MODE_3_SB:
                return execFn_invalid<memorySystemKind, wasT>(cpu, instr);

            case ARM_MODE_3_D:

                doubleMem[0] = cpuPrvGetRegNotPC(cpu, ((instr >> 12) & 0x0F) + 0);
                doubleMem[1] = cpuPrvGetRegNotPC(cpu, ((instr >> 12) & 0x0F) + 1);
                ok = cpuPrvMemOp<memorySystemKind, 8, true>(cpu, doubleMem, ea, cpu->privileged,
                                                            &fsr);
                if (!ok) {
                    cpuPrvHandleMemErr(cpu, ea, true, false, fsr);
                    return;
                }
                break;
        }
    }

    if constexpr (addAfter) {
        if constexpr (addBefore)
            cpuPrvSetRegNotPC(cpu, reg, ea);
        else
            cpuPrvSetRegNotPC(cpu, reg, ea + increment);
    }
}

template <int memorySystemKind, bool wasT>
static void execFn_clz(struct ArmCpu *cpu, uint32_t instr) {
    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, cpuPrvClz(cpuPrvGetRegNotPC(cpu, instr & 0xF)));
}

template <int memorySystemKind, bool wasT, bool link>
static void execFn_bl_reg(struct ArmCpu *cpu, uint32_t instr) {
    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpuPrvSetPC(cpu, cpuPrvGetReg<wasT>(cpu, instr & 0x0F));

    if (link)
        cpuPrvSetRegNotPC(cpu, REG_NO_LR,
                          cpu->curInstrPC + (wasT ? 3 : 4));  // save return value for BLX
}

template <int memorySystemKind, bool wasT, bool spsr>
static void execFn_psr2reg(struct ArmCpu *cpu, uint32_t instr) {
    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, spsr ? cpu->SPSR : cpuPrvMaterializeCPSR(cpu));
}

template <int memorySystemKind, bool wasT, bool spsr, bool pc>
static void execFn_reg2psr(struct ArmCpu *cpu, uint32_t instr) {
    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpuPrvSetPSR<spsr>(cpu, (instr >> 16) & 0x0F, cpuPrvGetReg<wasT, pc>(cpu, instr & 0x0F));
}

template <int memorySystemKind, bool wasT, int tag>
static void execFn_dspadd(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t op1, op2, res;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    op1 = cpuPrvGetRegNotPC(cpu, instr & 0x0F);          // Rm
    op2 = cpuPrvGetRegNotPC(cpu, (instr >> 16) & 0x0F);  // Rn
    switch (tag) {                                       // what op?

        case 0:  // QADD

            res = op1 + op2;
            if (cpuPrvSignedAdditionOverflows(op1, op2, res)) {
                cpu->Q = 1;
                res = cpuPrvMedia_signedSaturate32(op1);
            }
            break;

        case 1:  // QSUB

            res = op1 - op2;
            if (cpuPrvSignedAdditionOverflows(op1, op2, res)) {
                cpu->Q = 1;
                res = cpuPrvMedia_signedSaturate32(op1);
            }
            break;
        case 2:  // QDADD

            res = op2 + op2;
            if (cpuPrvSignedAdditionOverflows(op2, op2, res)) {
                cpu->Q = 1;
                res = cpuPrvMedia_signedSaturate32(op2);
            }
            op2 = res;

            res = op1 + op2;
            if (cpuPrvSignedAdditionOverflows(op1, op2, res)) {
                cpu->Q = 1;
                res = cpuPrvMedia_signedSaturate32(op1);
            }
            break;

        case 3:  // QDSUB

            res = op2 + op2;
            if (cpuPrvSignedAdditionOverflows(op2, op2, res)) {
                cpu->Q = 1;
                res = cpuPrvMedia_signedSaturate32(op2);
            }
            op2 = res;

            res = op1 - op2;
            if (cpuPrvSignedAdditionOverflows(op1, op2, res)) {
                cpu->Q = 1;
                res = cpuPrvMedia_signedSaturate32(op1);
            }
            break;

        default:
            __builtin_unreachable();
    }

    cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, res);
}

template <int memorySystemKind, bool wasT>
static void execFn_softbreak(struct ArmCpu *cpu, uint32_t instr) {
    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_P_ABT, cpu->curInstrPC + 4,
                    ARM_SR_MODE_ABT | ARM_SR_I);
}

template <int memorySystemKind, bool wasT, int tag>
static void execFn_dspmul(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t op1, op2, res;
    uint64_t res64;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    op1 = cpuPrvGetRegNotPC(cpu, instr & 0x0F);         // Rm
    op2 = cpuPrvGetRegNotPC(cpu, (instr >> 8) & 0x0F);  // Rs
    switch (tag) {                                      // what op?
        case 0:                                         // SMLAxy
            if (instr & 0x00000020UL)
                op1 >>= 16;
            else
                op1 = (uint16_t)op1;

            if (instr & 0x00000040UL)
                op2 >>= 16;
            else
                op2 = (uint16_t)op2;

            res = (int32_t)(int16_t)op1 * (int32_t)(int16_t)op2;
            op1 = res;
            op2 = cpuPrvGetRegNotPC(cpu, (instr >> 12) & 0x0F);  // Rn
            res = op1 + op2;
            if (cpuPrvSignedAdditionOverflows(op1, op2, res)) cpu->Q = 1;
            cpuPrvSetRegNotPC(cpu, (instr >> 16) & 0x0F, res);
            break;

        case 1:  // SMLAWy/SMULWy

            if (instr & 0x00000040UL)
                op2 >>= 16;
            else
                op2 = (uint16_t)op2;

            res = (((int64_t)(int32_t)op1 * (int64_t)(int16_t)op2) >> 16);

            if ((instr & 0x00000020UL) == 0) {
                op1 = res;
                op2 = cpuPrvGetRegNotPC(cpu, (instr >> 12) & 0x0F);  // Rn
                res = op1 + op2;
                if (cpuPrvSignedAdditionOverflows(op1, op2, res)) cpu->Q = 1;
            }

            cpuPrvSetRegNotPC(cpu, (instr >> 16) & 0x0F, res);
            break;

        case 2:  // SMLALxy

            if (instr & 0x00000020UL)
                op1 >>= 16;
            else
                op1 = (uint16_t)op1;

            if (instr & 0x00000040UL)
                op2 >>= 16;
            else
                op2 = (uint16_t)op2;

            res64 = cpuPrv64FromHalves(cpuPrvGetRegNotPC(cpu, (instr >> 16) & 0x0F),
                                       cpuPrvGetRegNotPC(cpu, (instr >> 12) & 0x0F));
            res64 += (int32_t)(int16_t)op1 * (int32_t)(int16_t)op2;

            cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, res64);
            cpuPrvSetRegNotPC(cpu, (instr >> 16) & 0x0F, res64 >> 32);
            break;

        case 3:  // SMULxy
            if (instr & 0x00000020UL)
                op1 >>= 16;
            else
                op1 = (uint16_t)op1;

            if (instr & 0x00000040UL)
                op2 >>= 16;
            else
                op2 = (uint16_t)op2;

            res = (int32_t)(int16_t)op1 * (int32_t)(int16_t)op2;
            cpuPrvSetRegNotPC(cpu, (instr >> 16) & 0x0F, res);
            break;
    }
}

template <int memorySystemKind, bool wasT, int op, bool setFlags, bool srcPc, bool destPc,
          int tier = 0>
static void execFn_dproc(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t op1, op2, res, sr;
    uint64_t res64;
    bool cOut;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    op2 = cpuPrvArmAdrMode_1<wasT>(cpu, instr, &cOut);

    switch (op) {
        case 0:  // AND
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 & op2;
            break;

        case 1:  // EOR
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 ^ op2;
            break;

        case 2:  // SUB
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 - op2;
            if (setFlags) {
                cpu->flags &= ~ARM_SR_V;
                if (cpuPrvSignedSubtractionOverflows(op1, op2, res)) cpu->flags |= ARM_SR_V;
                cOut = !__builtin_sub_overflow_u32(op1, op2, &res);
            }
            break;

        case 3:  // RSB
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op2 - op1;
            if (setFlags) {
                cpu->flags &= ~ARM_SR_V;
                if (cpuPrvSignedSubtractionOverflows(op2, op1, res)) cpu->flags |= ARM_SR_V;
                cOut = !__builtin_sub_overflow_u32(op2, op1, &res);
            }
            break;

        case 4:  // ADD
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 + op2;
            if (setFlags) {
                cpu->flags &= ~ARM_SR_V;
                if (cpuPrvSignedAdditionOverflows(op1, op2, res)) cpu->flags |= ARM_SR_V;
                cOut = __builtin_add_overflow_u32(op1, op2, &res);
            }
            break;

        case 5:  // ADC
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = res64 = (uint64_t)op1 + op2 + ((cpu->flags & ARM_SR_C) >> 29);
            if (setFlags) {  // hard to get this right in C in 32 bits so go to 64...
                cOut = res64 >> 32;
                cpuPrvSignedAdditionWithPossibleCarryOverflows(op1, op2, res);
                cpu->flags &= ~ARM_SR_V;
                if ((res64 >> 31) == 1 || (res64 >> 31) == 2) cpu->flags |= ARM_SR_V;
            }
            break;

        case 6:  // SBC
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = res64 = (uint64_t)op1 - op2 - ((~cpu->flags & ARM_SR_C) >> 29);
            if (setFlags) {  // hard to get this right in C in 32 bits so go to 64...
                cOut = !(res64 >> 32);
                cpu->flags &= ~ARM_SR_V;
                if (cpuPrvSignedSubtractionWithPossibleCarryOverflows(op1, op2, res))
                    cpu->flags |= ARM_SR_V;
            }
            break;

        case 7:  // RSC
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = res64 = (uint64_t)op2 - op1 - ((~cpu->flags & ARM_SR_C) >> 29);
            if (setFlags) {  // hard to get this right in C in 32 bits so go to 64...
                cOut = !(res64 >> 32);
                cpu->flags &= ~ARM_SR_V;
                if (cpuPrvSignedSubtractionWithPossibleCarryOverflows(op2, op1, res))
                    cpu->flags |= ARM_SR_V;
            }
            break;

        case 8:  // TST
            cpu->flags &= ~(ARM_SR_Z | ARM_SR_N | ARM_SR_C);
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 & op2;
            goto dp_flag_set;

        case 9:               // TEQ
            if (!setFlags) {  // MSR CPSR, imm

                cpuPrvSetPSR<false>(cpu, (instr >> 16) & 0x0F,
                                    cpuPrvROR(instr & 0xFF, ((instr >> 8) & 0x0F) * 2));
                return;
            }
            cpu->flags &= ~(ARM_SR_Z | ARM_SR_N | ARM_SR_C);
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 ^ op2;
            goto dp_flag_set;

        case 10:  // CMP
            cpu->flags &= ~(ARM_SR_Z | ARM_SR_N | ARM_SR_C | ARM_SR_V);
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 - op2;
            if (cpuPrvSignedSubtractionOverflows(op1, op2, res)) cpu->flags |= ARM_SR_V;
            cOut = !__builtin_sub_overflow_u32(op1, op2, &res);
            goto dp_flag_set;

        case 11:              // CMN
            if (!setFlags) {  // MSR SPSR, imm

                cpuPrvSetPSR<true>(cpu, (instr >> 16) & 0x0F,
                                   cpuPrvROR(instr & 0xFF, ((instr >> 8) & 0x0F) * 2));
                return;
            }
            cpu->flags &= ~(ARM_SR_Z | ARM_SR_N | ARM_SR_C | ARM_SR_V);
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 + op2;
            cpu->flags &= ~ARM_SR_V;
            if (cpuPrvSignedAdditionOverflows(op1, op2, res)) cpu->flags |= ARM_SR_V;
            cOut = __builtin_add_overflow_u32(op1, op2, &res);
            goto dp_flag_set;

        case 12:  // ORR
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 | op2;
            break;

        case 13:  // MOV
            res = op2;
            break;

        case 14:  // BIC
            op1 = cpuPrvGetReg<wasT, srcPc>(cpu, (instr >> 16) & 0x0F);
            res = op1 & ~op2;
            break;

        case 15:  // MVN
            res = ~op2;
            break;
    }

    if (!setFlags)  // simple store
        cpuPrvSetReg<destPc>(cpu, (instr >> 12) & 0x0F, res);
    else if (destPc) {  // copy SPSR to CPSR. we allow in user
                        // mode too - allowed and faster

        sr = cpu->SPSR;
        cpuPrvSetPSRlo8(cpu, sr);
        cpuPrvSetPSRhi8(cpu, sr);
        cpu->regs[REG_NO_PC] = res;  // do it right here - if we let it use cpuPrvSetReg, it
                                     // will check lower bit...
    } else {                         // store and set flags

        cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, res);
        cpu->flags &= ~(ARM_SR_Z | ARM_SR_N | ARM_SR_C);

    dp_flag_set:
        if (cOut) cpu->flags |= ARM_SR_C;
        if (!res) cpu->flags |= ARM_SR_Z;
        cpu->flags |= (res & 0x80000000UL);
    }
}

template <int memorySystemKind, bool wasT, int mode, bool srcPc, bool destPc, bool addBefore,
          bool addAfter, bool immediate, bool negate>
static void execFn_memop_load_store_2(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t op1, ea, memVal32, increment;
    bool ok;
    uint_fast8_t fsr, sourceReg, destReg;
    uint8_t memVal8;
    bool privileged = cpu->privileged;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    sourceReg = (instr >> 16) & 0x0F;
    if constexpr (mode & ARM_MODE_2_T) privileged = false;

    if constexpr (addBefore || addAfter) {
        if (immediate) {
            increment = instr & 0xFFFUL;
        } else {
            increment = cpuPrvGetRegNotPC(cpu, instr & 0x0F);
            uint8_t shift = (instr >> 7) & 0x1F;

            switch ((instr >> 5) & 3) {
                case 0:  // LSL
                    increment <<= shift;
                    break;

                case 1:  // LSR
                    increment = shift ? (increment >> shift) : 0;
                    break;

                case 2:  // ASR
                    if (!shift) shift = 31;
                    increment = (((int32_t)increment) >> shift);
                    break;

                case 3:  // ROR/RRX
                    if (shift)
                        increment = cpuPrvROR(increment, shift);
                    else {  // RRX
                        increment = increment >> 1;
                        increment |= ((cpu->flags & ARM_SR_C) << 2);
                    }
            }
        }

        if (negate) increment = -increment;
    }

    ea = cpuPrvGetReg<wasT, srcPc>(cpu, sourceReg);
    if constexpr (addBefore) ea += increment;

    if (mode & ARM_MODE_2_LOAD) {
        if (mode & ARM_MODE_2_WORD) {
            ok = cpuPrvMemOp<memorySystemKind, 4, false>(cpu, &memVal32, ea, privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                return;
            }

            destReg = (instr >> 12) & 0x0F;

            // from RePalm:
            //
            // #define CALL_OSCALL(tab,num)	"LDR R12,[R9, #-" #tab "] \nLDR PC,[R12, #"
            // #num "]"
            if constexpr (mode & ARM_MODE_2_SYSCALL) {
                if constexpr (destPc)
                // syscall && destPc -> sourceReg == 9 && destReg == 12
                {
                    cpuPrvSetReg<destPc>(cpu, destReg, memVal32);
                    patchDispatchOnLoadPcFromR12(cpu->patchDispatch, addBefore ? increment : 0,
                                                 cpu->regs);
                } else {
                    // syscall && !destPc -> sourceReg == 12 && destReg == 15
                    cpuPrvSetReg<destPc>(cpu, destReg, memVal32);
                    patchDispatchOnLoadR12FromR9(cpu->patchDispatch, addBefore ? increment : 0);
                }
            } else {
                cpuPrvSetReg<destPc>(cpu, destReg, memVal32);
            }
        } else {
            ok = cpuPrvMemOp<memorySystemKind, 1, false>(cpu, &memVal8, ea, privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, false, false, fsr);
                return;
            }
            cpuPrvSetRegNotPC(cpu, (instr >> 12) & 0x0F, memVal8);
        }
    } else {
        op1 = cpuPrvGetReg<wasT, destPc>(cpu, (instr >> 12) & 0x0F);

        if (mode & ARM_MODE_2_WORD) {
            memVal32 = op1;
            ok = cpuPrvMemOp<memorySystemKind, 4, true>(cpu, &memVal32, ea, privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, true, false, fsr);
                return;
            }
        } else {
            memVal8 = op1;
            ok = cpuPrvMemOp<memorySystemKind, 1, true>(cpu, &memVal8, ea, privileged, &fsr);
            if (!ok) {
                cpuPrvHandleMemErr(cpu, ea, true, false, fsr);
                return;
            }
        }
    }

    if constexpr (addAfter) {
        if constexpr (addBefore)
            cpuPrvSetRegNotPC(cpu, sourceReg, ea);
        else
            cpuPrvSetRegNotPC(cpu, sourceReg, ea + increment);
    }
}

template <int memorySystemKind, bool wasT, int mode, bool isLoad, bool sBit>
static void execFn_memop_load_store_multi(struct ArmCpu *cpu, uint32_t instr) {
    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    bool userModeRegs = false, copySPSR = false, ok;
    uint32_t loadedPc = 0xfffffffful;
    uint_fast8_t fsr;
    uint_fast16_t regsList = instr & 0xffff;
    uint_fast8_t reg = (instr >> 16) & 0x0f;
    uint32_t memVal32, sr, ea;
    uint32_t origBaseRegVal = ea = cpuPrvGetRegNotPC(cpu, reg);

    if (sBit &&
        !((cpu->M == ARM_SR_MODE_USR) || (cpu->M == ARM_SR_MODE_SYS))) {  // sort out what "S" means
        if (isLoad && (regsList & (1 << REG_NO_PC)))
            copySPSR = true;
        else
            userModeRegs = true;
    }

#define LOAD_STORE_MULTI_ITER(idx)                                                                 \
    do {                                                                                           \
        constexpr uint8_t regNo = (mode & ARM_MODE_4_INC) ? idx : 15 - idx;                        \
        if (!(regsList & (1 << regNo))) continue;                                                  \
                                                                                                   \
        if (!isLoad) {                                                                             \
            memVal32 = cpuPrvGetReg<wasT>(cpu, regNo);                                             \
            if (unlikely(userModeRegs)) {                                                          \
                if (regNo >= 8 && regNo <= 12 && (cpu->M == ARM_SR_MODE_FIQ))                      \
                    memVal32 = cpu->extra_regs[regNo - 8];                                         \
                else if (regNo == REG_NO_SP)                                                       \
                    memVal32 = cpu->bank_usr.R13;                                                  \
                else if (regNo == REG_NO_LR)                                                       \
                    memVal32 = cpu->bank_usr.R14;                                                  \
            }                                                                                      \
        }                                                                                          \
                                                                                                   \
        if (mode & ARM_MODE_4_BFR) ea += (mode & ARM_MODE_4_INC) ? 4 : -4;                         \
        ok = cpuPrvMemOp<memorySystemKind, 4, !isLoad>(cpu, &memVal32, ea, cpu->privileged, &fsr); \
        if (!ok) {                                                                                 \
            cpuPrvHandleMemErr(cpu, ea, !isLoad, false, fsr);                                      \
            if (regsList & (1 << reg)) cpuPrvSetReg(cpu, reg, origBaseRegVal);                     \
                                                                                                   \
            return;                                                                                \
        }                                                                                          \
        if (!(mode & ARM_MODE_4_BFR)) ea += (mode & ARM_MODE_4_INC) ? 4 : -4;                      \
                                                                                                   \
        if (isLoad) {                                                                              \
            if (unlikely(userModeRegs)) {                                                          \
                if (regNo >= 8 && regNo <= 12 && (cpu->M == ARM_SR_MODE_FIQ)) {                    \
                    cpu->extra_regs[regNo - 8] = memVal32;                                         \
                    continue;                                                                      \
                } else if (regNo == REG_NO_SP) {                                                   \
                    cpu->bank_usr.R13 = memVal32;                                                  \
                    continue;                                                                      \
                } else if (regNo == REG_NO_LR) {                                                   \
                    cpu->bank_usr.R14 = memVal32;                                                  \
                    continue;                                                                      \
                }                                                                                  \
            }                                                                                      \
                                                                                                   \
            if (unlikely(regNo == REG_NO_PC && copySPSR))                                          \
                loadedPc = memVal32;                                                               \
            else                                                                                   \
                cpuPrvSetReg(cpu, regNo, memVal32);                                                \
        }                                                                                          \
    } while (0)

    LOAD_STORE_MULTI_ITER(0);
    LOAD_STORE_MULTI_ITER(1);
    LOAD_STORE_MULTI_ITER(2);
    LOAD_STORE_MULTI_ITER(3);
    LOAD_STORE_MULTI_ITER(4);
    LOAD_STORE_MULTI_ITER(5);
    LOAD_STORE_MULTI_ITER(6);
    LOAD_STORE_MULTI_ITER(7);
    LOAD_STORE_MULTI_ITER(8);
    LOAD_STORE_MULTI_ITER(9);
    LOAD_STORE_MULTI_ITER(10);
    LOAD_STORE_MULTI_ITER(11);
    LOAD_STORE_MULTI_ITER(12);
    LOAD_STORE_MULTI_ITER(13);
    LOAD_STORE_MULTI_ITER(14);
    LOAD_STORE_MULTI_ITER(15);

#undef LOAD_STORE_MULTI_ITER

    if (mode & ARM_MODE_4_WBK) cpuPrvSetRegNotPC(cpu, reg, ea);
    if (copySPSR) {
        sr = cpu->SPSR;
        cpuPrvSetPSRlo8(cpu, sr);
        cpuPrvSetPSRhi8(cpu, sr);
        cpu->regs[REG_NO_PC] = loadedPc;  // direct write - yes
        if (cpu->T)
            cpu->regs[REG_NO_PC] &= ~1;
        else
            cpu->regs[REG_NO_PC] &= ~3;
    }
}

template <int memorySystemKind, bool wasT, bool link>
static void execFn_bl(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t ea;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    ea = instr << 8;
    ea = ((int32_t)ea) >> 7;
    ea += 4;
    if (!wasT) ea <<= 1;
    ea += cpu->curInstrPC;

    if (instr & 0x01000000UL) cpu->regs[REG_NO_LR] = cpu->curInstrPC + (wasT ? 2 : 4);
    if (cpu->T) ea |= 1UL;  // keep T flag as needed

    cpuPrvSetPC(cpu, ea);
}

template <int memorySystemKind, bool wasT>
static void execFn_swi(struct ArmCpu *cpu, uint32_t instr) {
    uint_fast8_t fsr;

    if (table_conditions[((cpu->flags & 0xf0000000UL) >> 24) | (instr >> 28)]) return;

    if ((wasT && (instr & 0x00fffffful) == 0xab) ||
        (!wasT && (instr & 0x00fffffful) == 0x123456ul)) {
        if (cpu->regs[0] == 4) {
            uint32_t addr = cpu->regs[1];
            uint8_t ch;

            while (cpuPrvMemOp<memorySystemKind, 1, false>(cpu, &ch, addr++, true, &fsr) && ch)
                fprintf(stderr, "%c", ch);

            return;
        } else if (cpu->regs[0] == 3) {
            uint8_t ch;

            if (cpuPrvMemOp<memorySystemKind, 1, false>(cpu, &ch, cpu->regs[1], true, &fsr) && ch)
                fprintf(stderr, "%c", ch);

            return;
        } else if (cpu->regs[0] == 0x132 && gdbStubEnabled(cpu->debugStub)) {
#ifndef __EMSCRIPTEN__
            fprintf(stderr, "debug break requested\n");
#endif
            gdbStubDebugBreakRequested(cpu->debugStub);

            return;
        }
    }

    cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_SWI, cpu->curInstrPC + (wasT ? 2 : 4),
                    ARM_SR_MODE_SVC | ARM_SR_I);
}

template <int memorySystemKind>
static void execFn_peephole_ADC_udivmod(struct ArmCpu *cpu, uint32_t instr) {
    const uint32_t num = cpuPrvGetRegNotPC(cpu, 1);
    const uint32_t den = cpuPrvGetRegNotPC(cpu, 0);

    if (den == 0) {
        // mov r2, #0
        execFn_dproc<memorySystemKind, false, 13, false, false, false, 1>(
            cpu, FIRST_INSTRUCTION_ADS_UDIVMOD);
        return;
    }

    cpuPrvSetRegNotPC(cpu, 0, num / den);
    cpuPrvSetRegNotPC(cpu, 1, num % den);

    cpuPrvSetPC(cpu, cpuPrvGetRegNotPC(cpu, REG_NO_LR));
}

template <int memorySystemKind>
static void execFn_peephole_ADC_sdivmod(struct ArmCpu *cpu, uint32_t instr) {
    const int32_t num = cpuPrvGetRegNotPC(cpu, 1);
    const int32_t den = cpuPrvGetRegNotPC(cpu, 0);

    if (den == 0) {
        // ands r2, r0, #128, #8
        execFn_dproc<memorySystemKind, false, 0, true, false, false, 1>(
            cpu, FIRST_INSTRUCTION_ADS_SDIVMOD);
        return;
    }

    cpuPrvSetRegNotPC(cpu, 0, num / den);
    cpuPrvSetRegNotPC(cpu, 1, num % den);

    cpuPrvSetPC(cpu, cpuPrvGetRegNotPC(cpu, REG_NO_LR));
}

template <int memorySystemKind, bool wasT>
static ExecFn ATTR_EMCC_NOINLINE cpuPrvDecoderArm(uint32_t instr) {
    if ((instr >> 28) == 0x0f) {
        switch ((instr >> 24) & 0x0f) {
            case 5:
            case 7:
                return (instr & 0x0D70F000UL) == 0x0550F000UL
                           ? PREFIX_EXEC_FN(execFn_noop<memorySystemKind, wasT>)
                           : PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

            case 10:
            case 11:
                return (instr & 0x01000000UL)
                           ? PREFIX_EXEC_FN(execFn_b2thumb<memorySystemKind, wasT, true>)
                           : PREFIX_EXEC_FN(execFn_b2thumb<memorySystemKind, wasT, false>);

            case 12:
            case 13:
                return PREFIX_EXEC_FN(execFn_cp_mem2reg<memorySystemKind, wasT, true>);

            case 14:
                return PREFIX_EXEC_FN(execFn_cp_dp<memorySystemKind, wasT, true>);
        }

        if (!wasT) {
            switch (instr) {
                case INSTR_PACE_ENTER:
                    return PREFIX_EXEC_FN(execFn_paceEnter<memorySystemKind>);

                case INSTR_PACE_RESUME:
                    return PREFIX_EXEC_FN(execFn_paceResume);

                case INSTR_PACE_RETURN_FROM_CALLOUT:
                    return PREFIX_EXEC_FN(execFn_paceReturnFromCallout<memorySystemKind>);

                case INSTR_PEEPHOLE_ADS_UDIVMOD:
                    return PREFIX_EXEC_FN(execFn_peephole_ADC_udivmod<memorySystemKind>);

                case INSTR_PEEPHOLE_ADS_SDIVMOD:
                    return PREFIX_EXEC_FN(execFn_peephole_ADC_sdivmod<memorySystemKind>);

                case INSTR_PEEPHOLE_ADS_UDIV10:
                    return PREFIX_EXEC_FN(execFn_peephole_ADC_udiv10);

                case INSTR_PEEPHOLE_ADS_SDIV10:
                    return PREFIX_EXEC_FN(execFn_peephole_ADC_sdiv10);

                case INSTR_PEEPHOLE_ADS_MEMCPY:
                    return PREFIX_EXEC_FN(execFn_peephole_ADC_memcpy<memorySystemKind>);
            }
        }

        return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
    }

    switch ((instr >> 24) & 0x0F) {
        case 0:
        case 1:
            if ((instr & 0x00000090UL) == 0x00000090) {  // multiplies, extra load/stores
                                                         // (table 3.2)

                if ((instr & 0x00000060UL) == 0x00000000) {  // swp[b], mult(acc), mult(acc) long

                    if (instr & 0x01000000UL) {  // SWB/SWPB

                        switch ((instr >> 20) & 0x0F) {
                            case 0:  // SWP
                                return PREFIX_EXEC_FN(execFn_swb<memorySystemKind, wasT, 0>);

                            case 4:  // SWPB
                                return PREFIX_EXEC_FN(execFn_swb<memorySystemKind, wasT, 4>);

                            default:
                                return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
                        }

                    } else {
                        const bool flags = instr & 0x00100000UL;

#define EXEC_MULT(tag)                                                            \
    return flags ? PREFIX_EXEC_FN(execFn_mult<memorySystemKind, wasT, tag, true>) \
                 : PREFIX_EXEC_FN(execFn_mult<memorySystemKind, wasT, tag, false>);

                        switch ((instr >> 20) & 0x0F) {  // multiplies

                            case 0:  // MUL
                            case 1:
                                EXEC_MULT(0);

                            case 2:  // MLA
                            case 3:
                                EXEC_MULT(2);

                            case 8:  // UMULL
                            case 9:
                            case 12:  // SMULL
                            case 13:
                                EXEC_MULT(8);

                            case 10:  // UMLAL
                            case 11:
                            case 14:  // SMLAL
                            case 15:
                                EXEC_MULT(10);

                            default:
                                return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
                        }

#undef EXEC_MULT
                    }
                } else {  // load/store signed/unsigned byte/halfword/two_words
                    uint_fast8_t mode = cpuPrvArmAdrModeDecode_3(instr);
                    const bool pc = ((instr >> 16) & 0x0f) == REG_NO_PC;
                    const bool addAfter = !(instr & 0x01000000UL) || (instr & 0x00200000UL);
                    const bool addBefore = (instr & 0x01000000UL);
                    const bool negate = !(instr & 0x00800000UL);
                    const bool immediate = instr & 0x00400000UL;

                    if (mode & ARM_MODE_2_INV)
                        return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

#define EXEC_LOAD_STORE_1_IMMEDIATE(mode, pc, addBefore, addAfter, immediate)                 \
    (negate ? PREFIX_EXEC_FN(execFn_load_store_1<memorySystemKind, wasT, mode, pc, addBefore, \
                                                 addAfter, immediate, true>)                  \
            : PREFIX_EXEC_FN(execFn_load_store_1<memorySystemKind, wasT, mode, pc, addBefore, \
                                                 addAfter, immediate, false>))

#define EXEC_LOAD_STORE_1_ADD_AFTER(mode, pc, addBefore, addAfter)                         \
    ((addBefore || addAfter)                                                               \
         ? (immediate ? EXEC_LOAD_STORE_1_IMMEDIATE(mode, pc, addBefore, addAfter, true)   \
                      : EXEC_LOAD_STORE_1_IMMEDIATE(mode, pc, addBefore, addAfter, false)) \
         : PREFIX_EXEC_FN(execFn_load_store_1<memorySystemKind, wasT, mode, pc, addBefore, \
                                              addAfter, false, false>))

#define EXEC_LOAD_STORE_1_ADD_BEFORE(mode, pc, addBefore)              \
    (addAfter ? EXEC_LOAD_STORE_1_ADD_AFTER(mode, pc, addBefore, true) \
              : EXEC_LOAD_STORE_1_ADD_AFTER(mode, pc, addBefore, false))

#define EXEC_LOAD_STORE_1_PC(mode, pc)                        \
    (addBefore ? EXEC_LOAD_STORE_1_ADD_BEFORE(mode, pc, true) \
               : EXEC_LOAD_STORE_1_ADD_BEFORE(mode, pc, false))

#define EXEC_LOAD_STORE_1(mode) \
    return (pc ? EXEC_LOAD_STORE_1_PC(mode, true) : EXEC_LOAD_STORE_1_PC(mode, false))

                    if (mode & ARM_MODE_3_LOAD) {
                        switch (mode & ARM_MODE_3_TYPE) {
                            case ARM_MODE_3_H:
                                EXEC_LOAD_STORE_1(ARM_MODE_3_LOAD | ARM_MODE_3_H);

                            case ARM_MODE_3_SH:
                                EXEC_LOAD_STORE_1(ARM_MODE_3_LOAD | ARM_MODE_3_SH);

                            case ARM_MODE_3_SB:
                                EXEC_LOAD_STORE_1(ARM_MODE_3_LOAD | ARM_MODE_3_SB);

                            case ARM_MODE_3_D:
                                EXEC_LOAD_STORE_1(ARM_MODE_3_LOAD | ARM_MODE_3_D);
                        }
                    } else {
                        switch (mode & ARM_MODE_3_TYPE) {
                            case ARM_MODE_3_H:
                                if (((instr >> 12) & 0x0f) == REG_NO_PC)
                                    EXEC_LOAD_STORE_1(ARM_MODE_3_H | ARM_MDOE_3_PCREL);
                                else
                                    EXEC_LOAD_STORE_1(ARM_MODE_3_H);

                            case ARM_MODE_3_SH:
                            case ARM_MODE_3_SB:
                                return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

                            case ARM_MODE_3_D:
                                EXEC_LOAD_STORE_1(ARM_MODE_3_D);
                        }
                    }
#undef EXEC_LOAD_STORE_1_ADD_BEFORE
#undef EXEC_LOAD_STORE_1_ADD_AFTER
#undef EXEC_LOAD_STORE_1_IMMEDIATE
#undef EXEC_LOAD_STORE_1_PC
#undef EXEC_LOAD_STORE_1
                }
            } else if ((instr & 0x01900000UL) == 0x01000000UL) {  // misc instrs (table 3.3)
                switch ((instr >> 4) & 0x0F) {
                    case 0:  // move reg to PSR or move PSR to reg

                        if ((instr & 0x00BF0FFFUL) == 0x000F0000UL) {  // move PSR to reg
                            return (instr & 0x00400000UL)
                                       ? PREFIX_EXEC_FN(
                                             execFn_psr2reg<memorySystemKind, wasT, true>)
                                       : PREFIX_EXEC_FN(
                                             execFn_psr2reg<memorySystemKind, wasT, false>);
                        } else if ((instr & 0x00B0FFF0UL) == 0x0020F000UL) {  // move reg to PSR
                            if ((instr & 0x0f) == 0x0f)
                                return (instr & 0x00400000UL)
                                           ? PREFIX_EXEC_FN(
                                                 execFn_reg2psr<memorySystemKind, wasT, true, true>)
                                           : PREFIX_EXEC_FN(execFn_reg2psr<memorySystemKind, wasT,
                                                                           false, true>);
                            else
                                return (instr & 0x00400000UL)
                                           ? PREFIX_EXEC_FN(execFn_reg2psr<memorySystemKind, wasT,
                                                                           true, false>)
                                           : PREFIX_EXEC_FN(execFn_reg2psr<memorySystemKind, wasT,
                                                                           false, false>);

                        } else
                            return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

                    case 5:  // enhanced DSP adds/subtracts
                        if (instr & 0x00000F00UL)
                            return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

                        switch ((instr >> 21) & 3) {  // what op?
                            case 0:                   // QADD
                                return PREFIX_EXEC_FN(execFn_dspadd<memorySystemKind, wasT, 0>);

                            case 1:  // QSUB
                                return PREFIX_EXEC_FN(execFn_dspadd<memorySystemKind, wasT, 1>);

                            case 2:  // QDADD
                                return PREFIX_EXEC_FN(execFn_dspadd<memorySystemKind, wasT, 2>);

                            case 3:  // QDSUB
                                return PREFIX_EXEC_FN(execFn_dspadd<memorySystemKind, wasT, 3>);

                            default:
                                __builtin_unreachable();
                        }

                    case 7:  // soft breakpoint
                        return PREFIX_EXEC_FN(execFn_softbreak<memorySystemKind, wasT>);

                    case 8:
                    case 9:
                    case 10:
                    case 11:
                    case 12:
                    case 13:
                    case 14:
                    case 15:
                        switch ((instr >> 21) & 3) {  // what op?
                            case 0:                   // SMLAxy
                                return PREFIX_EXEC_FN(execFn_dspmul<memorySystemKind, wasT, 0>);

                            case 1:  // SMLAWy/SMULWy
                                if ((instr & 0x00000020UL) && (instr & 0x0000F000UL))
                                    return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

                                return PREFIX_EXEC_FN(execFn_dspmul<memorySystemKind, wasT, 1>);

                            case 2:  // SMLALxy
                                return PREFIX_EXEC_FN(execFn_dspmul<memorySystemKind, wasT, 2>);

                            case 3:  // SMULxy
                                if (instr & 0x0000F000UL)
                                    return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
                                return PREFIX_EXEC_FN(execFn_dspmul<memorySystemKind, wasT, 3>);

                            default:
                                __builtin_unreachable();
                        }

                    case 1:  // BLX/BX/BXJ or CLZ
                    case 3:
                        if (instr & 0x00400000UL) {  // CLZ
                            return PREFIX_EXEC_FN(execFn_clz<memorySystemKind, wasT>);
                        } else {
                            if ((instr & 0x0FFFFF00UL) != 0x012FFF00UL)
                                return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

                            return (instr & 0x00000030UL) == 0x00000030UL
                                       ? PREFIX_EXEC_FN(execFn_bl_reg<memorySystemKind, wasT, true>)
                                       : PREFIX_EXEC_FN(
                                             execFn_bl_reg<memorySystemKind, wasT, false>);
                        }

                    default:
                        return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
                }

                // fall through to data processing;
            }

            [[fallthrough]];

        case 2:
        case 3:  // data process immediate val, move imm to SR
        {
            const bool setFlags = !!(instr & 0x00100000UL);
            const bool srcPc = ((instr >> 16) & 0x0F) == 0x0f;
            const bool destPc = ((instr >> 12) & 0x0F) == 0x0f;

#define EXEC_DPROC(op)                                                                          \
    if (setFlags) {                                                                             \
        if (srcPc)                                                                              \
            return destPc ? PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, true, true, true>)     \
                          : PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, true, true, false>);   \
        else                                                                                    \
            return destPc ? PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, true, false, true>)    \
                          : PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, true, false, false>);  \
    } else {                                                                                    \
        if (srcPc)                                                                              \
            return destPc ? PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, false, true, true>)    \
                          : PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, false, true, false>);  \
        else                                                                                    \
            return destPc ? PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, false, false, true>)   \
                          : PREFIX_EXEC_FN(                                                     \
                                execFn_dproc<memorySystemKind, wasT, op, false, false, false>); \
    }

            switch ((instr >> 21) & 0x0F) {
                case 0:  // AND
                    EXEC_DPROC(0);

                case 1:  // EOR
                    EXEC_DPROC(1);

                case 2:  // SUB
                    EXEC_DPROC(2);

                case 3:  // RSB
                    EXEC_DPROC(3);

                case 4:  // ADD
                    EXEC_DPROC(4);

                case 5:  // ADC
                    EXEC_DPROC(5);

                case 6:  // SBC
                    EXEC_DPROC(6);

                case 7:  // RSC
                    EXEC_DPROC(7);

                case 8:  // TST
                    if (!setFlags) return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
                    EXEC_DPROC(8);

                case 9:  // TEQ
                    EXEC_DPROC(9);

                case 10:  // CMP
                    if (!setFlags) return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
                    EXEC_DPROC(10);

                case 11:  // CMN
                    EXEC_DPROC(11);

                case 12:  // ORR
                    EXEC_DPROC(12);

                case 13:  // MOV
                    EXEC_DPROC(13);

                case 14:  // BIC
                    EXEC_DPROC(14);

                case 15:  // MVN
                    EXEC_DPROC(15);

                default:
                    __builtin_unreachable();
            }
#undef EXEC_DPROC
        } break;

        case 4:
        case 5:  // load/store imm offset

            goto load_store_mode_2;
            break;

        case 6:
        case 7:                        // load/store reg offset
            if (instr & 0x00000010UL)  // media and undefined instrs
                return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

        load_store_mode_2: {
            const uint_fast8_t mode = cpuPrvArmAdrModeDecode_2(instr);
            const uint8_t regSrc = (instr >> 16) & 0x0f;
            const uint8_t regDst = (instr >> 12) & 0x0f;
            const bool srcPc = regSrc == 15;
            const bool destPc = regDst == 15;
            const bool addAfter = !(instr & 0x01000000UL) || (instr & 0x00200000UL);
            const bool addBefore = (instr & 0x01000000UL);
            const bool negate = !(instr & 0x00800000UL);
            const bool immediate = !(instr & 0x02000000UL);
            const bool syscall = (regSrc == 9 && regDst == 12) || (regSrc == 12 && destPc);

#define EXEC_LOAD_STORE_2_IMMEDIATE(mode, srcPc, destPc, addBefore, addAfter, immediate)         \
    (negate                                                                                      \
         ? PREFIX_EXEC_FN(execFn_memop_load_store_2<memorySystemKind, wasT, mode, srcPc, destPc, \
                                                    addBefore, addAfter, immediate, true>)       \
         : PREFIX_EXEC_FN(execFn_memop_load_store_2<memorySystemKind, wasT, mode, srcPc, destPc, \
                                                    addBefore, addAfter, immediate, false>))

#define EXEC_LOAD_STORE_2_ADD_AFTER(mode, srcPc, destPc, addBefore, addAfter)                     \
    ((addBefore || addAfter)                                                                      \
         ? (immediate                                                                             \
                ? EXEC_LOAD_STORE_2_IMMEDIATE(mode, srcPc, destPc, addBefore, addAfter, true)     \
                : EXEC_LOAD_STORE_2_IMMEDIATE(mode, srcPc, destPc, addBefore, addAfter, false))   \
         : (PREFIX_EXEC_FN(execFn_memop_load_store_2<memorySystemKind, wasT, mode, srcPc, destPc, \
                                                     addBefore, addAfter, false, false>)))

#define EXEC_LOAD_STORE_2_ADD_BEFORE(mode, srcPc, destPc, addBefore)              \
    (addAfter ? EXEC_LOAD_STORE_2_ADD_AFTER(mode, srcPc, destPc, addBefore, true) \
              : EXEC_LOAD_STORE_2_ADD_AFTER(mode, srcPc, destPc, addBefore, false))

#define EXEC_LOAD_STORE_2_DEST_PC(mode, srcPc, destPc)                   \
    (addBefore ? EXEC_LOAD_STORE_2_ADD_BEFORE(mode, srcPc, destPc, true) \
               : EXEC_LOAD_STORE_2_ADD_BEFORE(mode, srcPc, destPc, false))

#define EXEC_LOAD_STORE_2_SRC_PC(mode, srcPc)              \
    (destPc ? EXEC_LOAD_STORE_2_DEST_PC(mode, srcPc, true) \
            : EXEC_LOAD_STORE_2_DEST_PC(mode, srcPc, false))

#define EXEC_LOAD_STORE_2(mode) \
    return (srcPc ? EXEC_LOAD_STORE_2_SRC_PC(mode, true) : EXEC_LOAD_STORE_2_SRC_PC(mode, false))

            if (mode & ARM_MODE_2_INV)
                return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);

            if (mode & ARM_MODE_2_LOAD) {
                if (mode & ARM_MODE_2_WORD) {
                    if (mode & ARM_MODE_2_T) {
                        if (syscall)
                            EXEC_LOAD_STORE_2(ARM_MODE_2_LOAD | ARM_MODE_2_WORD | ARM_MODE_2_T |
                                              ARM_MODE_2_SYSCALL);
                        else
                            EXEC_LOAD_STORE_2(ARM_MODE_2_LOAD | ARM_MODE_2_WORD | ARM_MODE_2_T);
                    } else {
                        if (syscall)
                            EXEC_LOAD_STORE_2(ARM_MODE_2_LOAD | ARM_MODE_2_WORD |
                                              ARM_MODE_2_SYSCALL);
                        else
                            EXEC_LOAD_STORE_2(ARM_MODE_2_LOAD | ARM_MODE_2_WORD);
                    }
                } else {
                    if (mode & ARM_MODE_2_T) {
                        EXEC_LOAD_STORE_2(ARM_MODE_2_LOAD | ARM_MODE_2_T);
                    } else {
                        EXEC_LOAD_STORE_2(ARM_MODE_2_LOAD);
                    }
                }
            } else {
                if (mode & ARM_MODE_2_WORD) {
                    if (mode & ARM_MODE_2_T) {
                        EXEC_LOAD_STORE_2(ARM_MODE_2_WORD | ARM_MODE_2_T);
                    } else {
                        EXEC_LOAD_STORE_2(ARM_MODE_2_WORD);
                    }
                } else {
                    if (mode & ARM_MODE_2_T) {
                        EXEC_LOAD_STORE_2(ARM_MODE_2_T);
                    } else {
                        EXEC_LOAD_STORE_2(0);
                    }
                }
            }
#undef EXEC_LOAD_STORE_2_IMMEDIATE
#undef EXEC_LOAD_STORE_2_SHIFT_MODE
#undef EXEC_LOAD_STORE_2_ADD_AFTER
#undef EXEC_LOAD_STORE_2_ADD_BEFORE
#undef EXEC_LOAD_STORE_2_DEST_PC
#undef EXEC_LOAD_STORE_2_SRC_PC
#undef EXEC_LOAD_STORE_2
        }

#define EXEC_LOAD_STORE_MULTI(wasT, mode, isLoad)                                         \
    ((instr & 0x00400000UL)                                                               \
         ? PREFIX_EXEC_FN(                                                                \
               execFn_memop_load_store_multi<memorySystemKind, wasT, mode, isLoad, true>) \
         : PREFIX_EXEC_FN(                                                                \
               execFn_memop_load_store_multi<memorySystemKind, wasT, mode, isLoad, false>))

        case 8:
        case 9:  // load/store multiple
        {
            const uint_fast8_t mode = cpuPrvArmAdrModeDecode_4(instr);
            const bool isLoad = !!(instr & 0x00100000UL);

            if (mode & ARM_MODE_4_WBK) {
                if (mode & ARM_MODE_4_INC) {
                    if (mode & ARM_MODE_4_BFR)
                        return isLoad ? EXEC_LOAD_STORE_MULTI(
                                            wasT, ARM_MODE_4_WBK | ARM_MODE_4_INC | ARM_MODE_4_BFR,
                                            true)
                                      : EXEC_LOAD_STORE_MULTI(
                                            wasT, ARM_MODE_4_WBK | ARM_MODE_4_INC | ARM_MODE_4_BFR,
                                            false);
                    else
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_WBK | ARM_MODE_4_INC,
                                                              true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_WBK | ARM_MODE_4_INC,
                                                              false);
                } else {
                    if (mode & ARM_MODE_4_BFR)
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_WBK | ARM_MODE_4_BFR,
                                                              true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_WBK | ARM_MODE_4_BFR,
                                                              false);
                    else
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_WBK, true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_WBK, false);
                }
            } else {
                if (mode & ARM_MODE_4_INC) {
                    if (mode & ARM_MODE_4_BFR)
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_INC | ARM_MODE_4_BFR,
                                                              true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_INC | ARM_MODE_4_BFR,
                                                              false);
                    else
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_INC, true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_INC, false);
                } else {
                    if (mode & ARM_MODE_4_BFR)
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_BFR, true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, ARM_MODE_4_BFR, false);
                    else
                        return isLoad ? EXEC_LOAD_STORE_MULTI(wasT, 0, true)
                                      : EXEC_LOAD_STORE_MULTI(wasT, 0, false);
                }
            }
        }
#undef EXEC_LOAD_STORE_MULTI

        case 10:
        case 11:  // B/BL/BLX(if cond=0b1111)
            return (instr & 0x01000000UL)
                       ? PREFIX_EXEC_FN(execFn_bl<memorySystemKind, wasT, true>)
                       : PREFIX_EXEC_FN(execFn_bl<memorySystemKind, wasT, false>);

        case 12:
        case 13:  // coprocessor load/store and double register transfers
                  // coproc_mem_2reg:
            return PREFIX_EXEC_FN(execFn_cp_mem2reg<memorySystemKind, wasT, false>);

        case 14:  // coprocessor data processing and register transfers
            // coproc_dp:
            return PREFIX_EXEC_FN(execFn_cp_dp<memorySystemKind, wasT, false>);

        case 15:  // SWI
            return PREFIX_EXEC_FN(execFn_swi<memorySystemKind, wasT>);
    }

    return PREFIX_EXEC_FN(execFn_invalid<memorySystemKind, wasT>);
}

template <int memorySystemKind>
static void execFn_thumb_3_ldr(struct ArmCpu *cpu, uint32_t instr) {
    const uint32_t pc = cpuPrvGetReg<true>(cpu, REG_NO_PC) & ~0x03UL;
    const uint32_t addr = pc + ((instr & 0xff) << 2);
    uint32_t memVal32;
    uint_fast8_t fsr;

    bool ok = cpuPrvMemOp<memorySystemKind, 4, false>(cpu, &memVal32, addr, cpu->privileged, &fsr);
    if (!ok)
        cpuPrvHandleMemErr(cpu, addr, false, false, fsr);
    else
        cpuPrvSetRegNotPC(cpu, (instr >> 8) & 0x07, memVal32);
}

template <int memorySystemKind, bool pcD, bool pcS>
static void execFn_thumb_4_add(struct ArmCpu *cpu, uint32_t instr) {
    uint_fast8_t vD = (instr & 7) | ((instr >> 4) & 0x08);
    uint_fast8_t v8 = (instr >> 3) & 0xF;

    uint32_t v32 = cpuPrvGetReg<true, pcD>(cpu, vD) + cpuPrvGetReg<true, pcS>(cpu, v8);
    if constexpr (pcD) v32 |= 1;

    cpuPrvSetReg<pcD>(cpu, vD, v32);
}

template <int memorySystemKind, bool pcD, bool pcS>
static void execFn_thumb_3_mov(struct ArmCpu *cpu, uint32_t instr) {
    uint_fast8_t vD = (instr & 7) | ((instr >> 4) & 0x08);
    uint_fast8_t v8 = (instr >> 3) & 0xF;

    uint32_t v32 = cpuPrvGetReg<true, pcS>(cpu, v8);
    if constexpr (pcD) v32 |= 1;

    cpuPrvSetReg<pcD>(cpu, vD, v32);
}

template <int memorySystemKind, bool blx, bool pcS>
static void execFn_thumb_bl_x(struct ArmCpu *cpu, uint32_t instr) {
    if constexpr (blx) cpu->regs[REG_NO_LR] = cpu->regs[REG_NO_PC] + 1;

    if constexpr (pcS)
        cpuPrvSetPC(cpu, (cpu->regs[REG_NO_PC] + 2) & ~3UL);
    else
        cpuPrvSetPC(cpu, cpu->regs[(instr >> 3) & 0xF]);
}

template <int memorySystemKind, bool sp>
static void execFn_thumb_load_addr(struct ArmCpu *cpu, uint32_t instr) {
    cpuPrvSetReg<false>(
        cpu, (instr >> 8) & 0x07,
        (sp ? cpuPrvGetRegNotPC(cpu, REG_NO_SP) : (cpuPrvGetReg<true>(cpu, REG_NO_PC) & ~0x03UL)) +
            ((instr & 0xff) << 2));
}

template <int memorySystemKind>
static void execFn_thumb_bl_x_prefix(struct ArmCpu *cpu, uint32_t instr) {
    uint32_t offsetHi = instr & 0x7FF;

    if (instr & 0x0400) offsetHi |= 0x000FF800UL;
    cpu->regs[REG_NO_LR] = cpu->regs[REG_NO_PC] + (offsetHi << 12);
}

template <int memorySystemKind>
static void execFn_thumb_bl_suffix(struct ArmCpu *cpu, uint32_t instr) {
    const uint32_t lr = cpu->regs[REG_NO_PC] | 1ul;
    const uint32_t offsetLo = instr & 0x7FF;

    cpu->regs[REG_NO_PC] = cpu->regs[REG_NO_LR] + 2 + (offsetLo << 1);
    cpu->regs[REG_NO_LR] = lr;
}

template <int memorySystemKind>
static void execFn_thumb_blx_suffix(struct ArmCpu *cpu, uint32_t instr) {
    const uint32_t lr = cpu->regs[REG_NO_PC] | 1ul;
    const uint32_t offsetLo = instr & 0x7FF;

    if (cpu->T) cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);

    cpu->regs[REG_NO_PC] = (cpu->regs[REG_NO_LR] + 2 + (offsetLo << 1)) & ~3ul;
    cpu->regs[REG_NO_LR] = lr;
    cpu->T = 0;
}

template <int memorySystemKind>
static ExecFn ATTR_EMCC_NOINLINE cpuPrvDecoderThumb(uint32_t instr) {
    switch (instr >> 12) {
        case 4:  // LDR(3) ADD(4) CMP(3) MOV(3) BX MVN CMP(2) CMN TST ADC SBC NEG MUL LSL(2)
                 // LSR(2) ASR(2) ROR AND EOR ORR BIC

            if (instr & 0x0800) {  // LDR(3)
                return PREFIX_EXEC_FN(execFn_thumb_3_ldr<memorySystemKind>);
            } else if (instr & 0x0400) {
                const bool pcD = ((instr & 7) | ((instr >> 4) & 0x08)) == 15;
                const bool pcS = ((instr >> 3) & 0xF) == 15;
                const bool blx = instr & 0x80;

                switch ((instr >> 8) & 0x03) {
                    case 0:
                        return (
                            pcS ? (pcD ? PREFIX_EXEC_FN(
                                             execFn_thumb_4_add<memorySystemKind, true, true>)
                                       : PREFIX_EXEC_FN(
                                             execFn_thumb_4_add<memorySystemKind, false, true>))
                                : (pcD ? PREFIX_EXEC_FN(
                                             execFn_thumb_4_add<memorySystemKind, true, false>)
                                       : PREFIX_EXEC_FN(
                                             execFn_thumb_4_add<memorySystemKind, false, false>)));

                    case 2:
                        return (
                            pcS ? (pcD ? PREFIX_EXEC_FN(
                                             execFn_thumb_3_mov<memorySystemKind, true, true>)
                                       : PREFIX_EXEC_FN(
                                             execFn_thumb_3_mov<memorySystemKind, false, true>))
                                : (pcD ? PREFIX_EXEC_FN(
                                             execFn_thumb_3_mov<memorySystemKind, true, false>)
                                       : PREFIX_EXEC_FN(
                                             execFn_thumb_3_mov<memorySystemKind, false, false>)));

                    case 3:
                        return blx ? (pcS ? PREFIX_EXEC_FN(
                                                execFn_thumb_bl_x<memorySystemKind, true, true>)
                                          : PREFIX_EXEC_FN(
                                                execFn_thumb_bl_x<memorySystemKind, true, false>))
                                   : (pcS ? PREFIX_EXEC_FN(
                                                execFn_thumb_bl_x<memorySystemKind, false, true>)
                                          : PREFIX_EXEC_FN(
                                                execFn_thumb_bl_x<memorySystemKind, false, false>));
                }
            }

            break;

        case 10:
            return (instr & 0x0800)
                       ? PREFIX_EXEC_FN(execFn_thumb_load_addr<memorySystemKind, true>)
                       : PREFIX_EXEC_FN(execFn_thumb_load_addr<memorySystemKind, false>);

        case 14:
        case 15:
            switch ((instr >> 11) & 3) {
                case 1:
                    return PREFIX_EXEC_FN(execFn_thumb_blx_suffix<memorySystemKind>);

                case 2:
                    return PREFIX_EXEC_FN(execFn_thumb_bl_x_prefix<memorySystemKind>);

                case 3:
                    return PREFIX_EXEC_FN(execFn_thumb_bl_suffix<memorySystemKind>);
            }
    }

    ERR("thumb opcode should be transcoded:" __FILE__ ":" str(__LINE__));
    __builtin_unreachable();
}

static uint32_t cpuPrvCompressExecFn(ExecFn execFn) {
#ifdef __EMSCRIPTEN__
    return (uint32_t)execFn;
#else
    return (int32_t)((uint8_t *)execFn - (uint8_t *)execFn_noop<ARM_MEMORY_SYSTEM_MMU, true>);
#endif
}

static ExecFn cpuPrvDecompressExecFn(uint32_t compressed) {
#ifdef __EMSCRIPTEN__
    return (ExecFn)compressed;
#else
    return (ExecFn)((uint8_t *)execFn_noop<ARM_MEMORY_SYSTEM_MMU, true> + (int32_t)compressed);
#endif
}

template <int memorySystemKind>
uint32_t cpuDecodeArm(uint32_t instr) {
    return cpuPrvCompressExecFn(cpuPrvDecoderArm<memorySystemKind, false>(instr));
}

template uint32_t cpuDecodeArm<ARM_MEMORY_SYSTEM_MMU>(uint32_t instr);
template uint32_t cpuDecodeArm<ARM_MEMORY_SYSTEM_MPU>(uint32_t instr);

template <int memorySystemKind>
uint32_t cpuDecodeThumb(uint16_t instr, uint32_t &translatedInstr) {
    translatedInstr = table_thumb2arm[instr];

    if (translatedInstr) {
        return cpuPrvCompressExecFn(cpuPrvDecoderArm<memorySystemKind, true>(translatedInstr));
    } else {
        translatedInstr = instr;
        return cpuPrvCompressExecFn(cpuPrvDecoderThumb<memorySystemKind>(instr));
    }
}

template uint32_t cpuDecodeThumb<ARM_MEMORY_SYSTEM_MMU>(uint16_t instr, uint32_t &translatedInstr);
template uint32_t cpuDecodeThumb<ARM_MEMORY_SYSTEM_MPU>(uint16_t instr, uint32_t &translatedInstr);

#ifdef __EMSCRIPTEN__

// The content of this function will be replaced with a jump table later.
template <int memorySystemKind, int tier>
static void __attribute__((noinline)) cpuPrvDispatchExecFnArm(ExecFn execFn, struct ArmCpu *cpu,
                                                              uint32_t instr) {
    ((ExecFn)((uint32_t)execFn & 0xffff))(cpu, instr);
}

// The content of this function will be replaced with a jump table later.
template <int memorySystemKind, int tier>
static void __attribute__((noinline)) cpuPrvDispatchExecFnThumb(ExecFn execFn, struct ArmCpu *cpu,
                                                                uint32_t instr) {
    ((ExecFn)((uint32_t)execFn & 0xffff))(cpu, instr);
}

#endif

static uint32_t translateThumb(uint16_t instrT) {
    bool vB;
    uint32_t instr = 0xE0000000UL /*most likely thing*/;
    uint16_t v16;
    uint_fast8_t v8;

    switch (instrT >> 12) {
        case 0:  // LSL(1) LSR(1) ASR(1) ADD(1) SUB(1) ADD(3) SUB(3)
        case 1:
            if ((instrT & 0x1800) != 0x1800) {  // LSL(1) LSR(1) ASR(1)

                instr |= 0x01B00000UL | ((instrT & 0x7) << 12) | ((instrT >> 3) & 7) |
                         ((instrT >> 6) & 0x60) | ((instrT << 1) & 0xF80);
            } else {
                vB = !!(instrT & 0x0200);  // SUB or ADD ?
                instr |= ((vB ? 5UL : 9UL) << 20) | (((uint32_t)(instrT & 0x38)) << 13) |
                         ((instrT & 0x07) << 12) | ((instrT >> 6) & 0x07);

                if (instrT & 0x0400) {  // ADD(1) SUB(1)

                    instr |= 0x02000000UL;
                } else {  // ADD(3) SUB(3)

                    // nothing to do here
                }
            }
            break;

        case 2:  // MOV(1) CMP(1) ADD(2) SUB(2)
        case 3:
            instr |= instrT & 0x00FF;
            switch ((instrT >> 11) & 3) {
                case 0:  // MOV(1)
                    instr |= 0x03B00000UL | ((instrT & 0x0700) << 4);
                    break;

                case 1:  // CMP(1)
                    instr |= 0x03500000UL | (((uint32_t)(instrT & 0x0700)) << 8);
                    break;

                case 2:  // ADD(2)
                    instr |= 0x02900000UL | ((instrT & 0x0700) << 4) |
                             (((uint32_t)(instrT & 0x0700)) << 8);
                    break;

                case 3:  // SUB(2)
                    instr |= 0x02500000UL | ((instrT & 0x0700) << 4) |
                             (((uint32_t)(instrT & 0x0700)) << 8);
                    break;
            }
            break;

        case 4:  // LDR(3) ADD(4) CMP(3) MOV(3) BX MVN CMP(2) CMN TST ADC SBC NEG MUL LSL(2)
                 // LSR(2) ASR(2) ROR AND EOR ORR BIC

            if (instrT & 0x0800) {  // LDR(3)
                return 0;
            } else if (instrT & 0x0400) {  // ADD(4) CMP(3) MOV(3) BX

                uint8_t vD;

                vD = (instrT & 7) | ((instrT >> 4) & 0x08);
                v8 = (instrT >> 3) & 0xF;

                switch ((instrT >> 8) & 3) {
                    case 0:  // ADD(4)
                        return 0;

                    case 1:  // CMP(3)

                        instr |= 0x01500000UL | (((uint32_t)vD) << 16) | v8;
                        break;

                    case 2:  // MOV(3)
                        return 0;

                    case 3:  // BX
                        return 0;

                    default:
                        goto undefined;
                }
            } else {  // AND EOR LSL(2) LSR(2) ASR(2) ADC SBC ROR TST NEG CMP(2) CMN ORR MUL BIC
                      // MVN (in val_tabl order)
                static const uint32_t val_tabl[16] = {
                    0x00100000UL, 0x00300000UL, 0x01B00010UL, 0x01B00030UL,
                    0x01B00050UL, 0x00B00000UL, 0x00D00000UL, 0x01B00070UL,
                    0x01100000UL, 0x02700000UL, 0x01500000UL, 0x01700000UL,
                    0x01900000UL, 0x00100090UL, 0x01D00000UL, 0x01F00000UL};

                // 00 = none
                // 10 = bit0 val
                // 11 = bit3 val
                // MVN BIC MUL ORR CMN CMP(2) NEG TST ROR SBC ADC ASR(2) LSR(2) LSL(2) EOR AND

                const uint32_t use16 = 0x2AAE280AUL;  // 0010 1010 1010 1110 0010 1000 0000 1010
                const uint32_t use12 = 0xA208AAAAUL;  // 1010 0010 0000 1000 1010 1010 1010 1010
                const uint32_t use8 = 0x0800C3F0UL;   // 0000 1000 0000 0000 1100 0011 1111 0000
                const uint32_t use0 = 0xFFF3BEAFUL;   // 1111 1111 1111 0011 1011 1110 1010 1111
                uint8_t vals[4] = {0};

                vals[2] = (instrT & 7);
                vals[3] = (instrT >> 3) & 7;
                v8 = (instrT >> 6) & 15;
                instr |= val_tabl[v8];
                v8 <<= 1;
                instr |= ((uint32_t)(vals[(use16 >> v8) & 3UL])) << 16;
                instr |= ((uint32_t)(vals[(use12 >> v8) & 3UL])) << 12;
                instr |= ((uint32_t)(vals[(use8 >> v8) & 3UL])) << 8;
                instr |= ((uint32_t)(vals[(use0 >> v8) & 3UL])) << 0;
            }
            break;

        case 5:  // STR(2)  STRH(2) STRB(2) LDRSB LDR(2) LDRH(2) LDRB(2) LDRSH		(in
                 // val_tbl orver)
        {
            static const uint32_t val_tabl[8] = {0x07800000UL, 0x018000B0UL, 0x07C00000UL,
                                                 0x019000D0UL, 0x07900000UL, 0x019000B0UL,
                                                 0x07D00000UL, 0x019000F0UL};
            instr |= ((instrT >> 6) & 7) | ((instrT & 7) << 12) |
                     (((uint32_t)(instrT & 0x38)) << 13) | val_tabl[(instrT >> 9) & 7];
        } break;

        case 6:  // LDR(1) STR(1)	(bit11 set = ldr)

            instr |= ((instrT & 7) << 12) | (((uint32_t)(instrT & 0x38)) << 13) |
                     ((instrT >> 4) & 0x7C) | 0x05800000UL;
            if (instrT & 0x0800) instr |= 0x00100000UL;
            break;

        case 7:  // LDRB(1) STRB(1)	(bit11 set = ldrb)

            instr |= ((instrT & 7) << 12) | (((uint32_t)(instrT & 0x38)) << 13) |
                     ((instrT >> 6) & 0x1F) | 0x05C00000UL;
            if (instrT & 0x0800) instr |= 0x00100000UL;
            break;

        case 8:  // LDRH(1) STRH(1)	(bit11 set = ldrh)

            instr |= ((instrT & 7) << 12) | (((uint32_t)(instrT & 0x38)) << 13) |
                     ((instrT >> 5) & 0x0E) | ((instrT >> 1) & 0x300) | 0x01C000B0UL;
            if (instrT & 0x0800) instr |= 0x00100000UL;
            break;

        case 9:  // LDR(4) STR(3)	(bit11 set = ldr)

            instr |= ((instrT & 0x700) << 4) | ((instrT & 0xFF) << 2) | 0x058D0000UL;
            if (instrT & 0x0800) instr |= 0x00100000UL;
            break;

        case 10:  // ADD(5) ADD(6)	(bit11 set = add(6))
            return 0;

        case 11:  // ADD(7) SUB(4) PUSH POP BKPT

            if ((instrT & 0x0600) == 0x0400) {  // PUSH POP

                instr |= (instrT & 0xFF) | 0x000D0000UL;

                if (instrT & 0x0800) {  // POP

                    if (instrT & 0x0100) instr |= 0x00008000UL;
                    instr |= 0x08B00000UL;
                } else {  // PUSH

                    if (instrT & 0x0100) instr |= 0x00004000UL;
                    instr |= 0x09200000UL;
                }
            } else if (instrT & 0x0100) {
                goto undefined;
            } else
                switch ((instrT >> 9) & 7) {
                    case 0:  // ADD(7) SUB(4)

                        instr |= 0x020DDF00UL | (instrT & 0x7F) |
                                 ((instrT & 0x0080) ? 0x00400000UL : 0x00800000UL);
                        break;

                    case 7:  // BKPT

                        instr |= 0x01200070UL | (instrT & 0x0F) | ((instrT & 0xF0) << 4);
                        break;

                    default:

                        goto undefined;
                }
            break;

        case 12:  // LDMIA STMIA		(bit11 set = ldmia)
            instr |= 0x08800000UL | (((uint32_t)(instrT & 0x700)) << 8) | (instrT & 0xFF);
            if (instrT & 0x0800) instr |= 0x00100000UL;
            if (!((1UL << ((instrT >> 8) & 0x07)) & instrT))
                instr |= 0x00200000UL;  // set W bit if needed
            break;

        case 13:  // B(1), SWI, undefined instr space
            v8 = ((instrT >> 8) & 0x0F);
            if (v8 == 14) {  // undefined instr
                goto undefined;
            } else if (v8 == 15) {  // SWI
                instr |= 0x0F000000UL | (instrT & 0xFF);
            } else {  // B(1)
                instr = (((uint32_t)v8) << 28) | 0x0A000000UL | (instrT & 0xFF);
                if (instrT & 0x80) instr |= 0x00FFFF00UL;
            }
            break;

        case 14:  // B(2) BL BLX(1) undefined instr space
        case 15:
            v16 = (instrT & 0x7FF);
            switch ((instrT >> 11) & 3) {
                case 0:  // B(2)

                    instr |= 0x0A000000UL | v16;
                    if (instrT & 0x0400) instr |= 0x00FFF800UL;
                    break;

                case 1:  // BLX(1)_suffix
                case 2:  // BLX(1)_prefix BL_prefix
                case 3:  // BL_suffix
                    return 0;
            }

            if (instrT & 0x0800)
                goto undefined;  // avoid BLX_suffix and undefined instr space in there
            instr |= 0x0A000000UL | (instrT & 0x7FF);
            if (instrT & 0x0400) instr |= 0x00FFF800UL;
            break;
    }

    return instr;

undefined:

    return 0xE7F000F0UL | (instrT & 0x0F) |
           ((instrT & 0xFFF0) << 4);  // guranteed undefined instr, inside it we store the
                                      // original thumb instr :)=-)
}

static bool cpuPrvConditionTableEntry(uint8_t key) {
    const bool N = key & 0x80, Z = key & 0x40, C = key & 0x20, V = key & 0x10;

    switch (key & 0x0f) {
        case 0:  // EQ
            return Z;

        case 1:  // NE
            return !Z;

        case 2:  // CS
            return C;

        case 3:  // CC
            return !C;

        case 4:  // MI
            return N;

        case 5:  // PL
            return !N;

        case 6:  // VS
            return V;

        case 7:  // VC
            return !V;

        case 8:  // HI
            return C && !Z;

        case 9:  // LS
            return !C || Z;

        case 10:  // GE
            return N == V;

        case 11:  // LT
            return N != V;

        case 12:  // GT
            return !Z && N == V;

        case 13:  // LE
            return Z || N != V;

        default:
            return true;
    }
}

static ImmShift cpuPrvImmShiftRegTableEntry(uint32_t key) {
    const uint8_t a = key;
    const uint8_t v = (key >> 8) & 0x03;

    ImmShift shift;
    shift.type = shiftTypeNoop;

    if (a == 0) return shift;

    switch (v) {  // perform shifts

        case 0:  // LSL
            if (a < 32) {
                shift.type = shiftTypeLSL;
                shift.coBit = 1 << (32 - a);
                shift.shift = a;
            } else {
                shift.type = shiftTypeZero;
                shift.coBit = a == 32 ? 1 : 0;
                shift.shift = 0;
            }
            break;

        case 1:  // LSR
            if (a < 32) {
                shift.type = shiftTypeLSR;
                shift.coBit = 1 << (a - 1);
                shift.shift = a;
            } else {
                shift.type = shiftTypeZero;
                shift.coBit = a == 32 ? 0x80000000 : 0;
                shift.shift = 0;
            }
            break;

        case 2:  // ASR
            shift.type = shiftTypeASR;

            if (a < 32) {
                shift.coBit = 1 << (a - 1);
                shift.shift = a;
            } else {
                shift.coBit = 0x80000000;
                shift.shift = 31;
            }
            break;

        case 3:  // ROR
            shift.type = shiftTypeROR;
            shift.coBit = 1 << ((a - 1) & 0x1f);
            shift.shift = a & 0x1f;

            break;
    }

    return shift;
}

static ImmShift cpuPrvImmShiftImmTableEntry(uint32_t key) {
    const uint8_t a = key & 0x1f;
    const uint8_t v = (key >> 5) & 0x03;

    ImmShift shift;
    shift.type = shiftTypeNoop;

    switch (v) {  // perform shifts

        case 0:  // LSL
            if (a != 0) {
                shift.type = shiftTypeLSL;
                shift.coBit = 1 << (32 - a);
                shift.shift = a;
            }
            break;

        case 1:  // LSR
            if (a == 0) {
                shift.type = shiftTypeZero;
                shift.coBit = 0x80000000;
                shift.shift = 32;
            } else {
                shift.type = shiftTypeLSR;
                shift.coBit = 1 << (a - 1);
                shift.shift = a;
            }
            break;

        case 2:  // ASR
            shift.type = shiftTypeASR;

            if (a == 0) {
                shift.coBit = 1 << 31;
                shift.shift = 31;
            } else {
                shift.coBit = 1 << (a - 1);
                shift.shift = a;
            }
            break;

        case 3:  // ROR
            if (a == 0) {
                shift.type = shiftTypeRRX;
            } else {
                shift.type = shiftTypeROR;
                shift.coBit = 1 << (a - 1);
                shift.shift = a == 32 ? 0 : a;
            }
            break;
    }

    return shift;
}

void cpuReset(struct ArmCpu *cpu, uint32_t pc) {
    cpu->I = true;  // start w/o interrupts in supervisor mode
    cpu->F = true;
    cpu->M = ARM_SR_MODE_SVC;
    cpu->privileged = true;

    cpuPrvSetPC(cpu, pc);
    icacheInval(cpu->ic);
    systemStateSetUiInitialized(cpu->systemState, false);

    switch (cpu->memorySystemKind) {
        case ARM_MEMORY_SYSTEM_MMU:
            mmuReset(cpu->memorySystem.mmu);
            break;

        case ARM_MEMORY_SYSTEM_MPU:
            mpuReset(cpu->memorySystem.mpu);
            break;
    }

    cpuUpdateSlowPath(cpu);
}

static void initStatic() {
    static bool initialized = false;
    if (initialized) return;

    table_thumb2arm = (uint32_t *)malloc(0x10000 * sizeof(uint32_t));

    for (uint32_t instr = 0; instr < 0x10000; instr++)
        table_thumb2arm[instr] = translateThumb(instr);

    for (int i = 0; i < 256; i++) table_conditions[i] = !cpuPrvConditionTableEntry(i);
    for (int i = 0; i < 1024; i++) table_immShiftReg[i] = cpuPrvImmShiftRegTableEntry(i);
    for (int i = 0; i < 128; i++) table_immShiftImm[i] = cpuPrvImmShiftImmTableEntry(i);
}

struct ArmCpu *cpuInit(uint32_t pc, struct ArmMem *mem, uint8_t memorySystemKind, bool xscale,
                       bool omap, int debugPort, uint32_t cpuid, uint32_t cacheId,
                       struct PatchDispatch *patchDispatch, struct PacePatch *pacePatch,
                       struct SystemState *systemState) {
    initStatic();

    struct ArmCpu *cpu = (struct ArmCpu *)malloc(sizeof(*cpu));

    if (!cpu) ERR("cannot alloc CPU");

    memset(cpu, 0, sizeof(*cpu));

    cpu->debugStub = gdbStubInit(cpu, debugPort);
    if (!cpu->debugStub) ERR("Cannot init debug stub");

    cpu->mem = mem;

    cpu->memorySystemKind = memorySystemKind;
    if (memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        cpu->memorySystem.mmu = mmuInit(mem, xscale);
        cpu->ic = icacheInit(mem, cpu->memorySystem.mmu);
        cpu->cp15.cp15mmu =
            cp15MMUInit(cpu, cpu->memorySystem.mmu, cpu->ic, cpuid, cacheId, xscale, omap);

        paceInit(cpu->mem, cpu->memorySystem.mmu);
    } else {
        cpu->memorySystem.mpu = mpuCreate();
        cpu->ic = icacheInit(mem, cpu->memorySystem.mpu);
        cpu->cp15.cp15mpu = cp15MPUInit(cpu, cpu->memorySystem.mpu, cpu->ic, cpuid, cacheId);

        paceInit(cpu->mem, cpu->memorySystem.mpu);
    }

    if (!cpu->ic) ERR("Cannot init icache");

    cpu->patchDispatch = patchDispatch;
    cpu->pacePatch = pacePatch;
    cpu->systemState = systemState;

    cpu->m68kTrap0Handlers = new M68kTrapHandlerMap();

    // CPAR is only for XScale
    if (!xscale) cpu->CPAR = 0xffff;

    cpuReset(cpu, pc);

    return cpu;
}

uint32_t *cpuGetRegisters(struct ArmCpu *cpu) { return cpu->regs; }

static bool cpuPrvPaceCallout(struct ArmCpu *cpu, uint32_t destination) {
    if (!paceSave68kState()) {
        cpuPrvHandlePaceMemoryFault(cpu);
        return false;
    }

    cpu->regs[REG_NO_LR] = cpu->pacePatch->returnFromCallout + cpu->paceOffset;
    cpuPrvSetReg(cpu, REG_NO_PC, destination + cpu->paceOffset);

    cpu->modePace = false;
    cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);

    return true;
}

static void cpuPrvPaceSyscall(struct ArmCpu *cpu, uint16_t trapWord) {
    cpu->regs[1] = trapWord;

    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutSyscall)) return;
}

static void cpuPrvPaceSyscall(struct ArmCpu *cpu) {
    const uint16_t trapWord = paceReadTrapWord();
    if (paceGetFsr() != 0) return cpuPrvHandlePaceMemoryFault(cpu);

    if (cpu->breakPaceSyscall && cpu->breakPaceSyscall == trapWord) {
        paceSetPC(paceGetPC() - 4);
        cpuSetSlowPath(cpu, SLOW_PATH_REASON_PACE_SYSCALL_BREAK);

        return;
    }

    if (patch68kHandle(trapWord)) return;

    cpuPrvPaceSyscall(cpu, trapWord);

#ifdef TRACE_PACE
    fprintf(stderr, "PACE syscall to %#06x\n", trapWord);
#endif
}

static void cpuPrvPaceReturn(struct ArmCpu *cpu) {
    uint_fast8_t fsr = 0;

    if (!paceSave68kState()) return cpuPrvHandlePaceMemoryFault(cpu);

    for (uint_fast8_t reg : {1, 4, 5, 6, 7, 8, 9, 10, 11, REG_NO_LR}) {
        if (!cpuPrvMemOpGeneric<4, false>(cpu, &cpu->regs[reg], cpu->regs[REG_NO_SP],
                                          cpu->privileged, &fsr))
            return cpuPrvHandleMemErr(cpu, cpu->regs[REG_NO_SP], true, false, fsr);

        cpu->regs[REG_NO_SP] += 4;
    }

    cpu->regs[0] = 0;
    cpuPrvSetPC(cpu, cpu->regs[REG_NO_LR]);

    cpu->modePace = false;
    cpuSetSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE);

#ifdef TRACE_PACE
    fprintf(stderr, "return from PACE\n");
#endif
}

static void cpuPrvPaceDivisionByZero(struct ArmCpu *cpu) {
    const uint16_t lastOpcode = paceGetLastOpcode();

    cpu->regs[1] = (lastOpcode >> 9) & 0x07;
    cpu->regs[2] = 0;

    if (!cpuPrvPaceCallout(
            cpu, lastOpcode & 0x0100 ? cpu->pacePatch->calloutDivs : cpu->pacePatch->calloutDivu))
        return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE division by zero\n");
#endif
}

static void cpuPrvPaceIllegalInstruction(struct ArmCpu *cpu) {
    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutIllegalInstr)) return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE invalid instruction\n");
#endif
}

static void cpuPrvPaceLine1010(struct ArmCpu *cpu) {
    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutLine1010)) return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE line 1010\n");
#endif
}

static void cpuPrvPaceLine1111(struct ArmCpu *cpu) {
    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutLine1111)) return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE line 1111\n");
#endif
}

static void cpuPrvPaceTrap0(struct ArmCpu *cpu) {
    const uint32_t location = paceGetPC() - 2;
    auto itHandler = cpu->m68kTrap0Handlers->find(location);

    if (itHandler != cpu->m68kTrap0Handlers->end() && itHandler->second(cpu, location)) {
        if (paceGetPC() == PACE_RETURN_MAGIC_PC) cpuPrvPaceReturn(cpu);
        return;
    }

    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutTrap0)) return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE trap 0\n");
#endif
}

static void cpuPrvPaceTrap8(struct ArmCpu *cpu) {
    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutTrap8)) return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE trap 8\n");
#endif
}

static void cpuPrvPaceUnimplementedlInstruction(struct ArmCpu *cpu) {
    if (!cpuPrvPaceCallout(cpu, cpu->pacePatch->calloutUnimplementedInstr)) return;

#ifdef TRACE_PACE
    fprintf(stderr, "PACE unimplemented instruction\n");
#endif
}

FORCE_INLINE static void cpuPrvCyclePace(struct ArmCpu *cpu) {
    switch (paceExecute()) {
        case pace_status_ok:
            return;

        case pace_status_division_by_zero:
            cpuPrvPaceDivisionByZero(cpu);
            break;

        case pace_status_illegal_instr:
            cpuPrvPaceIllegalInstruction(cpu);
            break;

        case pace_status_line_1010:
            cpuPrvPaceLine1010(cpu);
            break;

        case pace_status_line_1111:
            cpuPrvPaceLine1111(cpu);
            break;

        case pace_status_memory_fault:
            cpuPrvHandlePaceMemoryFault(cpu);
            break;

        case pace_status_syscall:
            cpuPrvPaceSyscall(cpu);
            break;

        case pace_status_trap0:
            cpuPrvPaceTrap0(cpu);
            break;

        case pace_status_trap8:
            cpuPrvPaceTrap8(cpu);
            break;

        case pace_status_return:
            cpuPrvPaceReturn(cpu);
            break;

        default:
            // This also encompasses CHK errors, TRAPV and other unhandled
            // exceptions
            cpuPrvPaceUnimplementedlInstruction(cpu);
            break;
    }
}

ATTR_EMCC_NOINLINE static uint32_t cpuCyclePace(struct ArmCpu *cpu, uint32_t cycles) {
    uint32_t cycleAcc = 0;

    while (cycleAcc < cycles) {
        cpuPrvCyclePace(cpu);
        cycleAcc += 20;

        if (cpu->slowPath) break;
    }

    return cycleAcc;
}

template <int memorySystemKind, bool injected>
ATTR_EMCC_NOINLINE static uint32_t cpuCycleThumb(struct ArmCpu *cpu, uint32_t cycles) {
    uint32_t cycleAcc = 0;
    bool ok;
    uint32_t translatedInstr;
    uint32_t decoded;
    uint_fast8_t fsr;

    while (cycleAcc < cycles) {
        cpu->curInstrPC = cpu->regs[REG_NO_PC];  // needed for stub to get proper pc
        gdbStubReportPc(cpu->debugStub, cpu->regs[REG_NO_PC],
                        true);  // early in case it changes PC

        cycleAcc += 1;

        // FCSE
#ifdef SUPPORT_FCSE
        if (fetchPc < 0x02000000UL) fetchPc |= cpu->pid;
#endif

        ok = icacheFetch<memorySystemKind, 2, injected>(cpu->ic, cpu->curInstrPC, &fsr,
                                                        translatedInstr, decoded);

        if (!ok) {
            cpuPrvHandleMemErr(cpu, cpu->curInstrPC, false, true, fsr);
            return cycleAcc;  // exit here so that debugger can see us execute first instr
                              // of execption handler
        }

        cpu->regs[REG_NO_PC] += 2;

#ifdef __EMSCRIPTEN__
        cpuPrvDispatchExecFnThumb<memorySystemKind, injected>(cpuPrvDecompressExecFn(decoded), cpu,
                                                              translatedInstr);
#else
        cpuPrvDecompressExecFn(decoded)(cpu, translatedInstr);
#endif

        if constexpr (injected) {
            if (cpu->regs[REG_NO_PC] == INJECTED_CALL_LR_MAGIC)
                cpuSetSlowPath(cpu, SLOW_PATH_REASON_INJECTED_CALL_DONE);
        }

        if (cpu->slowPath) break;
    }

    return cycleAcc;
}

template <int memorySystemKind, bool injected>
ATTR_EMCC_NOINLINE static uint32_t cpuCycleArm(struct ArmCpu *cpu, uint32_t cycles) {
    uint32_t cycleAcc = 0;
    bool ok;
    uint32_t instr, decoded;
    uint_fast8_t fsr;

    while (cycleAcc < cycles) {
        cpu->curInstrPC = cpu->regs[REG_NO_PC];  // needed for stub to get proper pc
        gdbStubReportPc(cpu->debugStub, cpu->regs[REG_NO_PC],
                        true);  // early in case it changes PC

        cycleAcc += 1;

        // FCSE
#ifdef SUPPORT_FCSE
        if (fetchPc < 0x02000000UL) fetchPc |= cpu->pid;
#endif

        ok = icacheFetch<memorySystemKind, 4, injected>(cpu->ic, cpu->curInstrPC, &fsr, instr,
                                                        decoded);

        if (!ok) {
            cpuPrvHandleMemErr(cpu, cpu->curInstrPC, false, true, fsr);
            return cycleAcc;  // exit here so that debugger can see us execute first instr
                              // of execption handler
        }

        cpu->regs[REG_NO_PC] += 4;

#ifdef __EMSCRIPTEN__
        cpuPrvDispatchExecFnArm<memorySystemKind, injected>(cpuPrvDecompressExecFn(decoded), cpu,
                                                            instr);
#else
        cpuPrvDecompressExecFn(decoded)(cpu, instr);
#endif

        if constexpr (injected) {
            if (cpu->regs[REG_NO_PC] == INJECTED_CALL_LR_MAGIC)
                cpuSetSlowPath(cpu, SLOW_PATH_REASON_INJECTED_CALL_DONE);
        }

        if (cpu->slowPath) break;
    }

    return cycleAcc;
}

template <int memorySystemKind, bool injected>
ATTR_EMCC_NOINLINE uint32_t cpuCycle(struct ArmCpu *cpu, uint32_t cycles) {
    if (cpu->waitingEventsTotal) {
        if (cpu->waitingFiqs && !cpu->F)
            cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_FIQ, cpu->regs[REG_NO_PC] + 4,
                            ARM_SR_MODE_FIQ | ARM_SR_I | ARM_SR_F);
        else if (unlikely(cpu->waitingIrqs && !cpu->I))
            cpuPrvException(cpu, cpu->vectorBase + ARM_VECTOR_OFFT_IRQ, cpu->regs[REG_NO_PC] + 4,
                            ARM_SR_MODE_IRQ | ARM_SR_I);
    }

    if (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        cp15MMUCycle(cpu->cp15.cp15mmu);
    }
    patchOnBeforeExecute(cpu->patchDispatch, cpu->regs);

    cpuClearSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE | SLOW_PATH_REASON_RESCHEDULE |
                              SLOW_PATH_REASON_PACE_SYSCALL_BREAK |
                              SLOW_PATH_REASON_INJECTED_CALL_DONE);

    if (cpu->modePace)
        return cpuCyclePace(cpu, cycles);
    else if (cpu->T)
        return cpuCycleThumb<memorySystemKind, injected>(cpu, cycles);
    else
        return cpuCycleArm<memorySystemKind, injected>(cpu, cycles);
}

template uint32_t cpuCycle<ARM_MEMORY_SYSTEM_MMU, true>(struct ArmCpu *cpu, uint32_t cycles);
template uint32_t cpuCycle<ARM_MEMORY_SYSTEM_MPU, true>(struct ArmCpu *cpu, uint32_t cycles);
template uint32_t cpuCycle<ARM_MEMORY_SYSTEM_MMU, false>(struct ArmCpu *cpu, uint32_t cycles);
template uint32_t cpuCycle<ARM_MEMORY_SYSTEM_MPU, false>(struct ArmCpu *cpu, uint32_t cycles);

uint32_t cpuCyclePure(struct ArmCpu *cpu) {
    cpuClearSlowPath(cpu, SLOW_PATH_REASON_INSTRUCTION_SET_CHANGE | SLOW_PATH_REASON_RESCHEDULE |
                              SLOW_PATH_REASON_PACE_SYSCALL_BREAK |
                              SLOW_PATH_REASON_INJECTED_CALL_DONE);

    patchOnBeforeExecute(cpu->patchDispatch, cpu->regs);

    if (cpu->modePace)
        return cpuCyclePace(cpu, 1);
    else if (cpu->T)
        return (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU)
                   ? cpuCycleThumb<ARM_MEMORY_SYSTEM_MMU, true>(cpu, 1)
                   : cpuCycleThumb<ARM_MEMORY_SYSTEM_MPU, true>(cpu, 1);
    else
        return (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU)
                   ? cpuCycleArm<ARM_MEMORY_SYSTEM_MMU, true>(cpu, 1)
                   : cpuCycleArm<ARM_MEMORY_SYSTEM_MPU, true>(cpu, 1);
}

void cpuStartInjectedSyscall(struct ArmCpu *cpu, uint32_t syscall) {
    const uint8_t table = syscall >> 12;
    uint32_t tableAddr;
    if (!cpuPrvMemOpExGeneric<4, false>(cpu, &tableAddr, cpu->regs[9] - table, true, NULL))
        ERR("failed to dispatch syscall %#010x: unable to read table address\n", syscall);

    const uint32_t offset = syscall & 0xfff;
    uint32_t entryAddr;
    if (!cpuPrvMemOpExGeneric<4, false>(cpu, &entryAddr, tableAddr + offset, true, NULL))
        ERR("failed to dispatch syscall %#010x: unable to read entry point\n", syscall);

    cpu->modePace = false;
    cpuPrvSetReg(cpu, REG_NO_PC, entryAddr);

    cpu->regs[REG_NO_LR] = INJECTED_CALL_LR_MAGIC;
}

void cpuStartInjectedSyscall68k(struct ArmCpu *cpu, uint16_t syscall) {
    cpuPrvPaceSyscall(cpu, syscall);
    cpu->regs[REG_NO_LR] = INJECTED_CALL_LR_MAGIC;
}

void cpuFinishInjectedSyscall68k(struct ArmCpu *cpu) {
    uint_fast8_t fsr = 0;

    // restore r0 / state pointer from stack
    if (!cpuPrvMemOpGeneric<4, false>(cpu, &cpu->regs[0], cpu->regs[REG_NO_SP], cpu->privileged,
                                      &fsr))
        ERR("failed to restore r0 after injected PACE trap");

    paceSetPriviledged(cpu->privileged);
    paceSetStatePtr(cpu->regs[0]);

    if (!paceLoad68kState()) ERR("failed to reload m68k state after injected PACE trap");
}

void cpuIrq(struct ArmCpu *cpu, bool fiq, bool raise) {  // unraise when acknowledged

    if (fiq) {
        if (raise) {
            cpu->waitingFiqs++;
        } else if (cpu->waitingFiqs) {
            cpu->waitingFiqs--;
        } else {
            fprintf(stderr, "Cannot unraise FIQ when none raised");
        }
    } else {
        if (raise) {
            cpu->waitingIrqs++;
        } else if (cpu->waitingIrqs) {
            cpu->waitingIrqs--;
        } else {
            fprintf(stderr, "Cannot unraise IRQ when none raised");
        }
    }

    cpu->waitingEventsTotal = cpu->waitingFiqs + cpu->waitingIrqs;
    cpuUpdateSlowPath(cpu);
}

void cpuCoprocessorRegister(struct ArmCpu *cpu, uint8_t cpNum, struct ArmCoprocessor *coproc) {
    cpu->coproc[cpNum] = *coproc;
}

void cpuSetVectorAddr(struct ArmCpu *cpu, uint32_t adr) { cpu->vectorBase = adr; }

uint16_t cpuGetCPAR(struct ArmCpu *cpu) { return cpu->CPAR; }

void cpuSetCPAR(struct ArmCpu *cpu, uint16_t cpar) { cpu->CPAR = cpar; }

void cpuSetSleeping(struct ArmCpu *cpu) {
    cpu->sleeping = true;
    cpuUpdateSlowPath(cpu);
}

void cpuWakeup(struct ArmCpu *cpu) {
    cpu->sleeping = false;
    cpuUpdateSlowPath(cpu);
}

void cpuSetPid(struct ArmCpu *cpu, uint32_t pid) { cpu->pid = pid; }

uint32_t cpuGetPid(struct ArmCpu *cpu) { return cpu->pid; }

void cpuSetSlowPath(struct ArmCpu *cpu, uint32_t reason) { cpu->slowPath |= reason; }

void cpuClearSlowPath(struct ArmCpu *cpu, uint32_t reason) { cpu->slowPath &= ~reason; }

uint32_t cpuGetSlowPathReason(struct ArmCpu *cpu) { return cpu->slowPath; }

void cpuSetBreakPaceSyscall(struct ArmCpu *cpu, uint16_t syscall) {
    cpu->breakPaceSyscall = syscall;
}

struct ArmMmu *cpuGetMMU(struct ArmCpu *cpu) {
    if (cpu->memorySystemKind != ARM_MEMORY_SYSTEM_MMU) {
        ERR("this system does not use a MMU");
    }

    return cpu->memorySystem.mmu;
}

struct ArmMpu *cpuGetMPU(struct ArmCpu *cpu) {
    if (cpu->memorySystemKind != ARM_MEMORY_SYSTEM_MPU) {
        ERR("this system does not use a MPU");
    }

    return cpu->memorySystem.mpu;
}

struct ArmMem *cpuGetMem(struct ArmCpu *cpu) { return cpu->mem; }

uint32_t cpuGetMemorySystemKind(struct ArmCpu *cpu) { return cpu->memorySystemKind; }

void cpuAddM68kTrap0Handler(struct ArmCpu *cpu, uint32_t address, M68kTrapHandler handler) {
    (*cpu->m68kTrap0Handlers)[address] = handler;
}

void cpuRemoveM68kTrap0Handler(struct ArmCpu *cpu, uint32_t address) {
    cpu->m68kTrap0Handlers->erase(address);
}

bool cpuIsModePace(struct ArmCpu *cpu) { return cpu->modePace; }

void cpuSetModePace(struct ArmCpu *cpu, bool modePace) { cpu->modePace = modePace; }

bool cpuIsThumb(struct ArmCpu *cpu) { return cpu->T; }

bool cpuHasPendingInterrupt(struct ArmCpu *cpu) { return cpu->waitingEventsTotal > 0; }

void cpuSetCurInstrPC(struct ArmCpu *cpu, uint32_t curInstrPC) { cpu->curInstrPC = curInstrPC; }

uint32_t cpuGetCurInstrPC(struct ArmCpu *cpu) { return cpu->curInstrPC; }

template <typename T>
void cpuSave(ArmCpu *cpu, T &savestate) {
    paceSave(savestate);

    if (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        mmuSave(cpu->memorySystem.mmu, savestate);
        cp15MMUSave(cpu->cp15.cp15mmu, savestate);
    } else {
        mpuSave(cpu->memorySystem.mpu, savestate);
        cp15MPUSave(cpu->cp15.cp15mpu, savestate);
    }

    patchDispatchSave(cpu->patchDispatch, savestate);

    auto chunk = savestate.GetChunk(ChunkType::cpu, SAVESTATE_VERSION);
    if (!chunk) ERR("unable to allocate chunk");

    SaveChunkHelper helper(*chunk);
    cpu->DoSaveLoad(helper, SAVESTATE_VERSION);
}

template <typename T>
void cpuLoad(ArmCpu *cpu, T &loader) {
    icacheInval(cpu->ic);

    paceLoad(loader);

    if (cpu->memorySystemKind == ARM_MEMORY_SYSTEM_MMU) {
        mmuLoad(cpu->memorySystem.mmu, loader);
        cp15MMULoad(cpu->cp15.cp15mmu, loader);
    } else {
        mpuLoad(cpu->memorySystem.mpu, loader);
        cp15MPULoad(cpu->cp15.cp15mpu, loader);
    }
    patchDispatchLoad(cpu->patchDispatch, loader);

    uint32_t version;
    auto chunk = loader.GetChunkOrFail(ChunkType::cpu, SAVESTATE_VERSION, "cpu", version);
    if (!chunk) return;

    if (version < 3) {
        std::cerr << "not restoring incompatible CPU savestate version " << version << std::endl;
        loader.NotifyError();
        return;
    }

    LoadChunkHelper helper(*chunk);
    cpu->DoSaveLoad(helper, version);

    cpu->waitingEventsTotal = cpu->waitingFiqs + cpu->waitingIrqs;
    cpuUpdateSlowPath(cpu);
}

template <typename U>
void ArmCpu::DoSaveLoad(U &chunkHelper, uint32_t version) {
    chunkHelper.DoBuffer32(regs, sizeof(regs) >> 2)
        .DoBuffer32(extra_regs, sizeof(extra_regs) >> 2)
        .Do32(SPSR)
        .Do32(flags)
        .Do8(M)
        .Do32(curInstrPC)
        .Do(typename U::Pack16() << waitingIrqs << waitingFiqs)
        .Do16(CPAR)
        .Do32(vectorBase)
        .Do32(pid)
        .Do(typename U::BoolPack() << privileged << modePace << sleeping << Q << T << I << F);

    if (version > 0) chunkHelper.Do32(paceOffset);
    if (version > 1) chunkHelper.Do32(slowPath);

    bank_usr.DoSaveLoad(chunkHelper);
    bank_svc.DoSaveLoad(chunkHelper);
    bank_abt.DoSaveLoad(chunkHelper);
    bank_und.DoSaveLoad(chunkHelper);
    bank_irq.DoSaveLoad(chunkHelper);
    bank_fiq.DoSaveLoad(chunkHelper);
}

template <typename T>
void cpuPrepareInjectedCall(struct ArmCpu *cpu, T &savestate) {
    cpuSave(cpu, savestate);
}

template <typename T>
void cpuFinishInjectedCall(struct ArmCpu *cpu, T &loader) {
    auto sleeping = cpu->sleeping;
    auto waitingIrqs = cpu->waitingIrqs;
    auto waitingFiqs = cpu->waitingFiqs;

    cpuLoad(cpu, loader);

    cpu->sleeping = sleeping;
    cpu->waitingIrqs = waitingIrqs;
    cpu->waitingFiqs = waitingFiqs;
    cpu->waitingEventsTotal = cpu->waitingFiqs + cpu->waitingIrqs;

    cpuUpdateSlowPath(cpu);
}

template void cpuSave<Savestate<ChunkType>>(ArmCpu *cpu, Savestate<ChunkType> &savestate);
template void cpuSave<SavestateProbe<ChunkType>>(ArmCpu *cpu, SavestateProbe<ChunkType> &savestate);
template void cpuLoad<SavestateLoader<ChunkType>>(ArmCpu *cpu, SavestateLoader<ChunkType> &loader);

template void cpuPrepareInjectedCall<Savestate<ChunkType>>(ArmCpu *cpu,
                                                           Savestate<ChunkType> &savestate);
template void cpuPrepareInjectedCall<SavestateProbe<ChunkType>>(
    ArmCpu *cpu, SavestateProbe<ChunkType> &savestate);
template void cpuFinishInjectedCall<SavestateLoader<ChunkType>>(ArmCpu *cpu,
                                                                SavestateLoader<ChunkType> &loader);
