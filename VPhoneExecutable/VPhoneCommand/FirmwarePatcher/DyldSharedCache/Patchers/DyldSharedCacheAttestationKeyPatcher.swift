// DyldSharedCacheAttestationKeyPatcher.swift — attest the UIK instead of the SIK.
//
// `create_baa_info` picks which system key the SEP attests:
//
//     cmp   w0, #0                     ; the scrtAttestation option, defaulted
//     mov   w8, #2
//     csel  w1, wzr, w8, ne            ; truthy -> 0 (SIK), falsy -> 2 (UIK)
//     bl    _security_create_system_key_attestation
//
// On a VM `DeviceIdentityCopyAttestationDictionary` sets the option to @YES, so
// the SIK is always attested — and that attestation is the one element of the
// `vmbaa` request Apple refuses. Rewriting the `csel` to `movz w1, #2` asks for
// the UIK instead.
//
// Note the option's *default* is truthy, so merely suppressing the set still
// yields the SIK; an earlier version of this patcher did that and changed
// nothing. The select itself has to be rewritten.
//
// A research lever, not a fix: it asks for the other key Apple's own code knows
// how to request. Answer so far — Apple rejects both identically. Off by
// default. See `Research/Host/strong_identity_host_channel.md`.
//
// ## Anchoring
//
// No offsets. `DeviceIdentity` is confirmed by install name from the image
// owning the gate message; the site is then matched on decoded operands —
// a `mov w8, #2` immediately followed by `csel w1, wzr, w8, ne`. Writing a
// cache page invalidates its 16 KiB code slot, so the page is re-attested.

import Foundation
import VPhonePatchKit

/// Forces the UIK system key type at the attestation call, so the UIK is
/// attested instead of the SIK.
public enum DyldSharedCacheAttestationKeyPatcher {
    /// The image the select lives in. Confirmed from the cache, not assumed.
    public static let image = "/System/Library/PrivateFrameworks/DeviceIdentity.framework/DeviceIdentity"

    /// The function the site sits in, for logs.
    public static let function = "create_baa_info"

    /// Record identity. `exp` because `standard` leaves it off.
    public static let patchID = "dyld-exp-attestation_uik.force_uik_key_type"

    /// Used only to find the image; the site is matched on instructions.
    static let anchorString =
        "%@ is not allowed to use this API. File a radar with 'MobileActivation | all' for support."

    // MARK: - Results

    /// The located key-type select.
    public struct Site: Sendable, Equatable {
        /// Address of the `csel w1, wzr, w8, ne` that picks the system key type
        /// from the `scrtAttestation` boolean. Rewritten to `movz w1, #2`.
        public let selectVMA: UInt64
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

    /// Force the UIK system key type at the attestation call in the cache under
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
        log?("  [.] \(sites.count) key-type select(s) in \(image)")

        guard let forced = ARM64Encoder.encodeMovzW(rd: 1, imm16: 2) else {
            throw PatcherError.patchSiteNotFound("\(function): cannot encode movz w1, #2")
        }

        var records: [PatchRecord] = []
        var wroteAny = false
        for site in sites {
            let original = try chunks.bytesAtVMA(site.selectVMA, length: forced.count)
            if original == forced {
                log?("      [=] 0x\(hex(site.selectVMA)) already forces the UIK")
                continue
            }
            log?("      [+] \(dryRun ? "would force" : "forced") the UIK at "
                + "0x\(hex(site.selectVMA)) "
                + "(\(disassemblyText(of: original, at: site.selectVMA)) -> "
                + "\(disassemblyText(of: forced, at: site.selectVMA)))")
            guard !dryRun else { wroteAny = true; continue }
            try chunks.write(at: site.selectVMA, forced)
            wroteAny = true
            try records.append(
                record(for: site, in: chunks, original: original, patched: forced),
            )
        }

        guard !dryRun else {
            return Report(outcome: wroteAny ? .wouldPatch : .alreadyPatched,
                          site: sites.first, record: nil)
        }

        log?("  [.] re-attesting modified page(s)...")
        try DyldSharedCacheCodeSignature.reattestRecordedWrites(in: chunks, log: log)

        for site in sites {
            let written = try chunks.bytesAtVMA(site.selectVMA, length: forced.count)
            guard written == forced else {
                throw PatcherError.patchVerificationFailed(
                    "\(function): select at 0x\(hex(site.selectVMA)) reads \(written.hex) after write",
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

        let candidates = try findSelects(inImageAt: headerVMA, upTo: stringVMA, in: chunks)
        guard !candidates.isEmpty else { return [] }
        // Several call sites set the option, each guarded by its own
        // `is_virtual_machine` test: `DeviceIdentityCopyAttestationDictionary`
        // for activation, and the `IssueClientCertificateWithCompletion` block
        // that `accessoryd` goes through, among others. All of them have to be
        // skipped or the experiment only covers one caller.
        for site in candidates {
            log?("      [.] key-type select at 0x\(hex(site.selectVMA))")
        }
        return candidates
    }

    /// Branches carrying the option-setting shape.
    /// Key-type selects carrying the attestation shape.
    ///
    /// Matched on decoded operands: a `mov w8, #2` immediately followed by a
    /// `csel w1, wzr, w8, ne`. That is `type = scrtAttestation ? 0 : 2` — the
    /// SIK or the UIK — and nothing else in the image has that shape.
    static func findSelects(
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
            guard buffer.count >= 16 else { break }
            let decoded = disassembler.disassemble(buffer, at: cursor)

            for index in 0 ..< max(decoded.count - 1, 0) {
                let movTwo = decoded[index]
                let csel = decoded[index + 1]
                guard movTwo.isDecoded, csel.isDecoded,
                      movTwo.mnemonic == "mov" || movTwo.mnemonic == "movz",
                      csel.mnemonic == "csel",
                      csel.detail?.conditionCode == .ne,
                      let movOperands = movTwo.detail?.operands,
                      let cselOperands = csel.detail?.operands,
                      // `mov w8, #2` — the UIK type held for the select.
                      movOperands.count == 2,
                      movOperands[0].type == .register,
                      movOperands[0].reg.name == "w8",
                      movOperands[1].type == .immediate, movOperands[1].imm == 2,
                      // `csel w1, wzr, w8, ne` — w1 is the type argument of
                      // security_create_system_key_attestation.
                      cselOperands.count >= 3,
                      cselOperands[0].type == .register, cselOperands[0].reg.name == "w1",
                      cselOperands[1].type == .register, cselOperands[1].reg.name == "wzr",
                      cselOperands[2].type == .register, cselOperands[2].reg.name == "w8"
                else { continue }
                found.append(Site(selectVMA: csel.address))
            }

            guard buffer.count < remaining else { break }
            cursor &+= UInt64(buffer.count - 4)
        }

        var unique: [Site] = []
        for site in found where !unique.contains(where: { $0.selectVMA == site.selectVMA }) {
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
        let span = DyldSharedCacheWriteSpan(vma: site.selectVMA, length: patched.count)
        let (chunkURL, range) = try chunks.fileRange(of: span)
        return PatchRecord(
            patchID: patchID,
            component: chunkURL.lastPathComponent,
            fileOffset: range.lowerBound,
            virtualAddress: site.selectVMA,
            originalBytes: original,
            patchedBytes: patched,
            beforeDisasm: disassemblyText(of: original, at: site.selectVMA),
            afterDisasm: disassemblyText(of: patched, at: site.selectVMA),
            description: "Force the system key type \(function) passes to "
                + "security_create_system_key_attestation, so the UIK (type 2) is attested "
                + "instead of the SIK (type 0)",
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
// Applied to `standard272` with an undo log; both sites written
// (`csel w1, wzr, w8, ne -> mov w1, #2` at `0x22E70B144` and `0x22E70CD10`),
// the guest booted from that cache and the sign-in sheet was driven to a fresh
// `vmbaa` POST. Apple's reply is byte-identical to the SIK run:
// `29:ECC signature verification failed: input data incorrect.`
//
// So the rejection is **not specific to the SIK**, and key selection is ruled
// out as the cause. Note that the earlier form of this patcher — making the
// option-setting branch unconditional so `scrtAttestation` would be absent —
// could never have worked: `create_baa_info` defaults the absent option to a
// truthy value, which is the SIK again.
//
// Kept in the tree as a working lever on the key type, and because the
// negative is worth not re-deriving.
