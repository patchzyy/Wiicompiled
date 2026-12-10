using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

/// <summary>
/// Selects the runtime helper family for guest memory accesses. Checked helpers resolve through the 1 MiB page
/// table each access; flat helpers use the 4 GiB guest reservation, so an access is just a byte swap with
/// MMIO/EFB/executable-write interception moved to host page protections. Both families behave identically.
/// </summary>
public sealed partial class CxxLinearCodeGenerator
{
    private enum FlatMemoryHelperFamily
    {
        Read,
        Write,
        WriteRam,
        WriteAfterRead
    }

    // Index order is 8, 16, 32, 64 bits. Keep the literal spellings in one
    // table: the runtime deliberately exposes separate guarded and proven-RAM
    // write families, while Bits(sizeBytes) supplies the same normalization at
    // every call site.
    private static readonly string[] FlatHelpers =
    {
        "MemoryInline::FlatRead8", "MemoryInline::FlatRead16",
        "MemoryInline::FlatRead32", "MemoryInline::FlatRead64",
        "MemoryInline::FlatReadFloat8", "MemoryInline::FlatReadFloat16",
        "MemoryInline::FlatReadFloat32", "MemoryInline::FlatReadFloat64",
        "MemoryInline::FlatWrite8", "MemoryInline::FlatWrite16",
        "MemoryInline::FlatWrite32", "MemoryInline::FlatWrite64",
        "MemoryInline::FlatWriteFloat8", "MemoryInline::FlatWriteFloat16",
        "MemoryInline::FlatWriteFloat32", "MemoryInline::FlatWriteFloat64",
        "MemoryInline::FlatWriteRam8", "MemoryInline::FlatWriteRam16",
        "MemoryInline::FlatWriteRam32", "MemoryInline::FlatWriteRam64",
        "MemoryInline::FlatWriteRamFloat8", "MemoryInline::FlatWriteRamFloat16",
        "MemoryInline::FlatWriteRamFloat32", "MemoryInline::FlatWriteRamFloat64",
        "MemoryInline::FlatWriteAfterRead8", "MemoryInline::FlatWriteAfterRead16",
        "MemoryInline::FlatWriteAfterRead32", "MemoryInline::FlatWriteAfterRead64",
        "MemoryInline::FlatWriteAfterReadFloat8", "MemoryInline::FlatWriteAfterReadFloat16",
        "MemoryInline::FlatWriteAfterReadFloat32", "MemoryInline::FlatWriteAfterReadFloat64"
    };

    private static int FlatHelperIndex(int bits) => bits switch
    {
        8 => 0,
        16 => 1,
        64 => 3,
        _ => 2
    };

    private static string FlatHelper(FlatMemoryHelperFamily family, int bits, bool isFloat)
    {
        var familyIndex = (int)family;
        if ((uint)familyIndex >= 4u)
            throw new ArgumentOutOfRangeException(nameof(family), family, null);
        return FlatHelpers[((familyIndex * 2) + (isFloat ? 1 : 0)) * 4 + FlatHelperIndex(bits)];
    }

    /// <summary>
    /// Helper spellings are a closed set of widths and families. Selection is
    /// table-driven but remains allocation-free at each emitted access.
    /// </summary>
    private static string FlatReadHelper(int bits, bool isFloat) =>
        FlatHelper(FlatMemoryHelperFamily.Read, bits, isFloat);

    private static string FlatWriteHelper(int bits, bool isFloat) =>
        FlatHelper(FlatMemoryHelperFamily.Write, bits, isFloat);

    /// <summary>
    /// The exact predicate <c>MemoryInline::FlatWriteNeedsPolicy</c> uses:
    /// 0xCC000000..0xCDFFFFFF. Kept in sync by construction - the two must never
    /// disagree, because that is what makes the check-free family sound.
    /// </summary>
    private static bool FlatWriteNeedsPolicy(uint address) =>
        (address & 0xFE000000u) == 0xCC000000u;

    /// <summary>
    /// A translate-time-constant effective address whose complete span sits
    /// outside the MMIO policy window, and which therefore provably takes the
    /// plain-store arm of every <c>FlatWrite*</c> helper.
    /// </summary>
    private static bool IsProvenRamStore(uint address, int sizeBytes)
    {
        if (sizeBytes <= 0 || sizeBytes > 8) return false;
        var last = unchecked(address + (uint)(sizeBytes - 1));
        if (last < address) return false; // wraps past the end of the address space
        return !FlatWriteNeedsPolicy(address) && !FlatWriteNeedsPolicy(last);
    }

    private static string GuestLoadHelper(int sizeBytes, bool isFloat) =>
        FlatReadHelper(Bits(sizeBytes), isFloat);

    private static string CheckedMmioLoadHelper(int sizeBytes) => Bits(sizeBytes) switch
    {
        8 => "Memory::Read8",
        16 => "Memory::Read16",
        64 => "Memory::Read64",
        _ => "Memory::Read32"
    };

    private static string GuestStoreHelper(int sizeBytes, bool isFloat) =>
        FlatWriteHelper(Bits(sizeBytes), isFloat);

    /// <summary>
    /// Stack slots are ordinary guest memory; the checked variants only skipped
    /// the executable-write guard because a stack frame can never hold code. The
    /// flat path has no per-access tables at all, so both collapse to one helper.
    /// </summary>
    private static string StackLoadHelper(int sizeBytes, bool isFloat) =>
        FlatReadHelper(Bits(sizeBytes), isFloat);

    /// <summary>
    /// Check-free flat store family. Selected only where the caller has already
    /// proven the effective address is ordinary guest RAM; see the contract on
    /// <c>MemoryInline::FlatWriteRam*</c> in runtime/include/memory_access.h.
    /// </summary>
    private static string FlatWriteRamHelper(int bits, bool isFloat) =>
        FlatHelper(FlatMemoryHelperFamily.WriteRam, bits, isFloat);

    private static string StackStoreHelper(int sizeBytes, bool isFloat)
    {
        // A stack slot is `r1 + constant` with the whole chain back to r1
        // visible in this body (StackAddressFacts). Guest stack frames
        // live in MEM1/MEM2 and can never be MMIO, so the per-store MMIO
        // policy test is provably dead here - and 45% of all emitted flat
        // stores have this shape.
        return FlatWriteRamHelper(Bits(sizeBytes), isFloat);
    }

    /// <summary>
    /// Store family for a store proven by <see cref="FlatReadStoreProofs"/>; see the contract on
    /// <c>MemoryInline::FlatWriteAfterRead*</c> in runtime/include/guest_abi/memory_access.h.
    /// </summary>
    private static string FlatWriteAfterReadHelper(int bits, bool isFloat) =>
        FlatHelper(FlatMemoryHelperFamily.WriteAfterRead, bits, isFloat);

    /// <summary>
    /// The displacement range of the runtime's <c>MemoryInline::Flat*D</c> helpers
    /// (<c>GuestFlat::kFlatMinDisplacement</c>/<c>kFlatMaxDisplacement</c>): a signed 16-bit
    /// D-form displacement, which the wrap aliases on each side of the flat reservation cover.
    /// </summary>
    internal const int FlatMinDisplacement = -32768;
    internal const int FlatMaxDisplacement = 32767;

    /// <summary>
    /// Formats a call to a flat access helper. A D-form address (a guest register plus a nonzero
    /// signed 16-bit displacement) is emitted as <c>HelperD&lt;d&gt;(base, ...)</c>, which lets the
    /// host compiler fold the displacement into the addressing mode instead of adding it in 32 bits
    /// first; the runtime keeps the access exact when base + d wraps (see
    /// <c>MemoryInline::FlatDispHost</c>). Any other address, including one a linked-address remap
    /// rewrote, keeps the plain <c>Helper(address, ...)</c> form.
    /// </summary>
    private static string FlatAccessCall(
        string helper,
        IrAddress address,
        string formattedAddress,
        RepresentationEnvironment types,
        string? trailingArguments = null)
    {
        var trailing = trailingArguments is null ? string.Empty : $", {trailingArguments}";
        if (IsFlatDisplacementCandidate(helper, address) &&
            string.Equals(formattedAddress, Address(address, types), StringComparison.Ordinal))
        {
            return $"{helper}D<{address.Offset}>({RegisterToReadExpression(address.Base, types)}{trailing})";
        }

        return $"{helper}({formattedAddress}{trailing})";
    }

    /// <summary>
    /// Turns a <see cref="FprShadowArgument"/> suffix (", fpr_shadow_N" or empty) into the
    /// trailing-arguments form <see cref="FlatAccessCall"/> takes (null when empty).
    /// </summary>
    private static string? ShadowTrailing(string shadowArgument) =>
        shadowArgument.Length == 0 ? null : shadowArgument[2..];

    private static bool IsFlatDisplacementCandidate(string helper, IrAddress address) =>
        address.Offset != 0 &&
        address.Offset >= FlatMinDisplacement &&
        address.Offset <= FlatMaxDisplacement &&
        helper.StartsWith("MemoryInline::Flat", StringComparison.Ordinal) &&
        IsCpuRegister(address.Base);

    // Set per emitted block. Thread-static because translation runs Parallel.For over functions.
    [ThreadStatic]
    private static FlatReadStoreProofs? _flatReadStoreProofs;

    /// <summary>
    /// Pairs, within one block, an integer flat load with later stores to the identical address
    /// (same base register text and offset, base not redefined in between). On the flat path that
    /// completed load proves the address is outside the MMIO window, since an MMIO read there is a
    /// fatal fault, so the store's MMIO test is dead. The load is emitted with
    /// <c>MemoryInline::FlatReadWitness</c> so the host compiler cannot drop it as dead.
    /// Anything that could change the base value or interpose (calls, unknown instruction kinds)
    /// ends every pairing. The runtime keeps the test where a read proves nothing.
    /// </summary>
    private sealed class FlatReadStoreProofs
    {
        private readonly HashSet<IrInstruction> _witnessLoads = new(ReferenceEqualityComparer.Instance);
        private readonly HashSet<IrInstruction> _provenStores = new(ReferenceEqualityComparer.Instance);

        public bool IsWitness(IrInstruction load) => _witnessLoads.Contains(load);

        public bool IsProven(IrInstruction store) => _provenStores.Contains(store);

        public static FlatReadStoreProofs? Build(
            IReadOnlyList<IrInstruction> instructions,
            int count,
            bool[]? suppressed,
            RepresentationEnvironment types,
            IReadOnlyDictionary<string, uint> knownConstants,
            StackAddressFacts stackFacts)
        {
            FlatReadStoreProofs? proofs = null;
            var active = new Dictionary<(string Base, int Offset), IrLoad>();
            for (var i = 0; i < count; i++)
            {
                var instruction = instructions[i];
                var emitted = suppressed is null || i >= suppressed.Length || !suppressed[i];
                switch (instruction)
                {
                    case IrStore store when emitted:
                        if (active.TryGetValue((store.Address.Base, store.Address.Offset), out var witness) &&
                            !TryGetKnownEffectiveAddress(store.Address, knownConstants, out _) &&
                            !stackFacts.TryResolve(store.Address, out _))
                        {
                            proofs ??= new FlatReadStoreProofs();
                            proofs._provenStores.Add(store);
                            proofs._witnessLoads.Add(witness);
                        }
                        break;
                    case IrLoad load when emitted:
                        var isFloatDest = (types.Get(load.Destination) is ValueRepresentation pt && pt.IsFloat) ||
                                          IsFloatRegister(load.Destination);
                        // A known-constant address may take the checked MMIO load, which can succeed.
                        if (!isFloatDest && !TryGetKnownEffectiveAddress(load.Address, knownConstants, out _))
                            active[(load.Address.Base, load.Address.Offset)] = load;
                        break;
                    case IrLoad or IrStore or IrAssign or IrBinary or IrSetCrField or IrComment or IrTracePpc or
                        IrResolveGuestMemoryRange or IrResolvedLoad or IrResolvedStore or
                        IrResolvedLoadPair or IrResolvedStorePair:
                        break;
                    default:
                        active.Clear();
                        continue;
                }

                // Runs after a load is recorded, so `lwz r3, 0(r3)` proves nothing for later stores.
                foreach (var definition in IrRegisterDataFlow.Definitions(instruction))
                {
                    var defined = GetRegisterBaseName(definition);
                    foreach (var key in active.Keys.ToArray())
                    {
                        if (string.Equals(GetRegisterBaseName(key.Base), defined, StringComparison.OrdinalIgnoreCase))
                            active.Remove(key);
                    }
                }
            }

            return proofs;
        }
    }
}
