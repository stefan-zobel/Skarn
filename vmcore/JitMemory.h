#pragma once

#include <algorithm>
#include <cassert>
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
// JitMemory.h -- executable memory for the baseline translator (Jit.h): one reserved area that
// is filled piece by piece while the program runs. No page is ever writable and executable at
// the same time for any thread, and generated code never runs while a piece is added: the one
// thread that runs it is the one that translates.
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

    // Set `capacity` bytes of address space aside. False = the program must be interpreted.
    [[nodiscard]] bool reserve(size_t capacity) {
#if SKARN_HAS_JIT && defined(_WIN32)
        base_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, capacity, MEM_RESERVE, PAGE_READWRITE));
#elif SKARN_HAS_JIT
        void* const p = mmap(nullptr, capacity, PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        base_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
        capacity_ = base_ ? capacity : 0;
        return base_ != nullptr;
    }

    [[nodiscard]] size_t size() const { return used_; }
    [[nodiscard]] bool   fits(size_t bytes) const { return bytes + ALIGN <= capacity_ - used_; }

    // Copy the code, which was made for base() + size(). False = the area can no longer be
    // relied on, the code already in it included.
    [[nodiscard]] bool append(const std::vector<uint8_t>& code) {
        assert(fits(code.size()));
        const size_t end = used_ + code.size();
#if SKARN_HAS_JIT && defined(_WIN32)
        if (end > committed_) {
            const size_t want = (std::min)(capacity_, (end + STEP - 1) & ~(STEP - 1));
            if (!VirtualAlloc(base_ + committed_, want - committed_, MEM_COMMIT, PAGE_READWRITE)) return false;
            committed_ = want;
        }
        DWORD old = 0;                      // the first page may hold earlier code
        if (!VirtualProtect(base_ + used_, code.size(), PAGE_READWRITE, &old)) return false;
        std::memcpy(base_ + used_, code.data(), code.size());
        if (!VirtualProtect(base_ + used_, code.size(), PAGE_EXECUTE_READ, &old)) return false;
        FlushInstructionCache(GetCurrentProcess(), base_ + used_, code.size());
#elif SKARN_HAS_JIT
        pthread_jit_write_protect_np(0);    // this thread writes ...
        std::memcpy(base_ + used_, code.data(), code.size());
        pthread_jit_write_protect_np(1);    // ... and executes again
        sys_icache_invalidate(base_ + used_, code.size());
#endif
        used_ = (end + ALIGN - 1) & ~(ALIGN - 1);
        return true;
    }

    // Tell the system about the one routine that moves the stack pointer; offsets from base().
    [[nodiscard]] bool register_unwind(const UnwindRange& unwind) {
#if SKARN_HAS_JIT && defined(_WIN32)
        unwind_.BeginAddress = static_cast<DWORD>(unwind.begin);
        unwind_.EndAddress   = static_cast<DWORD>(unwind.end);
        unwind_.UnwindData   = static_cast<DWORD>(unwind.info);
        registered_ = RtlAddFunctionTable(&unwind_, 1, reinterpret_cast<DWORD64>(base_)) != 0;
        return registered_;
#else
        (void)unwind;                       // a fault leaves by siglongjmp, no exception passes
        return true;
#endif
    }

    ~CodeMemory() {
#if SKARN_HAS_JIT && defined(_WIN32)
        if (registered_) RtlDeleteFunctionTable(&unwind_);
        if (base_) VirtualFree(base_, 0, MEM_RELEASE);
#elif SKARN_HAS_JIT
        if (base_) munmap(base_, capacity_);
#endif
    }

private:
    static constexpr size_t ALIGN = 16, STEP = 64 * 1024;

    uint8_t* base_     = nullptr;
    size_t   capacity_ = 0, used_ = 0;
#if SKARN_HAS_JIT && defined(_WIN32)
    RUNTIME_FUNCTION unwind_{};             // the system keeps its address
    bool             registered_ = false;
    size_t           committed_  = 0;
#endif
};

} // namespace vm_jit
