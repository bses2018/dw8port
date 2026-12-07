// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_walker_patch.h"
#include "ucport_toggles.h"

#include <algorithm>
#include "common/types.h"

#ifdef _WIN32
#include <cstring>
#include <windows.h>
#include "common/decoder.h"
#endif

extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
extern "C" __attribute__((noreturn)) void uc_longjmp(sigjmp_buf buffer, int value);

namespace UcWalkerPatch {

namespace {
thread_local std::vector<Patch> pending;

#ifdef _WIN32
/// A 64-bit general register of the faulting thread, by its Zydis name (0 for none).
bool Register(const CONTEXT& c, ZydisRegister reg, std::uint64_t& value) {
    switch (reg) {
    case ZYDIS_REGISTER_NONE: value = 0; return true;
    case ZYDIS_REGISTER_RAX: value = c.Rax; return true;
    case ZYDIS_REGISTER_RBX: value = c.Rbx; return true;
    case ZYDIS_REGISTER_RCX: value = c.Rcx; return true;
    case ZYDIS_REGISTER_RDX: value = c.Rdx; return true;
    case ZYDIS_REGISTER_RSI: value = c.Rsi; return true;
    case ZYDIS_REGISTER_RDI: value = c.Rdi; return true;
    case ZYDIS_REGISTER_R8: value = c.R8; return true;
    case ZYDIS_REGISTER_R9: value = c.R9; return true;
    case ZYDIS_REGISTER_R10: value = c.R10; return true;
    case ZYDIS_REGISTER_R11: value = c.R11; return true;
    default: return false;
    }
}
#endif
} // namespace

namespace {
thread_local std::uint32_t* dma_mask = nullptr;
thread_local std::uint32_t dma_mask_base = 0;
thread_local const std::uint32_t* dma_sharp_bits = nullptr;
thread_local bool patching = false;
thread_local std::vector<std::pair<std::uint64_t, std::uint32_t>> touched;

__attribute__((sysv_abi)) std::uint32_t SlowLoad(std::uint64_t address, std::uint64_t flat_base,
                                                 std::uint32_t dst_byte) {
    std::uint32_t value = 0;
    // Recorded for the walk's owner (Shader::Info::ClassifyGpuWrittenWords): these words keep
    // the GPU command thread's value when a draw adopts the earlier walk of a preparation
    // worker (EarlyTables); UC_WALKER_CLASSIFY=1 also counts them.
    if (touched.size() < 4096) {
        touched.emplace_back(flat_base, dst_byte);
    }
    // A data word: the shader reads it from GPU memory (bit set), the CPU copy is a placeholder.
    if (dma_mask) {
        const std::uint32_t dw = dst_byte / 4;
        if (dw < dma_mask_base && !(dma_sharp_bits[dw / 32] >> (dw % 32) & 1)) {
            // The shader reads this word from GPU memory: the CPU copy is not needed.
            dma_mask[dw / 32] |= 1u << (dw % 32);
            UcStats::walker_dma_words.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
    }
    if (patching && runtime_memory_read_backing(address, &value, sizeof(value))) {
        if (globals.gpu_written &&
            !globals.gpu_written(globals.gpu_written_context, address)) {
            return value; // shares a page with GPU writes, not written by the GPU itself
        }
        pending.push_back({flat_base, dst_byte, address});
        UcStats::walker_patches.fetch_add(1, std::memory_order_relaxed);
        return value;
    }
    // A draw preparation worker leaves the draw to the GPU command thread at once: its fault
    // would hand a readback to that thread while holding the shader cache lock the GPU thread
    // may be waiting for (deadlock).
    if (runtime_fault_recover) {
        uc_longjmp(*runtime_fault_recover, 1);
    }
    // Without the patch: the load faults and downloads as before.
    return *reinterpret_cast<const volatile std::uint32_t*>(address);
}
} // namespace

Globals globals{nullptr, &SlowLoad, nullptr, nullptr};

std::vector<std::pair<std::uint64_t, std::uint32_t>>& Touched() {
    return touched;
}

void SetPatching(bool enabled) {
    patching = enabled;
}

void SetDmaWalk(std::uint32_t* mask, std::uint32_t mask_base_dw, const std::uint32_t* sharp_bits) {
    dma_mask = mask;
    dma_mask_base = mask_base_dw;
    dma_sharp_bits = sharp_bits;
}

std::vector<Patch>& Pending() {
    return pending;
}

void Clear() {
    pending.clear();
}

bool Defer(void* context, std::uint64_t fault_address) {
#ifdef _WIN32
    CONTEXT& c = *static_cast<EXCEPTION_POINTERS*>(context)->ContextRecord;
    auto* decoder = Common::Decoder::Instance();
    auto* code = reinterpret_cast<u8*>(c.Rip);

    // The walker's value load: mov r10d, dword [base + index * scale + disp].
    ZydisDecodedInstruction load;
    ZydisDecodedOperand load_ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!ZYAN_SUCCESS(decoder->decodeInstruction(load, load_ops, code)) ||
        load.mnemonic != ZYDIS_MNEMONIC_MOV || load_ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        load_ops[0].reg.value != ZYDIS_REGISTER_R10D ||
        load_ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY || load_ops[1].size != 32) {
        return false; // pointer loads (mov rdi, ...) need the real value here
    }
    std::uint64_t base = 0, index = 0;
    if (!Register(c, load_ops[1].mem.base, base) || !Register(c, load_ops[1].mem.index, index)) {
        return false;
    }
    const std::uint64_t address = base + index * std::max<u8>(load_ops[1].mem.scale, 1) +
                                  static_cast<std::int64_t>(load_ops[1].mem.disp.value);
    if (address > fault_address || fault_address >= address + 4) {
        return false;
    }

    // Followed by the store into the flattened tables: mov dword [rsi + disp], r10d.
    ZydisDecodedInstruction store;
    ZydisDecodedOperand store_ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!ZYAN_SUCCESS(decoder->decodeInstruction(store, store_ops, code + load.length)) ||
        store.mnemonic != ZYDIS_MNEMONIC_MOV ||
        store_ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY ||
        store_ops[0].mem.base != ZYDIS_REGISTER_RSI ||
        store_ops[0].mem.index != ZYDIS_REGISTER_NONE || store_ops[0].size != 32 ||
        store_ops[1].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        store_ops[1].reg.value != ZYDIS_REGISTER_R10D || store_ops[0].mem.disp.value < 0) {
        return false;
    }

    std::uint32_t value = 0;
    if (!runtime_memory_read_backing(address, &value, sizeof(value))) {
        return false;
    }
    c.R10 = value; // a 32-bit load zero-extends
    c.Rip += load.length;
    pending.push_back({c.Rsi, static_cast<std::uint32_t>(store_ops[0].mem.disp.value), address});
    return true;
#else
    (void)context;
    (void)fault_address;
    return false;
#endif
}

} // namespace UcWalkerPatch
