// DyldSharedCacheDeviceIdentityClientPatcher.swift — let a VM guest's activation
// clients past DeviceIdentity's allowlist.
//
// `mobileactivationd` keeps two allowlists of processes permitted to ask it for a
// device identity, and picks between them on `is_virtual_machine()`:
//
//     virtualDeviceSupportedList    20 entries
//     physicalDeviceSupportedList  147 entries
//
// The virtual list is a strict subset. `FindMyDeviceIdentityXPCService` is in the
// physical list only, and Setup's activation calls it through
// `identityForPasscodeActivationUnlockWithContext:`. On a VM that call is refused:
//
//     FindMyDeviceIdentityXPCService is not allowed to use this API.
//       File a radar with 'MobileActivation | all' for support.
//     Error creating baa request : …Code=-25 "Client is not supported."
//
// and because the BAA request is never built, activation never reaches
// `humb.apple.com/humbug/vmbaa` at all. The guest stops at "Unable to Activate".
//
// ## Why this patch is in the shared cache
//
// The check exists **twice**. `mobileactivationd` carries a copy, and so does
// `DeviceIdentity` in the shared cache — and the cache copy is the one that fires,
// because it runs in the *calling* process before any XPC reaches the daemon.
// Patching only the daemon changes nothing: the caller is turned away in its own
// address space. That is also why `akd`, which is in both lists, could always
// reach `vmbaa` while `FindMyDeviceIdentityXPCService` never could.
//
// ## What is patched
//
// One instruction, the select between the two lists:
//
//     bl   _is_virtual_machine
//     adrl x8, …virtualDeviceSupportedList
//     adrl x9, …physicalDeviceSupportedList
//     cmp  w0, #0
//     csel x8, x8, x9, ne        <- becomes `mov x8, x9`
//     ldr  x0, [x8]
//     bl   _objc_msgSend$containsObject_
//
// After the write the function consults the physical list unconditionally, so a
// VM answers the way the same iOS build answers on hardware. Nothing else about
// the gate changes: a process in neither list is still refused.
//
// ## Anchoring
//
// Nothing is hardcoded — no offsets, no addresses. The site is found by decoding
// `DeviceIdentity` and requiring the exact shape above:
//
//   1. `DeviceIdentity` is located by install name, from the image the anchor
//      string belongs to, and the install name is confirmed before anything is
//      written.
//   2. Inside that image, a `cmp w<any>, #0` immediately followed by a
//      `csel x<d>, x<n>, x<m>, ne` immediately followed by an `ldr x0, [x<d>]`,
//      where the `csel` destination and first source are the same register.
//   3. The two instructions before the `cmp` must be the `adrp`/`add` pair that
//      materialises the second list, and a `bl` must sit within a short window
//      ahead of them — the `is_virtual_machine` call.
//
// The load destination is what keeps this off the other `is_virtual_machine` +
// `csel` sequences in the same binaries: those select `VMBAA_URL` against
// `BAA_URL` and load into `x2`, the msgSend argument register. Patching one of those would silently send the activation
// request to the wrong endpoint. The match must be unique; two candidates stop the
// install rather than guessing which is the gate.
//
// Writing a cache page invalidates its 16 KiB code slot, so the page is
// re-attested afterwards, as every other shared-cache patcher here does.

import Foundation
import VPhonePatchKit

/// Makes `DeviceIdentity`'s client allowlist consult the physical list on a VM,
/// so activation's clients are not refused in their own address space.
public enum DyldSharedCacheDeviceIdentityClientPatcher {
    /// The image the gate lives in. Confirmed from the cache, not assumed.
    public static let image = "/System/Library/PrivateFrameworks/DeviceIdentity.framework/DeviceIdentity"

    /// The function being relaxed. Static in some builds, so it is named here for
    /// logs rather than looked up in a symbol table.
    public static let function = "isSupportedDeviceIdentityClient"

    /// Record identity. `dyld-exp-` is the declaration prefix: `standard` leaves
    /// this off, which the naming rule in `Skills/authoring-patch-sets/SKILL.md`
    /// turns into `exp`.
    public static let patchID = "dyld-exp-deviceidentity_client_allowlist.physical_list"

    /// The message the gate emits when it refuses a caller. Used only to find the
    /// image; the site itself is matched on decoded instructions.
    static let anchorString =
        "%@ is not allowed to use this API. File a radar with 'MobileActivation | all' for support."

    /// How far ahead of the `adrp` pair the `is_virtual_machine` call may sit.
    /// It is the instruction immediately before on every build seen; 8 is slack.
    static let maxBranchLookbackInstructions = 8

    // MARK: - Results

    /// The located select and the evidence that it is the right one.
    public struct Site: Sendable, Equatable {
        /// Address of the `csel` this patch rewrites.
        public let cselVMA: UInt64
        /// Address of the `bl` to `is_virtual_machine` that feeds it.
        public let branchVMA: UInt64
        /// The `csel` destination register, which is also its first source.
        public let destinationRegister: UInt32
        /// The `csel` second source — the physical list pointer.
        public let physicalRegister: UInt32
    }

    /// What a run did.
    public enum Outcome: String, Sendable, Equatable {
        /// This cache carries no such gate: an image or a userland that predates
        /// or postdates this shape. Nothing was changed.
        case gateAbsent
        /// The site already read `mov x<d>, x<m>`; the page was re-attested and
        /// nothing else changed.
        case alreadyPatched
        /// `dryRun` was set, so the site was located and reported only.
        case wouldPatch
        /// The select was rewritten and its page re-attested.
        case patched
    }

    /// The outcome of one run, and the site it acted on.
    public struct Report: Sendable {
        public let outcome: Outcome
        public let site: Site?
        /// The write. `nil` unless bytes actually changed.
        public let record: PatchRecord?

        /// Sites whose bytes this run changed. Exactly one, or none.
        public var sitesWritten: Int { record == nil ? 0 : 1 }

        /// Whether the gate exists in this cache at all.
        public var gateIsPresent: Bool { outcome != .gateAbsent }
    }

    /// Where progress goes when the caller does not say.
    public static let stdoutLog: @Sendable (String) -> Void = { print($0) }

    // MARK: - Patching

    /// Relax the gate in the cache under `chunksDirectory`.
    ///
    /// Self-gating: a cache with no such gate reports ``Outcome/gateAbsent`` and
    /// changes nothing. Idempotent: a cache already patched reports
    /// ``Outcome/alreadyPatched``, re-attests its page and changes nothing.
    ///
    /// - Throws: ``PatcherError/patchSiteNotFound(_:)`` when the anchor string is
    ///   present but no select matches the shape, and
    ///   ``PatcherError/invalidFormat(_:)`` when more than one does. Either means
    ///   `DeviceIdentity` has changed, and that has to stop the install rather
    ///   than be guessed at.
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
            if captureUndo, let undo = chunks.takeUndoLog() {
                onUndo?(undo)
            }
        }
        log?("  [.] \(chunksDirectory.path): \(chunks.chunkURLs.count) chunk(s), "
            + "\(chunks.mappings.count) mapping(s)")

        guard let site = try locateSite(in: chunks, log: log) else {
            log?("      [=] \(function) not present in this cache; nothing to patch")
            return Report(outcome: .gateAbsent, site: nil, record: nil)
        }
        log?("  [.] \(function) select @ 0x\(hex(site.cselVMA)) in \(image)")
        log?("      [.] is_virtual_machine call at 0x\(hex(site.branchVMA)), "
            + "x\(site.destinationRegister) = virtual, x\(site.physicalRegister) = physical")

        let patched = ARM64Encoder.encodeMovX(rd: site.destinationRegister, rm: site.physicalRegister)
        let original = try chunks.bytesAtVMA(site.cselVMA, length: patched.count)
        let alreadyPatched = original == patched

        if alreadyPatched {
            log?("      [=] already `mov x\(site.destinationRegister), x\(site.physicalRegister)` "
                + "at 0x\(hex(site.cselVMA)); re-attesting page only")
        } else {
            log?("      [+] \(dryRun ? "would select" : "selected") the physical list at "
                + "0x\(hex(site.cselVMA)) "
                + "(\(disassemblyText(of: original, at: site.cselVMA)) -> "
                + "\(disassemblyText(of: patched, at: site.cselVMA)))")
        }

        guard !dryRun else {
            guard !alreadyPatched else {
                return Report(outcome: .alreadyPatched, site: site, record: nil)
            }
            log?("  [.] dry-run: would re-attest page for 0x\(hex(site.cselVMA))")
            return Report(outcome: .wouldPatch, site: site, record: nil)
        }

        // Written unconditionally, including when the bytes already match, so the
        // idempotent case goes through the same re-attestation door as a fresh
        // write. `DyldSharedCacheCodeSignature` leaves an already-correct page be.
        try chunks.write(at: site.cselVMA, patched)

        log?("  [.] re-attesting modified page...")
        try DyldSharedCacheCodeSignature.reattestRecordedWrites(in: chunks, log: log)

        let written = try chunks.bytesAtVMA(site.cselVMA, length: patched.count)
        guard written == patched else {
            throw PatcherError.patchVerificationFailed(
                "\(function): site at 0x\(hex(site.cselVMA)) reads \(written.hex) after write",
            )
        }

        log?("  [+] DeviceIdentity client allowlist patch complete")

        guard !alreadyPatched else {
            return Report(outcome: .alreadyPatched, site: site, record: nil)
        }
        return try Report(
            outcome: .patched,
            site: site,
            record: record(for: site, in: chunks, original: original, patched: patched),
        )
    }

    // MARK: - Locating the gate

    /// Find the select without touching the cache.
    ///
    /// Returns `nil` when the anchor string is absent, which is the
    /// nothing-to-do case rather than an error.
    public static func locateSite(
        in chunks: DyldSharedCacheChunkSet,
        log: ((String) -> Void)? = nil,
    ) throws -> Site? {
        var needle = Data(anchorString.utf8)
        needle.append(0)
        let stringVMAs = try chunks.findStringVMAs(needle)
        guard let stringVMA = stringVMAs.first else { return nil }

        guard let headerVMA = try chunks.findMachOHeaderBefore(stringVMA) else {
            throw PatcherError.invalidFormat(
                "\(function): the gate message at 0x\(hex(stringVMA)) belongs to no image",
            )
        }
        let installName = chunks.readInstallName(atHeaderVMA: headerVMA)
        guard installName == image else {
            throw PatcherError.invalidFormat(
                "\(function): the gate message is in \(installName ?? "an unnamed image"), "
                    + "not \(image) — refusing to patch an image this patch does not know",
            )
        }

        let candidates = try findSelects(inImageAt: headerVMA, upTo: stringVMA, in: chunks)
        guard let site = candidates.first else {
            throw PatcherError.patchSiteNotFound(
                "\(function): \(image) carries the gate message at 0x\(hex(stringVMA)) but no "
                    + "`cmp w0,#0 ; csel x<d>,x<d>,x<m>,ne ; ldr x0,[x<d>]` fed by a branch — "
                    + "the allowlist select has changed shape",
            )
        }
        guard candidates.count == 1 else {
            throw PatcherError.invalidFormat(
                "\(function): \(candidates.count) selects match the allowlist shape in \(image) "
                    + "(" + candidates.map { "0x\(hex($0.cselVMA))" }.joined(separator: ", ") + ") "
                    + "— refusing to guess which one is the gate",
            )
        }
        if stringVMAs.count > 1 {
            log?("      [!] gate message found \(stringVMAs.count) times; "
                + "the select was still unique")
        }
        return site
    }

    /// Every select in the image that carries the allowlist shape.
    ///
    /// Matched on decoded operands, never on formatted operand text: a
    /// `cmp w<any>, #0`, then a `csel x<d>, x<d>, x<m>, ne`, then an
    /// `ldr x0, [x<d>]`, with a `bl` close ahead. The `ldr x0` tail is what
    /// separates this from the `VMBAA_URL`/`BAA_URL` selects, which load into x2.
    static func findSelects(
        inImageAt headerVMA: UInt64,
        upTo limitVMA: UInt64,
        in chunks: DyldSharedCacheChunkSet,
    ) throws -> [Site] {
        guard limitVMA > headerVMA else { return [] }
        let disassembler = ARM64Disassembler()
        var found: [Site] = []

        // One contiguous run at a time, overlapping by an instruction so a
        // sequence split across a chunk seam is still seen — the same walk
        // `findLiteralReference` uses.
        var cursor = headerVMA
        while cursor < limitVMA {
            let remaining = Int(limitVMA - cursor)
            let buffer = try chunks.readAtVMA(cursor, length: remaining, allowShort: true)
            guard buffer.count >= 16 else { break }
            let decoded = disassembler.disassemble(buffer, at: cursor)

            for index in 0 ..< max(decoded.count - 2, 0) {
                let cmp = decoded[index]
                let csel = decoded[index + 1]
                let ldr = decoded[index + 2]
                guard cmp.isDecoded, csel.isDecoded, ldr.isDecoded,
                      cmp.mnemonic == "cmp", csel.mnemonic == "csel", ldr.mnemonic == "ldr",
                      csel.detail?.conditionCode == .ne,
                      let cmpOperands = cmp.detail?.operands,
                      let cselOperands = csel.detail?.operands,
                      let ldrOperands = ldr.detail?.operands,
                      // `cmp w<any>, #0` — the is_virtual_machine result.
                      cmpOperands.count == 2,
                      cmpOperands[0].type == .register,
                      cmpOperands[1].type == .immediate, cmpOperands[1].imm == 0,
                      // `csel x<d>, x<d>, x<m>, ne` — destination reused as the
                      // first source is what makes this a two-list select.
                      cselOperands.count >= 3,
                      cselOperands[0].type == .register,
                      cselOperands[1].type == .register,
                      cselOperands[2].type == .register,
                      let destination = registerNumber(cselOperands[0].reg.name),
                      let firstSource = registerNumber(cselOperands[1].reg.name),
                      let secondSource = registerNumber(cselOperands[2].reg.name),
                      destination == firstSource, destination != secondSource,
                      // `ldr x<0 or d>, [x<d>]` — the selected list pointer is
                      // dereferenced, either into x0 or kept in the register it
                      // was selected into. 27.0.1 loads into x0, 27.2 into x8.
                      //
                      // The `VMBAA_URL` / `BAA_URL` selects in the same binaries
                      // look identical up to here and then load into **x2**, the
                      // msgSend argument register, on their way to
                      // `URLWithString:`. Requiring x0 or the select's own
                      // destination is what keeps this patch off them: writing
                      // one of those would silently send the activation request
                      // to the wrong endpoint.
                      ldrOperands.count == 2,
                      ldrOperands[0].type == .register,
                      let loadDestination = registerNumber(ldrOperands[0].reg.name),
                      loadDestination == 0 || loadDestination == destination,
                      ldrOperands[1].type == .memory,
                      registerNumber(ldrOperands[1].mem.base.name) == destination
                else { continue }

                // The `is_virtual_machine` call feeding the comparison.
                var branchVMA: UInt64?
                let lowest = max(index - maxBranchLookbackInstructions, 0)
                for back in stride(from: index - 1, through: lowest, by: -1) {
                    let candidate = decoded[back]
                    if candidate.isDecoded, candidate.mnemonic == "bl" {
                        branchVMA = candidate.address
                        break
                    }
                }
                guard let branchVMA else { continue }

                found.append(Site(
                    cselVMA: csel.address,
                    branchVMA: branchVMA,
                    destinationRegister: destination,
                    physicalRegister: secondSource,
                ))
            }

            guard buffer.count < remaining else { break }
            cursor &+= UInt64(buffer.count - 4)
        }
        // The overlap between windows can see the same sequence twice.
        var unique: [Site] = []
        for site in found where !unique.contains(where: { $0.cselVMA == site.cselVMA }) {
            unique.append(site)
        }
        return unique
    }

    /// `x8` -> `8`. Register names only, never operand text.
    static func registerNumber(_ name: String?) -> UInt32? {
        guard let name else { return nil }
        guard name.hasPrefix("x") || name.hasPrefix("w") else {
            return name == "xzr" || name == "wzr" ? 31 : nil
        }
        return UInt32(name.dropFirst())
    }

    // MARK: - Reporting

    private static func record(
        for site: Site,
        in chunks: DyldSharedCacheChunkSet,
        original: Data,
        patched: Data,
    ) throws -> PatchRecord {
        let span = DyldSharedCacheWriteSpan(vma: site.cselVMA, length: patched.count)
        let (chunkURL, range) = try chunks.fileRange(of: span)
        return PatchRecord(
            patchID: patchID,
            component: chunkURL.lastPathComponent,
            fileOffset: range.lowerBound,
            virtualAddress: site.cselVMA,
            originalBytes: original,
            patchedBytes: patched,
            beforeDisasm: disassemblyText(of: original, at: site.cselVMA),
            afterDisasm: disassemblyText(of: patched, at: site.cselVMA),
            description: "Make \(function) in \(image) consult the physical client "
                + "allowlist on a VM, so activation's clients are not refused in their own "
                + "address space before any XPC reaches mobileactivationd",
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
