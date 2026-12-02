// Guest-side stand-in for AppleVirtualPlatform.framework on release iOS.
// Speaks the AppleVirtualPlatformIdentityUserClient protocol directly.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <os/log.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define HOSTKEY_PATH "/AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework/hostkey.bin"
#define LOGF(fmt, ...) os_log(OS_LOG_DEFAULT, "[avpshim] " fmt, ##__VA_ARGS__)

CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionSynchronous = CFSTR("Synchronous");
CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionCachedOnly = CFSTR("CachedOnly");
CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionIgnoreCache = CFSTR("IgnoreCache");
CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionSynchronousTimeoutNsec = CFSTR("SynchronousTimeoutNsec");

static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void p64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static io_connect_t gConn = 0;
static int gIdentitySet = 0;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;

static io_connect_t avp_conn(void) {
    if (gConn) return gConn;
    io_service_t s = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("AppleVirtualPlatformIdentityService"));
    if (!s) { LOGF("identity service not found"); return 0; }
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &c);
    IOObjectRelease(s);
    if (kr) { LOGF("IOServiceOpen kr=0x%x", kr); return 0; }
    gConn = c;
    return c;
}

// One transaction. Returns malloc'd reply buffer (caller frees) + lengths.
static uint8_t *avp_xact(uint32_t sub, uint32_t typ, uint32_t mlen, uint32_t segoff,
                         uint32_t nbuf, const uint8_t *msg,
                         const void *buf, uint32_t blen,
                         uint32_t *outMlen, uint32_t *outBlen, kern_return_t *krOut) {
    io_connect_t c = avp_conn();
    if (!c) { if (krOut) *krOut = kIOReturnNoDevice; return NULL; }
    uint32_t total = 0x20 + mlen + blen;
    uint8_t *m = calloc(1, total);
    p32(m + 0x00, (typ == 1 && sub == 4) ? 1 : 2);
    p32(m + 0x04, sub); p32(m + 0x08, typ); p32(m + 0x0c, total);
    p32(m + 0x10, mlen); p32(m + 0x14, blen); p32(m + 0x18, nbuf); p32(m + 0x1c, segoff);
    if (nbuf) { p64(m + 0x20 + segoff, 0); p64(m + 0x20 + segoff + 8, blen); }
    if (msg) memcpy(m + 0x20, msg, mlen);
    if (blen) memcpy(m + 0x20 + mlen, buf, blen);
    size_t os = 1u << 20;
    uint8_t *o = calloc(1, os);
    kern_return_t kr = IOConnectCallStructMethod(c, 1, m, total, o, &os);
    free(m);
    if (krOut) *krOut = kr;
    if (kr) { free(o); return NULL; }
    if (outMlen) *outMlen = g32(o + 16);
    if (outBlen) *outBlen = g32(o + 20);
    return o;
}

static CFDataRef load_hostkey_blob(void) {
    const char *hp = getenv("AVPSHIM_HOSTKEY"); if (!hp) hp = HOSTKEY_PATH;
    FILE *f = fopen(hp, "rb");
    if (!f) { LOGF("no host key blob at %s", hp); return NULL; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    uint8_t *b = malloc(n);
    size_t rd = fread(b, 1, n, f);
    fclose(f);
    if (rd != (size_t)n) { free(b); return NULL; }
    CFDataRef d = CFDataCreate(kCFAllocatorDefault, b, n);
    free(b);
    return d;
}

static uint64_t chosen_u64(const char *name, int *ok) {
    io_registry_entry_t e = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen");
    *ok = 0;
    if (!e) return 0;
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, CFStringCreateWithCString(
        kCFAllocatorDefault, name, kCFStringEncodingUTF8), kCFAllocatorDefault, 0);
    IOObjectRelease(e);
    if (!v) return 0;
    uint64_t out = 0;
    if (CFGetTypeID(v) == CFDataGetTypeID()) {
        CFIndex len = CFDataGetLength((CFDataRef)v);
        if (len > 0 && len <= 8) { memcpy(&out, CFDataGetBytePtr((CFDataRef)v), len); *ok = 1; }
    }
    CFRelease(v);
    return out;
}

// setGuestIdentity: hands the host its key so _hostKey exists for this session.
static int avp_set_guest_identity(void) {
    if (gIdentitySet) return 1;
    CFDataRef blob = load_hostkey_blob();
    if (!blob) return 0;
    int ok1 = 0, ok2 = 0;
    uint32_t chip = (uint32_t)chosen_u64("chip-id", &ok1);
    uint64_t ecid = chosen_u64("unique-chip-id", &ok2);
    if (!ok1) chip = 0xFE01;
    uint8_t msg[28]; memset(msg, 0, sizeof msg);
    p32(msg + 0, chip); p64(msg + 4, ecid);
    p64(msg + 12, 0); p64(msg + 20, (uint64_t)CFDataGetLength(blob));
    uint32_t rm = 0, rb = 0; kern_return_t kr = 0;
    uint8_t *r = avp_xact(4, 3, 28, 12, 1, msg,
                          CFDataGetBytePtr(blob), (uint32_t)CFDataGetLength(blob),
                          &rm, &rb, &kr);
    CFRelease(blob);
    if (!r) { LOGF("setGuestIdentity failed kr=0x%x", kr); return 0; }
    LOGF("setGuestIdentity ok, udid %u bytes", rb);
    free(r);
    gIdentitySet = 1;
    return 1;
}

Boolean AppleVirtualPlatformGuestHasHostKey(void) {
    pthread_mutex_lock(&gLock);
    CFDataRef b = load_hostkey_blob();
    Boolean has = (b != NULL);
    if (b) CFRelease(b);
    pthread_mutex_unlock(&gLock);
    return has;
}

static CFDataRef gCachedIdentity = NULL;

CFDataRef AppleVirtualPlatformGuestCopyStrongIdentityData(CFDictionaryRef options, CFErrorRef *error) {
    // The host returns freshly built data on every refresh, and the bytes differ
    // each time. Callers fetch this more than once while assembling one
    // attestation, so handing back different bytes breaks the signature over it.
    // Cache the first answer and reuse it unless the caller asks us not to.
    int ignoreCache = 0;
    if (options) {
        CFTypeRef v = CFDictionaryGetValue(options, kAppleVirtualPlatformGuestStrongIdentityOptionIgnoreCache);
        if (v == kCFBooleanTrue) ignoreCache = 1;
    }
    pthread_mutex_lock(&gLock);
    if (gCachedIdentity && !ignoreCache) {
        CFDataRef c = (CFDataRef)CFRetain(gCachedIdentity);
        pthread_mutex_unlock(&gLock);
        LOGF("strong identity %ld bytes (cached)", (long)CFDataGetLength(c));
        return c;
    }
    pthread_mutex_unlock(&gLock);
    pthread_mutex_lock(&gLock);
    if (!avp_set_guest_identity()) {
        pthread_mutex_unlock(&gLock);
        if (error) *error = CFErrorCreate(kCFAllocatorDefault, kCFErrorDomainPOSIX, 22, NULL);
        return NULL;
    }
    uint8_t msg[17]; memset(msg, 0, sizeof msg); msg[0] = 1;  // refresh
    uint32_t rm = 0, rb = 0; kern_return_t kr = 0;
    uint8_t *r = avp_xact(4, 4, 17, 1, 1, msg, NULL, 0, &rm, &rb, &kr);
    pthread_mutex_unlock(&gLock);
    if (!r || !rb) {
        LOGF("strong identity failed kr=0x%x len=%u", kr, rb);
        if (r) free(r);
        if (error) *error = CFErrorCreate(kCFAllocatorDefault, kCFErrorDomainPOSIX, 22, NULL);
        return NULL;
    }
    CFDataRef out = CFDataCreate(kCFAllocatorDefault, r + 32 + rm, rb);
    free(r);
    pthread_mutex_lock(&gLock);
    if (gCachedIdentity) CFRelease(gCachedIdentity);
    gCachedIdentity = (CFDataRef)CFRetain(out);
    pthread_mutex_unlock(&gLock);
    LOGF("strong identity %u bytes (fresh, cached)", rb);
    return out;
}


// Log the shape of a plist payload so the request flow is visible in the log.
static void log_plist(const char *tag, CFDataRef d) {
    if (!d) { LOGF("%s: (nil)", tag); return; }
    CFPropertyListRef pl = CFPropertyListCreateWithData(kCFAllocatorDefault, d, 0, NULL, NULL);
    if (!pl) { LOGF("%s: %ld bytes, not a plist", tag, (long)CFDataGetLength(d)); return; }
    if (CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
        CFDictionaryRef dict = (CFDictionaryRef)pl;
        CFIndex n = CFDictionaryGetCount(dict);
        const void **keys = malloc(sizeof(void *) * n);
        const void **vals = malloc(sizeof(void *) * n);
        CFDictionaryGetKeysAndValues(dict, keys, vals);
        for (CFIndex i = 0; i < n; i++) {
            char kb[128] = {0};
            if (CFGetTypeID(keys[i]) == CFStringGetTypeID())
                CFStringGetCString((CFStringRef)keys[i], kb, sizeof kb, kCFStringEncodingUTF8);
            CFTypeID t = CFGetTypeID(vals[i]);
            if (t == CFStringGetTypeID()) {
                char vb[256] = {0};
                CFStringGetCString((CFStringRef)vals[i], vb, sizeof vb, kCFStringEncodingUTF8);
                LOGF("%s: %s = \"%s\"", tag, kb, vb);
            } else if (t == CFDataGetTypeID()) {
                LOGF("%s: %s = <data %ld bytes>", tag, kb, (long)CFDataGetLength((CFDataRef)vals[i]));
            } else if (t == CFDictionaryGetTypeID()) {
                CFIndex m = CFDictionaryGetCount((CFDictionaryRef)vals[i]);
                LOGF("%s: %s = <dict %ld keys>", tag, kb, (long)m);
            } else {
                LOGF("%s: %s = <other type>", tag, kb);
            }
        }
        free(keys); free(vals);
    } else {
        LOGF("%s: plist of non-dict type", tag);
    }
    CFRelease(pl);
}

CFDataRef AppleVirtualPlatformSendSubsystemMessageToHost(uint32_t subsystem, CFDataRef data, CFErrorRef *error) {
    pthread_mutex_lock(&gLock);
    if (!avp_set_guest_identity()) {
        pthread_mutex_unlock(&gLock);
        if (error) *error = CFErrorCreate(kCFAllocatorDefault, kCFErrorDomainPOSIX, 22, NULL);
        return NULL;
    }
    log_plist("REQ", data);
    uint32_t xmlLen = data ? (uint32_t)CFDataGetLength(data) : 0;
    uint8_t msg[20]; memset(msg, 0, sizeof msg);
    p32(msg + 0, subsystem); p64(msg + 4, 0); p64(msg + 12, xmlLen);
    uint32_t rm = 0, rb = 0; kern_return_t kr = 0;
    uint8_t *r = avp_xact(4, 2, 20, 4, 1, msg,
                          data ? CFDataGetBytePtr(data) : NULL, xmlLen, &rm, &rb, &kr);
    pthread_mutex_unlock(&gLock);
    if (!r) {
        LOGF("subsystem %u message failed kr=0x%x", subsystem, kr);
        if (error) *error = CFErrorCreate(kCFAllocatorDefault, kCFErrorDomainPOSIX, 22, NULL);
        return NULL;
    }
    CFDataRef out = rb ? CFDataCreate(kCFAllocatorDefault, r + 32 + rm, rb) : NULL;
    free(r);
    LOGF("subsystem %u reply %u bytes", subsystem, rb);
    log_plist("REPLY", out);
    return out;
}

void AppleVirtualPlatformGuestDeleteStrongIdentityDataCache(void) {
    pthread_mutex_lock(&gLock);
    if (gCachedIdentity) { CFRelease(gCachedIdentity); gCachedIdentity = NULL; }
    pthread_mutex_unlock(&gLock);
    LOGF("strong identity cache cleared");
}
CFDataRef AppleVirtualPlatformHostKeyDataCreate(CFErrorRef *error) { (void)error; return NULL; }
Boolean AppleVirtualPlatformHostKeyDataIsValid(CFDataRef d) { return d && CFDataGetLength(d) > 0; }
CFStringRef AppleVirtualPlatformHostKeyDataCopyUDID(CFDataRef d) { (void)d; return NULL; }
