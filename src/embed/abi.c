/* ============================================================================
 * CFabric — Embeddable compiler: aggregate calling-convention adapters
 *
 * Classifies signatures under AAPCS64 (Apple and generic), SysV x86-64 and
 * Windows x64, and emits the adapters described in abi.h.  An adapter first spills every
 * argument register to its frame, so that all of its moves go from memory to
 * the place an argument is due, and never clobber a value still to be read.
 * ============================================================================ */
#include "embed/abi.h"

#include <stdlib.h>
#include <string.h>

/* ---- Classification ------------------------------------------------------------ */

enum { LEAF_INT, LEAF_F32, LEAF_F64, LEAF_OTHER };

typedef struct {
    uint32_t offset;
    uint32_t size;
    uint8_t  kind;
} Leaf;

#define MAX_LEAVES 64

typedef struct {
    Leaf     leaves[MAX_LEAVES];
    uint32_t count;
    bool     overflow;
    bool     unaligned;
} Leaves;

static const StructDef *record_of(CType t) {
    return &g_cf.structs[t.base - TY_STRUCT_BASE];
}

static bool is_arm_va_list(CType t) {
    return t.base == TY_ARM_VA_LIST && t.ptr_depth == 0 && !t.is_array;
}

bool cf_abi_is_aggregate(CType t) {
    return ty_is_struct(t) && !is_arm_va_list(t);
}

static void add_leaf(Leaves *out, uint32_t offset, uint32_t size, uint8_t kind) {
    if (out->count >= MAX_LEAVES) {
        out->overflow = true;
        return;
    }
    if (size && size <= 8 && offset % size) out->unaligned = true;
    out->leaves[out->count++] = (Leaf){offset, size, kind};
}

static void flatten(CType t, uint32_t base, Leaves *out) {
    CF_CHECK_STACK();
    if (out->overflow) return;
    if (t.is_array && !t.ptr_to_arr) {
        CType elem = cf_array_element(t);
        uint32_t esize = cf_type_size(elem);
        for (uint32_t i = 0; i < t.array_len && !out->overflow; i++) flatten(elem, base + i * esize, out);
        return;
    }
    if (cf_abi_is_aggregate(t)) {
        const StructDef *s = record_of(t);
        for (uint16_t i = 0; i < s->num_fields && !out->overflow; i++) {
            const StructField *f = &s->fields[i];
            if (f->bit_size) {
                uint32_t bytes = (f->bit_shift + (uint32_t)(f->bit_size - 1) + 7u) / 8u;
                add_leaf(out, base + f->offset, bytes ? bytes : 1u, LEAF_INT);
            } else {
                flatten(f->type, base + f->offset, out);
            }
        }
        return;
    }
    uint8_t kind = ty_is_f32(t) ? LEAF_F32 : ty_is_float(t) ? LEAF_F64 : ty_is_quad(t) ? LEAF_OTHER : LEAF_INT;
    add_leaf(out, base, cf_type_size(t), kind);
}

static Leaves s_leaves;

static const Leaves *leaves_of(CType t) {
    memset(&s_leaves, 0, sizeof(s_leaves));
    flatten(t, 0, &s_leaves);
    return &s_leaves;
}

static bool aggregate_has_other(CType t) {
    const Leaves *l = leaves_of(t);
    for (uint32_t i = 0; i < l->count; i++)
        if (l->leaves[i].kind == LEAF_OTHER) return true;
    return false;
}

/* AAPCS64 homogeneous floating-point aggregate of float or double. */
static bool arm_hfa(CType t, uint32_t *count, uint32_t *esize) {
    uint32_t size = cf_type_size(t);
    if (!size || size > 32) return false;
    const Leaves *l = leaves_of(t);
    if (l->overflow || !l->count) return false;
    uint8_t kind = l->leaves[0].kind;
    if (kind != LEAF_F32 && kind != LEAF_F64) return false;
    for (uint32_t i = 1; i < l->count; i++)
        if (l->leaves[i].kind != kind) return false;
    uint32_t es = kind == LEAF_F32 ? 4u : 8u;
    if (size % es || size / es > 4) return false;
    *count = size / es;
    *esize = es;
    return true;
}

enum { CLS_INT, CLS_SSE };

/* SysV x86-64: false for the MEMORY class. */
static bool sysv_classify(CType t, uint8_t cls[2], uint32_t *count) {
    uint32_t size = cf_type_size(t);
    if (!size || size > 16) return false;
    const Leaves *l = leaves_of(t);
    if (l->overflow || l->unaligned) return false;
    bool seen[2] = {false, false};
    bool integer[2] = {false, false};
    for (uint32_t i = 0; i < l->count; i++) {
        const Leaf *leaf = &l->leaves[i];
        if (leaf->kind == LEAF_OTHER) return false;
        uint32_t first = leaf->offset / 8u, last = (leaf->offset + leaf->size - 1u) / 8u;
        if (first != last || first > 1) return false;
        seen[first] = true;
        if (leaf->kind == LEAF_INT) integer[first] = true;
    }
    *count = (size + 7u) / 8u;
    for (uint32_t i = 0; i < *count; i++) cls[i] = (integer[i] || !seen[i]) ? CLS_INT : CLS_SSE;
    return true;
}

bool cf_abi_sig_has_aggregate(const CfAbiSig *sig) {
    if (cf_abi_is_aggregate(sig->ret)) return true;
    for (uint8_t i = 0; i < sig->count; i++)
        if (cf_abi_is_aggregate(sig->params[i])) return true;
    return false;
}

static void validate_type(CType t, int line, const char *what) {
    if (ty_is_quad(t))
        cf_die(line, "%s: long double cannot be passed to or from code outside the image here", what);
    if (!cf_abi_is_aggregate(t)) return;
    if (!cf_type_size(t)) cf_die(line, "%s: an empty struct cannot be passed by value outside the image", what);
    if (cf_type_align(t) > 16) cf_die(line, "%s: over-aligned struct passed by value", what);
    if (aggregate_has_other(t))
        cf_die(line, "%s: a struct containing long double cannot be passed by value outside the image", what);
}

void cf_abi_validate(const CfAbiSig *sig, int line, const char *what) {
    validate_type(sig->ret, line, what);
    for (uint8_t i = 0; i < sig->count; i++) validate_type(sig->params[i], line, what);
}


/* ---- Argument assignment ---------------------------------------------------------- */

enum { LOC_GPR, LOC_FPR, LOC_STACK };
enum { ARG_SCALAR, ARG_AGG, ARG_AGG_REF };
enum { RET_VOID, RET_SCALAR, RET_AGG_REGS, RET_AGG_MEMORY };
enum { VAL_INT, VAL_FP, VAL_AGG };

typedef struct {
    uint8_t  loc;
    uint8_t  reg;
    uint32_t size;        /* bytes moved */
    uint32_t value_off;   /* offset within the value */
    uint32_t stack_off;
} Piece;

typedef struct {
    uint8_t kind;
    uint8_t count;
    bool    is_signed;
    Piece   pieces[4];
} Place;

#define MAX_PLACES (MAX_CALL_ARGS + 2)

typedef struct {
    Place    args[MAX_PLACES];
    Place    ret;
    uint8_t  ret_kind;
    uint32_t stack_size;
    uint32_t fprs;
} Assignment;

typedef struct {
    uint8_t  kind;
    uint32_t size;
    bool     is_signed;
    CType    type;
} Val;

static Val describe(CType t, bool scalarize) {
    Val v;
    memset(&v, 0, sizeof(v));
    v.type = t;
    if (is_arm_va_list(t) || ty_is_ptr_or_arr(t) || (cf_abi_is_aggregate(t) && scalarize)) {
        v.kind = VAL_INT;
        v.size = 8;
    } else if (cf_abi_is_aggregate(t)) {
        v.kind = VAL_AGG;
        v.size = cf_type_size(t);
    } else if (ty_is_float(t)) {
        v.kind = VAL_FP;
        v.size = ty_is_f32(t) ? 4u : 8u;
    } else {
        v.kind = VAL_INT;
        v.size = cf_type_size(t);
        if (v.size > 8) v.size = 8;
        v.is_signed = !ty_is_unsigned(t);
    }
    return v;
}

static uint32_t align_to(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static Piece piece(uint8_t loc, uint8_t reg, uint32_t size, uint32_t value_off, uint32_t stack_off) {
    Piece p = {loc, reg, size, value_off, stack_off};
    return p;
}

static void place_stack(Place *p, uint32_t *nsaa, uint32_t size, uint32_t align, uint32_t slot) {
    *nsaa = align_to(*nsaa, align);
    p->pieces[p->count++] = piece(LOC_STACK, 0, size, 0, *nsaa);
    *nsaa += slot;
}

static void assign_arm64(const Val *vals, uint32_t count, uint32_t fixed, Val ret, Assignment *a) {
    uint32_t ngrn = 0, nsrn = 0, nsaa = 0;
    uint32_t n, es;
    memset(&a->ret, 0, sizeof(a->ret));
    if (ret.kind == VAL_AGG) {
        if (arm_hfa(ret.type, &n, &es)) {
            a->ret_kind = RET_AGG_REGS;
            for (uint32_t k = 0; k < n; k++) a->ret.pieces[a->ret.count++] = piece(LOC_FPR, (uint8_t)k, es, k * es, 0);
        } else if (ret.size <= 16) {
            a->ret_kind = RET_AGG_REGS;
            for (uint32_t k = 0; k * 8 < ret.size; k++) a->ret.pieces[a->ret.count++] = piece(LOC_GPR, (uint8_t)k, 8, k * 8, 0);
        } else {
            a->ret_kind = RET_AGG_MEMORY;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        const Val *v = &vals[i];
        Place *p = &a->args[i];
        memset(p, 0, sizeof(*p));
        p->is_signed = v->is_signed;
        bool variadic = i >= fixed;
        if (CF_ABI_DARWIN && variadic) {
            if (v->kind == VAL_AGG && v->size > 16 && !arm_hfa(v->type, &n, &es)) {
                p->kind = ARG_AGG_REF;
                place_stack(p, &nsaa, 8, 8, 8);
            } else {
                p->kind = v->kind == VAL_AGG ? ARG_AGG : ARG_SCALAR;
                place_stack(p, &nsaa, v->size, 8, align_to(v->size, 8));
            }
            continue;
        }
        if (v->kind == VAL_AGG) {
            if (arm_hfa(v->type, &n, &es)) {
                p->kind = ARG_AGG;
                if (nsrn + n <= 8) {
                    for (uint32_t k = 0; k < n; k++) p->pieces[p->count++] = piece(LOC_FPR, (uint8_t)(nsrn + k), es, k * es, 0);
                    nsrn += n;
                } else {
                    nsrn = 8;
                    if (CF_ABI_DARWIN) place_stack(p, &nsaa, v->size, es, v->size);
                    else place_stack(p, &nsaa, v->size, 8, align_to(v->size, 8));
                }
                continue;
            }
            if (v->size <= 16) {
                p->kind = ARG_AGG;
                uint32_t regs = (v->size + 7u) / 8u;
                if (cf_type_align(v->type) == 16) ngrn = align_to(ngrn, 2);
                if (ngrn + regs <= 8) {
                    for (uint32_t k = 0; k < regs; k++) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)(ngrn + k), 8, k * 8, 0);
                    ngrn += regs;
                } else {
                    ngrn = 8;
                    uint32_t align = cf_type_align(v->type) == 16 ? 16u : 8u;
                    place_stack(p, &nsaa, v->size, align, align_to(v->size, 8));
                }
                continue;
            }
            p->kind = ARG_AGG_REF;
            if (ngrn < 8) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)ngrn++, 8, 0, 0);
            else place_stack(p, &nsaa, 8, 8, 8);
            continue;
        }
        p->kind = ARG_SCALAR;
        if (v->kind == VAL_FP) {
            if (nsrn < 8) p->pieces[p->count++] = piece(LOC_FPR, (uint8_t)nsrn++, v->size, 0, 0);
            else if (CF_ABI_DARWIN) place_stack(p, &nsaa, v->size, v->size, v->size);
            else place_stack(p, &nsaa, v->size, 8, 8);
        } else {
            if (ngrn < 8) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)ngrn++, v->size, 0, 0);
            else if (CF_ABI_DARWIN) place_stack(p, &nsaa, v->size, v->size, v->size);
            else place_stack(p, &nsaa, v->size, 8, 8);
        }
    }
    a->stack_size = align_to(nsaa, 16);
    a->fprs = nsrn;
}

/* Windows arm64, a variadic callee: every argument takes the next 8-byte
 * units of an imaginary stack whose first 64 bytes are x0-x7, floating
 * point too.  A composite of up to 16 bytes may straddle x7 and the stack,
 * HFAs get no special treatment, and larger composites go by reference.
 * The result is returned as for any other function. */
static void assign_win_arm64_variadic(const Val *vals, uint32_t count, Assignment *a) {
    uint32_t unit = 0;
    for (uint32_t i = 0; i < count; i++) {
        const Val *v = &vals[i];
        Place *p = &a->args[i];
        memset(p, 0, sizeof(*p));
        p->is_signed = v->is_signed;
        uint32_t size = v->size;
        if (v->kind == VAL_AGG) {
            p->kind = size > 16 ? ARG_AGG_REF : ARG_AGG;
            if (p->kind == ARG_AGG_REF) size = 8;
        } else {
            p->kind = ARG_SCALAR;
        }
        for (uint32_t k = 0; k * 8 < size; k++, unit++) {
            uint32_t part = p->kind == ARG_AGG && size - 8 * k < 8 ? size - 8 * k : 8;
            if (unit < 8) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)unit, p->kind == ARG_SCALAR ? size : 8, 8 * k, 0);
            else p->pieces[p->count++] = piece(LOC_STACK, 0, p->kind == ARG_SCALAR ? size : part, 8 * k, 8 * (unit - 8));
        }
    }
    a->stack_size = align_to(unit > 8 ? 8 * (unit - 8) : 0, 16);
    a->fprs = 0;
}

static void assign_x64(const Val *vals, uint32_t count, Val ret, Assignment *a) {
    uint32_t gp = 0, sse = 0, st = 0;
    memset(&a->ret, 0, sizeof(a->ret));
    if (ret.kind == VAL_AGG) {
        uint8_t cls[2];
        uint32_t n;
        if (sysv_classify(ret.type, cls, &n)) {
            uint32_t rg = 0, rs = 0;
            a->ret_kind = RET_AGG_REGS;
            for (uint32_t k = 0; k < n; k++) {
                if (cls[k] == CLS_INT) a->ret.pieces[a->ret.count++] = piece(LOC_GPR, (uint8_t)rg++, 8, k * 8, 0);
                else a->ret.pieces[a->ret.count++] = piece(LOC_FPR, (uint8_t)rs++, 8, k * 8, 0);
            }
        } else {
            a->ret_kind = RET_AGG_MEMORY;
            gp = 1;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        const Val *v = &vals[i];
        Place *p = &a->args[i];
        memset(p, 0, sizeof(*p));
        p->is_signed = v->is_signed;
        if (v->kind == VAL_AGG) {
            uint8_t cls[2];
            uint32_t n, ng = 0, ns = 0;
            p->kind = ARG_AGG;
            bool regs = sysv_classify(v->type, cls, &n);
            if (regs) {
                for (uint32_t k = 0; k < n; k++) {
                    if (cls[k] == CLS_INT) ng++;
                    else ns++;
                }
                regs = gp + ng <= 6 && sse + ns <= 8;
            }
            if (regs) {
                for (uint32_t k = 0; k < n; k++) {
                    if (cls[k] == CLS_INT) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)gp++, 8, k * 8, 0);
                    else p->pieces[p->count++] = piece(LOC_FPR, (uint8_t)sse++, 8, k * 8, 0);
                }
            } else {
                uint32_t align = cf_type_align(v->type) > 8 ? 16u : 8u;
                place_stack(p, &st, v->size, align, align_to(v->size, 8));
            }
            continue;
        }
        p->kind = ARG_SCALAR;
        if (v->kind == VAL_FP) {
            if (sse < 8) p->pieces[p->count++] = piece(LOC_FPR, (uint8_t)sse++, v->size, 0, 0);
            else place_stack(p, &st, v->size, 8, 8);
        } else {
            if (gp < 6) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)gp++, v->size, 0, 0);
            else place_stack(p, &st, v->size, 8, 8);
        }
    }
    a->stack_size = align_to(st, 16);
    a->fprs = sse;
}

/* Windows x64: an aggregate of 1, 2, 4 or 8 bytes travels as an integer;
 * any other is copied by the caller and passed by reference. */
static bool win64_by_value(uint32_t size) {
    return size == 1 || size == 2 || size == 4 || size == 8;
}

static bool win64_abi(void) {
    return g_cf.target_arch == ARCH_X64 && cf_target_windows();
}

/* Windows x64: every argument takes the next 8-byte slot; slots 0-3 are
 * rcx/rdx/r8/r9 or xmm0-3 and the rest follow the 32-byte shadow space, so
 * slot k is 8*k bytes up the outgoing area either way.  A variadic double
 * goes in both its xmm and its integer register. */
static void assign_win64(const Val *vals, uint32_t count, uint32_t fixed, Val ret, Assignment *a) {
    uint32_t slot = 0;
    memset(&a->ret, 0, sizeof(a->ret));
    if (ret.kind == VAL_AGG) {
        if (win64_by_value(ret.size)) {
            a->ret_kind = RET_AGG_REGS;
            a->ret.pieces[a->ret.count++] = piece(LOC_GPR, 0, 8, 0, 0);
        } else {
            a->ret_kind = RET_AGG_MEMORY;
            slot = 1;
        }
    }
    for (uint32_t i = 0; i < count; i++, slot++) {
        const Val *v = &vals[i];
        Place *p = &a->args[i];
        memset(p, 0, sizeof(*p));
        p->is_signed = v->is_signed;
        uint32_t size = v->size;
        bool fp = v->kind == VAL_FP;
        if (v->kind == VAL_AGG) {
            p->kind = win64_by_value(v->size) ? ARG_AGG : ARG_AGG_REF;
            if (p->kind == ARG_AGG_REF) size = 8;
        } else {
            p->kind = ARG_SCALAR;
        }
        if (slot >= 4) {
            p->pieces[p->count++] = piece(LOC_STACK, 0, size, 0, 8u * slot);
        } else if (fp) {
            p->pieces[p->count++] = piece(LOC_FPR, (uint8_t)slot, size, 0, 0);
            if (i >= fixed) p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)slot, 8, 0, 0);
        } else {
            p->pieces[p->count++] = piece(LOC_GPR, (uint8_t)slot, p->kind == ARG_AGG ? 8u : size, 0, 0);
        }
    }
    a->stack_size = align_to(8u * (slot > 4 ? slot : 4u), 16);
    a->fprs = slot < 4 ? slot : 4u;
}

static Val s_vals[MAX_PLACES];

/* scalarize: cfabric's own convention, aggregates travel as addresses.
 * hidden_target: an extra pointer argument after the others. */
static void assign(const CfAbiSig *sig, bool scalarize, bool hidden_target, Assignment *a) {
    uint32_t count = sig->count;
    for (uint32_t i = 0; i < count; i++) s_vals[i] = describe(sig->params[i], scalarize);
    if (hidden_target) {
        memset(&s_vals[count], 0, sizeof(Val));
        s_vals[count].kind = VAL_INT;
        s_vals[count].size = 8;
        count++;
    }
    uint32_t fixed = scalarize ? count : sig->fixed;
    Val ret;
    memset(&ret, 0, sizeof(ret));
    a->ret_kind = RET_VOID;
    if (!(sig->ret.base == TY_VOID && !sig->ret.ptr_depth)) {
        ret = describe(sig->ret, scalarize);
        a->ret_kind = RET_SCALAR;
    }
    if (g_cf.target_arch == ARCH_ARM64) {
        assign_arm64(s_vals, count, fixed, ret, a);
        if (!scalarize && sig->variadic && cf_target_windows()) assign_win_arm64_variadic(s_vals, count, a);
    }
    else if (win64_abi()) assign_win64(s_vals, count, fixed, ret, a);
    else assign_x64(s_vals, count, ret, a);
}

/* ---- va_arg ------------------------------------------------------------------------ */

void cf_abi_va_layout(CType t, CfAbiVaLayout *l) {
    memset(l, 0, sizeof(*l));
    l->size = cf_type_size(t);
    l->stack_size = align_to(l->size, 8);
    l->stack_align = cf_type_align(t) > 8 ? 16u : 8u;
    uint32_t n, es;
    if (g_cf.target_arch == ARCH_ARM64) {
        bool hfa = arm_hfa(t, &n, &es) && !cf_target_windows(); /* Windows variadics have no HFAs */
        if (l->size > 16 && !hfa) {
            l->kind = CF_ABI_VA_REF;
            l->stack_size = 8;
            l->stack_align = 8;
            return;
        }
        if (CF_ABI_DARWIN || cf_target_windows()) {
            l->kind = CF_ABI_VA_STACK;
            l->stack_align = 8;
            return;
        }
        l->kind = CF_ABI_VA_REGS;
        if (hfa) {
            l->count = (uint8_t)n;
            l->fprs = (uint8_t)n;
            for (uint32_t k = 0; k < n; k++) {
                l->piece_fpr[k] = 1;
                l->piece_size[k] = (uint8_t)es;
                l->piece_off[k] = (uint8_t)(k * es);
            }
        } else {
            l->count = (uint8_t)((l->size + 7u) / 8u);
            l->gprs = l->count;
            for (uint32_t k = 0; k < l->count; k++) {
                l->piece_size[k] = (uint8_t)(l->size - 8u * k < 8u ? l->size - 8u * k : 8u);
                l->piece_off[k] = (uint8_t)(8u * k);
            }
        }
        return;
    }
    if (win64_abi()) {
        l->kind = win64_by_value(l->size) ? CF_ABI_VA_STACK : CF_ABI_VA_REF;
        l->stack_size = 8;
        l->stack_align = 8;
        return;
    }
    uint8_t cls[2];
    if (!sysv_classify(t, cls, &n)) {
        l->kind = CF_ABI_VA_STACK;
        return;
    }
    l->kind = CF_ABI_VA_REGS;
    l->count = (uint8_t)n;
    for (uint32_t k = 0; k < n; k++) {
        l->piece_fpr[k] = cls[k] == CLS_SSE;
        if (cls[k] == CLS_SSE) l->fprs++;
        else l->gprs++;
        l->piece_size[k] = (uint8_t)(l->size - 8u * k < 8u ? l->size - 8u * k : 8u);
        l->piece_off[k] = (uint8_t)(8u * k);
    }
}

/* ---- Machine code ------------------------------------------------------------------- */

static bool s_arm64;
static bool s_win64;

/* Registers.  ARM64: x9/x11 pointers, x10 data, x16 call target, x17
 * address scratch.  x86-64: r10/r11 pointers, rax data, r11 call target. */
enum { B_SP, B_FP, B_P1, B_P2 };

static const uint8_t X64_ARG_GPRS[6] = {7, 6, 2, 1, 8, 9};
static const uint8_t WIN64_ARG_GPRS[4] = {1, 2, 8, 9};
static const uint8_t X64_RET_GPRS[2] = {0, 2};

static int base_reg(int base) {
    switch (base) {
    case B_SP: return s_arm64 ? 31 : 4;
    case B_FP: return s_arm64 ? 29 : 5;
    case B_P1: return s_arm64 ? 9 : 10;
    default:   return 11;
    }
}

static int data_reg(void) { return s_arm64 ? 10 : 0; }
static int arg_gpr(uint8_t k) { return s_arm64 ? k : s_win64 ? WIN64_ARG_GPRS[k] : X64_ARG_GPRS[k]; }
static int ret_gpr(uint8_t k) { return s_arm64 ? k : X64_RET_GPRS[k]; }

static void emit_byte(CfAbiEmitter *e, uint8_t b) {
    if (e->size + 1u > e->capacity) {
        uint32_t next = e->capacity ? e->capacity * 2u : 1024u;
        uint8_t *grown = realloc(e->code, next);
        if (!grown) cf_die(0, "out of memory");
        e->code = grown;
        e->capacity = next;
    }
    e->code[e->size++] = b;
}

static void emit32(CfAbiEmitter *e, uint32_t v) {
    for (int i = 0; i < 4; i++) emit_byte(e, (uint8_t)(v >> (8 * i)));
}

static void emit_ref(CfAbiEmitter *e, uint8_t kind, uint8_t aux, uint8_t target_kind, uint32_t target) {
    CfEmbedRef ref;
    memset(&ref, 0, sizeof(ref));
    ref.offset = e->text_offset + e->size;
    ref.kind = kind;
    ref.aux = aux;
    ref.target_kind = target_kind;
    ref.target = target;
    e->ref(&ref, e->ref_data);
}

/* ARM64 */

static void a_add_imm(CfAbiEmitter *e, int rd, int rn, uint32_t imm) {
    if (imm >= (1u << 24)) cf_die(0, "adapter frame too large");
    if (imm >> 12) {
        emit32(e, 0x91400000u | ((imm >> 12) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
        rn = rd;
        imm &= 0xFFFu;
        if (!imm) return;
    }
    emit32(e, 0x91000000u | (imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void a_ldst(CfAbiEmitter *e, uint32_t op, unsigned scale, int rt, int base, uint32_t off) {
    int rn = base_reg(base);
    if ((off & ((1u << scale) - 1u)) || (off >> scale) > 0xFFFu) {
        a_add_imm(e, 17, rn, off);
        rn = 17;
        off = 0;
    }
    emit32(e, op | ((off >> scale) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

/* x86-64: [base + disp32] */
static void x_mem(CfAbiEmitter *e, uint8_t prefix, bool wide, bool force_rex, const uint8_t *op, int oplen,
                  int reg, int base, uint32_t disp) {
    if (prefix) emit_byte(e, prefix);
    uint8_t rex = (uint8_t)(0x40u | (wide ? 8u : 0u) | (((unsigned)reg >> 3) & 1u) << 2 | (((unsigned)base >> 3) & 1u));
    if (rex != 0x40u || force_rex) emit_byte(e, rex);
    for (int i = 0; i < oplen; i++) emit_byte(e, op[i]);
    emit_byte(e, (uint8_t)(0x80u | ((unsigned)(reg & 7) << 3) | (unsigned)(base & 7)));
    if ((base & 7) == 4) emit_byte(e, 0x24);
    emit32(e, disp);
}

static void x_op(CfAbiEmitter *e, uint8_t prefix, bool wide, bool force_rex, uint8_t a, uint8_t b, int oplen,
                 int reg, int base, uint32_t disp) {
    uint8_t op[2] = {a, b};
    x_mem(e, prefix, wide, force_rex, op, oplen, reg, base, disp);
}

static void load_gpr(CfAbiEmitter *e, int reg, int base, uint32_t off, uint32_t size, bool is_signed) {
    if (s_arm64) {
        switch (size) {
        case 1:  a_ldst(e, is_signed ? 0x39C00000u : 0x39400000u, 0, reg, base, off); break;
        case 2:  a_ldst(e, is_signed ? 0x79C00000u : 0x79400000u, 1, reg, base, off); break;
        case 4:  a_ldst(e, 0xB9400000u, 2, reg, base, off); break;
        default: a_ldst(e, 0xF9400000u, 3, reg, base, off); break;
        }
        return;
    }
    int b = base_reg(base);
    switch (size) {
    case 1:  x_op(e, 0, false, false, 0x0F, is_signed ? 0xBE : 0xB6, 2, reg, b, off); break;
    case 2:  x_op(e, 0, false, false, 0x0F, is_signed ? 0xBF : 0xB7, 2, reg, b, off); break;
    case 4:  x_op(e, 0, false, false, 0x8B, 0, 1, reg, b, off); break;
    default: x_op(e, 0, true, false, 0x8B, 0, 1, reg, b, off); break;
    }
}

static void store_gpr(CfAbiEmitter *e, int reg, int base, uint32_t off, uint32_t size) {
    if (s_arm64) {
        switch (size) {
        case 1:  a_ldst(e, 0x39000000u, 0, reg, base, off); break;
        case 2:  a_ldst(e, 0x79000000u, 1, reg, base, off); break;
        case 4:  a_ldst(e, 0xB9000000u, 2, reg, base, off); break;
        default: a_ldst(e, 0xF9000000u, 3, reg, base, off); break;
        }
        return;
    }
    int b = base_reg(base);
    switch (size) {
    case 1:  x_op(e, 0, false, true, 0x88, 0, 1, reg, b, off); break;
    case 2:  x_op(e, 0x66, false, false, 0x89, 0, 1, reg, b, off); break;
    case 4:  x_op(e, 0, false, false, 0x89, 0, 1, reg, b, off); break;
    default: x_op(e, 0, true, false, 0x89, 0, 1, reg, b, off); break;
    }
}

static void load_fpr(CfAbiEmitter *e, int reg, int base, uint32_t off, uint32_t size) {
    if (s_arm64) {
        if (size == 4) a_ldst(e, 0xBD400000u, 2, reg, base, off);
        else a_ldst(e, 0xFD400000u, 3, reg, base, off);
        return;
    }
    int b = base_reg(base);
    if (size == 4) x_op(e, 0x66, false, false, 0x0F, 0x6E, 2, reg, b, off);   /* movd xmm, m32 */
    else x_op(e, 0xF3, false, false, 0x0F, 0x7E, 2, reg, b, off);             /* movq xmm, m64 */
}

static void store_fpr(CfAbiEmitter *e, int reg, int base, uint32_t off, uint32_t size) {
    if (s_arm64) {
        if (size == 4) a_ldst(e, 0xBD000000u, 2, reg, base, off);
        else a_ldst(e, 0xFD000000u, 3, reg, base, off);
        return;
    }
    int b = base_reg(base);
    if (size == 4) x_op(e, 0x66, false, false, 0x0F, 0x7E, 2, reg, b, off);   /* movd m32, xmm */
    else x_op(e, 0x66, false, false, 0x0F, 0xD6, 2, reg, b, off);             /* movq m64, xmm */
}

static void lea(CfAbiEmitter *e, int reg, int base, uint32_t off) {
    if (s_arm64) a_add_imm(e, reg, base_reg(base), off);
    else x_op(e, 0, true, false, 0x8D, 0, 1, reg, base_reg(base), off);
}

static void copy_bytes(CfAbiEmitter *e, int dbase, uint32_t doff, int sbase, uint32_t soff, uint32_t size) {
    while (size) {
        uint32_t chunk = size >= 8 ? 8u : size >= 4 ? 4u : size >= 2 ? 2u : 1u;
        load_gpr(e, data_reg(), sbase, soff, chunk, false);
        store_gpr(e, data_reg(), dbase, doff, chunk);
        soff += chunk;
        doff += chunk;
        size -= chunk;
    }
}

/* mov p1, x0/rax */
static void move_result_to_p1(CfAbiEmitter *e) {
    if (s_arm64) emit32(e, 0xAA0003E0u | (0u << 16) | 9u);
    else {
        emit_byte(e, 0x49);
        emit_byte(e, 0x89);
        emit_byte(e, 0xC2);
    }
}

static void prologue(CfAbiEmitter *e, uint32_t frame) {
    if (s_arm64) {
        emit32(e, 0xA9BF7BFDu);                    /* stp x29, x30, [sp, #-16]! */
        emit32(e, 0x910003FDu);                    /* mov x29, sp */
        if (frame >= (1u << 24)) cf_die(0, "adapter frame too large");
        if (cf_target_windows() && frame >= 4096u) {
            /* Windows grows the stack through a guard page: touch each page
             * below sp, top down, as __chkstk does. */
            emit32(e, 0x910003F0u);                         /* mov x16, sp */
            emit32(e, 0x52800011u | ((frame / 4096u) << 5)); /* mov w17, #pages */
            emit32(e, 0xD1400610u);                         /* 1: sub x16, x16, #4096 */
            emit32(e, 0xF940021Fu);                         /* ldr xzr, [x16] */
            emit32(e, 0x71000631u);                         /* subs w17, w17, #1 */
            emit32(e, 0x54FFFFA1u);                         /* b.ne 1b */
        }
        if (frame >> 12) emit32(e, 0xD14003FFu | ((frame >> 12) << 10));
        if (frame & 0xFFFu) emit32(e, 0xD10003FFu | ((frame & 0xFFFu) << 10));
        e->prologue_end = e->text_offset + e->size;
        return;
    }
    emit_byte(e, 0x55);                            /* push rbp */
    emit_byte(e, 0x48); emit_byte(e, 0x89); emit_byte(e, 0xE5);   /* mov rbp, rsp */
    /* Windows grows the stack through a guard page: touch each page below
     * rsp, top down, as __chkstk does. */
    if (s_win64 && frame >= 4096u) {
        emit_byte(e, 0x49); emit_byte(e, 0x89); emit_byte(e, 0xE3);                     /* mov r11, rsp */
        emit_byte(e, 0xB8); emit32(e, frame / 4096u);                                   /* mov eax, pages */
        emit_byte(e, 0x49); emit_byte(e, 0x81); emit_byte(e, 0xEB); emit32(e, 4096u);   /* 1: sub r11, 4096 */
        emit_byte(e, 0x41); emit_byte(e, 0x84); emit_byte(e, 0x03);                     /* test [r11], al */
        emit_byte(e, 0xFF); emit_byte(e, 0xC8);                                         /* dec eax */
        emit_byte(e, 0x75); emit_byte(e, 0xF2);                                         /* jnz 1b */
    }
    emit_byte(e, 0x48); emit_byte(e, 0x81); emit_byte(e, 0xEC);   /* sub rsp, imm32 */
    emit32(e, frame);
    e->prologue_end = e->text_offset + e->size;
}

static void epilogue(CfAbiEmitter *e) {
    if (s_arm64) {
        emit32(e, 0x910003BFu);                    /* mov sp, x29 */
        emit32(e, 0xA8C17BFDu);                    /* ldp x29, x30, [sp], #16 */
        emit32(e, 0xD65F03C0u);                    /* ret */
        return;
    }
    emit_byte(e, 0xC9);                            /* leave */
    emit_byte(e, 0xC3);                            /* ret */
}

/* Save area: every argument register, 8 bytes each. */
#define ARM64_SAVED_GPRS 9u    /* x0-x8 */
#define X64_SAVED_GPRS   6u
#define WIN64_SAVED_GPRS 4u
#define SAVED_FPRS       8u

static uint32_t saved_gprs(void) { return s_arm64 ? ARM64_SAVED_GPRS : s_win64 ? WIN64_SAVED_GPRS : X64_SAVED_GPRS; }
static uint32_t save_bytes(void) { return align_to((saved_gprs() + SAVED_FPRS) * 8u, 16); }

static void save_arguments(CfAbiEmitter *e, uint32_t save) {
    for (uint32_t k = 0; k < saved_gprs(); k++) store_gpr(e, arg_gpr((uint8_t)k), B_SP, save + 8u * k, 8);
    for (uint32_t k = 0; k < SAVED_FPRS; k++) store_fpr(e, (int)k, B_SP, save + 8u * (saved_gprs() + k), 8);
}

/* Where an incoming piece is, once the registers are saved. */
static void incoming(const Piece *p, uint32_t save, int *base, uint32_t *off) {
    switch (p->loc) {
    case LOC_GPR: *base = B_SP; *off = save + 8u * p->reg; break;
    case LOC_FPR: *base = B_SP; *off = save + 8u * (saved_gprs() + p->reg); break;
    default:      *base = B_FP; *off = 16u + p->stack_off; break;
    }
}

/* Moves a scalar from its incoming place to its outgoing one. */
static void move_scalar(CfAbiEmitter *e, const Place *from, const Place *to, bool fp, uint32_t save) {
    int base;
    uint32_t off;
    const Piece *src = &from->pieces[0], *dst = &to->pieces[0];
    incoming(src, save, &base, &off);
    uint32_t size = src->loc == LOC_STACK ? src->size : 8u;
    if (fp) {
        if (dst->loc == LOC_FPR) load_fpr(e, dst->reg, base, off, dst->size);
        else if (dst->loc == LOC_GPR) load_gpr(e, arg_gpr(dst->reg), base, off, 8, false);
        else copy_bytes(e, B_SP, dst->stack_off, base, off, dst->size < size ? dst->size : size);
        if (to->count > 1 && to->pieces[1].loc == LOC_GPR)
            load_gpr(e, arg_gpr(to->pieces[1].reg), base, off, 8, false);
        return;
    }
    if (dst->loc == LOC_GPR) {
        load_gpr(e, arg_gpr(dst->reg), base, off, src->loc == LOC_STACK ? size : 8u, from->is_signed);
    } else if (src->loc == LOC_STACK) {
        copy_bytes(e, B_SP, dst->stack_off, base, off, dst->size < size ? dst->size : size);
    } else {
        load_gpr(e, data_reg(), base, off, 8, false);
        store_gpr(e, data_reg(), B_SP, dst->stack_off, dst->size);
    }
}

/* Puts an address (base + off) where an outgoing pointer argument goes. */
static void put_address(CfAbiEmitter *e, const Piece *dst, int base, uint32_t off) {
    if (dst->loc == LOC_GPR) {
        lea(e, arg_gpr(dst->reg), base, off);
    } else {
        lea(e, data_reg(), base, off);
        store_gpr(e, data_reg(), B_SP, dst->stack_off, 8);
    }
}

static void put_loaded(CfAbiEmitter *e, const Piece *dst, int base, uint32_t off) {
    if (dst->loc == LOC_GPR) {
        load_gpr(e, arg_gpr(dst->reg), base, off, 8, false);
    } else {
        load_gpr(e, data_reg(), base, off, 8, false);
        store_gpr(e, data_reg(), B_SP, dst->stack_off, 8);
    }
}

static void call_target(CfAbiEmitter *e, enum CfAbiTarget kind, uint32_t target, int base, uint32_t off,
                        uint32_t fprs) {
    if (s_arm64) {
        switch (kind) {
        case CF_ABI_TARGET_IMPORT:
            emit_ref(e, CF_EMBED_REF_ARM64_PAGE_GOT, 16, CF_EMBED_TARGET_EXTERN, target);
            emit32(e, 0x90000010u);                /* adrp x16, slot */
            emit32(e, 0xF9400210u);                /* ldr x16, [x16, #slot] */
            emit32(e, cf_embed_arm64_ptrauth() ? 0xD63F0A1Fu : 0xD63F0200u); /* blraaz x16 / blr x16 */
            break;
        case CF_ABI_TARGET_CORE:
            emit_ref(e, CF_EMBED_REF_ARM64_BRANCH26, 0, CF_EMBED_TARGET_CORE, target);
            emit32(e, 0x94000000u);                /* bl */
            break;
        default:
            load_gpr(e, 16, base, off, 8, false);
            emit32(e, cf_embed_arm64_ptrauth() ? 0xD63F0A1Fu : 0xD63F0200u); /* blraaz x16 / blr x16 */
            break;
        }
        return;
    }
    switch (kind) {
    case CF_ABI_TARGET_IMPORT:
    case CF_ABI_TARGET_CORE:
        emit_ref(e, kind == CF_ABI_TARGET_IMPORT ? CF_EMBED_REF_X64_GOT : CF_EMBED_REF_X64_LEA, 11,
                 kind == CF_ABI_TARGET_IMPORT ? CF_EMBED_TARGET_EXTERN : CF_EMBED_TARGET_CORE, target);
        emit_byte(e, 0x4C); emit_byte(e, 0x8D); emit_byte(e, 0x1D); emit32(e, 0);   /* lea r11, [rip] */
        break;
    default:
        load_gpr(e, 11, base, off, 8, false);
        break;
    }
    emit_byte(e, 0xB8);                            /* mov eax, #fprs */
    emit32(e, fprs);
    emit_byte(e, 0x41); emit_byte(e, 0xFF); emit_byte(e, 0xD3);   /* call r11 */
}

static void store_result_pieces(CfAbiEmitter *e, const Place *ret, uint32_t at) {
    for (uint8_t k = 0; k < ret->count; k++) {
        const Piece *p = &ret->pieces[k];
        if (p->loc == LOC_GPR) store_gpr(e, ret_gpr(p->reg), B_SP, at + p->value_off, 8);
        else store_fpr(e, p->reg, B_SP, at + p->value_off, p->size);
    }
}

static Assignment s_native, s_internal;

static uint32_t begin(CfAbiEmitter *e) {
    s_arm64 = g_cf.target_arch == ARCH_ARM64;
    s_win64 = win64_abi();
    while (e->size % 16u) {
        if (s_arm64) emit32(e, 0xD503201Fu);       /* nop */
        else emit_byte(e, 0xCC);
    }
    return e->text_offset + e->size;
}

uint32_t cf_abi_emit_call_adapter(CfAbiEmitter *e, const CfAbiSig *sig, enum CfAbiTarget kind, uint32_t target) {
    uint32_t start = begin(e);
    bool indirect = kind == CF_ABI_TARGET_INDIRECT;
    assign(sig, true, indirect, &s_internal);
    assign(sig, false, false, &s_native);

    uint32_t save = s_native.stack_size;
    uint32_t temps = save + save_bytes();
    uint32_t temp_off[MAX_PLACES];
    uint32_t at = temps;
    for (uint8_t i = 0; i < sig->count; i++) {
        temp_off[i] = at;
        if (s_native.args[i].kind != ARG_SCALAR) at += align_to(cf_type_size(sig->params[i]) + 8u, 16);
    }
    uint32_t ret_off = at;
    if (s_native.ret_kind == RET_AGG_REGS || s_native.ret_kind == RET_AGG_MEMORY)
        at += align_to(cf_type_size(sig->ret) + 16u, 16);
    uint32_t frame = align_to(at, 16);

    prologue(e, frame);
    save_arguments(e, save);
    int base;
    uint32_t off;
    for (uint8_t i = 0; i < sig->count; i++) {
        if (s_native.args[i].kind == ARG_SCALAR) continue;
        incoming(&s_internal.args[i].pieces[0], save, &base, &off);
        load_gpr(e, base_reg(B_P1), base, off, 8, false);
        copy_bytes(e, B_SP, temp_off[i], B_P1, 0, cf_type_size(sig->params[i]));
    }
    for (uint8_t i = 0; i < sig->count; i++) {
        const Place *n = &s_native.args[i];
        if (n->kind == ARG_SCALAR) {
            move_scalar(e, &s_internal.args[i], n, ty_is_float(sig->params[i]), save);
        } else if (n->kind == ARG_AGG_REF) {
            put_address(e, &n->pieces[0], B_SP, temp_off[i]);
        } else {
            for (uint8_t k = 0; k < n->count; k++) {
                const Piece *p = &n->pieces[k];
                if (p->loc == LOC_GPR) load_gpr(e, arg_gpr(p->reg), B_SP, temp_off[i] + p->value_off, 8, false);
                else if (p->loc == LOC_FPR) load_fpr(e, p->reg, B_SP, temp_off[i] + p->value_off, p->size);
                else copy_bytes(e, B_SP, p->stack_off, B_SP, temp_off[i] + p->value_off, p->size);
            }
        }
    }
    if (s_native.ret_kind == RET_AGG_MEMORY) lea(e, s_arm64 ? 8 : arg_gpr(0), B_SP, ret_off);
    base = B_SP;
    off = 0;
    if (indirect) incoming(&s_internal.args[sig->count].pieces[0], save, &base, &off);
    call_target(e, kind, target, base, off, s_native.fprs);
    if (s_native.ret_kind == RET_AGG_REGS) store_result_pieces(e, &s_native.ret, ret_off);
    if (s_native.ret_kind == RET_AGG_REGS || s_native.ret_kind == RET_AGG_MEMORY)
        lea(e, 0, B_SP, ret_off);
    epilogue(e);
    return start;
}

uint32_t cf_abi_emit_entry_adapter(CfAbiEmitter *e, const CfAbiSig *sig, uint32_t core) {
    uint32_t start = begin(e);
    assign(sig, false, false, &s_native);
    assign(sig, true, false, &s_internal);

    uint32_t save = s_internal.stack_size;
    uint32_t temps = save + save_bytes();
    uint32_t temp_off[MAX_PLACES];
    uint32_t at = temps;
    for (uint8_t i = 0; i < sig->count; i++) {
        temp_off[i] = at;
        const Place *n = &s_native.args[i];
        if (n->kind == ARG_AGG && n->pieces[0].loc != LOC_STACK) at += align_to(cf_type_size(sig->params[i]) + 8u, 16);
    }
    uint32_t frame = align_to(at, 16);

    prologue(e, frame);
    save_arguments(e, save);
    int base;
    uint32_t off;
    for (uint8_t i = 0; i < sig->count; i++) {
        const Place *n = &s_native.args[i];
        if (n->kind != ARG_AGG || n->pieces[0].loc == LOC_STACK) continue;
        for (uint8_t k = 0; k < n->count; k++) {
            const Piece *p = &n->pieces[k];
            incoming(p, save, &base, &off);
            copy_bytes(e, B_SP, temp_off[i] + p->value_off, base, off, p->loc == LOC_FPR ? p->size : 8u);
        }
    }
    for (uint8_t i = 0; i < sig->count; i++) {
        const Place *n = &s_native.args[i];
        const Piece *dst = &s_internal.args[i].pieces[0];
        if (n->kind == ARG_SCALAR) {
            move_scalar(e, n, &s_internal.args[i], ty_is_float(sig->params[i]), save);
        } else if (n->kind == ARG_AGG_REF) {
            incoming(&n->pieces[0], save, &base, &off);
            put_loaded(e, dst, base, off);
        } else if (n->pieces[0].loc == LOC_STACK) {
            put_address(e, dst, B_FP, 16u + n->pieces[0].stack_off);
        } else {
            put_address(e, dst, B_SP, temp_off[i]);
        }
    }
    call_target(e, CF_ABI_TARGET_CORE, core, B_SP, 0, s_internal.fprs);
    if (s_native.ret_kind == RET_AGG_REGS) {
        move_result_to_p1(e);
        for (uint8_t k = 0; k < s_native.ret.count; k++) {
            const Piece *p = &s_native.ret.pieces[k];
            if (p->loc == LOC_GPR) load_gpr(e, ret_gpr(p->reg), B_P1, p->value_off, 8, false);
            else load_fpr(e, p->reg, B_P1, p->value_off, p->size);
        }
    } else if (s_native.ret_kind == RET_AGG_MEMORY) {
        move_result_to_p1(e);
        load_gpr(e, base_reg(B_P2), B_SP, save + 8u * (s_arm64 ? 8u : 0u), 8, false);
        copy_bytes(e, B_P2, 0, B_P1, 0, cf_type_size(sig->ret));
        if (!s_arm64) {
            emit_byte(e, 0x4C); emit_byte(e, 0x89); emit_byte(e, 0xD8);   /* mov rax, r11 */
        }
    }
    epilogue(e);
    return start;
}
