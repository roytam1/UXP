/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/arm64/CodeGenerator-arm64.h"

#include "mozilla/MathAlgorithms.h"

#include "jscntxt.h"
#include "jscompartment.h"
#include "jsnum.h"

#include "jit/CodeGenerator.h"
#include "jit/JitCompartment.h"
#include "jit/JitFrames.h"
#include "jit/MIR.h"
#include "jit/MIRGraph.h"
#include "vm/Shape.h"
#include "vm/TraceLogging.h"

#include "jsscriptinlines.h"

#include "jit/MacroAssembler-inl.h"
#include "jit/shared/CodeGenerator-shared-inl.h"

using namespace js;
using namespace js::jit;

using mozilla::NegativeInfinity;
using JS::GenericNaN;

// shared
CodeGeneratorARM64::CodeGeneratorARM64(MIRGenerator* gen, LIRGraph* graph, MacroAssembler* masm)
  : CodeGeneratorShared(gen, graph, masm)
{
}

bool
CodeGeneratorARM64::generateOutOfLineCode()
{
    if (!CodeGeneratorShared::generateOutOfLineCode())
        return false;

    if (deoptLabel_.used()) {
        masm.bind(&deoptLabel_);
        masm.push(ImmWord(frameSize()));
        masm.branch(gen->jitRuntime()->getGenericBailoutHandler());
    }
    return !masm.oom();
}

void
CodeGeneratorARM64::emitBranch(Assembler::Condition cond, MBasicBlock* mirTrue, MBasicBlock* mirFalse)
{
    if (isNextBlock(mirFalse->lir())) {
        jumpToBlock(mirTrue, cond);
    } else {
        jumpToBlock(mirFalse, Assembler::InvertCondition(cond));
        jumpToBlock(mirTrue);
    }
}

void
OutOfLineBailout::accept(CodeGeneratorARM64* codegen)
{
    codegen->visitOutOfLineBailout(this);
}

void
CodeGeneratorARM64::visitTestIAndBranch(LTestIAndBranch* test)
{
    Register input = ToRegister(test->input());
    MBasicBlock* mirTrue = test->ifTrue();
    MBasicBlock* mirFalse = test->ifFalse();

    masm.test32(input, input);

    // Jump to the True block if NonZero.
    // Jump to the False block if Zero.
    if (isNextBlock(mirFalse->lir())) {
        jumpToBlock(mirTrue, Assembler::NonZero);
    } else {
        jumpToBlock(mirFalse, Assembler::Zero);
        if (!isNextBlock(mirTrue->lir())) {
            jumpToBlock(mirTrue);
        }
    }
}

void
CodeGeneratorARM64::visitCompare(LCompare* comp)
{
    const MCompare* mir = comp->mir();
    const MCompare::CompareType type = mir->compareType();
    const Assembler::Condition cond = JSOpToCondition(type, comp->jsop());
    const Register leftreg = ToRegister(comp->getOperand(0));
    const LAllocation* right = comp->getOperand(1);
    const Register defreg = ToRegister(comp->getDef(0));

    if (type == MCompare::Compare_Object) {
        masm.cmpPtrSet(cond, leftreg, ToRegister(right), defreg);
        return;
    }

    if (right->isConstant()) {
        masm.cmp32Set(cond, leftreg, Imm32(ToInt32(right)), defreg);
    } else {
        masm.cmp32Set(cond, leftreg, ToRegister(right), defreg);
    }
}

void
CodeGeneratorARM64::visitCompareAndBranch(LCompareAndBranch* comp)
{
    const MCompare* mir = comp->cmpMir();
    const MCompare::CompareType type = mir->compareType();
    const LAllocation* left = comp->left();
    const LAllocation* right = comp->right();

    if (type == MCompare::Compare_Object) {
        masm.cmpPtr(ToRegister(left), ToRegister(right));
    } else if (right->isConstant()) {
        masm.cmp32(ToRegister(left), Imm32(ToInt32(right)));
    } else {
        masm.cmp32(ToRegister(left), ToRegister(right));
    }

    Assembler::Condition cond = JSOpToCondition(type, comp->jsop());
    emitBranch(cond, comp->ifTrue(), comp->ifFalse());
}

void
CodeGeneratorARM64::bailoutIf(Assembler::Condition condition, LSnapshot* snapshot)
{
    Label label;
    masm.B(condition, &label);
    bailoutFrom(&label, snapshot);
}

void
CodeGeneratorARM64::bailoutFrom(Label* label, LSnapshot* snapshot)
{
    MOZ_ASSERT_IF(!masm.oom(), label->used() && !label->bound());
    encode(snapshot);
    InlineScriptTree* tree = snapshot->mir()->block()->trackedTree();
    OutOfLineBailout* ool = new(alloc()) OutOfLineBailout(snapshot);
    addOutOfLineCode(ool, new(alloc()) BytecodeSite(tree, tree->script()->code()));
    masm.retarget(label, ool->entry());
}

void
CodeGeneratorARM64::bailout(LSnapshot* snapshot)
{
    Label label;
    masm.jump(&label);
    bailoutFrom(&label, snapshot);
}

void
CodeGeneratorARM64::visitOutOfLineBailout(OutOfLineBailout* ool)
{
    masm.push(ImmWord(ool->snapshot()->snapshotOffset()));
    masm.jump(&deoptLabel_);
}

void
CodeGeneratorARM64::visitMinMaxD(LMinMaxD* ins)
{
    ARMFPRegister lhs(ToFloatRegister(ins->first()), 64);
    ARMFPRegister rhs(ToFloatRegister(ins->second()), 64);
    ARMFPRegister output(ToFloatRegister(ins->output()), 64);
    if (ins->mir()->isMax()) {
        masm.Fmax(output, lhs, rhs);
    } else {
        masm.Fmin(output, lhs, rhs);
    }
}

void
CodeGeneratorARM64::visitMinMaxF(LMinMaxF* ins)
{
    ARMFPRegister lhs(ToFloatRegister(ins->first()), 32);
    ARMFPRegister rhs(ToFloatRegister(ins->second()), 32);
    ARMFPRegister output(ToFloatRegister(ins->output()), 32);
    if (ins->mir()->isMax()) {
        masm.Fmax(output, lhs, rhs);
    } else {
        masm.Fmin(output, lhs, rhs);
    }
}

void
CodeGeneratorARM64::visitAbsD(LAbsD* ins)
{
    ARMFPRegister input(ToFloatRegister(ins->input()), 64);
    masm.Fabs(ARMFPRegister(ToFloatRegister(ins->output()), input.size()), input);
}

void
CodeGeneratorARM64::visitAbsF(LAbsF* ins)
{
    ARMFPRegister input(ToFloatRegister(ins->input()), 32);
    masm.Fabs(ARMFPRegister(ToFloatRegister(ins->output()), input.size()), input);
}

void
CodeGeneratorARM64::visitSqrtD(LSqrtD* ins)
{
    ARMFPRegister input(ToFloatRegister(ins->input()), 64);
    ARMFPRegister output(ToFloatRegister(ins->output()), 64);
    masm.Fsqrt(output, input);
}

void
CodeGeneratorARM64::visitSqrtF(LSqrtF* ins)
{
    ARMFPRegister input(ToFloatRegister(ins->input()), 32);
    ARMFPRegister output(ToFloatRegister(ins->output()), 32);
    masm.Fsqrt(output, input);
}

template <typename T>
static ARMRegister
toWRegister(const T* a)
{
    return ARMRegister(ToRegister(a), 32);
}


static Operand
toWOperand(const LAllocation* allocation)
{
    if (allocation->isConstant())
        return Operand(ToInt32(allocation));
    return Operand(toWRegister(allocation));
}

void
CodeGeneratorARM64::visitAddI(LAddI* ins)
{
    const LAllocation* lhs = ins->getOperand(0);
    const LAllocation* rhs = ins->getOperand(1);
    const LDefinition* dest = ins->getDef(0);

    // Platforms with three-operand arithmetic ops don't need recovery.
    MOZ_ASSERT(!ins->recoversInput());

    if (ins->snapshot()) {
        masm.Adds(toWRegister(dest), toWRegister(lhs), toWOperand(rhs));
        bailoutIf(Assembler::Overflow, ins->snapshot());
    } else {
        masm.Add(toWRegister(dest), toWRegister(lhs), toWOperand(rhs));
    }
}

void
CodeGeneratorARM64::visitSubI(LSubI* ins)
{
    const LAllocation* lhs = ins->getOperand(0);
    const LAllocation* rhs = ins->getOperand(1);
    const LDefinition* dest = ins->getDef(0);

    // Platforms with three-operand arithmetic ops don't need recovery.
    MOZ_ASSERT(!ins->recoversInput());

    if (ins->snapshot()) {
        masm.Subs(toWRegister(dest), toWRegister(lhs), toWOperand(rhs));
        bailoutIf(Assembler::Overflow, ins->snapshot());
    } else {
        masm.Sub(toWRegister(dest), toWRegister(lhs), toWOperand(rhs));
    }
}

void
CodeGeneratorARM64::visitMulI(LMulI* ins)
{
    const ARMRegister lhs = toWRegister(ins->lhs());
    const ARMRegister output = toWRegister(ins->output());
    const ARMRegister rhs = ins->rhs()->isConstant() ? wzr : toWRegister(ins->rhs());
    MMul* mir = ins->mir();
    vixl::UseScratchRegisterScope temps(&masm.asVIXL());

    ARMRegister multiplier = rhs;
    if (ins->rhs()->isConstant()) {
        multiplier = temps.AcquireW();
        masm.Mov(multiplier, ToInt32(ins->rhs()));
    }

    if (mir->canOverflow()) {
        ARMRegister product = temps.AcquireX();
        masm.Smull(product, lhs, multiplier);
        masm.Cmp(product, Operand(product.W(), vixl::SXTW));
        bailoutIf(Assembler::NotEqual, ins->snapshot());
        masm.Mov(output, product.W());
    } else {
        masm.Mul(output, lhs, multiplier);
    }

    if (mir->canBeNegativeZero()) {
        Label nonZero;
        masm.Cbnz(output, &nonZero);
        // A zero product is negative zero if either operand was negative.
        masm.Cmp(lhs, 0);
        bailoutIf(Assembler::Signed, ins->snapshot());
        masm.Cmp(multiplier, 0);
        bailoutIf(Assembler::Signed, ins->snapshot());
        masm.bind(&nonZero);
    }
}


void
CodeGeneratorARM64::visitDivI(LDivI* ins)
{
    const Register lhs = ToRegister(ins->lhs());
    const Register rhs = ToRegister(ins->rhs());
    const Register output = ToRegister(ins->output());

    const ARMRegister lhs32 = toWRegister(ins->lhs());
    const ARMRegister rhs32 = toWRegister(ins->rhs());
    const ARMRegister temp32 = toWRegister(ins->getTemp(0));
    const ARMRegister output32 = toWRegister(ins->output());

    MDiv* mir = ins->mir();

    Label done;

    // Handle division by zero.
    if (mir->canBeDivideByZero()) {
        masm.test32(rhs, rhs);
        if (mir->trapOnError()) {
            Label nonZero;
            masm.j(Assembler::NonZero, &nonZero);
            masm.B(wasm::TrapDesc(mir->trapOffset(), wasm::Trap::IntegerDivideByZero, masm.framePushed()));
            masm.bind(&nonZero);
        } else if (mir->canTruncateInfinities()) {
            // Truncated division by zero is zero: (Infinity|0 = 0).
            Label nonZero;
            masm.j(Assembler::NonZero, &nonZero);
            masm.Mov(output32, wzr);
            masm.jump(&done);
            masm.bind(&nonZero);
        } else {
            MOZ_ASSERT(mir->fallible());
            bailoutIf(Assembler::Zero, ins->snapshot());
        }
    }

    // Handle an integer overflow from (INT32_MIN / -1).
    // The integer division gives INT32_MIN, but should be -(double)INT32_MIN.
    if (mir->canBeNegativeOverflow()) {
        Label notOverflow;

        // Branch to handle the non-overflow cases.
        masm.branch32(Assembler::NotEqual, lhs, Imm32(INT32_MIN), &notOverflow);
        masm.branch32(Assembler::NotEqual, rhs, Imm32(-1), &notOverflow);

        // Handle overflow.
        if (mir->trapOnError()) {
            masm.B(wasm::TrapDesc(mir->trapOffset(), wasm::Trap::IntegerOverflow, masm.framePushed()));
        } else if (mir->canTruncateOverflow()) {
            // (-INT32_MIN)|0 == INT32_MIN, which is already in lhs.
            masm.move32(lhs, output);
            masm.jump(&done);
        } else {
            MOZ_ASSERT(mir->fallible());
            bailout(ins->snapshot());
        }
        masm.bind(&notOverflow);
    }

    // Handle negative zero: lhs == 0 && rhs < 0.
    if (!mir->canTruncateNegativeZero() && mir->canBeNegativeZero()) {
        Label nonZero;
        masm.branch32(Assembler::NotEqual, lhs, Imm32(0), &nonZero);
        masm.cmp32(rhs, Imm32(0));
        bailoutIf(Assembler::LessThan, ins->snapshot());
        masm.bind(&nonZero);
    }

    // Perform integer division.
    if (mir->canTruncateRemainder()) {
        masm.Sdiv(output32, lhs32, rhs32);
    } else {
        vixl::UseScratchRegisterScope temps(&masm.asVIXL());
        ARMRegister scratch32 = temps.AcquireW();

        // ARM does not automatically calculate the remainder.
        // The ISR suggests multiplication to determine whether a remainder exists.
        masm.Sdiv(scratch32, lhs32, rhs32);
        masm.Mul(temp32, scratch32, rhs32);
        masm.Cmp(lhs32, temp32);
        bailoutIf(Assembler::NotEqual, ins->snapshot());
        masm.Mov(output32, scratch32);
    }

    masm.bind(&done);
}

void
CodeGeneratorARM64::visitDivPowTwoI(LDivPowTwoI* ins)
{
    MOZ_CRASH("CodeGeneratorARM64::visitDivPowTwoI");
}

void
CodeGeneratorARM64::visitModI(LModI* ins)
{
    MMod* mir = ins->mir();
    const ARMRegister lhs = toWRegister(ins->lhs());
    const ARMRegister rhs = toWRegister(ins->rhs());
    const ARMRegister output = toWRegister(ins->output());
    const ARMRegister quotient = toWRegister(ins->callTemp());
    Label done;

    if (mir->canBeDivideByZero()) {
        if (mir->isTruncated()) {
            Label nonZero;
            masm.Cbnz(rhs, &nonZero);
            masm.Mov(output, wzr);
            masm.jump(&done);
            masm.bind(&nonZero);
        } else {
            masm.Cmp(rhs, 0);
            bailoutIf(Assembler::Equal, ins->snapshot());
        }
    }

    masm.Sdiv(quotient, lhs, rhs);
    masm.Msub(output, quotient, rhs, lhs);

    if (mir->canBeNegativeDividend() && !mir->isTruncated()) {
        masm.Cbnz(output, &done);
        masm.Cmp(lhs, 0);
        bailoutIf(Assembler::Signed, ins->snapshot());
    }

    masm.bind(&done);
}

void
CodeGeneratorARM64::visitModPowTwoI(LModPowTwoI* ins)
{
    MOZ_CRASH("visitModPowTwoI");
}

void
CodeGeneratorARM64::visitModMaskI(LModMaskI* ins)
{
    MOZ_CRASH("CodeGeneratorARM64::visitModMaskI");
}

void
CodeGeneratorARM64::visitBitNotI(LBitNotI* ins)
{
    const LAllocation* input = ins->getOperand(0);
    const LDefinition* output = ins->getDef(0);
    masm.Mvn(toWRegister(output), toWOperand(input));
}

void
CodeGeneratorARM64::visitBitOpI(LBitOpI* ins)
{
    const ARMRegister lhs = toWRegister(ins->getOperand(0));
    const Operand rhs = toWOperand(ins->getOperand(1));
    const ARMRegister dest = toWRegister(ins->getDef(0));

    switch (ins->bitop()) {
        case JSOP_BITOR:
            masm.Orr(dest, lhs, rhs);
            break;
        case JSOP_BITXOR:
            masm.Eor(dest, lhs, rhs);
            break;
        case JSOP_BITAND:
            masm.And(dest, lhs, rhs);
            break;
        default:
            MOZ_CRASH("unexpected binary opcode");
    }
}

void
CodeGeneratorARM64::visitShiftI(LShiftI* ins)
{
    const ARMRegister lhs = toWRegister(ins->lhs());
    const LAllocation* rhs = ins->rhs();
    const ARMRegister dest = toWRegister(ins->output());

    if (rhs->isConstant()) {
        int32_t shift = ToInt32(rhs) & 0x1F;
        switch (ins->bitop()) {
            case JSOP_LSH:
                masm.Lsl(dest, lhs, shift);
                break;
            case JSOP_RSH:
                masm.Asr(dest, lhs, shift);
                break;
            case JSOP_URSH:
                if (shift) {
                    masm.Lsr(dest, lhs, shift);
                } else if (ins->mir()->toUrsh()->fallible()) {
                    // x >>> 0 can overflow.
                    masm.Ands(dest, lhs, Operand(0xFFFFFFFF));
                    bailoutIf(Assembler::Signed, ins->snapshot());
                } else {
                    masm.Mov(dest, lhs);
                }
                break;
            default:
                MOZ_CRASH("Unexpected shift op");
        }
    } else {
        const ARMRegister rhsreg = toWRegister(rhs);
        switch (ins->bitop()) {
            case JSOP_LSH:
                masm.Lsl(dest, lhs, rhsreg);
                break;
            case JSOP_RSH:
                masm.Asr(dest, lhs, rhsreg);
                break;
            case JSOP_URSH:
                masm.Lsr(dest, lhs, rhsreg);
                if (ins->mir()->toUrsh()->fallible()) {
                    /// x >>> 0 can overflow.
                    masm.Cmp(dest, Operand(0));
                    bailoutIf(Assembler::LessThan, ins->snapshot());
                }
                break;
            default:
                MOZ_CRASH("Unexpected shift op");
        }
    }
}

void
CodeGeneratorARM64::visitUrshD(LUrshD* ins)
{
    const ARMRegister lhs = toWRegister(ins->lhs());
    const LAllocation* rhs = ins->rhs();
    const FloatRegister out = ToFloatRegister(ins->output());

    const Register temp = ToRegister(ins->temp());
    const ARMRegister temp32 = toWRegister(ins->temp());

    if (rhs->isConstant()) {
        int32_t shift = ToInt32(rhs) & 0x1F;
        if (shift) {
            masm.Lsr(temp32, lhs, shift);
            masm.convertUInt32ToDouble(temp, out);
        } else {
            masm.convertUInt32ToDouble(ToRegister(ins->lhs()), out);
        }
    } else {
        masm.And(temp32, toWRegister(rhs), Operand(0x1F));
        masm.Lsr(temp32, lhs, temp32);
        masm.convertUInt32ToDouble(temp, out);
    }
}

void
CodeGeneratorARM64::visitPowHalfD(LPowHalfD* ins)
{
    FloatRegister input = ToFloatRegister(ins->input());
    FloatRegister output = ToFloatRegister(ins->output());

    vixl::UseScratchRegisterScope temps(&masm.asVIXL());
    const FloatRegister scratch = FloatRegister(temps.AcquireD().code(), FloatRegisters::Double);

    Label done, sqrt;

    if (!ins->mir()->operandIsNeverNegativeInfinity()) {
        // Branch if not -Infinity.
        masm.loadConstantDouble(NegativeInfinity<double>(), scratch);

        Assembler::DoubleCondition cond = Assembler::DoubleNotEqualOrUnordered;
        if (ins->mir()->operandIsNeverNaN()) {
            cond = Assembler::DoubleNotEqual;
        }
        masm.branchDouble(cond, input, scratch, &sqrt);

        // Math.pow(-Infinity, 0.5) == Infinity.
        masm.zeroDouble(output);
        masm.subDouble(scratch, output);
        masm.jump(&done);

        masm.bind(&sqrt);
    }

    if (!ins->mir()->operandIsNeverNegativeZero()) {
        // Math.pow(-0, 0.5) == 0 == Math.pow(0, 0.5).
        // Adding 0 converts any -0 to 0.
        masm.zeroDouble(scratch);
        masm.addDouble(input, scratch);
        masm.Fsqrt(ARMFPRegister(output, 64), ARMFPRegister(scratch, 64));
    } else {
        masm.Fsqrt(ARMFPRegister(output, 64), ARMFPRegister(input, 64));
    }

    masm.bind(&done);
}

MoveOperand
CodeGeneratorARM64::toMoveOperand(const LAllocation a) const
{
    if (a.isGeneralReg())
        return MoveOperand(ToRegister(a));
    if (a.isFloatReg())
        return MoveOperand(ToFloatRegister(a));
    return MoveOperand(masm.getStackPointer(), ToStackOffset(a));
}

void
CodeGeneratorARM64::emitTableSwitchDispatch(MTableSwitch* mir, Register index, Register)
{
    Label* defaultCase = skipTrivialBlocks(mir->getDefault())->lir()->label();
    vixl::UseScratchRegisterScope temps(&masm.asVIXL());
    const ARMRegister adjusted = temps.AcquireW();
    masm.Sub(adjusted, ARMRegister(index, 32), mir->low());
    masm.Cmp(adjusted, mir->numCases());
    masm.B(Assembler::AboveOrEqual, defaultCase);

    const ARMRegister base = temps.AcquireX();
    Label table;
    // Each case occupies one instruction and must stay contiguous.
    AutoForbidPools afp(&masm, 3 + mir->numCases());
    masm.Adr(base, &table);
    masm.Add(base, base, Operand(adjusted, vixl::UXTW, 2));
    masm.Br(base);
    masm.bind(&table);

    for (size_t i = 0; i < mir->numCases(); i++)
        masm.B(skipTrivialBlocks(mir->getCase(i))->lir()->label());
}

void
CodeGeneratorARM64::visitMathD(LMathD* math)
{
    ARMFPRegister lhs(ToFloatRegister(math->lhs()), 64);
    ARMFPRegister rhs(ToFloatRegister(math->rhs()), 64);
    ARMFPRegister output(ToFloatRegister(math->output()), 64);

    switch (math->jsop()) {
        case JSOP_ADD:
            masm.Fadd(output, lhs, rhs);
            break;
        case JSOP_SUB:
            masm.Fsub(output, lhs, rhs);
            break;
        case JSOP_MUL:
            masm.Fmul(output, lhs, rhs);
            break;
        case JSOP_DIV:
            masm.Fdiv(output, lhs, rhs);
            break;
        default:
            MOZ_CRASH("unexpected opcode");
    }
}

void
CodeGeneratorARM64::visitMathF(LMathF* math)
{
    ARMFPRegister lhs(ToFloatRegister(math->lhs()), 32);
    ARMFPRegister rhs(ToFloatRegister(math->rhs()), 32);
    ARMFPRegister output(ToFloatRegister(math->output()), 32);

    switch (math->jsop()) {
        case JSOP_ADD:
            masm.Fadd(output, lhs, rhs);
            break;
        case JSOP_SUB:
            masm.Fsub(output, lhs, rhs);
            break;
        case JSOP_MUL:
            masm.Fmul(output, lhs, rhs);
            break;
        case JSOP_DIV:
            masm.Fdiv(output, lhs, rhs);
            break;
        default:
            MOZ_CRASH("unexpected opcode");
    }
}

void
CodeGeneratorARM64::visitFloor(LFloor* lir)
{
    FloatRegister input = ToFloatRegister(lir->input());
    Register output = ToRegister(lir->output());

    Label bailout;
    masm.floor(input, output, &bailout);
    bailoutFrom(&bailout, lir->snapshot());
}

void
CodeGeneratorARM64::visitFloorF(LFloorF* lir)
{
    FloatRegister input = ToFloatRegister(lir->input());
    Register output = ToRegister(lir->output());

    Label bailout;
    masm.floorf(input, output, &bailout);
    bailoutFrom(&bailout, lir->snapshot());
}

void
CodeGeneratorARM64::visitCeil(LCeil* lir)
{
    FloatRegister input = ToFloatRegister(lir->input());
    Register output = ToRegister(lir->output());

    Label bailout;
    masm.ceil(input, output, &bailout);
    bailoutFrom(&bailout, lir->snapshot());
}

void
CodeGeneratorARM64::visitCeilF(LCeilF* lir)
{
    FloatRegister input = ToFloatRegister(lir->input());
    Register output = ToRegister(lir->output());

    Label bailout;
    masm.ceilf(input, output, &bailout);
    bailoutFrom(&bailout, lir->snapshot());
}

void
CodeGeneratorARM64::emitRoundToInt32(FloatRegister src, FloatRegister temp, Register dest,
                                    unsigned size, Label* fail)
{
    const ARMFPRegister input(src, size);
    const ARMFPRegister fraction(temp, size);
    const ARMRegister output(dest, 64);
    vixl::UseScratchRegisterScope temps(&masm.asVIXL());
    const ARMFPRegister rounded = temps.AcquireSameSizeAs(input);

    masm.Fcmp(input, 0.0);
    masm.B(Assembler::Overflow, fail);

    // For negative inputs, subtracting the integral part gives an exact
    // fractional remainder. A remainder of -0.5 rounds toward zero.
    Label negative, checkRange, done;
    masm.B(vixl::lt, &negative);
    masm.Fcvtas(output, input);
    masm.Cbnz(output, &checkRange);
    const ARMRegister bits(temps.AcquireX().asUnsized(), size);
    masm.Fmov(bits, input);
    masm.Tbnz(bits, size - 1, fail);
    masm.B(&done);

    masm.bind(&negative);
    masm.Frintz(rounded, input);
    masm.Fsub(fraction, input, rounded);
    masm.Fcvtzs(output, rounded);
    masm.Fmov(rounded, -0.5);
    masm.Fcmp(fraction, rounded);
    // Check the 64-bit result before decrementing, which could otherwise wrap.
    masm.Cbz(output, &checkRange);
    masm.B(Assembler::GreaterThanOrEqual, &checkRange);
    masm.Cmp(output, Operand(output.W(), vixl::SXTW));
    masm.B(Assembler::NotEqual, fail);
    masm.Sub(output, output, 1);
    masm.B(&checkRange);

    masm.bind(&checkRange);
    masm.Cmp(output, Operand(output.W(), vixl::SXTW));
    masm.B(Assembler::NotEqual, fail);
    // If the truncated result is zero, only x < -0.5 rounds to -1.
    Label nonZero;
    masm.Cbnz(output, &nonZero);
    masm.Fcmp(fraction, rounded);
    masm.B(Assembler::GreaterThanOrEqual, fail);
    masm.Sub(output, output, 1);
    masm.bind(&nonZero);
    masm.Mov(output.W(), output.W());
    masm.bind(&done);
}

void
CodeGeneratorARM64::visitRound(LRound* lir)
{
    Label fail;
    emitRoundToInt32(ToFloatRegister(lir->input()), ToFloatRegister(lir->temp()),
                     ToRegister(lir->output()), 64, &fail);
    bailoutFrom(&fail, lir->snapshot());
}

void
CodeGeneratorARM64::visitRoundF(LRoundF* lir)
{
    Label fail;
    emitRoundToInt32(ToFloatRegister(lir->input()), ToFloatRegister(lir->temp()),
                     ToRegister(lir->output()), 32, &fail);
    bailoutFrom(&fail, lir->snapshot());
}

void
CodeGeneratorARM64::visitClzI(LClzI* lir)
{
    ARMRegister input = toWRegister(lir->input());
    ARMRegister output = toWRegister(lir->output());
    masm.Clz(output, input);
}

void
CodeGeneratorARM64::visitCtzI(LCtzI* lir)
{
    ARMRegister output = toWRegister(lir->output());
    masm.Rbit(output, toWRegister(lir->input()));
    masm.Clz(output, output);
}

void
CodeGeneratorARM64::visitTruncateDToInt32(LTruncateDToInt32* ins)
{
    emitTruncateDouble(ToFloatRegister(ins->input()), ToRegister(ins->output()),
                                          ins->mir());
}

void
CodeGeneratorARM64::visitTruncateFToInt32(LTruncateFToInt32* ins)
{
    emitTruncateFloat32(ToFloatRegister(ins->input()), ToRegister(ins->output()),
                                            ins->mir());
}

FrameSizeClass
FrameSizeClass::FromDepth(uint32_t frameDepth)
{
    return FrameSizeClass::None();
}

FrameSizeClass
FrameSizeClass::ClassLimit()
{
    return FrameSizeClass(0);
}

uint32_t
FrameSizeClass::frameSize() const
{
    MOZ_CRASH("arm64 does not use frame size classes");
}

ValueOperand
CodeGeneratorARM64::ToValue(LInstruction* ins, size_t pos)
{
    return ValueOperand(ToRegister(ins->getOperand(pos)));
}

ValueOperand
CodeGeneratorARM64::ToOutValue(LInstruction* ins)
{
    Register payloadReg = ToRegister(ins->getDef(0));
    return ValueOperand(payloadReg);
}

ValueOperand
CodeGeneratorARM64::ToTempValue(LInstruction* ins, size_t pos)
{
    return ValueOperand(ToRegister(ins->getTemp(pos)));
}

void
CodeGeneratorARM64::visitValue(LValue* value)
{
    ValueOperand result = ToOutValue(value);
    masm.moveValue(value->value(), result);
}

void
CodeGeneratorARM64::visitBox(LBox* box)
{
    const LAllocation* in = box->getOperand(0);
    const LDefinition* result = box->getDef(0);

    if (IsFloatingPointType(box->type())) {
        FloatRegister reg = ToFloatRegister(in);
        if (box->type() == MIRType::Float32) {
            masm.convertFloat32ToDouble(reg, ScratchDoubleReg);
            reg = ScratchDoubleReg;
        }
        masm.Fmov(ARMRegister(ToRegister(result), 64), ARMFPRegister(reg, 64));
    } else {
        masm.boxValue(ValueTypeFromMIRType(box->type()), ToRegister(in), ToRegister(result));
    }
}

void
CodeGeneratorARM64::visitUnbox(LUnbox* unbox)
{
    MUnbox* mir = unbox->mir();
    const ValueOperand value = ToValue(unbox, LUnbox::Input);
    const Register output = ToRegister(unbox->output());

    if (mir->fallible()) {
        vixl::UseScratchRegisterScope temps(&masm.asVIXL());
        const Register tag = temps.AcquireW().asUnsized();
        masm.splitTag(value, tag);
        bailoutCmp32(Assembler::NotEqual, tag, Imm32(MIRTypeToTag(mir->type())),
                     unbox->snapshot());
    }

    switch (mir->type()) {
      case MIRType::Int32: masm.unboxInt32(value, output); break;
      case MIRType::Boolean: masm.unboxBoolean(value, output); break;
      case MIRType::Object: masm.unboxObject(value, output); break;
      case MIRType::String: masm.unboxString(value, output); break;
      case MIRType::Symbol: masm.unboxSymbol(value, output); break;
      case MIRType::BigInt: masm.unboxNonDouble(value, output); break;
      default: MOZ_CRASH("Unexpected unbox type");
    }
}

void
CodeGeneratorARM64::visitDouble(LDouble* ins)
{
    ARMFPRegister output(ToFloatRegister(ins->getDef(0)), 64);
    masm.Fmov(output, ins->getDouble().fp());
}

void
CodeGeneratorARM64::visitFloat32(LFloat32* ins)
{
    ARMFPRegister output(ToFloatRegister(ins->getDef(0)), 32);
    masm.Fmov(output, ins->getFloat().fp());
}

void
CodeGeneratorARM64::visitTestDAndBranch(LTestDAndBranch* test)
{
    const LAllocation* opd = test->input();
    MBasicBlock* ifTrue = test->ifTrue();
    MBasicBlock* ifFalse = test->ifFalse();

    masm.Fcmp(ARMFPRegister(ToFloatRegister(opd), 64), 0.0);

    // If the compare set the 0 bit, then the result is definitely false.
    jumpToBlock(ifFalse, Assembler::Zero);

    // Overflow means one of the operands was NaN, which is also false.
    jumpToBlock(ifFalse, Assembler::Overflow);
    jumpToBlock(ifTrue);
}

void
CodeGeneratorARM64::visitTestFAndBranch(LTestFAndBranch* test)
{
    const LAllocation* opd = test->input();
    MBasicBlock* ifTrue = test->ifTrue();
    MBasicBlock* ifFalse = test->ifFalse();

    masm.Fcmp(ARMFPRegister(ToFloatRegister(opd), 32), 0.0);

    // If the compare set the 0 bit, then the result is definitely false.
    jumpToBlock(ifFalse, Assembler::Zero);

    // Overflow means one of the operands was NaN, which is also false.
    jumpToBlock(ifFalse, Assembler::Overflow);
    jumpToBlock(ifTrue);
}

void
CodeGeneratorARM64::visitCompareD(LCompareD* comp)
{
    const FloatRegister left = ToFloatRegister(comp->left());
    const FloatRegister right = ToFloatRegister(comp->right());
    ARMRegister output = toWRegister(comp->output());
    Assembler::DoubleCondition cond = JSOpToDoubleCondition(comp->mir()->jsop());

    masm.compareDouble(cond, left, right);
    masm.Cset(output, Assembler::ConditionFromDoubleCondition(cond));
}

void
CodeGeneratorARM64::visitCompareF(LCompareF* comp)
{
    const FloatRegister left = ToFloatRegister(comp->left());
    const FloatRegister right = ToFloatRegister(comp->right());
    ARMRegister output = toWRegister(comp->output());
    Assembler::DoubleCondition cond = JSOpToDoubleCondition(comp->mir()->jsop());

    masm.compareFloat(cond, left, right);
    masm.Cset(output, Assembler::ConditionFromDoubleCondition(cond));
}

void
CodeGeneratorARM64::visitCompareDAndBranch(LCompareDAndBranch* comp)
{
    const FloatRegister left = ToFloatRegister(comp->left());
    const FloatRegister right = ToFloatRegister(comp->right());
    Assembler::DoubleCondition doubleCond =
            JSOpToDoubleCondition(comp->cmpMir()->jsop());
    Assembler::Condition cond =
            Assembler::ConditionFromDoubleCondition(doubleCond);

    masm.compareDouble(doubleCond, left, right);
    emitBranch(cond, comp->ifTrue(), comp->ifFalse());
}

void
CodeGeneratorARM64::visitCompareFAndBranch(LCompareFAndBranch* comp)
{
    const FloatRegister left = ToFloatRegister(comp->left());
    const FloatRegister right = ToFloatRegister(comp->right());
    Assembler::DoubleCondition doubleCond =
            JSOpToDoubleCondition(comp->cmpMir()->jsop());
    Assembler::Condition cond =
            Assembler::ConditionFromDoubleCondition(doubleCond);

    masm.compareFloat(doubleCond, left, right);
    emitBranch(cond, comp->ifTrue(), comp->ifFalse());
}

void
CodeGeneratorARM64::visitCompareB(LCompareB* lir)
{
    MCompare* mir = lir->mir();
    const ValueOperand lhs = ToValue(lir, LCompareB::Lhs);
    const LAllocation* rhs = lir->rhs();
    const Register output = ToRegister(lir->output());
    const Assembler::Condition cond =
            JSOpToCondition(mir->compareType(), mir->jsop());

    vixl::UseScratchRegisterScope temps(&masm.asVIXL());
    const Register scratch = temps.AcquireX().asUnsized();

    MOZ_ASSERT(mir->jsop() == JSOP_STRICTEQ || mir->jsop() == JSOP_STRICTNE);

    // Load boxed boolean into scratch.
    if (rhs->isConstant()) {
        masm.moveValue(rhs->toConstant()->toJSValue(), ValueOperand(scratch));
    } else {
        masm.boxValue(JSVAL_TYPE_BOOLEAN, ToRegister(rhs), scratch);
    }

    // Compare the entire Value.
    masm.cmpPtrSet(cond, lhs.valueReg(), scratch, output);
}

void
CodeGeneratorARM64::visitCompareBAndBranch(LCompareBAndBranch* lir)
{
    MCompare* mir = lir->cmpMir();
    const ValueOperand lhs = ToValue(lir, LCompareBAndBranch::Lhs);
    const LAllocation* rhs = lir->rhs();
    const Assembler::Condition cond =
            JSOpToCondition(mir->compareType(), mir->jsop());

    vixl::UseScratchRegisterScope temps(&masm.asVIXL());
    const Register scratch = temps.AcquireX().asUnsized();

    MOZ_ASSERT(mir->jsop() == JSOP_STRICTEQ || mir->jsop() == JSOP_STRICTNE);

    // Load boxed boolean into scratch.
    if (rhs->isConstant()) {
        masm.moveValue(rhs->toConstant()->toJSValue(), ValueOperand(scratch));
    } else {
        masm.boxValue(JSVAL_TYPE_BOOLEAN, ToRegister(rhs), scratch);
    }

    // Compare the entire Value.
    masm.cmpPtr(lhs.valueReg(), scratch);
    emitBranch(cond, lir->ifTrue(), lir->ifFalse());
}

void
CodeGeneratorARM64::visitCompareBitwise(LCompareBitwise* lir)
{
    MCompare* mir = lir->mir();
    Assembler::Condition cond = JSOpToCondition(mir->compareType(), mir->jsop());
    const ValueOperand lhs = ToValue(lir, LCompareBitwise::LhsInput);
    const ValueOperand rhs = ToValue(lir, LCompareBitwise::RhsInput);
    const Register output = ToRegister(lir->output());

    MOZ_ASSERT(IsEqualityOp(mir->jsop()));

    masm.cmpPtrSet(cond, lhs.valueReg(), rhs.valueReg(), output);
}

void
CodeGeneratorARM64::visitCompareBitwiseAndBranch(LCompareBitwiseAndBranch* lir)
{
    MCompare* mir = lir->cmpMir();
    Assembler::Condition cond = JSOpToCondition(mir->compareType(), mir->jsop());
    const ValueOperand lhs = ToValue(lir, LCompareBitwiseAndBranch::LhsInput);
    const ValueOperand rhs = ToValue(lir, LCompareBitwiseAndBranch::RhsInput);

    MOZ_ASSERT(mir->jsop() == JSOP_EQ || mir->jsop() == JSOP_STRICTEQ ||
                          mir->jsop() == JSOP_NE || mir->jsop() == JSOP_STRICTNE);

    masm.cmpPtr(lhs.valueReg(), rhs.valueReg());
    emitBranch(cond, lir->ifTrue(), lir->ifFalse());
}

void
CodeGeneratorARM64::visitBitAndAndBranch(LBitAndAndBranch* baab)
{
    if (baab->right()->isConstant()) {
        masm.Tst(toWRegister(baab->left()), Operand(ToInt32(baab->right())));
    } else {
        masm.Tst(toWRegister(baab->left()), toWRegister(baab->right()));
    }
    emitBranch(Assembler::NonZero, baab->ifTrue(), baab->ifFalse());
}

void
CodeGeneratorARM64::visitWasmUint32ToDouble(LWasmUint32ToDouble* lir)
{
    masm.convertUInt32ToDouble(ToRegister(lir->input()),
                                                          ToFloatRegister(lir->output()));
}

void
CodeGeneratorARM64::visitWasmUint32ToFloat32(LWasmUint32ToFloat32* lir)
{
    masm.convertUInt32ToFloat32(ToRegister(lir->input()),
                                                            ToFloatRegister(lir->output()));
}

void
CodeGeneratorARM64::visitNotI(LNotI* ins)
{
    ARMRegister input = toWRegister(ins->input());
    ARMRegister output = toWRegister(ins->output());

    masm.Cmp(input, ZeroRegister32);
    masm.Cset(output, Assembler::Zero);
}

//        NZCV
// NAN -> 0011
// ==  -> 0110
// <   -> 1000
// >   -> 0010
void
CodeGeneratorARM64::visitNotD(LNotD* ins)
{
    ARMFPRegister input(ToFloatRegister(ins->input()), 64);
    ARMRegister output = toWRegister(ins->output());

    // Set output to 1 if input compares equal to 0.0, else 0.
    masm.Fcmp(input, 0.0);
    masm.Cset(output, Assembler::Equal);

    // Comparison with NaN sets V in the NZCV register.
    // If the input was NaN, output must now be zero, so it can be incremented.
    // The instruction is read: "output = if NoOverflow then output else 0+1".
    masm.csinc(output, output, ZeroRegister32, Assembler::NoOverflow);
}

void
CodeGeneratorARM64::visitNotF(LNotF* ins)
{
    ARMFPRegister input(ToFloatRegister(ins->input()), 32);
    ARMRegister output = toWRegister(ins->output());

    // Set output to 1 input compares equal to 0.0, else 0.
    masm.Fcmp(input, 0.0);
    masm.Cset(output, Assembler::Equal);

    // Comparison with NaN sets V in the NZCV register.
    // If the input was NaN, output must now be zero, so it can be incremented.
    // The instruction is read: "output = if NoOverflow then output else 0+1".
    masm.csinc(output, output, ZeroRegister32, Assembler::NoOverflow);
}

void
CodeGeneratorARM64::visitGuardShape(LGuardShape* guard)
{
    Register obj = ToRegister(guard->input());
    Register temp = ToRegister(guard->tempInt());
    masm.loadPtr(Address(obj, ShapedObject::offsetOfShape()), temp);
    Assembler::Condition cond = Assembler::NotEqual;
    bailoutCmpPtr(cond, temp, ImmGCPtr(guard->mir()->shape()), guard->snapshot());
}

void
CodeGeneratorARM64::visitGuardObjectGroup(LGuardObjectGroup* guard)
{
    Register obj = ToRegister(guard->input());
    Register temp = ToRegister(guard->tempInt());
    masm.loadPtr(Address(obj, JSObject::offsetOfGroup()), temp);
    Assembler::Condition cond = guard->mir()->bailOnEquality() ? Assembler::Equal : Assembler::NotEqual;
    bailoutCmpPtr(cond, temp, ImmGCPtr(guard->mir()->group()), guard->snapshot());
}

void
CodeGeneratorARM64::visitGuardClass(LGuardClass* guard)
{
    Register obj = ToRegister(guard->input());
    Register temp = ToRegister(guard->tempInt());
    masm.loadObjClass(obj, temp);
    bailoutCmpPtr(Assembler::NotEqual, temp, ImmPtr(guard->mir()->getClass()), guard->snapshot());
}

void
CodeGeneratorARM64::generateInvalidateEpilogue()
{
    // Ensure that there is enough space in the buffer for the OsiPoint
    // patching to occur. Otherwise, we could overwrite the invalidation
    // epilogue.
    for (size_t i = 0; i < sizeof(void*); i += Assembler::NopSize())
        masm.nop();

    masm.bind(&invalidate_);

    // Push the return address of the point that we bailed out at to the stack
    masm.push(lr);

    // Push the Ion script onto the stack (when we determine what that
    // pointer is).
    invalidateEpilogueData_ = masm.pushWithPatch(ImmWord(uintptr_t(-1)));
    JitCode* thunk = gen->jitRuntime()->getInvalidationThunk();

    masm.branch(thunk);

    // We should never reach this point in JIT code -- the invalidation thunk
    // should pop the invalidated JS frame and return directly to its caller.
    masm.assumeUnreachable("Should have returned directly to its caller instead of here.");
}

template <class U>
Register
getBase(U* mir)
{
    switch (mir->base()) {
      case U::Heap: return HeapReg;
      case U::Global: return GlobalReg;
    }
    return InvalidReg;
}

void
CodeGeneratorARM64::visitLoadTypedArrayElementStatic(LLoadTypedArrayElementStatic* ins)
{
    MOZ_CRASH("CodeGeneratorARM64::visitLoadTypedArrayElementStatic");
}

void
CodeGeneratorARM64::visitStoreTypedArrayElementStatic(LStoreTypedArrayElementStatic* ins)
{
    MOZ_CRASH("CodeGeneratorARM64::visitStoreTypedArrayElementStatic");
}

void
CodeGeneratorARM64::visitWasmCall(LWasmCall* ins)
{
    MOZ_CRASH("vistWasmCall");
}

void
CodeGeneratorARM64::visitWasmCallI64(LWasmCallI64* ins)
{
    MOZ_CRASH("vistWasmCallI64");
}

void
CodeGeneratorARM64::visitAsmJSLoadHeap(LAsmJSLoadHeap* ins)
{
    MOZ_CRASH("visitAsmJSLoadHeap");
}

void
CodeGeneratorARM64::visitAsmJSStoreHeap(LAsmJSStoreHeap* ins)
{
    MOZ_CRASH("visitAsmJSStoreHeap");
}

void
CodeGeneratorARM64::visitAsmJSCompareExchangeHeap(LAsmJSCompareExchangeHeap* ins)
{
    MOZ_CRASH("visitAsmJSCompareExchangeHeap");
}

void
CodeGeneratorARM64::visitAsmJSAtomicBinopHeap(LAsmJSAtomicBinopHeap* ins)
{
    MOZ_CRASH("visitAsmJSAtomicBinopHeap");
}

void
CodeGeneratorARM64::visitWasmStackArg(LWasmStackArg* ins)
{
    MOZ_CRASH("visitWasmStackArg");
}

void
CodeGeneratorARM64::visitUDiv(LUDiv* ins)
{
    MDiv* mir = ins->mir();
    const ARMRegister lhs = toWRegister(ins->lhs());
    const ARMRegister rhs = toWRegister(ins->rhs());
    const ARMRegister output = toWRegister(ins->output());
    if (mir->canBeDivideByZero() && !mir->isTruncated()) {
        masm.Cmp(rhs, 0);
        bailoutIf(Assembler::Equal, ins->snapshot());
    }

    // UDIV yields zero for a zero divisor.
    masm.Udiv(output, lhs, rhs);
    if (!mir->canTruncateRemainder()) {
        const ARMRegister remainder = toWRegister(ins->scratch());
        masm.Msub(remainder, output, rhs, lhs);
        masm.Cmp(remainder, 0);
        bailoutIf(Assembler::NotEqual, ins->snapshot());
    }
    if (!mir->isTruncated()) {
        masm.Cmp(output, 0);
        bailoutIf(Assembler::Signed, ins->snapshot());
    }
}

void
CodeGeneratorARM64::visitUMod(LUMod* ins)
{
    MMod* mir = ins->mir();
    const ARMRegister lhs = toWRegister(ins->lhs());
    const ARMRegister rhs = toWRegister(ins->rhs());
    const ARMRegister output = toWRegister(ins->output());
    const ARMRegister quotient = toWRegister(ins->scratch());
    Label done;

    if (mir->canBeDivideByZero()) {
        if (mir->isTruncated()) {
            Label nonZero;
            masm.Cbnz(rhs, &nonZero);
            masm.Mov(output, wzr);
            masm.jump(&done);
            masm.bind(&nonZero);
        } else {
            masm.Cmp(rhs, 0);
            bailoutIf(Assembler::Equal, ins->snapshot());
        }
    }

    masm.Udiv(quotient, lhs, rhs);
    masm.Msub(output, quotient, rhs, lhs);
    if (!mir->isTruncated()) {
        masm.Cmp(output, 0);
        bailoutIf(Assembler::Signed, ins->snapshot());
    }
    masm.bind(&done);
}

void
CodeGeneratorARM64::visitEffectiveAddress(LEffectiveAddress* ins)
{
    const MEffectiveAddress* mir = ins->mir();
    const ARMRegister base = toWRegister(ins->base());
    const ARMRegister index = toWRegister(ins->index());
    const ARMRegister output = toWRegister(ins->output());

    masm.Add(output, base, Operand(index, vixl::LSL, mir->scale()));
    masm.Add(output, output, Operand(mir->displacement()));
}

void
CodeGeneratorARM64::visitWasmLoadGlobalVar(LWasmLoadGlobalVar* ins)
{
    MOZ_CRASH("visitWasmLoadGlobalVar");
}

void
CodeGeneratorARM64::visitWasmStoreGlobalVar(LWasmStoreGlobalVar* ins)
{
    MOZ_CRASH("visitWasmStoreGlobalVar");
}

void
CodeGeneratorARM64::visitNegI(LNegI* ins)
{
    const ARMRegister input = toWRegister(ins->input());
    const ARMRegister output = toWRegister(ins->output());
    masm.Neg(output, input);
}

void
CodeGeneratorARM64::visitNegD(LNegD* ins)
{
    const ARMFPRegister input(ToFloatRegister(ins->input()), 64);
    const ARMFPRegister output(ToFloatRegister(ins->output()), 64);
    masm.Fneg(output, input);
}

void
CodeGeneratorARM64::visitNegF(LNegF* ins)
{
    const ARMFPRegister input(ToFloatRegister(ins->input()), 32);
    const ARMFPRegister output(ToFloatRegister(ins->output()), 32);
    masm.Fneg(output, input);
}

void
CodeGeneratorARM64::setReturnDoubleRegs(LiveRegisterSet* regs)
{
    MOZ_ASSERT(ReturnFloat32Reg.code_ == FloatRegisters::s0);
    MOZ_ASSERT(ReturnDoubleReg.code_ == FloatRegisters::d0);
    regs->add(ReturnFloat32Reg);
    regs->add(ReturnDoubleReg);
}

void
CodeGeneratorARM64::visitCompareExchangeTypedArrayElement(LCompareExchangeTypedArrayElement* lir)
{
    Register elements = ToRegister(lir->elements());
    AnyRegister output = ToAnyRegister(lir->output());
    Register temp = lir->temp()->isBogusTemp() ? InvalidReg : ToRegister(lir->temp());

    Register oldval = ToRegister(lir->oldval());
    Register newval = ToRegister(lir->newval());

    Scalar::Type arrayType = lir->mir()->arrayType();
    int width = Scalar::byteSize(arrayType);

    if (lir->index()->isConstant()) {
        Address dest(elements, ToInt32(lir->index()) * width);
        masm.compareExchangeToTypedIntArray(arrayType, dest, oldval, newval, temp, output);
    } else {
        BaseIndex dest(elements, ToRegister(lir->index()), ScaleFromElemWidth(width));
        masm.compareExchangeToTypedIntArray(arrayType, dest, oldval, newval, temp, output);
    }
}

void
CodeGeneratorARM64::visitAtomicExchangeTypedArrayElement(LAtomicExchangeTypedArrayElement* lir)
{
    Register elements = ToRegister(lir->elements());
    AnyRegister output = ToAnyRegister(lir->output());
    Register temp = lir->temp()->isBogusTemp() ? InvalidReg : ToRegister(lir->temp());

    Register value = ToRegister(lir->value());

    Scalar::Type arrayType = lir->mir()->arrayType();
    int width = Scalar::byteSize(arrayType);

    if (lir->index()->isConstant()) {
        Address dest(elements, ToInt32(lir->index()) * width);
        masm.atomicExchangeToTypedIntArray(arrayType, dest, value, temp, output);
    } else {
        BaseIndex dest(elements, ToRegister(lir->index()), ScaleFromElemWidth(width));
        masm.atomicExchangeToTypedIntArray(arrayType, dest, value, temp, output);
    }
}



void
CodeGeneratorARM64::visitAtomicTypedArrayElementBinop(LAtomicTypedArrayElementBinop* lir)
{
    Register elements = ToRegister(lir->elements());
    Register value = ToRegister(lir->value());
    Register temp = ToRegister(lir->temp1());
    Register outTemp = lir->temp2()->isBogusTemp() ? InvalidReg : ToRegister(lir->temp2());
    AnyRegister output = ToAnyRegister(lir->output());
    Scalar::Type type = lir->mir()->arrayType();
    AtomicOp op = lir->mir()->operation();
    int32_t width = Scalar::byteSize(type);

    if (lir->index()->isConstant()) {
        Address address(elements, ToInt32(lir->index()) * width);
        masm.atomicFetchOpToTypedIntArray(type, op, value, address, temp, outTemp, output);
    } else {
        BaseIndex address(elements, ToRegister(lir->index()), ScaleFromElemWidth(width));
        masm.atomicFetchOpToTypedIntArray(type, op, value, address, temp, outTemp, output);
    }
}
