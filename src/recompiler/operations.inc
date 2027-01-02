// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Part of compiler.cpp: what each operation of Dynarmic's reader becomes.

#define CASE2(name) case Opcode::name##32: case Opcode::name##64
#define CASE3(name) case Opcode::name##8: case Opcode::name##16: case Opcode::name##32
#define CASE4(name) CASE3(name): case Opcode::name##64

/// The size in an operation's name
unsigned SizeOf(Opcode op) {
    const std::string_view name = IR::GetNameOf(op);
    for (const auto& [end, size] : {std::pair{"128", 128u}, {"16", 16u}, {"32", 32u}, {"64", 64u}, {"8", 8u}}) {
        if (name.ends_with(end)) {
            return size;
        }
    }
    return 0;
}

Value* Lifter::LiftOperation(const IR::Inst& inst) {
    const Opcode op = inst.GetOpcode();
    const unsigned size = SizeOf(op);
    using Rmw = llvm::AtomicRMWInst;
    using Ins = llvm::Instruction;
    const auto reg = [&] { return static_cast<u32>(inst.GetArg(0).GetA64RegRef()); };
    const auto vec = [&] { return SlotQ + static_cast<u32>(inst.GetArg(0).GetA64VecRef()); };
    switch (op) {
    case Opcode::Void:
    case Opcode::PushRSB:
        return nullptr;
    case Opcode::Identity:
        return Arg(inst, 0);

    case Opcode::A64GetW:
        return b.CreateTrunc(X(reg()), i32);
    case Opcode::A64GetX:
        return X(reg());
    case Opcode::A64GetSP:
        return Get(31);
    case Opcode::A64SetW:
        SetX(reg(), b.CreateZExt(Arg(inst, 1), i64));
        return nullptr;
    case Opcode::A64SetX:
        SetX(reg(), Arg(inst, 1));
        return nullptr;
    case Opcode::A64SetSP:
        Set(31, Arg(inst, 0));
        return nullptr;
    case Opcode::A64GetS:
        return Quad(b.CreateInsertElement(llvm::Constant::getNullValue(IntVector(32)),
                                          b.CreateExtractElement(b.CreateBitCast(Get(vec()), IntVector(32)), u64{0}),
                                          u64{0}));
    case Opcode::A64GetD:
        return ZeroUpper(Get(vec()));
    case Opcode::A64GetQ:
        return Get(vec());
    case Opcode::A64SetS:
        Set(vec(), Quad(b.CreateInsertElement(llvm::Constant::getNullValue(IntVector(32)),
                                              b.CreateExtractElement(Lanes(inst, 1, 32), u64{0}), u64{0})));
        return nullptr;
    case Opcode::A64SetD:
        Set(vec(), ZeroUpper(Arg(inst, 1)));
        return nullptr;
    case Opcode::A64SetQ:
        Set(vec(), Arg(inst, 1));
        return nullptr;
    case Opcode::A64GetCFlag:
        return Test(Cond::CS);
    case Opcode::A64SetNZCV: {
        flags = FlagsOf(*inst.GetArg(0).GetInstRecursive());
        for (int i = 0; i < 4; ++i) {
            Set(SlotFlags + i, b.CreateZExt(Part(*flags, i), i8));
        }
        return nullptr;
    }
    case Opcode::GetNZCVFromOp:
    case Opcode::GetNZFromOp:
    case Opcode::NZCVFromPackedFlags:
    case Opcode::ConditionalSelectNZCV:
    CASE2(FPCompare):
        return nullptr; // FlagsOf reads them where they are used
    case Opcode::A64GetCTR:
        return b.getInt32(0x8444c004);
    case Opcode::A64GetDCZID:
        return b.getInt32(4);
    case Opcode::A64DataCacheOperationRaised: { // The caches stay coherent by themselves: only zeroing does something
        if (static_cast<A64::DataCacheOperation>(Number(inst, 1)) == A64::DataCacheOperation::ZeroByVA) {
            auto* line = b.CreateGEP(i8, memory, b.CreateAnd(Arg(inst, 2), ~u64{63}));
            auto* zeros = llvm::Constant::getNullValue(llvm::FixedVectorType::get(i64, 8));
            b.CreateAlignedStore(zeros, line, llvm::Align{1})->setMetadata(llvm::LLVMContext::MD_tbaa, guest_tag);
        }
        return nullptr;
    }
    case Opcode::GetCarryFromOp:
        if (inst.HasUses()) {
            missing = true;
        }
        return nullptr;
    case Opcode::A64GetNZCVRaw: {
        Value* all = b.getInt32(0);
        for (int i = 0; i < 4; ++i) {
            all = b.CreateOr(all, b.CreateShl(b.CreateZExt(Get(SlotFlags + i), i32), 31 - i));
        }
        return all;
    }
    case Opcode::A64SetNZCVRaw: {
        flags.reset();
        auto* all = Arg(inst, 0);
        for (int i = 0; i < 4; ++i) {
            Set(SlotFlags + i, b.CreateTrunc(b.CreateAnd(b.CreateLShr(all, 31 - i), 1), i8));
        }
        return nullptr;
    }
    case Opcode::A64GetTPIDR:
        return Load(i64, offsetof(GuestState, tpidr));
    case Opcode::A64GetTPIDRRO:
        return Load(i64, offsetof(GuestState, tpidrro));
    case Opcode::A64SetTPIDR:
        Store(Arg(inst, 0), offsetof(GuestState, tpidr));
        return nullptr;
    case Opcode::A64DataMemoryBarrier:
    case Opcode::A64DataSynchronizationBarrier:
        b.CreateFence(llvm::AtomicOrdering::SequentiallyConsistent);
        return nullptr;
    case Opcode::A64ClearExclusive:
        Store(b.getInt64(~u64{0}), offsetof(GuestState, exclusive_address));
        return nullptr;

    case Opcode::A64ReadMemory128:
        return ReadMemory(inst, quad);
    CASE4(A64ReadMemory):
        return ReadMemory(inst, IntType(size));
    CASE4(A64WriteMemory):
    case Opcode::A64WriteMemory128:
        WriteMemory(inst);
        return nullptr;
    CASE4(A64ExclusiveReadMemory):
    case Opcode::A64ExclusiveReadMemory128:
        return ReadExclusive(inst, size);
    CASE4(A64ExclusiveWriteMemory):
    case Opcode::A64ExclusiveWriteMemory128:
        return WriteExclusive(inst, size);
    CASE4(A64AtomicAdd):
        return Atomic(inst, Rmw::Add, size);
    CASE4(A64AtomicSwap):
        return Atomic(inst, Rmw::Xchg, size);
    CASE4(A64AtomicCas):
        return CompareAndSwap(inst, size);

    case Opcode::Pack2x32To1x64:
        return b.CreateOr(b.CreateZExt(Arg(inst, 0), i64), b.CreateShl(b.CreateZExt(Arg(inst, 1), i64), 32));
    case Opcode::Pack2x64To1x128:
        return b.CreateInsertElement(b.CreateInsertElement(llvm::Constant::getNullValue(quad), Arg(inst, 0), u64{0}),
                                     Arg(inst, 1), u64{1});
    case Opcode::ZeroExtendLongToQuad:
        return b.CreateInsertElement(llvm::Constant::getNullValue(quad), Arg(inst, 0), u64{0});
    case Opcode::LeastSignificantWord:
        return b.CreateTrunc(Arg(inst, 0), i32);
    case Opcode::LeastSignificantHalf:
        return b.CreateTrunc(Arg(inst, 0), IntType(16));
    case Opcode::LeastSignificantByte:
        return b.CreateTrunc(Arg(inst, 0), i8);
    case Opcode::MostSignificantWord:
        return b.CreateTrunc(b.CreateLShr(Arg(inst, 0), 32), i32);
    case Opcode::MostSignificantBit:
        return Negative(Arg(inst, 0));
    CASE2(IsZero):
        return IsZero(Arg(inst, 0));
    case Opcode::TestBit:
        return b.CreateTrunc(b.CreateLShr(Arg(inst, 0), b.CreateZExt(Arg(inst, 1), i64)), i1);
    CASE2(ConditionalSelect):
        return b.CreateSelect(Test(inst.GetArg(0).GetCond()), Arg(inst, 1), Arg(inst, 2));
    CASE2(LogicalShiftLeft):
        return Shift(inst, Ins::Shl, false);
    CASE2(LogicalShiftRight):
        return Shift(inst, Ins::LShr, false);
    CASE2(ArithmeticShiftRight):
        return Shift(inst, Ins::AShr, false);
    CASE2(LogicalShiftLeftMasked):
        return Shift(inst, Ins::Shl, true);
    CASE2(LogicalShiftRightMasked):
        return Shift(inst, Ins::LShr, true);
    CASE2(ArithmeticShiftRightMasked):
        return Shift(inst, Ins::AShr, true);
    CASE2(BitRotateRight):
    CASE2(RotateRightMasked):
        return Rotate(inst);
    CASE2(Add):
        return b.CreateAdd(b.CreateAdd(Arg(inst, 0), Arg(inst, 1)), b.CreateZExt(Arg(inst, 2), IntType(size)));
    CASE2(Sub): // a + ~b + carry
        return b.CreateSub(b.CreateSub(Arg(inst, 0), Arg(inst, 1)),
                           b.CreateZExt(b.CreateNot(Arg(inst, 2)), IntType(size)));
    CASE2(Mul):
        return b.CreateMul(Arg(inst, 0), Arg(inst, 1));
    case Opcode::SignedMultiplyHigh64:
    case Opcode::UnsignedMultiplyHigh64: {
        const bool is_signed = op == Opcode::SignedMultiplyHigh64;
        auto* product = b.CreateMul(Extend(Arg(inst, 0), 128, is_signed), Extend(Arg(inst, 1), 128, is_signed));
        return b.CreateTrunc(b.CreateLShr(product, 64), i64);
    }
    CASE2(UnsignedDiv):
    CASE2(SignedDiv): { // Nothing traps: x / 0 is 0, and the lowest number / -1 is itself
        const bool is_signed = op == Opcode::SignedDiv32 || op == Opcode::SignedDiv64;
        auto* l = Arg(inst, 0);
        auto* r = Arg(inst, 1);
        auto* one = llvm::ConstantInt::get(r->getType(), 1);
        auto* none = IsZero(r);
        auto* special = none;
        if (is_signed) {
            auto* minus = b.CreateICmpEQ(r, llvm::Constant::getAllOnesValue(r->getType()));
            auto* quotient = b.CreateSDiv(l, b.CreateSelect(b.CreateOr(special, minus), one, r));
            return b.CreateSelect(none, Zero(l), b.CreateSelect(minus, b.CreateNeg(l), quotient));
        }
        return b.CreateSelect(none, Zero(l), b.CreateUDiv(l, b.CreateSelect(none, one, r)));
    }
    CASE2(And):
    case Opcode::VectorAnd:
        return b.CreateAnd(Arg(inst, 0), Arg(inst, 1));
    CASE2(AndNot):
    case Opcode::VectorAndNot:
        return b.CreateAnd(Arg(inst, 0), b.CreateNot(Arg(inst, 1)));
    CASE2(Eor):
    case Opcode::VectorEor:
        return b.CreateXor(Arg(inst, 0), Arg(inst, 1));
    CASE2(Or):
    case Opcode::VectorOr:
        return b.CreateOr(Arg(inst, 0), Arg(inst, 1));
    CASE2(Not):
    case Opcode::VectorNot:
        return b.CreateNot(Arg(inst, 0));
    case Opcode::SignExtendByteToWord:
    case Opcode::SignExtendHalfToWord:
        return b.CreateSExt(Arg(inst, 0), i32);
    case Opcode::SignExtendByteToLong:
    case Opcode::SignExtendHalfToLong:
    case Opcode::SignExtendWordToLong:
        return b.CreateSExt(Arg(inst, 0), i64);
    case Opcode::ZeroExtendByteToWord:
    case Opcode::ZeroExtendHalfToWord:
        return b.CreateZExt(Arg(inst, 0), i32);
    case Opcode::ZeroExtendByteToLong:
    case Opcode::ZeroExtendHalfToLong:
    case Opcode::ZeroExtendWordToLong:
        return b.CreateZExt(Arg(inst, 0), i64);
    case Opcode::ByteReverseWord:
    case Opcode::ByteReverseHalf:
    case Opcode::ByteReverseDual:
        return b.CreateUnaryIntrinsic(In::bswap, Arg(inst, 0));
    CASE2(CountLeadingZeros):
        return b.CreateBinaryIntrinsic(In::ctlz, Arg(inst, 0), b.getFalse());
    CASE2(ExtractRegister): {
        auto* low = Arg(inst, 0);
        return b.CreateIntrinsic(In::fshr, {low->getType()},
                                 {Arg(inst, 1), low, b.CreateZExt(Arg(inst, 2), low->getType())});
    }
    CASE2(ReplicateBit): {
        auto* value = Arg(inst, 0);
        return b.CreateAShr(b.CreateShl(value, size - 1 - Number(inst, 1)), size - 1);
    }
    CASE2(MaxSigned):
        return b.CreateBinaryIntrinsic(In::smax, Arg(inst, 0), Arg(inst, 1));
    CASE2(MaxUnsigned):
        return b.CreateBinaryIntrinsic(In::umax, Arg(inst, 0), Arg(inst, 1));
    CASE2(MinSigned):
        return b.CreateBinaryIntrinsic(In::smin, Arg(inst, 0), Arg(inst, 1));
    CASE2(MinUnsigned):
        return b.CreateBinaryIntrinsic(In::umin, Arg(inst, 0), Arg(inst, 1));
    default:
        return IR::GetNameOf(op).starts_with("FP") ? LiftFloat(inst) : LiftVector(inst);
    }
}

Value* Lifter::LiftVector(const IR::Inst& inst) {
    const Opcode op = inst.GetOpcode();
    const unsigned size = SizeOf(op);
    using Ins = llvm::Instruction;
    const auto two = [&](ID id) {
        return Quad(b.CreateBinaryIntrinsic(id, Lanes(inst, 0, size), Lanes(inst, 1, size)));
    };
    const auto compare = [&](Pred predicate) {
        auto* l = Lanes(inst, 0, size);
        return Quad(b.CreateSExt(b.CreateICmp(predicate, l, Lanes(inst, 1, size)), l->getType()));
    };
    const auto halves = [&](bool is_signed) { // The low halves, each lane twice as wide
        return std::pair{Extend(LowHalf(Lanes(inst, 0, size)), size * 2, is_signed),
                         Extend(LowHalf(Lanes(inst, 1, size)), size * 2, is_signed)};
    };
    const auto pick = [&](auto&& from) {
        return Quad(Pick(Lanes(inst, 0, size), Lanes(inst, 1, size), 128 / size, from));
    };
    const auto reverse = [&](unsigned group) {
        auto* value = Lanes(inst, 0, size);
        return Quad(Pick(value, value, 128 / size, [&](unsigned i) { return i ^ (group / size - 1); }));
    };
    const unsigned count = size == 0 ? 0 : 128 / size;
    const auto pairs = [&](ID id) {
        auto* l = Lanes(inst, 0, size);
        auto* r = Lanes(inst, 1, size);
        return Quad(b.CreateBinaryIntrinsic(id, Pick(l, r, count, [](unsigned i) { return i * 2; }),
                                            Pick(l, r, count, [](unsigned i) { return i * 2 + 1; })));
    };
    const auto low_pairs = [&](ID id) {
        auto* both = b.CreateBitCast(Pick(Arg(inst, 0), Arg(inst, 1), 2, [](unsigned i) { return i * 2; }),
                                     IntVector(size));
        return WithZeroHalf(b.CreateBinaryIntrinsic(
            id, Pick(both, both, count / 2, [](unsigned i) { return i * 2; }),
            Pick(both, both, count / 2, [](unsigned i) { return i * 2 + 1; })));
    };
    switch (op) {
    case Opcode::ZeroVector:
        return llvm::Constant::getNullValue(quad);
    case Opcode::VectorZeroUpper:
        return ZeroUpper(Arg(inst, 0));
    CASE4(VectorGetElement):
        return b.CreateExtractElement(Lanes(inst, 0, size), Number(inst, 1));
    CASE4(VectorSetElement):
        return Quad(b.CreateInsertElement(Lanes(inst, 0, size), Arg(inst, 2), Number(inst, 1)));
    CASE4(VectorAdd):
        return Quad(b.CreateAdd(Lanes(inst, 0, size), Lanes(inst, 1, size)));
    CASE4(VectorSub):
        return Quad(b.CreateSub(Lanes(inst, 0, size), Lanes(inst, 1, size)));
    CASE4(VectorMultiply):
        return Quad(b.CreateMul(Lanes(inst, 0, size), Lanes(inst, 1, size)));
    CASE4(VectorAbs):
        return Quad(b.CreateBinaryIntrinsic(In::abs, Lanes(inst, 0, size), b.getFalse()));
    CASE4(VectorMaxS):
        return two(In::smax);
    CASE4(VectorMaxU):
        return two(In::umax);
    CASE4(VectorMinS):
        return two(In::smin);
    CASE4(VectorMinU):
        return two(In::umin);
    CASE4(VectorSignedSaturatedAdd):
        return two(In::sadd_sat);
    CASE4(VectorSignedSaturatedSub):
        return two(In::ssub_sat);
    CASE4(VectorUnsignedSaturatedAdd):
        return two(In::uadd_sat);
    CASE4(VectorUnsignedSaturatedSub):
        return two(In::usub_sat);
    CASE4(VectorEqual):
        return compare(Pred::ICMP_EQ);
    CASE4(VectorGreaterS):
        return compare(Pred::ICMP_SGT);
    CASE4(VectorLogicalShiftLeft):
        return VectorShift(inst, size, Ins::Shl);
    CASE4(VectorLogicalShiftRight):
        return VectorShift(inst, size, Ins::LShr);
    CASE4(VectorArithmeticShiftRight):
        return VectorShift(inst, size, Ins::AShr);
    CASE4(VectorLogicalVShift):
        return VectorVariableShift(inst, size, false);
    CASE4(VectorArithmeticVShift):
        return VectorVariableShift(inst, size, true);
    CASE4(VectorBroadcast):
        return Quad(b.CreateVectorSplat(count, Arg(inst, 0)));
    CASE3(VectorBroadcastLower):
        return ZeroUpper(b.CreateVectorSplat(count, Arg(inst, 0)));
    CASE4(VectorBroadcastElement):
    CASE3(VectorBroadcastElementLower): {
        auto* value = Lanes(inst, 0, size);
        auto* all = Quad(Pick(value, value, count, [&](unsigned) { return Number(inst, 1); }));
        return IR::GetNameOf(op).starts_with("VectorBroadcastElementLower") ? ZeroUpper(all) : all;
    }
    CASE4(VectorInterleaveLower):
        return pick([&](unsigned i) { return i / 2 + (i % 2) * count; });
    CASE4(VectorInterleaveUpper):
        return pick([&](unsigned i) { return count / 2 + i / 2 + (i % 2) * count; });
    CASE4(VectorDeinterleaveEven):
        return pick([&](unsigned i) { return i * 2; });
    CASE4(VectorDeinterleaveOdd):
        return pick([&](unsigned i) { return i * 2 + 1; });
    CASE3(VectorDeinterleaveEvenLower):
    CASE3(VectorDeinterleaveOddLower): {
        const bool odd = op == Opcode::VectorDeinterleaveOddLower8 || op == Opcode::VectorDeinterleaveOddLower16 ||
                         op == Opcode::VectorDeinterleaveOddLower32;
        return ZeroUpper(pick([&](unsigned i) {
            const unsigned lane = i % (count / 2);
            return (lane * 2 + odd) % (count / 2) + (lane >= count / 4 ? count : 0);
        }));
    }
    CASE4(VectorTranspose): {
        const unsigned part = inst.GetArg(2).GetU1();
        return pick([&](unsigned i) { return (i & ~1u) + part + (i & 1) * count; });
    }
    case Opcode::VectorExtract:
    case Opcode::VectorExtractLower: {
        const u64 position = Number(inst, 2) / 8;
        auto* l = Lanes(inst, 0, 8);
        auto* r = Lanes(inst, 1, 8);
        if (op == Opcode::VectorExtract) {
            return Quad(Pick(l, r, 16, [&](unsigned i) { return i + position; }));
        }
        return ZeroUpper(Pick(l, r, 16, [&](unsigned i) {
            const u64 at = (i & 7) + position;
            return at < 8 ? at : at + 8;
        }));
    }
    case Opcode::VectorRotateWholeVectorRight: {
        const u64 position = Number(inst, 1) / 8;
        auto* value = Lanes(inst, 0, 8);
        return Quad(Pick(value, value, 16, [&](unsigned i) { return (i + position) & 15; }));
    }
    case Opcode::VectorNarrow16:
    case Opcode::VectorNarrow32:
    case Opcode::VectorNarrow64:
        return WithZeroHalf(b.CreateTrunc(Lanes(inst, 0, size), IntVector(size / 2, 64)));
    case Opcode::VectorSignedSaturatedNarrowToSigned16:
    case Opcode::VectorSignedSaturatedNarrowToSigned32:
    case Opcode::VectorSignedSaturatedNarrowToSigned64:
    case Opcode::VectorSignedSaturatedNarrowToUnsigned16:
    case Opcode::VectorSignedSaturatedNarrowToUnsigned32:
    case Opcode::VectorSignedSaturatedNarrowToUnsigned64:
    case Opcode::VectorUnsignedSaturatedNarrow16:
    case Opcode::VectorUnsignedSaturatedNarrow32:
    case Opcode::VectorUnsignedSaturatedNarrow64: {
        auto* value = Lanes(inst, 0, size);
        const std::string_view name = IR::GetNameOf(op);
        const unsigned half = size / 2;
        const auto at = [&](const llvm::APInt& number) { return llvm::ConstantInt::get(value->getType(), number); };
        if (name.starts_with("VectorUnsigned")) {
            value = b.CreateBinaryIntrinsic(In::umin, value, at(llvm::APInt::getLowBitsSet(size, half)));
        } else {
            const bool to_signed = name.find("ToSigned") != name.npos;
            auto* low = at(to_signed ? llvm::APInt::getSignedMinValue(half).sext(size) : llvm::APInt::getZero(size));
            auto* high = at(to_signed ? llvm::APInt::getSignedMaxValue(half).sext(size)
                                      : llvm::APInt::getLowBitsSet(size, half));
            value = b.CreateBinaryIntrinsic(In::smin, b.CreateBinaryIntrinsic(In::smax, value, low), high);
        }
        return WithZeroHalf(b.CreateTrunc(value, IntVector(half, 64)));
    }
    CASE3(VectorZeroExtend):
        return Quad(Extend(LowHalf(Lanes(inst, 0, size)), size * 2, false));
    CASE3(VectorSignExtend):
        return Quad(Extend(LowHalf(Lanes(inst, 0, size)), size * 2, true));
    case Opcode::VectorZeroExtend64:
        return ZeroUpper(Arg(inst, 0));
    CASE3(VectorMultiplyUnsignedWiden):
    CASE3(VectorMultiplySignedWiden): {
        const auto [l, r] = halves(IR::GetNameOf(op).find("Signed") != std::string_view::npos);
        return Quad(b.CreateMul(l, r));
    }
    CASE3(VectorHalvingAddS):
    CASE3(VectorHalvingAddU):
    CASE3(VectorRoundingHalvingAddS):
    CASE3(VectorRoundingHalvingAddU): {
        const std::string_view name = IR::GetNameOf(op);
        const bool is_signed = name.find("AddS") != name.npos;
        auto* l = Extend(Lanes(inst, 0, size), size * 2, is_signed);
        auto* sum = b.CreateAdd(l, Extend(Lanes(inst, 1, size), size * 2, is_signed));
        if (name.starts_with("VectorRounding")) {
            sum = b.CreateAdd(sum, llvm::ConstantInt::get(l->getType(), 1));
        }
        return Quad(b.CreateTrunc(b.CreateLShr(sum, 1), IntVector(size)));
    }
    case Opcode::VectorSignedSaturatedDoublingMultiplyHigh16:
    case Opcode::VectorSignedSaturatedDoublingMultiplyHigh32: {
        auto* product = b.CreateMul(Extend(Lanes(inst, 0, size), size * 2, true),
                                    Extend(Lanes(inst, 1, size), size * 2, true));
        auto* high = b.CreateAShr(product, size - 1);
        auto* most = llvm::ConstantInt::get(high->getType(), llvm::APInt::getSignedMaxValue(size).sext(size * 2));
        return Quad(b.CreateTrunc(b.CreateBinaryIntrinsic(In::smin, high, most), IntVector(size)));
    }
    CASE4(VectorPairedAdd): {
        auto* l = Lanes(inst, 0, size);
        auto* r = Lanes(inst, 1, size);
        return Quad(b.CreateAdd(Pick(l, r, count, [](unsigned i) { return i * 2; }),
                                Pick(l, r, count, [](unsigned i) { return i * 2 + 1; })));
    }
    CASE3(VectorPairedAddLower): {
        auto* both = b.CreateBitCast(Pick(Arg(inst, 0), Arg(inst, 1), 2, [](unsigned i) { return i * 2; }),
                                     IntVector(size));
        return WithZeroHalf(b.CreateAdd(Pick(both, both, count / 2, [](unsigned i) { return i * 2; }),
                                        Pick(both, both, count / 2, [](unsigned i) { return i * 2 + 1; })));
    }
    CASE3(VectorPairedMaxS):
        return pairs(In::smax);
    CASE3(VectorPairedMaxU):
        return pairs(In::umax);
    CASE3(VectorPairedMinS):
        return pairs(In::smin);
    CASE3(VectorPairedMinU):
        return pairs(In::umin);
    CASE3(VectorPairedMaxLowerS):
        return low_pairs(In::smax);
    CASE3(VectorPairedMaxLowerU):
        return low_pairs(In::umax);
    CASE3(VectorPairedMinLowerS):
        return low_pairs(In::smin);
    CASE3(VectorPairedMinLowerU):
        return low_pairs(In::umin);
    CASE3(VectorSignedAbsoluteDifference):
    CASE3(VectorUnsignedAbsoluteDifference): {
        const bool is_signed = IR::GetNameOf(op).starts_with("VectorSigned");
        auto* l = Lanes(inst, 0, size);
        auto* r = Lanes(inst, 1, size);
        return Quad(b.CreateSub(b.CreateBinaryIntrinsic(is_signed ? In::smax : In::umax, l, r),
                                b.CreateBinaryIntrinsic(is_signed ? In::smin : In::umin, l, r)));
    }
    CASE4(VectorReduceAdd):
        return Quad(b.CreateInsertElement(llvm::Constant::getNullValue(IntVector(size)),
                                          b.CreateAddReduce(Lanes(inst, 0, size)), u64{0}));
    case Opcode::VectorReverseElementsInHalfGroups8:
        return reverse(16);
    case Opcode::VectorReverseElementsInWordGroups8:
    case Opcode::VectorReverseElementsInWordGroups16:
        return reverse(32);
    CASE3(VectorReverseElementsInLongGroups):
        return reverse(64);
    case Opcode::VectorReverseBits:
        return Quad(b.CreateUnaryIntrinsic(In::bitreverse, Lanes(inst, 0, 8)));
    case Opcode::VectorPopulationCount:
        return Quad(b.CreateUnaryIntrinsic(In::ctpop, Lanes(inst, 0, 8)));
    CASE3(VectorCountLeadingZeros):
        return Quad(b.CreateBinaryIntrinsic(In::ctlz, Lanes(inst, 0, size), b.getFalse()));
    case Opcode::VectorTable:
        return nullptr;
    case Opcode::VectorTableLookup128: {
        const IR::Inst& table = *inst.GetArg(1).GetInstRecursive();
        auto* index = Lanes(inst, 2, 8);
        auto* value = Lanes(inst, 0, 8);
        for (unsigned i = 0; i < 4 && !table.GetArg(i).IsEmpty(); ++i) {
            auto* from = b.CreateSub(index, llvm::ConstantInt::get(index->getType(), i * 16));
            auto* inside = b.CreateICmpULT(from, llvm::ConstantInt::get(index->getType(), 16));
            auto* found = b.CreateIntrinsic(In::x86_ssse3_pshuf_b_128, {}, {Lanes(table, i, 8), from});
            value = b.CreateSelect(inside, found, value);
        }
        return Quad(value);
    }
    default:
        missing = true;
        return nullptr;
    }
}

Value* Lifter::LiftFloat(const IR::Inst& inst) {
    const Opcode op = inst.GetOpcode();
    const unsigned size = SizeOf(op);
    const auto one = [&](ID id) { return Quad(b.CreateUnaryIntrinsic(id, FloatLanes(inst, 0, size))); };
    const auto number = [&](double value) {
        return llvm::ConstantFP::get(FloatVector(size), value);
    };
    switch (op) {
    CASE2(FPAbs):
        return Bits(b.CreateUnaryIntrinsic(In::fabs, Float(inst, 0)));
    CASE2(FPNeg):
        return Bits(b.CreateFNeg(Float(inst, 0)));
    CASE2(FPSqrt):
        return Bits(b.CreateUnaryIntrinsic(In::sqrt, Float(inst, 0)));
    CASE2(FPAdd):
        return Bits(b.CreateFAdd(Float(inst, 0), Float(inst, 1)));
    CASE2(FPSub):
        return Bits(b.CreateFSub(Float(inst, 0), Float(inst, 1)));
    CASE2(FPMul):
        return Bits(b.CreateFMul(Float(inst, 0), Float(inst, 1)));
    CASE2(FPDiv):
        return Bits(b.CreateFDiv(Float(inst, 0), Float(inst, 1)));
    CASE2(FPMax):
        return Bits(Larger(Float(inst, 0), Float(inst, 1), true));
    CASE2(FPMin):
        return Bits(Larger(Float(inst, 0), Float(inst, 1), false));
    CASE2(FPMaxNumeric):
        return Bits(LargerNumber(Float(inst, 0), Float(inst, 1), true));
    CASE2(FPMinNumeric):
        return Bits(LargerNumber(Float(inst, 0), Float(inst, 1), false));
    CASE2(FPMulAdd):
        return Bits(MulAdd(Float(inst, 0), Float(inst, 1), Float(inst, 2)));
    CASE2(FPMulSub):
        return Bits(MulAdd(Float(inst, 0), b.CreateFNeg(Float(inst, 1)), Float(inst, 2)));
    CASE2(FPRecipEstimate): // The console's estimates have 8 bits, and programs refine them: exact is as good
        return Bits(b.CreateFDiv(llvm::ConstantFP::get(Float(inst, 0)->getType(), 1.0), Float(inst, 0)));
    CASE2(FPRSqrtEstimate): {
        auto* root = b.CreateUnaryIntrinsic(In::sqrt, Float(inst, 0));
        return Bits(b.CreateFDiv(llvm::ConstantFP::get(root->getType(), 1.0), root));
    }
    CASE2(FPRecipStepFused):
        return Bits(MulAdd(llvm::ConstantFP::get(Float(inst, 0)->getType(), 2.0), b.CreateFNeg(Float(inst, 0)),
                           Float(inst, 1)));
    CASE2(FPRSqrtStepFused): {
        auto* l = Float(inst, 0);
        return Bits(b.CreateFMul(MulAdd(llvm::ConstantFP::get(l->getType(), 3.0), b.CreateFNeg(l), Float(inst, 1)),
                                 llvm::ConstantFP::get(l->getType(), 0.5)));
    }
    CASE2(FPRoundInt):
        return Bits(Round(Float(inst, 0), static_cast<RoundingMode>(Number(inst, 1))));
    case Opcode::FPHalfToSingle:
        return Bits(b.CreateFPExt(b.CreateBitCast(Arg(inst, 0), b.getHalfTy()), f32));
    case Opcode::FPSingleToDouble:
        return Bits(b.CreateFPExt(Float(inst, 0), f64));
    case Opcode::FPDoubleToSingle:
        if (static_cast<RoundingMode>(Number(inst, 1)) != RoundingMode::ToNearest_TieEven) {
            missing = true;
            return nullptr;
        }
        return Bits(b.CreateFPTrunc(Float(inst, 0), f32));
    case Opcode::FPDoubleToFixedS32:
    case Opcode::FPSingleToFixedS32:
        return ToFixed(inst, 32, true);
    case Opcode::FPDoubleToFixedS64:
    case Opcode::FPSingleToFixedS64:
        return ToFixed(inst, 64, true);
    case Opcode::FPDoubleToFixedU32:
    case Opcode::FPSingleToFixedU32:
        return ToFixed(inst, 32, false);
    case Opcode::FPDoubleToFixedU64:
    case Opcode::FPSingleToFixedU64:
        return ToFixed(inst, 64, false);
    case Opcode::FPFixedS32ToSingle:
    case Opcode::FPFixedS64ToSingle:
        return FromFixed(inst, f32, true);
    case Opcode::FPFixedU32ToSingle:
    case Opcode::FPFixedU64ToSingle:
        return FromFixed(inst, f32, false);
    case Opcode::FPFixedS32ToDouble:
    case Opcode::FPFixedS64ToDouble:
        return FromFixed(inst, f64, true);
    case Opcode::FPFixedU32ToDouble:
    case Opcode::FPFixedU64ToDouble:
        return FromFixed(inst, f64, false);

    CASE2(FPVectorAbs):
        return one(In::fabs);
    CASE2(FPVectorSqrt):
        return one(In::sqrt);
    CASE2(FPVectorNeg):
        return Quad(b.CreateFNeg(FloatLanes(inst, 0, size)));
    CASE2(FPVectorAdd):
        return Floats(inst, size, [&](auto* l, auto* r) { return b.CreateFAdd(l, r); });
    CASE2(FPVectorSub):
        return Floats(inst, size, [&](auto* l, auto* r) { return b.CreateFSub(l, r); });
    CASE2(FPVectorMul):
        return Floats(inst, size, [&](auto* l, auto* r) { return b.CreateFMul(l, r); });
    CASE2(FPVectorDiv):
        return Floats(inst, size, [&](auto* l, auto* r) { return b.CreateFDiv(l, r); });
    CASE2(FPVectorMax):
        return Floats(inst, size, [&](auto* l, auto* r) { return Larger(l, r, true); });
    CASE2(FPVectorMin):
        return Floats(inst, size, [&](auto* l, auto* r) { return Larger(l, r, false); });
    CASE2(FPVectorMaxNumeric):
        return Floats(inst, size, [&](auto* l, auto* r) { return LargerNumber(l, r, true); });
    CASE2(FPVectorMinNumeric):
        return Floats(inst, size, [&](auto* l, auto* r) { return LargerNumber(l, r, false); });
    CASE2(FPVectorMulAdd):
        return Quad(MulAdd(FloatLanes(inst, 0, size), FloatLanes(inst, 1, size), FloatLanes(inst, 2, size)));
    CASE2(FPVectorEqual):
        return FloatTest(inst, size, Pred::FCMP_OEQ);
    CASE2(FPVectorGreater):
        return FloatTest(inst, size, Pred::FCMP_OGT);
    CASE2(FPVectorGreaterEqual):
        return FloatTest(inst, size, Pred::FCMP_OGE);
    CASE2(FPVectorPairedAdd):
        return Floats(inst, size, [&](auto* l, auto* r) {
            return b.CreateFAdd(Pick(l, r, 128 / size, [](unsigned i) { return i * 2; }),
                                Pick(l, r, 128 / size, [](unsigned i) { return i * 2 + 1; }));
        });
    CASE2(FPVectorPairedAddLower): {
        auto* both = b.CreateBitCast(Pick(Arg(inst, 0), Arg(inst, 1), 2, [](unsigned i) { return i * 2; }),
                                     FloatVector(size));
        return WithZeroHalf(b.CreateFAdd(Pick(both, both, 64 / size, [](unsigned i) { return i * 2; }),
                                         Pick(both, both, 64 / size, [](unsigned i) { return i * 2 + 1; })));
    }
    CASE2(FPVectorRecipEstimate):
        return Quad(b.CreateFDiv(number(1.0), FloatLanes(inst, 0, size)));
    CASE2(FPVectorRSqrtEstimate):
        return Quad(b.CreateFDiv(number(1.0), b.CreateUnaryIntrinsic(In::sqrt, FloatLanes(inst, 0, size))));
    CASE2(FPVectorRSqrtStepFused): // (3 - a * b) / 2, rounded once
        return Floats(inst, size, [&](auto* l, auto* r) {
            return b.CreateFMul(MulAdd(number(3.0), b.CreateFNeg(l), r), number(0.5));
        });
    CASE2(FPVectorRecipStepFused):
        return Floats(inst, size, [&](auto* l, auto* r) { return MulAdd(number(2.0), b.CreateFNeg(l), r); });
    case Opcode::FPVectorFromSignedFixed32:
    case Opcode::FPVectorFromUnsignedFixed32:
    case Opcode::FPVectorFromSignedFixed64:
    case Opcode::FPVectorFromUnsignedFixed64: {
        auto* value = Lanes(inst, 0, size);
        const bool is_signed = op == Opcode::FPVectorFromSignedFixed32 || op == Opcode::FPVectorFromSignedFixed64;
        return Quad(Scale(is_signed ? b.CreateSIToFP(value, FloatVector(size))
                                    : b.CreateUIToFP(value, FloatVector(size)),
                          Number(inst, 1), false));
    }
    CASE2(FPVectorToSignedFixed):
    CASE2(FPVectorToUnsignedFixed): {
        const bool is_signed = op == Opcode::FPVectorToSignedFixed32 || op == Opcode::FPVectorToSignedFixed64;
        return Quad(ToFixed(FloatLanes(inst, 0, size), IntVector(size), Number(inst, 1),
                            static_cast<RoundingMode>(Number(inst, 2)), is_signed));
    }
    default:
        missing = true;
        return nullptr;
    }
}

#undef CASE2
#undef CASE3
#undef CASE4
