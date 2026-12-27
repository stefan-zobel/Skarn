#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "JitOps.h"

// =============================================================================
// X64Emitter.h -- the x86-64 encoder of the baseline translator (Jit.h); its operations are
// described in JitOps.h.
//
// It knows only the instruction forms that translator uses, and only the registers a
// Windows x64 LEAF function may clobber (see Jit.h for why the generated code is a leaf).
// The forms with rsp are for the one routine there that is none.
// It produces bytes in a host buffer and touches no executable memory, so it is ordinary
// portable C++ and its encodings can be checked on any platform.
//
// Branches always take the rel32 form: a one-pass encoder then needs no size relaxation.
// =============================================================================
namespace vm_jit {

class X64Emitter {
public:
    using Label = uint32_t;

    enum class Reg : uint8_t { A = 0, State = 1, Window = 2, Frames = 8, Depth = 9, B = 10, Tag = 11,
                               rax = A, rcx = State, rdx = Window, r8 = Frames, r9 = Depth, r10 = B, r11 = Tag };
    enum class Fp  : uint8_t { F0 = 0, F1 = 1, Undef = 4, Zero = 5 };

    Label new_label() { labels_.push_back(UNBOUND); return static_cast<Label>(labels_.size() - 1); }
    void  bind(Label l) { assert(labels_[l] == UNBOUND); labels_[l] = code_.size(); }
    // A place outside this code, `offset` bytes from its first one: negative for what lies before it.
    void  bind_outside(Label l, int64_t offset) { assert(labels_[l] == UNBOUND); labels_[l] = static_cast<size_t>(offset); }
    [[nodiscard]] size_t offset_of(Label l) const { assert(labels_[l] != UNBOUND); return labels_[l]; }
    [[nodiscard]] size_t size() const { return code_.size(); }

    // Resolve every branch, once the last label is bound. False = one does not reach, which on
    // this machine cannot happen below 2 GB of code.
    [[nodiscard]] bool resolve() {
        for (const Fixup& f : fixups_) {
            const int64_t rel = static_cast<int64_t>(offset_of(f.target)) - static_cast<int64_t>(f.at + 4);
            if (rel < INT32_MIN || rel > INT32_MAX) return false;
            const int32_t rel32 = static_cast<int32_t>(rel);
            std::memcpy(code_.data() + f.at, &rel32, 4);
        }
        fixups_.clear();
        return true;
    }
    [[nodiscard]] const std::vector<uint8_t>& code() const { return code_; }
    void restart(bool /*far_branches*/) { code_.clear(); labels_.clear(); fixups_.clear(); }

    // ---- moves ----
    void mov(Reg dst, Reg src)                { rex_w(src, dst); u8(0x89); modrm_reg(low(src), dst); }
    void load(Reg dst, Reg base, int32_t d)   { rex_w(dst, base); u8(0x8B); modrm_mem(low(dst), base, d); }
    void store(Reg base, int32_t d, Reg src)  { rex_w(src, base); u8(0x89); modrm_mem(low(src), base, d); }
    void lea(Reg dst, Reg base, int32_t d)    { rex_w(dst, base); u8(0x8D); modrm_mem(low(dst), base, d); }
    void mov_imm64(Reg dst, uint64_t v) {
        u8(static_cast<uint8_t>(0x48 | (high(dst) ? 1 : 0)));
        u8(static_cast<uint8_t>(0xB8 | low(dst)));
        put(&v, 8);
    }
    void mov_a_imm32(uint32_t v)            { u8(0xB8); put(&v, 4); }

    // ---- indexed by a register: base + index * 8, and a byte at base + index ----
    void load_index8(Reg dst, Reg base, Reg index)  { rex_wx(dst, index, base); u8(0x8B); sib(low(dst), 3, index, base); }
    void store_index8(Reg base, Reg index, Reg src) { rex_wx(src, index, base); u8(0x89); sib(low(src), 3, index, base); }
    void store_byte_index(Reg base, Reg index, uint8_t v) {
        rex_x(index, base); u8(0xC6); sib(0, 0, index, base); u8(v);
    }

    void load_index1(Reg dst, Reg base, Reg index)  { rex_wx(dst, index, base); u8(0x8B); sib(low(dst), 0, index, base); }
    void load16_index2(Reg dst, Reg base, Reg index) {
        rex_wx(dst, index, base); u8(0x0F); u8(0xB7); sib(low(dst), 1, index, base);
    }

    // ---- NaN boxing ----
    void low48(Reg r)  { shift(Shift::Shl, r, 16); shift(Shift::Shr, r, 16); }      // the payload, unsigned
    void sign48(Reg r) { shift(Shift::Shl, r, 16); shift(Shift::Sar, r, 16); }      // the payload, signed

    // ---- narrower than 64 bits: a load zero-extends ----
    void load16(Reg dst, Reg base, int32_t d) { rex_w(dst, base); u8(0x0F); u8(0xB7); modrm_mem(low(dst), base, d); }
    void load32(Reg dst, Reg base, int32_t d) {
        const uint8_t r = static_cast<uint8_t>(0x40 | (high(dst) ? 4 : 0) | (high(base) ? 1 : 0));
        if (r != 0x40) u8(r);
        u8(0x8B); modrm_mem(low(dst), base, d);
    }
    void cmp32_mem(Reg a, Reg base, int32_t d) {
        const uint8_t r = static_cast<uint8_t>(0x40 | (high(a) ? 4 : 0) | (high(base) ? 1 : 0));
        if (r != 0x40) u8(r);
        u8(0x3B); modrm_mem(low(a), base, d);
    }
    void load8(Reg dst, Reg base, int32_t d) {
        const uint8_t r = static_cast<uint8_t>(0x40 | (high(dst) ? 4 : 0) | (high(base) ? 1 : 0));
        if (r != 0x40) u8(r);
        u8(0x0F); u8(0xB6); modrm_mem(low(dst), base, d);
    }
    void store8(Reg base, int32_t d, Reg src) {       // the low byte of src
        const uint8_t r = static_cast<uint8_t>(0x40 | (high(src) ? 4 : 0) | (high(base) ? 1 : 0));
        if (r != 0x40) u8(r);
        u8(0x88); modrm_mem(low(src), base, d);
    }
    void cmp_byte_mem(Reg base, int32_t d, uint8_t v) {
        if (high(base)) u8(0x41);
        u8(0x80); modrm_mem(7, base, d); u8(v);
    }

    // ---- scalar doubles ----
    void load_fp(Fp dst, Reg base, int32_t d)        { sse_mem(0xF2, 0x10, dst, base, d); }
    void store_fp(Reg base, int32_t d, Fp src)       { sse_mem(0xF2, 0x11, src, base, d); }
    void fp(FpOp op, Fp dst, Fp src)                 { sse_reg(0xF2, digit(op), dst, src); }
    void fp_mem(FpOp op, Fp dst, Reg base, int32_t d) { sse_mem(0xF2, digit(op), dst, base, d); }
    void fcmp(Fp a, Fp b)                            { sse_reg(0x66, 0x2E, a, b); }
    void fcmp_mem(Fp a, Reg base, int32_t d)         { sse_mem(0x66, 0x2E, a, base, d); }
    void fp_zero(Fp x)                               { u8(0x0F); u8(0x57); u8(modrm_xmm(x, static_cast<uint8_t>(x))); }
    void int_to_fp(Fp dst, Reg src)  { u8(0xF2); rex_w(Reg::rax, src); u8(0x0F); u8(0x2A); u8(modrm_xmm(dst, low(src))); }
    // Truncated to 64 bits. A NaN and what does not fit give MIN_64, so `not_a_number` is not needed.
    void fp_to_int(Reg dst, Fp src, Label /*not_a_number*/) { u8(0xF2); rex_w(dst, Reg::rax); u8(0x0F); u8(0x2C); modrm_reg_xmm(low(dst), src); }
    void move_bits(Fp dst, Reg src)      { u8(0x66); rex_w(Reg::rax, src); u8(0x0F); u8(0x6E); u8(modrm_xmm(dst, low(src))); }
    void move_bits(Reg dst, Fp src)      { u8(0x66); rex_w(Reg::rax, dst); u8(0x0F); u8(0x7E); u8(modrm_xmm(src, low(dst))); }
    // both halves of dst = its low half; then 16 bytes stored at once
    void dup_low(Fp x)                               { sse_reg(0x66, 0x6C, x, x); }
    void store_fp2(Reg base, int32_t d, Fp src)      { sse_mem(0, 0x11, src, base, d); }

    // ---- arithmetic ----
    void alu(Alu op, Reg dst, Reg src) {
        rex_w(src, dst); u8(static_cast<uint8_t>((digit(op) << 3) | 1)); modrm_reg(low(src), dst);
    }
    void alu_mem(Alu op, Reg dst, Reg base, int32_t d) {
        rex_w(dst, base); u8(static_cast<uint8_t>((digit(op) << 3) | 3)); modrm_mem(low(dst), base, d);
    }
    void alu_imm(Alu op, Reg dst, int32_t v) {
        rex_w(Reg::rax, dst);
        if (v >= -128 && v <= 127) { u8(0x83); modrm_reg(digit(op), dst); u8(static_cast<uint8_t>(v)); }
        else                       { u8(0x81); modrm_reg(digit(op), dst); put(&v, 4); }
    }
    void mul(Reg dst, Reg src)                     { rex_w(dst, src); u8(0x0F); u8(0xAF); modrm_reg(low(dst), src); }
    void mul_mem(Reg dst, Reg base, int32_t d)     { rex_w(dst, base); u8(0x0F); u8(0xAF); modrm_mem(low(dst), base, d); }
    void shift(Shift op, Reg dst, uint8_t n) {
        rex_w(Reg::rax, dst); u8(0xC1); modrm_reg(digit(op), dst); u8(n);
        flags_of_ = dst;
    }
    // BMI2: dst = src shifted by the low six bits of ANY register, not only cl; no flags.
    void shift_by(Shift op, Reg dst, Reg src, Reg count) {
        const uint8_t pp = op == Shift::Shl ? 1 : op == Shift::Sar ? 2 : 3;      // shlx, sarx, shrx
        u8(0xC4);
        u8(static_cast<uint8_t>((high(dst) ? 0 : 0x80) | 0x40 | (high(src) ? 0 : 0x20) | 2));
        u8(static_cast<uint8_t>(0x80 | ((~static_cast<uint8_t>(count) & 0xF) << 3) | pp));
        u8(0xF7); u8(static_cast<uint8_t>(0xC0 | (low(dst) << 3) | low(src)));
    }
    void neg(Reg dst)                              { rex_w(Reg::rax, dst); u8(0xF7); modrm_reg(3, dst); }
    void add_mem(Reg base, int32_t d, Reg src)  { rex_w(src, base); u8(0x01); modrm_mem(low(src), base, d); }
    void add_mem_imm(Reg base, int32_t d, int32_t v) {
        rex_w(Reg::rax, base); u8(0x81); modrm_mem(0, base, d); put(&v, 4);
    }
    void cqo()                                  { u8(0x48); u8(0x99); }
    void idiv(Reg divisor)                      { rex_w(Reg::rax, divisor); u8(0xF7); modrm_reg(7, divisor); }
    void divide(bool remainder) {               // A = A / B or A % B, signed; destroys Tag
        mov(Reg::r11, Reg::rdx);                // idiv takes rdx: park the window
        cqo();
        idiv(Reg::r10);
        if (remainder) mov(Reg::rax, Reg::rdx);
        mov(Reg::rdx, Reg::r11);
    }

    // ---- flags ----
    void setcc_a(Cond c)                      // al = c ? 1 : 0, zero-extended into rax
        { u8(0x0F); u8(static_cast<uint8_t>(0x90 | digit(c))); u8(0xC0); u8(0x0F); u8(0xB6); u8(0xC0); }
    void test_byte_mem(Reg base, int32_t d, uint8_t mask) {
        if (high(base)) u8(0x41);
        u8(0xF6); modrm_mem(0, base, d); u8(mask);
    }

    // ---- control ----
    void jmp(Label l)          { u8(0xE9); fix(l); }
    void jcc(Cond c, Label l)  { u8(0x0F); u8(static_cast<uint8_t>(0x80 | digit(c))); fix(l); }
    // Whether the value just computed is zero. The shifts, which are all that precede one of
    // these, have set the flags already.
    void jump_if_zero(Reg r, Label l)     { assert(r == flags_of_); (void)r; jcc(Cond::E, l); }
    void jump_if_not_zero(Reg r, Label l) { assert(r == flags_of_); (void)r; jcc(Cond::NE, l); }
    void jmp_reg(Reg r)        { if (high(r)) u8(0x41); u8(0xFF); modrm_reg(4, r); }
    void jmp_table(Reg base, Reg index) { rex_x(index, base); u8(0xFF); sib(4, 1, index, base); }
    void ret()                 { u8(0xC3); }
    void call(Label l)         { u8(0xE8); fix(l); }
    void call_reg(Reg r)       { if (high(r)) u8(0x41); u8(0xFF); modrm_reg(2, r); }

    // ---- entry, exit and the call to C++ ----
    // Generated code is entered as uint32_t (JitState* rcx, const void* target rdx) and is a
    // leaf from there on: State is in place, the target goes to A.
    void enter() { mov(Reg::rax, Reg::rdx); }
    void leave() { ret(); }

    // The routine through which every call to C++ passes: call the function in A with (Window, B)
    // and leave its result in A. The only generated code that moves rsp, hence the only one with
    // unwind data. The caller of enter() had an aligned stack and a template called this, so rsp
    // is a multiple of 16 here, as the callee needs it.
    void begin_helper_call() {
        sub_rsp(HELPER_FRAME);
        store_rsp(SAVED,      Reg::rcx);
        store_rsp(SAVED + 8,  Reg::rdx);
        store_rsp(SAVED + 16, Reg::r8);
        store_rsp(SAVED + 24, Reg::r9);
        mov(Reg::rcx, Reg::rdx);
        mov(Reg::rdx, Reg::r10);
        call_reg(Reg::rax);
        load_rsp(Reg::rcx, SAVED);
        load_rsp(Reg::rdx, SAVED + 8);
        load_rsp(Reg::r8,  SAVED + 16);
        load_rsp(Reg::r9,  SAVED + 24);
    }
    void end_helper_call() { add_rsp(HELPER_FRAME); ret(); }
    // UNWIND_INFO: version 1; a prologue of 4 bytes; one code; no frame register. The code: at
    // offset 4, UWOP_ALLOC_SMALL (2) of HELPER_FRAME bytes, then the padding to an even count.
    void unwind_info(Label here) {
        align4();
        bind(here);
        data({ 1, 4, 1, 0,  4, static_cast<uint8_t>(((HELPER_FRAME - 8) / 8) << 4 | 2),  0, 0 });
    }

    // ---- the machine stack; d and n below 128 ----
    void sub_rsp(uint8_t n)            { assert(n < 128); u8(0x48); u8(0x83); u8(0xEC); u8(n); }
    void add_rsp(uint8_t n)            { assert(n < 128); u8(0x48); u8(0x83); u8(0xC4); u8(n); }
    void store_rsp(uint8_t d, Reg src) { rsp_form(0x89, src, d); }
    void load_rsp(Reg dst, uint8_t d)  { rsp_form(0x8B, dst, d); }

    // ---- data behind the code ----
    void align4()                               { while (code_.size() % 4) u8(0xCC); }
    void data(std::initializer_list<uint8_t> b) { for (const uint8_t x : b) u8(x); }

private:
    static constexpr uint8_t HELPER_FRAME = 64, SAVED = 32;    // the callee's 32 bytes, then ours

    // The bits by which an instruction names the operation: the /digit of 81 and 83, that of C1,
    // the SSE2 opcode, and the condition code.
    static constexpr uint8_t digit(Alu o)   { constexpr uint8_t t[] = { 0, 1, 4, 5, 6, 7 };                return t[static_cast<uint8_t>(o)]; }
    static constexpr uint8_t digit(Shift o) { constexpr uint8_t t[] = { 1, 4, 5, 7 };                      return t[static_cast<uint8_t>(o)]; }
    static constexpr uint8_t digit(FpOp o)  { constexpr uint8_t t[] = { 0x51, 0x58, 0x59, 0x5C, 0x5E };    return t[static_cast<uint8_t>(o)]; }
    static constexpr uint8_t digit(Cond c)  { constexpr uint8_t t[] = { 2, 3, 4, 5, 6, 7, 0xA, 0xC, 0xD, 0xE }; return t[static_cast<uint8_t>(c)]; }

    Reg flags_of_ = Reg::rax;                    // which register the last shift computed
    static constexpr size_t UNBOUND = size_t{ 1 } << 62;
    struct Fixup { size_t at; Label target; };

    std::vector<uint8_t> code_;
    std::vector<size_t>  labels_;
    std::vector<Fixup>   fixups_;

    static constexpr uint8_t low(Reg r)  { return static_cast<uint8_t>(r) & 7; }
    static constexpr bool    high(Reg r) { return static_cast<uint8_t>(r) >= 8; }

    void u8(uint8_t b) { code_.push_back(b); }
    void put(const void* p, size_t n) {
        const size_t at = code_.size();
        code_.resize(at + n);
        std::memcpy(code_.data() + at, p, n);     // the host is little-endian, as the target is
    }
    void fix(Label l) { fixups_.push_back({ code_.size(), l }); const uint32_t z = 0; put(&z, 4); }

    void rsp_form(uint8_t opcode, Reg reg, uint8_t d) {
        assert(d < 128);
        u8(static_cast<uint8_t>(0x48 | (high(reg) ? 4 : 0))); u8(opcode);
        u8(static_cast<uint8_t>(0x44 | (low(reg) << 3))); u8(0x24); u8(d);
    }
    void rex_w(Reg reg, Reg rm)             { u8(static_cast<uint8_t>(0x48 | (high(reg) ? 4 : 0) | (high(rm) ? 1 : 0))); }
    void rex_wx(Reg reg, Reg index, Reg b)  { u8(static_cast<uint8_t>(0x48 | (high(reg) ? 4 : 0) | (high(index) ? 2 : 0) | (high(b) ? 1 : 0))); }
    void rex_x(Reg index, Reg b) {
        const uint8_t r = static_cast<uint8_t>(0x40 | (high(index) ? 2 : 0) | (high(b) ? 1 : 0));
        if (r != 0x40) u8(r);
    }
    void modrm_reg(uint8_t reg, Reg rm) { u8(static_cast<uint8_t>(0xC0 | (reg << 3) | low(rm))); }
    static constexpr uint8_t modrm_xmm(Fp reg, uint8_t rm) { return static_cast<uint8_t>(0xC0 | (static_cast<uint8_t>(reg) << 3) | rm); }
    void modrm_reg_xmm(uint8_t reg, Fp rm) { u8(static_cast<uint8_t>(0xC0 | (reg << 3) | static_cast<uint8_t>(rm))); }
    void sse_reg(uint8_t prefix, uint8_t op, Fp reg, Fp rm) {
        u8(prefix); u8(0x0F); u8(op); u8(modrm_xmm(reg, static_cast<uint8_t>(rm)));
    }
    void sse_mem(uint8_t prefix, uint8_t op, Fp reg, Reg base, int32_t d) {
        if (prefix) u8(prefix);
        if (high(base)) u8(0x41);
        u8(0x0F); u8(op); modrm_mem(static_cast<uint8_t>(reg), base, d);
    }
    // None of the registers above has the low bits 100 or 101, so no base needs a SIB byte
    // and none collides with the disp32-only form.
    void modrm_mem(uint8_t reg, Reg base, int32_t d) {
        if (d == 0) {
            u8(static_cast<uint8_t>((reg << 3) | low(base)));
        } else if (d >= -128 && d <= 127) {
            u8(static_cast<uint8_t>(0x40 | (reg << 3) | low(base))); u8(static_cast<uint8_t>(d));
        } else {
            u8(static_cast<uint8_t>(0x80 | (reg << 3) | low(base))); put(&d, 4);
        }
    }
    void sib(uint8_t reg, uint8_t scale_log2, Reg index, Reg base) {
        u8(static_cast<uint8_t>((reg << 3) | 4));
        u8(static_cast<uint8_t>((scale_log2 << 6) | (low(index) << 3) | low(base)));
    }
};

} // namespace vm_jit
