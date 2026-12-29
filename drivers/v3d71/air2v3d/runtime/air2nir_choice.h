/* Textures and samplers chosen at run time.
 *
 * A texture unit is told the texture by its number in the shader's code, so "(night ? a : b).sample(s, uv)" has
 * no direct translation. Before the translation each read of a chosen texture (or with a chosen sampler) becomes one
 * read for each texture it can be, and the result is picked by a number that follows the choice: a select or phi
 * of textures gets a twin of integers. Reads have no side effects, so the extra ones only cost time.
 * Stores, atomics and fences are left alone; the translator refuses them as before. */
#ifndef AIR2NIR_CHOICE_H
#define AIR2NIR_CHOICE_H

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/Core.h>

enum { CHOICE_LEAVES = 16, CHOICE_NODES = 128 };

struct choice {
    LLVMBuilderRef b;
    LLVMTypeRef i32;
    LLVMValueRef leaf[CHOICE_LEAVES];
    unsigned leaves;
    LLVMValueRef node[CHOICE_NODES], number[CHOICE_NODES]; /* a select or phi of textures, and its twin */
    unsigned nodes;
};

/* What the variable read by load 'v' holds, if it is written once, whole, with a pointer: else NULL. */
static LLVMValueRef choice_held(LLVMValueRef v) {
    LLVMValueRef var = LLVMGetOperand(v, 0), held = NULL;
    if (!LLVMIsAAllocaInst(var)) return NULL;
    for (LLVMUseRef u = LLVMGetFirstUse(var); u; u = LLVMGetNextUse(u)) {
        LLVMValueRef user = LLVMGetUser(u);
        if (LLVMIsALoadInst(user)) continue;
        if (!LLVMIsAStoreInst(user) || held || LLVMGetOperand(user, 1) != var) return NULL;
        held = LLVMGetOperand(user, 0);
    }
    return held && LLVMGetTypeKind(LLVMTypeOf(held)) == LLVMPointerTypeKind ? held : NULL;
}

static bool choice_cast(LLVMValueRef v) {
    if (!v || !LLVMIsAInstruction(v)) return false;
    const LLVMOpcode op = LLVMGetInstructionOpcode(v);
    if (op == LLVMLoad) return choice_held(v) != NULL;
    return op == LLVMIntToPtr || op == LLVMPtrToInt || op == LLVMBitCast || op == LLVMAddrSpaceCast ||
           op == LLVMFreeze;
}

/* Metal's compiler sends a texture through a variable and a 64-bit integer when it chose among variables. */
static LLVMValueRef choice_plain(LLVMValueRef v) {
    while (choice_cast(v))
        v = LLVMIsALoadInst(v) ? choice_held(v) : LLVMGetOperand(v, 0);
    return v;
}

static bool choice_is(LLVMValueRef v) {
    if (!v || !LLVMIsAInstruction(v)) return false;
    const LLVMTypeKind t = LLVMGetTypeKind(LLVMTypeOf(v));
    if (t != LLVMPointerTypeKind && (t != LLVMIntegerTypeKind || LLVMGetIntTypeWidth(LLVMTypeOf(v)) != 64))
        return false;
    const LLVMOpcode op = LLVMGetInstructionOpcode(v);
    return op == LLVMPHI || (op == LLVMSelect && !LLVMIsAConstantInt(LLVMGetOperand(v, 0)));
}

static bool choice_null(LLVMValueRef v) {
    return LLVMIsAConstantPointerNull(v) || (LLVMIsAConstantInt(v) && !LLVMConstIntGetZExtValue(v)) ||
           LLVMIsAUndefValue(v) || LLVMIsAPoisonValue(v);
}

/* Which textures 'v' can be. False if one of them may not be there where the read is, or if there are too many. */
static bool choice_collect(struct choice *c, LLVMValueRef v, bool through_phi) {
    v = choice_plain(v);
    if (choice_is(v)) {
        for (unsigned i = 0; i < c->nodes; ++i)
            if (c->node[i] == v) return true;
        if (c->nodes == CHOICE_NODES) return false;
        c->node[c->nodes] = v;
        c->number[c->nodes++] = NULL;
        if (LLVMGetInstructionOpcode(v) == LLVMSelect)
            return choice_collect(c, LLVMGetOperand(v, 1), through_phi) &&
                   choice_collect(c, LLVMGetOperand(v, 2), through_phi);
        for (unsigned i = 0, n = LLVMCountIncoming(v); i < n; ++i)
            if (!choice_collect(c, LLVMGetIncomingValue(v, i), true)) return false;
        return true;
    }
    if (choice_null(v)) return true;
    if (LLVMGetTypeKind(LLVMTypeOf(v)) != LLVMPointerTypeKind) return false;
    if (LLVMIsAInstruction(v) && through_phi) {
        LLVMBasicBlockRef bb = LLVMGetInstructionParent(v);
        if (bb != LLVMGetEntryBasicBlock(LLVMGetBasicBlockParent(bb))) return false;
    }
    for (unsigned i = 0; i < c->leaves; ++i)
        if (c->leaf[i] == v) return true;
    if (c->leaves == CHOICE_LEAVES) return false;
    c->leaf[c->leaves++] = v;
    return true;
}

/* The number of the texture that 'v' is: its place in 'leaf'. */
static LLVMValueRef choice_number(struct choice *c, LLVMValueRef v) {
    v = choice_plain(v);
    if (!choice_is(v)) {
        for (unsigned i = 0; i < c->leaves; ++i)
            if (c->leaf[i] == v) return LLVMConstInt(c->i32, i, 0);
        return LLVMConstInt(c->i32, CHOICE_LEAVES, 0); /* none: the read gives 0 */
    }
    unsigned k = 0;
    while (c->node[k] != v)
        ++k;
    if (c->number[k]) return c->number[k];
    if (LLVMGetInstructionOpcode(v) == LLVMSelect) {
        LLVMValueRef x = choice_number(c, LLVMGetOperand(v, 1)), y = choice_number(c, LLVMGetOperand(v, 2));
        if (!c->number[k]) { /* else made on the way, around a loop */
            LLVMPositionBuilderBefore(c->b, v);
            c->number[k] = LLVMBuildSelect(c->b, LLVMGetOperand(v, 0), x, y, "");
        }
        return c->number[k];
    }
    LLVMPositionBuilderBefore(c->b, v);
    LLVMValueRef phi = c->number[k] = LLVMBuildPhi(c->b, c->i32, "");
    for (unsigned i = 0, n = LLVMCountIncoming(v); i < n; ++i) {
        LLVMValueRef x = choice_number(c, LLVMGetIncomingValue(v, i));
        LLVMBasicBlockRef from = LLVMGetIncomingBlock(v, i);
        LLVMAddIncoming(phi, &x, &from, 1);
    }
    return phi;
}

static bool choice_reads(const char *name) {
    static const char *const kReads[] = {"air.sample_",         "air.gather_",     "air.read_",
                                         "air.get_width_",      "air.get_height_", "air.get_depth_",
                                         "air.get_array_size_", "air.get_num_",    "air.is_null_texture_",
                                         "air.is_null_depth_",  "air.calculate_"};
    for (unsigned i = 0; i < sizeof(kReads) / sizeof(kReads[0]); ++i)
        if (!strncmp(name, kReads[i], strlen(kReads[i]))) return true;
    return false;
}

/* One read for each texture that operand 'op' of 'call' can be. */
static bool choice_split(struct choice *c, LLVMValueRef call, unsigned op) {
    c->leaves = c->nodes = 0;
    if (!choice_collect(c, LLVMGetOperand(call, op), false) || !c->leaves) return false;
    LLVMValueRef number = choice_number(c, LLVMGetOperand(call, op)), one[CHOICE_LEAVES], is[CHOICE_LEAVES];
    LLVMPositionBuilderBefore(c->b, call);
    for (unsigned i = 0; i < c->leaves; ++i) {
        one[i] = LLVMInstructionClone(call);
        LLVMInsertIntoBuilder(c->b, one[i]);
        LLVMSetOperand(one[i], op, c->leaf[i]);
        is[i] = LLVMBuildICmp(c->b, LLVMIntEQ, number, LLVMConstInt(c->i32, i, 0), "");
    }
    LLVMTypeRef t = LLVMTypeOf(call);
    const bool parts =
        LLVMGetTypeKind(t) == LLVMStructTypeKind; /* the value, and whether its pages are there */
    LLVMValueRef all = parts ? LLVMGetUndef(t) : NULL;
    for (unsigned m = 0, n = parts ? LLVMCountStructElementTypes(t) : 1; m < n; ++m) {
        LLVMValueRef r = LLVMConstNull(parts ? LLVMStructGetTypeAtIndex(t, m) : t);
        for (unsigned i = 0; i < c->leaves; ++i)
            r = LLVMBuildSelect(c->b, is[i], parts ? LLVMBuildExtractValue(c->b, one[i], m, "") : one[i], r,
                                "");
        all = parts ? LLVMBuildInsertValue(c->b, all, r, m, "") : r;
    }
    LLVMReplaceAllUsesWith(call, all);
    LLVMInstructionEraseFromParent(call);
    return true;
}

/* A choice that nothing but other such choices uses any more. */
static bool choice_unused(LLVMValueRef v, LLVMValueRef *seen, unsigned *n) {
    for (unsigned i = 0; i < *n; ++i)
        if (seen[i] == v) return true;
    if (*n == CHOICE_NODES) return false;
    seen[(*n)++] = v;
    for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u))
        if (!(choice_is(LLVMGetUser(u)) || choice_cast(LLVMGetUser(u))) ||
            !choice_unused(LLVMGetUser(u), seen, n))
            return false;
    return true;
}

static void choose_textures(LLVMContextRef lctx, LLVMValueRef fn) {
    struct choice *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->b = LLVMCreateBuilderInContext(lctx);
    c->i32 = LLVMInt32TypeInContext(lctx);
    bool any = false;
    unsigned budget = 512; /* reads made; a texture and a sampler chosen among many multiply */
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(bb), next; i; i = next) {
            next = LLVMGetNextInstruction(i);
            LLVMValueRef callee = LLVMIsACallInst(i) ? LLVMGetCalledValue(i) : NULL,
                         before = LLVMGetPreviousInstruction(i);
            size_t len;
            if (!callee || !LLVMIsAFunction(callee) || !choice_reads(LLVMGetValueName2(callee, &len)))
                continue;
            for (unsigned o = 0, n = LLVMGetNumArgOperands(i); o < n; ++o) {
                LLVMValueRef x = LLVMGetOperand(i, o);
                if (LLVMGetTypeKind(LLVMTypeOf(x)) != LLVMPointerTypeKind ||
                    (x == choice_plain(x) && !choice_is(x)))
                    continue;
                if (!budget || !choice_split(c, i, o)) break;
                budget -= budget < c->leaves ? budget : c->leaves;
                any = true;
                next = before ? LLVMGetNextInstruction(before)
                              : LLVMGetFirstInstruction(bb); /* they may choose a sampler too */
                break;
            }
        }
    }
    LLVMDisposeBuilder(c->b);
    free(c);
    for (bool more = any; more;) {
        more = false;
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb && !more; bb = LLVMGetNextBasicBlock(bb)) {
            for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i && !more; i = LLVMGetNextInstruction(i)) {
                LLVMValueRef seen[CHOICE_NODES];
                unsigned n = 0;
                if (!(choice_is(i) || choice_cast(i)) || !choice_unused(i, seen, &n)) continue;
                LLVMReplaceAllUsesWith(i, LLVMGetUndef(LLVMTypeOf(i)));
                LLVMInstructionEraseFromParent(i);
                more = true;
            }
        }
    }
    /* and the variables that held them */
    for (LLVMBasicBlockRef bb = any ? LLVMGetFirstBasicBlock(fn) : NULL; bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(bb), next; i; i = next) {
            next = LLVMGetNextInstruction(i);
            LLVMUseRef u = LLVMIsAStoreInst(i) && LLVMIsAAllocaInst(LLVMGetOperand(i, 1)) &&
                                   LLVMGetTypeKind(LLVMTypeOf(LLVMGetOperand(i, 0))) == LLVMPointerTypeKind
                               ? LLVMGetFirstUse(LLVMGetOperand(i, 1))
                               : NULL;
            if (u && !LLVMGetNextUse(u)) LLVMInstructionEraseFromParent(i);
        }
    }
}

#endif
