// ucport: GPU-written values in resource tables without a CPU-GPU sync (toggle WalkerGpuPatch).
// The resource table walker (JIT, shader_recompiler/ir/passes/flatten_extended_userdata_pass)
// copies table words into a shader's flattened tables on the GPU command thread. A word the GPU
// wrote is read-protected; the fault used to download it, which waits until the GPU has run
// everything queued (~5 ms, the command thread's largest stall). Instead the faulting load is
// completed with the CPU's copy, and the draw copies the GPU's value over the constant ring copy
// of its flattened tables just before it runs: the shader reads what a PS4 shader reading the
// table would.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace UcWalkerPatch {

struct Patch {
    std::uint64_t flat_base; ///< the flattened table buffer being written (the walker's rsi)
    std::uint32_t dst_byte;  ///< byte offset of the word in it
    std::uint64_t address;   ///< guest address of the GPU-written word
};

/// GPU command thread, in its read fault handler, for a fault in walker code: completes a
/// value load (mov r10d, [mem]) with the CPU copy and records the word. False for anything else
/// (pointer loads, unexpected code): the caller downloads as before.
bool Defer(void* context, std::uint64_t fault_address);

/// GPU command thread: the words recorded since the last Clear().
std::vector<Patch>& Pending();
void Clear();

/// Fault-free walks: the generated walker tests a word's page in the page manager's flags
/// (read-watched = GPU-written, read-protected) and calls SlowLoad for those words instead of
/// faulting. The walker code reaches these through a slot holding &globals (patched for each
/// run when cached code is loaded: RegisterWalkerCode).
struct Globals {
    const std::uint8_t* page_flags;              ///< one byte per 4 KB page, null until set
    std::uint32_t(__attribute__((sysv_abi)) * slow_load)(std::uint64_t address,
                                                         std::uint64_t flat_base,
                                                         std::uint32_t dst_byte);
    /// Byte-precise "the GPU wrote this word" (the rasterizer's buffer cache); words on a
    /// read-protected page that it did not write are current in the CPU copy: no patch.
    bool (*gpu_written)(void* context, std::uint64_t address);
    void* gpu_written_context;
};
extern Globals globals;
/// The read-watch bit of a page flag byte (PageManager::Impl::PageState::num_read_watchers).
inline constexpr std::uint8_t ReadWatchMask = 0x80;
/// Marker before the slot at the end of guarded walker code.
inline constexpr std::uint64_t SlotMagic = 0x3130574B4C415755ull; // "UWALKW01"
/// GPU command thread, per draw: whether its walks patch GPU-written words (WalkerGpuPatch).
void SetPatching(bool enabled);

/// UC_DMA_TABLES=1: GPU-written DATA words of the resource tables are not read on the CPU; the
/// walk marks them in a bitmask after the flattened tables and the shader reads them from GPU
/// memory when it runs (as a PS4 shader reads its tables). Descriptor words, which the CPU
/// needs for the bindings, are still read (a download) as before.
inline bool DmaTables() {
    static const bool enabled = [] {
        const char* env = std::getenv("UC_DMA_TABLES");
        return env && env[0] == '1';
    }();
    return enabled;
}
/// This thread's walk: its bitmask (null: none) and the descriptor words (bit per word).
void SetDmaWalk(std::uint32_t* mask, std::uint32_t mask_base_dw, const std::uint32_t* sharp_bits);

/// Diagnostics: the flattened-table byte offsets of the GPU-written words this thread's walks
/// met since the last call (Shader::Info::RefreshFlatBuf classifies them: descriptor or data).
std::vector<std::pair<std::uint64_t, std::uint32_t>>& Touched();

} // namespace UcWalkerPatch
