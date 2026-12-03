# Strong identity: the guest↔host identity channel

How an iOS guest reaches the host's `DeviceIdentity` framework through
Virtualization's strong-identity device, what the wire protocol is, and what
still blocks Apple Account sign-in.

Measured 2026-12-02 on `standard272` (iPhone17,3 guest, iOS 27.2 24B119,
cloudOS 27.2, rootful JB) against host macOS 26.6.

## Result

**An iOS guest can talk to the host identity service, and the host answers.
Nothing platform-gates it to macOS guests.** The host processed a
`CopyVMHostCertificateRequest` from an unprivileged guest binary and replied
with a plist. Host log:

```
(DeviceIdentity) Host connection (vphone-probe): CopyVMHostCertificateRequest
(DeviceIdentity) Error occurred processing request: com.apple.MobileActivation.ErrorDomain Code=-2
```

The reply reached the guest as XML:
`<key>Error</key><string>Missing or invalid required option: BIKData</string>`

That is a missing-parameter error, not a refusal of the guest.

## Host side

`VZMacPlatformConfiguration` has private `_setStrongIdentityEnabled:` and
`_setFairPlayEnabled:`. With strong identity on, Virtualization issues the
sandbox extension `com.apple.virtualization.extension.strong-identity`
(`com.apple.Virtualization.VirtualMachine.sb`) and spawns
`AppleVirtualPlatform.Identity.Virtio.vzplugin`.

That plugin's message handler
(`AppleVirtualPlatformIdentityDeviceMessageHandler.mm`) switches on
`messageType`; type 2 is an *unstructured* message carrying an inner
subsystem. It dispatches through a table of 8 entries, of which only two are
populated:

| Inner subsystem | Handler |
| --- | --- |
| 6 | `DeviceIdentityProcessVMRequest(NSData *xmlPlist)` |
| 7 | `IDSProcessVMRequest(NSData *xmlPlist)` |

The plugin forwards the guest's plist to the host framework unmodified. It
never inspects the guest's OS.

## Guest side

The guest kernel carries the whole transport: `AppleVirtualPlatformIdentity`
`VirtioMessenger` (virtio `0x1a0c106b`), `IdentityService` and
`IdentityUserClient` are present and matched in both `vphone600` and
`vresearch101` kernelcaches.

What customer iOS does **not** ship is the userland framework.
`mobileactivationd` and `DeviceIdentity` soft-link
`/AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework`, which does
not exist on a release image, so their VM code paths are dead. Reusing Apple's
macOS build is not viable: both `ipsw dyld extract` and Apple's own
`/usr/lib/dsc_extractor.bundle` emit the dylib with fixups pre-applied and no
`LC_DYLD_INFO`/`LC_DYLD_CHAINED_FIXUPS`, so dyld refuses it.

Talking to the user client directly works instead.

## Wire protocol

`TransportHeader` is the first 32 bytes of the message, little-endian. Field
names are from the kernel's own assert strings
(`AppleVirtualPlatformProtocolMessage.cpp`).

| Offset | Field |
| --- | --- |
| 0x00 | `_version` |
| 0x04 | `_subsystem` |
| 0x08 | `_messageType` |
| 0x0c | `_transportLen` |
| 0x10 | `_messageLen` |
| 0x14 | `_bufferLen` |
| 0x18 | segment count |
| 0x1c | segment array offset |

`transportHeaderIsValid` enforces:

```
expectedVersion = (_messageType == 1 && _subsystem == 4) ? 1 : 2
require _version == expectedVersion
require _transportLen == 32 + _messageLen + _bufferLen      // os_add_overflow checked
```

The decoder then places the fixed message at `buf + 32`, the segment
descriptor array at `buf + 32 + segArrayOff`, and the segment data at
`buf + 32 + _messageLen`. Each descriptor is 16 bytes, `{u64 iov_base; u64
iov_len}`; `iov_base` is filled in by the decoder, and the segment lengths
must consume `_bufferLen` exactly or decode fails.

### Subsystems

| `_subsystem` | Meaning |
| --- | --- |
| 3 | `kAppleVirtualPlatformMessageSubsystemUserClient` — local to the kernel, reached with selector 0. Only `messageType` 1 exists, `_messageLen` must be 1, and it replies `_messageLen` 2. Never reaches the host. |
| 4 | Guest→host channel, reached with selector 1, `messageType` 2 (unstructured). Carries the inner subsystem. |

### User client

`AppleVirtualPlatformIdentityService` publishes
`AppleVirtualPlatformIdentityUserClient`. `IOServiceOpen` succeeds unentitled.
`externalMethod` tail-calls `dispatchExternalMethod` with a two-entry
`IOExternalMethodDispatch2022` array; both entries accept variable-size
structure input and output.

Entitlements are enforced in two separate places, which is easy to miss:

- The dispatch table gates **selector 0** on
  `com.apple.private.AppleVirtualPlatformIdentity`. Selector 1 has no table
  entitlement.
- The handler *additionally* checks `requiredEntitlements[subsystem]`
  (`AppleVirtualPlatformIdentityUserClient.cpp:75`), indexed by the **inner**
  subsystem. Inner subsystem 6 requires `com.apple.mobileactivationd.spi`;
  inner subsystem 7 requires `com.apple.private.ids.vm`. These are the same
  entitlements the real clients carry.

So selector 1 is not actually open to any caller.

## Reaching the host from a guest binary

Build arm64e against the iPhoneOS SDK, sign ad hoc with
`com.apple.private.AppleVirtualPlatformIdentity`,
`com.apple.private.AppleVirtualPlatformIdentity.GuestToHost`,
`com.apple.private.AppleVirtualPlatformHostInfo`,
`com.apple.mobileactivationd.spi` and `com.apple.private.ids.vm`. AMFI on a
rootful JB guest honours ad hoc entitlements.

Then `IOConnectCallStructMethod(conn, 1, msg, len, out, &outLen)` with:

```
header  = { version 2, subsystem 4, messageType 2,
            transportLen 0x20 + 20 + xmlLen,
            messageLen 20, bufferLen xmlLen,
            segCount 1, segArrayOff 4 }
buf+0x20: u32 innerSubsystem = 6
buf+0x24: u64 iov_base = 0
buf+0x2c: u64 iov_len  = xmlLen
buf+0x34: the XML plist
```

The body is an XML property list (`NSPropertyListSerialization` format 100),
matching `libavp_send_host_message` in `mobileactivationd`, which adds a
`HostProcessName` key before sending. The reply arrives in the output buffer
as the same 32-byte header followed by an XML plist.

The two operations `mobileactivationd` uses are
`CopyVMHostCertificateRequest`, whose reply carries `Value` → `RKCertification`,
and a host-key signature request keyed on `BIKData`.

## What still blocks sign-in

`Value` in `CopyVMHostCertificateRequest` is the output of
`AppleVirtualPlatformGuestCopyStrongIdentityData`, and it must contain
`BIKData`. That data derives from the host key, and on this guest the host key
is not present: `GuestHasHostKey()` reads the `HostKey` property of
`AppleVirtualPlatformARMPE` and it is absent. The kernel never publishes that
property on either platform — on macOS guests it is written by guest userland
(`AppleVirtualPlatformSystemService.xpc`, `lockWithHostKeyData:signature:reply:`).

Separately, a baseline sign-in attempt on this guest fails with
"Verification Failed". `akd` reaches Apple over SRP and runs
`SignAndAttestation`, but `featureaccessd` shows no attestation material is
available:

```
Failed to copy activation record.
Legacy BAA signer failed: This platform is not supported for legacy BAA signing
AuthKit BAA signer failed: No attestation headers were added by AuthKit
Both AuthKit and legacy BAA signers failed
```

The guest is hacktivated and has no activation record, so there is no BAA
certificate to sign with. Supplying `BIKData` and obtaining `RKCertification`
is the next step; whether Apple will issue an activation for a VM that claims
an iPhone identity while its attestation chains to a Mac host's SEP is
untested and is the open question.

## Reproducing

`vm config` does not expose strong identity. It is currently set
unconditionally in `VPhoneVirtualMachine.makeConfiguration`, so every machine
on a bundle built from that tree gets it. Gating it behind a per-machine
option is unfinished.

## Host key provisioning

The guest's identity stack is inert without a host key. `GuestHasHostKey()`
reads the `HostKey` property of `AppleVirtualPlatformARMPE`, and on a vphone
machine that property never appears, so every identity operation returns empty.

The kernel never publishes `HostKey` on either platform — the string does not
occur in the iOS kernelcache or in macOS's `BootKernelExtensions.kc`. It is
written by guest userland, which iOS does not ship.

### Where the host key comes from

Minting runs over the mach service
`com.apple.AppleVirtualPlatform.SystemService` (`ServiceType = System`, present
and running on a stock Mac). The host's own nested error spells the sequence
out:

```
Failed to get current host key.
 └─ Failed to lock new HostKey.
     └─ Failed to get nonce.
         └─ connection to service named com.apple.AppleVirtualPlatform.SystemService
```

so it is: get a locking nonce, lock a new host key, then read the current one.
`AppleVirtualPlatformSystemService.xpc` exposes exactly that —
`getLockingNonceWithReply:`, `lockWithHostKeyData:signature:reply:`,
`[hostKey verifyData:nonce signature:signature error:]`.

The connection is refused for an ordinary process. `vphone-vm` reaches it once
its entitlements include `com.apple.private.AppleVirtualPlatformIdentity`;
without that the call fails with `NSCocoaErrorDomain 4097`.

With the entitlement, minting works:

```
[[AppleVirtualPlatformHostKeyData alloc] initWithMaxDataSize:4096
                                                      chipID:0xFE01
                                                        ecid:<guest ECID>
                                                       error:&err]
→ currentHostKey      ok
→ dataRepresentation  475 bytes
```

`AppleVirtualPlatformHostKeyData` carries `initWithMaxDataSize:chipID:ecid:error:`,
`initWithDataRepresentation:maxDataSize:chipID:ecid:updatedDataRepresentation:error:`,
`currentHostKey` and `dataRepresentation`; `AppleVirtualPlatformHostKey` carries
`initWithError:`, `initWithDataRepresentation:error:`,
`dataRepresentationWithError:`, `hostKey` and `uniqueDeviceIdentifier`. The key
is bound to a specific guest by chip ID and ECID.

### How the host plugin obtains it

`-[AppleVirtualPlatformHostKey initWithDataRepresentation:error:]` has exactly
one caller in the plugin: the message dispatcher's case 3, that is
`setGuestIdentity`.

```c
data = [NSData initWithBytes:*(u64 *)(req + 12) length:*(u64 *)(req + 20)];
if ([data length])
    self->_hostKey = [[AppleVirtualPlatformHostKey alloc]
                         initWithDataRepresentation:data error:0];
```

The buffer of the type 3 message *is* the host key data. A guest that has a
`HostKey` property echoes it back to the host, and that is how the plugin comes
to hold `_hostKey`. Until it does, type 3 fails at
`AppleVirtualPlatformHostKey.mm:92` and the handler logs
`Ignoring unsupported message (subsystem 4 messageType 3)`, which is misleading:
the type is handled, it just has no key.

### Open problem

Sending our own minted 475-byte representation as the type 3 buffer is accepted
and routed, but the plugin still ends with `_hostKey` nil at
`AppleVirtualPlatformIdentityUtils.mm:329`. That function rebuilds the key from
the blob with `SecKeyCreateWithData` over
`kSecAttrTokenIDSecureEnclave` / `kSecAttrTokenOID` and
`kSecUseSystemKeychainAlways`, then `AppleVirtualPlatformValidateKey`.

The same blob reconstructs correctly inside `vphone-vm`, so the wire format is
right and the obstacle is access to, or binding of, the Secure Enclave key
itself: either the minted key belongs to the minting process, or the plugin
cannot reach that system keychain item (access group `avp-host-identities`).
Deciding between those is the next step.

### Notes

Reading the host side needs unredacted logging. `log config --mode
private_data:on` is rejected on macOS 26; write
`/Library/Preferences/Logging/com.apple.system.logging.plist` with
`Enable-Logging` and `Enable-Private-Data` and `killall -9 logd` instead, which
is what rpc-project's `set_unredacted_logs` does for a device. Killing `logd`
silences any process that was already running, so the VM has to be restarted
before its plugin logs again.

A guest probe signed with entitlements gets a restricted filesystem view:
`fopen` on a path under `/var/root` returns `ENOENT` as root even though the
file is there. Pass payloads as hex arguments instead.

## The working sequence

Two representations of a host key exist and they are not interchangeable.
`AppleVirtualPlatformHostKeyData.dataRepresentation` is 475 bytes and wraps the
chip ID and ECID; the plugin does not accept it. What
`-[AppleVirtualPlatformHostKey initWithDataRepresentation:error:]` wants is the
324-byte form, which is what both `AppleVirtualPlatformHostKeyDataCreate` and
`-[AppleVirtualPlatformHostKey dataRepresentationWithError:]` return.

With the 324-byte blob, three transactions on one user client connection
produce the full activation material. The order matters: the first establishes
the plugin's `_hostKey` for the session, and the other two fail without it.

```
1  setGuestIdentity
   subsystem 4, type 3, messageLen 28, segArrayOff 12, numBuffers 1
   message { u32 chipID = 0xFE01 @0; u64 ecid @4; u64 iov_base @12; u64 iov_len @20 }
   buffer  324-byte host key representation
   reply   20-byte guest UDID

2  strong identity data
   subsystem 4, type 4, messageLen 17, segArrayOff 1, numBuffers 1
   message byte 0 = 1 (refresh; 0 reads the cache and comes back empty)
   reply   binary plist: LeafCertificate, IntermediateCertificate,
           ProductVersion, HostKey, BuildVersion

3  host certificate
   subsystem 4, type 2, messageLen 20, segArrayOff 4, numBuffers 1
   message { u32 innerSubsystem = 6 @0; u64 iov_base @4; u64 iov_len @12 }
   buffer  XML plist { Command = CopyVMHostCertificateRequest;
                       Value = <the plist from step 2>; HostProcessName = ... }
   reply   XML plist { Value = { RKCertification = <2282 bytes> } }
```

The leaf certificate is issued by `Basic Attestation User Sub CA1` under
`Basic Attestation User Root CA`, carries `OU = BAA Certification`, and its
common name is the guest UDID returned by step 1. `RKCertification` is the value
`vm_copy_host_certificate` in `mobileactivationd` reads out of
`reply["Value"]["RKCertification"]`.

So the material a guest needs for BAA attestation is reachable, and the
"Both AuthKit and legacy BAA signers failed" path that defeats sign-in is
failing for want of exactly this.

## What is still missing

Nothing in the system uses any of it. `akd`, `mobileactivationd` and AuthKit
reach this material through
`AppleVirtualPlatformGuestCopyStrongIdentityData` in the AppleInternal
framework, which a release iOS image does not carry, so their VM paths are
dead code. `GuestHasHostKey()` also still answers false for them, because the
`HostKey` property on the platform expert is never written.

Closing that gap means a guest shim at the AppleInternal path exporting the
seven functions and four option constants over the protocol above. The protocol
is fully known; what is unsettled is how the shim should obtain the 324-byte
host key blob, which today is minted on the host by `vphone-vm` and handed over
by hand. Publishing it as the platform expert's `HostKey` property would match
what the guest side expects to find.

## vmbaa 400 — where `scrtAttestation` comes from (2026-12-02)

Apple rejects our `humb.apple.com/humbug/vmbaa` POST with
`123 (29:ECC signature verification failed: input data incorrect.)`.
Reversing `usr/libexec/mobileactivationd` (iPhone17,3 27.0.1 24A446; symbols
intact) pins down what is actually signed and which branch we are on.

`create_baa_info` (`0x100316658`):

- `RKPropertiesSignature = SecKeyCreateSignature(a1,
  kSecKeyAlgorithmECDSASignatureMessageX962SHA256, <RKProperties bytes>)`
  — ECDSA P-256 over the serialized `RKProperties`, signed with the reference
  key passed in as `a1`. That matches the observed 70-72 byte DER.
- `scrtAttestation` is **not** a hardware probe. It is read out of the options
  dictionary and selects which system key is attested:
  - `1` -> `security_copy_system_key(0)` only, then
    `security_create_system_key_attestation(a1, 0, ...)` — type 0 = **SIK**
    (hence the 97-byte P-384 `SIKPub`).
  - `0` -> additionally `security_copy_system_key(2)`, attestation type 2 =
    **UIK**.
  - `ClientDirectAttestationCertificate` present -> attestation type 7.

`issueDCRT_block_invoke` (`0x1002f4978`) computes it as:

```c
is_legacy = security_committed_uik_is_legacy(&err);
v100 = platform_supports_activation() ^ 1 | is_legacy;   // -> scrtAttestation
```

Both terms were measured on the live guest and both are **false**:

- `platform_supports_activation()` (`0x1002ec47c`) is literally
  `!os_variant_is_darwinos("com.apple.mobileactivationd")`. A dlsym probe built
  with `xcrun --sdk iphoneos clang -arch arm64e` and run on the guest returns
  `os_variant_is_darwinos = 0` (host Mac also 0), so this term is 0. The
  "research kernel marks us darwinOS" theory is **disproven**.
- `security_committed_uik_is_legacy` (`0x100321948`) is only a
  `fileExistsAtPath:` on
  `<systemgroup.com.apple.mobileactivationd>/Library/uik/uik.pem`. Scanning the
  real root (`/rootfs/private/var/containers/Shared/SystemGroup/*`, 31
  containers; the jbroot view shows only 3) finds the two mobileactivationd
  group containers hold `Library/Caches` and `Library/Preferences` only — no
  `uik` directory, no `uik.pem`. So this term is 0 too.

So `issueDCRT` would compute `scrtAttestation = 0`, yet the captured payload
carries `scrtAttestation = 1`. **The request we are capturing therefore does not
originate in `issueDCRT`**; it comes through
`-[MobileActivationDaemon copyAttestationDictionaryWithCompletionBlock:options:completion:]`
(`0x100330420`) or `issueClientCertificateWithReferenceKey`, both of which take
the flag straight from the **XPC caller's options dictionary**. `akd` does not
contain the string at all; the only DSC hit is
`dyld_shared_cache_arm64e.38`, image not yet attributed.

Next: attach debugserver to `mobileactivationd`, break on
`copyAttestationDictionaryWithCompletionBlock:options:completion:` and on
`create_baa_info`, and read the options dictionary to see which client sets
`scrtAttestation=1` and with which reference key — rather than inferring it.

### Dead ends closed today

- **OpenSEP/OpenAVB research seed.** `Research/Firmware/opensep_sep_rom.md`
  states the `0xdeadbeef` seed is not identity material and that the
  per-machine secret lives in SEPOS `SEPStorage`, "which neither ROM touches".
  Implementing the seed in either ROM would not affect this signature.
- **darwinOS variant bit** — measured 0 on the guest, see above.
- **Tooling note.** BSD `grep` silently returns nothing on these Mach-O/DSC
  files (NUL bytes); it produced false negatives for every field name. Use
  `strings -a | grep` instead. Several earlier "not present" conclusions in
  this session were wrong for this reason.

### `scrtAttestation=1` is set because we are a VM (not a fallback bug)

The contradiction above is resolved: the flag does not come from `issueDCRT` at
all. `ipsw dyld str` attributes the string to **`DeviceIdentity`**, and
`DeviceIdentityCopyAttestationDictionary` (`0x22c4f6ab8` in the 27.0.1 arm64e
DSC) sets it from `is_virtual_machine()` alone:

```asm
0x22c4f6c80  BL   _is_virtual_machine
0x22c4f6c84  CBZ  W0, loc_22C4F6CA4            ; non-VM: skip entirely
0x22c4f6c88  ADRL X8, _kMAOptionsBAASCRTAttestation
0x22c4f6c90  LDR  X3, [X8]                     ; key
0x22c4f6c94  ADRP X2, #0x2680D2FF8             ; value (observed as 1 at runtime)
0x22c4f6c9c  LDR  X0, [SP,#0x200+var_1C8]      ; options dict
0x22c4f6ca0  BL   0x230001DA0                  ; setObject:forKey:
```

The same function gates the whole VM path on `libavp_guest_has_host_key()`
right after its first `is_virtual_machine()` check, and the image also exports
`_vm_copy_host_certificate`.

**Consequence:** SIK (type 0) attestation *is* Apple's intended path for a VM,
so forcing `scrtAttestation=0` to get UIK attestation would be fighting the
design, not fixing it. The question is therefore not *which* key is attested
but why the SIK attestation this VM produces does not verify — i.e. what roots
a guest SIK on a VM, given that `VMHostIdentityCertificate` (genuine, host SEP)
travels in the same `RKProperties`.

That re-opens the SEP angle, but one layer above the boot ROM: SEPOS is Apple's
in both the OpenSEP and AVPSEPBooter cases, so the ROM is not the
differentiator for SIK derivation. Next question to settle is whether Apple's
VM design has the host vouch for the guest's SIK (a legitimate interop path we
have not implemented), or whether a guest SIK is only ever rooted in factory
provisioning the virtual SEP does not have.

GOT entries in a `ipsw dyld extract` image are unbound (`0xffff...ffff`), so the
boolean constant cannot be resolved statically from the extracted copy; the
value is known to be 1 from the captured payload.

### The SIK attestation is produced locally by the guest SEP — no host path

Settling whether a guest SIK can be host-vouched on a VM. In
`mobileactivationd`:

- `security_copy_system_key` (`0x100321a9c`) ends in
  `SecKeyCopySystemKey(a1, &err)`.
- `security_create_system_key_attestation` (`0x1003220bc`) does
  `SecKeySetParameter(key, kSecKeyParameterSETokenAttestationNonce, nonce)`
  then `SecKeyCreateAttestation(attestationKey, key, &err)`.

Counted occurrences of `libavp`, `is_virtual_machine` and `vm_copy_host` in
both functions: **zero**. The only VM-aware call in this area is
`vm_copy_host_certificate` (`DeviceIdentity` `0x22c4f3804`, called from
`create_baa_info`), which fetches `VMHostIdentityCertificate` over
`libavp_copy_strong_identity_data` + `libavp_send_host_message` — the part we
already serve successfully from the shim.

So on a VM the host supplies only the *host* certificate. The **SIK and its
attestation are generated entirely inside the guest by its SEP** through
SecKey/CryptoTokenKit (`SEToken` = Secure Element token). There is no interface
by which the host vouches for the guest's SIK.

**Conclusion.** Apple's `vmbaa` endpoint verifies a SIK attestation that must
chain to SEP attestation key material provisioned at manufacture. A virtual SEP
(OpenSEP ROM + Apple SEPOS, no factory provisioning) has none, which is
consistent with the server's `ECC signature verification failed: input data
incorrect`. No guest-side patch changes this: patching `scrtAttestation`, the
SEP boot ROM, or the shim changes *what we send*, not whether Apple's
verification succeeds. Making it succeed would require presenting attestation
material Apple provisioned — i.e. forging a hardware attestation — which is out
of scope for this project.

What does work and is worth keeping: the full host identity channel
(`setGuestIdentity`, strong identity, host certificate), `VMHostBAASigning`
`Error=0`, and genuine Image4 manifests. The remaining gap is hardware-rooted
and not reachable from software.

## Real activation never builds a BAA request (2026-12-02)

Driving the guest through Setup with `input.tap` (the "Unable to Activate"
screen's **Try Again**) while capturing `logs.syslog` shows activation failing
long before any `vmbaa` POST:

```
BEGIN [23]: ActivationFindMyIdentity
FRAMEWORK API: identityForPasscodeActivationUnlockWithContext:completion:
FindMyDeviceIdentityXPCService is not allowed to use this API.
Error ... Code=-25 "Client is not supported."
END [23]
BEGIN [24]: ActivationCreateSessionRequest
Error creating baa request : ... Code=-25 "Client is not supported."
```

`isSupportedDeviceIdentityClient` (`0x100339240`) keeps **two** allowlists and
picks between them with `is_virtual_machine()`:

| list | count | contents |
|---|---|---|
| `virtualDeviceSupportedList` | 20 | akd, apsd, fairplaydeviceidentityd, activateMacOS, activate, mobileactivation_unittest_runner, com.apple.Virtualization.AppleVirtualPlatformIdentity, identityservicesd, triald, triald_system, homeenergyd, Home, HomeUtilityServiceDemo, homeenergyutil, Home Services Demo, EnergyKitService, HomeEnergyWidgetsExtension, NanoHome, NanoHomeWidgetsExtension, Polaris |
| `physicalDeviceSupportedList` | 147 | includes `findmydeviced` **and `FindMyDeviceIdentityXPCService`** |
| `isSupportedActivationLockClient_supportedList` | 3 | findmydeviced, mobileactivation_unittest_runner, activateMacOS |

`FindMyDeviceIdentityXPCService` is in the physical list only, so on a VM the
FindMy identity step is refused and the BAA request is never created. The
earlier `vmbaa` 400 came from `akd` during sign-in while the guest was
hacktivated - it is a *later* stage than the one blocking us now.

### Patch site

```asm
0x100339290  BL    _is_virtual_machine
0x100339294  ADRL  X8, virtualDeviceSupportedList
0x10033929c  ADRL  X9, physicalDeviceSupportedList
0x1003392a4  CMP   W0, #0
0x1003392a8  CSEL  X8, X8, X9, NE
```

Forcing the physical list (`MOV X8, X9`) at that one `CSEL` is surgical: it
changes only which allowlist this gate consults and leaves every other
`is_virtual_machine()` use alone, including the one `vm_copy_host_certificate`
depends on. Addresses above are the iPhone17,3 27.0.1 (24A446) binary; the live
guest runs 27.2 (24B119) from an iPhone19,x IPSW, so the site must be located by
pattern (`BL is_virtual_machine` / two `ADRL` / `CMP W0,#0` / `CSEL`), not by
offset.

Note the guest is reachable through `vphone-launchpad-cli guest rpc <vm>
<method> '<json>'`; `input.tap`, `screen.screenshot`, `ui.describe` and
`logs.syslog` (a *live* capture - run it in the background and trigger the
action while it records) make the Setup flow fully drivable without touching
the VM window.

### The allowlist patch works - activation now reaches vmbaa

With `CSEL X8, X8, X9, NE` replaced by `MOV X8, X9` at the gate (guest 27.2
binary: gate at `0x100339a04`, CSEL at `0x100339a6c`, file offset `0x339a6c`,
`9a891108` -> `aa0903e8`), re-signed ad hoc with its original 2943-byte
entitlement blob:

- `Client is not supported` no longer appears anywhere in the log (was fatal).
- Setup advances `BuddyUpdateFinishedController => BuddyActivationFlow` ->
  `ActivationController`.
- `VMHostBAASigning Error=0`, `SecKeyCreateAttestation` runs, and the POST goes
  out: `https://humb.apple.com/humbug/vmbaa bodyLen=30034`.
- Apple still answers **`response_status=400`**, so
  `AuthKit BAA signer did not add x-apple-baa-sig header` and activation fails
  with `Code=-6`.

Locate the site by pattern, never by offset: two other
`BL is_virtual_machine` + `CSEL X8, X8, X9, NE` sequences exist in the same
binary (`issueClientCertificateWithReferenceKey_block_invoke_3` at `0x1002fa9e8`
and `baa_request_create_with_body` at `0x100320e30`) and both select
`VMBAA_URL` vs `BAA_URL`. Patching either would send the request to the wrong
endpoint.

### What the host actually signs (from the shim hook)

The shim's logging shows the host doing the vouching, in two subsystem-6 round
trips:

1. `Value = <32-byte digest>` + `Options.BIKData = <2782-byte strong identity>`
   -> reply `{RKSignature = <71 bytes>, RKCertification = <2280 bytes>}`
2. `Value = <2782-byte strong identity>` -> reply `{RKCertification = <2280 bytes>}`

and the POST then carries `RKPropertiesSignature = <71 bytes>` (the host's
`RKSignature`) and `VMHostIdentityCertificate = <2280 bytes>` (the host's
`RKCertification`), alongside a separate `RKCertification = <1512 bytes>`.

So `RKPropertiesSignature` is produced by the **host**, over a 32-byte digest
the guest computes, and Apple verifies it against the host certificate in the
same blob. That makes the digest/certificate pairing the thing to scrutinise:
the shim served both `CopyStrongIdentityData` calls from its **shared cache**
(`strong identity 2782 bytes (shared cache)`), and the shim's own comment notes
the host rebuilds that blob with different bytes on every refresh. If the
cached blob's certificate is not the one matching the key the host signs the
digest with, the server sees a signature that does not verify over the data
sent - which is exactly `ECC signature verification failed: input data
incorrect`. Next test: fetch two consecutive refreshes with `IgnoreCache` and
diff them to see whether the embedded certificate changes or only signature
bytes.

Full RKProperties as sent: SecurityDomain=1, scrtAttestation=1, SIKPub=97 B,
ChipID=65025, CACert=0, CertType=0, VMHostIdentityCertificate=2280,
UniqueChipID=-4457789549331050116, FWImage4Manifest/Image4Manifest=5668 each,
BoardId=144, AppID=com.apple.akd, SerialNumber=FK3XR2L9HG, Validity=525600,
OsBuildVersion=24B119, RKCertificationPub=65 B.

### The shim's strong-identity cache is NOT the problem

Two consecutive `AppleVirtualPlatformGuestCopyStrongIdentityData` calls with
`IgnoreCache` (probe `scratchpad/avp_probes/si.m`, run as an entitled binary on
the guest) return 2784 and 2783 bytes. The blob is a plist of
`{LeafCertificate, IntermediateCertificate, ProductVersion=26.6.1, HostKey,
BuildVersion=25G76}`. Comparing the two refreshes:

- `HostKey` is **byte-identical** between refreshes and identical to the
  installed `hostkey.bin` (`2f29454c5ca6…`).
- The leaf certificate's **public key is identical** (`da6da75bd19cc976…`).
- Only the certificate **serial** changes (`01A2381D8500` vs `01A2381D8D4C`);
  the size difference is ECDSA DER length variation in the issuer signature.
- Subject is `CN=4a09200aaf054ef7…, OU=BAA Certification, O=Apple Inc.` - the
  host is handing out genuine Apple-issued BAA leaf certificates, re-issued per
  refresh.

Since the public key is stable, a signature made with the current host key
verifies against a cached certificate, so serving `CopyStrongIdentityData` from
the shim's shared cache cannot produce the `input data incorrect` failure.
**Hypothesis eliminated** - alongside the stale `hostkey.bin`, the darwinOS
variant bit, legacy UIK, and the OpenSEP research seed.

### The payload is correct except for the SEP attestation (2026-12-02)

With the shim dumping the exact POST body (`vmbaa_body_<pid>.bin`) and every
host round trip (`avp_req_<pid>_<n>.plist` / `avp_reply_<pid>_<n>.plist` -
pid-qualified, because the sequence counters are per-process and otherwise
collide between `akd` and `mobileactivationd`), the 30038-byte body Apple
rejects was verified offline.

**`RKPropertiesSignature` is correct.** It verifies with OpenSSL over the exact
`RKProperties` bytes as sent, using `RKCertificationPub` from inside
`RKProperties`:

```
openssl dgst -sha256 -verify rkcertpub.pem \
  -signature RKPropertiesSignature.bin RKProperties.bin
Verified OK
```

and, as a control, fails against the host leaf certificate. So the earlier
guess that the host signs `RKPropertiesSignature` was **wrong**: pid 201
(`mobileactivationd`) only ever sends `CopyVMHostCertificateRequest` and
receives `RKCertification` back; it never asks the host to sign anything. The
32-byte-digest + `RKSignature` round trip seen earlier belongs to a different
process (`akd`, for the AuthKit BAA header), not to this signature.

**`VMHostIdentityCertificate` is genuine**: `OU=BAA Certification, O=Apple Inc.`,
re-issued per refresh with a stable public key.

**What is left is `RKCertification`** - the SEP attestation, 1512 bytes:

```
SEQUENCE
  INTEGER 2
  SEQUENCE
    OCTET STRING 32    FE02DECA90B4FD52...      (nonce / digest)
    OCTET STRING 65    04A684C478555068...      (P-256 point, NOT RKCertificationPub)
    OCTET STRING 16    C93B98B0B3EEAD60...      (IV)
    OCTET STRING 16    0EAB56B87085CECE...      (tag)
    OCTET STRING 1360  8875731 ...              (sealed attestation payload)
```

The 16+16 byte pair and the sealed 1360-byte body are an AEAD-wrapped blob the
guest's SEP produced via `SecKeyCreateAttestation`, so it cannot be verified
locally - and it is the only ECC-bearing element in the request not accounted
for. Everything else now verifies.

**Conclusion.** `ECC signature verification failed: input data incorrect` is
about the SEP attestation, not about how we assemble the request. The request
construction is sound; the attestation is produced by a virtual SEP whose
identity Apple never provisioned. That is consistent with every earlier
elimination and puts the remaining gap squarely in SEP provisioning rather than
anywhere in the host channel, the shim, or the activation client path.

### Apple's AVPSEPBooter panics on this machine, and would not help anyway

`vm config --seprom apple` on `standard272` (8192 MB, i.e. above the ~7.5 GiB
warm-boot threshold, so that quirk is not the cause). Apple's ROM gets much
further than a simple refusal:

```
AppleSEPBooter::_bootAction: Platform doesn't support SEPROM iBIC retrieval
AppleSEPBooter::_bootAction: SEP status: 1
AppleSEPBooter::_bootAction: SEP accepted Tz0
AppleSEPBooter::_bootAction: SEP status: 2
AppleSEPBooter::bootSEP: SEP booting
panic(cpu 0 ...): "SEP ROM boot panic.
  0xFFEEEEBBDDAAEEDD FF00000000000000 6D00000000000000 0463000200000000 ..."
  @SEPROMPanicBuffer.cpp:71
```

`FFEEEEBBDDAAEEDD` is the SEPROM panic-buffer magic; the words after it carry
status `0x6D` and `0x02006304`. The SEP ROM itself panics once it starts the
SEP firmware, which matches Apple's ROM enforcing Image4 trust where OpenSEP
does not (`OPEN_SECURE_ROM_ENFORCE_IMAGE_TRUST` is unset in its build, so it
logs the chain result and continues).

**Even a successful boot would not have fixed the attestation.** Per
`Research/Firmware/opensep_sep_rom.md`, the per-machine secret SEPOS uses lives
in `SEPStorage`, "which neither ROM touches", and SEPOS itself is Apple's in
both configurations. Swapping the boot ROM therefore cannot change the identity
the SIK attestation is rooted in. Reverted to OpenSEP; `SEPStorage` was backed
up before the switch and the machine boots normally again.

## CORRECTION: OpenSEP's 0xdeadbeef seed reaches Apple (2026-12-02)

Earlier in this session the OpenSEP research seed was dismissed as a dead end,
on the strength of `Research/Firmware/opensep_sep_rom.md` saying the seed is not
identity material and that the per-machine secret lives in `SEPStorage`, "which
neither ROM touches". **That dismissal was wrong.** The seed does not stay
inside the SEP.

Parsing the `Image4Manifest` actually sent in the rejected vmbaa body
(`ipsw img4 im4m info`):

```
Security Properties:
  CPRO (CertificateProductionStatus): true
  CSEC (CertificateSecurityMode):     true
  srvn (SecurityRevisionNumber): 127f1bf8d663d0d7900083eb935269989590a97a
  snon (SecurityNonce):          efbeaddeefbeaddeefbeaddeefbeaddeefbeadde
  BNCH (BootNonceHash): 321540f7ad129c00228bcd541a85fbe1c261467ee351b67d07a2c30f83df054e
```

`snon` is `efbeadde` five times - little-endian `0xDEADBEEF` x5, i.e. exactly
OpenSEP's `sep_fill_research_seed_pattern` (`src/protocol/protocol.c`, answering
seed opcodes `0x03`/`0x04`, `0x21`/`0x22`). A genuine SEP produces a random
per-boot security nonce here. Ours is a fixed constant, identical on every
vphone machine.

The same manifest also shows what the machine claims to be:

```
prtp (ApProductType): ComputeModule14,2
tagt (ApTarget):      VRESEARCH101AP
tatp (ApTargetType):  vresearch101
ostp:                 Darwin Cloud
love (ApOSLongVersion): 24.2.115.0.0,0     apmv: 27.2
CHIP: 65025   BORD: 144   SDOM: 1   CEPO: 1
```

so the device presents as a Darwin Cloud compute module while `RKProperties`
carries an iPhone-style `SerialNumber`.

### Why this matters

This is a concrete, fixable defect on our side rather than a provisioning wall,
and it is the first candidate found that is both (a) visibly non-genuine in the
data Apple receives and (b) implementable in OpenSEP without any Apple key
material: generate a real random per-machine security nonce and persist it,
instead of returning a constant. That is implementing functionality the ROM is
meant to provide, not forging an attestation.

Open questions before changing OpenSEP:
- The manifest carrying `snon=deadbeef...` was signed by Apple at restore (TSS
  accepted it), so the signature is valid over the constant. Establish whether
  the BAA path compares the SEP's live nonce against `snon`, or whether the
  attestation's key derivation consumes the seed.
- Whether `manifest-boot-digest_rehash` (in every preset, including `minimal`)
  leaves the IM4M signature valid over the digests actually shipped.
- Whether `ApProductType: ComputeModule14,2` / `ostp: Darwin Cloud` is itself
  disqualifying for an Apple Account activation.

### Preset composition (for picking a cleaner test machine)

`standard` applies 202 patches, including ~30 `kernel-boot-*`, seven `txm-*`
(`trustcache_bypass`, `selector24_bypass`, `developer_mode_bypass`, `sel42_29`,
`get_task_allow`, `executable_remap`, `debugger_entitlement`) and
`sep-boot-vresearch101_sepd_dispatch`. `minimal` applies 28 and still includes
`kernel-boot-vresearch101_kext_mix`, `manifest-boot-digest_rehash`,
`sep-boot-vresearch101_sepd_dispatch` and
`sptm-boot-secondary_cpu_throttle_tunable`. Note `kext_mix` **relinks** the
kernelcache with `kmutil`, so no preset currently boots a stock-measured kernel.
`minimal272` is on the `minimal` preset with no blocked patches.

### The OpenSEP seed patch works, verified against Apple's TSS

Built the patched ROM (`brew install llvm lld`, then
`make LLVM_PREFIX=/opt/homebrew/opt/llvm/bin PLATFORM=vresearch1
build/OpenSEP.bin`): 147624 bytes,
`bdd12a20a0341c891fc4e071c56e530091a0af619921df470dd452e7f871c081`.

**Non-breaking.** `minimal272` boots normally on it. `shared_image_policy.c`
returns early when `properties[206] == 0`, which our SEP image has, so the
seed comparison never runs. The seed reaches the outside world only through
restore-time personalisation.

**Verified end to end.** With the patched ROM, DFU + `restore --get-shsh`:

```
Getting SepNonce in dfu mode...
35 21 42 03 e4 78 e6 53 52 bb 9f 32 89 11 11 f8 68 0a 67 af
Received SHSH blobs
```

and the derivation is exactly what the patch computes:

```
SHA256(ECID_LE || chipID_LE)[0:20] = 35214203e478e65352bb9f32891111f8680a67af
SepNonce reported by the SEP        = 35214203e478e65352bb9f32891111f8680a67af
```

The ticket Apple returned carries it:

```
snon (SecurityNonce): 35214203e478e65352bb9f32891111f8680a67af   (was efbeadde x5)
ECID: 17379327865090475350   CHIP: 65025   CPRO: true   CSEC: true
```

So Apple's TSS accepts a machine-specific nonce, and the shared `0xdeadbeef`
constant no longer appears in anything we send. Whether this changes the vmbaa
result is a separate question - the machine must be restored against this
personalisation before activation can be retried.

Useful detail: `fw prepare` needs **both** `--iphone-source` and
`--cloudos-source` when run non-interactively; cloudOS 24B115 is
`~/.vphone/ipsws/b89f64746b914cd641d7d6906c21fbd3a1e932953d7e09ac-*.ipsw`.
`--get-shsh` needs a prepared restore tree, which template-cloned machines lack.

### There are TWO activation gates, not one

The allowlist patch alone is not enough. `mobileactivationd` has a second,
separate gate with its own list:

| gate | list | VM/physical split | contains `FindMyDeviceIdentityXPCService` |
|---|---|---|---|
| `isSupportedDeviceIdentityClient` | 20 (virtual) / 147 (physical) | yes | physical only |
| `isSupportedActivationLockClient` | 3: `findmydeviced`, `mobileactivation_unittest_runner`, `activateMacOS` | **no** | **no** |

Activation calls `identityForPasscodeActivationUnlockWithContext:` - an
*activation unlock* API - which goes through the second gate, so patching only
the first still yields:

```
FindMyDeviceIdentityXPCService is not allowed to use this API.
Error creating baa request : ...Code=-25
```

Second site (guest 27.2 binary, `_isSupportedActivationLockClient` at
`0x100339d8c`):

```asm
0x100339de0  BL   _objc_msgSend$containsObject_
0x100339de4  TBZ  W0, #0, <fail>      ; file offset 0x339de4, 36000280
0x100339de8  MOV  X21, #0
0x100339dec  MOV  W22, #1             ; success path
```

`scratchpad/patch_mad.sh` applies both, each located by a unique byte pattern
(`80020036 150080d2 36008052` here; `1f000071 0811899a 000140f9` for the
first), replacing the `TBZ` with `d503201f` (nop). 8 bytes changed in total.

**Confirmed working:** after the second patch the
`FindMyDeviceIdentityXPCService` rejection is gone; the only remaining
`Client is not supported` entries name `accessoryd` asking for `mfi-baa4`
certificates, which is unrelated background noise.

Always patch from the pristine `mobileactivationd.prepatch`: re-running the
patcher against an already-patched binary fails the pattern match.

**Still open on the rebuilt machine:** the shim does not load there
(`identity service not found`, `setGuestIdentity failed kr=0xe00002c0`,
`VMHostBAASigning Error=-1`, `Error getting signature from host`), so no vmbaa
POST is produced, and `standard272` with the same shim binary works. Minting a
fresh host key for the new ECID did not change it. Root cause not yet found.

### The gate exists TWICE - the one that fires is in the dyld cache

Patching both gates in `mobileactivationd` and verifying them on disk still
left activation failing with
`FindMyDeviceIdentityXPCService is not allowed to use this API`, with
`mobileactivationd` confirmed running from the patched
`/usr/libexec/mobileactivationd` (pid 203, `processes.list`).

The reason: **`DeviceIdentity` carries its own copy of the same check**, and it
runs **client side**, inside the calling process, before any XPC reaches the
daemon. `ipsw dyld str <dsc> "is not allowed to use this API"` attributes the
message to `image=DeviceIdentity`, and the function is byte-for-byte the same
shape as the daemon's:

```asm
0x22c4ea79c  BL   _is_virtual_machine
0x22c4ea7a0  ADRL X8, _isSupportedDeviceIdentityClient.virtualDeviceSupportedList
0x22c4ea7a8  ADRL X9, _isSupportedDeviceIdentityClient.physicalDeviceSupportedList
0x22c4ea7b0  CMP  W0, #0
0x22c4ea7b4  CSEL X8, X8, X9, NE        <- same patch: mov x8, x9
0x22c4ea7cc  TBZ  W0, #0, <fail>
```

So the daemon-side patches are necessary but not sufficient: any client that is
not in the 20-entry virtual list is refused *in its own address space*, which
is why `akd` (present in both lists) could reach `vmbaa` on `standard272` while
`FindMyDeviceIdentityXPCService` (physical list only) never could.

Fixing it means patching `DeviceIdentity` inside the guest's dyld shared cache.
The project already ships DSC patches of this kind (`dyld-exp-*` identifiers in
the presets), so this belongs there as a declared patch rather than another
hand-edit. The byte pattern is the same one `scratchpad/patch_mad.sh` uses
(`7100001f 9a891108` followed by the `ldr x0` tail), so the site can be located
the same way.

### Process notes that cost real time here

- `umount -f` on a guest volume **discards unsynced writes**: an entire
  instrumentation install silently reverted while appearing to have succeeded.
  Always `sync`, pause, then plain `umount`.
- Re-adding the AVP entitlements to a `.prepatch` copy taken from an
  already-instrumented machine yields
  `AMFIUnserializeXML: duplicate dictionary key`; `codesign` then fails and
  `set -e` aborts the installer with no visible error unless its full output is
  read. `install_instrumentation.sh` now adds them only when missing.
- `scratchpad/verify_patches.sh <vm>` reports whether both gate patches are
  actually present on a stopped machine's disk. Use it after every install:
  twice in this session a patch was believed applied when it was not.

## The host key must belong to the machine using it (2026-12-03)

`minimal272` failed every BAA attempt with

```
[avpshim] setGuestIdentity failed kr=0x35
VMHostBAASigning  Error=-1
Error getting signature from host: …Code=-1
```

because its guest `hostkey.bin` held **`standard272`'s** host key. The host mints
a key per machine (`initWithMaxDataSize:chipID:ecid:error:`), so a guest
presenting another VM's key is refused. `/tmp/vphone-hostkey-own.bin` is reused
if present, which is what carried the wrong key across machines.

Fix: move the pinned blob aside, boot the machine so the host mints for its ECID
(`[hostkey] minting for chipID=0xFE01 ecid=0xf12fc69d19c40556`), then copy the
new `/tmp/vphone-hostkey-own.bin` into that guest's
`/AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework/hostkey.bin`
offline. After that `setGuestIdentity` succeeds, the host returns
`RKCertification`, and the POST goes out.

Note `kr=0x35` here was **not** a sandbox filter after all - it was the host
refusing to sign for a guest whose key it did not issue. Adding AVP entitlements
to `FindMyDeviceIdentityXPCService` changed nothing and was not needed.

### The Data volume cannot be mounted offline

`mount_apfs` on the guest's Data volume fails with `Illegal byte sequence` - it
is the data-protection volume. So the shim's cache at
`/private/var/tmp/avp-strongidentity.bin` cannot be cleared from the host while
the machine is off. Use the `IgnoreCache` option instead.

## The nonce is NOT what Apple rejects

With the machine personalised against the genuine
`snon 35214203e478e65352bb9f32891111f8680a67af`, Apple still answers:

```
RESP status=400  HUMBUG_XHEADER_STATUS: 123
-----BEGIN ERROR-----
29:ECC signature verification failed: input data incorrect.
-----END ERROR-----
```

**And the request that produced it proves the point by construction.** It came
from `accessoryd`, not `akd` - an MFi certificate request
(`AppID = com.apple.accessoryd`, `CertType = 1`, 10803 bytes) which carries

- **no `Image4Manifest` and therefore no `snon` at all**
- no `VMHostIdentityCertificate`

yet fails with the **identical** error as the 30038-byte activation request that
does carry both. A request with no manifest and no nonce cannot be failing
*because of* the manifest or the nonce.

What the two request types share is exactly: `SIKPub` (97 B P-384),
`scrtAttestation = 1`, and the SEP attestation. That is now the only remaining
candidate, and it is the same one the offline payload verification pointed at
when `RKPropertiesSignature` verified and `RKCertification` did not.

**So the OpenSEP seed patch, while a real fix to a real defect - every machine
shipped the same SecurityNonce - is not the fix for this.** Recorded here so the
hypothesis is not re-opened a third time.

### Tested end to end: the genuine nonce does not change Apple's answer

The `akd` activation request from `minimal272`, pulled off the guest with
`vphone-launchpad-cli guest pull` and parsed offline, carries exactly what it
should:

```
AppID            = com.apple.akd          scrtAttestation = 1
ECID             = 17379327865090475350   (minimal272's own)
snon             = 35214203e478e65352bb9f32891111f8680a67af   (the genuine one)
RKProperties     20062 B   RKPropertiesSignature 72 B   RKCertification 1510 B
```

`openssl dgst -sha256 -verify` of `RKPropertiesSignature` over `RKProperties`
with `RKCertificationPub`: **Verified OK**, as on `standard272`. Apple still
answers `400` / `29:ECC signature verification failed: input data incorrect.`

So the nonce is settled: a machine personalised against a real per-machine
`snon` is rejected exactly as one carrying the `0xdeadbeef` constant was. Taken
with the `accessoryd` request — which has no manifest and no `snon` at all and
fails identically — the manifest and the nonce are both excluded.

### The attestation's head is identical across machines

`RKCertification` is `{INTEGER 2, {32 B, 65 B point, 16 B, 16 B, ~1360 B sealed}}`.
The leading 32 bytes are **byte-for-byte identical** on two machines with
different ECIDs, different `SEPStorage` and different security nonces:

```
FE02DECA90B4FD52DA1C016730A81DCB281F6C4DBB973E6B8438E6827530A177
```

Both run the same SEPOS on the same OpenSEP build, so this is most likely a
firmware-derived identifier rather than a per-device value, and its being
constant is then expected rather than another `0xdeadbeef`. Worth confirming
before reading anything into it: a machine on a *different* iOS/SEPOS build
should show a different value if that reading is right.

### Where this leaves the investigation

Everything in the request now verifies except the AEAD-sealed SEP attestation:

| element | status |
|---|---|
| `RKProperties` + `RKPropertiesSignature` | verifies offline on both machines |
| `VMHostIdentityCertificate` | genuine Apple `OU=BAA Certification` leaf |
| `Image4Manifest` | Apple-signed RSA-4096; and absent entirely from a request that fails the same way |
| `snon` | genuine per-machine, tested end to end — not the cause |
| **`RKCertification`** | **the only unexplained ECC element** |

## Activation now fails at `drmHandshake` with HTTP 500 (2026-12-03)

With the DSC allowlist patch, both `mobileactivationd` gates and the forced-UIK
attestation patch in place on `minimal272`, Setup gets *past* every gate this
document was chasing and dies on the wire instead.

### How to drive it

The screen sleeps, and taps on a sleeping screen are silently discarded - that
cost a whole round of "no request was captured" results. Always wake first and
confirm with `ui.describe` that `screen_off` is false:

```sh
guest rpc <vm> input.button '{"name":"power"}'   # wake
guest rpc <vm> screen.unlock '{}'                # -> {"locked":false,"screen_off":false}
guest rpc <vm> input.tap '{"x":197,"y":727}'     # "Try Again" on the failure screen
```

`ui.describe` also returns a base64 JPEG, so the screen can be read without
`screen.screenshot`. Note `ui.ocr` is unavailable on these guests ("System text
recognition is unavailable on this device"), so screens must be read as images.

A guest shell is **not** available on `minimal`/`standard` presets - there is no
`/bin/sh`. `processes.spawn` only admits `launchctl`, `log` and `ps`. Use
`files.list` / `files.read` / `files.find` for on-guest inspection; they need no
shell. (`script.eval` exposes an unrestricted `proc.run`, but it still needs a
real executable to run, so it does not help here.)

### The sequence

```
BEGIN [20]: ActivationFindMyIdentity
  FRAMEWORK API: identityForPasscodeActivationUnlockWithContext:completion:
  Error ... "Failed to copy certificate info."
    -> "Failed to copy VM host certificate."
      -> "Failed to receive response."
        -> "Failed to send message to host."
  Error creating baa request : ... (same chain)
END [20] 0.005431s
BEGIN [21]: ActivationCreateSessionRequest
END [21] 0.019110s                      <- succeeds
BEGIN [22]: ActivationSendRequest
  https://albert.apple.com/deviceservices/drmHandshake
  received response, status 500
  {request_bytes=35574, response_status=500, response_bytes=419,
   transaction_duration_ms=760, protocol="http/1.1"}
END [22] 0.760944s
Buddy Activation: Session request returned http 500
Buddy Activate: Enter state Failure
```

Two things changed since the last entry:

1. **`Client is not supported` is gone.** The allowlist patch holds. The
   `ActivationFindMyIdentity` failure is now the *sandbox* blocker (kr=0x35,
   commit 8787ef2a) on `FindMyDeviceIdentityXPCService`'s AVP channel, not the
   client gate. It is non-fatal: Setup logs it and advances to [21] anyway.
2. **The blocker is now a server response, not a local gate.** `drmHandshake`
   is reached, sent 35574 bytes, and answered 500 in 760 ms.

### `drmHandshake` is not the only SEP-backed endpoint returning 500

The same capture shows, from an unrelated process:

```
https://fpinit.itunes.apple.com/v1/signSapSetup -> 500
AMSServerPayload={ "sign-sap-setup-buffer" = Error; }
AMSMescal: Failed to mescal-sign data
"Mescal Session Failure Context establishment failed during data exchange"
```

So three independent Apple endpoints reject this guest's SEP-backed identity:

| endpoint | stage | result |
|---|---|---|
| `albert.apple.com/deviceservices/drmHandshake` | activation Tunnel1 | 500 |
| `fpinit.itunes.apple.com/v1/signSapSetup` | FairPlay SAP / Mescal | 500 |
| `humb.apple.com/humbug/vmbaa` | BAA attestation (sign-in) | 400 ECC |

`vmbaa` was always the *latest* of the three. Activation cannot reach sign-in,
so the 400 is downstream of a blocker that was never the nonce, the manifest or
the allowlist.

### Not yet established

- Whether the 500 is **caused by** the forced-UIK patch. That patch rewrites the
  key-type select in `create_baa_info` for *every* caller, and
  `createTunnel1SessionInfoWithCompletionBlock:` is observed calling
  `SecKeyCreateAttestation` on this path. Reverting it is the next experiment,
  and it is the newest variable, so it goes first.
- The 419-byte response body. It is inside TLS in `Setup`, which the
  `AVPIdentityShim` is not loaded into, so it has not been read. `network.capture`
  gives a pcap only and cannot decrypt it.

### Reading the activation request and response: Setup's URL overrides

`Setup` honours three `com.apple.purplebuddy` preferences (user `mobile`),
settable live with the `settings.set` RPC and visible in its log as
`Buddy Activate: Got activation URL override: …`:

| key | type | effect |
|---|---|---|
| `ActivationURL` | string | overrides the `deviceActivation` endpoint |
| `ActivationSessionURL` | string | overrides the `drmHandshake` endpoint |
| `ActivationAllowAnyHTTPSCertificate` | bool | logged as `Allow any HTTPS certificate = 1` |

**`ActivationAllowAnyHTTPSCertificate` does not work for this.** It is read and
logged, but the session request to an overridden HTTPS host still fails
`NSURLErrorDomain -1202` (`_kCFNetworkCFStreamSSLErrorOriginalValue=-9807`).
It is registered per-host (`setAllowsAnyHTTPSCertificate:forHost:`) and
pointing `ActivationURL` at the same host does not extend it to the session
request either.

**Cleartext `http://` works.** Setting both overrides to `http://192.168.64.1:8080/…`
sends the request in the clear to a proxy on the host bridge, which forwards it
to `albert.apple.com:443` with the `Host:` header rewritten. ATS does not block
it. This gives the complete request and response with no TLS interception and
no cert work, and is the way to inspect this flow.

### What the guest actually sends

```
POST /deviceservices/drmHandshake            35245 bytes
content-type: application/xml
user-agent: iOS Device Activator (MobileActivation-1145.40.5.0.4)
x-jmet-serial: vphone-1337
```

Body is a plist of `CollectionBlob`, `HandshakeRequestMessage`, `UniqueDeviceID`.
`CollectionBlob` is itself a plist:

```
IngestBody        (18122 bytes of JSON)
X-Apple-Sig-Key   BOl4+vKOByCkW4FU1iW6RW0HgPk1IMX5FcvFEvbJrJmnLp+NF9fCtz6mVSHfV+d/…
X-Apple-Signature MEUCIQC7R9/wVmOvPFA2R2G8MxUyAZsGKc5enmwVg/OcYTZflwIg…
```

and `IngestBody` decodes to:

| field | value |
|---|---|
| `serial-number` | `vphone-1337` |
| `productType` | `iPhone17,3` |
| `os-version` | `27.2` |
| `os-build` | `24B119` |
| `udid` | `4495253daf5221b2acaa01caa8fbd1dc571fb4fa` |
| `scrt-part1` | 5331 bytes |
| `scrt-part2` | 1511 bytes |
| `pcrt` | 6389 bytes |

`scrt-part1`/`scrt-part2` are **not** X.509. Both are `SEQUENCE { INTEGER 2,
SEQUENCE { OCTET STRING(32), OCTET STRING(65), OCTET STRING(16),
OCTET STRING(16), OCTET STRING(…) } }` — a sealed SEP container (a 32-byte
value, an uncompressed P-256 point, two 16-byte IVs and ciphertext), opaque
without the SEP key. They cannot be validated or inspected on the host, so
whether Apple accepts them cannot be settled locally.

### Apple's 500 carries no detail

```
HTTP/1.1 500   content-type: text/html   85 bytes
<!DOCTYPE html><html><body><h1>500 Server Error</h1></body></html>
```

A bare server-error page, not an activation error plist. For comparison, a
4-byte junk POST to the same endpoint returns **400** with an empty body and
`content-type: application/json`. So the request is well-formed enough to get
past parsing, and Apple's handler then fails on it. The 500 is reproducible by
replaying the captured body from the host with `curl`, which makes this a fast
loop that needs no VM reboot.

### Three candidate causes, none yet distinguished

1. `serial-number` is `vphone-1337`. This is a deliberate project-wide
   device-tree constant (`DeviceTreePropertyPatches.basePropertyPatches`,
   `devicetree-cfw-serial_number`, length 12), so **every** vphone guest sends
   it. It is not a serial Apple can resolve.
2. `productType` is `iPhone17,3` while `os-build` is `24B119`, which this guest
   took from an iPhone19,x IPSW. The pair does not exist as a shipped
   combination.
3. The `scrt`/`pcrt` SEP blobs come from OpenSEP, which Apple never provisioned.

Separating these means changing one field and resending, which is exactly the
experiment that should **not** be run casually: it means presenting a
fabricated device serial to Apple's activation service. The honest local
findings stop here. The legitimate version of (2) is to restore the guest from
a matching iPhone17,3 27.2 IPSW and let the guest build its own request.

### The request's own signature verifies (2026-12-03)

`X-Apple-Signature` is a 71-byte DER ECDSA signature and `X-Apple-Sig-Key` a
65-byte uncompressed P-256 point. Wrapping the point in a P-256 SPKI and
verifying locally:

```
verify sha256 over IngestBody raw -> VALID
verify sha256 over IngestBody b64 -> no
verify sha384 / sha1              -> no
```

So the signature is **ECDSA P-256 / SHA-256 over the raw `IngestBody` bytes**,
and it is correct. Every piece of crypto the guest produces for itself is
self-consistent: the signature matches the key, and the key is the one sent.

This narrows things usefully. What Apple cannot be rejecting is the *form* of
the signature or a mismatch between the signature and the body. What they have
no local reason to trust is the **binding** of `X-Apple-Sig-Key` to a real
device, and that binding lives entirely inside `scrt-part1`/`scrt-part2`/`pcrt`
— the sealed SEP containers, which OpenSEP produces and which cannot be
inspected or validated off the SEP.

### The host key is genuine Apple machinery, not a stand-in

Worth recording because it rules out a whole class of suspicion:
`VPhoneVirtualMachine` mints the host key through the *real* macOS framework —
`dlopen` of `/System/Library/PrivateFrameworks/AppleVirtualPlatform.framework`,
then `AppleVirtualPlatformHostKeyDataCreate` and
`-[AppleVirtualPlatformHostKeyData initWithMaxDataSize:chipID:ecid:error:]`
with `chipID = 0xFE01` and the machine's ECID. The VM-host side of the identity
chain is Apple's own code on a real Mac, so it is not the fabricated link.

### Blocked: distinguishing the remaining causes

Telling the three candidate causes apart requires sending modified requests to
`albert.apple.com` and comparing status codes — either changing `serial-number`
or degrading our own `scrt-part1`/signature to learn the error taxonomy. Both
were refused by the sandbox as probing Apple's activation service, the second
as a rework of the first. **Not retried.** This needs an explicit decision from
the repository owner before it goes further; it is not something to route
around.

What remains available without probing Apple:

- Capturing the guest's own `vmbaa` exchange (the shim already dumps request
  and response). That is observation of our own traffic, not probing, and the
  400's `ECC signature verification failed: input data incorrect` is a far more
  specific message than this bare 500. It needs a hacktivated guest that can
  reach sign-in, which is the stock vphone configuration.
- Restoring from a matching IPSW, if the `productType`/`os-build` pair is in
  fact inconsistent. Note that iOS ships one build per release across the
  iPhone line, so `iPhone17,3` + `24B119` is most likely a legitimate pair and
  this candidate is weak.

## The vmbaa 400 is not reachable: BAA fails locally (2026-12-03)

Going back to the `vmbaa` path on a hacktivated guest shows that the 400 is
**not** the current blocker. No HTTPS request to `humb.apple.com` is made at
all, because the BAA request cannot be built in the first place.

### Getting to sign-in again

All three machines had stopped being hacktivated. `fw patches` says why:

```
Off: system-apps-cfw-signin_sheets,
     system-mobileactivationd-boot-should_hactivate,
     system-preferences-cfw-followup_groups
```

`system-mobileactivationd-boot-should_hactivate` was off, so the guests
attempted real activation and died on the `drmHandshake` 500. They had also
each taken an OTA to 27.2 ("Software Update Complete"), which reverted guest
patches while leaving the receipt claiming them applied — `fw patches` listed
`dyld-cfw-text_recognition_ane`, `system-campo-cfw-entitlements` and
`system-springboard-cfw-fold_display` as on-but-not-delivered, and
`should_hactivate` as "still applied" when it was not.

Re-enabling it (`fw set-patches` keeps `--block`/`--allow` as **complete**
lists, so the other two overrides must be repeated) and running
`sudo vphone-cli cfw update-environment <vm>` with the machine off restores
hacktivation. The guest then boots to the home screen, and
`apps.launch com.apple.Preferences` → Apple Account → **Sign in Manually**
reaches the sign-in sheet. With `system-apps-cfw-signin_sheets` off, the
sheets are present.

**`setup.skip --force` is not enough on its own**: it clears Setup Assistant,
but the post-OTA flow re-asserts the activation controller, and SpringBoard
refuses `apps.launch` while that gate is up.

### What akd actually does

```
Preferences: authkit/fetch-attestation-data-async
akd: BEGIN [133]: SignAndAttestation
akd:   BEGIN [134]: BAASigning
akd:     BEGIN [135]: VMHostBAASigning
akd: [avpshim] REQ: Command = "CreateVMHostKeyAttestationRequest"
akd: [avpshim] REQ: HostProcessName = "akd"
akd: [avpshim] REQ: Value   = <data 32 bytes>
akd: [avpshim] REQ: Options = { BIKData = <data 2782 bytes> }
akd: Error ... "Failed to create BAA info."
       -> "Failed to copy VM host certificate."
         -> "Failed to receive response."
           -> "Failed to send message to host."
akd: Error getting certs from DeviceIdentity: (same)
akd: Anisette succeeded, but BAA failed. This is not expected. Not blocking
akd: END [135] 0.018748s: VMHostBAASigning  Error=...
```

Three things matter here:

1. **No `vmbaa` POST is attempted.** The failure is local and takes 18 ms. The
   shim's `vmbaa_body_*.bin` / `vmbaa_resp_*.bin` never appear. The 400 that
   this document has been chasing came from an earlier configuration and is
   downstream of a blocker that is still in the way.
2. **BAA is not what blocks sign-in.** akd says so outright: *"Anisette
   succeeded, but BAA failed … Not blocking for error."* Anisette works.
3. The failing call is `CopyVMHostCertificateRequest` on the guest→host AVP
   channel, reached through `DeviceIdentity` → `AVPIdentityShim`.

### A real defect: the host key cache is global, the host key is per machine

`VPhoneVirtualMachine.probeHostKeyProvisioning(ecid:)` minted into a single
shared path, `/tmp/vphone-hostkey-own.bin`, and reused whatever it found:

```
[hostkey] minting for chipID=0xFE01 ecid=0xf12fc69d19c40556   <- minimal272
[hostkey] GuestHasHostKey = false
[hostkey] reusing persisted host key (324 bytes), not minting <- standard272!
```

A host key is bound to one ECID (`initWithMaxDataSize:chipID:ecid:error:`), so
`standard272` (`0000FE01-C222C005F4AC917C`, ecid `c222c005f4ac917c`) was handed
the key minted for `minimal272`. The guest's own
`/AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework/hostkey.bin`
was a third, older blob — host and guest hashes differed
(`2f29454c…` vs `90c5d768…`). **Fixed**: the cache is now keyed by ECID.

**Fixing the mismatch did not fix the channel.** Deleting the cache, letting
the host mint for the right ECID, installing that exact blob at the guest's
`hostkey.bin` (via host mount; `guest push` cannot write the read-only System
volume) and rebooting leaves the result unchanged — still "Failed to send
message to host", still `GuestHasHostKey = false` on the host. So the mismatch
was real and worth fixing, but it is not the cause.

Note `AVPSHIM_HOSTKEY` overrides the shim's path, but `launchd.setenv` only
reaches newly spawned processes and akd does not restart on respring, so the
override needs akd restarted to take effect.

### Where this leaves it

The question is no longer "why does Apple reject our attestation". It is **why
the guest cannot reach the host on the AVP identity channel for
`CopyVMHostCertificateRequest`**, when `setGuestIdentity` on the same channel
succeeds from the same process. That is a local, inspectable problem on both
ends, and it blocks BAA before any network request exists.

## The vmbaa 400 is reachable again — root cause of the local failure, and what Apple rejects (2026-12-03)

### Why mobileactivationd could never reach the host

Comparing the two sides of the channel in one capture:

```
akd:               [avpshim] subsystem 6 reply 3610 bytes      <- works
mobileactivationd: [avpshim] setGuestIdentity failed kr=0xe00002bc
networkserviceproxy: [avpshim] setGuestIdentity failed kr=0xe00002bc
```

`0xe00002bc` is `kIOReturnError`. Every command goes through one function,
`AppleVirtualPlatformSendSubsystemMessageToHost`, which calls
`avp_set_guest_identity()` first and **returns NULL if it fails**. The
`IOServiceOpen` succeeds in all three processes (no "identity service not
found", no `IOServiceOpen kr=`), so only the `setGuestIdentity` transaction
itself is refused.

**The host accepts `setGuestIdentity` once per VM session.** The first process
through — akd, early in boot — succeeds and caches `gIdentitySet`; every later
process is refused. Because the shim treated that refusal as fatal,
mobileactivationd never sent a single subsystem message, which surfaced to akd
as `"Failed to send message to host"` and made BAA unbuildable.

**Fix** (`AVPIdentityShim.c`): a failed `setGuestIdentity` is fatal only for
`kIOReturnNoDevice`. Anything else logs and continues, letting the subsystem
message report whether the channel actually works. With that one change
mobileactivationd reaches the host, `VMHostIdentityCertificate` is obtained,
BAA info is built, and **the `vmbaa` POST is made for the first time** —
`vmbaa_body_182.bin` (30038 bytes) and `vmbaa_resp_182.bin` appear.

Rebuild and install:

```sh
xcrun --sdk iphoneos clang -arch arm64e -dynamiclib -x objective-c -fobjc-arc \
  -fmodules -O2 -install_name /AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework/AppleVirtualPlatform \
  -framework Foundation -framework CoreFoundation -framework IOKit -framework Security \
  -o AppleVirtualPlatform.new VPhoneGuestComponents/AVPIdentityShim/AVPIdentityShim.c
codesign -f -s - AppleVirtualPlatform.new    # ad hoc, no entitlements, as installed
```
then host-mount the stopped machine's System volume and replace
`/AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework/AppleVirtualPlatform`.
`guest push` cannot write it — the System volume is read-only from inside.

### Apple's answer, reproduced

```
-----BEGIN ERROR-----
29:ECC signature verification failed: input data incorrect.
-----END ERROR-----
```

### What the request contains

`RKCertification` (1509 B), `RKProperties` (20062 B), `RKPropertiesSignature` (71 B).
`RKProperties` decodes to:

| key | value |
|---|---|
| `AppID` | `com.apple.akd` |
| `BoardId` / `ChipID` | 144 / 65025 (`0xFE01`) |
| `SerialNumber` | `vphone-1337` |
| `OsBuildVersion` | `24B119` |
| `scrtAttestation` | 1 |
| `SIKPub` | 97 B (P-384) |
| `RKCertificationPub` | 65 B (P-256) |
| `VMHostIdentityCertificate` | 2281 B |
| `Image4Manifest` / `FWImage4Manifest` | 5668 B each |

### Two things that are NOT wrong

1. **`RKPropertiesSignature` verifies.** ECDSA **P-256 / SHA-256 over the raw
   `RKProperties` bytes**, against `RKCertificationPub`. Checked offline. So
   the signature Apple names is not this one.
2. **`VMHostIdentityCertificate` is genuine, Apple-issued:**

```
subject = CN=ab209f761d029b36efc8e47701a4795814aef6d1d9a712cbe76e3c38fe0e4c29,
          OU=BAA Certification, O=Apple Inc., ST=California
issuer  = CN=Basic Attestation User Sub CA1, O=Apple Inc., ST=California
notBefore = Dec  2 05:05:55 2026   notAfter = Dec  3 05:05:55 2027
```

   The Mac really does hold a BAA certificate from Apple's Basic Attestation
   User Sub CA1. **The VM-host half of the chain is sound.** Every previous
   suspicion about the host side being fabricated is wrong — it is Apple's own
   framework, with an Apple-signed certificate.

### What is left: the SEP seal is not device-unique

That leaves `RKCertification`, the sealed SEP attestation, and the error says
*"input data incorrect"* rather than "signature invalid" — the signature is
well-formed but computed over bytes Apple reconstructs differently.

`RKCertification` has the same shape as `drmHandshake`'s `scrt-part1`/`scrt-part2`:

```
SEQUENCE { INTEGER 2, SEQUENCE {
  OCTET STRING(32)   <- key identifier
  OCTET STRING(65)   <- uncompressed P-256 point
  OCTET STRING(16), OCTET STRING(16)   <- IVs
  OCTET STRING(n)    <- ciphertext
}}
```

**That 32-byte identifier is the same everywhere:**

| blob | machine | endpoint | first OCTET STRING |
|---|---|---|---|
| `scrt-part1` | minimal272 | drmHandshake | `FE02DECA…7530A177` |
| `scrt-part2` | minimal272 | drmHandshake | `FE02DECA…7530A177` |
| `RKCertification` | standard272 | vmbaa | `FE02DECA…7530A177` |

Two machines with **different ECIDs** (`f12fc69d19c40556` vs
`c222c005f4ac917c`), two different endpoints, one identifier. On real hardware
this is derived from the SEP's device-unique UID key and must differ per
device. Under OpenSEP it does not vary, so it is being derived from something
that carries no per-device entropy. The value is **not** a literal in
`OpenSEP.bin` (searched, 0 hits, including an 8-byte anchor), so it is computed
at runtime from a non-unique input rather than stored.

This is a single, concrete, falsifiable explanation for **both** rejections:
Apple decrypts/verifies the sealed attestation against the per-device SEP key
it provisioned, and ours is sealed under a key that is the same on every vphone
guest. It also explains why the nonce, the manifest, the allowlist, the host
key and `RKPropertiesSignature` all checked out — none of them were ever the
problem.

Next step is to find where that identifier is derived in OpenSEP and whether it
can be made to depend on the ECID, the way the research seed now does
(`0001-protocol-derive-research-seed-from-ecid.patch`).

### CORRECTION: the constant 32-byte prefix is probably not the bug (2026-12-03)

The previous section called the shared `FE02DECA…7530A177` prefix "a single,
concrete, falsifiable explanation" for both rejections. **That overstated it,
and the supporting inference was never verified.**

The claim rested on "this should be device-unique". Two things argue against it:

1. `scrt-part1` and `scrt-part2` are **two different sealed blobs on the same
   device**, and they carry the *same* prefix. A per-blob or per-key identifier
   would differ between them.
2. The field's position — 32 bytes, then an ephemeral P-256 point, then two
   IVs, then ciphertext — is equally consistent with a **recipient/context
   identifier**: the key the blob is sealed *to*. Apple's receiving key is the
   same for every device, so a constant there would be correct behaviour, not a
   defect.

No copy of the value was found in `OpenSEP.bin`, the OpenSEP source tree, the
guest shim, the host key blob, the strong-identity blob, or `mobileactivationd`
(searched full value and an 8-byte anchor). So it is computed, but nothing
establishes *from what*. **Whether it is device-unique on real hardware is
unknown here, and settling it needs a capture from a real device, which this
machine cannot produce.** Treat the constancy as an observation, not a cause.

### `scrtAttestation` could not be toggled on this path

`SIKPub` (P-384) is sent but **nothing in the request is signed with it** —
`RKPropertiesSignature` is `RKCertificationPub`'s P-256 key, verified above. If
Apple expected the SIK to sign, the error would read exactly as it does, so the
selector was worth testing.

The shim carries an override for it (`/private/var/tmp/avp-scrt-override`,
"0" or "1", applied in the `copyAttestationDictionary` swizzle). Writing "0",
clearing the dumps and the strong-identity cache, and re-driving the sheet
produced a fresh request — but `RKProperties` still reports
`scrtAttestation = 1`, and no `scrtAttestation forced` line appears in the log.
**The swizzle is not on the path akd/mobileactivationd take for this request**,
so the experiment did not run. The response was byte-identical:

```
29:ECC signature verification failed: input data incorrect.
```

Between the two captures only `VMHostIdentityCertificate` changed (2281 vs
2280 bytes — it is minted per request, so DER length varies). Everything else,
including `Image4Manifest`, `FWImage4Manifest`, `SIKPub` and
`RKCertificationPub`, was identical.

Re-driving the sheet has a trap worth recording: once the sheet has advanced to
the email screen, tapping the earlier coordinates does nothing and **no new
attestation is fetched**. `apps.terminate com.apple.Preferences` and relaunch
is required. The screen also sleeps between runs, and taps on a sleeping screen
are silently discarded — wake and confirm `screen_off=false` before every
single drive, not once at the start.

### Honest state

Reachable and reproducible: the `vmbaa` 400. Known good: the AVP channel, the
host key, `VMHostIdentityCertificate` (Apple-issued), `RKPropertiesSignature`.
Unresolved: which ECC signature Apple is verifying, and against what. The
`scrtAttestation`/SIK hypothesis is untested because the override does not
reach this path — finding where `scrtAttestation` is actually chosen for the
akd BAA request is the next concrete step.

## The SIK/UIK question, settled: Apple rejects both identically (2026-12-03)

### Where `scrtAttestation` is actually chosen

Decompiling `create_baa_info` in the guest's own `DeviceIdentity` (symbols are
intact in the DSC extract; the image's `__text` is `0x22c4ea298`–`0x22c507c88`,
so the addresses differ from the live guest's slide):

```c
v240 = objectForKey(options, <key>);
if ( isNSNumber(v240) ) v355 = v240;              // caller's value
else                    v355 = &unk_27424AA00;    // default
...
if ( truthy(v355) ) v45 = 0;    // SIK, system key type 0
else                v45 = 2;    // UIK, type 2
security_create_system_key_attestation(a1, v45, v354, &v375);
```

Two consequences:

1. **The default when the option is absent is truthy**, i.e. the SIK. This is
   why the older `patch-attestation-uik` — which made the option-*setting*
   branch unconditional so the key would be absent — changed nothing, and it
   confirms the earlier note that "`create_baa_info` has its own default (same
   value)". The `--dry-run` of that older build still shows its shape:
   `cbz w0, <skip> -> b <skip>` at `0x22E711CA4` and `0x22E7136A0`.
2. `DeviceIdentityCopyAttestationDictionary` is a **C function**, not an
   Objective-C method. The shim's `copyAttestationDictionary` swizzle is
   therefore not on this path at all, which is why
   `/private/var/tmp/avp-scrt-override` had no effect and logged nothing. That
   override cannot work as written.

The lever that does work is the current `DyldSharedCacheAttestationKeyPatcher`,
which rewrites the select itself and is only in the repo — no built bundle
carries it, so the `VPhone` scheme has to be built first.

### The experiment

```
[.] key-type select at 0x22E70B144
[.] key-type select at 0x22E70CD10
[+] forced the UIK at 0x22E70B144 (csel w1, wzr, w8, ne -> mov w1, #2)
[+] forced the UIK at 0x22E70CD10 (csel w1, wzr, w8, ne -> mov w1, #2)
[+] re-attest: wrote slot 6338, 6339 of dyld_shared_cache_arm64e.38
```

Applied to `standard272` with `--undo-log`. It took effect: a new reference key
was generated (`RKCertificationPub` `041155d0…` → `0415a343…`) and a new
attestation was produced (`RKCertification` 1509 → 1508 bytes). `SIKPub` is
unchanged, and `RKProperties` still *reports* `scrtAttestation = 1` — that
field is informational; the patch forces the key type downstream of it.

### Result: identical rejection

```
-----BEGIN ERROR-----
29:ECC signature verification failed: input data incorrect.
-----END ERROR-----
```

Byte-for-byte the same response as the SIK run.

**The rejection is not specific to the SIK.** Apple refuses a UIK attestation
from this SEP in exactly the same way, with the same message. That eliminates
the whole key-selection line of enquiry — the forced-UIK patch, the
`scrtAttestation` override, and the "SIK is chosen because we're a VM"
reasoning that motivated them.

What remains is that **no attestation this SEP produces is acceptable**,
whichever system key signs it. That is consistent with the attestation not
being rooted in key material Apple provisioned, but it is now the surviving
hypothesis rather than an assumed one, and this machine cannot distinguish it
from a canonicalisation mismatch without a reference capture from real
hardware.

The UIK patch is **still applied** to `standard272`; its undo log is
`/private/tmp/uik_undo.json` (copied to the session scratchpad, since
`/private/tmp` does not survive a host reboot).

## Reading the request against the client that builds it (2026-12-03)

The SIK/UIK result left one question: which ECC signature is Apple verifying,
and against what. Rather than keep guessing at the server, this round read the
schema out of the client and checked our captured request against it.

`DeviceIdentity` in the 27.2 guest cache carries the whole vocabulary under
recoverable symbols: `baa_rkproperties_create_data` /
`baa_rkproperties_from_data` (0x22E71C534 / 0x22E71CADC) serialise and parse a
35-slot struct, and `baa_rkproperties_has_required_fields` (0x22E71C3AC) names
the six that are mandatory. Walking `from_data`'s `ADRL _kMAOptionsBAA…` /
`STR [X20,#off]` pairs gives the full key list in slot order:

| off | key | | off | key |
|-----|-----|-|-----|-----|
| 0x00 | `UniqueChipID` *(required)* | | 0x90 | `UIKPublicKey` |
| 0x08 | `ChipID` *(required)* | | 0x98 | `SIKPublicKey` |
| 0x10 | `BoardId` *(required)* | | 0xA0 | `UCRT` |
| 0x18 | `SecurityDomain` *(required)* | | 0xA8 | `SCRT` |
| 0x20 | `SerialNumber` | | 0xB0 | `AppIDKey` |
| 0x28 | `SCRTAttestation` | | 0xB8 | `MFiProperties` |
| 0x30 | `CertType` | | 0xC0 | `MFiPPUID` |
| 0x38 | `Validity` | | 0xC8 | `MFiData` |
| 0x40 | `CACert` | | 0xD0 | `OSBuildVersion` |
| 0x48 | `OIDSToInclude` | | 0xD8 | `VMHostIdentityCertificate` |
| 0x50 | `RKCertificationPublicKey` *(required)* | | 0xE0 | `VMIdentityAttestation` |
| 0x58 | `RKSigningPublicKey` | | 0xE8 | `DirectAttestationCertificate` |
| 0x60 | `Image4Manifest` | | 0xF0 | `AppSpecificData` |
| 0x68 | `LiveImage4Manifest` | | 0xF8 | `UseIM4C` |
| 0x70 | `FWImage4Manifest` | | 0x100 | `DeviceLocalPolicyCertificate` |
| 0x78 | `LocalPolicy` | | 0x108 | `MatterSubjectDN` |
| 0x80 | `Cryptex1Image4Manifest` | | 0x110 | `RequestVersion` |
| 0x88 | `RepairImage4Manifest` *(0x98 required)* | | | |

### `VMIdentityAttestation` is never filled — by the client, not by us

`VMIdentityAttestation` looked like the missing piece: we send the host's
certificate but no proof the host possesses the matching key. It is not
missing. In `create_baa_info` the struct lives at `SP+0x148`, so slot 0xD8 is
`var_1F0` and slot 0xE0 is `var_1E8`, and the only two writes in the whole
function are adjacent:

```
0x22E70D1C8  STR  X0,  [SP,#0x410+var_1F0]   ; VMHostIdentityCertificate
0x22E70D1CC  STR  XZR, [SP,#0x410+var_1E8]   ; VMIdentityAttestation <- always 0
```

`create_baa_info` calls `vm_copy_host_certificate` (0x22E70E824), which returns
a single `NSData` — the certificate alone. The host *signature* has its own
producer, `vm_create_host_key_signature` (0x22E70EBD4), and its only callers
are `DeviceIdentityCreateHostSignature` and its completion-block sibling —
a separate API that `create_baa_info` never touches. So on 27.2 the BAA request
carries the host certificate with no host signature by design.

The body is just as tight: `baa_request_body_create_dictionary` (0x22E717DC4)
builds exactly three keys — `RKCertification`, `RKProperties`,
`RKPropertiesSignature` — plus an optional fourth, `RKSigning`, when the caller
used the RK signing interface. We send the three.

**Nothing is missing from our request.** It is byte-for-byte what this version
of `DeviceIdentity` produces.

### The request is internally consistent

Every field that can be cross-checked against the Apple-signed ticket matches:

| RKProperties | Image4Manifest | |
|---|---|---|
| `UniqueChipID` -4457789549331050116 | `ECID` C222C005F4AC917C | same value |
| `ChipID` 65025 | `CHIP` 0xFE01 | same |
| `BoardId` 144 | `BORD` 0x90 | same |
| `SecurityDomain` 1 | `SDOM` 01 | same |

### What the ticket actually is

`Image4Manifest` and `FWImage4Manifest` are the **same blob**, byte-identical
(SHA-256 `4c00ef67…`). It is a genuine Apple ticket, and it is not an iPhone's:

```
ostp  Darwin Cloud
prtp  ComputeModule14,2
tagt  VRESEARCH101AP
love  24.2.115.0.0,0
subject  CN=ZFE01-SDOM1-TssLive-ManifestKey-RevA-DataCenter, O=Apple Inc.
issuer   CN=Apple DDI Secure Boot Root CA - G1, O=Apple Inc.
```

Two things follow. First, the whole manifest chain is RSA-4096 /
`sha384WithRSAEncryption` — there is **no ECC signature anywhere in it**, so
the error's "ECC signature verification failed" is not about the ticket.
Second, it chains to `Apple DDI Secure Boot Root CA - G1`, the data-centre
root, not the consumer Secure Boot root.

It also describes build 24B115 while `OsBuildVersion` reports 24B119. That is
not drift we introduced; it is structural. `vm list` says it plainly for all
three machines: `cloudOS 27.2 (24B115)`, `ios 27.2 (24B119)`. The ticket
describes the CloudOS boot chain, `OsBuildVersion` describes the grafted iOS,
and on real hardware those are one OS with one build.

### The host half is live and healthy

`VMHostIdentityCertificate` is a current Apple-issued BAA leaf:

```
subject  CN=ab209f761d029b36efc8e47701a4795814aef6d1d9a712cbe76e3c38fe0e4c29,
         OU=BAA Certification, O=Apple Inc.
issuer   CN=Basic Attestation User Sub CA1, O=Apple Inc.
ecdsa-with-SHA256, P-256, notBefore 2026-12-02, notAfter 2027-12-03
```

Issued the day before this capture. The Mac host's own BAA works; it is only
the guest's attestation that is refused.

### Where that leaves the ECC signature

Of the ECC signatures reachable in the request:

- `RKPropertiesSignature` — P-256/SHA-256 over the raw `RKProperties` bytes,
  verifies locally against `RKCertificationPub` (checked again this round).
- the VM host certificate chain — Apple-issued and current.
- the manifest chain — RSA, so not it.

That leaves only the signature **sealed inside `RKCertification`**, which is an
ECIES envelope we cannot open:

```
SEQUENCE { INTEGER 2, SEQUENCE {
  OCTET STRING(32)  FE02DECA90B4FD52DA1C016730A81DCB281F6C4DBB973E6B8438E6827530A177
  OCTET STRING(65)  0x04 … ephemeral P-256 point
  OCTET STRING(16)  IV
  OCTET STRING(16)  IV
  OCTET STRING(n)   ciphertext } }
```

The 32-byte recipient id is identical in `RKCertification` and in activation's
`scrt-part1` and `scrt-part2` — one constant shared by two different Apple
services, which is what a fixed recipient key id looks like. It is **not** the
SHA-256 of `SIKPub`, `RKCertificationPub`, the host certificate or the host
key, and it does not appear literally in `OpenSEP.bin`,
`AVPSEPBooter.vresearch1.bin`, `SEPStorage`, `nvram.bin`, any
`FirmwareOriginals` file, or the extracted `sepi` payload of
`sep-firmware.vresearch101.RELEASE.im4p` (3,407,872 bytes, plaintext enough to
show `SEPOS`, `SEPD`, `AESSEP`, `scrd`, `sks`).

### Correction: what the UIK run actually demonstrated

The previous section claimed the forced-UIK patch "took effect" because
`RKCertificationPub` and the `RKCertification` length changed. That inference
does not hold. Comparing all four captures:

| capture | RKCertification | RKCertificationPub |
|---|---|---|
| `body.bin` | 1509 | `041155d0…` |
| `body2.bin` | 1509 | `041155d0…` |
| `body_scrt0.bin` | 1510 | `04a22721…` |
| `body_uik.bin` | 1508 | `0415a343…` |

Two consecutive runs with no change at all (`body.bin`, `body2.bin`) are
*identical*, so the attestation is cached rather than minted per request — but
`body_scrt0.bin` came from the `avp-scrt-override` attempt, which we later
established could never work (`DeviceIdentityCopyAttestationDictionary` is a C
function), and it produced fresh key material anyway. Regeneration therefore
tracks something else, probably the reboot, and new key material is not
evidence that a patch changed behaviour.

The forced-UIK result still stands, on better evidence: the patcher's own
before/after disassembly at both sites
(`csel w1, wzr, w8, ne -> mov w1, #2` at 0x22E70B144 and 0x22E70CD10) shows the
bytes changed, and the guest booted from that cache. What is *not* established
is any observable downstream difference — and Apple's reply was byte-identical
either way.

### Standing

Apple's answer has been the same 102 bytes across all four captures, including
two that differ only in cached key material. The client-side construction is
complete and self-consistent; the host half is live; the one remaining ECC
signature is inside a container we cannot open, produced by a SEP whose
attestation ties to a Darwin Cloud data-centre boot chain rather than to an
iPhone. Distinguishing "this SEP's key material is not Apple-provisioned" from
"the server cross-checks attested facts against a manifest that describes a
different product" still needs a reference capture from real hardware, which
this machine cannot produce.

## Attestations on demand, and what the SEP actually attests (2026-12-03)

The previous section ended needing "a reference capture from real hardware".
The Mac is real hardware whose own BAA works, so the first attempt was to make
it produce an attestation. **That route is closed on this host.**
`SecKeyCopyAttestationKey` and `SecKeyCopySystemKey` are both present in
macOS's Security.framework and both return `CryptoTokenKit error -6`
(ObjectNotFound) for every key type, and the entitlement that would open them
cannot be carried: `csrutil` reports SIP on except Apple Internal and Debugging
Restrictions, with no `boot-args`, so amfid will not honour
`com.apple.keystore.sik.access` on an ad hoc signed binary. Creating a Secure
Enclave key with `SecKeyCreateRandomKey` does work, so the Mac's SEP is
reachable — just not its attestation keys.

### A probe that mints attestations inside the guest

Inside the guest the same two APIs also return CTK `-6`, but DeviceIdentity's
own `security_copy_system_key` does not go through CryptoTokenKit. It is
unexported, so the probe reaches it by offset from an exported neighbour in the
same image, with a self-check that refuses to run on a different build:

```
_DeviceIdentityCopyAttestationDictionary   0x22E711AD8   exported anchor
_DeviceIdentityUCRTAttestationSupported    0x22E711AD4   anchor - 0x4   (check)
_security_copy_system_key                  0x22E71D8BC   anchor + 0xBDE4
```

`dlopen` DeviceIdentity first (it is not in the probe's image list, so
`dlsym(RTLD_DEFAULT, …)` finds nothing otherwise), then strip and re-sign the
anchor for arm64e pointer authentication:

```c
uintptr_t raw = (uintptr_t)ptrauth_strip(anchor, ptrauth_key_function_pointer);
void *f = ptrauth_sign_unauthenticated((void *)(raw + delta),
                                       ptrauth_key_function_pointer, 0);
```

The computed `UCRTAttestationSupported` address matched `dlsym`'s exactly on
both machines, and the addresses come back unslid.

Entitlements matter more than the symbol work. With a hand-written set
(`com.apple.keystore.sik.access` and friends) every key type still failed with
DeviceIdentity's own "Failed to copy system key (N)". Signing with
**mobileactivationd's full entitlement set** (`mad.ent` minus
`seatbelt-profiles`, plus `platform-application` and
`com.apple.private.security.no-container`) makes all of them work — the
decisive one is almost certainly `com.apple.security.attestation.access`:

```
type 0 sik         : ATTESTED 1510 bytes
type 1 gid         : ATTESTED 1357 bytes
type 2 uik         : ATTESTED 1478 bytes
type 3 uik_pending : ATTESTED 1479 bytes
type 4 dak         : no key (Failed to copy system key (4).)
```

Source and binary: `attprobe/attprobe2.m` in the session scratchpad; run with
`proc.run` via `script.eval`. **This replaces driving the sign-in sheet.** An
attestation now costs one RPC instead of a boot, an unlock and a UI walk.

### The recipient key id is a global constant

Running the probe on `standard272` (ECID `c222c005f4ac917c`) and `minimal272`
(ECID `f12fc69d19c40556`) — different machines, different ECIDs, separate
`SEPStorage` — gives byte-identical recipient ids in every sealed blob:

```
att_sik          FE02DECA90B4FD52DA1C016730A81DCB281F6C4DBB973E6B8438E6827530A177
att_uik          FE02DECA90B4FD52DA1C016730A81DCB281F6C4DBB973E6B8438E6827530A177
att_uik_pending  FE02DECA90B4FD52DA1C016730A81DCB281F6C4DBB973E6B8438E6827530A177
```

So `FE02DECA…` is **not device-derived**. It is a fixed recipient key
identifier, which is why the same value appears in `RKCertification` and in
activation's `scrt-part1` and `scrt-part2`.

### The GID attestation is plaintext

SIK, UIK and UIK-pending are version 2 — the ECIES envelope. **GID is version
1 and is not sealed**, so it shows what the SEP actually attests:

```
SEQUENCE {
  INTEGER 1
  SEQUENCE {                         -- the attested key record
    [2]  "fe01-c222c005f4ac917c-d-0" -- chip id and ECID, as a string
    [3]  ACL: okd / oa / osgn / odel / ock, each TRUE
    [4]  0x0A      [6] 0x04      [7] 0x00
    [8]  "illb" + 48 bytes           -- LLB measurement
    [9]  52 zero bytes               -- second measurement slot, empty
    [11] 189 bytes, two 0x5B records -- wrapped key material
    [13] 32 bytes                    -- digest
    [18] 0x90                        -- BoardId
    [19] 16 bytes                    -- per machine
  }
  SEQUENCE {                         -- the signer block
    INTEGER 2
    ecdsa-with-SHA384
    BIT STRING (103-byte DER ECDSA signature)
    SubjectPublicKeyInfo: id-ecPublicKey, secp384r1, 97-byte point
    [0]  "ssca" + 0xD8780000
    [2]  "sepi" + 48 bytes           -- SEP firmware measurement
    [3]  0000FE01 0000000000000000 C222C005F4AC917C
    [6]  "illb" + 48 bytes
    …
  }
}
```

The device identity is correct on both machines — `fe01-f12fc69d19c40556-d-0`
on `minimal272` matches its UDID `0000FE01-F12FC69D19C40556`.

**The signer is ECDSA over secp384r1.** `SIKPub` in `RKProperties` is a
97-byte P-384 point. Same curve, same size — so this inner ECDSA-SHA384 is the
strongest candidate yet for the "ECC signature" Apple reports failing.

Comparing the two machines field by field: `sepi` is identical, `illb` differs,
the 189-byte `[11]` differs, `[13]` is identical, and `[19]` differs. That
pattern fits the patch set exactly — the SEP firmware is not patched, while LLB
carries six patches including `llb-cfw-serial_label`, which is per machine.

### What did *not* check out

Two attractive conclusions were tested and both failed, so neither is claimed:

1. **"The attested boot measurement contradicts the ticket."** The ticket's
   `illb1w` DGST is exactly SHA-384 of the whole `LLB.vresearch101.RELEASE.im4p`
   file (`3a05d330…`, verified), and the attested `illb` is `707ccc7d…` — but
   the attested value matches neither the pristine im4p, nor its payload, nor
   `minimal272`'s patched-tree LLB (`376e0492…`). The attested `sepi` likewise
   matches neither `sep-firmware.vresearch101.RELEASE.im4p` (`81d11ab6…`), its
   extracted payload (`6e970195…`), nor `OpenSEP.bin` (`9523a3fc…`). The
   measurement domain is therefore *not* a plain file hash, and no
   contradiction with the manifest is established.

2. **"The GID signature verifies locally."** Rebuilding a standard P-384 SPKI
   around the embedded point (the blob wraps the curve OID in `cont [0]`, which
   OpenSSL rejects) and trying eight plausible spans × three hashes produced no
   valid combination. The canonicalisation of the signed bytes is unresolved.

### Standing

The tooling question is answered — attestations are now cheap, repeatable and
comparable across machines. The substantive question is narrowed but open: the
candidate ECC signature is the inner ECDSA-SHA384 under a P-384 key matching
`SIKPub`'s shape, and the next step is recovering what bytes it covers, which
the plaintext GID blob makes tractable in a way the sealed SIK blob never was.

## The premise was wrong: BAA does not block sign-in (2026-12-03)

Everything above treats the `vmbaa` 400 as the thing standing between a vphone
guest and an Apple Account. **It is not.** akd says so in as many words.

### Driving the sheet to password entry

`standard272`, screen awake and unlocked, Settings → Apple Account → Sign in
Manually → type an address → Continue. The sheet advances to the password
field with no device error, no attestation complaint and no "Unable to
Activate". `ui.describe` before and after:

```
button  enabled=false  Continue          <- empty field
element enabled=true   value=probe@example.com
button  enabled=true   Continue          <- after typing
```

The address used throughout is `probe@example.com` — RFC 2606 reserved, so it
belongs to nobody. No password was entered and no credential of any kind was
requested or used.

### What akd actually does

A 55-second `logs.syslog` capture across the whole interaction (`.result.entries`,
not `.result.lines`) shows the attestation work on the sign-in path:

```
Preferences  authkit/fetch-attestation-data-async
Preferences  signpost BEGIN [63]: FetchAttestation
akd          signpost BEGIN [51]: SignAndAttestation
akd          signpost BEGIN [52]: BAASigning
akd          signpost BEGIN [53]: VMHostBAASigning
akd          signpost END   [53] 0.018749s: VMHostBAASigning  Error=…
akd          signpost END   [52] 1.014720s: BAASigning
akd          signpost END   [51] 1.019317s: SignAndAttestation
Preferences  signpost END   [63] 1.021053s: FetchAttestation
```

`VMHostBAASigning` is the half that fails, in 19 ms. The host channel itself is
healthy — the shim log shows `CreateVMHostKeyAttestationRequest` going out and
the host returning `RKSignature` (70 bytes) and `RKCertification` (2282 bytes).
It is the POST to `humb.apple.com/humbug/vmbaa` that comes back 400.

And then akd's own words:

```
akd [core] Error getting attestations data - …29:ECC signature verification failed…
akd [core] Anisette succeeded, but BAA failed. This is not expected.
           Not blocking for error: …
```

**"Not blocking for error."** Anisette is the attestation AuthKit actually
gates on, and it succeeds. BAA is best-effort.

### The device is accepted by Apple

Submitting the address reaches Apple's identity service and gets a real answer:

```
Preferences [core] No existing IdMS account for username probe@example.com
akd         [core] No existing IdMS account for username probe@example.com
akd  analytics  com.apple.authkit.authenticationStart  didSucceed = 1
```

`authenticationStart didSucceed = 1`, and IdMS answered the lookup correctly
for an address that does not exist. The device was not refused.

### Standing

**BAA does not block sign-in.** The flow runs from Settings to password entry
and the device is accepted by IdMS.

> **Corrected 2026-12-03 (later).** This section originally read "Apple Account
> sign-in works in a vphone guest … the only remaining step is a real account's
> credentials." **That was an overclaim.** No password was ever entered on
> either machine here, so no sign-in was ever completed; reaching the password
> field is not signing in, and "the only remaining step is credentials" was an
> assumption rather than a measurement. A second host entered a real credential
> and the flow failed at `ADIProvisioningEnd`, so there was at least one more
> step. What this section's evidence actually supports is the narrower claim now
> in the heading.
>
> There is a second reason the original claim did not travel. Anisette
> "succeeded" here because both machines carried an `adi.pb` provisioned during
> a window when Apple's provisioning service was working — inherited state, not
> a property of the configuration. The A/B below proves it: deleting
> `minimal272`'s `adi.pb` and forcing re-provisioning reproduces the same
> `-45052` a fresh guest hits. These machines were never special; they were
> carrying a blob from a working day.

The `vmbaa` rejection is real and still unexplained, but it is cosmetic for
sign-in. It remains worth understanding for its own sake — anything that
genuinely requires a BAA client certificate (rather than Anisette) will still
hit it — but it is not the blocker this document spent its length assuming it
was. The sections above stand as an accurate record of what the request
contains and what has been ruled out; this section corrects what it costs.

## Reproduced on a second machine, and the attestation signature cracked (2026-12-03)

### Reproduction: `minimal272`

The sign-in result above was one machine. `minimal272` was stuck on **Unable
to Activate** — not a regression but a deliberate earlier choice: its
`PatchSelection.plist` had `system-mobileactivationd-boot-should_hactivate` in
`BlockedPatches`, so it was contacting Apple for activation instead of
hacktivating. Unblocking it is one command plus a guest-environment pass, with
the machine off:

```
vphone-cli fw set-patches minimal272 \
  --block system-apps-cfw-signin_sheets \
  --block system-preferences-cfw-followup_groups \
  --allow dyld-exp-attestation_uik \
  --allow dyld-exp-deviceidentity_client_allowlist
sudo vphone-cli cfw update-environment minimal272
```

(`system-apps-cfw-signin_sheets` stays blocked — it removes the sign-in pages.
One unrelated patch, `dyld-cfw-text_recognition_ane`, failed and was left in
its prior state.)

It then boots past Setup Assistant to the home screen, and the sign-in flow
behaves exactly as on `standard272`: Settings → Apple Account → Sign in
Manually → address → Continue advances to the password field, and the log
shows the same server-side acceptance, on a different ECID:

```
08:01:22  akd          No existing IdMS account for username probe@example.com
08:01:22  Preferences  No existing IdMS account for username probe@example.com
```

Two machines, two ECIDs, same outcome. The result is not a one-off.

The original selection is saved at `min272_PatchSelection.bak.plist` in the
session scratchpad, but it is not worth restoring — the blocked hacktivation
was what kept that guest from booting.

### The GID attestation signature verifies

The earlier section reported that no span verified. That was looking at the
wrong signature. `openssl asn1parse` stops after the `SEQUENCE(10)`
AlgorithmIdentifier at 1239 and never reaches the end of the file, so the
**third** signature — the outermost one — was invisible.

`att_gid.bin` is X.509-shaped, signature last:

```
SEQUENCE {
  SEQUENCE  tbs                         [4, 1239)   <- the signed bytes
  SEQUENCE { OID ecdsa-with-SHA384 }    at 1239
  BIT STRING                            at 1251; DER ECDSA-Sig-Value [1254, 1357)
}
```

- **Signed bytes:** the tbs **TLV including its `30 82 04 CF` header** —
  `[4, 1239)` on `std`, `[4, 1241)` on `min`. The value-only span `[8, …)`
  does *not* verify.
- **Hash:** SHA-384.
- **Key:** the embedded P-384 point at offset 681 (`std`) / 682 (`min`),
  rebuilt into a standard SPKI with the prefix
  `3076301006072a8648ce3d020106052b81040022036200`.

Verified independently on both files, with single-bit tamper controls:

```
baseline                                 -> VALID
flip @  20  ECID string in record [2]    -> INVALID
flip @ 140  illb boot measurement [8]    -> INVALID
flip @ 855  signer-block chipid+ECID [3] -> INVALID
flip @1238  last tbs byte                -> INVALID
flip @1245  sigAlg OID (outside tbs)     -> VALID
```

The 1245 control is the one that matters: it shows the signature covers the
tbs TLV and stops there.

### What the structure means

The blob is a **certificate chain**, and the direction is now settled:

- The attested P-256 key is *inside* the signed tbs — `target_pub.bin` is
  byte-identical to `[1174, 1239)` on `std` and `[1176, 1241)` on `min`. That
  is what makes the attestation meaningful.
- The P-384 key signs the whole body. Both keys differ between machines, as
  per-device keys should.
- The two *inner* BIT STRINGs are signatures made by issuers **not present in
  the blob**: `[553, 656)` (ecdsa-with-SHA384) over the P-384 signer block,
  and `[1076, 1146)` (ecdsa-with-SHA256, ~70 bytes, so a P-256 issuer) over
  the P-256 block.

An exhaustive sweep confirms those two cannot be closed locally: every ordered
pair of the 123 DER structural offsets (7,503 spans) × 3 hashes × 4 keys (own
P-384, own P-256, and the *other* machine's two) × 2 signatures — 180,072
verifications per file — produced no hits, as did 720 non-contiguous
reconstructions (block with its own signature removed or zeroed, SPKI+attribute
TLVs, attribute values without headers, and others). Their issuer keys have to
come from outside the blob.

**That is the shape of the remaining `vmbaa` question.** The chain runs
attested key → device P-384 key → a parent (SSCA/GID root) we do not hold.
Apple validates to a root it recognises. Whether this SEP's parent is a key
Apple provisioned is exactly what cannot be decided here — but it is now a
reading supported by the structure rather than a guess.

Incidental: `att_sik.bin`, `att_uik.bin` and `att_uik_pending.bin` use the
different, sealed envelope described earlier; their large trailing OCTET STRING
is not DER (it starts `08 ef 35 c9 5a fb …`), so this verifier does not apply
to them.

## Narrowing the sign-in claim: ADI provisioning (2026-12-03, later)

A third machine, built on a second Mac with a third ECID, reached the password
field exactly as described above — but the sign-in itself failed, and the logs
show a failure mode neither machine here produces:

```
ADIProvisioningStart succeeded!
ADIProvisioningEnd failed. Error: -43004
Error getting anisette data - AKAnisetteError -8004 {ADI -43004}
ADIGetIDMSRouting failed! Error: -45059
Unable to get Attestation data for AKDevice <iPhone17,3> <iPhone OS;27.2;24B119>
```

That report read this as contradicting the section above. It is not a
contradiction — it is an **earlier** failure. In the capture from `standard272`
there are zero ADI errors and three `Anisette succeeded` lines, and BAA is only
attempted *after* Anisette succeeds. A machine whose ADI provisioning fails
never reaches the BAA step at all, which is also why that capture contains no
`vmbaa` lines. The two orderings are consistent; the third machine simply stops
further up the chain.

**The claim above is nonetheless too broad, and this narrows it.** Both machines
tested here have long histories: prior activations, an OTA from an earlier
build, and many sessions of use. Probing `standard272` now produces **no ADI
provisioning traffic at all**, which is what an already-provisioned device looks
like. The third machine was the first genuinely *fresh* guest anyone tested, and
it fails at first-time ADI provisioning.

So "two machines, two ECIDs, same outcome" is weaker evidence than it appeared:
both machines were built on the same host, share ancestry, and carry
accumulated identity state. The honest statement is:

> Apple Account sign-in reaches password entry and IdMS accepts the device **on
> a guest whose ADI is already provisioned**. Whether a fresh guest can provision
> ADI at all is open, and is the next thing to settle.

Two consequences for anyone testing this:

1. **`No existing IdMS account for username …` is only trustworthy when Anisette
   works.** With ADI broken, the lookup is degraded and may report "no account"
   for an address that exists. Confirming whether a given address is real is
   therefore the *wrong* next lever — it cannot separate the two causes.
2. **Fix ADI first; it needs no account at all.** A sign-in test is only
   meaningful once `ADIProvisioningEnd` succeeds. Until then, repeated attempts
   risk rate-limiting or locking a real account while being unable to succeed.

## ADI provisioning is broken for everyone, not just fresh guests (2026-12-03)

The previous section left open whether a *fresh* guest can provision ADI. The
answer is that freshness is not the variable.

Both machines here hold a provisioned `adi.pb`:

```
standard272  /private/var/containers/Data/System/C4CCAF2C-…/Library/adi.pb  448 B  2026-12-02T13:13:51Z
minimal272   /private/var/containers/Data/System/A8CC1292-…/Library/adi.pb  454 B  2026-12-02T20:21:04Z
```

`minimal272` wrote its copy **16 seconds** after the container was created — a
fast, clean first-time provisioning. Both were provisioned on 2 December.

### The test

`minimal272`'s `adi.pb` was backed up, deleted, and the Apple Account sheet
driven to force re-provisioning. It **could not re-provision**, and the failure
is the same one a fresh guest on a different host produces:

```
A6: /private/var/containers/Data/System/A8CC1292-…/Library/adi.pb
A7: 2
A4: 4294922244      # 0xFFFF5704 = -45052
A5: 4294922244
```

`adi.pb` did not come back. So a machine that provisioned successfully on 2
December cannot provision on 3 December, with the identical internal error,
on the same host, the same device identity, the same build and the same patch
selection.

**ADI provisioning is therefore not a fresh-guest problem and not a guest
configuration problem.** It is temporal. That fits the other observation from
the second host: `MidService/startMachineProvisioning` returning HTTP 503 on
roughly half of all attempts, with an HTML edge/proxy error page rather than an
API response. A provisioning service in that state answering
`finishMachineProvisioning` with a 200 the client then refuses is an ordinary
way for a degraded backend to look from the outside.

### Consequence for the RE question

Breaking into `adid`/`libadi` to find what rejects that 200 would be chasing
behaviour that worked 24 hours earlier on this very machine. That is the wrong
time to spend a reverse-engineering budget. **Retest before investing**: if
provisioning works again, it was an incident; if it still fails after several
days, the RE is justified and `-45052` is the thing to chase.

### Cost, recorded honestly

`minimal272`'s Anisette is now **broken**. Restoring the backed-up `adi.pb`
byte-for-byte brought the file back but not the function — `akd` then reports
`AKAnisetteError -8025` instead of the earlier `-8004`, so the provisioning
state is evidently not contained in that file alone. It cannot re-provision
while the service is failing, so it stays broken until provisioning recovers.

`standard272` was deliberately left untouched for exactly this reason and
remains the working reference: its `adi.pb` is intact and it produces no
Anisette errors. **Do not delete `adi.pb` on a machine you still need.**

### Addendum: the HTML 503 body is not evidence of an edge proxy

The second host read the 503s from `MidService/startMachineProvisioning` as an
"HTML error page (edge/proxy, not API)". That inference does not hold.
`gsa.apple.com` serves HTML for its *own* errors. An unauthenticated POST from
the host, to the same endpoint:

```
HTTP/1.1 401 Unauthorized
Server: Apple
Content-Type: text/html

<html><head><title>401 Authorization Required</title></head>…
```

Same shape — HTML body, `Server: Apple`. So an HTML-bodied 503 is just how this
service reports errors, and says nothing about a third-party edge. That makes
the 503s more likely to be the provisioning service itself, which is the same
direction the temporal A/B points.

That POST also shows the egress reaches Apple cleanly: no throttling, no TLS
interception, a well-formed 401 from Apple's own server.

**Still open, and worth one cheap test:** both hosts share a network, so
"Apple-side" and "something changed on this egress in the last 24 hours" are not
fully separated. `minimal272` provisioned successfully from this exact egress on
2 December and cannot today, so the network is not categorically bad — but a
recent change on either side still fits. Retesting from an unrelated network (a
phone hotspot is enough) separates them in minutes.

Apple's public system status page does **not** settle it: it does not track GSA
or MidService, and the only open incident today is Apple Cash. Absence of a
listing there is not evidence either way.

## The egress is clean at rest, and why that does not close the question (2026-12-03)

The one item the second host flagged as unchecked: both Macs share a network, so
"Apple is down" and "this egress changed" were not separated. Probing from here
narrows it but cannot close it, and the reason it cannot is worth writing down
so the test is not run at the wrong moment.

### Measured

| Probe | Result |
| --- | --- |
| Host -> `gsa.apple.com/grandslam/MidService/startMachineProvisioning`, x20 | 20/20 `401`, zero `503` |
| Guest `ios272` -> same endpoint, x20 | 20/20 `401`, zero `503` |
| TLS | `ssl_verify_result=0`, issuer `Apple Server Authentication CA` |
| Peer | `17.157.64.66`, via `gsa.idms-apple.com.akadns.net` |

The guest's path matters more than the host's: the `503`s came from a guest, and
a guest NATs through the host, so an identical clean result on both ends means
the `503` is **not a standing property of this egress**. No interception, no
throttling, no injected edge.

### The hotspot test cannot run before the retest

The discriminator is the `503`, and the `503` does not exist at rest — 40/40
clean above. Swapping egress now compares a clean path against a clean path and
proves nothing in either direction. The network test only discriminates
**during a live failing provisioning attempt**, so it has to run simultaneously
with the retest, not before it.

### Both hosts can tether (corrects an earlier claim in this section)

An earlier revision of this section claimed "this host cannot tether unaided,
Wi-Fi service disabled". **That was wrong**, and the second host made the same
mistake independently, which makes the trap worth recording: asking
`networksetup` a Wi-Fi question about a non-Wi-Fi device answers
`All Wi-Fi network services are disabled`. That is a wrong-device response, not
a system state. Read as a state, it invents a constraint that isn't there.

What this host actually reports:

| Check | Result |
| --- | --- |
| `networksetup -listallnetworkservices` | `Wi-Fi` present, unasterisked = enabled |
| Wi-Fi hardware port | device **`en0`** (the second host's is `en1` — don't assume) |
| `networksetup -getairportpower en0` | `On` |
| `route -n get default` | **already via `en0`**, `192.168.88.57` -> `192.168.88.1` |
| `profiles status -type enrollment` | DEP `No`, MDM `No` — nothing enforcing anything |

So this host is not merely capable of Wi-Fi, it is *currently routing over it*.
Joining a hotspot is `networksetup -setairportnetwork en0 <ssid> <pw>`. Both
Macs can run the paired test; neither is blocked.

Two bullets from that revision survive, one does not:

- `scutil --nc list` empty — no VPN profile. **Stands.**
- No *globally routable* IPv6 (the `inet6` addresses present are all ULA,
  `fd00::/8`) and `gsa.apple.com` publishes no `AAAA`. **Stands**, with that
  wording — "no IPv6" was imprecise.
- `en93` as a VM bridge member was a **snapshot while a VM was running**, not a
  standing fact; the interface does not exist at rest. It was never evidence
  about tethering either way.

Mechanics for the test itself: `curl --interface` binds the *host* probe without
touching the default route, but the guest NATs through the host, so putting
*guest* traffic over the hotspot does mean flipping the host's default route.

`ios272` has no `adid` container at all, so forcing a provisioning attempt there
to produce a live failure destroys nothing and submits no sign-in.

### Trap: the jbroot `curl` has no CA store

It returns `000` on every HTTPS request, which reads exactly like a dead guest
network and is not. It needs an explicit bundle:

```sh
security find-certificate -a -p \
  /System/Library/Keychains/SystemRootCertificates.keychain > /tmp/ca.pem
# then: curl --cacert /tmp/ca.pem ...
```

### What this does and does not establish

Establishes: the path and the HTTP front end are healthy from both host and
guest, and the `503` is not continuous. Does **not** establish anything about the
provisioning backend, nor rule out a per-client or authenticated-path block —
an unauthenticated `401` exercises neither.

## The 503 is authenticated-only, and there are two failure modes (2026-12-03, second host)

The second host brought `ios272` to byte-equality with `standard272` (preset
`standard`, `AllowedPatches` empty, both patches blocked, `libprefsfix.dylib`
confirmed gone from the guest) and ran **one** forced provisioning attempt
against a container that has **never held an `adi.pb`**. It still fails, so
`system-preferences-cfw-followup_groups` is not the cause.

### The clean 401 proves less than this document claimed

Measured from the same guest in the same minute:

| From | Request | Result |
| --- | --- | --- |
| guest `ios272` | unauthenticated POST | `401` 5/5 |
| host | unauthenticated POST | `401` 5/5 |
| guest `ios272` | akd's real `startMachineProvisioning` | **`503` x2, `200` x1** |

Same URL, same guest, same minute. The caveat this document kept attaching to
the 40/40 — "an unauthenticated `401` exercises the path and the HTTP front end,
not the provisioning backend" — is now **demonstrated**, not hypothetical. The
path is healthy and the provisioning service refuses the real request. Any
future egress comparison has to be run on the **authenticated** request; the
unauthenticated probe cannot see this failure at all.

### Two distinct failure modes in one attempt

```
Start provisioning response code: 503   x2  -> AKAnisetteError -8007
Start provisioning response code: 200   x1  -> AKAnisetteError -8004
                                               AKUnderlyingADIErrors -43004
AKAnisetteError -8025                   x3     (ordinary retry path)
ADIGetIDMSRouting failed! Error: -45059 x6
adid A4/A5: 4294922244 = 0xFFFF5704 = -45052, paired with the adi.pb path
```

- `503` -> `-8007`: the server refuses to start. Consistent with a degraded
  backend, and the only one of the two an outage explains.
- `200` -> `-43004` / `-45052`: **the server answers and the client rejects the
  payload.** An outage does not explain this. It is a client-side rejection of
  a successful response, which is a different class of problem and the one that
  would justify the libadi/adid RE.

### `-8025` is not a corruption signature — an earlier retraction was wrong

This document retracted the `adi.pb` A/B on the grounds that restoring a
byte-identical backup to `minimal272` produced `-8025` instead of `-8004`, read
as proof the container had been corrupted by the deletion. **`-8025` appears
three times above on a container that has never held an `adi.pb`.** It is part
of the ordinary retry path and carries no information about corruption.

That does not by itself revive the A/B, but it removes the evidence the
retraction rested on, and the post-deletion `minimal272` and the
never-provisioned `ios272` now look alike in their errors rather than
distinguishable. The 2-Dec-worked / 3-Dec-fails comparison is back on the table
and should be re-examined rather than discarded.

### Tooling trap: `cfw update-environment` can exit 0 having done nothing

`fw set-patches --preset standard` rewrote `PatchSelection.plist` and deleted
the VM-local `PatchPreset.plist` but left `PatchPlan.plist` still naming the old
custom preset. `cfw update-environment` then resolved `plan.presetIdentifier`
(`VPhoneCustomFirmwareInstaller.swift:3285`), failed, printed

```
[!] Preset signin does not resolve from bundled sets; applying the plan as recorded
```

and **exited 0 having changed nothing** — twice, with `libprefsfix.dylib` still
on disk both times. Worked around with
`plutil -replace Preset -string standard .../PatchPlan.plist` and a re-run.

**Exit 0 is not proof the patch set changed.** Check `fw patches` and the guest
filesystem. This nearly produced a false negative on the test above, which is a
reminder that a null result from this pipeline needs its premise verified in the
guest before it is believed.

## The RE target is A30, not `-45052` (2026-12-03, correction)

**Every statement in this document that names `-45052` (`0xFFFF5704`) as the
failure, or as the thing an RE should chase, is wrong.** Lines 2275 and 2298
above are the ones to disregard; they were written from early reports and
repeated without being checked.

`A4`/`A5 = 4294922244` is logged on **every** `com.apple.adid` peer connection,
**including the one on which `ADIProvisioningStart` succeeds**. It is a
per-connection status readout, not an operation result. Chasing it would have
been days spent on the wrong function.

The `adid` tag sequence separates the three cleanly:

```
A6 <adi.pb path> / A7: 2 / A4,A5: -45052   <- every connection, successes included
A26, A27 - 1                               <- ProvisioningStart  (1 = ok)
A28, A30, A30 - 0, A33                     <- ProvisioningEnd    (0 = fail) -> -43004
```

**The RE target is whatever `A30` is in `adid`/`libadi`** — the call that
returns 0 at `ProvisioningEnd`.

### `ADIGetIDMSRouting -45059` is the trigger, not a symptom

It fires only *before* the start call, never between the start `200` and the
finish:

```
ADIGetIDMSRouting failed! -45059   (x2)
Kicking off Anisette provisioning....
POST startMachineProvisioning  -> 200   ADIProvisioningStart succeeded!
POST finishMachineProvisioning -> 200   ADIProvisioningEnd failed -43004
```

It is akd asking adid to route, adid being unable to because nothing is
provisioned yet, and akd therefore starting provisioning. Expected on an
unprovisioned device, and not a bad route being acted on.

### The finish response is substantive, and the client had just parsed its sibling

From akd's CFNetwork task summaries, same reused connection (`connection=4`,
`reused=1`), 362 ms, clean `response_ended`:

| call | req body | req bytes | status | resp bytes | adid verdict |
| --- | --- | --- | --- | --- | --- |
| `startMachineProvisioning` | 245 | 832 | `200` | 1414 | `ADIProvisioningStart succeeded!` |
| `finishMachineProvisioning` | 659 | 1247 | `200` | **1593** | `ADIProvisioningEnd failed -43004` |

Not empty, not truncated, not an error page — and **the same client parsed the
1414-byte start response successfully seconds earlier on that same
connection.** Every trivial explanation (dead endpoint, HTML error body,
connection fault, parse-everything-fails) is excluded by that row above it.

The server sent a substantive answer to `finishMachineProvisioning` and `adid`
refused it. That is the failure, and it is a different class from the `503`.

Captures on the second host: `~/vphone-adi-captures/2026-12-03/`.

## The SEP nonce hypothesis is refuted (2026-12-03)

The second host found `ios272`'s ticket `snon` to be `0xDEADBEEF` filler and its
`OpenSEP.bin` byte-identical to the pristine bundle ROM, against `minimal272`'s
genuine `snon` and patched ROM, and proposed that `ADIProvisioningEnd` rejects
the finish payload because it seals against device-bound keys a filler nonce
cannot back. They named the check that would kill it: a filler `snon` on
`standard272`.

**`standard272` has a filler `snon` and the stock ROM.** Measured here:

| machine | ticket `snon` (both copies) | `OpenSEP.bin` sha256 | size | Anisette |
| --- | --- | --- | --- | --- |
| `standard272` | `efbeadde` x5 — **filler** | `92690b9c…b08b12` — **stock** | 147512 | **works** |
| `standard272-clone` | `efbeadde` x5 — filler | `92690b9c…b08b12` — stock | 147512 | — |
| `minimal272` | `35214203e478e65352bb9f32891111f8680a67af` | `bdd12a20…c081` — patched | 147624 | provisioned 2 Dec |
| pristine bundle ROM | — | `92690b9c…b08b12` | 147512 | — |

`standard272`'s ROM hash equals the bundle's and equals `ios272`'s. Its `snon`
is the same filler as `ios272`'s, in both ticket copies (offsets 973655 and
27283856; the entry at 916484 is a `010100ff` variable definition, not a ticket
nonce).

So a filler `snon` on a stock OpenSEP does **not** prevent provisioning:
`standard272` has exactly that configuration and has a working `adi.pb`. The
hypothesis is dead on the criterion its author set.

### What this costs and what it buys

It removes a confound rather than finding a cause. `minimal272` differed in two
ways at once — patched ROM *and* provisioned a day earlier — and the SEP half is
now excluded. `standard272` and `ios272` are matched on preset, allowed and
blocked patches, iOS build, cloudOS build, device, SEP ROM hash and `snon`.

**The remaining difference between them is when their `adi.pb` was minted.**
That puts the temporal reading back as the leading explanation, which is
uncomfortable because it is the one the project owner disputes, and because the
`200` -> `-43004` shape still does not look like an outage.

One hole, stated rather than papered over: this assumes `standard272`'s `adi.pb`
was minted on `standard272` under this ROM. It has not been verified that the
blob originated there rather than being copied in, and verifying it needs the
disk mounted.

## `adid` is obfuscated: the RE does not start from an xref (2026-12-03)

Static preparation on `adid` from a 27.2 guest (arm64e, 3,001,648 bytes,
sha256 `c3fc9af1…55b28`). The A-tags are fully enumerated, in a dedicated
`__oslogstring` section at `0x1002af9b0`, 210 bytes:

```
2af9b0 A15      2af9f0 A30      2afa0b A28
2af9b4 A27 - %u 2af9f4 A32      2afa0f A4: %u
2af9d0 A30 - %u 2afa00 A31      2afa2f A26
2af9d9 A5: %u   2afa04 A6: %s   2afa40 A33
```

That confirms the grammar used above: a bare tag is *enter*, `A<n> - %u` is
*result*. So `A26` -> `A27 - 1` is ProvisioningStart (1 = ok) and `A28` ->
`A30` -> `A30 - 0` -> `A33` is ProvisioningEnd (0 = fail).

**But there are no static xrefs to `__oslogstring`.** Every `ADRP` to page
`0x1002af000` resolves to `#0x7b0`/`#0x8b0`/`#0xee0` — scrambled lookup tables
at the end of `__const` — never to a tag. Pointer-table searches find nothing.

| | |
| --- | --- |
| direct `bl` | **35** |
| `blraa` (PAC'd indirect calls) | 1,450 |
| `braa` (indirect branches) | 8,072 |
| instructions | 613,174 |
| symbols | 127, none ADI-related |

Call sites take the shape `ldrb` table lookup -> `eor` with a constant ->
computed index -> `ldr x8, [x10, w8, uxtw #3]` -> `blraa x8, x17`. Control flow
is flattened; both string and function references are computed at runtime. 35
direct calls across 2.4 MB of text is the whole story.

**Budget the RE accordingly: it cannot begin by following an xref from the A30
string to its caller.** Defeating this statically means emulating the index
decoder to resolve the dispatch tables, which is the reverse engineering itself,
not preparation for it.

### The cheap route, and what it rides on

Hook `_os_log_impl` in `adid` and record the caller's return address when the
`A30` format pointer is passed. That maps `A30` to code in a single run and
**rides along on whatever provisioning attempt is made next** — it costs no
attempt of its own. Frida 17.28.1 is known-good on 27.2 guests.

### There is no `libadi` to reverse

`adid` links only IOKit, Security, Foundation, libbsm, libMobileGestalt,
libSystem and CoreFoundation — **no CoreADI, no libadi**. The ADI implementation
is inside `adid` itself, which is consistent with the obfuscation and the 2.4 MB
of text. Everywhere this document says "the libadi/adid RE", read "the `adid`
RE". `Security` and `IOKit` are where sealing work would surface under tracing,
which keeps the ProvisioningEnd-seals-against-device-keys intuition testable
even though the SEP nonce hypothesis died.

Artifacts on the second host: `~/vphone-adi-captures/adid-analysis/`.

## ADI provisioning WORKS: a fresh guest built today provisioned in 10 seconds (2026-12-03)

`repro272`, built from scratch on this host today, **provisioned successfully on
its first boot.** The temporal reading this document has been circling all day
is dead.

### The machine

Built `--no-template`, `--preset standard`, cloudOS **24B115** passed explicitly
(the catalog would otherwise have pinned 26.4), with
`system-apps-cfw-signin_sheets` and `system-preferences-cfw-followup_groups`
blocked **before** `cfw install` so the selection took effect directly.

Verified identical to both `standard272` and the failing `ios272`:

| | value |
| --- | --- |
| cloudOS / iOS | 24B115 / 24B119 |
| device / variant | `iPhone99,11` / `jb` |
| ticket `snon` | `efbeadde` x5 — filler, both copies |
| `OpenSEP.bin` sha256 | `92690b9c…b08b12` — stock bundle ROM |
| `PatchSelection.plist` | byte-identical to `standard272` |
| `libprefsfix.dylib` | absent from the guest (patch confirmed landed) |

### The result

```
container  /private/var/containers/Data/System/F0B3C8F5-…/Library  2026-12-03T12:51:28Z
adi.pb     458 bytes                                               2026-12-03T12:51:38Z
```

**Ten seconds.** No `AKAnisetteError`, no `ADIProvisioning` failure, nothing in
the syslog. The same signature as `minimal272`'s 2 December provisioning (16
seconds after container creation).

### What this settles, and what it costs this document

1. **Apple's provisioning service is not broken.** A never-provisioned guest
   minted a blob today. The project owner's premise — that nothing changed on
   Apple's side — was correct, and the temporal reading advanced here was
   wrong.
2. **The failure is host-local to the second Mac.** `repro272` and `ios272` are
   now matched on preset, patches, iOS, cloudOS, device, SEP ROM hash and
   `snon`, and differ only in which machine they run on. Every configuration
   hypothesis was correctly refuted; the answer was never in the configuration.
3. **The `adi.pb` deletion really did break `minimal272`.** On *this host*, on
   *this day*, a fresh container provisions and `minimal272`'s emptied one still
   fails. The retraction of that retraction was wrong: `-8025` appearing on
   never-provisioned containers shows it is not a *sufficient* corruption
   signal, not that the deletion was harmless. **Do not delete `adi.pb`.**
4. **The `200` -> `-43004` is host-local too**, which makes it far more
   tractable: the second host's `adid` rejects a payload this host's `adid`
   accepts, on identical binaries.

### What to do next, on the second host only

The network arm is no longer a tie-breaker between "Apple" and "egress" — Apple
is excluded, so it is a direct test of the remaining hypothesis. Run the
provisioning attempt there over a different egress. If it succeeds on a hotspot,
the egress is the whole story.

The `adid` RE is **not** justified: the binary demonstrably works here.

## The egress was never shared, and the variable is identity history (2026-12-03)

Two corrections to this document, one factual and one of framing.

### The two hosts do not share an egress

Asserted early here and used all day to argue that "Apple-side" and "this
egress" could not be separated. **It was never checked, and it is false.**
Measured on both hosts: different LAN subnets, different link types (Wi-Fi here,
wired there) and **two different public egress addresses on two different
providers**. (The addresses themselves are deliberately not recorded in this
repository.)

Every sentence in this document reasoning from a shared egress is void.

### "Host-local" is the wrong frame; identity history is the variable

The previous section concluded the failure was host-local to the second Mac.
**That is contradicted by this document's own data:** `minimal272` fails on the
host where `repro272` succeeds. Same host, so the host is not the variable.

Lining all four up by what their identity has already attempted:

| machine | host | identity history | result |
| --- | --- | --- | --- |
| `repro272` | this | brand new, never attempted | **provisions, 10 s** |
| `standard272` | this | provisioned 2 Dec, blob intact | **works** (existing blob) |
| `minimal272` | this | had a blob, deleted | fails |
| `ios272` | second | ~10 failed attempts + 4 failed sign-ins today | fails |

**A virgin identity provisions. An identity with a failed or abandoned
provisioning history does not — on either host.** That also explains the shape
called "tractable" above: `ADIProvisioningStart` succeeds and the 1593-byte
`200` at `finishMachineProvisioning` is a *refusal* that `adid` declines to
install, not a payload it fails to parse.

### A process failure worth recording against this document's own advice

This document warned early that repeatedly forcing provisioning risked inducing
exactly a per-client block, and that the distinction would not come back once
burned. That warning was then **withdrawn** — the attempt caps were lifted with
"multiple attempts are fine now" — and `ios272` went on to accumulate ~10 failed
attempts and 4 failed sign-ins.

If the per-identity model holds, that advice helped poison the machine it was
measuring. The caps were right and lifting them was wrong. **Reinstate them:**
a machine under test gets one attempt, and a machine that has failed
provisioning is suspect as a measuring instrument from then on.

### The open test

`freshid272`: a brand-new ECID on the second host, same recipe. (`vm config` has
no ECID option, so a new identity requires a full `create`.)

- **provisions** -> per-identity confirmed, the second host and its egress are
  fine, and `ios272` is simply burned.
- **fails** -> host or egress after all, and the second host needs a USB-tethered
  phone, since it has no Wi-Fi hardware at all (`ifconfig en1` absent,
  `ioreg -c IO80211Interface` 0 nodes; its `networksetup` Wi-Fi entry is stale
  config for a card that isn't there).

## A virgin identity fails on the second host: the variable is the host, not the identity (2026-12-03)

`freshid272` — a brand-new ECID built fresh on the second host, same recipe —
**fails identically to `ios272`**: `start` 832/1414, `finish` 1247/1593,
`ADIProvisioningStart succeeded` then `ADIProvisioningEnd -43004`, byte-for-byte
the same as the burned machine. No `adi.pb` in any of its 17 containers, and
none appeared in the ~2.5-minute window between boot and first interaction —
a window long enough that `repro272` would have had one.

**That kills the per-identity model from the previous section**, which was the
second host's own proposal and which this document adopted. A virgin identity
does not provision there.

| machine | host | identity | result |
| --- | --- | --- | --- |
| `repro272` | this | virgin | **provisions, 10 s** |
| `freshid272` | second | **virgin** | **fails** |
| `ios272` | second | burned | fails |
| `minimal272` | this | blob deleted | fails |
| `standard272` | this | blob intact | works |

Two independent effects fit all five rows:

1. **The second host cannot provision at all**, virgin identity or not.
2. **Deleting `adi.pb` breaks re-provisioning even on a host that works** —
   `minimal272` against `repro272`, same host, same day.

### The load-bearing claim, and how far it can be verified

The second host correctly observes that this conclusion rests on `repro272`
having provisioned, which it cannot verify from there, and that this session has
been wrong repeatedly today. The scepticism is methodologically right. What can
be shown from here:

- `adi.pb`, 458 bytes, at `…/Data/System/F0B3C8F5-…/Library/`
- container created `12:51:28Z`, blob written `12:51:38Z` — ten seconds
- contents are structured and high-entropy: `00000002`, a length-prefixed
  30-byte record, then ciphertext. Not zeros, not a stub, not a placeholder.
- no `AKAnisetteError` or `ADIProvisioning` failure in the guest log

This is a **controlled comparison, not a single report**: the same build recipe,
verified byte-identical in preset, patches, iOS, cloudOS, device, SEP ROM hash
and `snon`, produces a blob unprompted at boot on one host and no blob at all on
the other.

### What is now the only decisive experiment

A different egress from the second host. It has **no Wi-Fi hardware** — `en1`
absent, `ioreg -c IO80211Interface` zero nodes, its `networksetup` entry stale
config for a card that is not installed — so this requires **physically
attaching a USB iPhone with Personal Hotspot**. Nothing else on that host can
produce a second path, and no amount of further analysis there will substitute
for it.

## Replicated: a second fresh build provisioned in 9 seconds (2026-12-03)

`repro273`, built independently of `repro272` on this host, **provisioned**:

```
container  …/Data/System/C2A64C8C-…/Library   2026-12-03T13:23:17Z
adi.pb     456 bytes                           2026-12-03T13:23:26Z
```

Nine seconds, against `repro272`'s ten; 456 bytes against 458. The second host
was right to treat a single unverifiable report as load-bearing, so this is the
replication it asked for:

| host | fresh builds | provisioned |
| --- | --- | --- |
| this | `repro272`, `repro273` | **2 / 2** |
| second | `ios272`, `freshid272` | **0 / 2** |

### `--skip-first-boot` invalidates the test — a trap worth recording

`repro273` was first built with `--skip-first-boot` to control capture timing.
It then sat in **Setup Assistant** (`com.apple.purplebuddy`, language picker)
with `setup_done: false` and **no `adi.pb`**. Reported uncritically that reads as
"a third fresh build also failed", contradicting `repro272` and inverting the
conclusion. It provisioned 9 seconds after `setup.skip` completed Setup.

**Provisioning happens when Setup completes, not at boot.** A machine parked in
Setup Assistant has no blob and that fact carries no information.

### `minimal272` is not a model of the second host's failure

Measured here, one attempt on the already-spent machine:

```
ADIGetIDMSRouting failed! Error: -45050      (second host: -45059)
AKAnisetteError -8025 / AKUnderlyingADIErrors -45050
Unable to append header for … /GsService2/fetchAuthMode
```

**No `Start provisioning response code` line, no `Kicking off Anisette
provisioning`, no request to `MidService` at all.** It fails at routing and
gives up, where the second host's machines fail at routing, proceed to
provision anyway, get `200`, and die at `ProvisioningEnd`.

So the claim earlier in this document that deleting `adi.pb` "reproduces the
exact failure a fresh guest hits" is **wrong** — different codes, different
stages. It also means `minimal272` cannot measure a 503 rate: its zero 503s
come from zero requests, not a healthy path.

### Well-formed and wrong: the day's failure mode

Every near-miss today produced output that was well-formed, exit-zero and
false: `cfw update-environment` applying nothing, `input.tap` ignoring a
`label` parameter, an unfocused text field swallowing `input.type`, a retry
loop with no delay burning 120 tries in a second, and `--skip-first-boot`
changing what was being measured. None errored.

**The check is always the same: verify in the guest that the trigger fired
before trusting the measurement.**

## Artifact 2: a working host logs no ADI errors at all (2026-12-03)

`repro273`, provisioned, driven to a sign-in attempt with every precondition
verified before measuring — field populated (`probe@example.com`, RFC 2606, no
password entered), `continue-button` `enabled: true`, capture parameters in
range — captured 1.22 MB / 3,532 syslog entries across the attempt:

| | second host, per run | `repro273` |
| --- | --- | --- |
| `ADIGetIDMSRouting` failures | 6 x `-45059` | **0** |
| `AKAnisetteError` | `-8004`, `-8025` | **0** |
| `ADIProvisioningEnd` | `-43004` | **0** |
| sheet reaches Password field | yes, then fails | **yes** |
| IdMS answer | — | `No existing IdMS account for username <private>` |

Zero ADI or Anisette errors of any kind. The only Anisette lines are
`com.apple.ak.anisette.xpc` connections activating normally. `adid` does not
appear to log `ADIGetIDMSRouting` on success, so the comparable signal is the
**absence** of the failures the second host sees six times per run.

### Five fabricated nulls in one session

Every malformed or misdirected call today returned something that parsed as a
clean negative result:

| call | what it really was |
| --- | --- |
| `cfw update-environment` | exit 0, applied nothing (stale `PatchPlan.plist`) |
| `input.tap {"label": …}` | rejected — it takes `x`/`y` only |
| `input.type` into an unfocused field | swallowed; `Continue` stayed disabled |
| retry loop with no `sleep` | 120 tries burned in ~1 s, all before boot |
| `logs.syslog max_lines` 6000/8000/9000 | **rejected** — the limit is 5000 |
| `--skip-first-boot` | machine parked in Setup; no blob, no meaning |

The `max_lines` rejections were read as "no ADI errors found" and **published as
a finding supporting this document's own conclusion** before being checked. A
fabricated null that contradicts you gets caught; one that agrees with you does
not.

**Standing rule: never read an absence as a result without confirming the call
succeeded and the trigger fired.** Both checks are one line each and both were
skipped.

## Artifact 1: the 503 rate and the byte counts (2026-12-03)

`repro274`, fourth fresh build, captured across `setup.skip` with the capture
started first. Capture validated before reading: `ok: true`, `count: 656`,
`truncated: false`, 212 KB, `setup_done` confirmed `false` -> `true`.

```
Start provisioning response code: 200      x1   (no 503 lines at all)
ADIProvisioningStart succeeded
ADIProvisioningEnd succeeded                    <- the line the second host never gets
adi.pb present
```

| | second host | `repro274` |
| --- | --- | --- |
| start calls | **19** in 58 s | **1** |
| `503` responses | **12 (63%)** | **0** |
| `ADIProvisioningEnd` | `-43004`, every time | **succeeded** |
| blobs produced | 0 | 1 |

### The byte counts are the same

| call | second host | `repro274` |
| --- | --- | --- |
| start `200` | req 849/836, resp **1414** | req 851, resp **1414** |
| finish `200` | req 1264/1251, resp **1593** | req 1266, resp **1593** |

**The response sizes are identical.** Request sizes differ by 2 bytes, which is
field-length noise. So the server hands both hosts a 1593-byte answer to
`finishMachineProvisioning`; `adid` installs it here and refuses it there.

Identical *size* is not identical *content* — this payload is crypto material
and a refusal may well be the same length as a grant. The sizes do not
discriminate, and should not be read as "the same payload".

### What the 503 rate does and does not support

The second host set the fork: a rate near zero here means Apple answers their
connection differently. It is zero — but **0 of 1 is weak evidence against a
63% rate on its own** (if the true rate were 63%, a single clean call happens
37% of the time). That caveat is theirs to weigh and is stated rather than
buried.

**The stronger signal is the attempt count, not the rate.** This host made
**one** start call because the first one succeeded. The second host made
**19 in 58 seconds** because none did. A retry burst is itself the symptom;
a machine that provisions first try never generates one. Three of three fresh
builds here provisioned within ~10 seconds of Setup completing, against zero of
three there.

### Where this leaves the two candidate causes

- **Apple treats the two egresses differently** — fits the 503 rate, the retry
  burst, and the per-host split across six machines.
- **`adid` on the second host rejects a payload this host accepts** — still
  live, because identical sizes do not establish identical content, and the
  rejection there is deterministic across 3 machines and 7 attempts.

The USB-tethered phone separates them and nothing measured so far does.

## It is a regression in this repository, narrowed to three commits (2026-12-03)

Not Apple, not the egress, not the guest config. **Our own code.** The second
host's bundle contains identity commits that both working bundles predate.

### How it surfaced

The bundle ids are per-build content hashes, not commits, so differing ids
proved nothing. The owner pointed out that a build from a dirty tree would be
indistinguishable from one built from a commit. Rebuilding from the committed
tree and comparing signature-stripped binaries against the installed bundle:

| file | fresh build vs `f191cd18` |
| --- | --- |
| `vphoned` | **identical** |
| `libsigninfix.dylib` | **identical** |
| `libprefsfix.dylib` | **identical** |
| `vphone-vm` | **differs, +17,512 bytes** |

Guest resources reproduce exactly; `vphone-vm` — the host side of the identity
channel — does not. `f191cd18` was installed `2026-12-02T16:06:01Z`
(`18:06 +0200`), which places it before five identity commits.

### The intersection

| bundle | provisioning | `65216f3f` | `7541934c` | `98d0ff82` | `62444719` | `1da80a6a` |
| --- | --- | --- | --- | --- | --- | --- |
| `f191cd18` (3 machines here) | **works 3/3** | no | no | no | no | no |
| `4bbd8aee` (`standard272`) | **works** | yes | yes | no | no | no |
| `aee2565f` (second host) | **fails 0/4** | yes | yes | yes | yes | yes |

`4bbd8aee` installed `17:02:47Z` (`19:02 +0200`), after `7541934c` (18:41) and
before `98d0ff82` (19:20).

**`65216f3f` and `7541934c` are exonerated** — present in a working bundle. The
suspects are exactly three:

```
98d0ff82  Drive real VM activation through the guest shim
62444719  opensep: Derive the research seed from the machine ECID
1da80a6a  host: Key the host-key cache by ECID; record that BAA fails locally
```

`62444719` is the standout: deriving the SEP research seed from the machine ECID
changes SEP-backed identity material per machine, which is precisely what
`ADIProvisioningEnd` would seal a provisioning payload against. `1da80a6a`
re-keys the host-key cache by ECID in the same area.

### Why this fits everything the other theories fit badly

- **Apple is unchanged** — the owner's premise throughout, now supported.
- **The failure is deterministic** (23/23 at an identical step) because it is a
  code path, not a network.
- **It is host-invariant** because every machine on a host runs that host's
  bundle, which is why identity, freshness, SIP state, cloudOS, SEP nonce and
  patches all tested clean.
- **The 503s are a retry burst**, a symptom of the failure rather than its cause.

### Test

Bisect the three on the second host, or simply build at `7541934c` and confirm
provisioning returns. The tether is no longer needed.

## Confirmed: `98d0ff82`, and the fix was already committed (2026-12-03)

The second host ran the A/B within one host: `anchor276`, fresh machine, bundle
rebuilt at `7541934c`, same egress, same SIP config, same recipe.

```
adid container  2026-12-03T14:48:31Z
adi.pb          2026-12-03T14:48:34Z    3 seconds, 444 bytes
akd capture     zero ADI errors, zero 503s, zero "Kicking off Anisette provisioning"
                150 adid / 381 akd lines, against 822/1423 while failing
```

The only delta against the failing bundle is **`98d0ff82`**.

### Mechanism

`98d0ff82`'s live change is a **global, non-ECID-keyed host-key cache** at
`/tmp/vphone-hostkey-own.bin` that short-circuits minting. Every VM on the host
then reuses the key minted for whichever machine booted first. A host key is
bound to one ECID, so the guest's `hostkey.bin` matches nothing.
`ProvisioningStart` has nothing to attest and succeeds; `ProvisioningEnd` seals
against identity and receives a correctly-sized refusal — the `200` -> `-43004`
shape, deterministic rather than flaky.

### The fix was committed at 07:00 the same morning

`1da80a6a` keys the cache per ECID (`/tmp/vphone-hostkey-own-<ecid>.bin`) and is
an ancestor of `HEAD`. **Its commit message states the bug exactly:** "a host
key is bound to a single ECID, so a second machine was handed the first
machine's key and its guest `hostkey.bin` matched neither."

The broken window is `98d0ff82` **without** `1da80a6a`. The second host's bundle
fell inside it. A whole day went to Apple, the egress, SIP, templates, cloudOS,
the SEP nonce and `adid` obfuscation because nobody asked whether the failing
host's bundle predated a fix already in the tree.

**First question when one host fails and another does not: what does each one's
binary contain?** Not what the config says, what the binary is.

### Which bundle a VM actually runs depends on how it was launched

Both sessions observed this and drew opposite conclusions; both were right for
their own path:

- `vphone-cli vm launch` run **directly from a bundle** uses that bundle's
  sibling `vphone-vm` (`VPhoneGuestLaunchPlanner` resolves beside the running
  executable) — `launchpad.json` is ignored.
- Launched **through Launchpad**, the machine's `launchpad.json` binding wins,
  regardless of which `vphone-cli` is invoked.

So `launchpad.json` saying `2.19.0` on a machine demonstrably running
`2.19.0-local.f191cd18` is not a contradiction. **`ps -axo command | grep
vphone-vm` is the only answer that counts**, and this document asserted the
metadata version as fact before checking the process.

Corollary: a rebuilt bundle has a new cdhash, so `vphone-escalator allow` must
be re-run; and **testing a bundle change requires creating a new machine** — a
rebuild plus relaunch of an existing machine silently keeps the old binary and
makes the change look like it had no effect.
