#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

#ifdef _MSC_VER
#  include <intrin.h>        // __cpuidex
#endif

#include "Platform.h"
#include "Context.h"
#include "Execute.h"        // JitMode, JitStats, SKARN_HAS_JIT
#include "FunctionTable.h"
#include "Heap.h"
#include "Instruction.h"
#include "NativeRegistry.h"
#include "Opcodes.h"
#include "TypeUniverse.h"
#include "Value.h"
#include "VM.h"
#include "VM_Resources.h"
#include "X64Emitter.h"
#include "opcodes/op_bytes.h" // BYTES_SLOT_*
#include "opcodes/op_map.h"   // MAP_SLOT_*, map_find, map_try_set, map_next
#include "opcodes/op_vec.h"   // VEC_SLOT_*

// =============================================================================
// Jit.h -- a baseline x86-64 translator: one fixed instruction template per opcode.
// EXPERIMENTAL, Windows x64 only, off unless set_jit_mode() asks for it.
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
//     stack that must grow and a heap that is full. NEW_STRUCT does allocate, but only by moving the bump cursor when
//     the object fits. What it does call are the map helpers (MapCall): noexcept functions that
//     neither allocate nor raise and that answer "the interpreter must do it" instead. Hence
//     no safepoint and no C++ exception ever has a generated frame below it.
//
//  3. GENERATED CODE IS A LEAF: it uses volatile registers only and never moves rsp. Windows
//     unwinds a function without unwind data as a leaf whose return address is at [rsp],
//     which is exactly true here -- so a hardware fault inside generated code still reaches
//     the __try in run_switch without any registered unwind table. The one exception is the
//     call thunk (emit_call_thunk), through which every call to C++ passes. It moves rsp and
//     is therefore the one routine with registered unwind data.
//
// HOW CONTROL GETS IN. execute() runs a private copy of the bytecode. At a function's first
// instruction and at a loop's head that copy holds JIT_ENTRY_OPCODE instead of the original
// word, which is kept in `original`. The interpreter then enters generated code there. After
// a side exit it executes the ORIGINAL word at the exit index, never the patched one, so
// every round trip makes progress. A function may hold instructions that have no template:
// the interpreter executes those and enters again behind them.
//
// DOUBLES need no type check of their own. Every Value that is not a Double has the bit
// pattern of a NaN, so an operand of another type makes a result or a comparison unordered,
// just as a NaN does -- and all of that is one side exit. It is needed for a NaN result
// anyway: the one x86 produces has the bits of an Int, and only the interpreter's
// Value::fromDouble makes it the canonical one.
//
// Register use: rcx = JitState*, rdx = window, r8 = return-stack cursor, r9 = return depth,
// r11 = the Int tag; rax, r10, xmm0 and xmm1 are scratch, and a template may use r11 if it
// restores it (a side exit need not). xmm4 = Undefined twice, xmm5 = 0.0. The current frame size is known statically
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
};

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
                             g_entry_points{ 0 }, g_code_bytes{ 0 }, g_translate_ns{ 0 }, g_entries{ 0 };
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

    // Translate `padded` (the program plus its HALT padding) and patch the entry points into
    // it. Returns null when there is nothing worth translating, and then changes nothing.
    static std::unique_ptr<JitCode> build(std::vector<uint32_t>& padded, size_t program_size,
                                          uint8_t top_frame_size, VM& vm, VM_Resources& res,
                                          JitMode mode, InlineNatives natives) {
        if (!SKARN_HAS_JIT || mode == JitMode::Off || !vm.fn_table) return nullptr;
        for (size_t f = 0; f < vm.fn_table_size; ++f)
            if (vm.fn_table[f].code_offset >= program_size) return nullptr;
        if (!cpu_has_bmi2()) return nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_ptr<JitCode> jc(new JitCode(padded, program_size, top_frame_size, vm, res, natives));
        for (size_t f = 0; f < vm.fn_table_size; ++f)     // two functions at one place
            if (jc->frame_of[vm.fn_table[f].code_offset] != vm.fn_table[f].frame_size) return nullptr;
        jc->single_step_ = mode == JitMode::Stress;
        jc->select(mode);
        if (jc->entry_points_.empty()) return nullptr;
        jc->translate();
        if (!jc->publish()) return nullptr;
        for (const uint32_t i : jc->entry_points_) padded[i] = JIT_ENTRY_OPCODE;
        const auto t1 = std::chrono::steady_clock::now();

        uint64_t n = 0;
        for (const uint8_t t : jc->translated_) n += t;
        g_programs     += 1;
        g_translated   += n;
        g_instructions += program_size;
        g_entry_points += jc->entry_points_.size();
        g_code_bytes   += jc->code_size_;
        g_translate_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        return jc;
    }

    ~JitCode() {
        g_entries += entries;
        for (size_t o = 0; o < 256; ++o) if (exits_[o]) g_exits[o] += exits_[o];
#if SKARN_HAS_JIT
        if (unwind_registered_) RtlDeleteFunctionTable(&unwind_);
        if (code_) VirtualFree(code_, 0, MEM_RELEASE);
#endif
    }
    JitCode(const JitCode&)            = delete;
    JitCode& operator=(const JitCode&) = delete;

    // Run generated code from instruction `index` until it hands control back. The caller has
    // set state.window / rsp / depth. Returns the index of the instruction to interpret next.
    uint32_t run(uint32_t index) {
        ++entries;
        // The committed ends move only when the interpreter grows a stack, i.e. between runs.
        state.window_limit = res_.reg_committed_end() - WINDOW_MARGIN;
        state.rsp_limit    = res_.ret_committed_end() - 1;
        if (vm_.heap) state.heap_limit = vm_.heap->bump_limit();       // likewise
        const uint32_t at = reinterpret_cast<EntryFn>(code_)(&state, native_[index]);
        ++exits_[original[at] & 0xFFu];
        return at;
    }

    // Kept equal to the interpreter's own margin (asserted in Interpreter.h).
    static constexpr int WINDOW_MARGIN = 512;

private:
    using EntryFn = uint32_t (*)(JitState*, const void*);
    using Label   = X64Emitter::Label;

    static constexpr uint32_t NONE = 0xFFFFFFFFu;

    // The interpreter enters generated code only where at least this many instructions follow
    // before the next one without a template; a switch between the engines costs about as much
    // as interpreting a few.
    static constexpr uint32_t MIN_RUN = 4;
    static constexpr uint32_t MAX_INLINE_FIELDS = 64;      // NEW_STRUCT clears them one by one
    static constexpr uint32_t MAX_INLINE_BYTES  = 1024;    // likewise BYTES_NEW_CAP, in words

    size_t                   n_;             // program size without the padding
    const uint8_t*           code_base_;     // bytecode origin, for the return addresses CALL stores
    const VM&                vm_;
    VM_Resources&            res_;
    InlineNatives            natives_;
    std::vector<uint32_t>    region_of_;     // instruction index -> first index of its function
    std::vector<uint8_t>     is_fn_start_;
    std::vector<uint8_t>     translated_;
    std::vector<uint32_t>    entry_points_;
    std::vector<const void*> native_;        // instruction index -> native address (or its exit stub)
    std::vector<const void*> fn_native_;     // the same by function id; its address is in the code
    uint64_t                 exits_[256]{};  // side exits by the opcode handed back
    X64Emitter               em_;
    std::vector<Label>       body_, exit_;
    std::vector<uint8_t>     exit_used_;
    std::vector<std::function<void()>> out_of_line_;   // the rarer paths, emitted behind all bodies
    bool                     single_step_ = false;   // Stress: leave after every instruction
    Label                    common_exit_ = 0;
    Label                    call_thunk_ = 0, call_thunk_end_ = 0, unwind_info_ = 0;
#if SKARN_HAS_JIT
    RUNTIME_FUNCTION         unwind_{};              // the call thunk's; the system keeps its address
    bool                     unwind_registered_ = false;
#endif
    uint8_t*                 code_      = nullptr;
    size_t                   code_size_ = 0;

    JitCode(const std::vector<uint32_t>& padded, size_t program_size, uint8_t top_frame_size,
            VM& vm, VM_Resources& res, InlineNatives natives)
        : original(padded), n_(program_size),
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

    static bool cpu_has_bmi2() {
#if SKARN_HAS_JIT
        int r[4]{};
        __cpuidex(r, 7, 0);
        return (r[1] >> 8) & 1;
#else
        return false;
#endif
    }

    // Decide what to translate and where the interpreter may enter.
    void select(JitMode mode) {
        for (size_t i = 0; i < n_; ++i) translated_[i] = supported(i);
        std::vector<uint8_t> entry(n_, 0);
        if (mode == JitMode::Stress) {              // enter at every instruction
            for (size_t i = 0; i < n_; ++i) entry[i] = translated_[i];
        } else {
            // Where interpreted code may find generated code ahead: a function's start, a loop's
            // head, behind an instruction it had to execute itself, and where a call returns to.
            for (size_t i = 0; i < n_; ++i) {
                if (i == 0 || is_fn_start_[i] || !translated_[i - 1] || is_call(i - 1)) entry[i] = 1;
                const uint32_t head = branch_target(i);
                if (head != NONE && head <= i) entry[head] = 1;
            }
            // How many instructions run from i before one without a template. An instruction that
            // leaves for elsewhere counts as a long run: what follows is generated code too.
            uint32_t run = 0;
            for (size_t i = n_; i-- > 0; ) {
                const bool leaves = is_call(i) || op(i) == OpCode::J || op(i) == OpCode::RET;
                run = !translated_[i] ? 0 : leaves ? MIN_RUN : (std::min)(run + 1, MIN_RUN);
                if (run < MIN_RUN) entry[i] = 0;
            }
        }
        for (size_t i = 0; i < n_; ++i)
            if (entry[i]) entry_points_.push_back(static_cast<uint32_t>(i));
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

    void load(Reg r, uint32_t vreg)  { em_.load(r, Reg::rdx, slot(vreg)); }
    void store(uint32_t vreg, Reg r) { em_.store(Reg::rdx, slot(vreg), r); }

    #define JIT_STATE(field) static_cast<int32_t>(offsetof(JitState, field))

    // The header fields as seen from the payload address, which is what a pointer Value holds.
    static constexpr int32_t KIND = static_cast<int32_t>(offsetof(GcObject, kind)) - 8;
    static constexpr int32_t SIZE = static_cast<int32_t>(offsetof(GcObject, size)) - 8;
    static constexpr int32_t PAD  = static_cast<int32_t>(offsetof(GcObject, _pad)) - 8;   // a struct's type id, a closure's function id
    static_assert(sizeof(GcObject) == 8);

    static uint64_t pointer_tag() { return bits(Value::fromPtr(nullptr)); }
    void restore_int_tag()        { em_.mov_imm64(Reg::r11, bits(Value::fromSigned48(0))); }
    void sign_extend(Reg r)       { em_.shift(Shift::Shl, r, 16); em_.shift(Shift::Sar, r, 16); }

    // rax = the payload address of the heap object in vreg; to `other` if it holds no pointer.
    void object(uint32_t vreg, Label other) {
        load(Reg::rax, vreg);
        em_.mov_imm64(Reg::r10, pointer_tag());
        em_.alu(Alu::Xor, Reg::rax, Reg::r10);            // a pointer's tag cancels out ...
        em_.mov(Reg::r10, Reg::rax);
        em_.shift(Shift::Shr, Reg::r10, 48);              // ... any other leaves a bit up there
        em_.jcc(Cond::NE, other);
    }
    void require_kind(uint8_t kind, Label other) {
        em_.cmp_byte_mem(Reg::rax, KIND, kind);
        em_.jcc(Cond::NE, other);
    }

    // rax = element address base, r10 = the index, for the array or vector in `coll`. Any other
    // receiver and any index out of bounds goes back to the interpreter.
    void element(size_t i, uint32_t coll, uint32_t index, Label other) {
        const Label vec = em_.new_label(), check = em_.new_label();
        object(coll, side_exit(i));
        load(Reg::r10, index);
        sign_extend(Reg::r10);
        em_.cmp_byte_mem(Reg::rax, KIND, GcObject::KIND_ARRAY);
        em_.jcc(Cond::NE, vec);
        em_.load32(Reg::r11, Reg::rax, SIZE);
        em_.shift(Shift::Shr, Reg::r11, 3);               // bytes -> slots
        em_.jmp(check);
        em_.bind(vec);
        require_kind(GcObject::KIND_VEC, other);
        em_.load(Reg::r11, Reg::rax, slot(VEC_SLOT_COUNT));
        sign_extend(Reg::r11);
        em_.load(Reg::rax, Reg::rax, slot(VEC_SLOT_BACKING));
        em_.shift(Shift::Shl, Reg::rax, 16);              // strip the pointer tag
        em_.shift(Shift::Shr, Reg::rax, 16);
        em_.bind(check);
        em_.alu(Alu::Cmp, Reg::r10, Reg::r11);            // unsigned: a negative index fails too
        em_.jcc(Cond::AE, side_exit(i));
    }

    // For ARRAY_GET and ARRAY_SET on a byte buffer, where element() went to `other`: rax = its
    // header and r10 = the index. Leaves rax = the address of the byte.
    void byte_element(size_t i) {
        require_kind(GcObject::KIND_BYTES, side_exit(i));
        em_.load(Reg::r11, Reg::rax, slot(BYTES_SLOT_COUNT));
        sign_extend(Reg::r11);
        em_.alu(Alu::Cmp, Reg::r10, Reg::r11);            // before the backing is followed
        em_.jcc(Cond::AE, side_exit(i));
        em_.load(Reg::rax, Reg::rax, slot(BYTES_SLOT_BACKING));
        em_.shift(Shift::Shl, Reg::rax, 16);
        em_.shift(Shift::Shr, Reg::rax, 16);
        em_.alu(Alu::Add, Reg::rax, Reg::r10);
    }

    // For the byte buffer whose header is in rax: r10 = its count, r11 = its bytes. The flags
    // tell whether the count is zero.
    void byte_buffer(size_t i) {
        require_kind(GcObject::KIND_BYTES, side_exit(i));
        em_.load(Reg::r11, Reg::rax, slot(BYTES_SLOT_BACKING));
        em_.shift(Shift::Shl, Reg::r11, 16);
        em_.shift(Shift::Shr, Reg::r11, 16);
        em_.load(Reg::r10, Reg::rax, slot(BYTES_SLOT_COUNT));
        em_.shift(Shift::Shl, Reg::r10, 16);
        em_.shift(Shift::Shr, Reg::r10, 16);
    }

    // rd = the byte in rax as an Int.
    void store_byte_value(uint32_t rd) {
        restore_int_tag();
        em_.alu(Alu::Or, Reg::rax, Reg::r11);
        store(rd, Reg::rax);
    }

    // For the vector in `vreg`: rax = its header, r10 = its count in bytes, r11 = its elements.
    // The flags tell whether the count is zero. Any other object goes to `other`.
    void vector(size_t i, uint32_t vreg, Label other) {
        object(vreg, side_exit(i));
        require_kind(GcObject::KIND_VEC, other);
        em_.load(Reg::r11, Reg::rax, slot(VEC_SLOT_BACKING));
        em_.shift(Shift::Shl, Reg::r11, 16);
        em_.shift(Shift::Shr, Reg::r11, 16);
        em_.load(Reg::r10, Reg::rax, slot(VEC_SLOT_COUNT));
        em_.shift(Shift::Shl, Reg::r10, 16);              // strips the tag ...
        em_.shift(Shift::Shr, Reg::r10, 13);              // ... and leaves eight times the count
    }

    static uint64_t header(uint8_t kind, uint32_t size, uint16_t pad = 0) {
        GcObject head{};
        head.size  = size;
        head.color = GcObject::WHITE;
        head.kind  = kind;
        head._pad  = pad;
        return std::bit_cast<uint64_t>(head);
    }

    // Take `total` bytes for `objects` objects from the heap: rax = where they start. A full
    // heap goes back to the interpreter, which collects.
    void reserve(size_t i, int32_t total, int32_t objects) {
        em_.load(Reg::r10, Reg::rcx, JIT_STATE(heap_cursor));
        em_.load(Reg::rax, Reg::r10, 0);
        em_.lea(Reg::r11, Reg::rax, total);
        em_.alu_mem(Alu::Cmp, Reg::r11, Reg::rcx, JIT_STATE(heap_limit));
        em_.jcc(Cond::A, side_exit(i));
        em_.store(Reg::r10, 0, Reg::r11);
        em_.load(Reg::r10, Reg::rcx, JIT_STATE(objects_alloced));
        em_.add_mem_imm(Reg::r10, 0, objects);
        em_.load(Reg::r10, Reg::rcx, JIT_STATE(bytes_alloced));
        em_.add_mem_imm(Reg::r10, 0, total);
    }

    // rax = the start of a growable buffer's two objects, its header and right behind it the
    // backing, which is complete. Fill in the header, count 0, and leave the buffer in rd.
    static constexpr int32_t BUFFER_HEADER = static_cast<int32_t>(sizeof(GcObject) + VEC_HDR_SLOTS * sizeof(Value));
    void buffer_header(uint8_t kind, uint32_t rd) {
        static_assert(VEC_HDR_SLOTS == BYTES_HDR_SLOTS && VEC_SLOT_BACKING == BYTES_SLOT_BACKING);
        em_.mov_imm64(Reg::r11, header(kind, VEC_HDR_SLOTS * sizeof(Value)));
        em_.store(Reg::rax, 0, Reg::r11);
        em_.alu_imm(Alu::Add, Reg::rax, sizeof(GcObject));
        em_.mov_imm64(Reg::r11, pointer_tag());
        em_.lea(Reg::r10, Reg::rax, BUFFER_HEADER);
        em_.alu(Alu::Or, Reg::r10, Reg::r11);
        em_.store(Reg::rax, slot(VEC_SLOT_BACKING), Reg::r10);
        em_.mov(Reg::r10, Reg::r11);
        restore_int_tag();
        em_.store(Reg::rax, slot(VEC_SLOT_COUNT), Reg::r11);
        em_.alu(Alu::Or, Reg::rax, Reg::r10);
        store(rd, Reg::rax);
    }

    // xmm0 is a finished result that may be -0.0, which Value::fromDouble makes 0.0.
    void normalize_zero() { em_.sse(Sse::Add, Xmm::x0, Xmm::x5); }
    void store_double(size_t i, uint32_t rd) {
        em_.ucomisd(Xmm::x0, Xmm::x0);
        em_.jcc(Cond::P, side_exit(i));                   // a NaN, or an operand was no Double
        em_.movsd_store(Reg::rdx, slot(rd), Xmm::x0);
    }

    // rax holds a result whose low 48 bits are right: box it as an Int (this is the wrap).
    void box_int() {
        em_.shift(Shift::Shl, Reg::rax, 16);
        em_.shift(Shift::Shr, Reg::rax, 16);
        em_.alu(Alu::Or, Reg::rax, Reg::r11);
    }

    // Compare two Ints: shifting the tag out leaves the sign in bit 63, so the order holds.
    void compare(uint32_t a, uint32_t b) {
        load(Reg::rax, a);
        load(Reg::r10, b);
        em_.shift(Shift::Shl, Reg::rax, 16);
        em_.shift(Shift::Shl, Reg::r10, 16);
        em_.alu(Alu::Cmp, Reg::rax, Reg::r10);
    }

    Label side_exit(size_t i) { exit_used_[i] = 1; return exit_[i]; }
    Label native(size_t i)    { return translated_[i] ? body_[i] : side_exit(i); }

    void clear_slots(uint32_t from, uint32_t to) {
        if (from >= to) return;
        uint32_t r = from;
        for (; r + 2 <= to; r += 2) em_.movups_store(Reg::rdx, slot(r), Xmm::x4);
        if (r < to) em_.movsd_store(Reg::rdx, slot(r), Xmm::x4);
    }

    void translate() {
        const size_t total = original.size();
        body_.resize(total); exit_.resize(total);
        exit_used_.assign(total, 0);
        for (size_t i = 0; i < total; ++i) { body_[i] = em_.new_label(); exit_[i] = em_.new_label(); }
        common_exit_    = em_.new_label();
        call_thunk_     = em_.new_label();
        call_thunk_end_ = em_.new_label();
        unwind_info_    = em_.new_label();

        // Entry thunk: uint32_t (JitState* rcx, const void* target rdx).
        em_.mov(Reg::rax, Reg::rdx);
        em_.load(Reg::rdx, Reg::rcx, JIT_STATE(window));
        em_.load(Reg::r8,  Reg::rcx, JIT_STATE(rsp));
        em_.load(Reg::r9,  Reg::rcx, JIT_STATE(depth));
        load_constants();
        em_.jmp_reg(Reg::rax);

        for (size_t i = 0; i < n_; ++i) {
            if (!translated_[i]) continue;
            em_.bind(body_[i]);
            const bool falls_through = instruction(i);
            if (falls_through && (single_step_ || !translated_[i + 1])) em_.jmp(side_exit(i + 1));
        }
        for (const auto& path : out_of_line_) path();         // before the exits, which these use too
        out_of_line_.clear();
        // An instruction without generated code still needs an address: a RET may lead there.
        for (size_t i = 0; i < total; ++i) {
            if (translated_[i] && !exit_used_[i]) continue;
            em_.bind(exit_[i]);
            em_.mov_eax_imm32(static_cast<uint32_t>(i));
            em_.jmp(common_exit_);
        }
        em_.bind(common_exit_);
        em_.store(Reg::rcx, JIT_STATE(window), Reg::rdx);
        em_.store(Reg::rcx, JIT_STATE(rsp),    Reg::r8);
        em_.store(Reg::rcx, JIT_STATE(depth),  Reg::r9);
        em_.ret();
        emit_call_thunk();
    }

    void load_constants() {              // r11, xmm4 and xmm5, see the head of this file
        em_.mov_imm64(Reg::r11, bits(Value()));
        em_.movq(Xmm::x4, Reg::r11);
        em_.dup_low(Xmm::x4);
        em_.xor_xmm(Xmm::x5);
        restore_int_tag();
    }

    // Emit one instruction. Returns whether control can reach the next one.
    bool instruction(size_t i) {
        const Instruction in = at(i);
        switch (op(i)) {
        case OpCode::NOP:
            return true;

        case OpCode::LOAD_CONST:
            em_.mov_imm64(Reg::rax, bits(Value::fromSigned48(in.c2.cnst)));
            store(in.c2.rd, Reg::rax);
            return true;
        case OpCode::LOAD_CONST_WIDE:
            load(Reg::rax, in.wide.rd);
            em_.shift(Shift::Shl, Reg::rax, 16);
            em_.alu_imm(Alu::Or, Reg::rax, static_cast<int32_t>(in.wide.payload));
            box_int();
            store(in.wide.rd, Reg::rax);
            return true;
        case OpCode::LOAD_CONST_POOL:     // the pool is immutable and holds no heap pointer
            em_.mov_imm64(Reg::rax, bits(vm_.const_pool[static_cast<uint16_t>(in.c2.cnst)]));
            store(in.c2.rd, Reg::rax);
            return true;

        case OpCode::MOV:
            load(Reg::rax, in.r6.ra);
            store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::MOV_TAKE:
            load(Reg::rax, in.r6.ra);
            store(in.r6.rd, Reg::rax);
            em_.mov_imm64(Reg::rax, bits(Value()));
            store(in.r6.ra, Reg::rax);
            return true;

        // The low 48 bits of a sum, difference or product depend only on the operands' low 48
        // bits, so the tags may take part in the arithmetic; boxing discards what they caused.
        case OpCode::ADD_INT:
            load(Reg::rax, in.r6.ra);
            em_.alu_mem(Alu::Add, Reg::rax, Reg::rdx, slot(in.r6.rb));
            box_int(); store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::SUB_INT:
            load(Reg::rax, in.r6.ra);
            em_.alu_mem(Alu::Sub, Reg::rax, Reg::rdx, slot(in.r6.rb));
            box_int(); store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::MUL_INT:
            load(Reg::rax, in.r6.ra);
            em_.imul_mem(Reg::rax, Reg::rdx, slot(in.r6.rb));
            box_int(); store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::INCR:
        case OpCode::DECR:
            load(Reg::rax, in.c2.rd);
            em_.alu_imm(op(i) == OpCode::INCR ? Alu::Add : Alu::Sub, Reg::rax, 1);
            box_int(); store(in.c2.rd, Reg::rax);
            return true;

        case OpCode::DIV_INT:
        case OpCode::MOD_INT:
            load(Reg::r10, in.r6.rb);
            em_.shift(Shift::Shl, Reg::r10, 16);
            em_.shift(Shift::Sar, Reg::r10, 16);              // sets ZF from the divisor
            em_.jcc(Cond::E, side_exit(i));                   // the interpreter raises the fault
            load(Reg::rax, in.r6.ra);
            em_.shift(Shift::Shl, Reg::rax, 16);
            em_.shift(Shift::Sar, Reg::rax, 16);
            em_.mov(Reg::r11, Reg::rdx);                      // idiv takes rdx: park the window
            em_.cqo();
            em_.idiv(Reg::r10);                               // 64-bit, so MIN_48 / -1 cannot trap
            if (op(i) == OpCode::MOD_INT) em_.mov(Reg::rax, Reg::rdx);
            em_.mov(Reg::rdx, Reg::r11);
            restore_int_tag();
            box_int(); store(in.r6.rd, Reg::rax);
            return true;

        case OpCode::SET_EQ: return set(in, Cond::E);
        case OpCode::SET_LT: return set(in, Cond::L);
        case OpCode::SET_LE: return set(in, Cond::LE);

        case OpCode::J:
            em_.jmp(native(branch_target(i)));
            return false;
        case OpCode::BT:
        case OpCode::BF:
            em_.test_byte_mem(Reg::rdx, slot(in.b1.ra), 1);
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
            em_.jmp(native(call_target(i)));
            return false;
        }
        case OpCode::RESOLVE_CALL: {      // the receiver is the first outgoing argument
            check_stacks(i);
            object(frame_of[i], side_exit(i));
            require_kind(GcObject::KIND_OBJECT, side_exit(i));
            em_.load16(Reg::r10, Reg::rax, PAD);
            em_.alu_imm(Alu::Cmp, Reg::r10, static_cast<int32_t>(vm_.trait_table_width - BUILTIN_COUNT));
            em_.jcc(Cond::AE, side_exit(i));
            const uint16_t* row = vm_.trait_table + static_cast<size_t>(in.prop_slot()) * vm_.trait_table_width;
            em_.mov_imm64(Reg::rax, reinterpret_cast<uint64_t>(row + BUILTIN_COUNT));
            em_.load16_index2(Reg::rax, Reg::rax, Reg::r10);
            em_.alu_imm(Alu::Cmp, Reg::rax, static_cast<int32_t>(vm_.fn_table_size));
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
            load(Reg::rax, in.r6.ra);
            em_.mov_imm64(Reg::r10, bits(Value::fromFunc(0)));
            em_.alu(Alu::Xor, Reg::rax, Reg::r10);
            em_.shift(Shift::Ror, Reg::rax, 8);
            em_.alu_imm(Alu::Cmp, Reg::rax, static_cast<int32_t>(vm_.fn_table_size));
            em_.jcc(Cond::AE, closure);
            function_address();
            push_frame(i);
            no_current_closure();
            jump_to_function();
            em_.bind(closure);
            object(in.r6.ra, side_exit(i));
            require_kind(GcObject::KIND_CLOSURE, side_exit(i));
            em_.load16(Reg::rax, Reg::rax, PAD);
            function_address();
            push_frame(i);
            em_.load(Reg::r10, Reg::rcx, JIT_STATE(current_closure));   // the callee is it now
            em_.load(Reg::rax, Reg::rdx, slot(in.r6.ra) - slot(frame_of[i]));
            em_.store(Reg::r10, 0, Reg::rax);
            jump_to_function();
            return false;
        }
        case OpCode::TCO_CALL:
            clear_slots(in.call.window_size, frame_of[i]);    // what a shrinking frame abandons
            no_current_closure();
            em_.jmp(native(call_target(i)));
            return false;
        case OpCode::RET:
            clear_slots(1, frame_of[i]);                      // the dying frame, except its result
            em_.alu_imm(Alu::Sub, Reg::r8, sizeof(ReturnFrame));
            em_.alu_imm(Alu::Sub, Reg::r9, 1);
            em_.load(Reg::r10, Reg::rcx, JIT_STATE(closure_base));
            em_.load_index8(Reg::rax, Reg::r10, Reg::r9);
            em_.load(Reg::r10, Reg::rcx, JIT_STATE(current_closure));
            em_.store(Reg::r10, 0, Reg::rax);
            // old_ip is code_base + 4 * index and the table holds 8 bytes per index, so with
            // return_table = table - 2 * code_base the entry sits at return_table + 2 * old_ip.
            em_.load(Reg::rax, Reg::r8, static_cast<int32_t>(offsetof(ReturnFrame, old_ip)));
            em_.load(Reg::rdx, Reg::r8, static_cast<int32_t>(offsetof(ReturnFrame, old_window)));
            em_.load(Reg::r10, Reg::rcx, JIT_STATE(return_table));
            em_.jmp_index2(Reg::r10, Reg::rax);
            return false;

        case OpCode::AND_INT:             // the equal tags survive an AND and an OR
        case OpCode::OR_INT:
        case OpCode::XOR_INT: {
            const Alu alu = op(i) == OpCode::AND_INT ? Alu::And : op(i) == OpCode::OR_INT ? Alu::Or : Alu::Xor;
            load(Reg::rax, in.r6.ra);
            em_.alu_mem(alu, Reg::rax, Reg::rdx, slot(in.r6.rb));
            if (alu == Alu::Xor) em_.alu(Alu::Or, Reg::rax, Reg::r11);
            store(in.r6.rd, Reg::rax);
            return true;
        }
        case OpCode::SHL_INT:
        case OpCode::SHR_INT:
        case OpCode::USHR_INT:
            load(Reg::rax, in.r6.ra);
            if (op(i) != OpCode::SHL_INT) {
                em_.shift(Shift::Shl, Reg::rax, 16);
                em_.shift(op(i) == OpCode::SHR_INT ? Shift::Sar : Shift::Shr, Reg::rax, 16);
            }
            load(Reg::r10, in.r6.rb);                         // the CPU takes the count modulo 64
            em_.shift_by(op(i) == OpCode::SHL_INT ? Shift::Shl : op(i) == OpCode::SHR_INT ? Shift::Sar : Shift::Shr,
                         Reg::rax, Reg::rax, Reg::r10);
            box_int(); store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::NEG_INT:
            load(Reg::rax, in.r6.ra);
            em_.neg(Reg::rax);
            box_int(); store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::NOT_BOOL:
            load(Reg::rax, in.r6.ra);
            em_.alu_imm(Alu::Xor, Reg::rax, 1);
            store(in.r6.rd, Reg::rax);
            return true;

        // -0.0 never enters a register, so a sum or difference cannot be -0.0 either.
        case OpCode::ADD: return arithmetic(i, Sse::Add, false);
        case OpCode::SUB: return arithmetic(i, Sse::Sub, false);
        case OpCode::MUL: return arithmetic(i, Sse::Mul, true);
        case OpCode::DIV: return arithmetic(i, Sse::Div, true);
        case OpCode::NEG:                 // 0.0 - x, which unlike a flipped sign is never -0.0
            em_.xor_xmm(Xmm::x0);
            em_.sse_mem(Sse::Sub, Xmm::x0, Reg::rdx, slot(in.r6.ra));
            store_double(i, in.r6.rd);
            return true;
        case OpCode::I2D:
            load(Reg::rax, in.r6.ra);
            sign_extend(Reg::rax);
            em_.xor_xmm(Xmm::x0);                             // no dependency on its old value
            em_.cvtsi2sd(Xmm::x0, Reg::rax);
            em_.movsd_store(Reg::rdx, slot(in.r6.rd), Xmm::x0);
            return true;
        case OpCode::D2I:                 // a NaN, an overflow and a non-Double convert to MIN_64
            em_.movsd_load(Xmm::x0, Reg::rdx, slot(in.r6.ra));
            em_.cvttsd2si(Reg::rax, Xmm::x0);
            em_.mov(Reg::r10, Reg::rax);
            sign_extend(Reg::r10);
            em_.alu(Alu::Cmp, Reg::rax, Reg::r10);
            em_.jcc(Cond::NE, side_exit(i));                  // it does not fit 48 bits
            box_int(); store(in.r6.rd, Reg::rax);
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
            em_.load(Reg::rax, Reg::rax, slot(in.prop_slot()));
            store(in.r6.rd, Reg::rax);
            return true;
        case OpCode::SET_PROP:
            object(in.r6.ra, side_exit(i));
            require_kind(GcObject::KIND_OBJECT, side_exit(i));
            load(Reg::r10, in.r6.rd);
            em_.store(Reg::rax, slot(in.prop_slot()), Reg::r10);
            return true;
        case OpCode::GET_TYPE_ID: {
            const Label none = em_.new_label(), done = em_.new_label();
            object(in.r6.ra, none);
            require_kind(GcObject::KIND_OBJECT, none);
            em_.load16(Reg::rax, Reg::rax, PAD);
            em_.alu(Alu::Or, Reg::rax, Reg::r11);
            em_.jmp(done);
            em_.bind(none);
            em_.mov_imm64(Reg::rax, bits(Value::fromSigned48(-1)));
            em_.bind(done);
            store(in.r6.rd, Reg::rax);
            return true;
        }
        case OpCode::NEW_STRUCT: {        // Heap::alloc_slots, or the interpreter if it is full
            const uint32_t fields = field_count(i);
            const int32_t  total  = static_cast<int32_t>(sizeof(GcObject) + fields * sizeof(Value));
            reserve(i, total, 1);
            em_.mov_imm64(Reg::r11, header(GcObject::KIND_OBJECT, fields * static_cast<uint32_t>(sizeof(Value)),
                                           static_cast<uint16_t>(in.c2.cnst)));
            em_.store(Reg::rax, 0, Reg::r11);
            em_.alu_imm(Alu::Add, Reg::rax, sizeof(GcObject));
            uint32_t f = 0;
            for (; f + 2 <= fields; f += 2) em_.movups_store(Reg::rax, slot(f), Xmm::x4);
            if (f < fields) em_.movsd_store(Reg::rax, slot(f), Xmm::x4);
            em_.mov_imm64(Reg::r10, pointer_tag());
            em_.alu(Alu::Or, Reg::rax, Reg::r10);
            store(in.c2.rd, Reg::rax);
            restore_int_tag();
            return true;
        }

        // The two objects are taken together. When only the header would fit, the interpreter
        // makes both, so a collection falls exactly where it would without generated code.
        case OpCode::VEC_NEW: {
            constexpr int32_t slots = static_cast<int32_t>(VEC_INITIAL_CAP * sizeof(Value));
            static_assert(VEC_INITIAL_CAP % 2 == 0);
            reserve(i, BUFFER_HEADER + static_cast<int32_t>(sizeof(GcObject)) + slots, 2);
            em_.mov_imm64(Reg::r11, header(GcObject::KIND_ARRAY, slots));
            em_.store(Reg::rax, BUFFER_HEADER, Reg::r11);
            for (uint32_t s = 0; s < VEC_INITIAL_CAP; s += 2)
                em_.movups_store(Reg::rax, BUFFER_HEADER + static_cast<int32_t>(sizeof(GcObject)) + slot(s), Xmm::x4);
            buffer_header(GcObject::KIND_VEC, in.r6.rd);
            return true;
        }
        case OpCode::BYTES_NEW_CAP: {     // a small one; r11 = the capacity
            constexpr int32_t words = (BUFFER_HEADER + static_cast<int32_t>(sizeof(GcObject))) / 8;
            load(Reg::r11, in.r6.ra);
            em_.shift(Shift::Shl, Reg::r11, 16);
            em_.shift(Shift::Shr, Reg::r11, 16);
            em_.alu_imm(Alu::Cmp, Reg::r11, MAX_INLINE_BYTES);
            em_.jcc(Cond::A, side_exit(i));                   // a negative one is huge here
            em_.alu_imm(Alu::Add, Reg::r11, 1);               // the trailing NUL
            em_.lea(Reg::r10, Reg::r11, 7);
            em_.shift(Shift::Shr, Reg::r10, 3);
            em_.shift(Shift::Shl, Reg::r10, 3);
            em_.load(Reg::rax, Reg::rcx, JIT_STATE(heap_cursor));
            em_.load(Reg::rax, Reg::rax, 0);
            em_.alu(Alu::Add, Reg::r10, Reg::rax);
            em_.alu_imm(Alu::Add, Reg::r10, words * 8);       // r10 = the end of both objects
            em_.alu_mem(Alu::Cmp, Reg::r10, Reg::rcx, JIT_STATE(heap_limit));
            em_.jcc(Cond::A, side_exit(i));
            em_.store(Reg::rax, BUFFER_HEADER, Reg::r11);     // the size; the other fields join it
            em_.mov_imm64(Reg::r11, header(GcObject::KIND_STRING, 0));
            em_.alu_mem(Alu::Or, Reg::r11, Reg::rax, BUFFER_HEADER);
            em_.store(Reg::rax, BUFFER_HEADER, Reg::r11);
            em_.load(Reg::r11, Reg::rcx, JIT_STATE(heap_cursor));
            em_.store(Reg::r11, 0, Reg::r10);
            em_.load(Reg::r11, Reg::rcx, JIT_STATE(objects_alloced));
            em_.add_mem_imm(Reg::r11, 0, 2);
            em_.load(Reg::r11, Reg::rcx, JIT_STATE(bytes_alloced));
            em_.alu(Alu::Sub, Reg::r10, Reg::rax);
            em_.add_mem(Reg::r11, 0, Reg::r10);
            em_.shift(Shift::Shr, Reg::r10, 3);               // clear the bytes, last word first
            em_.mov_imm64(Reg::r11, 0);
            const Label clear = em_.new_label();
            em_.bind(clear);
            em_.alu_imm(Alu::Sub, Reg::r10, 1);
            em_.store_index8(Reg::rax, Reg::r10, Reg::r11);
            em_.alu_imm(Alu::Cmp, Reg::r10, words);
            em_.jcc(Cond::A, clear);
            buffer_header(GcObject::KIND_BYTES, in.r6.rd);
            return true;
        }

        // The array and vector paths run straight through; the other kinds of collection, which
        // share these opcodes, are emitted out of line, so that they cost the common ones nothing.
        case OpCode::ARRAY_GET: {
            const Label bytes = em_.new_label(), done = em_.new_label();
            element(i, in.r6.ra, in.r6.rb, bytes);
            em_.load_index8(Reg::rax, Reg::rax, Reg::r10);
            store(in.r6.rd, Reg::rax);
            restore_int_tag();
            em_.bind(done);
            out_of_line_.push_back([this, i, in, bytes, done] {
                em_.bind(bytes);
                byte_element(i);
                em_.load8(Reg::rax, Reg::rax, 0);
                store_byte_value(in.r6.rd);
                em_.jmp(done);
            });
            return true;
        }
        case OpCode::ARRAY_SET: {
            const Label bytes = em_.new_label(), done = em_.new_label();
            element(i, in.r6.ra, in.r6.rb, bytes);
            load(Reg::r11, in.r6.rd);
            em_.store_index8(Reg::rax, Reg::r10, Reg::r11);
            em_.bind(done);
            restore_int_tag();
            out_of_line_.push_back([this, i, in, bytes, done] {
                em_.bind(bytes);
                byte_element(i);
                load(Reg::r11, in.r6.rd);
                em_.store8(Reg::rax, 0, Reg::r11);
                em_.jmp(done);
            });
            return true;
        }
        case OpCode::LEN: {
            const Label vec = em_.new_label(), other = em_.new_label(), done = em_.new_label();
            object(in.r6.ra, side_exit(i));
            em_.cmp_byte_mem(Reg::rax, KIND, GcObject::KIND_ARRAY);
            em_.jcc(Cond::NE, vec);
            em_.load32(Reg::rax, Reg::rax, SIZE);
            em_.shift(Shift::Shr, Reg::rax, 3);
            em_.alu(Alu::Or, Reg::rax, Reg::r11);
            em_.jmp(done);
            em_.bind(vec);
            require_kind(GcObject::KIND_VEC, other);
            em_.load(Reg::rax, Reg::rax, slot(VEC_SLOT_COUNT));
            em_.bind(done);
            store(in.r6.rd, Reg::rax);
            out_of_line_.push_back([this, i, other, done] {
                static_assert(BYTES_SLOT_COUNT == MAP_SLOT_COUNT);
                const Label counted = em_.new_label();
                em_.bind(other);
                em_.cmp_byte_mem(Reg::rax, KIND, GcObject::KIND_BYTES);
                em_.jcc(Cond::E, counted);
                em_.cmp_byte_mem(Reg::rax, KIND, GcObject::KIND_MAP);
                em_.jcc(Cond::E, counted);
                require_kind(GcObject::KIND_STRING, side_exit(i));
                em_.load32(Reg::rax, Reg::rax, SIZE);
                em_.alu_imm(Alu::Sub, Reg::rax, 1);           // the trailing NUL
                em_.alu(Alu::Or, Reg::rax, Reg::r11);
                em_.jmp(done);
                em_.bind(counted);
                em_.load(Reg::rax, Reg::rax, slot(BYTES_SLOT_COUNT));
                em_.jmp(done);
            });
            return true;
        }

        case OpCode::VEC_PUSH: {          // while there is room; growing is the interpreter's
            const Label bytes = em_.new_label(), done = em_.new_label();
            vector(i, in.r6.rd, bytes);
            em_.cmp32_mem(Reg::r10, Reg::r11, SIZE);
            em_.jcc(Cond::AE, side_exit(i));
            em_.alu(Alu::Add, Reg::r11, Reg::r10);
            load(Reg::r10, in.r6.ra);
            em_.store(Reg::r11, 0, Reg::r10);
            em_.add_mem_imm(Reg::rax, slot(VEC_SLOT_COUNT), 1);
            em_.bind(done);
            restore_int_tag();
            out_of_line_.push_back([this, i, in, bytes, done] {
                em_.bind(bytes);
                byte_buffer(i);
                em_.alu_imm(Alu::Add, Reg::r10, 1);
                em_.cmp32_mem(Reg::r10, Reg::r11, SIZE);      // the last byte is a trailing NUL
                em_.jcc(Cond::AE, side_exit(i));
                em_.alu(Alu::Add, Reg::r11, Reg::r10);
                load(Reg::r10, in.r6.ra);
                em_.store8(Reg::r11, -1, Reg::r10);
                em_.add_mem_imm(Reg::rax, slot(BYTES_SLOT_COUNT), 1);
                em_.jmp(done);
            });
            return true;
        }
        case OpCode::VEC_POP: {           // the vacated slot must not keep its value alive
            const Label bytes = em_.new_label(), empty = em_.new_label(), done = em_.new_label();
            vector(i, in.r6.ra, bytes);
            em_.jcc(Cond::E, empty);
            em_.alu(Alu::Add, Reg::r11, Reg::r10);
            em_.add_mem_imm(Reg::rax, slot(VEC_SLOT_COUNT), -1);
            em_.load(Reg::rax, Reg::r11, -8);
            em_.mov_imm64(Reg::r10, bits(Value::fromNil()));
            em_.store(Reg::r11, -8, Reg::r10);
            store(in.r6.rd, Reg::rax);
            restore_int_tag();
            em_.bind(done);
            out_of_line_.push_back([this, i, in, bytes, empty, done] {
                em_.bind(bytes);
                byte_buffer(i);
                em_.jcc(Cond::E, empty);
                em_.alu(Alu::Add, Reg::r11, Reg::r10);
                em_.add_mem_imm(Reg::rax, slot(BYTES_SLOT_COUNT), -1);
                em_.load8(Reg::rax, Reg::r11, -1);
                store_byte_value(in.r6.rd);
                em_.jmp(done);
                em_.bind(empty);
                em_.mov_imm64(Reg::rax, bits(Value::fromNil()));
                store(in.r6.rd, Reg::rax);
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
            em_.load(Reg::rax, Reg::rax, slot(MAP_SLOT_BACKING));
            em_.shift(Shift::Shl, Reg::rax, 16);
            em_.shift(Shift::Shr, Reg::rax, 16);
            load(Reg::r10, in.r6.rb);
            sign_extend(Reg::r10);
            em_.load32(Reg::r11, Reg::rax, SIZE);
            em_.shift(Shift::Shr, Reg::r11, PAIR_SHIFT);      // bytes -> pairs
            em_.alu(Alu::Cmp, Reg::r10, Reg::r11);            // unsigned: a negative index fails too
            em_.jcc(Cond::AE, side_exit(i));
            em_.shift(Shift::Shl, Reg::r10, PAIR_SHIFT);
            em_.alu(Alu::Add, Reg::rax, Reg::r10);
            em_.load(Reg::rax, Reg::rax, op(i) == OpCode::MAP_KEY_AT ? 0 : slot(1));
            store(in.r6.rd, Reg::rax);
            restore_int_tag();
            return true;

        case OpCode::LOAD_FN:
            em_.mov_imm64(Reg::rax, bits(Value::fromFunc(static_cast<uint16_t>(in.c2.cnst))));
            store(in.c2.rd, Reg::rax);
            return true;
        case OpCode::LOAD_STR:            // the collector updates these pools: read them now
            return load_pooled(in, vm_.string_pool);
        case OpCode::LOAD_CONST_ARRAY:
            return load_pooled(in, vm_.const_array_pool);

        case OpCode::CALL_NATIVE: {
            const int32_t id = expected_native(i);
            load(Reg::rax, in.r6.ra);
            em_.mov_imm64(Reg::r10, bits(Value::fromSigned48(id)));
            em_.alu(Alu::Cmp, Reg::rax, Reg::r10);
            em_.jcc(Cond::NE, side_exit(i));
            if (id == NATIVE_SQRT) {
                em_.sse_mem(Sse::Sqrt, Xmm::x0, Reg::rdx, slot(in.r6.rb));
                store_double(i, in.r6.rd);
            } else {
                em_.movsd_load(Xmm::x0, Reg::rdx, slot(in.r6.rb));
                em_.ucomisd(Xmm::x0, Xmm::x0);
                em_.jcc(Cond::P, side_exit(i));
                load(Reg::rax, in.r6.rb);
                em_.shift(Shift::Shl, Reg::rax, 1);
                em_.shift(Shift::Shr, Reg::rax, 1);
                store(in.r6.rd, Reg::rax);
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
        em_.mov_imm64(Reg::rax, reinterpret_cast<uint64_t>(map_call_for(op(i))));
        em_.mov_imm64(Reg::r10, original[i]);
        em_.call(call_thunk_);
        em_.shift(Shift::Shl, Reg::rax, 56);                  // a bool is the low byte
        em_.jcc(Cond::E, side_exit(i));
    }

    // Call the MapCall in rax with the instruction word in r10. The only generated code that moves
    // rsp, hence the only one with unwind data. JitCode::run called with an aligned stack and
    // a template called this, so rsp is a multiple of 16 here, as the callee needs it.
    void emit_call_thunk() {
        constexpr uint8_t FRAME = 64, SAVED = 32;             // the callee's 32 bytes, then ours
        em_.bind(call_thunk_);
        em_.sub_rsp(FRAME);
        em_.store_rsp(SAVED,      Reg::rcx);
        em_.store_rsp(SAVED + 8,  Reg::rdx);
        em_.store_rsp(SAVED + 16, Reg::r8);
        em_.store_rsp(SAVED + 24, Reg::r9);
        em_.mov(Reg::rcx, Reg::rdx);
        em_.mov(Reg::rdx, Reg::r10);
        em_.call_reg(Reg::rax);
        em_.load_rsp(Reg::rcx, SAVED);
        em_.load_rsp(Reg::rdx, SAVED + 8);
        em_.load_rsp(Reg::r8,  SAVED + 16);
        em_.load_rsp(Reg::r9,  SAVED + 24);
        load_constants();
        em_.add_rsp(FRAME);
        em_.ret();
        em_.bind(call_thunk_end_);
        // UNWIND_INFO: version 1; a prologue of 4 bytes; one code; no frame register. The code: at
        // offset 4, UWOP_ALLOC_SMALL (2) of FRAME bytes, then the padding to an even count.
        em_.align4();
        em_.bind(unwind_info_);
        em_.data({ 1, 4, 1, 0,  4, static_cast<uint8_t>(((FRAME - 8) / 8) << 4 | 2),  0, 0 });
    }

    // Look the Int key of instruction i up. Falls through when it is there: r8 = its pair, and the
    // cursors r8 and r9 wait in xmm0 and xmm1 (restore_cursors). Goes to `other`, with nothing
    // changed but scratch, for any other key, and to `missing`, cursors saved, for an absent one.
    void find_int_key(size_t i, Label other, Label missing) {
        const Instruction in   = at(i);
        const Label       loop = em_.new_label(), hit = em_.new_label();
        load(Reg::r10, in.r6.rb);
        em_.alu(Alu::Xor, Reg::r10, Reg::r11);
        em_.shift(Shift::Shr, Reg::r10, 48);
        em_.jcc(Cond::NE, other);
        object(in.r6.ra, side_exit(i));
        require_kind(GcObject::KIND_MAP, side_exit(i));
        em_.movq(Xmm::x0, Reg::r8);
        em_.movq(Xmm::x1, Reg::r9);
        em_.load(Reg::r8, Reg::rax, slot(MAP_SLOT_BACKING));
        em_.shift(Shift::Shl, Reg::r8, 16);
        em_.shift(Shift::Shr, Reg::r8, 16);
        em_.load32(Reg::r9, Reg::r8, SIZE);
        em_.alu_imm(Alu::Sub, Reg::r9, 1 << PAIR_SHIFT);      // the index mask, as a byte offset
        // Value::hash(), of which the mask keeps fewer than the 32 bits it returns
        load(Reg::r10, in.r6.rb);
        em_.mov(Reg::r11, Reg::r10);
        mix(30, Value::HASH_MUL_1);
        mix(27, Value::HASH_MUL_2);
        mix(31, 0);
        em_.shift(Shift::Shl, Reg::r10, PAIR_SHIFT);
        em_.alu(Alu::And, Reg::r10, Reg::r9);
        // map_probe(): a tombstone equals neither, so the walk passes it. The load factor
        // guarantees an empty slot.
        em_.bind(loop);
        em_.load_index1(Reg::rax, Reg::r8, Reg::r10);
        em_.alu(Alu::Cmp, Reg::rax, Reg::r11);
        em_.jcc(Cond::E, hit);
        em_.alu_mem(Alu::Cmp, Reg::rax, Reg::rcx, JIT_STATE(undefined));
        em_.jcc(Cond::E, missing);
        em_.alu_imm(Alu::Add, Reg::r10, 1 << PAIR_SHIFT);
        em_.alu(Alu::And, Reg::r10, Reg::r9);
        em_.jmp(loop);
        em_.bind(hit);
        em_.alu(Alu::Add, Reg::r8, Reg::r10);
    }
    void mix(uint8_t n, uint64_t mul) {  // r10 = (r10 ^ (r10 >> n)) * mul, or without the product
        em_.mov(Reg::rax, Reg::r10);
        em_.shift(Shift::Shr, Reg::rax, n);
        em_.alu(Alu::Xor, Reg::r10, Reg::rax);
        if (!mul) return;
        em_.mov_imm64(Reg::rax, mul);
        em_.imul(Reg::r10, Reg::rax);
    }
    void restore_cursors() {
        em_.movq(Reg::r8, Xmm::x0);
        em_.movq(Reg::r9, Xmm::x1);
    }

    void map_header(Instruction in) {    // rax = the map's header, whose kind was checked before
        load(Reg::rax, in.r6.ra);
        em_.shift(Shift::Shl, Reg::rax, 16);
        em_.shift(Shift::Shr, Reg::rax, 16);
    }

    // find_int_key() ended at an empty slot, r8 + r10. Put the new pair there and go to `done`, as
    // map_try_set does. Falls through, nothing changed, if the map holds tombstones -- one of
    // them may be the place to reuse -- or must grow.
    void insert_int_key(Instruction in, Label done) {
        const Label decline = em_.new_label();
        map_header(in);
        em_.load(Reg::r11, Reg::rax, slot(MAP_SLOT_USED));
        em_.alu_mem(Alu::Cmp, Reg::r11, Reg::rax, slot(MAP_SLOT_COUNT));
        em_.jcc(Cond::NE, decline);
        // The load factor: used + 1 > cap * 7 / 10 is, in whole numbers, (used + 1) * 10 > cap * 7.
        em_.shift(Shift::Shl, Reg::r11, 16);
        em_.shift(Shift::Shr, Reg::r11, 16);
        em_.alu_imm(Alu::Add, Reg::r11, 1);
        em_.mov_eax_imm32(10);
        em_.imul(Reg::r11, Reg::rax);
        em_.alu_imm(Alu::Add, Reg::r9, 1 << PAIR_SHIFT);      // the mask is the size less one pair
        em_.shift(Shift::Shr, Reg::r9, PAIR_SHIFT);
        em_.mov_eax_imm32(7);
        em_.imul(Reg::r9, Reg::rax);
        em_.alu(Alu::Cmp, Reg::r11, Reg::r9);
        em_.jcc(Cond::A, decline);
        em_.alu(Alu::Add, Reg::r8, Reg::r10);
        load(Reg::rax, in.r6.rb);
        em_.store(Reg::r8, 0, Reg::rax);
        load(Reg::rax, in.r6.rd);
        em_.store(Reg::r8, slot(1), Reg::rax);
        restore_cursors();
        map_header(in);
        em_.add_mem_imm(Reg::rax, slot(MAP_SLOT_COUNT), 1);
        em_.add_mem_imm(Reg::rax, slot(MAP_SLOT_USED), 1);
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
            load(Reg::rax, in.r6.rd);
            em_.store(Reg::r8, slot(1), Reg::rax);
            restore_cursors();
            break;
        case OpCode::MAP_DELETE:         // as map_delete: the tombstone keeps the chain
            em_.mov_imm64(Reg::rax, bits(Value::tombstone()));
            em_.store(Reg::r8, 0, Reg::rax);
            em_.mov_imm64(Reg::rax, bits(Value::fromNil()));
            em_.store(Reg::r8, slot(1), Reg::rax);
            restore_cursors();
            map_header(in);
            em_.add_mem_imm(Reg::rax, slot(MAP_SLOT_COUNT), -1);
            em_.mov_imm64(Reg::rax, bits(Value::fromBool(true)));
            store(in.r6.rd, Reg::rax);
            break;
        case OpCode::MAP_HAS:
            restore_cursors();
            em_.mov_imm64(Reg::rax, bits(Value::fromBool(true)));
            store(in.r6.rd, Reg::rax);
            break;
        default:
            em_.load(Reg::rax, Reg::r8, slot(1));
            restore_cursors();
            store(in.r6.rd, Reg::rax);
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
                em_.mov_imm64(Reg::rax, bits(o == OpCode::MAP_GET ? Value::fromNil() : Value::fromBool(false)));
                store(in.r6.rd, Reg::rax);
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
        em_.lea(Reg::r10, Reg::rdx, slot(frame_of[i]));
        em_.alu_mem(Alu::Cmp, Reg::r10, Reg::rcx, JIT_STATE(window_limit));
        em_.jcc(Cond::AE, side_exit(i));
        em_.alu_mem(Alu::Cmp, Reg::r8, Reg::rcx, JIT_STATE(rsp_limit));
        em_.jcc(Cond::AE, side_exit(i));
    }
    // Save the caller's state and slide the window past its frame. Keeps r11.
    void push_frame(size_t i) {
        em_.mov_imm64(Reg::rax, reinterpret_cast<uint64_t>(code_base_ + 4 * (i + 1)));
        em_.store(Reg::r8, static_cast<int32_t>(offsetof(ReturnFrame, old_ip)), Reg::rax);
        em_.store(Reg::r8, static_cast<int32_t>(offsetof(ReturnFrame, old_window)), Reg::rdx);
        em_.lea(Reg::rdx, Reg::rdx, slot(frame_of[i]));
        em_.load(Reg::rax, Reg::rcx, JIT_STATE(frame_size_base));
        em_.store_byte_index(Reg::rax, Reg::r9, frame_of[i]);
        em_.load(Reg::r10, Reg::rcx, JIT_STATE(current_closure));
        em_.load(Reg::rax, Reg::r10, 0);
        em_.load(Reg::r10, Reg::rcx, JIT_STATE(closure_base));
        em_.store_index8(Reg::r10, Reg::r9, Reg::rax);
        em_.alu_imm(Alu::Add, Reg::r8, sizeof(ReturnFrame));
        em_.alu_imm(Alu::Add, Reg::r9, 1);
    }
    void function_address() {             // r11 = the native address of function number rax
        em_.mov_imm64(Reg::r10, reinterpret_cast<uint64_t>(fn_native_.data()));
        em_.load_index8(Reg::r11, Reg::r10, Reg::rax);
    }
    void jump_to_function() {
        em_.mov(Reg::rax, Reg::r11);
        restore_int_tag();
        em_.jmp_reg(Reg::rax);
    }

    bool load_pooled(Instruction in, const Value* pool) {
        em_.mov_imm64(Reg::r10, reinterpret_cast<uint64_t>(pool + static_cast<uint16_t>(in.c2.cnst)));
        em_.load(Reg::rax, Reg::r10, 0);
        store(in.c2.rd, Reg::rax);
        return true;
    }

    // ---- doubles ----
    bool arithmetic(size_t i, Sse o, bool may_be_negative_zero) {
        const Instruction in = at(i);
        em_.movsd_load(Xmm::x0, Reg::rdx, slot(in.r6.ra));
        em_.sse_mem(o, Xmm::x0, Reg::rdx, slot(in.r6.rb));
        if (may_be_negative_zero) normalize_zero();
        store_double(i, in.r6.rd);
        return true;
    }
    void compare_num(size_t i, uint32_t a, uint32_t b) {
        em_.movsd_load(Xmm::x0, Reg::rdx, slot(a));
        em_.ucomisd_mem(Xmm::x0, Reg::rdx, slot(b));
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
        em_.setcc_eax(c);
        em_.mov_imm64(Reg::r10, bits(Value::fromBool(false)));
        em_.alu(Alu::Or, Reg::rax, Reg::r10);
        store(rd, Reg::rax);
        return true;
    }

    bool branch(size_t i, Cond c) {
        compare(at(i).b.ra, at(i).b.rb);
        em_.jcc(c, native(branch_target(i)));
        return true;
    }

    // A direct call reaches a named function, which has no captures.
    void no_current_closure() {
        em_.load(Reg::r10, Reg::rcx, JIT_STATE(current_closure));
        em_.mov_imm64(Reg::rax, bits(Value()));
        em_.store(Reg::r10, 0, Reg::rax);
    }

    // Copy the code into executable memory and resolve the per-instruction addresses. The
    // pages are never writable and executable at the same time.
    bool publish() {
        const std::vector<uint8_t>& bytes = em_.finish();
        code_size_ = bytes.size();
#if SKARN_HAS_JIT
        code_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, code_size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!code_) return false;
        std::memcpy(code_, bytes.data(), code_size_);
        DWORD old = 0;
        if (!VirtualProtect(code_, code_size_, PAGE_EXECUTE_READ, &old)) return false;
        FlushInstructionCache(GetCurrentProcess(), code_, code_size_);
        unwind_.BeginAddress = static_cast<DWORD>(em_.offset_of(call_thunk_));
        unwind_.EndAddress   = static_cast<DWORD>(em_.offset_of(call_thunk_end_));
        unwind_.UnwindData   = static_cast<DWORD>(em_.offset_of(unwind_info_));
        unwind_registered_   = RtlAddFunctionTable(&unwind_, 1, reinterpret_cast<DWORD64>(code_)) != 0;
        if (!unwind_registered_) return false;
#endif
        native_.resize(original.size());
        for (size_t i = 0; i < native_.size(); ++i)
            native_[i] = code_ + em_.offset_of(translated_[i] ? body_[i] : exit_[i]);
        for (size_t f = 0; f < fn_native_.size(); ++f) fn_native_[f] = native_[vm_.fn_table[f].code_offset];
        state.return_table = reinterpret_cast<uint64_t>(native_.data())
                           - 2 * reinterpret_cast<uint64_t>(code_base_);
        return true;
    }

    #undef JIT_STATE
};

} // namespace vm_jit
