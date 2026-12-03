// Guest-side stand-in for AppleVirtualPlatform.framework on release iOS.
// Speaks the AppleVirtualPlatformIdentityUserClient protocol directly.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <os/log.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define SHARED_SI_PATH "/private/var/tmp/avp-strongidentity.bin"
#define HOSTKEY_PATH "/AppleInternal/Library/Frameworks/AppleVirtualPlatform.framework/hostkey.bin"
// Experiment toggle: write "0" or "1" here to force options["scrtAttestation"]
// before mobileactivationd builds the BAA info. Absent file = leave untouched.
#define SCRT_OVERRIDE_PATH "/private/var/tmp/avp-scrt-override"
#define LOGF(fmt, ...) os_log(OS_LOG_DEFAULT, "[avpshim] " fmt, ##__VA_ARGS__)

CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionSynchronous = CFSTR("Synchronous");
CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionCachedOnly = CFSTR("CachedOnly");
CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionIgnoreCache = CFSTR("IgnoreCache");
CFStringRef kAppleVirtualPlatformGuestStrongIdentityOptionSynchronousTimeoutNsec = CFSTR("SynchronousTimeoutNsec");

static void log_dict(const char *tag, CFDictionaryRef dict, int depth);
static void log_plist(const char *tag, CFDataRef d);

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
    if (!s) {
        LOGF("identity service not found");
        // Say *why*: list what AppleVirtualPlatform services do exist, and
        // whether the identity virtio device (0x1a0c106b) is on the bus at all.
        // IORegistry walking here is authoritative where the capped ioreg RPC
        // is not.
        static const char *probe[] = {
            "AppleVirtualPlatformIdentityService",
            "AppleVirtualPlatformIdentityVirtioMessenger",
            "AppleVirtualPlatformARMPE",
            "AppleVirtualPlatformHostInfo",
            "AppleVirtualPlatformIO",
            "IOVirtioDevice",
            "AppleVirtIODevice",
        };
        for (size_t i = 0; i < sizeof(probe) / sizeof(probe[0]); i++) {
            io_iterator_t it = 0;
            int n = 0;
            if (IOServiceGetMatchingServices(kIOMainPortDefault,
                                             IOServiceMatching(probe[i]), &it) == KERN_SUCCESS) {
                io_object_t o;
                while ((o = IOIteratorNext(it))) { n++; IOObjectRelease(o); }
                IOObjectRelease(it);
            }
            LOGF("probe %-45s count=%d", probe[i], n);
        }
        // Walk the whole registry once for anything whose name mentions the
        // platform, so a renamed/moved service still shows up.
        io_iterator_t all = 0;
        if (IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane,
                                     kIORegistryIterateRecursively, &all) == KERN_SUCCESS) {
            io_object_t o;
            int hits = 0;
            while ((o = IOIteratorNext(all))) {
                io_name_t nm = {0};
                if (IORegistryEntryGetName(o, nm) == KERN_SUCCESS &&
                    (strstr(nm, "VirtualPlatform") || strstr(nm, "Identity"))) {
                    LOGF("registry entry: %s", nm);
                    hits++;
                }
                IOObjectRelease(o);
            }
            IOObjectRelease(all);
            LOGF("registry scan done, %d matching entries", hits);
        }
        return 0;
    }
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
    if (!r) {
        // The host takes setGuestIdentity once per VM session. The first
        // process through (akd, early) succeeds; every later one —
        // mobileactivationd above all — gets kIOReturnError. Treating that as
        // fatal aborted the call before any subsystem message was sent, which
        // is why mobileactivationd reported "Failed to send message to host"
        // and BAA could never be built. A missing device is still fatal;
        // otherwise carry on and let the message itself say whether the
        // channel works.
        LOGF("setGuestIdentity failed kr=0x%x%s", kr,
             kr == kIOReturnNoDevice ? "" : "; continuing, the host may already hold an identity");
        if (kr == kIOReturnNoDevice) return 0;
        gIdentitySet = 1;
        return 1;
    }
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


// The host rebuilds the strong identity bundle on every refresh and the bytes
// differ each time. akd signs BIKData over its copy while mobileactivationd
// obtains a certificate over its own, and the server then rejects the
// signature. Keep one copy on disk so every process sees identical bytes.
static CFDataRef shared_si_load(void) {
    FILE *f = fopen(SHARED_SI_PATH, "rb");
    if (!f) return NULL;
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

static void shared_si_store(CFDataRef d) {
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.%d", SHARED_SI_PATH, getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) { LOGF("shared cache: cannot write %s", tmp); return; }
    fwrite(CFDataGetBytePtr(d), 1, CFDataGetLength(d), f);
    fclose(f);
    chmod(tmp, 0666);
    if (rename(tmp, SHARED_SI_PATH) != 0) { unlink(tmp); LOGF("shared cache: rename failed"); return; }
    chmod(SHARED_SI_PATH, 0666);
    LOGF("shared cache: stored %ld bytes", (long)CFDataGetLength(d));
}

static CFDataRef gCachedIdentity = NULL;

CFDataRef AppleVirtualPlatformGuestCopyStrongIdentityData(CFDictionaryRef options, CFErrorRef *error) {
    // The host returns freshly built data on every refresh, and the bytes differ
    // each time. Callers fetch this more than once while assembling one
    // attestation, so handing back different bytes breaks the signature over it.
    // Cache the first answer and reuse it unless the caller asks us not to.
    int ignoreCache = 0;
    if (options) {
        LOGF("CopyStrongIdentityData options:");
        log_dict("OPT", options, 1);
        CFTypeRef v = CFDictionaryGetValue(options, kAppleVirtualPlatformGuestStrongIdentityOptionIgnoreCache);
        if (v == kCFBooleanTrue) ignoreCache = 1;
    }
    int cachedOnly = 0;
    if (options) {
        CFTypeRef c = CFDictionaryGetValue(options, kAppleVirtualPlatformGuestStrongIdentityOptionCachedOnly);
        if (c == kCFBooleanTrue) cachedOnly = 1;
    }
    if (!ignoreCache) {
        CFDataRef shared = shared_si_load();
        if (shared) {
            LOGF("strong identity %ld bytes (shared cache)", (long)CFDataGetLength(shared));
            return shared;
        }
    }
    if (cachedOnly) {
        LOGF("CachedOnly requested but no shared cache yet");
        if (error) *error = CFErrorCreate(kCFAllocatorDefault, kCFErrorDomainPOSIX, 2, NULL);
        return NULL;
    }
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
    shared_si_store(out);
    LOGF("strong identity %u bytes (fresh)", rb);
    return out;
}


// Log the shape of a plist payload so the request flow is visible in the log.
static void log_value(const char *tag, const char *key, CFTypeRef v, int depth);

static void log_dict(const char *tag, CFDictionaryRef dict, int depth) {
    CFIndex n = CFDictionaryGetCount(dict);
    const void **keys = malloc(sizeof(void *) * n);
    const void **vals = malloc(sizeof(void *) * n);
    CFDictionaryGetKeysAndValues(dict, keys, vals);
    for (CFIndex i = 0; i < n; i++) {
        char kb[160] = {0};
        if (CFGetTypeID(keys[i]) == CFStringGetTypeID())
            CFStringGetCString((CFStringRef)keys[i], kb, sizeof kb, kCFStringEncodingUTF8);
        log_value(tag, kb, vals[i], depth);
    }
    free(keys); free(vals);
}

static void log_value(const char *tag, const char *key, CFTypeRef v, int depth) {
    const char *pad = depth == 0 ? "" : (depth == 1 ? "  " : "    ");
    CFTypeID t = CFGetTypeID(v);
    if (t == CFStringGetTypeID()) {
        char vb[320] = {0};
        CFStringGetCString((CFStringRef)v, vb, sizeof vb, kCFStringEncodingUTF8);
        LOGF("%s: %s%s = \"%s\"", tag, pad, key, vb);
    } else if (t == CFDataGetTypeID()) {
        CFIndex len = CFDataGetLength((CFDataRef)v);
        const UInt8 *b = CFDataGetBytePtr((CFDataRef)v);
        char head[49] = {0};
        for (CFIndex i = 0; i < len && i < 16; i++) snprintf(head + i * 3, 4, "%02x ", b[i]);
        LOGF("%s: %s%s = <data %ld bytes: %s>", tag, pad, key, (long)len, head);
    } else if (t == CFBooleanGetTypeID()) {
        LOGF("%s: %s%s = %s", tag, pad, key, v == kCFBooleanTrue ? "true" : "false");
    } else if (t == CFNumberGetTypeID()) {
        long long n = 0; CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n);
        LOGF("%s: %s%s = %lld", tag, pad, key, n);
    } else if (t == CFDictionaryGetTypeID()) {
        LOGF("%s: %s%s = dict {", tag, pad, key);
        if (depth < 2) log_dict(tag, (CFDictionaryRef)v, depth + 1);
        LOGF("%s: %s}", tag, pad);
    } else if (t == CFArrayGetTypeID()) {
        CFIndex n = CFArrayGetCount((CFArrayRef)v);
        LOGF("%s: %s%s = <array %ld>", tag, pad, key, (long)n);
    } else {
        LOGF("%s: %s%s = <type %ld>", tag, pad, key, (long)t);
    }
}

static void log_plist(const char *tag, CFDataRef d) {
    if (!d) { LOGF("%s: (nil)", tag); return; }
    CFPropertyListRef pl = CFPropertyListCreateWithData(kCFAllocatorDefault, d, 0, NULL, NULL);
    if (!pl) { LOGF("%s: %ld bytes, not a plist", tag, (long)CFDataGetLength(d)); return; }
    if (CFGetTypeID(pl) == CFDictionaryGetTypeID()) log_dict(tag, (CFDictionaryRef)pl, 0);
    else LOGF("%s: plist of non-dict type", tag);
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
    // Keep each host round trip so the digest the host signs can be checked
    // against SHA256(RKProperties) offline.
    if (data) {
        static int reqSeq = 0;
        char path[128];
        snprintf(path, sizeof path, "/private/var/tmp/avp_req_%d_%d.plist", getpid(), reqSeq++);
        FILE *fp = fopen(path, "wb");
        if (fp) {
            fwrite(CFDataGetBytePtr(data), 1, (size_t)CFDataGetLength(data), fp);
            fclose(fp);
            LOGF("host REQ saved to %s", path);
        }
    }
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
    if (out) {
        static int repSeq = 0;
        char path[128];
        snprintf(path, sizeof path, "/private/var/tmp/avp_reply_%d_%d.plist", getpid(), repSeq++);
        FILE *fp = fopen(path, "wb");
        if (fp) {
            fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), fp);
            fclose(fp);
            LOGF("host REPLY saved to %s", path);
        }
    }
    return out;
}

void AppleVirtualPlatformGuestDeleteStrongIdentityDataCache(void) {
    pthread_mutex_lock(&gLock);
    if (gCachedIdentity) { CFRelease(gCachedIdentity); gCachedIdentity = NULL; }
    unlink(SHARED_SI_PATH);
    pthread_mutex_unlock(&gLock);
    LOGF("strong identity cache cleared");
}
CFDataRef AppleVirtualPlatformHostKeyDataCreate(CFErrorRef *error) { (void)error; return NULL; }
Boolean AppleVirtualPlatformHostKeyDataIsValid(CFDataRef d) { return d && CFDataGetLength(d) > 0; }
CFStringRef AppleVirtualPlatformHostKeyDataCopyUDID(CFDataRef d) { (void)d; return NULL; }

#if __OBJC__
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>

// The vmbaa POST is made directly by mobileactivationd over NSURLSession, so the
// only way to see what Apple is rejecting is from inside the process. Swizzle
// the task constructors and dump the body of anything going to humbug.
static void dump_req(NSURLRequest *req, const char *who) {
    NSString *u = req.URL.absoluteString;
    if (!u || [u rangeOfString:@"humb"].location == NSNotFound) return;
    NSData *body = req.HTTPBody;
    LOGF("POST %s url=%s bodyLen=%ld", who, u.UTF8String, (long)body.length);
    for (NSString *k in req.allHTTPHeaderFields)
        LOGF("POST hdr %s: %s", k.UTF8String,
             [[req.allHTTPHeaderFields[k] description] UTF8String]);
    if (!body.length) { LOGF("POST body: (empty / stream)"); return; }
    // Keep the exact bytes Apple rejects so RKPropertiesSignature can be
    // verified offline against the host leaf certificate.
    NSString *bpath = [NSString stringWithFormat:@"/private/var/tmp/vmbaa_body_%d.bin", getpid()];
    if ([body writeToFile:bpath atomically:YES])
        LOGF("POST body saved to %s (%ld bytes)", bpath.UTF8String, (long)body.length);
    else
        LOGF("POST body save FAILED");
    id pl = [NSPropertyListSerialization propertyListWithData:body options:0 format:NULL error:nil];
    if ([pl isKindOfClass:NSDictionary.class]) {
        for (id k in (NSDictionary *)pl) {
            id v = ((NSDictionary *)pl)[k];
            if ([v isKindOfClass:NSData.class]) {
                LOGF("POST body %s = <data %ld bytes>", [[k description] UTF8String], (long)[v length]);
                // RKProperties carries the device description Apple verifies the
                // signature against. Dump its identifiers to compare with the cert.
                if ([[k description] isEqualToString:@"RKProperties"]) {
                    id inner = [NSPropertyListSerialization propertyListWithData:v options:0 format:NULL error:nil];
                    if ([inner isKindOfClass:NSDictionary.class]) {
                        for (id ik in (NSDictionary *)inner) {
                            id iv = ((NSDictionary *)inner)[ik];
                            NSString *ks = [ik description];
                            if ([iv isKindOfClass:NSData.class])
                                LOGF("  RKProp %s = <data %ld: %s>", ks.UTF8String, (long)[iv length],
                                     [[iv description] substringToIndex:MIN(60u,(unsigned)[[iv description] length])].UTF8String);
                            else
                                LOGF("  RKProp %s = %s", ks.UTF8String,
                                     [[iv description] substringToIndex:MIN(120u,(unsigned)[[iv description] length])].UTF8String);
                        }
                    } else {
                        NSString *t = [[NSString alloc] initWithData:v encoding:NSUTF8StringEncoding];
                        if (t) LOGF("  RKProperties text head: %s",
                                    [t substringToIndex:MIN(300u,(unsigned)t.length)].UTF8String);
                    }
                }
            }
            else
                LOGF("POST body %s = %s", [[k description] UTF8String],
                     [[v description] substringToIndex:MIN(160u, (unsigned)[[v description] length])].UTF8String);
        }
    } else {
        NSString *txt = [[NSString alloc] initWithData:body encoding:NSUTF8StringEncoding];
        LOGF("POST body (%ld bytes): %s", (long)body.length,
             txt ? [txt substringToIndex:MIN(400u,(unsigned)txt.length)].UTF8String : "(binary)");
    }
}

// DeviceIdentity builds the attestation options in the calling process and
// hands them to mobileactivationd over XPC, so this is the first point inside
// the daemon where the real OIDSToInclude / nonce / scrtAttestation are visible.
// create_baa_info decides SIK (type 0) vs UIK (type 2) from scrtAttestation, and
// only binds an attestation nonce when the OIDs contain 8.2 or 8.11.1.
static IMP gOrigAttest;
static id hooked_copyAttest(id self, SEL _cmd, id blk, NSDictionary *options, id completion) {
    if ([options isKindOfClass:NSDictionary.class]) {
        LOGF("copyAttestationDictionary options (%ld keys):", (long)options.count);
        for (id k in options) {
            id v = options[k];
            NSString *ks = [k description];
            if ([v isKindOfClass:NSData.class])
                LOGF("  OPT %s = <data %ld bytes>", ks.UTF8String, (long)[v length]);
            else {
                NSString *vs = [v description];
                LOGF("  OPT %s = %s", ks.UTF8String,
                     [vs substringToIndex:MIN(200u, (unsigned)vs.length)].UTF8String);
            }
        }
    } else {
        LOGF("copyAttestationDictionary options: (not a dictionary)");
    }
    NSDictionary *use = options;
    FILE *f = fopen(SCRT_OVERRIDE_PATH, "r");
    if (f) {
        int want = -1;
        if (fscanf(f, "%d", &want) != 1) want = -1;
        fclose(f);
        if (want == 0 || want == 1) {
            NSMutableDictionary *m = [options isKindOfClass:NSDictionary.class]
                                       ? [options mutableCopy] : [NSMutableDictionary dictionary];
            m[@"scrtAttestation"] = @(want);
            use = m;
            LOGF("scrtAttestation forced to %d by %s", want, SCRT_OVERRIDE_PATH);
        }
    }
    return ((id (*)(id, SEL, id, id, id))gOrigAttest)(self, _cmd, blk, use, completion);
}

static IMP gOrigData, gOrigUpload;
// Wrap the completion handler too: Apple's rejection reason only exists in the
// response body, and it is the one thing the request dump cannot show.
static id wrap_handler(NSURLRequest *req, id handler) {
    NSString *u = req.URL.absoluteString;
    if (!handler || !u || [u rangeOfString:@"humb"].location == NSNotFound) return handler;
    void (^orig)(NSData *, NSURLResponse *, NSError *) = handler;
    return [^(NSData *d, NSURLResponse *r, NSError *e) {
        NSHTTPURLResponse *h = [r isKindOfClass:NSHTTPURLResponse.class] ? (NSHTTPURLResponse *)r : nil;
        LOGF("RESP status=%ld len=%ld err=%s", (long)h.statusCode, (long)d.length,
             e ? e.localizedDescription.UTF8String : "none");
        for (NSString *k in h.allHeaderFields)
            LOGF("RESP hdr %s: %s", k.UTF8String, [[h.allHeaderFields[k] description] UTF8String]);
        if (d.length) {
            NSString *p = [NSString stringWithFormat:@"/private/var/tmp/vmbaa_resp_%d.bin", getpid()];
            [d writeToFile:p atomically:YES];
            NSString *t = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
            if (t) LOGF("RESP body: %s", [t substringToIndex:MIN(800u, (unsigned)t.length)].UTF8String);
            else LOGF("RESP body saved to %s (binary)", p.UTF8String);
        }
        orig(d, r, e);
    } copy];
}

static id hooked_dataTask(id self, SEL _cmd, NSURLRequest *req, id handler) {
    dump_req(req, "dataTask");
    return ((id(*)(id, SEL, id, id))gOrigData)(self, _cmd, req, wrap_handler(req, handler));
}
static id hooked_uploadTask(id self, SEL _cmd, NSURLRequest *req, NSData *body, id handler) {
    dump_req(req, "uploadTask");
    if (body.length) LOGF("POST uploadBody %ld bytes", (long)body.length);
    return ((id(*)(id, SEL, id, id, id))gOrigUpload)(self, _cmd, req, body, wrap_handler(req, handler));
}

__attribute__((constructor))
static void avpshim_install_hooks(void) {
    Class c = NSClassFromString(@"NSURLSession");
    if (!c) return;
    SEL d = @selector(dataTaskWithRequest:completionHandler:);
    Method md = class_getInstanceMethod(c, d);
    if (md) { gOrigData = method_getImplementation(md); method_setImplementation(md, (IMP)hooked_dataTask); }
    SEL u = @selector(uploadTaskWithRequest:fromData:completionHandler:);
    Method mu = class_getInstanceMethod(c, u);
    if (mu) { gOrigUpload = method_getImplementation(mu); method_setImplementation(mu, (IMP)hooked_uploadTask); }
    LOGF("network hooks installed (data=%p upload=%p)", gOrigData, gOrigUpload);

    // Which system keys this SEP actually has. Asked from inside whichever
    // daemon loaded us, because those carry com.apple.keystore.sik.access while
    // a hand-rolled probe does not: SecKeyCopySystemKey refuses an unentitled
    // caller with CryptoTokenKit -6 regardless of whether the key exists.
    //
    // Types are SecKeySystemKeyType: 0 = SIK, 1 = GID, 2 = UIK (committed),
    // 3 = UIK (pending), 4 = DAK. create_baa_info attests type 0 when
    // scrtAttestation is set and type 2 when it is not, so whether type 2
    // exists decides if the UIK path is even reachable on this guest.
    {
        typedef void *(*scsk_t)(int, CFErrorRef *);
        scsk_t copySystemKey = (scsk_t)dlsym(RTLD_DEFAULT, "SecKeyCopySystemKey");
        if (!copySystemKey) {
            LOGF("systemkey probe: SecKeyCopySystemKey unavailable here");
        } else {
            static const char *names[] = { "0 SIK", "1 GID", "2 UIK-committed",
                                           "3 UIK-pending", "4 DAK" };
            for (int type = 0; type < 5; type++) {
                CFErrorRef err = NULL;
                void *key = copySystemKey(type, &err);
                if (key) {
                    LOGF("systemkey %-16s PRESENT", names[type]);
                    CFRelease(key);
                } else {
                    CFIndex code = err ? CFErrorGetCode(err) : 0;
                    CFStringRef dom = err ? CFErrorGetDomain(err) : NULL;
                    char d[64] = {0};
                    if (dom) CFStringGetCString(dom, d, sizeof d, kCFStringEncodingUTF8);
                    LOGF("systemkey %-16s absent (%s %ld)", names[type], d, (long)code);
                    if (err) CFRelease(err);
                }
            }
        }
    }

    Class mad = NSClassFromString(@"MobileActivationDaemon");
    SEL a = NSSelectorFromString(@"copyAttestationDictionaryWithCompletionBlock:options:completion:");
    Method ma = mad ? class_getInstanceMethod(mad, a) : NULL;
    if (ma) {
        gOrigAttest = method_getImplementation(ma);
        method_setImplementation(ma, (IMP)hooked_copyAttest);
        LOGF("attestation hook installed (orig=%p)", gOrigAttest);
    } else {
        LOGF("attestation hook NOT installed (MobileActivationDaemon found=%d)", mad != nil);
    }
}
#endif
