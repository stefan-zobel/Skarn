#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "JitOps.h"

// =============================================================================
// A64Emitter.h -- the arm64 encoder of the baseline translator (Jit.h); its operations are
// described in JitOps.h.
//
// Generated code uses registers a function may clobber and nothing else. x16 and x17 belong to
// the encoder: x16 holds a value or an immediate, x17 an address, for the operations that take
// more than one instruction here. x18 is the platform's and is never touched.
// Like X64Emitter.h this is portable C++ that produces bytes in a host buffer.
//
// A conditional branch reaches 1 MB. If one must go farther, resolve() says so, and after
// restart(true) every conditional branch is emitted as a skip over an unconditional one, which
// reaches 128 MB.
// =============================================================================
namespace vm_jit {

class A64Emitter {
public:
    using Label = uint32_t;

    enum class Reg : uint8_t { A = 8, B = 9, Tag = 10, State = 11, Window = 12, Frames = 13, Depth = 14 };
    enum class Fp  : uint8_t { F0 = 0, F1 = 1, Undef = 4, Zero = 5 };

    Label new_label() { labels_.push_back(UNBOUND); return static_cast<Label>(labels_.size() - 1); }
    void  bind(Label l) { assert(labels_[l] == UNBOUND); labels_[l] = code_.size(); }
    // A place outside this code, `offset` bytes from its first one: negative for what lies before it.
    void  bind_outside(Label l, int64_t offset) { assert(labels_[l] == UNBOUND); labels_[l] = static_cast<size_t>(offset); }
    [[nodiscard]] size_t offset_of(Label l) const { assert(labels_[l] != UNBOUND); return labels_[l]; }
    [[nodiscard]] size_t size() const { return code_.size(); }

    // Resolve every branch, once the last label is bound. False = one does not reach.
    [[nodiscard]] bool resolve() {
        for (const Fixup& f : fixups_) {
            const int64_t words = (static_cast<int64_t>(offset_of(f.target)) - static_cast<int64_t>(f.at)) / 4;
            const int64_t reach = int64_t{ 1 } << (f.bits - 1);
            if (words < -reach || words >= reach) return false;
            uint32_t w = 0;
            std::memcpy(&w, code_.data() + f.at, 4);
            w |= (static_cast<uint32_t>(words) & ((1u << f.bits) - 1)) << (f.bits == 26 ? 0 : 5);
            std::memcpy(code_.data() + f.at, &w, 4);
        }
        fixups_.clear();
        return true;
    }
    [[nodiscard]] const std::vector<uint8_t>& code() const { return code_; }
    void restart(bool far_branches) { code_.clear(); labels_.clear(); fixups_.clear(); far_ = far_branches; }

    // ---- moves ----
    void mov(Reg dst, Reg src)               { mov_x(n(dst), n(src)); }
    void load(Reg dst, Reg base, int32_t d)  { mem(LDR_X, n(dst), base, d); }
    void store(Reg base, int32_t d, Reg src) { mem(STR_X, n(src), base, d); }
    void lea(Reg dst, Reg base, int32_t d)   { add_const(n(dst), n(base), d); }
    void mov_imm64(Reg dst, uint64_t v)      { constant(n(dst), v); }
    void mov_a_imm32(uint32_t v)             { constant(n(Reg::A), v); }

    // ---- indexed by a register: base + index * 8, * 2 or * 1 ----
    void load_index8(Reg dst, Reg base, Reg index)     { rrr(0xF8607800, n(dst), n(base), n(index)); }
    void store_index8(Reg base, Reg index, Reg src)    { rrr(0xF8207800, n(src), n(base), n(index)); }
    void store_byte_index(Reg base, Reg index, uint8_t v) { constant(X16, v); rrr(0x38206800, X16, n(base), n(index)); }
    void load_index1(Reg dst, Reg base, Reg index)     { rrr(0xF8606800, n(dst), n(base), n(index)); }
    void load16_index2(Reg dst, Reg base, Reg index)   { rrr(0x78607800, n(dst), n(base), n(index)); }

    // ---- NaN boxing ----
    void low48(Reg r)  { bitfield(0xD3400000, n(r), n(r), 0, 47); }       // the payload, unsigned
    void sign48(Reg r) { bitfield(0x93400000, n(r), n(r), 0, 47); }       // the payload, signed

    // ---- narrower than 64 bits: a load zero-extends ----
    void load16(Reg dst, Reg base, int32_t d) { mem(LDR_H, n(dst), base, d); }
    void load32(Reg dst, Reg base, int32_t d) { mem(LDR_W, n(dst), base, d); }
    void load8(Reg dst, Reg base, int32_t d)  { mem(LDR_B, n(dst), base, d); }
    void store8(Reg base, int32_t d, Reg src) { mem(STR_B, n(src), base, d); }
    void cmp32_mem(Reg a, Reg base, int32_t d) { mem(LDR_W, X16, base, d); rrr(0x6B000000, ZR, n(a), X16); }
    void cmp_byte_mem(Reg base, int32_t d, uint8_t v) {
        mem(LDR_B, X16, base, d);
        u32(0x7100001Fu | (uint32_t{ v } << 10) | (X16 << 5));
    }

    // ---- scalar doubles ----
    void load_fp(Fp dst, Reg base, int32_t d)     { mem(LDR_D, n(dst), base, d); }
    void store_fp(Reg base, int32_t d, Fp src)    { mem(STR_D, n(src), base, d); }
    void fp(FpOp op, Fp dst, Fp src)              { fp_op(op, n(dst), n(src)); }
    void fp_mem(FpOp op, Fp dst, Reg base, int32_t d) { mem(LDR_D, V16, base, d); fp_op(op, n(dst), V16); }
    void fcmp(Fp a, Fp b)                         { rrr(0x1E602000, 0, n(a), n(b)); }
    void fcmp_mem(Fp a, Reg base, int32_t d)      { mem(LDR_D, V16, base, d); rrr(0x1E602000, 0, n(a), V16); }
    void fp_zero(Fp x)                            { rr(0x9E670000, n(x), ZR); }
    void int_to_fp(Fp dst, Reg src)               { rr(0x9E620000, n(dst), n(src)); }
    // Truncated to 64 bits and saturating. A NaN would give 0, hence the branch.
    void fp_to_int(Reg dst, Fp src, Label not_a_number) {
        fcmp(src, src);
        jcc(Cond::P, not_a_number);
        rr(0x9E780000, n(dst), n(src));
    }
    void move_bits(Fp dst, Reg src)               { rr(0x9E670000, n(dst), n(src)); }
    void move_bits(Reg dst, Fp src)               { rr(0x9E660000, n(dst), n(src)); }
    // both halves of x = its low half; then 16 bytes stored at once
    void dup_low(Fp x)                            { rr(0x4E080400, n(x), n(x)); }
    void store_fp2(Reg base, int32_t d, Fp src)   { mem(STR_Q, n(src), base, d); }

    // ---- arithmetic ----
    void alu(Alu op, Reg dst, Reg src)            { alu_x(op, n(dst), n(src)); }
    void alu_mem(Alu op, Reg dst, Reg base, int32_t d) { mem(LDR_X, X16, base, d); alu_x(op, n(dst), X16); }
    void alu_imm(Alu op, Reg dst, int32_t v) {
        const uint32_t r = n(dst);
        if (op == Alu::Add) { add_const(r, r, v); return; }
        if (op == Alu::Sub) { add_const(r, r, -v); return; }
        if (op == Alu::Cmp && v >= 0 && v < 4096) { u32(0xF100001Fu | (static_cast<uint32_t>(v) << 10) | (r << 5)); return; }
        constant(X16, static_cast<uint64_t>(int64_t{ v }));
        alu_x(op, r, X16);
    }
    void mul(Reg dst, Reg src)                 { rrr(0x9B007C00, n(dst), n(dst), n(src)); }
    void mul_mem(Reg dst, Reg base, int32_t d) { mem(LDR_X, X16, base, d); rrr(0x9B007C00, n(dst), n(dst), X16); }
    void shift(Shift op, Reg dst, uint8_t by) {
        const uint32_t r = n(dst), s = by;
        assert(s > 0 && s < 64);
        switch (op) {
        case Shift::Shl: bitfield(0xD3400000, r, r, 64 - s, 63 - s); break;
        case Shift::Shr: bitfield(0xD3400000, r, r, s, 63); break;
        case Shift::Sar: bitfield(0x93400000, r, r, s, 63); break;
        case Shift::Ror: u32(0x93C00000u | (r << 16) | (s << 10) | (r << 5) | r); break;
        }
    }
    void shift_by(Shift op, Reg dst, Reg src, Reg count) {        // by the low six bits of count
        assert(op != Shift::Ror);
        rrr(op == Shift::Shl ? 0x9AC02000 : op == Shift::Shr ? 0x9AC02400 : 0x9AC02800, n(dst), n(src), n(count));
    }
    void neg(Reg dst)                          { rrr(0xCB000000, n(dst), ZR, n(dst)); }
    void add_mem(Reg base, int32_t d, Reg src) {
        mem(LDR_X, X16, base, d);
        rrr(0x8B000000, X16, X16, n(src));
        mem(STR_X, X16, base, d);
    }
    void add_mem_imm(Reg base, int32_t d, int32_t v) {
        assert(v > -4096 && v < 4096);
        mem(LDR_X, X16, base, d);
        add_const(X16, X16, v);
        mem(STR_X, X16, base, d);
    }
    void divide(bool remainder) {                                 // A = A / B or A % B, signed
        const uint32_t a = n(Reg::A), b = n(Reg::B);
        rrr(0x9AC00C00, remainder ? X16 : a, a, b);               // sdiv
        if (remainder) u32(0x9B008000u | (b << 16) | (a << 10) | (X16 << 5) | a);   // a - x16 * b
    }

    // ---- flags ----
    void setcc_a(Cond c) { u32(0x1A9F07E0u | ((code_of(c) ^ 1u) << 12) | n(Reg::A)); }     // A = c ? 1 : 0
    void test_byte_mem(Reg base, int32_t d, uint8_t mask) {
        assert(mask == 1); (void)mask;
        mem(LDR_B, X16, base, d);
        u32(0x7200001Fu | (X16 << 5));
    }

    // ---- control ----
    void jmp(Label l)                     { fix(l, 26); u32(0x14000000); }
    void jcc(Cond c, Label l)             { branch(0x54000000u | code_of(c), 1u, l); }
    void jump_if_zero(Reg r, Label l)     { branch(0xB4000000u | n(r), 1u << 24, l); }
    void jump_if_not_zero(Reg r, Label l) { branch(0xB5000000u | n(r), 1u << 24, l); }
    void jmp_reg(Reg r)                   { u32(0xD61F0000u | (n(r) << 5)); }
    void jmp_table(Reg base, Reg index) {                         // to the address at base + index * 2
        u32(0x8B000400u | (n(index) << 16) | (n(base) << 5) | X17);
        u32(0xF9400000u | (X17 << 5) | X16);
        u32(0xD61F0000u | (X16 << 5));
    }
    void call(Label l)                    { fix(l, 26); u32(0x94000000); }

    // ---- entry, exit and the call to C++ ----
    // Entered as uint32_t (JitState* x0, const void* target x1). The frame record keeps the return
    // address, which a call from generated code overwrites, and leaves x29 valid throughout.
    void enter() {
        u32(0xA9BF7BFD);                                          // stp x29, x30, [sp, #-16]!
        u32(0x910003FD);                                          // mov x29, sp
        mov_x(n(Reg::State), 0);
        mov_x(n(Reg::A), 1);
    }
    void leave() {
        mov_x(0, n(Reg::A));
        u32(0xA8C17BFD);                                          // ldp x29, x30, [sp], #16
        u32(0xD65F03C0);                                          // ret
    }
    // The routine through which every call to C++ passes: call the function in A with (Window, B)
    // and leave its result in A.
    void begin_helper_call() {
        u32(0xA9BD7BFD);                                          // stp x29, x30, [sp, #-48]!
        u32(0x910003FD);                                          // mov x29, sp
        pair(0xA9000000, Reg::State, Reg::Window, 16);
        pair(0xA9000000, Reg::Frames, Reg::Depth, 32);
        mov_x(0, n(Reg::Window));
        mov_x(1, n(Reg::B));
        u32(0xD63F0000u | (n(Reg::A) << 5));                      // blr
        mov_x(n(Reg::A), 0);
        pair(0xA9400000, Reg::State, Reg::Window, 16);
        pair(0xA9400000, Reg::Frames, Reg::Depth, 32);
    }
    void end_helper_call() {
        u32(0xA8C37BFD);                                          // ldp x29, x30, [sp], #48
        u32(0xD65F03C0);                                          // ret
    }
    void unwind_info(Label here) { bind(here); }                  // none is needed, see Jit.h

private:
    static constexpr size_t   UNBOUND = size_t{ 1 } << 62;
    static constexpr uint32_t X16 = 16, X17 = 17, ZR = 31, V16 = 16, SP = 31;
    struct Fixup { size_t at; Label target; uint32_t bits; };     // a word offset of that many bits

    // A load or store: with a scaled unsigned offset, and with a signed one of nine bits.
    struct Mem { uint32_t scaled, unscaled; int32_t size; };
    static constexpr Mem LDR_X{ 0xF9400000, 0xF8400000, 8 }, STR_X{ 0xF9000000, 0xF8000000, 8 },
                         LDR_W{ 0xB9400000, 0xB8400000, 4 }, LDR_H{ 0x79400000, 0x78400000, 2 },
                         LDR_B{ 0x39400000, 0x38400000, 1 }, STR_B{ 0x39000000, 0x38000000, 1 },
                         LDR_D{ 0xFD400000, 0xFC400000, 8 }, STR_D{ 0xFD000000, 0xFC000000, 8 },
                         STR_Q{ 0x3D800000, 0x3C800000, 16 };

    std::vector<uint8_t> code_;
    std::vector<size_t>  labels_;
    std::vector<Fixup>   fixups_;
    bool                 far_ = false;

    static constexpr uint32_t n(Reg r) { return static_cast<uint32_t>(r); }
    static constexpr uint32_t n(Fp r)  { return static_cast<uint32_t>(r); }

    // After a comparison of doubles a "less" clears C, so the unsigned conditions order them.
    static constexpr uint32_t code_of(Cond c) {
        switch (c) {
        case Cond::E:  return 0;   case Cond::NE: return 1;
        case Cond::AE: return 2;   case Cond::B:  return 3;
        case Cond::P:  return 6;
        case Cond::A:  return 8;   case Cond::BE: return 9;
        case Cond::GE: return 10;  case Cond::L:  return 11;
        case Cond::LE: return 13;
        }
        return 14;
    }

    void u32(uint32_t w) {                                        // the host is little-endian, as the target is
        const size_t at = code_.size();
        code_.resize(at + 4);
        std::memcpy(code_.data() + at, &w, 4);
    }
    void fix(Label l, uint32_t bits) { fixups_.push_back({ code_.size(), l, bits }); }
    void branch(uint32_t w, uint32_t invert, Label l) {
        if (far_) { u32((w ^ invert) | (2u << 5)); jmp(l); return; }
        fix(l, 19);
        u32(w);
    }

    void rr(uint32_t w, uint32_t rd, uint32_t rn)               { u32(w | (rn << 5) | rd); }
    void rrr(uint32_t w, uint32_t rd, uint32_t rn, uint32_t rm) { u32(w | (rm << 16) | (rn << 5) | rd); }
    void mov_x(uint32_t rd, uint32_t rm)                        { rrr(0xAA000000, rd, ZR, rm); }
    void bitfield(uint32_t w, uint32_t rd, uint32_t rn, uint32_t immr, uint32_t imms) {
        u32(w | (immr << 16) | (imms << 10) | (rn << 5) | rd);
    }
    void pair(uint32_t w, Reg a, Reg b, uint32_t d) { u32(w | ((d / 8) << 15) | (n(b) << 10) | (SP << 5) | n(a)); }

    void alu_x(Alu op, uint32_t dst, uint32_t src) {
        switch (op) {
        case Alu::Add: rrr(0x8B000000, dst, dst, src); break;
        case Alu::Or:  rrr(0xAA000000, dst, dst, src); break;
        case Alu::And: rrr(0x8A000000, dst, dst, src); break;
        case Alu::Sub: rrr(0xCB000000, dst, dst, src); break;
        case Alu::Xor: rrr(0xCA000000, dst, dst, src); break;
        case Alu::Cmp: rrr(0xEB000000, ZR, dst, src); break;
        }
    }
    void fp_op(FpOp op, uint32_t dst, uint32_t src) {
        switch (op) {
        case FpOp::Sqrt: rr(0x1E61C000, dst, src); break;
        case FpOp::Add:  rrr(0x1E602800, dst, dst, src); break;
        case FpOp::Mul:  rrr(0x1E600800, dst, dst, src); break;
        case FpOp::Sub:  rrr(0x1E603800, dst, dst, src); break;
        case FpOp::Div:  rrr(0x1E601800, dst, dst, src); break;
        }
    }

    // rd = v, from the sixteen-bit pieces that differ from the more frequent of 0 and 0xFFFF.
    void constant(uint32_t rd, uint64_t v) {
        int zeros = 0, ones = 0;
        for (uint32_t k = 0; k < 4; ++k) {
            const uint64_t piece = (v >> (16 * k)) & 0xFFFF;
            zeros += piece == 0; ones += piece == 0xFFFF;
        }
        const bool     inverted = ones > zeros;
        const uint32_t skip     = inverted ? 0xFFFF : 0;
        bool first = true;
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t piece = static_cast<uint32_t>((v >> (16 * k)) & 0xFFFF);
            if (piece == skip) continue;
            const uint32_t w  = !first ? 0xF2800000u : inverted ? 0x92800000u : 0xD2800000u;   // movk, movn, movz
            const uint32_t im = first && inverted ? piece ^ 0xFFFF : piece;
            u32(w | (k << 21) | (im << 5) | rd);
            first = false;
        }
        if (first) u32((inverted ? 0x92800000u : 0xD2800000u) | rd);
    }
    void add_const(uint32_t rd, uint32_t rn, int32_t v) {
        if (v >= 0 && v < 4096)      u32(0x91000000u | (static_cast<uint32_t>(v) << 10) | (rn << 5) | rd);
        else if (v < 0 && v > -4096) u32(0xD1000000u | (static_cast<uint32_t>(-v) << 10) | (rn << 5) | rd);
        else {
            assert(rn != X17);
            constant(X17, static_cast<uint64_t>(int64_t{ v }));
            rrr(0x8B000000, rd, rn, X17);
        }
    }
    void mem(const Mem& m, uint32_t rt, Reg base, int32_t d) {
        if (d >= 0 && d % m.size == 0 && d / m.size < 4096) {
            u32(m.scaled | (static_cast<uint32_t>(d / m.size) << 10) | (n(base) << 5) | rt);
        } else if (d >= -256 && d < 256) {
            u32(m.unscaled | ((static_cast<uint32_t>(d) & 0x1FF) << 12) | (n(base) << 5) | rt);
        } else {
            add_const(X17, n(base), d);
            u32(m.scaled | (X17 << 5) | rt);
        }
    }
};

} // namespace vm_jit
