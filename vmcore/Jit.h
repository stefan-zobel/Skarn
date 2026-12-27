#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <unordered_map>
#include <vector>

#include "Platform.h"
#include "Context.h"
#include "Execute.h"        // JitMode, JitStats, SKARN_HAS_JIT
#include "FunctionTable.h"
#include "Heap.h"
#include "Instruction.h"
#include "JitMemory.h"     // CodeMemory
#include "NativeRegistry.h"
#include "Opcodes.h"
#include "TypeUniverse.h"
#include "Value.h"
#include "VM.h"
#include "VM_Resources.h"
#if defined(__aarch64__)
#  include "A64Emitter.h"
#else
#  include "X64Emitter.h"
#endif
#include "opcodes/op_bytes.h" // BYTES_SLOT_*
#include "opcodes/op_map.h"   // MAP_SLOT_*, map_find, map_try_set, map_next
#include "opcodes/op_vec.h"   // VEC_SLOT_*

// =============================================================================
// Jit.h -- a baseline translator to machine code: one fixed template per opcode.
// EXPERIMENTAL, for Windows x64 and macOS arm64, off unless set_jit_mode() asks for it.
//
// The templates are the same on both machines. They are written in the operations and the
// register roles of JitOps.h, which X64Emitter.h and A64Emitter.h encode.
//
// THREE RULES carry the design:
//
//  1. EVERY VALUE STAYS IN THE REGISTER WINDOW. A template loads its operands from the
//     window and stores its result back, and CALL / RET write the return, frame-size and
//     closure stacks exactly as the interpreter does. The collector therefore finds every
//     root where it always did; generated code needs no stack maps.
//
//  2. GENERATED CODE CALLS C++ ONLY WHERE NOTHING CAN GO WRONG. Whatever a template cannot do
//     is a SIDE EXIT: it hands the cursors and the instruction index back, and the interpreter
//     executes exactly that instruction. That covers an unsupported opcode, an operand of an
//     unexpected type, every fault (so the interpreter raises its ordinary located one), a
//     stack that must grow and a heap that is full. NEW_STRUCT does allocate, but only by moving
//     the bump cursor when the object fits. What it does call are the map helpers (MapCall):
//     noexcept functions that neither allocate nor raise and that answer "the interpreter must
//     do it" instead. Hence no safepoint and no C++ exception ever has a generated frame below
//     it.
//
//  3. A HARDWARE FAULT INSIDE GENERATED CODE STILL REACHES run_switch. On Windows that is its
//     __try: generated code is a LEAF, using volatile registers only and never moving rsp, and
//     Windows unwinds a function without unwind data as a leaf whose return address is at
//     [rsp]. The one exception is the call thunk (emit_call_thunk), through which every call to
//     C++ passes; it moves rsp and is therefore the one routine with registered unwind data.
//     On macOS a fault is a signal and leaves by siglongjmp, which unwinds nothing. There
//     generated code keeps its return address in an ordinary frame record.
//
// HOW CONTROL GETS IN. execute() runs a private copy of the bytecode. At certain instructions
// that copy holds JIT_ENTRY_OPCODE instead of the original word, which is kept in `original`; the
// interpreter then calls run(). After a side exit it executes the ORIGINAL word at the exit
// index, never the patched one, so every round trip makes progress. A function may hold
// instructions that have no template: the interpreter executes those and enters again behind them.
//
// WHEN A FUNCTION IS TRANSLATED. At first only function starts and loop heads are patched, and
// run() merely counts. A function that was passed often enough (Tuning::hot) is translated and
// entered on the spot, in the middle of a loop too: all its values are in the window already.
// Its code is appended to what exists. A transfer to an instruction without code goes through the
// table native_, whose default is the COLD EXIT; that is why register A holds the bytecode
// address of the target at every jump through that table.
//
// WHEN AN ENTRY IS TAKEN BACK. A switch between the engines costs as much as interpreting about
// five instructions (WORTHWHILE), so an entry behind which generated code leaves again sooner
// makes a program slower. An entry used often is therefore examined: its function runs for a while in a
// COUNTING version, which takes every instruction off a budget and leaves when that is used up.
// If the entry's runs were too short on average its original word comes back. Nothing else
// happens to the code, which other generated code may still reach. The verdict depends on the
// program alone, never on a clock, so runs are repeatable and all platforms agree.
//
// DOUBLES need no type check of their own. Every Value that is not a Double has the bit
// pattern of a NaN, so an operand of another type makes a result or a comparison unordered,
// just as a NaN does -- and all of that is one side exit. It is needed for a NaN result
// anyway: the processor's own NaN may have the bits of another type (x86's has those of an
// Int), and only the interpreter's Value::fromDouble makes it the canonical one.
//
// Register use: the roles are listed in JitOps.h. A template may use Tag as a third scratch
// register if it restores it (a side exit need not). The current frame size is known statically
// (every instruction belongs to one function), and the frame-size and closure cursors follow
// from the depth.
// =============================================================================
namespace vm_jit {

// Not an opcode of the ISA: it exists only in execute()'s private code copy. It is absent
// from OpList and is never written to a bytecode container.
inline constexpr uint8_t JIT_ENTRY_OPCODE = 0xFF;

consteval bool entry_opcode_is_free() {
    for (const OpEntry& e : OpList) if (static_cast<uint8_t>(e.id) == JIT_ENTRY_OPCODE) return false;
    return true;
}
static_assert(entry_opcode_is_free(), "JIT_ENTRY_OPCODE collides with a real opcode");

// What generated code reads and writes besides the VM's stacks. Offsets are baked into the code.
struct JitState {
    Value*         window          = nullptr;   // cursors: in on entry, out on exit
    ReturnFrame*   rsp             = nullptr;
    uint64_t       depth           = 0;         // rsp - ret_stack_base
    Value*         window_limit    = nullptr;   // a callee window at or above this must grow first
    ReturnFrame*   rsp_limit       = nullptr;   // likewise for the return stack
    uint8_t*       frame_size_base = nullptr;
    Value*         closure_base    = nullptr;
    Value*         current_closure = nullptr;   // &VM::current_closure
    uint64_t       return_table    = 0;         // native table - 2 * code_base, see RET
    std::byte**    heap_cursor     = nullptr;   // Heap::bump_access
    const std::byte* heap_limit    = nullptr;
    Value          undefined;                   // the mark of an empty map slot
    uint64_t*      objects_alloced = nullptr;
    uint64_t*      bytes_alloced   = nullptr;
    int64_t        budget          = 0;         // of the counting version, see run_counted()
};

// The numbers behind the two decisions described above.
struct Tuning {
    uint32_t hot;           // translate a function after this many passes
    uint32_t first_check;   // examine an entry after this many uses; 0 = never
    uint32_t runs;          // ... over this many runs
};
// ... and keep it if they average this many instructions.
inline constexpr int32_t WORTHWHILE = 5;
constexpr Tuning tuning_for(JitMode mode) {
    switch (mode) {
    case JitMode::Eager:  return { 1, 8, 4 };
    case JitMode::Stress: return { 1, 0, 0 };
    default:              return { 200, 2048, 64 };
    }
}

// The map opcodes as functions that generated code may call: `w` is the register window, `raw`
// the instruction word. False = nothing was done, the interpreter must execute the instruction
// (a wrong receiver or key, a missing key that is a fault, a map that must grow).
using MapCall = bool (*)(Value* w, uint32_t raw) noexcept;

[[nodiscard]] inline GcObject* map_receiver(Value v) noexcept {
    if (!v.isPtr()) return nullptr;
    GcObject* const o = GcObject::from_slots(v.asPtr());
    return o->kind == GcObject::KIND_MAP ? o : nullptr;
}
template <OpCode Op>
bool map_call(Value* w, uint32_t raw) noexcept {
    const Instruction in  = Instruction::from_raw(raw);
    GcObject* const   map = map_receiver(w[in.r6.ra]);
    const Value       key = w[in.r6.rb];
    if (!map) return false;
    if constexpr (Op == OpCode::MAP_ITER_NEXT) {
        w[in.r6.rd] = Value::fromSigned48(map_next(map, key.asSigned48()));
        return true;
    } else {
        if (!map_key_valid(key)) return false;
        if constexpr (Op == OpCode::MAP_GET) {
            w[in.r6.rd] = map_get(map, key);
        } else if constexpr (Op == OpCode::MAP_GET_OR_TRAP) {
            const Value* const pair = map_find(map, key);
            if (!pair) return false;
            w[in.r6.rd] = pair[1];
        } else if constexpr (Op == OpCode::MAP_HAS) {
            w[in.r6.rd] = Value::fromBool(map_has(map, key));
        } else if constexpr (Op == OpCode::MAP_DELETE) {
            w[in.r6.rd] = Value::fromBool(map_delete(map, key));
        } else {
            static_assert(Op == OpCode::MAP_SET);
            if (!map_try_set(map, key, w[in.r6.rd])) return false;
        }
        return true;
    }
}
[[nodiscard]] inline MapCall map_call_for(OpCode o) noexcept {
    switch (o) {
    case OpCode::MAP_GET:         return &map_call<OpCode::MAP_GET>;
    case OpCode::MAP_GET_OR_TRAP: return &map_call<OpCode::MAP_GET_OR_TRAP>;
    case OpCode::MAP_HAS:         return &map_call<OpCode::MAP_HAS>;
    case OpCode::MAP_SET:         return &map_call<OpCode::MAP_SET>;
    case OpCode::MAP_DELETE:      return &map_call<OpCode::MAP_DELETE>;
    case OpCode::MAP_ITER_NEXT:   return &map_call<OpCode::MAP_ITER_NEXT>;
    default:                      return nullptr;
    }
}

inline std::atomic<uint8_t>  g_mode{ static_cast<uint8_t>(JitMode::Off) };
inline std::atomic<uint64_t> g_programs{ 0 }, g_translated{ 0 }, g_instructions{ 0 },
                             g_entry_points{ 0 }, g_code_bytes{ 0 }, g_translate_ns{ 0 }, g_entries{ 0 },
                             g_functions{ 0 }, g_checks{ 0 }, g_removed{ 0 };
inline std::atomic<size_t>   g_code_capacity{ 0 };     // for tests: 0 = by the program's size
inline std::atomic<uint64_t> g_exits[256]{};

// The natives with a template of their own. The program's native table must hold exactly these
// functions for the template to be used.
struct InlineNatives { NativeFunc sqrt = nullptr, abs = nullptr; };

class JitCode {
public:
    JitState              state;
    std::vector<uint32_t> original;    // the unpatched program, plus the HALT padding
    std::vector<uint8_t>  frame_of;    // instruction index -> its function's frame size
    uint64_t              entries = 0;

    // Prepare `padded` (the program plus its HALT padding) for translation: patch the places where
    // passes are counted into it. Returns null when nothing can be translated, and then changes nothing.
    static std::unique_ptr<JitCode> build(std::vector<uint32_t>& padded, size_t program_size,
                                          uint8_t top_frame_size, VM& vm, VM_Resources& res,
                                          JitMode mode, InlineNatives natives) {
        if (!SKARN_HAS_JIT || mode == JitMode::Off || !vm.fn_table) return nullptr;
        for (size_t f = 0; f < vm.fn_table_size; ++f)
            if (vm.fn_table[f].code_offset >= program_size) return nullptr;
        if (!CodeMemory::cpu_supported()) return nullptr;
        const Timer timer;
        std::unique_ptr<JitCode> jc(new JitCode(padded, program_size, top_frame_size, vm, res, natives));
        for (size_t f = 0; f < vm.fn_table_size; ++f)     // two functions at one place
            if (jc->frame_of[vm.fn_table[f].code_offset] != vm.fn_table[f].frame_size) return nullptr;
        jc->tuning_      = tuning_for(mode);
        jc->single_step_ = mode == JitMode::Stress;
        for (size_t i = 0; i < program_size; ++i) {
            if (i == 0 || jc->is_fn_start_[i]) padded[i] = JIT_ENTRY_OPCODE;
            const uint32_t head = jc->branch_target(i);
            if (head != NONE && head <= i) padded[head] = JIT_ENTRY_OPCODE;
        }
        return jc;
    }

    ~JitCode() {
        g_entries += entries;
        for (size_t o = 0; o < 256; ++o) if (exits_[o]) g_exits[o] += exits_[o];
    }
    JitCode(const JitCode&)            = delete;
    JitCode& operator=(const JitCode&) = delete;

    // The interpreter met a patched word at `index` and has set state.window / rsp / depth. Count,
    // translate or run generated code until that hands control back, whichever is due. Returns
    // the index of the instruction to interpret next.
    uint32_t run(uint32_t index) {
        if (!translated_[index] && !warm_up(index)) return index;
        for (;;) {
            if (--count_[index] == 0) {
                start_check(index);
                if (!translated_[index]) return index;        // it ended in give_up()
            }
            index = checking_ ? run_counted(index) : enter(index);
            // Generated code left for a function that has none yet. The interpreter will execute
            // the original word there and not come by here, so this pass must be counted now.
            if (translated_[index] || padded_[index] != JIT_ENTRY_OPCODE || !warm_up(index)) return index;
        }
    }

    // Kept equal to the interpreter's own margin (asserted in Interpreter.h).
    static constexpr int WINDOW_MARGIN = 512;

private:
    // Adds its lifetime to the time spent on translation.
    struct Timer {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~Timer() {
            g_translate_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - t0).count());
        }
    };

    using EntryFn = uint32_t (*)(JitState*, const void*);
#if defined(__aarch64__)
    using Emitter = A64Emitter;
#else
    using Emitter = X64Emitter;
#endif
    using Reg     = Emitter::Reg;
    using Fp      = Emitter::Fp;
    using Label   = Emitter::Label;

    static constexpr uint32_t NONE = 0xFFFFFFFFu;

    // The interpreter enters generated code only where at least this many instructions follow
    // before the next one without a template; a switch between the engines costs about as much
    // as interpreting a few.
    static constexpr uint32_t MIN_RUN = 4;
    // What a call or a return takes off the budget: enough to make the run worthwhile, because
    // taking its entry back would save no switch, only move it to the other function.
    static constexpr int32_t  TRANSFER_COST = WORTHWHILE;
    // While one entry is examined, how far a run from another may go, and how many there may be.
    static constexpr int64_t  OTHER_BUDGET = 4096;
    static constexpr uint32_t OTHER_RUNS   = 1024;
    static constexpr uint32_t MAX_INLINE_FIELDS = 64;      // NEW_STRUCT clears them one by one
    static constexpr uint32_t MAX_INLINE_BYTES  = 1024;    // likewise BYTES_NEW_CAP, in words

    size_t                   n_;             // program size without the padding
    uint32_t*                padded_;        // the program as the interpreter sees it
    const uint8_t*           code_base_;     // bytecode origin, for the return addresses CALL stores
    const VM&                vm_;
    VM_Resources&            res_;
    InlineNatives            natives_;
    std::vector<uint32_t>    region_of_;     // instruction index -> first index of its function
    std::vector<uint8_t>     is_fn_start_;
    std::vector<uint8_t>     translated_;    // has code of its own; all 0 in a function not yet translated
    std::vector<uint32_t>    count_;         // by function start: passes so far. Once translated, by entry:
    std::vector<uint8_t>     round_;         //   uses left until the next check, and the checks it passed
    std::vector<const void*> native_;        // instruction index -> native address, or the cold exit
    std::vector<const void*> fn_native_;     // the same by function id; its address is in the code
    uint64_t                 exits_[256]{};  // side exits by the opcode handed back
    Emitter                  em_;
    uint32_t                 first_ = 0, last_ = 0;    // the function being translated: [first_, last_)
    std::vector<Label>       body_, exit_;             // by index - first_
    std::vector<uint8_t>     exit_used_;
    std::vector<std::function<void()>> out_of_line_;   // the rarer paths, emitted behind all bodies
    Tuning                   tuning_{};
    bool                     single_step_ = false;   // Stress: leave after every instruction
    bool                     counting_    = false;   // emit the counting version
    Label                    common_exit_ = 0, call_thunk_ = 0;     // in the shared part, see begin_code()
    size_t                   common_exit_at_ = 0, call_thunk_at_ = 0;
    const void*              cold_exit_ = nullptr;
    CodeMemory               code_;

    // The examination of an entry. `other_code_` is what native_ held for its function before.
    struct Check { uint32_t entry = 0, first = 0, runs = 0, others = 0; int64_t left = 0; };
    bool                     checking_ = false;
    Check                    check_;
    std::vector<const void*> other_code_;
    std::unordered_map<uint32_t, std::vector<const void*>> counting_code_;   // by function start, once made

    JitCode(std::vector<uint32_t>& padded, size_t program_size, uint8_t top_frame_size,
            VM& vm, VM_Resources& res, InlineNatives natives)
        : original(padded), n_(program_size), padded_(padded.data()),
          code_base_(reinterpret_cast<const uint8_t*>(padded.data())), vm_(vm), res_(res), natives_(natives) {
        state.frame_size_base = res.get_frame_size_base();
        state.closure_base    = res.get_closure_base();
        state.current_closure = &vm.current_closure;
        if (vm.heap) {
            const Heap::BumpAccess bump = vm.heap->bump_access();
            state.heap_cursor     = bump.cursor;
            state.objects_alloced = bump.objects_alloced;
            state.bytes_alloced   = bump.bytes_alloced;
        }
        fn_native_.resize(vm.fn_table_size);

        // Functions are laid out contiguously behind the top-level code, so an instruction
        // belongs to the function that starts closest at or before it.
        const size_t total = padded.size();
        frame_of.assign(total, top_frame_size);
        region_of_.assign(total, 0);
        is_fn_start_.assign(total, 0);
        for (size_t f = 0; f < vm.fn_table_size; ++f) {
            const uint32_t at = vm.fn_table[f].code_offset;
            if (at >= n_) continue;
            is_fn_start_[at] = 1;
            frame_of[at]     = vm.fn_table[f].frame_size;
        }
        for (size_t i = 1; i < total; ++i) {
            if (is_fn_start_[i]) { region_of_[i] = static_cast<uint32_t>(i); continue; }
            region_of_[i] = region_of_[i - 1];
            frame_of[i]   = frame_of[i - 1];
        }
        translated_.assign(total, 0);
        count_.assign(total, 0);
        round_.assign(total, 0);
    }

    // Run generated code from `index` until it hands control back.
    uint32_t enter(uint32_t index) {
        ++entries;
        // The committed ends move only when the interpreter grows a stack, i.e. between runs.
        state.window_limit = res_.reg_committed_end() - WINDOW_MARGIN;
        state.rsp_limit    = res_.ret_committed_end() - 1;
        if (vm_.heap) state.heap_limit = vm_.heap->bump_limit();       // likewise
        const uint32_t at = reinterpret_cast<EntryFn>(const_cast<uint8_t*>(code_.base()))(&state, native_[index]);
        ++exits_[original[at] & 0xFFu];
        return at;
    }

    // ---- when to translate ----

    // Count a pass through `index`, whose function has no code yet. Returns whether to enter it now.
    SKARN_NOINLINE bool warm_up(uint32_t index) noexcept {
        const uint32_t first = region_of_[index];
        if (++count_[first] < tuning_.hot) return false;
        const Timer timer;
        try {
            translate_function(first);
        } catch (const std::bad_alloc&) {
            give_up();
        }
        return translated_[index] && padded_[index] == JIT_ENTRY_OPCODE;
    }

    // Interpret from now on. Nothing is left that would call run().
    void give_up() noexcept {
        std::copy(original.begin(), original.end(), padded_);
        std::fill(translated_.begin(), translated_.end(), uint8_t{ 0 });
        checking_ = false;
    }

    void set_function(uint32_t first) {
        first_ = first;
        last_  = first + 1;
        while (last_ < n_ && !is_fn_start_[last_]) ++last_;
    }

    void translate_function(uint32_t first) {
        set_function(first);
        std::copy(original.begin() + first_, original.begin() + last_, padded_ + first_);
        if (!code_.base() && !begin_code()) { give_up(); return; }
        uint64_t n = 0;
        for (size_t i = first_; i < last_; ++i) n += translated_[i] = supported(i);
        if (n == 0) return;
        if (!emit_code(native_)) {
            std::fill(translated_.begin() + first_, translated_.begin() + last_, uint8_t{ 0 });
            return;
        }
        update_functions();
        const std::vector<uint32_t> entry_points = select();
        for (const uint32_t i : entry_points) {
            padded_[i] = JIT_ENTRY_OPCODE;
            count_[i]  = tuning_.first_check;
        }
        g_functions    += 1;
        g_translated   += n;
        g_entry_points += entry_points.size();
    }

    // Emit code for the current function and enter its addresses into `table`. False = there is
    // no room for it, or (after give_up) no code at all any more.
    bool emit_code(std::vector<const void*>& table) {
        em_.restart(/*far_branches=*/false);
        translate();
        if (!em_.resolve()) {                             // too large for the short branches
            em_.restart(/*far_branches=*/true);
            translate();
            if (!em_.resolve()) return false;
        }
        if (!code_.fits(em_.size())) return false;
        const uint8_t* const at = code_.base() + code_.size();
        if (!code_.append(em_.code())) { give_up(); return false; }
        g_code_bytes += em_.size();
        for (size_t i = first_; i < last_; ++i)
            if (translated_[i]) table[i] = at + em_.offset_of(body_[i - first_]);
        return true;
    }

    // Let the function table follow native_ for the current function.
    void update_functions() {
        for (size_t f = 0; f < fn_native_.size(); ++f)
            if (vm_.fn_table[f].code_offset == first_ && translated_[first_]) fn_native_[f] = native_[first_];
    }

    // ---- when to take an entry back ----

    // `index` was used often. Switch its function to the counting version, unless another entry is
    // being examined: then this one's turn comes later.
    SKARN_NOINLINE void start_check(uint32_t index) noexcept {
        count_[index] = tuning_.first_check << (std::min)(round_[index], uint8_t{ 16 });
        if (checking_ || tuning_.first_check == 0) return;
        const Timer    timer;
        const uint32_t first = region_of_[index];
        set_function(first);
        try {
            auto made = counting_code_.find(first);
            if (made == counting_code_.end()) {
                std::vector<const void*> table(native_.size(), nullptr);
                counting_ = true;
                const bool ok = emit_code(table);
                counting_ = false;
                if (!ok) { count_[index] = 0; return; }       // 0 = not before 2^32 uses, i.e. never
                made = counting_code_.emplace(first, std::vector<const void*>(table.begin() + first_,
                                                                              table.begin() + last_)).first;
            }
            other_code_.assign(native_.begin() + first_, native_.begin() + last_);
            for (size_t i = first_; i < last_; ++i)
                if (translated_[i]) native_[i] = made->second[i - first_];
        } catch (const std::bad_alloc&) {
            counting_     = false;
            count_[index] = 0;
            return;
        }
        update_functions();
        check_    = { index, first, 0, 0, int64_t{ tuning_.runs } * WORTHWHILE };
        checking_ = true;
        g_checks += 1;
    }

    // Run from `index` while an entry is examined. Every run is bounded, so the slower version
    // cannot stay in use, not even if the entry in question is never met again.
    SKARN_NOINLINE uint32_t run_counted(uint32_t index) {
        const bool examined = index == check_.entry;
        const uint32_t caller = return_index();
        state.budget = examined ? check_.left : OTHER_BUDGET;
        const uint32_t at = enter(index);
        // A transfer straight to where no code is was no gain. A call may also have been made by
        // another function, which is not charged for it.
        if (!translated_[at] && (at == caller || (is_fn_start_[at] && called_by_examined())))
            state.budget += TRANSFER_COST - 1;
        const bool     used_up = state.budget <= TRANSFER_COST;
        if (examined) {
            check_.left = state.budget;
            ++check_.runs;
            if (used_up)                          end_check(/*keep=*/true);
            else if (check_.runs >= tuning_.runs) end_check(/*keep=*/false);
        } else if (used_up || ++check_.others >= OTHER_RUNS) {
            end_check(/*keep=*/true);
        }
        return at;
    }

    [[nodiscard]] bool called_by_examined() const {
        const uint32_t back = return_index();
        return back != NONE && region_of_[back - 1] == check_.first;
    }
    // Where the current function returns to, or NONE.
    [[nodiscard]] uint32_t return_index() const {
        if (state.depth == 0) return NONE;
        return static_cast<uint32_t>((reinterpret_cast<const uint8_t*>(state.rsp[-1].old_ip) - code_base_) / 4);
    }

    void end_check(bool keep) {
        set_function(check_.first);
        std::copy(other_code_.begin(), other_code_.end(), native_.begin() + first_);
        update_functions();
        checking_ = false;
        const uint32_t i = check_.entry;
        if (keep) {
            if (round_[i] < 16) ++round_[i];
            count_[i] = tuning_.first_check << round_[i];
        } else {
            padded_[i] = original[i];
            g_removed += 1;
        }
    }

    [[nodiscard]] Instruction at(size_t i) const { return Instruction::from_raw(original[i]); }
    [[nodiscard]] OpCode      op(size_t i) const { return static_cast<OpCode>(original[i] & 0xFFu); }

    // The target of a jump or branch, or NONE for any other instruction (or a wild target).
    [[nodiscard]] uint32_t branch_target(size_t i) const {
        int64_t off = 0;
        switch (op(i)) {
        case OpCode::J:       off = at(i).j.offset;  break;
        case OpCode::BT:
        case OpCode::BF:      off = at(i).b1.offset; break;
        case OpCode::BEQ_INT:
        case OpCode::BNE_INT:
        case OpCode::BLT_INT:
        case OpCode::BGE_INT:
        case OpCode::BEQ_NUM:
        case OpCode::BNE_NUM:
        case OpCode::BLT_NUM:
        case OpCode::BLE_NUM:
        case OpCode::BGT_NUM:
        case OpCode::BGE_NUM: off = at(i).b.offset;  break;
        default:              return NONE;
        }
        const int64_t t = static_cast<int64_t>(i) + 1 + off;
        return (t >= 0 && t < static_cast<int64_t>(n_)) ? static_cast<uint32_t>(t) : NONE;
    }

    // The function a direct call reaches. A far call goes through a trampoline -- a J placed
    // between two functions -- which belongs to no function, so it is followed to its end
    // here. NONE when the callee is not a known function of the declared frame size.
    [[nodiscard]] uint32_t call_target(size_t i) const {
        int64_t t = static_cast<int64_t>(i) + 1 + at(i).call.offset;
        for (int hop = 0; hop < 4; ++hop) {
            if (t < 0 || t >= static_cast<int64_t>(n_)) return NONE;
            const size_t s = static_cast<size_t>(t);
            if (is_fn_start_[s])
                return frame_of[s] == at(i).call.window_size ? static_cast<uint32_t>(s) : NONE;
            if (op(s) != OpCode::J) return NONE;
            t = t + 1 + at(s).j.offset;
        }
        return NONE;
    }

    // The NativeId a CALL_NATIVE will use, if the nearest load of its id register before it says
    // so. A guess: the template compares the register with it at run time.
    [[nodiscard]] int32_t expected_native(size_t i) const {
        const uint32_t id_reg = at(i).r6.ra;
        for (size_t k = i; k-- > region_of_[i] && i - k <= 32; )
            if (op(k) == OpCode::LOAD_CONST && at(k).c2.rd == id_reg) return at(k).c2.cnst;
        return -1;
    }

    [[nodiscard]] uint32_t field_count(size_t i) const {
        const size_t type_id = static_cast<uint16_t>(at(i).c2.cnst);
        return type_id < vm_.struct_type_count ? vm_.struct_types[type_id].field_count : NONE;
    }

    [[nodiscard]] bool supported(size_t i) const {
        switch (op(i)) {
        case OpCode::NOP:
        case OpCode::LOAD_CONST: case OpCode::LOAD_CONST_WIDE:
        case OpCode::MOV:        case OpCode::MOV_TAKE:
        case OpCode::ADD_INT:    case OpCode::SUB_INT: case OpCode::MUL_INT:
        case OpCode::DIV_INT:    case OpCode::MOD_INT:
        case OpCode::INCR:       case OpCode::DECR:
        case OpCode::SET_EQ:     case OpCode::SET_LT:  case OpCode::SET_LE:
        case OpCode::RET:
        case OpCode::AND_INT:    case OpCode::OR_INT:  case OpCode::XOR_INT:
        case OpCode::SHL_INT:    case OpCode::SHR_INT: case OpCode::USHR_INT:
        case OpCode::NEG_INT:    case OpCode::NOT_BOOL:
        case OpCode::ADD:        case OpCode::SUB:     case OpCode::MUL:
        case OpCode::DIV:        case OpCode::NEG:
        case OpCode::I2D:        case OpCode::D2I:
        case OpCode::SET_EQ_NUM: case OpCode::SET_NE_NUM: case OpCode::SET_LT_NUM:
        case OpCode::SET_LE_NUM: case OpCode::SET_GT_NUM: case OpCode::SET_GE_NUM:
        case OpCode::GET_PROP:   case OpCode::SET_PROP:   case OpCode::GET_TYPE_ID:
        case OpCode::ARRAY_GET:  case OpCode::ARRAY_SET:  case OpCode::LEN:
        case OpCode::VEC_PUSH:   case OpCode::VEC_POP:
        case OpCode::CALL_INDIRECT:
        case OpCode::MAP_GET:    case OpCode::MAP_GET_OR_TRAP: case OpCode::MAP_HAS:
        case OpCode::MAP_SET:    case OpCode::MAP_DELETE:
        case OpCode::MAP_ITER_NEXT: case OpCode::MAP_KEY_AT:   case OpCode::MAP_VAL_AT:
            return true;
        case OpCode::VEC_NEW:    case OpCode::BYTES_NEW_CAP:
            return vm_.heap != nullptr;
        case OpCode::LOAD_FN:
            return static_cast<uint16_t>(at(i).c2.cnst) < vm_.fn_table_size;
        case OpCode::LOAD_STR:
            return vm_.string_pool && static_cast<uint16_t>(at(i).c2.cnst) < vm_.string_pool_size;
        case OpCode::LOAD_CONST_ARRAY:
            return vm_.const_array_pool && static_cast<uint16_t>(at(i).c2.cnst) < vm_.const_array_pool_size;
        case OpCode::NEW_STRUCT:
            return vm_.heap && field_count(i) <= MAX_INLINE_FIELDS;
        case OpCode::RESOLVE_CALL:
            return vm_.trait_table && at(i).prop_slot() < vm_.trait_method_count
                && vm_.trait_table_width > BUILTIN_COUNT;
        case OpCode::CALL_NATIVE: {
            const int32_t id = expected_native(i);
            if (!vm_.native_table || id < 0 || static_cast<size_t>(id) >= vm_.native_table_size) return false;
            const NativeFunc f = vm_.native_table[id];
            return f && ((id == NATIVE_SQRT && f == natives_.sqrt) || (id == NATIVE_FABS && f == natives_.abs));
        }
        case OpCode::LOAD_CONST_POOL:
            return vm_.const_pool && static_cast<uint16_t>(at(i).c2.cnst) < vm_.const_pool_size;
        case OpCode::J:       case OpCode::BT:      case OpCode::BF:
        case OpCode::BEQ_INT: case OpCode::BNE_INT: case OpCode::BLT_INT: case OpCode::BGE_INT:
        case OpCode::BEQ_NUM: case OpCode::BNE_NUM: case OpCode::BLT_NUM:
        case OpCode::BLE_NUM: case OpCode::BGT_NUM: case OpCode::BGE_NUM: {
            // A jump out of its function is a trampoline, whose frame size is not static.
            const uint32_t t = branch_target(i);
            return t != NONE && region_of_[t] == region_of_[i];
        }
        case OpCode::CALL:
        case OpCode::TCO_CALL:
            return call_target(i) != NONE;
        default:
            return false;
        }
    }

    // Where the interpreter may enter the current function.
    [[nodiscard]] std::vector<uint32_t> select() const {
        std::vector<uint8_t> entry(last_ - first_, 0);
        if (single_step_) {                         // at every instruction
            std::copy(translated_.begin() + first_, translated_.begin() + last_, entry.begin());
        } else {
            // Where interpreted code may find generated code ahead: the function's start, a loop's
            // head, behind an instruction it had to execute itself, and where a call returns to.
            for (size_t i = first_; i < last_; ++i) {
                if (i == first_ || !translated_[i - 1] || is_call(i - 1)) entry[i - first_] = 1;
                const uint32_t head = branch_target(i);
                if (head != NONE && head <= i && head >= first_) entry[head - first_] = 1;
            }
            // How many instructions run from i before one without a template. An instruction that
            // leaves for elsewhere counts as a long run: what follows is generated code too.
            uint32_t run = 0;
            for (size_t i = last_; i-- > first_; ) {
                const bool leaves = is_call(i) || op(i) == OpCode::J || op(i) == OpCode::RET;
                run = !translated_[i] ? 0 : leaves ? MIN_RUN : (std::min)(run + 1, MIN_RUN);
                if (run < MIN_RUN) entry[i - first_] = 0;
            }
        }
        std::vector<uint32_t> entry_points;
        for (uint32_t i = first_; i < last_; ++i)
            if (entry[i - first_]) entry_points.push_back(i);
        return entry_points;
    }

    [[nodiscard]] bool is_call(size_t i) const {
        switch (op(i)) {
        case OpCode::CALL: case OpCode::TCO_CALL: case OpCode::RESOLVE_CALL: case OpCode::CALL_INDIRECT:
            return true;
        default:
            return false;
        }
    }

    // ---- code generation ----------------------------------------------------

    static uint64_t bits(Value v) { return std::bit_cast<uint64_t>(v); }
    static int32_t  slot(uint32_t r) { return static_cast<int32_t>(r * sizeof(Value)); }

    void load(Reg r, uint32_t vreg)  { em_.load(r, Reg::Window, slot(vreg)); }
    void store(uint32_t vreg, Reg r) { em_.store(Reg::Window, slot(vreg), r); }

    #define JIT_STATE(field) static_cast<int32_t>(offsetof(JitState, field))

    // The header fields as seen from the payload address, which is what a pointer Value holds.
    static constexpr int32_t KIND = static_cast<int32_t>(offsetof(GcObject, kind)) - 8;
    static constexpr int32_t SIZE = static_cast<int32_t>(offsetof(GcObject, size)) - 8;
    static constexpr int32_t PAD  = static_cast<int32_t>(offsetof(GcObject, _pad)) - 8;   // a struct's type id, a closure's function id
    static_assert(sizeof(GcObject) == 8);

    static uint64_t pointer_tag() { return bits(Value::fromPtr(nullptr)); }
    void restore_int_tag()        { em_.mov_imm64(Reg::Tag, bits(Value::fromSigned48(0))); }
    void sign_extend(Reg r)       { em_.sign48(r); }

    // A = the payload address of the heap object in vreg; to `other` if it holds no pointer.
    void object(uint32_t vreg, Label other) {
        load(Reg::A, vreg);
        em_.mov_imm64(Reg::B, pointer_tag());
        em_.alu(Alu::Xor, Reg::A, Reg::B);            // a pointer's tag cancels out ...
        em_.mov(Reg::B, Reg::A);
        em_.shift(Shift::Shr, Reg::B, 48);                // ... any other leaves a bit up there
        em_.jump_if_not_zero(Reg::B, other);
    }
    void require_kind(uint8_t kind, Label other) {
        em_.cmp_byte_mem(Reg::A, KIND, kind);
        em_.jcc(Cond::NE, other);
    }

    // A = element address base, B = the index, for the array or vector in `coll`. Any other
    // receiver and any index out of bounds goes back to the interpreter.
    void element(size_t i, uint32_t coll, uint32_t index, Label other) {
        const Label vec = em_.new_label(), check = em_.new_label();
        object(coll, side_exit(i));
        load(Reg::B, index);
        sign_extend(Reg::B);
        em_.cmp_byte_mem(Reg::A, KIND, GcObject::KIND_ARRAY);
        em_.jcc(Cond::NE, vec);
        em_.load32(Reg::Tag, Reg::A, SIZE);
        em_.shift(Shift::Shr, Reg::Tag, 3);               // bytes -> slots
        em_.jmp(check);
        em_.bind(vec);
        require_kind(GcObject::KIND_VEC, other);
        em_.load(Reg::Tag, Reg::A, slot(VEC_SLOT_COUNT));
        sign_extend(Reg::Tag);
        em_.load(Reg::A, Reg::A, slot(VEC_SLOT_BACKING));
        em_.low48(Reg::A);
        em_.bind(check);
        em_.alu(Alu::Cmp, Reg::B, Reg::Tag);            // unsigned: a negative index fails too
        em_.jcc(Cond::AE, side_exit(i));
    }

    // For ARRAY_GET and ARRAY_SET on a byte buffer, where element() went to `other`: A = its
    // header and B = the index. Leaves A = the address of the byte.
    void byte_element(size_t i) {
        require_kind(GcObject::KIND_BYTES, side_exit(i));
        em_.load(Reg::Tag, Reg::A, slot(BYTES_SLOT_COUNT));
        sign_extend(Reg::Tag);
        em_.alu(Alu::Cmp, Reg::B, Reg::Tag);            // before the backing is followed
        em_.jcc(Cond::AE, side_exit(i));
        em_.load(Reg::A, Reg::A, slot(BYTES_SLOT_BACKING));
        em_.low48(Reg::A);
        em_.alu(Alu::Add, Reg::A, Reg::B);
    }

    // For the byte buffer whose header is in A: B = its count, Tag = its bytes. The flags
    // tell whether the count is zero.
    void byte_buffer(size_t i) {
        require_kind(GcObject::KIND_BYTES, side_exit(i));
        em_.load(Reg::Tag, Reg::A, slot(BYTES_SLOT_BACKING));
        em_.low48(Reg::Tag);
        em_.load(Reg::B, Reg::A, slot(BYTES_SLOT_COUNT));
        em_.low48(Reg::B);
    }

    // rd = the byte in A as an Int.
    void store_byte_value(uint32_t rd) {
        restore_int_tag();
        em_.alu(Alu::Or, Reg::A, Reg::Tag);
        store(rd, Reg::A);
    }

    // For the vector in `vreg`: A = its header, B = its count in bytes, Tag = its elements.
    // The flags tell whether the count is zero. Any other object goes to `other`.
    void vector(size_t i, uint32_t vreg, Label other) {
        object(vreg, side_exit(i));
        require_kind(GcObject::KIND_VEC, other);
        em_.load(Reg::Tag, Reg::A, slot(VEC_SLOT_BACKING));
        em_.low48(Reg::Tag);
        em_.load(Reg::B, Reg::A, slot(VEC_SLOT_COUNT));
        em_.shift(Shift::Shl, Reg::B, 16);              // strips the tag ...
        em_.shift(Shift::Shr, Reg::B, 13);              // ... and leaves eight times the count
    }

    static uint64_t header(uint8_t kind, uint32_t size, uint16_t pad = 0) {
        GcObject head{};
        head.size  = size;
        head.color = GcObject::WHITE;
        head.kind  = kind;
        head._pad  = pad;
        return std::bit_cast<uint64_t>(head);
    }

    // Take `total` bytes for `objects` objects from the heap: A = where they start. A full
    // heap goes back to the interpreter, which collects.
    void reserve(size_t i, int32_t total, int32_t objects) {
        em_.load(Reg::B, Reg::State, JIT_STATE(heap_cursor));
        em_.load(Reg::A, Reg::B, 0);
        em_.lea(Reg::Tag, Reg::A, total);
        em_.alu_mem(Alu::Cmp, Reg::Tag, Reg::State, JIT_STATE(heap_limit));
        em_.jcc(Cond::A, side_exit(i));
        em_.store(Reg::B, 0, Reg::Tag);
        em_.load(Reg::B, Reg::State, JIT_STATE(objects_alloced));
        em_.add_mem_imm(Reg::B, 0, objects);
        em_.load(Reg::B, Reg::State, JIT_STATE(bytes_alloced));
        em_.add_mem_imm(Reg::B, 0, total);
    }

    // A = the start of a growable buffer's two objects, its header and right behind it the
    // backing, which is complete. Fill in the header, count 0, and leave the buffer in rd.
    static constexpr int32_t BUFFER_HEADER = static_cast<int32_t>(sizeof(GcObject) + VEC_HDR_SLOTS * sizeof(Value));
    void buffer_header(uint8_t kind, uint32_t rd) {
        static_assert(VEC_HDR_SLOTS == BYTES_HDR_SLOTS && VEC_SLOT_BACKING == BYTES_SLOT_BACKING);
        em_.mov_imm64(Reg::Tag, header(kind, VEC_HDR_SLOTS * sizeof(Value)));
        em_.store(Reg::A, 0, Reg::Tag);
        em_.alu_imm(Alu::Add, Reg::A, sizeof(GcObject));
        em_.mov_imm64(Reg::Tag, pointer_tag());
        em_.lea(Reg::B, Reg::A, BUFFER_HEADER);
        em_.alu(Alu::Or, Reg::B, Reg::Tag);
        em_.store(Reg::A, slot(VEC_SLOT_BACKING), Reg::B);
        em_.mov(Reg::B, Reg::Tag);
        restore_int_tag();
        em_.store(Reg::A, slot(VEC_SLOT_COUNT), Reg::Tag);
        em_.alu(Alu::Or, Reg::A, Reg::B);
        store(rd, Reg::A);
    }

    // F0 is a finished result that may be -0.0, which Value::fromDouble makes 0.0.
    void normalize_zero() { em_.fp(FpOp::Add, Fp::F0, Fp::Zero); }
    void store_double(size_t i, uint32_t rd) {
        em_.fcmp(Fp::F0, Fp::F0);
        em_.jcc(Cond::P, side_exit(i));                   // a NaN, or an operand was no Double
        em_.store_fp(Reg::Window, slot(rd), Fp::F0);
    }

    // A holds a result whose low 48 bits are right: box it as an Int (this is the wrap).
    void box_int() {
        em_.low48(Reg::A);
        em_.alu(Alu::Or, Reg::A, Reg::Tag);
    }

    // Compare two Ints: shifting the tag out leaves the sign in bit 63, so the order holds.
    void compare(uint32_t a, uint32_t b) {
        load(Reg::A, a);
        load(Reg::B, b);
        em_.shift(Shift::Shl, Reg::A, 16);
        em_.shift(Shift::Shl, Reg::B, 16);
        em_.alu(Alu::Cmp, Reg::A, Reg::B);
    }

    // For an instruction of the current function, or the one right behind it.
    Label side_exit(size_t i) { exit_used_[i - first_] = 1; return exit_[i - first_]; }
    Label native(size_t i)    { return translated_[i] ? body_[i - first_] : side_exit(i); }

    // Go to the start of a function. The address of one that has code is final and can be put
    // into the jump, except while its counting version is in use.
    void jump_to_start(uint32_t target) {
        if (target == first_) { em_.jmp(native(target)); return; }
        if (translated_[target] && !(checking_ && check_.first == target)) {
            const Label there = em_.new_label();
            em_.bind_outside(there, static_cast<const uint8_t*>(native_[target]) - (code_.base() + code_.size()));
            em_.jmp(there);
            return;
        }
        em_.mov_imm64(Reg::A, reinterpret_cast<uint64_t>(code_base_ + 4 * size_t{ target }));
        jump_to_bytecode();
    }
    // Go to the code of the instruction whose bytecode address is in A. That address is
    // code_base + 4 * index and the table holds 8 bytes per index, so with return_table =
    // table - 2 * code_base the entry sits at return_table + 2 * A.
    void jump_to_bytecode() {
        em_.load(Reg::B, Reg::State, JIT_STATE(return_table));
        em_.jmp_table(Reg::B, Reg::A);
    }

    void clear_slots(uint32_t from, uint32_t to) {
        if (from >= to) return;
        uint32_t r = from;
        for (; r + 2 <= to; r += 2) em_.store_fp2(Reg::Window, slot(r), Fp::Undef);
        if (r < to) em_.store_fp(Reg::Window, slot(r), Fp::Undef);
    }

    // What all generated code shares: the way in, the ways out and the call to C++. Made when the
    // first function is translated, so a program without a hot one has no executable memory.
    bool begin_code() {
        const size_t limit = g_code_capacity;
        const size_t size  = limit ? limit : (std::min)((std::max)(n_ * 256, size_t{ 1 } << 20), size_t{ 64 } << 20);
        if (!code_.reserve(size)) return false;
        em_.restart(/*far_branches=*/false);
        common_exit_ = em_.new_label();
        call_thunk_  = em_.new_label();
        const Label cold_exit = em_.new_label(), thunk_end = em_.new_label(), unwind_info = em_.new_label();

        em_.enter();                     // uint32_t (JitState*, const void* target): State, and A = target
        em_.load(Reg::Window, Reg::State, JIT_STATE(window));
        em_.load(Reg::Frames,  Reg::State, JIT_STATE(rsp));
        em_.load(Reg::Depth,  Reg::State, JIT_STATE(depth));
        load_constants();
        em_.jmp_reg(Reg::A);

        em_.bind(cold_exit);             // A = the bytecode address of an instruction without code
        em_.mov_imm64(Reg::B, reinterpret_cast<uint64_t>(code_base_));
        em_.alu(Alu::Sub, Reg::A, Reg::B);
        em_.shift(Shift::Shr, Reg::A, 2);
        em_.bind(common_exit_);          // A = the index to go on at
        em_.store(Reg::State, JIT_STATE(window), Reg::Window);
        em_.store(Reg::State, JIT_STATE(rsp),    Reg::Frames);
        em_.store(Reg::State, JIT_STATE(depth),  Reg::Depth);
        em_.leave();                     // returning A

        emit_call_thunk();
        em_.bind(thunk_end);
        em_.unwind_info(unwind_info);

        // A jump by function number does not know the bytecode address: one stub per function does.
        std::vector<Label> stubs(fn_native_.size());
        for (size_t f = 0; f < stubs.size(); ++f) {
            stubs[f] = em_.new_label();
            em_.bind(stubs[f]);
            em_.mov_a_imm32(vm_.fn_table[f].code_offset);
            em_.jmp(common_exit_);
        }
        if (!em_.resolve() || !code_.fits(em_.size()) || !code_.append(em_.code())) return false;
        if (!code_.register_unwind({ em_.offset_of(call_thunk_), em_.offset_of(thunk_end),
                                     em_.offset_of(unwind_info) })) return false;
        common_exit_at_ = em_.offset_of(common_exit_);
        call_thunk_at_  = em_.offset_of(call_thunk_);
        cold_exit_      = code_.base() + em_.offset_of(cold_exit);
        native_.assign(original.size(), cold_exit_);
        for (size_t f = 0; f < stubs.size(); ++f) fn_native_[f] = code_.base() + em_.offset_of(stubs[f]);
        state.return_table = reinterpret_cast<uint64_t>(native_.data())
                           - 2 * reinterpret_cast<uint64_t>(code_base_);
        g_programs     += 1;
        g_instructions += n_;
        g_code_bytes   += em_.size();
        return true;
    }

    // Emit the current function, for the place where the code memory goes on.
    void translate() {
        const size_t count = last_ - first_;
        out_of_line_.clear();                                 // an attempt may have ended early
        body_.resize(count); exit_.resize(count + 1);
        exit_used_.assign(count + 1, 0);
        for (Label& l : body_) l = em_.new_label();
        for (Label& l : exit_) l = em_.new_label();
        common_exit_ = em_.new_label();
        call_thunk_  = em_.new_label();
        em_.bind_outside(common_exit_, static_cast<int64_t>(common_exit_at_) - static_cast<int64_t>(code_.size()));
        em_.bind_outside(call_thunk_,  static_cast<int64_t>(call_thunk_at_)  - static_cast<int64_t>(code_.size()));

        for (size_t i = first_; i < last_; ++i) {
            if (!translated_[i]) continue;
            em_.bind(body_[i - first_]);
            if (counting_) count_instruction(i);
            const bool falls_through = instruction(i);
            if (falls_through && (single_step_ || i + 1 == last_ || !translated_[i + 1])) em_.jmp(side_exit(i + 1));
        }
        for (const auto& path : out_of_line_) path();         // before the exits, which these use too
        out_of_line_.clear();
        for (size_t k = 0; k <= count; ++k) {
            if (!exit_used_[k]) continue;
            em_.bind(exit_[k]);
            em_.mov_a_imm32(static_cast<uint32_t>(first_ + k));
            em_.jmp(common_exit_);
        }
    }

    // Take instruction i off the budget, or leave if that does not cover it.
    void count_instruction(size_t i) {
        const int32_t cost = is_call(i) || op(i) == OpCode::RET ? TRANSFER_COST : 1;
        em_.load(Reg::A, Reg::State, JIT_STATE(budget));
        em_.alu_imm(Alu::Cmp, Reg::A, cost);
        em_.jcc(Cond::BE, side_exit(i));
        em_.alu_imm(Alu::Sub, Reg::A, cost);
        em_.store(Reg::State, JIT_STATE(budget), Reg::A);
    }

    void load_constants() {              // Tag, Undef and Zero, see the head of this file
        em_.mov_imm64(Reg::Tag, bits(Value()));
        em_.move_bits(Fp::Undef, Reg::Tag);
        em_.dup_low(Fp::Undef);
        em_.fp_zero(Fp::Zero);
        restore_int_tag();
    }

    // Emit one instruction. Returns whether control can reach the next one.
    bool instruction(size_t i) {
        const Instruction in = at(i);
        switch (op(i)) {
        case OpCode::NOP:
            return true;

        case OpCode::LOAD_CONST:
            em_.mov_imm64(Reg::A, bits(Value::fromSigned48(in.c2.cnst)));
            store(in.c2.rd, Reg::A);
            return true;
        case OpCode::LOAD_CONST_WIDE:
            load(Reg::A, in.wide.rd);
            em_.shift(Shift::Shl, Reg::A, 16);
            em_.alu_imm(Alu::Or, Reg::A, static_cast<int32_t>(in.wide.payload));
            box_int();
            store(in.wide.rd, Reg::A);
            return true;
        case OpCode::LOAD_CONST_POOL:     // the pool is immutable and holds no heap pointer
            em_.mov_imm64(Reg::A, bits(vm_.const_pool[static_cast<uint16_t>(in.c2.cnst)]));
            store(in.c2.rd, Reg::A);
            return true;

        case OpCode::MOV:
            load(Reg::A, in.r6.ra);
            store(in.r6.rd, Reg::A);
            return true;
        case OpCode::MOV_TAKE:
            load(Reg::A, in.r6.ra);
            store(in.r6.rd, Reg::A);
            em_.mov_imm64(Reg::A, bits(Value()));
            store(in.r6.ra, Reg::A);
            return true;

        // The low 48 bits of a sum, difference or product depend only on the operands' low 48
        // bits, so the tags may take part in the arithmetic; boxing discards what they caused.
        case OpCode::ADD_INT:
            load(Reg::A, in.r6.ra);
            em_.alu_mem(Alu::Add, Reg::A, Reg::Window, slot(in.r6.rb));
            box_int(); store(in.r6.rd, Reg::A);
            return true;
        case OpCode::SUB_INT:
            load(Reg::A, in.r6.ra);
            em_.alu_mem(Alu::Sub, Reg::A, Reg::Window, slot(in.r6.rb));
            box_int(); store(in.r6.rd, Reg::A);
            return true;
        case OpCode::MUL_INT:
            load(Reg::A, in.r6.ra);
            em_.mul_mem(Reg::A, Reg::Window, slot(in.r6.rb));
            box_int(); store(in.r6.rd, Reg::A);
            return true;
        case OpCode::INCR:
        case OpCode::DECR:
            load(Reg::A, in.c2.rd);
            em_.alu_imm(op(i) == OpCode::INCR ? Alu::Add : Alu::Sub, Reg::A, 1);
            box_int(); store(in.c2.rd, Reg::A);
            return true;

        case OpCode::DIV_INT:
        case OpCode::MOD_INT:
            load(Reg::B, in.r6.rb);
            em_.sign48(Reg::B);
            em_.jump_if_zero(Reg::B, side_exit(i));                 // the interpreter raises the fault
            load(Reg::A, in.r6.ra);
            em_.sign48(Reg::A);
            em_.divide(op(i) == OpCode::MOD_INT);             // 64-bit, so MIN_48 / -1 cannot trap
            restore_int_tag();
            box_int(); store(in.r6.rd, Reg::A);
            return true;

        case OpCode::SET_EQ: return set(in, Cond::E);
        case OpCode::SET_LT: return set(in, Cond::L);
        case OpCode::SET_LE: return set(in, Cond::LE);

        case OpCode::J:
            em_.jmp(native(branch_target(i)));
            return false;
        case OpCode::BT:
        case OpCode::BF:
            em_.test_byte_mem(Reg::Window, slot(in.b1.ra), 1);
            em_.jcc(op(i) == OpCode::BT ? Cond::NE : Cond::E, native(branch_target(i)));
            return true;
        case OpCode::BEQ_INT: return branch(i, Cond::E);
        case OpCode::BNE_INT: return branch(i, Cond::NE);
        case OpCode::BLT_INT: return branch(i, Cond::L);
        case OpCode::BGE_INT: return branch(i, Cond::GE);

        case OpCode::CALL: {
            check_stacks(i);
            push_frame(i);
            no_current_closure();
            jump_to_start(call_target(i));
            return false;
        }
        case OpCode::RESOLVE_CALL: {      // the receiver is the first outgoing argument
            check_stacks(i);
            object(frame_of[i], side_exit(i));
            require_kind(GcObject::KIND_OBJECT, side_exit(i));
            em_.load16(Reg::B, Reg::A, PAD);
            em_.alu_imm(Alu::Cmp, Reg::B, static_cast<int32_t>(vm_.trait_table_width - BUILTIN_COUNT));
            em_.jcc(Cond::AE, side_exit(i));
            const uint16_t* row = vm_.trait_table + static_cast<size_t>(in.prop_slot()) * vm_.trait_table_width;
            em_.mov_imm64(Reg::A, reinterpret_cast<uint64_t>(row + BUILTIN_COUNT));
            em_.load16_index2(Reg::A, Reg::A, Reg::B);
            em_.alu_imm(Alu::Cmp, Reg::A, static_cast<int32_t>(vm_.fn_table_size));
            em_.jcc(Cond::AE, side_exit(i));              // also TRAIT_METHOD_NONE
            function_address();
            push_frame(i);
            no_current_closure();
            jump_to_function();
            return false;
        }
        case OpCode::CALL_INDIRECT: {
            const Label closure = em_.new_label();
            check_stacks(i);
            // A function value is tag | id << 8 | marker. With both constants cancelled and the
            // low byte rotated to the top, it is the bare id; anything else is far above any id.
            load(Reg::A, in.r6.ra);
            em_.mov_imm64(Reg::B, bits(Value::fromFunc(0)));
            em_.alu(Alu::Xor, Reg::A, Reg::B);
            em_.shift(Shift::Ror, Reg::A, 8);
            em_.alu_imm(Alu::Cmp, Reg::A, static_cast<int32_t>(vm_.fn_table_size));
            em_.jcc(Cond::AE, closure);
            function_address();
            push_frame(i);
            no_current_closure();
            jump_to_function();
            em_.bind(closure);
            object(in.r6.ra, side_exit(i));
            require_kind(GcObject::KIND_CLOSURE, side_exit(i));
            em_.load16(Reg::A, Reg::A, PAD);
            function_address();
            push_frame(i);
            em_.load(Reg::B, Reg::State, JIT_STATE(current_closure));   // the callee is it now
            em_.load(Reg::A, Reg::Window, slot(in.r6.ra) - slot(frame_of[i]));
            em_.store(Reg::B, 0, Reg::A);
            jump_to_function();
            return false;
        }
        case OpCode::TCO_CALL:
            clear_slots(in.call.window_size, frame_of[i]);    // what a shrinking frame abandons
            no_current_closure();
            jump_to_start(call_target(i));
            return false;
        case OpCode::RET:
            clear_slots(1, frame_of[i]);                      // the dying frame, except its result
            em_.alu_imm(Alu::Sub, Reg::Frames, sizeof(ReturnFrame));
            em_.alu_imm(Alu::Sub, Reg::Depth, 1);
            em_.load(Reg::B, Reg::State, JIT_STATE(closure_base));
            em_.load_index8(Reg::A, Reg::B, Reg::Depth);
            em_.load(Reg::B, Reg::State, JIT_STATE(current_closure));
            em_.store(Reg::B, 0, Reg::A);
            em_.load(Reg::A, Reg::Frames, static_cast<int32_t>(offsetof(ReturnFrame, old_ip)));
            em_.load(Reg::Window, Reg::Frames, static_cast<int32_t>(offsetof(ReturnFrame, old_window)));
            jump_to_bytecode();
            return false;

        case OpCode::AND_INT:             // the equal tags survive an AND and an OR
        case OpCode::OR_INT:
        case OpCode::XOR_INT: {
            const Alu alu = op(i) == OpCode::AND_INT ? Alu::And : op(i) == OpCode::OR_INT ? Alu::Or : Alu::Xor;
            load(Reg::A, in.r6.ra);
            em_.alu_mem(alu, Reg::A, Reg::Window, slot(in.r6.rb));
            if (alu == Alu::Xor) em_.alu(Alu::Or, Reg::A, Reg::Tag);
            store(in.r6.rd, Reg::A);
            return true;
        }
        case OpCode::SHL_INT:
        case OpCode::SHR_INT:
        case OpCode::USHR_INT:
            load(Reg::A, in.r6.ra);
            if (op(i) != OpCode::SHL_INT) {
                em_.shift(Shift::Shl, Reg::A, 16);
                em_.shift(op(i) == OpCode::SHR_INT ? Shift::Sar : Shift::Shr, Reg::A, 16);
            }
            load(Reg::B, in.r6.rb);                         // the CPU takes the count modulo 64
            em_.shift_by(op(i) == OpCode::SHL_INT ? Shift::Shl : op(i) == OpCode::SHR_INT ? Shift::Sar : Shift::Shr,
                         Reg::A, Reg::A, Reg::B);
            box_int(); store(in.r6.rd, Reg::A);
            return true;
        case OpCode::NEG_INT:
            load(Reg::A, in.r6.ra);
            em_.neg(Reg::A);
            box_int(); store(in.r6.rd, Reg::A);
            return true;
        case OpCode::NOT_BOOL:
            load(Reg::A, in.r6.ra);
            em_.alu_imm(Alu::Xor, Reg::A, 1);
            store(in.r6.rd, Reg::A);
            return true;

        // -0.0 never enters a register, so a sum or difference cannot be -0.0 either.
        case OpCode::ADD: return arithmetic(i, FpOp::Add, false);
        case OpCode::SUB: return arithmetic(i, FpOp::Sub, false);
        case OpCode::MUL: return arithmetic(i, FpOp::Mul, true);
        case OpCode::DIV: return arithmetic(i, FpOp::Div, true);
        case OpCode::NEG:                 // 0.0 - x, which unlike a flipped sign is never -0.0
            em_.fp_zero(Fp::F0);
            em_.fp_mem(FpOp::Sub, Fp::F0, Reg::Window, slot(in.r6.ra));
            store_double(i, in.r6.rd);
            return true;
        case OpCode::I2D:
            load(Reg::A, in.r6.ra);
            sign_extend(Reg::A);
            em_.fp_zero(Fp::F0);                             // no dependency on its old value
            em_.int_to_fp(Fp::F0, Reg::A);
            em_.store_fp(Reg::Window, slot(in.r6.rd), Fp::F0);
            return true;
        case OpCode::D2I:                 // what is too large converts to a number beyond 48 bits
            em_.load_fp(Fp::F0, Reg::Window, slot(in.r6.ra));
            em_.fp_to_int(Reg::A, Fp::F0, side_exit(i));
            em_.mov(Reg::B, Reg::A);
            sign_extend(Reg::B);
            em_.alu(Alu::Cmp, Reg::A, Reg::B);
            em_.jcc(Cond::NE, side_exit(i));                  // also a NaN and a non-Double
            box_int(); store(in.r6.rd, Reg::A);
            return true;

        case OpCode::SET_EQ_NUM: return set_num(i, Cond::E);
        case OpCode::SET_NE_NUM: return set_num(i, Cond::NE);
        case OpCode::SET_LT_NUM: return set_num(i, Cond::B);
        case OpCode::SET_LE_NUM: return set_num(i, Cond::BE);
        case OpCode::SET_GT_NUM: return set_num(i, Cond::A);
        case OpCode::SET_GE_NUM: return set_num(i, Cond::AE);
        case OpCode::BEQ_NUM:    return branch_num(i, Cond::E);
        case OpCode::BNE_NUM:    return branch_num(i, Cond::NE);
        case OpCode::BLT_NUM:    return branch_num(i, Cond::B);
        case OpCode::BLE_NUM:    return branch_num(i, Cond::BE);
        case OpCode::BGT_NUM:    return branch_num(i, Cond::A);
        case OpCode::BGE_NUM:    return branch_num(i, Cond::AE);

        case OpCode::GET_PROP:
            object(in.r6.ra, side_exit(i));
            require_kind(GcObject::KIND_OBJECT, side_exit(i));
            em_.load(Reg::A, Reg::A, slot(in.prop_slot()));
            store(in.r6.rd, Reg::A);
            return true;
        case OpCode::SET_PROP:
            object(in.r6.ra, side_exit(i));
            require_kind(GcObject::KIND_OBJECT, side_exit(i));
            load(Reg::B, in.r6.rd);
            em_.store(Reg::A, slot(in.prop_slot()), Reg::B);
            return true;
        case OpCode::GET_TYPE_ID: {
            const Label none = em_.new_label(), done = em_.new_label();
            object(in.r6.ra, none);
            require_kind(GcObject::KIND_OBJECT, none);
            em_.load16(Reg::A, Reg::A, PAD);
            em_.alu(Alu::Or, Reg::A, Reg::Tag);
            em_.jmp(done);
            em_.bind(none);
            em_.mov_imm64(Reg::A, bits(Value::fromSigned48(-1)));
            em_.bind(done);
            store(in.r6.rd, Reg::A);
            return true;
        }
        case OpCode::NEW_STRUCT: {        // Heap::alloc_slots, or the interpreter if it is full
            const uint32_t fields = field_count(i);
            const int32_t  total  = static_cast<int32_t>(sizeof(GcObject) + fields * sizeof(Value));
            reserve(i, total, 1);
            em_.mov_imm64(Reg::Tag, header(GcObject::KIND_OBJECT, fields * static_cast<uint32_t>(sizeof(Value)),
                                           static_cast<uint16_t>(in.c2.cnst)));
            em_.store(Reg::A, 0, Reg::Tag);
            em_.alu_imm(Alu::Add, Reg::A, sizeof(GcObject));
            uint32_t f = 0;
            for (; f + 2 <= fields; f += 2) em_.store_fp2(Reg::A, slot(f), Fp::Undef);
            if (f < fields) em_.store_fp(Reg::A, slot(f), Fp::Undef);
            em_.mov_imm64(Reg::B, pointer_tag());
            em_.alu(Alu::Or, Reg::A, Reg::B);
            store(in.c2.rd, Reg::A);
            restore_int_tag();
            return true;
        }

        // The two objects are taken together. When only the header would fit, the interpreter
        // makes both, so a collection falls exactly where it would without generated code.
        case OpCode::VEC_NEW: {
            constexpr int32_t slots = static_cast<int32_t>(VEC_INITIAL_CAP * sizeof(Value));
            static_assert(VEC_INITIAL_CAP % 2 == 0);
            reserve(i, BUFFER_HEADER + static_cast<int32_t>(sizeof(GcObject)) + slots, 2);
            em_.mov_imm64(Reg::Tag, header(GcObject::KIND_ARRAY, slots));
            em_.store(Reg::A, BUFFER_HEADER, Reg::Tag);
            for (uint32_t s = 0; s < VEC_INITIAL_CAP; s += 2)
                em_.store_fp2(Reg::A, BUFFER_HEADER + static_cast<int32_t>(sizeof(GcObject)) + slot(s), Fp::Undef);
            buffer_header(GcObject::KIND_VEC, in.r6.rd);
            return true;
        }
        case OpCode::BYTES_NEW_CAP: {     // a small one; Tag = the capacity
            constexpr int32_t words = (BUFFER_HEADER + static_cast<int32_t>(sizeof(GcObject))) / 8;
            load(Reg::Tag, in.r6.ra);
            em_.low48(Reg::Tag);
            em_.alu_imm(Alu::Cmp, Reg::Tag, MAX_INLINE_BYTES);
            em_.jcc(Cond::A, side_exit(i));                   // a negative one is huge here
            em_.alu_imm(Alu::Add, Reg::Tag, 1);               // the trailing NUL
            em_.lea(Reg::B, Reg::Tag, 7);
            em_.shift(Shift::Shr, Reg::B, 3);
            em_.shift(Shift::Shl, Reg::B, 3);
            em_.load(Reg::A, Reg::State, JIT_STATE(heap_cursor));
            em_.load(Reg::A, Reg::A, 0);
            em_.alu(Alu::Add, Reg::B, Reg::A);
            em_.alu_imm(Alu::Add, Reg::B, words * 8);       // B = the end of both objects
            em_.alu_mem(Alu::Cmp, Reg::B, Reg::State, JIT_STATE(heap_limit));
            em_.jcc(Cond::A, side_exit(i));
            em_.store(Reg::A, BUFFER_HEADER, Reg::Tag);     // the size; the other fields join it
            em_.mov_imm64(Reg::Tag, header(GcObject::KIND_STRING, 0));
            em_.alu_mem(Alu::Or, Reg::Tag, Reg::A, BUFFER_HEADER);
            em_.store(Reg::A, BUFFER_HEADER, Reg::Tag);
            em_.load(Reg::Tag, Reg::State, JIT_STATE(heap_cursor));
            em_.store(Reg::Tag, 0, Reg::B);
            em_.load(Reg::Tag, Reg::State, JIT_STATE(objects_alloced));
            em_.add_mem_imm(Reg::Tag, 0, 2);
            em_.load(Reg::Tag, Reg::State, JIT_STATE(bytes_alloced));
            em_.alu(Alu::Sub, Reg::B, Reg::A);
            em_.add_mem(Reg::Tag, 0, Reg::B);
            em_.shift(Shift::Shr, Reg::B, 3);               // clear the bytes, last word first
            em_.mov_imm64(Reg::Tag, 0);
            const Label clear = em_.new_label();
            em_.bind(clear);
            em_.alu_imm(Alu::Sub, Reg::B, 1);
            em_.store_index8(Reg::A, Reg::B, Reg::Tag);
            em_.alu_imm(Alu::Cmp, Reg::B, words);
            em_.jcc(Cond::A, clear);
            buffer_header(GcObject::KIND_BYTES, in.r6.rd);
            return true;
        }

        // The array and vector paths run straight through; the other kinds of collection, which
        // share these opcodes, are emitted out of line, so that they cost the common ones nothing.
        case OpCode::ARRAY_GET: {
            const Label bytes = em_.new_label(), done = em_.new_label();
            element(i, in.r6.ra, in.r6.rb, bytes);
            em_.load_index8(Reg::A, Reg::A, Reg::B);
            store(in.r6.rd, Reg::A);
            restore_int_tag();
            em_.bind(done);
            out_of_line_.push_back([this, i, in, bytes, done] {
                em_.bind(bytes);
                byte_element(i);
                em_.load8(Reg::A, Reg::A, 0);
                store_byte_value(in.r6.rd);
                em_.jmp(done);
            });
            return true;
        }
        case OpCode::ARRAY_SET: {
            const Label bytes = em_.new_label(), done = em_.new_label();
            element(i, in.r6.ra, in.r6.rb, bytes);
            load(Reg::Tag, in.r6.rd);
            em_.store_index8(Reg::A, Reg::B, Reg::Tag);
            em_.bind(done);
            restore_int_tag();
            out_of_line_.push_back([this, i, in, bytes, done] {
                em_.bind(bytes);
                byte_element(i);
                load(Reg::Tag, in.r6.rd);
                em_.store8(Reg::A, 0, Reg::Tag);
                em_.jmp(done);
            });
            return true;
        }
        case OpCode::LEN: {
            const Label vec = em_.new_label(), other = em_.new_label(), done = em_.new_label();
            object(in.r6.ra, side_exit(i));
            em_.cmp_byte_mem(Reg::A, KIND, GcObject::KIND_ARRAY);
            em_.jcc(Cond::NE, vec);
            em_.load32(Reg::A, Reg::A, SIZE);
            em_.shift(Shift::Shr, Reg::A, 3);
            em_.alu(Alu::Or, Reg::A, Reg::Tag);
            em_.jmp(done);
            em_.bind(vec);
            require_kind(GcObject::KIND_VEC, other);
            em_.load(Reg::A, Reg::A, slot(VEC_SLOT_COUNT));
            em_.bind(done);
            store(in.r6.rd, Reg::A);
            out_of_line_.push_back([this, i, other, done] {
                static_assert(BYTES_SLOT_COUNT == MAP_SLOT_COUNT);
                const Label counted = em_.new_label();
                em_.bind(other);
                em_.cmp_byte_mem(Reg::A, KIND, GcObject::KIND_BYTES);
                em_.jcc(Cond::E, counted);
                em_.cmp_byte_mem(Reg::A, KIND, GcObject::KIND_MAP);
                em_.jcc(Cond::E, counted);
                require_kind(GcObject::KIND_STRING, side_exit(i));
                em_.load32(Reg::A, Reg::A, SIZE);
                em_.alu_imm(Alu::Sub, Reg::A, 1);           // the trailing NUL
                em_.alu(Alu::Or, Reg::A, Reg::Tag);
                em_.jmp(done);
                em_.bind(counted);
                em_.load(Reg::A, Reg::A, slot(BYTES_SLOT_COUNT));
                em_.jmp(done);
            });
            return true;
        }

        case OpCode::VEC_PUSH: {          // while there is room; growing is the interpreter's
            const Label bytes = em_.new_label(), done = em_.new_label();
            vector(i, in.r6.rd, bytes);
            em_.cmp32_mem(Reg::B, Reg::Tag, SIZE);
            em_.jcc(Cond::AE, side_exit(i));
            em_.alu(Alu::Add, Reg::Tag, Reg::B);
            load(Reg::B, in.r6.ra);
            em_.store(Reg::Tag, 0, Reg::B);
            em_.add_mem_imm(Reg::A, slot(VEC_SLOT_COUNT), 1);
            em_.bind(done);
            restore_int_tag();
            out_of_line_.push_back([this, i, in, bytes, done] {
                em_.bind(bytes);
                byte_buffer(i);
                em_.alu_imm(Alu::Add, Reg::B, 1);
                em_.cmp32_mem(Reg::B, Reg::Tag, SIZE);      // the last byte is a trailing NUL
                em_.jcc(Cond::AE, side_exit(i));
                em_.alu(Alu::Add, Reg::Tag, Reg::B);
                load(Reg::B, in.r6.ra);
                em_.store8(Reg::Tag, -1, Reg::B);
                em_.add_mem_imm(Reg::A, slot(BYTES_SLOT_COUNT), 1);
                em_.jmp(done);
            });
            return true;
        }
        case OpCode::VEC_POP: {           // the vacated slot must not keep its value alive
            const Label bytes = em_.new_label(), empty = em_.new_label(), done = em_.new_label();
            vector(i, in.r6.ra, bytes);
            em_.jump_if_zero(Reg::B, empty);
            em_.alu(Alu::Add, Reg::Tag, Reg::B);
            em_.add_mem_imm(Reg::A, slot(VEC_SLOT_COUNT), -1);
            em_.load(Reg::A, Reg::Tag, -8);
            em_.mov_imm64(Reg::B, bits(Value::fromNil()));
            em_.store(Reg::Tag, -8, Reg::B);
            store(in.r6.rd, Reg::A);
            restore_int_tag();
            em_.bind(done);
            out_of_line_.push_back([this, i, in, bytes, empty, done] {
                em_.bind(bytes);
                byte_buffer(i);
                em_.jump_if_zero(Reg::B, empty);
                em_.alu(Alu::Add, Reg::Tag, Reg::B);
                em_.add_mem_imm(Reg::A, slot(BYTES_SLOT_COUNT), -1);
                em_.load8(Reg::A, Reg::Tag, -1);
                store_byte_value(in.r6.rd);
                em_.jmp(done);
                em_.bind(empty);
                em_.mov_imm64(Reg::A, bits(Value::fromNil()));
                store(in.r6.rd, Reg::A);
                restore_int_tag();
                em_.jmp(done);
            });
            return true;
        }

        case OpCode::MAP_GET: case OpCode::MAP_GET_OR_TRAP: case OpCode::MAP_HAS:
        case OpCode::MAP_SET: case OpCode::MAP_DELETE:
            map_access(i);
            return true;
        case OpCode::MAP_ITER_NEXT:
            call_map(i);
            return true;
        case OpCode::MAP_KEY_AT: case OpCode::MAP_VAL_AT:
            object(in.r6.ra, side_exit(i));
            require_kind(GcObject::KIND_MAP, side_exit(i));
            em_.load(Reg::A, Reg::A, slot(MAP_SLOT_BACKING));
            em_.low48(Reg::A);
            load(Reg::B, in.r6.rb);
            sign_extend(Reg::B);
            em_.load32(Reg::Tag, Reg::A, SIZE);
            em_.shift(Shift::Shr, Reg::Tag, PAIR_SHIFT);      // bytes -> pairs
            em_.alu(Alu::Cmp, Reg::B, Reg::Tag);            // unsigned: a negative index fails too
            em_.jcc(Cond::AE, side_exit(i));
            em_.shift(Shift::Shl, Reg::B, PAIR_SHIFT);
            em_.alu(Alu::Add, Reg::A, Reg::B);
            em_.load(Reg::A, Reg::A, op(i) == OpCode::MAP_KEY_AT ? 0 : slot(1));
            store(in.r6.rd, Reg::A);
            restore_int_tag();
            return true;

        case OpCode::LOAD_FN:
            em_.mov_imm64(Reg::A, bits(Value::fromFunc(static_cast<uint16_t>(in.c2.cnst))));
            store(in.c2.rd, Reg::A);
            return true;
        case OpCode::LOAD_STR:            // the collector updates these pools: read them now
            return load_pooled(in, vm_.string_pool);
        case OpCode::LOAD_CONST_ARRAY:
            return load_pooled(in, vm_.const_array_pool);

        case OpCode::CALL_NATIVE: {
            const int32_t id = expected_native(i);
            load(Reg::A, in.r6.ra);
            em_.mov_imm64(Reg::B, bits(Value::fromSigned48(id)));
            em_.alu(Alu::Cmp, Reg::A, Reg::B);
            em_.jcc(Cond::NE, side_exit(i));
            if (id == NATIVE_SQRT) {
                em_.fp_mem(FpOp::Sqrt, Fp::F0, Reg::Window, slot(in.r6.rb));
                store_double(i, in.r6.rd);
            } else {
                em_.load_fp(Fp::F0, Reg::Window, slot(in.r6.rb));
                em_.fcmp(Fp::F0, Fp::F0);
                em_.jcc(Cond::P, side_exit(i));
                load(Reg::A, in.r6.rb);
                em_.shift(Shift::Shl, Reg::A, 1);
                em_.shift(Shift::Shr, Reg::A, 1);
                store(in.r6.rd, Reg::A);
            }
            return true;
        }

        default:
            assert(false && "an instruction was selected that has no template");
            em_.jmp(side_exit(i));
            return false;
        }
    }

    // ---- maps ----
    static constexpr uint8_t PAIR_SHIFT = 4;                  // a key and a value: 16 bytes
    static_assert(2 * sizeof(Value) == size_t{ 1 } << PAIR_SHIFT);

    // Execute instruction i through its C++ helper; if that declines, through the interpreter.
    void call_map(size_t i) {
        em_.mov_imm64(Reg::A, reinterpret_cast<uint64_t>(map_call_for(op(i))));
        em_.mov_imm64(Reg::B, original[i]);
        em_.call(call_thunk_);
        em_.shift(Shift::Shl, Reg::A, 56);                    // a bool is the low byte
        em_.jump_if_zero(Reg::A, side_exit(i));
    }

    // Call the MapCall in A with the window and the instruction word in B; A = its result. Every
    // call to C++ goes through here: the cursors are in registers the callee may clobber.
    void emit_call_thunk() {
        em_.bind(call_thunk_);
        em_.begin_helper_call();
        load_constants();
        em_.end_helper_call();
    }

    // Look the Int key of instruction i up. Falls through when it is there: Frames = its pair, and the
    // cursors Frames and Depth wait in F0 and F1 (restore_cursors). Goes to `other`, with nothing
    // changed but scratch, for any other key, and to `missing`, cursors saved, for an absent one.
    void find_int_key(size_t i, Label other, Label missing) {
        const Instruction in   = at(i);
        const Label       loop = em_.new_label(), hit = em_.new_label();
        load(Reg::B, in.r6.rb);
        em_.alu(Alu::Xor, Reg::B, Reg::Tag);
        em_.shift(Shift::Shr, Reg::B, 48);
        em_.jump_if_not_zero(Reg::B, other);
        object(in.r6.ra, side_exit(i));
        require_kind(GcObject::KIND_MAP, side_exit(i));
        em_.move_bits(Fp::F0, Reg::Frames);
        em_.move_bits(Fp::F1, Reg::Depth);
        em_.load(Reg::Frames, Reg::A, slot(MAP_SLOT_BACKING));
        em_.low48(Reg::Frames);
        em_.load32(Reg::Depth, Reg::Frames, SIZE);
        em_.alu_imm(Alu::Sub, Reg::Depth, 1 << PAIR_SHIFT);      // the index mask, as a byte offset
        // Value::hash(), of which the mask keeps fewer than the 32 bits it returns
        load(Reg::B, in.r6.rb);
        em_.mov(Reg::Tag, Reg::B);
        mix(30, Value::HASH_MUL_1);
        mix(27, Value::HASH_MUL_2);
        mix(31, 0);
        em_.shift(Shift::Shl, Reg::B, PAIR_SHIFT);
        em_.alu(Alu::And, Reg::B, Reg::Depth);
        // map_probe(): a tombstone equals neither, so the walk passes it. The load factor
        // guarantees an empty slot.
        em_.bind(loop);
        em_.load_index1(Reg::A, Reg::Frames, Reg::B);
        em_.alu(Alu::Cmp, Reg::A, Reg::Tag);
        em_.jcc(Cond::E, hit);
        em_.alu_mem(Alu::Cmp, Reg::A, Reg::State, JIT_STATE(undefined));
        em_.jcc(Cond::E, missing);
        em_.alu_imm(Alu::Add, Reg::B, 1 << PAIR_SHIFT);
        em_.alu(Alu::And, Reg::B, Reg::Depth);
        em_.jmp(loop);
        em_.bind(hit);
        em_.alu(Alu::Add, Reg::Frames, Reg::B);
    }
    void mix(uint8_t n, uint64_t mul) {  // B = (B ^ (B >> n)) * mul, or without the product
        em_.mov(Reg::A, Reg::B);
        em_.shift(Shift::Shr, Reg::A, n);
        em_.alu(Alu::Xor, Reg::B, Reg::A);
        if (!mul) return;
        em_.mov_imm64(Reg::A, mul);
        em_.mul(Reg::B, Reg::A);
    }
    void restore_cursors() {
        em_.move_bits(Reg::Frames, Fp::F0);
        em_.move_bits(Reg::Depth, Fp::F1);
    }

    void map_header(Instruction in) {    // A = the map's header, whose kind was checked before
        load(Reg::A, in.r6.ra);
        em_.low48(Reg::A);
    }

    // find_int_key() ended at an empty slot, Frames + B. Put the new pair there and go to `done`, as
    // map_try_set does. Falls through, nothing changed, if the map holds tombstones -- one of
    // them may be the place to reuse -- or must grow.
    void insert_int_key(Instruction in, Label done) {
        const Label decline = em_.new_label();
        map_header(in);
        em_.load(Reg::Tag, Reg::A, slot(MAP_SLOT_USED));
        em_.alu_mem(Alu::Cmp, Reg::Tag, Reg::A, slot(MAP_SLOT_COUNT));
        em_.jcc(Cond::NE, decline);
        // The load factor: used + 1 > cap * 7 / 10 is, in whole numbers, (used + 1) * 10 > cap * 7.
        em_.low48(Reg::Tag);
        em_.alu_imm(Alu::Add, Reg::Tag, 1);
        em_.mov_a_imm32(10);
        em_.mul(Reg::Tag, Reg::A);
        em_.alu_imm(Alu::Add, Reg::Depth, 1 << PAIR_SHIFT);      // the mask is the size less one pair
        em_.shift(Shift::Shr, Reg::Depth, PAIR_SHIFT);
        em_.mov_a_imm32(7);
        em_.mul(Reg::Depth, Reg::A);
        em_.alu(Alu::Cmp, Reg::Tag, Reg::Depth);
        em_.jcc(Cond::A, decline);
        em_.alu(Alu::Add, Reg::Frames, Reg::B);
        load(Reg::A, in.r6.rb);
        em_.store(Reg::Frames, 0, Reg::A);
        load(Reg::A, in.r6.rd);
        em_.store(Reg::Frames, slot(1), Reg::A);
        restore_cursors();
        map_header(in);
        em_.add_mem_imm(Reg::A, slot(MAP_SLOT_COUNT), 1);
        em_.add_mem_imm(Reg::A, slot(MAP_SLOT_USED), 1);
        restore_int_tag();
        em_.jmp(done);
        em_.bind(decline);
    }

    // The opcodes that take a key: an Int one is looked up right here, any other by the helper.
    void map_access(size_t i) {
        const Instruction in    = at(i);
        const OpCode      o     = op(i);
        const Label       other = em_.new_label(), missing = em_.new_label(), done = em_.new_label();
        find_int_key(i, other, missing);
        switch (o) {
        case OpCode::MAP_SET:
            load(Reg::A, in.r6.rd);
            em_.store(Reg::Frames, slot(1), Reg::A);
            restore_cursors();
            break;
        case OpCode::MAP_DELETE:         // as map_delete: the tombstone keeps the chain
            em_.mov_imm64(Reg::A, bits(Value::tombstone()));
            em_.store(Reg::Frames, 0, Reg::A);
            em_.mov_imm64(Reg::A, bits(Value::fromNil()));
            em_.store(Reg::Frames, slot(1), Reg::A);
            restore_cursors();
            map_header(in);
            em_.add_mem_imm(Reg::A, slot(MAP_SLOT_COUNT), -1);
            em_.mov_imm64(Reg::A, bits(Value::fromBool(true)));
            store(in.r6.rd, Reg::A);
            break;
        case OpCode::MAP_HAS:
            restore_cursors();
            em_.mov_imm64(Reg::A, bits(Value::fromBool(true)));
            store(in.r6.rd, Reg::A);
            break;
        default:
            em_.load(Reg::A, Reg::Frames, slot(1));
            restore_cursors();
            store(in.r6.rd, Reg::A);
            break;
        }
        restore_int_tag();
        em_.bind(done);
        out_of_line_.push_back([this, i, in, o, other, missing, done] {
            em_.bind(missing);
            if (o == OpCode::MAP_SET) insert_int_key(in, done);
            restore_cursors();
            switch (o) {
            case OpCode::MAP_GET_OR_TRAP:                     // the interpreter raises the fault
                em_.jmp(side_exit(i));
                break;
            case OpCode::MAP_SET:                             // into the helper
                break;
            default:
                em_.mov_imm64(Reg::A, bits(o == OpCode::MAP_GET ? Value::fromNil() : Value::fromBool(false)));
                store(in.r6.rd, Reg::A);
                restore_int_tag();
                em_.jmp(done);
                break;
            }
            em_.bind(other);
            call_map(i);
            em_.jmp(done);
        });
    }

    // ---- calls ----
    // Leave for the interpreter, which grows them, if the callee's frame may not fit the stacks.
    void check_stacks(size_t i) {
        em_.lea(Reg::B, Reg::Window, slot(frame_of[i]));
        em_.alu_mem(Alu::Cmp, Reg::B, Reg::State, JIT_STATE(window_limit));
        em_.jcc(Cond::AE, side_exit(i));
        em_.alu_mem(Alu::Cmp, Reg::Frames, Reg::State, JIT_STATE(rsp_limit));
        em_.jcc(Cond::AE, side_exit(i));
    }
    // Save the caller's state and slide the window past its frame. Keeps Tag.
    void push_frame(size_t i) {
        em_.mov_imm64(Reg::A, reinterpret_cast<uint64_t>(code_base_ + 4 * (i + 1)));
        em_.store(Reg::Frames, static_cast<int32_t>(offsetof(ReturnFrame, old_ip)), Reg::A);
        em_.store(Reg::Frames, static_cast<int32_t>(offsetof(ReturnFrame, old_window)), Reg::Window);
        em_.lea(Reg::Window, Reg::Window, slot(frame_of[i]));
        em_.load(Reg::A, Reg::State, JIT_STATE(frame_size_base));
        em_.store_byte_index(Reg::A, Reg::Depth, frame_of[i]);
        em_.load(Reg::B, Reg::State, JIT_STATE(current_closure));
        em_.load(Reg::A, Reg::B, 0);
        em_.load(Reg::B, Reg::State, JIT_STATE(closure_base));
        em_.store_index8(Reg::B, Reg::Depth, Reg::A);
        em_.alu_imm(Alu::Add, Reg::Frames, sizeof(ReturnFrame));
        em_.alu_imm(Alu::Add, Reg::Depth, 1);
    }
    void function_address() {             // Tag = the native address of function number A
        em_.mov_imm64(Reg::B, reinterpret_cast<uint64_t>(fn_native_.data()));
        em_.load_index8(Reg::Tag, Reg::B, Reg::A);
    }
    void jump_to_function() {
        em_.mov(Reg::A, Reg::Tag);
        restore_int_tag();
        em_.jmp_reg(Reg::A);
    }

    bool load_pooled(Instruction in, const Value* pool) {
        em_.mov_imm64(Reg::B, reinterpret_cast<uint64_t>(pool + static_cast<uint16_t>(in.c2.cnst)));
        em_.load(Reg::A, Reg::B, 0);
        store(in.c2.rd, Reg::A);
        return true;
    }

    // ---- doubles ----
    bool arithmetic(size_t i, FpOp o, bool may_be_negative_zero) {
        const Instruction in = at(i);
        em_.load_fp(Fp::F0, Reg::Window, slot(in.r6.ra));
        em_.fp_mem(o, Fp::F0, Reg::Window, slot(in.r6.rb));
        if (may_be_negative_zero) normalize_zero();
        store_double(i, in.r6.rd);
        return true;
    }
    void compare_num(size_t i, uint32_t a, uint32_t b) {
        em_.load_fp(Fp::F0, Reg::Window, slot(a));
        em_.fcmp_mem(Fp::F0, Reg::Window, slot(b));
        em_.jcc(Cond::P, side_exit(i));                   // unordered: a NaN or not a Double
    }
    bool set_num(size_t i, Cond c) {
        compare_num(i, at(i).r6.ra, at(i).r6.rb);
        return store_bool(at(i).r6.rd, c);
    }
    bool branch_num(size_t i, Cond c) {
        compare_num(i, at(i).b.ra, at(i).b.rb);
        em_.jcc(c, native(branch_target(i)));
        return true;
    }

    bool set(Instruction in, Cond c) {
        compare(in.r6.ra, in.r6.rb);
        return store_bool(in.r6.rd, c);
    }
    bool store_bool(uint32_t rd, Cond c) {
        em_.setcc_a(c);
        em_.mov_imm64(Reg::B, bits(Value::fromBool(false)));
        em_.alu(Alu::Or, Reg::A, Reg::B);
        store(rd, Reg::A);
        return true;
    }

    bool branch(size_t i, Cond c) {
        compare(at(i).b.ra, at(i).b.rb);
        em_.jcc(c, native(branch_target(i)));
        return true;
    }

    // A direct call reaches a named function, which has no captures.
    void no_current_closure() {
        em_.load(Reg::B, Reg::State, JIT_STATE(current_closure));
        em_.mov_imm64(Reg::A, bits(Value()));
        em_.store(Reg::B, 0, Reg::A);
    }

    #undef JIT_STATE
};

} // namespace vm_jit
