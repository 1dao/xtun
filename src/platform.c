#include "xtun.h"
#include "xsock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <iphlpapi.h>
#include <netioapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <mmsystem.h>

struct XtDevice {
    HMODULE dll;
    HANDLE dll_file, dll_directory;
    WCHAR dll_path[2048];
    void *adapter, *session;
    void *(WINAPI *CreateAdapter)(LPCWSTR, LPCWSTR, const GUID *);
    void (WINAPI *CloseAdapter)(void *);
    void (WINAPI *GetAdapterLUID)(void *, NET_LUID *);
    void *(WINAPI *StartSession)(void *, DWORD);
    void (WINAPI *EndSession)(void *);
    HANDLE (WINAPI *GetReadWaitEvent)(void *);
    BYTE *(WINAPI *ReceivePacket)(void *, DWORD *);
    void (WINAPI *ReleaseReceivePacket)(void *, BYTE *);
    BYTE *(WINAPI *AllocateSendPacket)(void *, DWORD);
    void (WINAPI *SendPacket)(void *, BYTE *);
    HANDLE stop, room, thread;
    SOCKET_T wake[2];
    CRITICAL_SECTION lock;
    NET_LUID luid;
    MIB_UNICASTIPADDRESS_ROW address;
    MIB_IPFORWARD_ROW2 routes[XT_MAX_ROUTES + 3]; unsigned route_count;
    int address_set, failed;
    XtDeviceStats stats;
    unsigned head, count;
    struct { DWORD n; BYTE bytes[XT_MTU_MAX]; } queue[64];
};
/* GetTickCount64 quantizes to the 15.6ms system tick; timeBeginPeriod does not refine it. */
uint64_t xt_now(void) {
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (uint64_t)(counter.QuadPart * 1000 / frequency.QuadPart);
}
/* Without this, WSAPoll rounds a 5ms timeout up to the system tick. */
void xt_time_begin(void) { timeBeginPeriod(1); }
void xt_time_end(void) { timeEndPeriod(1); }
int xt_random(void *out, size_t n) { return n <= ULONG_MAX && BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0; }
int xt_key_write(const char *path, const void *data, size_t n) {
    WCHAR wide[2048]; PSECURITY_DESCRIPTOR sd = NULL;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 2048) ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)", SDDL_REVISION_1, &sd, NULL)) return 0;
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    HANDLE f = CreateFileW(wide, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(sd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0; int ok = WriteFile(f, data, (DWORD)n, &written, NULL) && written == n;
    CloseHandle(f); return ok;
}
static void on_signal(int sig) { (void)sig; xt_stop = 1; }
static BOOL WINAPI console_signal(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) { xt_stop = 1; return TRUE; }
    return FALSE;
}
void xt_install_signals(void) { signal(SIGINT, on_signal); signal(SIGTERM, on_signal); SetConsoleCtrlHandler(console_signal, TRUE); }
static int wake_init(XtDevice *d, char error[256]) {
    if (xsock_socketpair(error, d->wake) != XSOCK_OK) return 0;
    return xsock_set_nonblock(error, d->wake[0]) == XSOCK_OK &&
           xsock_set_nonblock(error, d->wake[1]) == XSOCK_OK;
}
/* Called under lock. One byte represents each empty-to-nonempty transition;
 * xt_device_read drains notifications under the same lock when the queue empties. */
static void wake_signal(XtDevice *d) {
    if (send(d->wake[0], "x", 1, 0) != 1) {
        if (WSAGetLastError() == WSAEWOULDBLOCK) return; /* already signalled */
        d->failed = 1;
        shutdown(d->wake[0], SD_SEND); /* EOF also wakes the main loop */
    }
}
static void reader_failed(XtDevice *d) {
    EnterCriticalSection(&d->lock);
    d->failed = 1;
    if (!d->count) wake_signal(d);
    LeaveCriticalSection(&d->lock);
}
static DWORD WINAPI reader(void *p) {
    XtDevice *d = p; HANDLE waits[2] = {d->stop, d->GetReadWaitEvent(d->session)};
    while (WaitForSingleObject(d->stop, 0) == WAIT_TIMEOUT) {
        /* Leave the backlog in the 4 MB Wintun ring instead of discarding it
         * here: this queue holds 64 packets, the ring holds thousands. */
        EnterCriticalSection(&d->lock);
        unsigned queued = d->count;
        LeaveCriticalSection(&d->lock);
        if (queued >= 64) {
            HANDLE room[2] = {d->stop, d->room};
            if (WaitForMultipleObjects(2, room, FALSE, INFINITE) == WAIT_FAILED) {
                reader_failed(d); break;
            }
            continue;
        }
        DWORD n; BYTE *packet = d->ReceivePacket(d->session, &n);
        if (!packet) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) { reader_failed(d); break; }
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_FAILED) {
                reader_failed(d); break;
            }
            continue;
        }
        EnterCriticalSection(&d->lock);
        /* Only this thread enqueues, so the space checked above still holds. */
        if (n <= XT_MTU_MAX) {
            unsigned tail = (d->head+d->count) % 64;
            memcpy(d->queue[tail].bytes, packet, n); d->queue[tail].n = n; ++d->count;
            if (d->count == 1) wake_signal(d);
        } else ++d->stats.oversize;
        LeaveCriticalSection(&d->lock);
        d->ReleaseReceivePacket(d->session, packet);
    }
    return 0;
}
/* Extract the exact signed resource into a fresh directory. Keep both the
 * file and directory locked against replacement until the DLL is unloaded. */
static int load_wintun(XtDevice *d) {
    HRSRC resource = FindResourceW(NULL, L"XTUN_WINTUN", MAKEINTRESOURCEW(10));
    if (!resource) return 0;
    DWORD size = SizeofResource(NULL, resource);
    const void *bytes = LockResource(LoadResource(NULL, resource));
    if (!size || !bytes) return 0;
    WCHAR temp[2048]; unsigned char random[16];
    DWORD n = GetTempPathW(2048, temp);
    if (!n || n > 1950 || !xt_random(random, sizeof(random))) return 0;
    wcscpy(d->dll_path, temp);
    wcscat(d->dll_path, L"xtun-wintun-");
    for (unsigned i = 0; i < sizeof(random); ++i)
        swprintf(d->dll_path + n + 12 + i*2, 3, L"%02x", random[i]);
    /* The random directory name avoids collisions between GUI workers. */
    if (!CreateDirectoryW(d->dll_path, NULL)) { d->dll_path[0] = 0; return 0; }
    d->dll_directory = CreateFileW(d->dll_path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (d->dll_directory == INVALID_HANDLE_VALUE) { d->dll_directory = NULL; return 0; }
    wcscat(d->dll_path, L"\\wintun.dll");
    d->dll_file = CreateFileW(d->dll_path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (d->dll_file == INVALID_HANDLE_VALUE) { d->dll_file = NULL; return 0; }
    DWORD written;
    if (!WriteFile(d->dll_file, bytes, size, &written, NULL) || written != size ||
        !FlushFileBuffers(d->dll_file)) return 0;
    CloseHandle(d->dll_file);
    d->dll_file = CreateFileW(d->dll_path, GENERIC_READ, FILE_SHARE_READ,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (d->dll_file == INVALID_HANDLE_VALUE) { d->dll_file = NULL; return 0; }
    LARGE_INTEGER actual;
    if (!GetFileSizeEx(d->dll_file, &actual) || actual.QuadPart != size) return 0;
    for (DWORD at = 0; at < size;) {
        unsigned char chunk[4096]; DWORD got, want = size-at;
        if (want > sizeof(chunk)) want = sizeof(chunk);
        if (!ReadFile(d->dll_file, chunk, want, &got, NULL) || got != want ||
            memcmp(chunk, (const unsigned char *)bytes+at, want)) return 0;
        at += want;
    }
    d->dll = LoadLibraryExW(d->dll_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    return d->dll != NULL;
}
XtDevice *xt_device_open(const XtConfig *c, char error[256]) {
    XtDevice *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->wake[0] = d->wake[1] = INVALID_SOCKET_VAL;
    InitializeCriticalSection(&d->lock);
    WCHAR name[32];
    if (!load_wintun(d)) goto bad;
#define LOAD(name) do { FARPROC proc = GetProcAddress(d->dll, "Wintun" #name); memcpy(&d->name, &proc, sizeof(proc)); if (!d->name) goto bad; } while (0)
    LOAD(CreateAdapter); LOAD(CloseAdapter); LOAD(GetAdapterLUID); LOAD(StartSession); LOAD(EndSession);
    LOAD(GetReadWaitEvent); LOAD(ReceivePacket); LOAD(ReleaseReceivePacket); LOAD(AllocateSendPacket); LOAD(SendPacket);
#undef LOAD
    if (!MultiByteToWideChar(CP_UTF8, 0, c->name, -1, name, 32)) goto bad;
    d->adapter = d->CreateAdapter(name, L"XTun", NULL);
    if (!d->adapter) goto bad;
    d->GetAdapterLUID(d->adapter, &d->luid);
    d->session = d->StartSession(d->adapter, 0x400000);
    if (!d->session) goto bad;
    InitializeUnicastIpAddressEntry(&d->address);
    d->address.InterfaceLuid = d->luid;
    d->address.Address.si_family = AF_INET;
    d->address.Address.Ipv4.sin_addr.s_addr = htonl(c->address);
    d->address.OnLinkPrefixLength = 32;
    d->address.DadState = IpDadStatePreferred;
    DWORD status = CreateUnicastIpAddressEntry(&d->address);
    if (status != NO_ERROR) { SetLastError(status); goto bad; }
    d->address_set = 1;
    MIB_IPINTERFACE_ROW iface;
    InitializeIpInterfaceEntry(&iface); iface.Family = AF_INET; iface.InterfaceLuid = d->luid;
    status = GetIpInterfaceEntry(&iface);
    if (status != NO_ERROR) { SetLastError(status); goto bad; }
    iface.NlMtu = XT_MTU; iface.SitePrefixLength = 0; iface.UseAutomaticMetric = FALSE; iface.Metric = 5;
    iface.DadTransmits = 0; iface.RouterDiscoveryBehavior = RouterDiscoveryDisabled;
    status = SetIpInterfaceEntry(&iface);
    if (status != NO_ERROR) { SetLastError(status); goto bad; }
    d->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!d->stop) goto bad;
    d->room = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!d->room) goto bad;
    if (!wake_init(d, error)) goto bad;
    d->thread = CreateThread(NULL, 0, reader, d, 0, NULL);
    if (!d->thread) goto bad;
    return d;
bad:
    snprintf(error, 256, "Windows error %lu (embedded Wintun extraction/loading and administrator access required)", GetLastError());
    xt_device_close(d); return NULL;
}
static DWORD add_route(XtDevice *d, NET_LUID luid, uint32_t network, UINT8 prefix,
                       SOCKADDR_INET next_hop, ULONG metric) {
    MIB_IPFORWARD_ROW2 route;
    InitializeIpForwardEntry(&route);
    route.InterfaceLuid = luid;
    route.DestinationPrefix.Prefix.si_family = AF_INET;
    route.DestinationPrefix.Prefix.Ipv4.sin_addr.s_addr = htonl(network);
    route.DestinationPrefix.PrefixLength = prefix;
    route.NextHop = next_hop;
    route.Metric = metric;
    route.Protocol = MIB_IPPROTO_NETMGMT;
    DWORD status = CreateIpForwardEntry2(&route);
    if (status == NO_ERROR) d->routes[d->route_count++] = route;
    return status;
}
static void remove_routes(XtDevice *d) {
    while (d->route_count) {
        DWORD status = DeleteIpForwardEntry2(&d->routes[--d->route_count]);
        if (status != NO_ERROR && status != ERROR_NOT_FOUND)
            fprintf(stderr, "route cleanup failed: %lu\n", status);
    }
}
static DWORD best_route(uint32_t ip, MIB_IPFORWARD_ROW2 *route) {
    SOCKADDR_INET dest = {0}, source;
    dest.si_family = AF_INET;
    dest.Ipv4.sin_addr.s_addr = htonl(ip);
    DWORD index;
    DWORD status = GetBestInterfaceEx((struct sockaddr *)&dest, &index);
    if (status != NO_ERROR) return status;
    return GetBestRoute2(NULL, index, NULL, &dest, 0, route, &source);
}
static DWORD set_adapter_dns(XtDevice *d, uint32_t ip) {
    /* Windows SDK DNS_INTERFACE_SETTINGS v1, absent in older MinGW headers. */
    struct {
        ULONG Version;
        ULONG64 Flags;
        PWSTR Domain, NameServer, SearchList;
        ULONG RegistrationEnabled, RegisterAdapterName, EnableLLMNR, QueryAdapterName;
        PWSTR ProfileNameServer;
    } settings = {0};
    typedef DWORD (WINAPI *SetDnsSettings)(GUID, const void *);
    HMODULE dll = GetModuleHandleW(L"iphlpapi.dll");
    FARPROC proc = dll ? GetProcAddress(dll, "SetInterfaceDnsSettings") : NULL;
    if (!proc) return ERROR_NOT_SUPPORTED;
    SetDnsSettings set_dns;
    memcpy(&set_dns, &proc, sizeof(set_dns));
    GUID guid;
    DWORD status = ConvertInterfaceLuidToGuid(&d->luid, &guid);
    if (status != NO_ERROR) return status;
    WCHAR name[16];
    if (swprintf(name, sizeof(name)/sizeof(*name), L"%u.%u.%u.%u",
                 ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u) < 0)
        return ERROR_INVALID_PARAMETER;
    settings.Version = 1;
    settings.Flags = 0x0002; /* DNS_SETTING_NAMESERVER */
    settings.NameServer = name;
    return set_dns(guid, &settings);
}
int xt_device_routes(XtDevice *d, const XtConfig *c, char error[256]) {
    SOCKADDR_INET on_link = {0};
    on_link.si_family = AF_INET;
    DWORD status;
    NET_LUID outer_luid = {0};
    const char *operation = "endpoint route lookup";
    if (c->full_tunnel) {
        MIB_IPFORWARD_ROW2 outer;
        status = best_route(c->endpoint_address, &outer);
        if (status != NO_ERROR) goto bad;
        if (outer.InterfaceLuid.Value == d->luid.Value) { status = ERROR_INVALID_PARAMETER; goto bad; }
        outer_luid = outer.InterfaceLuid;
        if (outer.DestinationPrefix.PrefixLength != 32) {
            operation = "endpoint route creation";
            status = add_route(d, outer.InterfaceLuid, c->endpoint_address, 32, outer.NextHop, outer.Metric);
            if (status != NO_ERROR) goto bad;
        }
    }
    operation = "tunnel route creation";
    for (unsigned i = 0; i < c->route_count; ++i) {
        const XtRoute *r = &c->routes[i];
        status = add_route(d, d->luid, r->network, (UINT8)r->prefix, on_link, 5);
        if (status != NO_ERROR) goto bad;
    }
    if (c->full_tunnel) {
        /* Cover the original default without replacing it or changing its metric. */
        status = add_route(d, d->luid, 0, 1, on_link, 5);
        if (status != NO_ERROR) goto bad;
        status = add_route(d, d->luid, 0x80000000u, 1, on_link, 5);
        if (status != NO_ERROR) goto bad;
        MIB_IPFORWARD_ROW2 route;
        operation = "endpoint route verification";
        status = best_route(c->endpoint_address, &route);
        if (status != NO_ERROR) goto bad;
        if (route.InterfaceLuid.Value != outer_luid.Value || route.DestinationPrefix.PrefixLength != 32) {
            status = ERROR_INVALID_PARAMETER; goto bad;
        }
        if (c->dns_address) {
            operation = "DNS route verification";
            status = best_route(c->dns_address, &route);
            if (status != NO_ERROR) goto bad;
            if (route.InterfaceLuid.Value != d->luid.Value) { status = ERROR_INVALID_PARAMETER; goto bad; }
            operation = "Wintun DNS setup";
            status = set_adapter_dns(d, c->dns_address);
            if (status != NO_ERROR) goto bad;
        }
    }
    return 1;
bad:
    snprintf(error, 256, "%s failed: %lu", operation, status);
    remove_routes(d);
    return 0;
}
int xt_device_read(XtDevice *d, void *out, size_t cap) {
    int n = 0; EnterCriticalSection(&d->lock);
    if (d->failed) n = -1;
    else if (d->count) {
        n = (int)d->queue[d->head].n;
        if ((size_t)n <= cap) memcpy(out, d->queue[d->head].bytes, (size_t)n); else n = -1;
        d->head = (d->head+1) % 64; --d->count;
        if (d->count == 63) SetEvent(d->room);
    }
    if (!d->count && !d->failed) {
        char tokens[64]; int rc;
        do { rc = recv(d->wake[1], tokens, sizeof(tokens), 0); } while (rc > 0);
        if (!rc || WSAGetLastError() != WSAEWOULDBLOCK) { d->failed = 1; n = -1; }
        /* A successful TCP send need not be readable yet. Any late token is
         * drained by the next empty read, rather than treated as a TUN error. */
    }
    LeaveCriticalSection(&d->lock); return n;
}
uintptr_t xt_device_fd(const XtDevice *d) { return (uintptr_t)d->wake[1]; }
int xt_device_set_mtu(XtDevice *d, unsigned mtu, char error[256]) {
    if (mtu < XT_MTU || mtu > XT_MTU_MAX) { snprintf(error, 256, "invalid inner MTU"); return 0; }
    MIB_IPINTERFACE_ROW iface;
    InitializeIpInterfaceEntry(&iface); iface.Family = AF_INET; iface.InterfaceLuid = d->luid;
    DWORD status = GetIpInterfaceEntry(&iface);
    if (status == NO_ERROR) { iface.NlMtu = mtu; status = SetIpInterfaceEntry(&iface); }
    if (status != NO_ERROR) { snprintf(error, 256, "Windows MTU error %lu", status); return 0; }
    return 1;
}
int xt_device_write(XtDevice *d, const void *bytes, size_t n) {
    BYTE *packet = d->AllocateSendPacket(d->session, (DWORD)n);
    if (!packet) {
        DWORD error = GetLastError();
        EnterCriticalSection(&d->lock);
        if (error == ERROR_BUFFER_OVERFLOW) ++d->stats.write_ring_full;
        else ++d->stats.write_error;
        LeaveCriticalSection(&d->lock);
        return 0;
    }
    memcpy(packet, bytes, n); d->SendPacket(d->session, packet); return (int)n;
}
XtDeviceStats xt_device_stats(XtDevice *d) {
    if (!d) return (XtDeviceStats){0};
    EnterCriticalSection(&d->lock);
    XtDeviceStats stats = d->stats;
    LeaveCriticalSection(&d->lock);
    return stats;
}
void xt_device_close(XtDevice *d) {
    if (!d) return;
    if (d->stop) SetEvent(d->stop);
    if (d->thread) { WaitForSingleObject(d->thread, INFINITE); CloseHandle(d->thread); }
    if (d->stop) CloseHandle(d->stop);
    if (d->room) CloseHandle(d->room);
    if (d->wake[0] != INVALID_SOCKET_VAL) CLOSE_SOCKET(d->wake[0]);
    if (d->wake[1] != INVALID_SOCKET_VAL) CLOSE_SOCKET(d->wake[1]);
    remove_routes(d);
    if (d->address_set) DeleteUnicastIpAddressEntry(&d->address);
    if (d->session) d->EndSession(d->session);
    if (d->adapter) d->CloseAdapter(d->adapter);
    if (d->dll) FreeLibrary(d->dll);
    if (d->dll_file) CloseHandle(d->dll_file);
    if (d->dll_path[0]) {
        WCHAR *slash = wcsrchr(d->dll_path, L'\\');
        if (slash && !wcscmp(slash+1, L"wintun.dll")) {
            DeleteFileW(d->dll_path); *slash = 0;
        }
        if (d->dll_directory) CloseHandle(d->dll_directory);
        RemoveDirectoryW(d->dll_path);
    }
    DeleteCriticalSection(&d->lock); free(d);
}
#else
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <net/if.h>
#ifdef __APPLE__
#include <sys/kern_control.h>
#include <sys/sys_domain.h>
#include <sys/uio.h>
#include <net/route.h>
#include <net/if_utun.h>
#include <SystemConfiguration/SystemConfiguration.h>
#else
#include <sys/syscall.h>
#include <linux/if_tun.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#endif

struct XtDevice {
    int fd, index;
    char name[IFNAMSIZ];
#ifdef __APPLE__
    uint32_t local;
    SCDynamicStoreRef dns_store;
    uint32_t endpoint, gateway;
    int uplink;
#endif
    XtRoute routes[XT_MAX_ROUTES];
    unsigned route_count;
};
uint64_t xt_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000; }
/* CLOCK_MONOTONIC is already ns-resolution and poll timeouts are hrtimer-backed. */
void xt_time_begin(void) { }
void xt_time_end(void) { }
int xt_random(void *out, size_t n) {
#ifdef __APPLE__
    arc4random_buf(out, n);
    return 1;
#else
    size_t at = 0;
#ifdef SYS_getrandom
    /* Use the kernel API directly: older glibc has no getrandom wrapper or
       sys/random.h even on kernels that implement the system call. */
    while (at < n) {
        size_t chunk = n-at < 256 ? n-at : 256;
        ssize_t got = syscall(SYS_getrandom, (char *)out+at, chunk, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && errno == ENOSYS) break;
        if (got <= 0) return 0;
        at += (size_t)got;
    }
#endif
    if (at == n) return 1;
    /* Pre-getrandom kernels: use the blocking kernel entropy device rather
       than risk uninitialized /dev/urandom output during early boot. This
       path is used for key generation, so waiting for entropy is intentional. */
    int fd;
    do { fd = open("/dev/random", O_RDONLY|O_CLOEXEC); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return 0;
    int ok = 1;
    while (at < n) {
        size_t chunk = n-at < 256 ? n-at : 256;
        ssize_t got = read(fd, (char *)out+at, chunk);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { ok = 0; break; }
        at += (size_t)got;
    }
    if (close(fd)) ok = 0;
    return ok;
#endif
}
int xt_key_write(const char *path, const void *data, size_t n) {
    int f = open(path, O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC, 0600);
    if (f < 0) return 0;
    ssize_t written = write(f, data, n); int ok = written == (ssize_t)n;
    if (close(f)) ok = 0;
    return ok;
}
static void on_signal(int sig) { (void)sig; xt_stop = 1; }
void xt_install_signals(void) { signal(SIGINT, on_signal); signal(SIGTERM, on_signal); }
#ifdef __APPLE__
static struct sockaddr_in ipv4_address(uint32_t ip) {
    struct sockaddr_in a = {0};
    a.sin_len = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    return a;
}

static int mac_route(int index, uint32_t gateway, int via, const XtRoute *r, int add) {
    struct {
        struct rt_msghdr header;
        struct sockaddr_in dst, gateway, mask;
    } msg = {0};
    msg.header.rtm_version = RTM_VERSION;
    msg.header.rtm_type = add ? RTM_ADD : RTM_DELETE;
    msg.header.rtm_index = index;
    msg.header.rtm_flags = RTF_UP | RTF_STATIC | (via ? RTF_GATEWAY : 0);
    msg.header.rtm_addrs = RTA_DST | RTA_GATEWAY;
    msg.header.rtm_msglen = sizeof(msg);
    msg.dst = ipv4_address(r->network);
    msg.gateway = ipv4_address(gateway);
    if (r->prefix == 32) {
        msg.header.rtm_flags |= RTF_HOST;
        msg.header.rtm_msglen -= sizeof(msg.mask);
    } else {
        msg.header.rtm_addrs |= RTA_NETMASK;
        msg.mask = ipv4_address(r->mask);
    }
    int fd = socket(PF_ROUTE, SOCK_RAW, 0);
    if (fd < 0) return 0;
    int ok = write(fd, &msg, msg.header.rtm_msglen) == msg.header.rtm_msglen;
    int saved = errno;
    close(fd);
    errno = saved;
    return ok;
}

static int route_change(XtDevice *d, const XtRoute *r, int add) {
    return mac_route(d->index, d->local, 0, r, add);
}

typedef struct { int index, host; uint32_t gateway; int cloned; } MacPath;

/* Darwin packs routing socket addresses on 4-byte boundaries, even on LP64. */
static int mac_lookup(uint32_t ip, MacPath *path) {
    struct { struct rt_msghdr h; struct sockaddr_in dst; } req = {0};
    req.h.rtm_msglen = sizeof(req);
    req.h.rtm_version = RTM_VERSION;
    req.h.rtm_type = RTM_GET;
    req.h.rtm_seq = 1;
    req.h.rtm_addrs = RTA_DST;
    req.dst = ipv4_address(ip);
    int fd = socket(PF_ROUTE, SOCK_RAW, 0);
    if (fd < 0) return 0;
    struct timeval timeout = {2, 0};
    int ok = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        write(fd, &req, sizeof(req)) != sizeof(req)) goto done;
    for (int i = 0; i < 128; ++i) {
        unsigned char buf[4096];
        struct rt_msghdr h;
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) goto done;
        if ((size_t)n < sizeof(h)) continue;
        memcpy(&h, buf, sizeof(h));
        if (h.rtm_type != RTM_GET || h.rtm_pid != getpid() || h.rtm_seq != 1) continue;
        if (h.rtm_errno) { errno = h.rtm_errno; goto done; }
        errno = ENETUNREACH;
        if (!h.rtm_index || (h.rtm_flags & (RTF_REJECT | RTF_BLACKHOLE)) ||
            h.rtm_msglen > n || h.rtm_msglen < sizeof(h)) goto done;
        *path = (MacPath){h.rtm_index, !!(h.rtm_flags & RTF_HOST), 0,
                          !!(h.rtm_flags & RTF_WASCLONED)};
        if (h.rtm_flags & RTF_GATEWAY) {
            if (!(h.rtm_addrs & RTA_DST) || !(h.rtm_addrs & RTA_GATEWAY) ||
                h.rtm_msglen <= sizeof(h)) goto done;
            size_t off = sizeof(h) + ((buf[sizeof(h)] + 3u) & ~3u);
            struct sockaddr_in gw;
            if (off + sizeof(gw) > h.rtm_msglen) goto done;
            memcpy(&gw, buf + off, sizeof(gw));
            if (gw.sin_family != AF_INET || gw.sin_len < sizeof(gw)) goto done;
            path->gateway = ntohl(gw.sin_addr.s_addr);
        }
        ok = 1;
        goto done;
    }
    errno = ETIMEDOUT;
done:
    {
        int saved = errno;
        close(fd);
        errno = saved;
    }
    return ok;
}

static CFDictionaryRef mac_dict(const void **keys, const void **values, CFIndex count) {
    return CFDictionaryCreate(NULL, keys, values, count,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static int mac_store_add(XtDevice *d, CFStringRef suffix, CFDictionaryRef dict) {
    CFStringRef key;
    int ok;
    if (!dict) return 0;
    key = CFStringCreateWithFormat(NULL, NULL,
        CFSTR("State:/Network/Service/XTun-%d-%d/%@"), getpid(), d->index, suffix);
    ok = key && SCDynamicStoreAddTemporaryValue(d->dns_store, key, dict);
    if (key) CFRelease(key);
    return ok;
}

/* Temporary values belong to this session and disappear when it closes.
   configd ignores a DNS-only synthetic service, so publish IPv4 as well. */
static int mac_dns(XtDevice *d, uint32_t ip) {
    struct sockaddr_in dns_addr = ipv4_address(ip), local_addr = ipv4_address(d->local);
    char dns_text[INET_ADDRSTRLEN], local_text[INET_ADDRSTRLEN];
    CFStringRef dns_ip = NULL, local_ip = NULL, iface = NULL;
    CFStringRef mask = CFSTR("255.255.255.255"), catch_all = CFSTR("");
    CFArrayRef dns_list = NULL, match = NULL, local_list = NULL, masks = NULL;
    CFDictionaryRef service = NULL, ipv4 = NULL, dns = NULL;
    CFNumberRef order = NULL;
    int search = 1, ok = 0;
    if (!inet_ntop(AF_INET, &dns_addr.sin_addr, dns_text, sizeof(dns_text)) ||
        !inet_ntop(AF_INET, &local_addr.sin_addr, local_text, sizeof(local_text))) return 0;
    d->dns_store = SCDynamicStoreCreate(NULL, CFSTR("XTun"), NULL, NULL);
    if (!d->dns_store) return 0;
    dns_ip = CFStringCreateWithCString(NULL, dns_text, kCFStringEncodingASCII);
    local_ip = CFStringCreateWithCString(NULL, local_text, kCFStringEncodingASCII);
    iface = CFStringCreateWithCString(NULL, d->name, kCFStringEncodingASCII);
    dns_list = dns_ip ? CFArrayCreate(NULL, (const void **)&dns_ip, 1, &kCFTypeArrayCallBacks) : NULL;
    match = CFArrayCreate(NULL, (const void **)&catch_all, 1, &kCFTypeArrayCallBacks);
    local_list = local_ip ? CFArrayCreate(NULL, (const void **)&local_ip, 1, &kCFTypeArrayCallBacks) : NULL;
    masks = CFArrayCreate(NULL, (const void **)&mask, 1, &kCFTypeArrayCallBacks);
    order = CFNumberCreate(NULL, kCFNumberIntType, &search);
    if (dns_list && match && local_list && masks && iface && order) {
        /* The public SDK omits the PrimaryRank schema constants. */
        const void *service_keys[] = {CFSTR("PrimaryRank")};
        const void *service_vals[] = {CFSTR("Never")};
        const void *ipv4_keys[] = {kSCPropNetIPv4Addresses, kSCPropNetIPv4SubnetMasks,
            kSCPropNetIPv4Router, kSCPropInterfaceName};
        const void *ipv4_vals[] = {local_list, masks, local_ip, iface};
        const void *dns_keys[] = {kSCPropNetDNSServerAddresses, kSCPropNetDNSSupplementalMatchDomains,
            kSCPropNetDNSSearchOrder};
        const void *dns_vals[] = {dns_list, match, order};
        service = mac_dict(service_keys, service_vals, 1);
        ipv4 = mac_dict(ipv4_keys, ipv4_vals, 4);
        dns = mac_dict(dns_keys, dns_vals, 3);
        ok = mac_store_add(d, CFSTR("Service"), service) &&
             mac_store_add(d, CFSTR("IPv4"), ipv4) &&
             mac_store_add(d, CFSTR("DNS"), dns);
    }
    if (dns) CFRelease(dns);
    if (ipv4) CFRelease(ipv4);
    if (service) CFRelease(service);
    if (order) CFRelease(order);
    if (masks) CFRelease(masks);
    if (local_list) CFRelease(local_list);
    if (match) CFRelease(match);
    if (dns_list) CFRelease(dns_list);
    if (iface) CFRelease(iface);
    if (local_ip) CFRelease(local_ip);
    if (dns_ip) CFRelease(dns_ip);
    if (!ok) {
        CFRelease(d->dns_store);
        d->dns_store = NULL;
    }
    return ok;
}

#include "mac_routes.inl"

XtDevice *xt_device_open(const XtConfig *c, char error[256]) {
    XtDevice *d = calloc(1, sizeof(*d));
    if (!d) { snprintf(error, 256, "out of memory"); return NULL; }
    d->fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
    if (d->fd < 0 || fcntl(d->fd, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(d->fd, F_SETFL, O_NONBLOCK) < 0) goto bad;
    struct ctl_info info = {0};
    strlcpy(info.ctl_name, UTUN_CONTROL_NAME, sizeof(info.ctl_name));
    if (ioctl(d->fd, CTLIOCGINFO, &info)) goto bad;
    struct sockaddr_ctl ctl = {0};
    ctl.sc_len = sizeof(ctl);
    ctl.sc_family = AF_SYSTEM;
    ctl.ss_sysaddr = AF_SYS_CONTROL;
    ctl.sc_id = info.ctl_id;
    socklen_t len = sizeof(d->name);
    if (connect(d->fd, (struct sockaddr *)&ctl, sizeof(ctl)) ||
        getsockopt(d->fd, SYSPROTO_CONTROL, UTUN_OPT_IFNAME, d->name, &len)) goto bad;
    d->index = if_nametoindex(d->name);
    if (!d->index) goto bad;
    d->local = c->address;
    struct ifaliasreq req = {0};
    strlcpy(req.ifra_name, d->name, sizeof(req.ifra_name));
    struct sockaddr_in local = ipv4_address(c->address);
    struct sockaddr_in peer = ipv4_address(c->peer_address);
    struct sockaddr_in mask = ipv4_address(UINT32_MAX);
    memcpy(&req.ifra_addr, &local, sizeof(local));
    memcpy(&req.ifra_broadaddr, &peer, sizeof(peer));
    memcpy(&req.ifra_mask, &mask, sizeof(mask));
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) goto bad;
    int rc = ioctl(s, SIOCAIFADDR, &req);
    struct ifreq flags = {0};
    strlcpy(flags.ifr_name, d->name, sizeof(flags.ifr_name));
    if (!rc) rc = ioctl(s, SIOCGIFFLAGS, &flags);
    if (!rc && !(flags.ifr_flags & IFF_UP)) {
        flags.ifr_flags |= IFF_UP;
        rc = ioctl(s, SIOCSIFFLAGS, &flags);
    }
    int saved = errno;
    close(s);
    errno = saved;
    if (rc) goto bad;
    if (!xt_device_set_mtu(d, XT_MTU, error)) { xt_device_close(d); return NULL; }
    fprintf(stderr, "interface %s (name=%s)\n", d->name, c->name);
    return d;
bad:
    snprintf(error, 256, "utun: %s", strerror(errno));
    xt_device_close(d);
    return NULL;
}
#else
static int route_change(XtDevice *d, const XtRoute *r, int add) {
    struct {
        struct nlmsghdr h;
        struct rtmsg msg;
        unsigned char attrs[64];
    } request = {0};
    request.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
    request.h.nlmsg_type = add ? RTM_NEWROUTE : RTM_DELROUTE;
    request.h.nlmsg_flags = NLM_F_REQUEST|NLM_F_ACK|(add ? NLM_F_CREATE|NLM_F_EXCL : 0);
    request.h.nlmsg_seq = 1;
    request.msg.rtm_family = AF_INET; request.msg.rtm_dst_len = (unsigned char)r->prefix;
    request.msg.rtm_table = RT_TABLE_MAIN; request.msg.rtm_protocol = RTPROT_STATIC;
    request.msg.rtm_scope = RT_SCOPE_LINK; request.msg.rtm_type = RTN_UNICAST;
    struct rtattr *a = (void *)((unsigned char *)&request + NLMSG_ALIGN(request.h.nlmsg_len));
    a->rta_type = RTA_DST; a->rta_len = RTA_LENGTH(4); uint32_t network = htonl(r->network);
    memcpy(RTA_DATA(a), &network, 4); request.h.nlmsg_len = NLMSG_ALIGN(request.h.nlmsg_len)+RTA_ALIGN(a->rta_len);
    a = (void *)((unsigned char *)&request + NLMSG_ALIGN(request.h.nlmsg_len));
    a->rta_type = RTA_OIF; a->rta_len = RTA_LENGTH(sizeof(d->index)); memcpy(RTA_DATA(a), &d->index, sizeof(d->index));
    request.h.nlmsg_len = NLMSG_ALIGN(request.h.nlmsg_len)+RTA_ALIGN(a->rta_len);
    int fd = socket(AF_NETLINK, SOCK_RAW|SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return 0;
    struct timeval timeout = {2,0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    struct sockaddr_nl address = {0}; address.nl_family = AF_NETLINK;
    int ok = 0;
    if (sendto(fd, &request, request.h.nlmsg_len, 0, (void *)&address, sizeof(address)) == (ssize_t)request.h.nlmsg_len) {
        unsigned char response[4096]; ssize_t n = recv(fd, response, sizeof(response), 0);
        for (struct nlmsghdr *h = (void *)response; n > 0 && NLMSG_OK(h,n); h = NLMSG_NEXT(h,n))
            if (h->nlmsg_type == NLMSG_ERROR && h->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
                int code = ((struct nlmsgerr *)NLMSG_DATA(h))->error;
                ok = code == 0; if (code) errno = -code; break;
            }
    }
    int saved = errno; close(fd); errno = saved; return ok;
}
XtDevice *xt_device_open(const XtConfig *c, char error[256]) {
    XtDevice *d = calloc(1, sizeof(*d)); if (!d) return NULL;
    d->fd = -1;
    if (if_nametoindex(c->name)) { snprintf(error, 256, "interface already exists; refusing to modify it"); free(d); return NULL; }
    d->fd = open("/dev/net/tun", O_RDWR|O_NONBLOCK|O_CLOEXEC);
    if (d->fd < 0) goto bad;
    struct ifreq req = {0};
    if (strlen(c->name) >= IFNAMSIZ) { errno = EINVAL; goto bad; }
    strcpy(req.ifr_name, c->name); req.ifr_flags = IFF_TUN|IFF_NO_PI;
    if (ioctl(d->fd, TUNSETIFF, &req) < 0) goto bad;
    strcpy(d->name, req.ifr_name); d->index = (int)if_nametoindex(d->name);
    int s = socket(AF_INET, SOCK_DGRAM|SOCK_CLOEXEC, 0);
    if (s < 0) goto bad;
    struct sockaddr_in *ip = (void *)&req.ifr_addr; ip->sin_family = AF_INET; ip->sin_addr.s_addr = htonl(c->address);
    int ok = ioctl(s, SIOCSIFADDR, &req) == 0;
    ip->sin_addr.s_addr = htonl(UINT32_MAX); ok = ok && ioctl(s, SIOCSIFNETMASK, &req) == 0;
    req.ifr_mtu = XT_MTU; ok = ok && ioctl(s, SIOCSIFMTU, &req) == 0;
    req.ifr_flags = IFF_UP|IFF_POINTOPOINT; ok = ok && ioctl(s, SIOCSIFFLAGS, &req) == 0;
    int saved = errno; close(s); errno = saved;
    if (!ok) goto bad;
    return d;
bad:
    snprintf(error, 256, "%s", strerror(errno)); xt_device_close(d); return NULL;
}
#endif
int xt_device_routes(XtDevice *d, const XtConfig *c, char error[256]) {
#ifdef __APPLE__
    if (c->full_tunnel) return mac_full_routes(d, c, error);
#endif
    for (unsigned i = 0; i < c->route_count; ++i) {
#ifdef __APPLE__
        /* SIOCAIFADDR creates the point-to-point peer host route. */
        if (c->routes[i].prefix == 32 && c->routes[i].network == c->peer_address) continue;
#endif
        if (!route_change(d, &c->routes[i], 1)) { snprintf(error, 256, "%s", strerror(errno)); return 0; }
        d->routes[d->route_count++] = c->routes[i];
    }
    return 1;
}
int xt_device_read(XtDevice *d, void *out, size_t cap) {
#ifdef __APPLE__
    uint32_t family;
    unsigned char extra;
    struct iovec vec[] = {{&family, sizeof(family)}, {out, cap}, {&extra, 1}};
    ssize_t n = readv(d->fd, vec, 3);
    if (n >= 0) {
        if ((size_t)n <= sizeof(family) || (size_t)n > cap + sizeof(family) ||
            ntohl(family) != AF_INET) return 0;
        return (int)(n - sizeof(family));
    }
#else
    ssize_t n = read(d->fd, out, cap);
#endif
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    return (int)n;
}
int xt_device_write(XtDevice *d, const void *bytes, size_t n) {
#ifdef __APPLE__
    uint32_t family = htonl(AF_INET);
    struct iovec vec[] = {{&family, sizeof(family)}, {(void *)bytes, n}};
    return writev(d->fd, vec, 2) == (ssize_t)(n + sizeof(family)) ? (int)n : -1;
#else
    return (int)write(d->fd, bytes, n);
#endif
}
int xt_device_fd(const XtDevice *d) { return d->fd; }
int xt_device_set_mtu(XtDevice *d, unsigned mtu, char error[256]) {
    if (mtu < XT_MTU || mtu > XT_MTU_MAX) { snprintf(error, 256, "invalid inner MTU"); return 0; }
#ifdef __APPLE__
    int s = socket(AF_INET, SOCK_DGRAM, 0);
#else
    int s = socket(AF_INET, SOCK_DGRAM|SOCK_CLOEXEC, 0);
#endif
    if (s < 0) { snprintf(error, 256, "%s", strerror(errno)); return 0; }
    struct ifreq req = {0}; strcpy(req.ifr_name, d->name); req.ifr_mtu = (int)mtu;
    int ok = ioctl(s, SIOCSIFMTU, &req) == 0;
    if (!ok) snprintf(error, 256, "%s", strerror(errno));
    close(s); return ok;
}
XtDeviceStats xt_device_stats(XtDevice *d) { (void)d; return (XtDeviceStats){0}; }
void xt_device_close(XtDevice *d) {
    if (!d) return;
#ifdef __APPLE__
    mac_remove_routes(d);
#else
    for (unsigned i = 0; i < d->route_count; ++i) (void)route_change(d, &d->routes[i], 0);
#endif
    if (d->fd >= 0) close(d->fd); /* nonpersistent TUN disappears */
    free(d);
}
#endif
