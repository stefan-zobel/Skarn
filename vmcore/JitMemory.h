#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Platform.h"
#include "Execute.h"        // SKARN_HAS_JIT

#if SKARN_HAS_JIT
#  ifdef _WIN32
#    include <intrin.h>                     // __cpuidex
#  else
#    include <libkern/OSCacheControl.h>     // sys_icache_invalidate
#    include <pthread.h>                    // pthread_jit_write_protect_np
#  endif
#endif

// =============================================================================
// JitMemory.h -- executable memory for the baseline translator (Jit.h). The pages are never
// writable and executable at the same time for any thread.
//
// macOS allows that only for memory mapped with MAP_JIT, which every thread sees as executable
// OR writable, as it chose itself. A program with the Hardened Runtime needs the entitlement
// com.apple.security.cs.allow-jit for it; without, the mapping fails and the program is
// interpreted.
// =============================================================================
namespace vm_jit {

// Where the one routine that moves the stack pointer lies in the code, as Windows wants to know.
struct UnwindRange { size_t begin = 0, end = 0, info = 0; };

class CodeMemory {
public:
    CodeMemory() = default;
    CodeMemory(const CodeMemory&)            = delete;
    CodeMemory& operator=(const CodeMemory&) = delete;

    [[nodiscard]] const uint8_t* base() const { return base_; }

    // Whether this processor has every instruction the encoder uses.
    [[nodiscard]] static bool cpu_supported() {
#if SKARN_HAS_JIT && defined(_WIN32)
        int r[4]{};
        __cpuidex(r, 7, 0);
        return (r[1] >> 8) & 1;             // BMI2
#else
        return SKARN_HAS_JIT != 0;
#endif
    }

    // Copy the code to its final place. False = the program must be interpreted.
    [[nodiscard]] bool publish(const std::vector<uint8_t>& code, const UnwindRange& unwind) {
#if SKARN_HAS_JIT && defined(_WIN32)
        base_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, code.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!base_) return false;
        std::memcpy(base_, code.data(), code.size());
        DWORD old = 0;
        if (!VirtualProtect(base_, code.size(), PAGE_EXECUTE_READ, &old)) return false;
        FlushInstructionCache(GetCurrentProcess(), base_, code.size());
        unwind_.BeginAddress = static_cast<DWORD>(unwind.begin);
        unwind_.EndAddress   = static_cast<DWORD>(unwind.end);
        unwind_.UnwindData   = static_cast<DWORD>(unwind.info);
        registered_ = RtlAddFunctionTable(&unwind_, 1, reinterpret_cast<DWORD64>(base_)) != 0;
        return registered_;
#elif SKARN_HAS_JIT
        (void)unwind;                       // a fault leaves by siglongjmp, no exception passes
        void* const p = mmap(nullptr, code.size(), PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) return false;
        base_ = static_cast<uint8_t*>(p);
        size_ = code.size();
        pthread_jit_write_protect_np(0);    // this thread writes ...
        std::memcpy(base_, code.data(), code.size());
        pthread_jit_write_protect_np(1);    // ... and executes again
        sys_icache_invalidate(base_, code.size());
        return true;
#else
        (void)code; (void)unwind;
        return false;
#endif
    }

    ~CodeMemory() {
#if SKARN_HAS_JIT && defined(_WIN32)
        if (registered_) RtlDeleteFunctionTable(&unwind_);
        if (base_) VirtualFree(base_, 0, MEM_RELEASE);
#elif SKARN_HAS_JIT
        if (base_) munmap(base_, size_);
#endif
    }

private:
    uint8_t* base_ = nullptr;
#if SKARN_HAS_JIT && defined(_WIN32)
    RUNTIME_FUNCTION unwind_{};             // the system keeps its address
    bool             registered_ = false;
#elif SKARN_HAS_JIT
    size_t           size_ = 0;
#endif
};

} // namespace vm_jit
