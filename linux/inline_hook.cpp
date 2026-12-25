#include "inline_hook.h"

#include <capstone/capstone.h>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace hook {

static constexpr size_t kAbsJmpSize = 14; // ff 25 00 00 00 00 <8-byte addr>

static void WriteAbsJmp(uint8_t* dst, void* targetAddr) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    uint64_t addr = (uint64_t)(uintptr_t)targetAddr;
    std::memcpy(dst + 6, &addr, 8);
}

// Try to allocate an RXW trampoline page within +-1.5 GB of `nearAddr`
// so RIP-relative displacements can be rewritten cleanly as int32_t.
static uint8_t* AllocNear(void* nearAddr, size_t size) {
    const uintptr_t base = (uintptr_t)nearAddr;
    const uintptr_t pageSz = (uintptr_t)sysconf(_SC_PAGESIZE);
    const uintptr_t aligned = base & ~(pageSz - 1);

    // Search outward from target in 64KB steps up to +-1.5GB.
    const uintptr_t maxDelta = 0x60000000ULL;
    for (uintptr_t delta = 0x10000; delta < maxDelta; delta += 0x10000) {
        uintptr_t candidates[2] = { aligned + delta, (aligned > delta) ? (aligned - delta) : 0 };
        for (uintptr_t cand : candidates) {
            if (cand < 0x10000) continue;
            void* p = mmap((void*)cand, size,
                           PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) continue;
            int64_t diff = (int64_t)((uintptr_t)p - base);
            if (diff > -0x70000000LL && diff < 0x70000000LL) {
                return (uint8_t*)p;
            }
            munmap(p, size);
        }
    }

    // Fallback: anywhere (works whenever stolen instructions have no RIP-relative refs).
    void* p = mmap(nullptr, size,
                   PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : (uint8_t*)p;
}

static bool MakeWritable(void* addr, size_t len, int prot) {
    const uintptr_t pageSz = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)addr & ~(pageSz - 1);
    uintptr_t end   = ((uintptr_t)addr + len + pageSz - 1) & ~(pageSz - 1);
    return mprotect((void*)start, end - start, prot) == 0;
}

bool Install(void* target, void* detour, void** outTrampoline, InlineHook* outHook) {
    if (!target || !detour || !outTrampoline) return false;

    csh cs = 0;
    if (cs_open(CS_ARCH_X86, CS_MODE_64, &cs) != CS_ERR_OK) return false;
    cs_option(cs, CS_OPT_DETAIL, CS_OPT_ON);

    const uint8_t* code = (const uint8_t*)target;
    cs_insn* insns = nullptr;
    size_t count = cs_disasm(cs, code, 64, (uint64_t)(uintptr_t)target, 0, &insns);
    if (count == 0) {
        cs_close(&cs);
        return false;
    }

    size_t stolen = 0;
    size_t numInsns = 0;
    for (size_t i = 0; i < count && stolen < kAbsJmpSize; ++i) {
        stolen += insns[i].size;
        numInsns = i + 1;
    }
    if (stolen < kAbsJmpSize || stolen > 32) {
        cs_free(insns, count);
        cs_close(&cs);
        return false;
    }

    uint8_t* tramp = AllocNear(target, 4096);
    if (!tramp) {
        cs_free(insns, count);
        cs_close(&cs);
        return false;
    }

    size_t dstOff = 0;
    bool ok = true;
    for (size_t i = 0; i < numInsns; ++i) {
        const cs_insn& ins = insns[i];
        const cs_x86& x86 = ins.detail->x86;
        uint8_t* dst = tramp + dstOff;
        std::memcpy(dst, ins.bytes, ins.size);

        // Relocate RIP-relative memory operands (e.g. mov/lea/movups [rip+disp32]).
        bool hasRipMem = false;
        for (uint8_t opi = 0; opi < x86.op_count; ++opi) {
            const cs_x86_op& op = x86.operands[opi];
            if (op.type == X86_OP_MEM && op.mem.base == X86_REG_RIP) {
                hasRipMem = true;
                break;
            }
        }
        if (hasRipMem && x86.encoding.disp_offset > 0 && x86.encoding.disp_size == 4) {
            int32_t oldDisp = 0;
            std::memcpy(&oldDisp, ins.bytes + x86.encoding.disp_offset, 4);
            int64_t absTarget = (int64_t)(ins.address + ins.size) + (int64_t)oldDisp;
            int64_t newRip    = (int64_t)((uintptr_t)dst + ins.size);
            int64_t newDisp   = absTarget - newRip;
            if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                ok = false;
                break;
            }
            int32_t d32 = (int32_t)newDisp;
            std::memcpy(dst + x86.encoding.disp_offset, &d32, 4);
        }

        // Relocate rel32 CALL (E8) or JMP (E9).
        if ((ins.id == X86_INS_CALL || ins.id == X86_INS_JMP) &&
            x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM &&
            x86.encoding.imm_offset > 0 && x86.encoding.imm_size == 4) {
            int64_t absTarget = x86.operands[0].imm;
            int64_t newRip    = (int64_t)((uintptr_t)dst + ins.size);
            int64_t newDisp   = absTarget - newRip;
            if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                ok = false;
                break;
            }
            int32_t d32 = (int32_t)newDisp;
            std::memcpy(dst + x86.encoding.imm_offset, &d32, 4);
        }

        // Reject short relative jumps inside stolen prologue (not expected on our targets).
        if ((ins.id == X86_INS_JMP || (ins.id >= X86_INS_JAE && ins.id <= X86_INS_JS)) &&
            x86.encoding.imm_size == 1) {
            ok = false;
            break;
        }

        dstOff += ins.size;
    }

    cs_free(insns, count);
    cs_close(&cs);

    if (!ok) {
        munmap(tramp, 4096);
        return false;
    }

    // Jump from end of trampoline back to target + stolen.
    WriteAbsJmp(tramp + dstOff, (uint8_t*)target + stolen);

    // Patch target with absolute jump to detour.
    if (!MakeWritable(target, stolen, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        munmap(tramp, 4096);
        return false;
    }

    if (outHook) {
        outHook->target = target;
        outHook->detour = detour;
        outHook->trampoline = tramp;
        outHook->stolenBytes = stolen;
        std::memcpy(outHook->origBytes, target, stolen);
        outHook->installed = true;
    }

    WriteAbsJmp((uint8_t*)target, detour);
    for (size_t i = kAbsJmpSize; i < stolen; ++i) {
        ((uint8_t*)target)[i] = 0x90; // NOP padding
    }
    __builtin___clear_cache((char*)target, (char*)target + stolen);
    MakeWritable(target, stolen, PROT_READ | PROT_EXEC);

    *outTrampoline = tramp;
    return true;
}

} // namespace hook
