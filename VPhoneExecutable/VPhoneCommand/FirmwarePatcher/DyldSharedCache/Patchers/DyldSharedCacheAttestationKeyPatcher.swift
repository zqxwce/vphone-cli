// DyldSharedCacheAttestationKeyPatcher.swift — ask for UIK attestation on a VM
// instead of SIK.
//
// `DeviceIdentityCopyAttestationDictionary` sets the `scrtAttestation` option
// purely because the device is a VM:
//
//     bl   _is_virtual_machine
//     cbz  w0, <skip>                  ; a physical device never sets it
//     adrl x8, _kMAOptionsBAASCRTAttestation
//     ldr  x3, [x8]
//     adrp x2, <the boolean>           ; @YES
//     ldr  x0, [sp, <options>]
//     bl   _objc_msgSend$setObject_forKeyedSubscript_
//   skip:
//
// `mobileactivationd`'s `create_baa_info` then reads that option and chooses
// which system key is attested:
//
//     scrtAttestation = 1  ->  security_copy_system_key(0)  = SIK  (type 0)
//     scrtAttestation = 0  ->  security_copy_system_key(2)  = UIK  (type 2)
//
// So on a VM the attested key is always the **SIK**, and the SIK attestation is
// the one element of the `vmbaa` request that has never verified: everything
// else in that request checks out offline (`RKPropertiesSignature` verifies
// against `RKCertificationPub`, the host certificate is a genuine Apple BAA
// leaf, the Image4 manifest is Apple-signed RSA-4096, and a request carrying no
// manifest at all fails identically), while Apple answers
// `29:ECC signature verification failed: input data incorrect.`
//
// Making the `cbz` unconditional skips the set, so the option is absent, the
// daemon defaults it to 0, and the **UIK** is attested instead. This is a
// research lever, not a fix: it asks for the other key Apple's own code already
// knows how to request, so the answer tells us whether the rejection is
// specific to the SIK or applies to anything this SEP attests. Off by default.
//
// ## Anchoring
//
// No offsets. `DeviceIdentity` is confirmed by install name from the image
// owning the gate message, then the site is matched on decoded instructions:
// a `cbz w0, T` whose target is exactly eight instructions ahead, with a `bl`
// immediately before it, a `ldr x3, [x<n>]` three instructions after it, and a
// `bl` in the instruction just before `T`. The match must be unique.
//
// The neighbouring `bl _is_virtual_machine ; cbz w0, …` in the same function —
// the one guarding `libavp_guest_has_host_key` — is excluded by the fixed
// distance to its target and by the `ldr x3` requirement.
//
// Writing a cache page invalidates its 16 KiB code slot, so the page is
// re-attested afterwards.

import Foundation
import VPhonePatchKit

/// Skips the `scrtAttestation` option a VM would otherwise set, so the UIK is
/// attested instead of the SIK.
public enum DyldSharedCacheAttestationKeyPatcher {
    /// The image the option is set in. Confirmed from the cache, not assumed.
    public static let image = "/System/Library/PrivateFrameworks/DeviceIdentity.framework/DeviceIdentity"

    /// The function the site sits in, for logs.
    public static let function = "DeviceIdentityCopyAttestationDictionary"

    /// Record identity. `exp` because `standard` leaves it off.
    public static let patchID = "dyld-exp-attestation_uik.skip_scrt_option"

    /// Used only to find the image; the site is matched on instructions.
    static let anchorString =
        "%@ is not allowed to use this API. File a radar with 'MobileActivation | all' for support."

    /// The largest span a VM-conditional option set occupies. The two known
    /// sites are 8 and 14 instructions; 24 is slack without reaching into
    /// unrelated code.
    static let maxBranchSpan = 24

    // MARK: - Results

    /// The located branch.
    public struct Site: Sendable, Equatable {
        /// Address of the `cbz w0` this patch makes unconditional.
        public let branchVMA: UInt64
        /// Where it jumps when the device is not a VM — and where it will now
        /// always jump.
        public let targetVMA: UInt64
    }

    /// What a run did.
    public enum Outcome: String, Sendable, Equatable {
        case siteAbsent
        case alreadyPatched
        case wouldPatch
        case patched
    }

    /// The outcome of one run, and the site it acted on.
    public struct Report: Sendable {
        public let outcome: Outcome
        public let site: Site?
        public let record: PatchRecord?
        public var sitesWritten: Int { record == nil ? 0 : 1 }
    }

    public static let stdoutLog: @Sendable (String) -> Void = { print($0) }

    // MARK: - Patching

    /// Make the option-setting branch unconditional in the cache under
    /// `chunksDirectory`.
    @discardableResult
    public static func patch(
        chunksDirectory: URL,
        dryRun: Bool = false,
        captureUndo: Bool = false,
        onUndo: ((DyldSharedCacheUndoLog) -> Void)? = nil,
        log: ((String) -> Void)? = stdoutLog,
    ) throws -> Report {
        let chunks = try DyldSharedCacheChunkSet(directory: chunksDirectory, captureUndo: captureUndo)
        defer {
            if captureUndo, let undo = chunks.takeUndoLog() { onUndo?(undo) }
        }

        let sites = try locateSites(in: chunks, log: log)
        guard !sites.isEmpty else {
            log?("      [=] no VM-conditional scrtAttestation set in this cache; nothing to patch")
            return Report(outcome: .siteAbsent, site: nil, record: nil)
        }
        log?("  [.] \(sites.count) scrtAttestation branch(es) in \(image)")

        var records: [PatchRecord] = []
        var wroteAny = false
        for site in sites {
            guard let patched = ARM64Encoder.encodeB(
                from: Int(site.branchVMA), to: Int(site.targetVMA),
            ) else {
                throw PatcherError.patchSiteNotFound(
                    "\(function): cannot encode a branch from 0x\(hex(site.branchVMA)) "
                        + "to 0x\(hex(site.targetVMA))",
                )
            }
            let original = try chunks.bytesAtVMA(site.branchVMA, length: patched.count)
            if original == patched {
                log?("      [=] 0x\(hex(site.branchVMA)) already unconditional")
                continue
            }
            log?("      [+] \(dryRun ? "would skip" : "skipped") the option at "
                + "0x\(hex(site.branchVMA)) "
                + "(\(disassemblyText(of: original, at: site.branchVMA)) -> "
                + "\(disassemblyText(of: patched, at: site.branchVMA)))")
            guard !dryRun else { wroteAny = true; continue }
            try chunks.write(at: site.branchVMA, patched)
            wroteAny = true
            try records.append(
                record(for: site, in: chunks, original: original, patched: patched),
            )
        }

        guard !dryRun else {
            return Report(outcome: wroteAny ? .wouldPatch : .alreadyPatched,
                          site: sites.first, record: nil)
        }

        log?("  [.] re-attesting modified page(s)...")
        try DyldSharedCacheCodeSignature.reattestRecordedWrites(in: chunks, log: log)

        for site in sites {
            guard let expected = ARM64Encoder.encodeB(
                from: Int(site.branchVMA), to: Int(site.targetVMA),
            ) else { continue }
            let written = try chunks.bytesAtVMA(site.branchVMA, length: expected.count)
            guard written == expected else {
                throw PatcherError.patchVerificationFailed(
                    "\(function): site at 0x\(hex(site.branchVMA)) reads \(written.hex) after write",
                )
            }
        }
        log?("  [+] attestation key patch complete — the UIK is attested instead of the SIK")

        guard wroteAny else {
            return Report(outcome: .alreadyPatched, site: sites.first, record: nil)
        }
        return Report(outcome: .patched, site: sites.first, record: records.first)
    }

    // MARK: - Locating the branch

    /// Find the branch without touching the cache.
    public static func locateSites(
        in chunks: DyldSharedCacheChunkSet,
        log: ((String) -> Void)? = nil,
    ) throws -> [Site] {
        var needle = Data(anchorString.utf8)
        needle.append(0)
        guard let stringVMA = try chunks.findStringVMAs(needle).first else { return [] }
        guard let headerVMA = try chunks.findMachOHeaderBefore(stringVMA) else {
            throw PatcherError.invalidFormat(
                "\(function): the gate message at 0x\(hex(stringVMA)) belongs to no image",
            )
        }
        let installName = chunks.readInstallName(atHeaderVMA: headerVMA)
        guard installName == image else {
            throw PatcherError.invalidFormat(
                "\(function): the gate message is in \(installName ?? "an unnamed image"), "
                    + "not \(image)",
            )
        }

        let candidates = try findBranches(inImageAt: headerVMA, upTo: stringVMA, in: chunks)
        guard !candidates.isEmpty else { return [] }
        // Several call sites set the option, each guarded by its own
        // `is_virtual_machine` test: `DeviceIdentityCopyAttestationDictionary`
        // for activation, and the `IssueClientCertificateWithCompletion` block
        // that `accessoryd` goes through, among others. All of them have to be
        // skipped or the experiment only covers one caller.
        for site in candidates {
            log?("      [.] option set between 0x\(hex(site.branchVMA)) "
                + "and 0x\(hex(site.targetVMA))")
        }
        return candidates
    }

    /// Branches carrying the option-setting shape.
    static func findBranches(
        inImageAt headerVMA: UInt64,
        upTo limitVMA: UInt64,
        in chunks: DyldSharedCacheChunkSet,
    ) throws -> [Site] {
        guard limitVMA > headerVMA else { return [] }
        let disassembler = ARM64Disassembler()
        var found: [Site] = []
        var cursor = headerVMA

        while cursor < limitVMA {
            let remaining = Int(limitVMA - cursor)
            let buffer = try chunks.readAtVMA(cursor, length: remaining, allowShort: true)
            guard buffer.count >= (maxBranchSpan + 2) * 4 else { break }
            let decoded = disassembler.disassemble(buffer, at: cursor)

            for index in 1 ..< max(decoded.count - 1, 1) {
                let cbz = decoded[index]
                // The `is_virtual_machine` result is tested a few instructions
                // after the call: one site tests it immediately, another keeps a
                // copy first (`mov x19, x0`). Look back a short way rather than
                // demanding the call be adjacent.
                var callsBefore = false
                for back in stride(from: index - 1, through: max(index - 4, 0), by: -1) {
                    let candidate = decoded[back]
                    if candidate.isDecoded, candidate.mnemonic == "bl" { callsBefore = true; break }
                }
                guard callsBefore, cbz.isDecoded,
                      cbz.mnemonic == "cbz",
                      let cbzOperands = cbz.detail?.operands,
                      cbzOperands.count == 2,
                      cbzOperands[0].type == .register,
                      cbzOperands[0].reg.name == "w0",
                      cbzOperands[1].type == .immediate
                else { continue }
                let target = UInt64(bitPattern: cbzOperands[1].imm)
                // Forward only, and short: the option set sits between the test
                // and its target.
                guard target > cbz.address,
                      target &- cbz.address <= UInt64(maxBranchSpan * 4),
                      (target &- cbz.address) % 4 == 0
                else { continue }
                let span = Int((target &- cbz.address) / 4)
                guard index + span - 1 < decoded.count else { continue }

                // The key of a `setObject:forKeyedSubscript:` is passed in x3,
                // so a `ldr x3, [reg]` inside the span marks an option being
                // set. The neighbouring `libavp_guest_has_host_key` branch in
                // the same function has no such load, which is what keeps this
                // patch away from the host-key check.
                var loadsKey = false
                for step in 1 ..< span {
                    let insn = decoded[index + step]
                    guard insn.isDecoded, insn.mnemonic == "ldr",
                          let ops = insn.detail?.operands, ops.count == 2,
                          ops[0].type == .register, ops[0].reg.name == "x3"
                    else { continue }
                    loadsKey = true
                    break
                }
                // The set itself is the last instruction before the target.
                let setter = decoded[index + span - 1]
                guard loadsKey, setter.isDecoded, setter.mnemonic == "bl" else { continue }

                found.append(Site(branchVMA: cbz.address, targetVMA: target))
            }

            guard buffer.count < remaining else { break }
            cursor &+= UInt64(buffer.count - 4)
        }

        var unique: [Site] = []
        for site in found where !unique.contains(where: { $0.branchVMA == site.branchVMA }) {
            unique.append(site)
        }
        return unique
    }

    // MARK: - Reporting

    private static func record(
        for site: Site,
        in chunks: DyldSharedCacheChunkSet,
        original: Data,
        patched: Data,
    ) throws -> PatchRecord {
        let span = DyldSharedCacheWriteSpan(vma: site.branchVMA, length: patched.count)
        let (chunkURL, range) = try chunks.fileRange(of: span)
        return PatchRecord(
            patchID: patchID,
            component: chunkURL.lastPathComponent,
            fileOffset: range.lowerBound,
            virtualAddress: site.branchVMA,
            originalBytes: original,
            patchedBytes: patched,
            beforeDisasm: disassemblyText(of: original, at: site.branchVMA),
            afterDisasm: disassemblyText(of: patched, at: site.branchVMA),
            description: "Skip the scrtAttestation option \(function) sets on a VM, so "
                + "create_baa_info attests the UIK (system key type 2) instead of the SIK "
                + "(type 0)",
        )
    }

    private static func disassemblyText(of bytes: Data, at vma: UInt64) -> String {
        ARM64Disassembler()
            .disassemble(bytes, at: vma)
            .map { $0.operandString.isEmpty ? $0.mnemonic : "\($0.mnemonic) \($0.operandString)" }
            .joined(separator: " ; ")
    }

    private static func hex(_ value: UInt64) -> String {
        String(value, radix: 16, uppercase: true)
    }
}

// MARK: - Measured result (2026-12-03)
//
// **This patch does not achieve what it set out to.** Skipping the option does
// not select the UIK, because `create_baa_info` supplies its own default when
// `scrtAttestation` is absent — `cbz x24, <default>` at `0x22E70C68C` in the
// 27.2 `DeviceIdentity`, which stores `unk_26C19D790` — and that default is
// the same value the VM branch would have set. Measured end to end: with both
// VM-conditional setters skipped, the request still carries
// `scrtAttestation = 1` and Apple still answers
// `29:ECC signature verification failed: input data incorrect.`
//
// Selecting the UIK would mean *forcing the value to false* rather than
// omitting it — for the `accessoryd` path that is the `mov w2, #1` feeding
// `numberWithBool:` at `0x22E7136AC`, which would become `mov w2, #0`. That is
// left undone deliberately: `security_copy_system_key(2)` wants a **committed
// UIK**, and a guest that has never activated may not have one, in which case
// the request would fail locally with "Failed to copy attestation key" instead
// of reaching Apple. Worth checking that the UIK exists before spending another
// cycle on it.
//
// Kept in the tree because the site location and the write are correct and
// reusable, and because the measurement above is the useful part: it rules out
// "the option is only set because we are a VM" as the reason the SIK is chosen.
