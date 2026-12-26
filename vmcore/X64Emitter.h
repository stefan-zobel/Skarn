#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <vector>

// =============================================================================
// X64Emitter.h -- a minimal x86-64 encoder for the baseline translator (Jit.h).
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

enum class Reg : uint8_t { rax = 0, rcx = 1, rdx = 2, r8 = 8, r9 = 9, r10 = 10, r11 = 11 };

enum class Xmm : uint8_t { x0 = 0, x1 = 1, x4 = 4, x5 = 5 };

enum class Alu : uint8_t { Add = 0, Or = 1, And = 4, Sub = 5, Xor = 6, Cmp = 7 };   // the /digit of 81 and 83
enum class Shift : uint8_t { Ror = 1, Shl = 4, Shr = 5, Sar = 7 };                   // the /digit of C1
enum class Sse : uint8_t { Sqrt = 0x51, Add = 0x58, Mul = 0x59, Sub = 0x5C, Div = 0x5E };
enum class Cond : uint8_t { B = 0x2, AE = 0x3, E = 0x4, NE = 0x5, BE = 0x6, A = 0x7, P = 0xA,
                            L = 0xC, GE = 0xD, LE = 0xE };

class X64Emitter {
public:
    using Label = uint32_t;

    Label new_label() { labels_.push_back(UNBOUND); return static_cast<Label>(labels_.size() - 1); }
    void  bind(Label l) { assert(labels_[l] == UNBOUND); labels_[l] = code_.size(); }
    [[nodiscard]] size_t offset_of(Label l) const { assert(labels_[l] != UNBOUND); return labels_[l]; }
    [[nodiscard]] size_t size() const { return code_.size(); }

    // Resolve every branch. Call once, after the last label is bound.
    const std::vector<uint8_t>& finish() {
        for (const Fixup& f : fixups_) {
            const int64_t rel = static_cast<int64_t>(offset_of(f.target)) - static_cast<int64_t>(f.at + 4);
            assert(rel >= INT32_MIN && rel <= INT32_MAX);
            const int32_t rel32 = static_cast<int32_t>(rel);
            std::memcpy(code_.data() + f.at, &rel32, 4);
        }
        fixups_.clear();
        return code_;
    }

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
    void mov_eax_imm32(uint32_t v)            { u8(0xB8); put(&v, 4); }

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
    void movsd_load(Xmm dst, Reg base, int32_t d)     { sse_mem(0xF2, 0x10, dst, base, d); }
    void movsd_store(Reg base, int32_t d, Xmm src)    { sse_mem(0xF2, 0x11, src, base, d); }
    void sse(Sse op, Xmm dst, Xmm src)                { sse_reg(0xF2, static_cast<uint8_t>(op), dst, src); }
    void sse_mem(Sse op, Xmm dst, Reg base, int32_t d) { sse_mem(0xF2, static_cast<uint8_t>(op), dst, base, d); }
    void ucomisd(Xmm a, Xmm b)                        { sse_reg(0x66, 0x2E, a, b); }
    void ucomisd_mem(Xmm a, Reg base, int32_t d)      { sse_mem(0x66, 0x2E, a, base, d); }
    void xor_xmm(Xmm x)                               { u8(0x0F); u8(0x57); u8(modrm_xmm(x, static_cast<uint8_t>(x))); }
    void cvtsi2sd(Xmm dst, Reg src)  { u8(0xF2); rex_w(Reg::rax, src); u8(0x0F); u8(0x2A); u8(modrm_xmm(dst, low(src))); }
    void cvttsd2si(Reg dst, Xmm src) { u8(0xF2); rex_w(dst, Reg::rax); u8(0x0F); u8(0x2C); modrm_reg_xmm(low(dst), src); }
    void movq(Xmm dst, Reg src)      { u8(0x66); rex_w(Reg::rax, src); u8(0x0F); u8(0x6E); u8(modrm_xmm(dst, low(src))); }
    void movq(Reg dst, Xmm src)      { u8(0x66); rex_w(Reg::rax, dst); u8(0x0F); u8(0x7E); u8(modrm_xmm(src, low(dst))); }
    // both halves of dst = its low half; then 16 bytes stored at once
    void dup_low(Xmm x)                               { sse_reg(0x66, 0x6C, x, x); }
    void movups_store(Reg base, int32_t d, Xmm src)   { sse_mem(0, 0x11, src, base, d); }

    // ---- arithmetic ----
    void alu(Alu op, Reg dst, Reg src) {
        rex_w(src, dst); u8(static_cast<uint8_t>((static_cast<uint8_t>(op) << 3) | 1)); modrm_reg(low(src), dst);
    }
    void alu_mem(Alu op, Reg dst, Reg base, int32_t d) {
        rex_w(dst, base); u8(static_cast<uint8_t>((static_cast<uint8_t>(op) << 3) | 3)); modrm_mem(low(dst), base, d);
    }
    void alu_imm(Alu op, Reg dst, int32_t v) {
        rex_w(Reg::rax, dst);
        if (v >= -128 && v <= 127) { u8(0x83); modrm_reg(static_cast<uint8_t>(op), dst); u8(static_cast<uint8_t>(v)); }
        else                       { u8(0x81); modrm_reg(static_cast<uint8_t>(op), dst); put(&v, 4); }
    }
    void imul(Reg dst, Reg src)                 { rex_w(dst, src); u8(0x0F); u8(0xAF); modrm_reg(low(dst), src); }
    void imul_mem(Reg dst, Reg base, int32_t d) { rex_w(dst, base); u8(0x0F); u8(0xAF); modrm_mem(low(dst), base, d); }
    void shift(Shift op, Reg dst, uint8_t n)    { rex_w(Reg::rax, dst); u8(0xC1); modrm_reg(static_cast<uint8_t>(op), dst); u8(n); }
    // BMI2: dst = src shifted by the low six bits of ANY register, not only cl; no flags.
    void shift_by(Shift op, Reg dst, Reg src, Reg count) {
        const uint8_t pp = op == Shift::Shl ? 1 : op == Shift::Sar ? 2 : 3;      // shlx, sarx, shrx
        u8(0xC4);
        u8(static_cast<uint8_t>((high(dst) ? 0 : 0x80) | 0x40 | (high(src) ? 0 : 0x20) | 2));
        u8(static_cast<uint8_t>(0x80 | ((~static_cast<uint8_t>(count) & 0xF) << 3) | pp));
        u8(0xF7); u8(static_cast<uint8_t>(0xC0 | (low(dst) << 3) | low(src)));
    }
    void neg(Reg dst)                           { rex_w(Reg::rax, dst); u8(0xF7); modrm_reg(3, dst); }
    void add_mem(Reg base, int32_t d, Reg src)  { rex_w(src, base); u8(0x01); modrm_mem(low(src), base, d); }
    void add_mem_imm(Reg base, int32_t d, int32_t v) {
        rex_w(Reg::rax, base); u8(0x81); modrm_mem(0, base, d); put(&v, 4);
    }
    void cqo()                                  { u8(0x48); u8(0x99); }
    void idiv(Reg divisor)                      { rex_w(Reg::rax, divisor); u8(0xF7); modrm_reg(7, divisor); }

    // ---- flags ----
    void setcc_eax(Cond c)                      // al = c ? 1 : 0, zero-extended into rax
        { u8(0x0F); u8(static_cast<uint8_t>(0x90 | static_cast<uint8_t>(c))); u8(0xC0); u8(0x0F); u8(0xB6); u8(0xC0); }
    void test_byte_mem(Reg base, int32_t d, uint8_t mask) {
        if (high(base)) u8(0x41);
        u8(0xF6); modrm_mem(0, base, d); u8(mask);
    }

    // ---- control ----
    void jmp(Label l)          { u8(0xE9); fix(l); }
    void jcc(Cond c, Label l)  { u8(0x0F); u8(static_cast<uint8_t>(0x80 | static_cast<uint8_t>(c))); fix(l); }
    void jmp_reg(Reg r)        { if (high(r)) u8(0x41); u8(0xFF); modrm_reg(4, r); }
    void jmp_index2(Reg base, Reg index) { rex_x(index, base); u8(0xFF); sib(4, 1, index, base); }
    void ret()                 { u8(0xC3); }
    void call(Label l)         { u8(0xE8); fix(l); }
    void call_reg(Reg r)       { if (high(r)) u8(0x41); u8(0xFF); modrm_reg(2, r); }

    // ---- the machine stack; d and n below 128 ----
    void sub_rsp(uint8_t n)            { assert(n < 128); u8(0x48); u8(0x83); u8(0xEC); u8(n); }
    void add_rsp(uint8_t n)            { assert(n < 128); u8(0x48); u8(0x83); u8(0xC4); u8(n); }
    void store_rsp(uint8_t d, Reg src) { rsp_form(0x89, src, d); }
    void load_rsp(Reg dst, uint8_t d)  { rsp_form(0x8B, dst, d); }

    // ---- data behind the code ----
    void align4()                               { while (code_.size() % 4) u8(0xCC); }
    void data(std::initializer_list<uint8_t> b) { for (const uint8_t x : b) u8(x); }

private:
    static constexpr size_t UNBOUND = static_cast<size_t>(-1);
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
    static constexpr uint8_t modrm_xmm(Xmm reg, uint8_t rm) { return static_cast<uint8_t>(0xC0 | (static_cast<uint8_t>(reg) << 3) | rm); }
    void modrm_reg_xmm(uint8_t reg, Xmm rm) { u8(static_cast<uint8_t>(0xC0 | (reg << 3) | static_cast<uint8_t>(rm))); }
    void sse_reg(uint8_t prefix, uint8_t op, Xmm reg, Xmm rm) {
        u8(prefix); u8(0x0F); u8(op); u8(modrm_xmm(reg, static_cast<uint8_t>(rm)));
    }
    void sse_mem(uint8_t prefix, uint8_t op, Xmm reg, Reg base, int32_t d) {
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
