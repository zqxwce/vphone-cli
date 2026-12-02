# AVPIdentityShim

Stands in for `AppleVirtualPlatform.framework` on a release iOS guest.

`mobileactivationd` and `DeviceIdentity` reach the host's identity service
through `/System/Library/../../AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework`,
which a customer image does not carry, so their VM paths never run. This
builds a drop-in with the same exported surface, implemented over the
`AppleVirtualPlatformIdentityUserClient` protocol in
`Research/Host/strong_identity_host_channel.md`.

Exports `AppleVirtualPlatformGuestHasHostKey`,
`AppleVirtualPlatformGuestCopyStrongIdentityData`,
`AppleVirtualPlatformSendSubsystemMessageToHost`,
`AppleVirtualPlatformGuestDeleteStrongIdentityDataCache`,
`AppleVirtualPlatformHostKeyDataCreate`, `...IsValid`, `...CopyUDID` and the
four `kAppleVirtualPlatformGuestStrongIdentityOption*` constants.

`CopyStrongIdentityData` runs `setGuestIdentity` first, because that is what
gives the host plugin its `_hostKey`, then asks for a refresh and returns the
plist holding the Basic Attestation leaf certificate.

## Not wired up yet

The Makefile does not build it and `cfw install` does not place it. Three
things are unresolved.

The host key. The shim reads a 324-byte representation from `hostkey.bin`
beside itself, or from `AVPSHIM_HOSTKEY` for testing. Today that blob is minted
on the host by `vphone-vm` and copied in by hand. It needs a path from the host
into the guest, and it is not yet established whether a minted key survives a
restart or has to be refreshed per boot.

Placement. The guest's `/` is a sealed read-only volume, so `/AppleInternal`
cannot be created from inside. The framework has to be written into the disk
image offline, the way `CryptexFilesystemPatcher` already places guest payloads.

Loading. `dlopen` of an ad hoc signed dylib fails on the guest, for an arm64e
and an arm64 build alike, entitled or not, with dyld's misleading "no such
file". Guest dylibs need a trust cache entry, which is what `TrustCache.swift`
and the CFW pipeline exist for.
