// Winsock 2 on the Vita's own network stack (sceNet). Guest SOCKETs are 0x100 + an index into a table of sceNet
// socket ids. Windows' sockaddr_in (u16 family, port, addr) becomes SceNetSockaddrIn (u8 len, u8 family, port,
// addr) and back. sceNet errors are 0x804101xx with the BSD errno in the low byte, and Winsock's WSAE* codes are
// 10000 + the same BSD numbers, so the error is 10000 + (code & 0xff).
// Host redirects (addHostRedirect): a name lookup of a host ending in the given suffix resolves the target instead
// (the online server, src/nfsc/online.cpp).
// Setting online (on | off, default on): off keeps the port offline (WSAStartup reports the network as not ready).

#include <winapi/ws2_32.h>
#include <winapi/support.h>
#include <lib/teb.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/sync.h>
#include "crt.h"
#include <winapi/kernel32.h>
#include <lib/event.h>

#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <strings.h>
#include <string>
#include <vector>

namespace win32 { namespace ws2_32
{

static const int SOCKET_ERROR = -1;
static const SOCKET INVALID_SOCKET = 0xffffffff;
static const int WSASYSNOTREADY = 10091;
static const int WSANOTINITIALISED = 10093;
static const int WSAEBADF = 10009;
static const int WSAEINVAL = 10022;
static const int WSAEMFILE = 10024;
static const int WSAHOST_NOT_FOUND = 11001;

static const SOCKET SocketBase = 0x100;
static const int MaxSockets = 64;

namespace
{

pf::LwMutex& lockObject()
{
    static pf::LwMutex s_mutex("ws2_32");
    return s_mutex;
}
int s_sockets[MaxSockets];          // sceNet ids, -1 free
bool s_netReady = false;
int s_startups = 0;
std::vector<std::pair<std::string, std::string>> s_redirects;
int s_logBudget = 400;              // log lines for socket calls
int s_dataBudget = 120;             // log lines for send / recv / sendto / recvfrom

}

void addHostRedirect(const char* suffix, const char* target)
{
    pf::LwLockGuard lock(lockObject());
    s_redirects.emplace_back(suffix, target);
}

static ULONG swap32(ULONG value)
{
    return __builtin_bswap32(value);
}

static WORD swap16(WORD value)
{
    return WORD((value >> 8) | (value << 8));
}

static int wsaError(int sceResult)
{
    return 10000 + (sceResult & 0xff);
}

static int fail(WinApplication* app, x86::CPU& cpu, int wsa)
{
    setLastError(app, cpu, wsa);
    return SOCKET_ERROR;
}

static void logCall(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logCall(const char* fmt, ...)
{
    if (s_logBudget <= 0)
        return;
    --s_logBudget;
    char line[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    pf::logInfo("ws2_32: %s", line);
}

static int sceId(SOCKET s)
{
    if (s < SocketBase || s >= SocketBase + MaxSockets)
        return -1;
    return s_sockets[s - SocketBase];
}

static bool netInit()
{
    if (s_netReady)
        return true;
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    static SceNetInitParam param;
    static void* memory = nullptr;
    if (!memory)
        memory = malloc(1 << 20);
    param.memory = memory;
    param.size = 1 << 20;
    param.flags = 0;
    int r = sceNetInit(&param);
    if (r < 0 && r != int(0x80410110))  // SCE_NET_ERROR_EBUSY: already initialised (the FTP plugin)
    {
        pf::logInfo("ws2_32: sceNetInit failed 0x%08x", unsigned(r));
        return false;
    }
    r = sceNetCtlInit();
    if (r < 0 && r != int(0x80412102))  // SCE_NETCTL_ERROR_NOT_TERMINATED: already initialised
        pf::logInfo("ws2_32: sceNetCtlInit 0x%08x", unsigned(r));
    int state = 0;
    sceNetCtlInetGetState(&state);
    pf::logInfo("ws2_32: network up (netctl state %d)", state);
    for (int i = 0; i < MaxSockets; ++i)
        s_sockets[i] = -1;
    s_netReady = true;
    return true;
}

// Windows sockaddr_in (16 bytes) -> SceNetSockaddrIn.
static bool toSce(x86::reg32 name, int namelen, SceNetSockaddrIn& out)
{
    if (!name || namelen < 8)
        return false;
    const unsigned char* p = crt::ptr<unsigned char>(name);
    memset(&out, 0, sizeof(out));
    out.sin_len = sizeof(out);
    out.sin_family = p[0];
    memcpy(&out.sin_port, p + 2, 2);
    memcpy(&out.sin_addr, p + 4, 4);
    return true;
}

static void fromSce(const SceNetSockaddrIn& in, x86::reg32 name, x86::reg32 namelen)
{
    if (!name)
        return;
    unsigned char* p = crt::ptr<unsigned char>(name);
    int room = namelen ? int(crt::ptr<x86::reg32>(namelen)[0]) : 16;
    unsigned char buf[16] = {};
    buf[0] = in.sin_family;
    memcpy(buf + 2, &in.sin_port, 2);
    memcpy(buf + 4, &in.sin_addr, 4);
    memcpy(p, buf, size_t(room < 16 ? (room < 0 ? 0 : room) : 16));
    if (namelen)
        crt::ptr<x86::reg32>(namelen)[0] = 16;
}

// The Vita's own IPv4 address (network byte order), 0 when not connected.
static unsigned localIp()
{
    SceNetCtlInfo info;
    unsigned a0, a1, a2, a3;
    if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info) >= 0 &&
        sscanf(info.ip_address, "%u.%u.%u.%u", &a0, &a1, &a2, &a3) == 4)
        return a0 | a1 << 8 | a2 << 16 | a3 << 24;
    return 0;
}

static void formatAddr(const SceNetSockaddrIn& a, char* out, size_t size)
{
    const unsigned char* ip = reinterpret_cast<const unsigned char*>(&a.sin_addr);
    snprintf(out, size, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], unsigned(swap16(a.sin_port)));
}

int WSAStartup(WinApplication* app, x86::CPU& cpu, WORD wVersionRequested, x86::reg32 lpWSAData)
{
    if (!pf::Config::getBool("online", true))
    {
        offline(app, cpu, "WSAStartup");
        return WSASYSNOTREADY;
    }
    pf::LwLockGuard lock(lockObject());
    if (!netInit())
        return WSASYSNOTREADY;
    ++s_startups;
    if (lpWSAData)
    {
        unsigned char* d = crt::ptr<unsigned char>(lpWSAData);
        memset(d, 0, 400);
        const WORD version = 0x0202;
        memcpy(d, &version, 2);
        memcpy(d + 2, &version, 2);
        strcpy(reinterpret_cast<char*>(d + 4), "WinSock 2.0 (PS Vita sceNet)");
        strcpy(reinterpret_cast<char*>(d + 4 + 257), "Running");
        const WORD maxSockets = MaxSockets, maxUdp = 65467;
        memcpy(d + 4 + 257 + 129 + 0, &maxSockets, 2);  // offset 390 (packed as Windows lays it out)
        memcpy(d + 4 + 257 + 129 + 2, &maxUdp, 2);
    }
    logCall("WSAStartup(0x%04x)", unsigned(wVersionRequested));
    return 0;
}

int WSACleanup(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    pf::LwLockGuard lock(lockObject());
    if (s_startups > 0)
        --s_startups;
    return 0;
}

// The calling thread's last error, as GetLastError.
int WSAGetLastError(WinApplication* app, x86::CPU& cpu)
{
    return int(app->getMemory<x86::reg32>(cpu.efs + teb::LastError));
}

// SIO_ROUTING_INTERFACE_QUERY (0xc8000014): the local address that reaches a destination, the Vita's one interface.
// SIO_GET_INTERFACE_LIST (0x4004747f): one INTERFACE_INFO (flags, address, broadcast, netmask; 76 bytes).
int WSAIoctl(WinApplication* app, x86::CPU& cpu, SOCKET s, DWORD dwIoControlCode, x86::reg32 lpvInBuffer,
             DWORD cbInBuffer, x86::reg32 lpvOutBuffer, DWORD cbOutBuffer, x86::reg32 lpcbBytesReturned,
             x86::reg32 lpOverlapped, x86::reg32 lpCompletionRoutine)
{
    RC_USE(lpvInBuffer);
    RC_USE(cbInBuffer);
    RC_USE(lpOverlapped);
    RC_USE(lpCompletionRoutine);
    const unsigned ip = localIp();
    if (dwIoControlCode == 0xc8000014u && lpvOutBuffer && cbOutBuffer >= 16)
    {
        unsigned char* p = crt::ptr<unsigned char>(lpvOutBuffer);
        memset(p, 0, 16);
        p[0] = 2;
        memcpy(p + 4, &ip, 4);
        if (lpcbBytesReturned)
            crt::ptr<x86::reg32>(lpcbBytesReturned)[0] = 16;
        logCall("WSAIoctl(%x, SIO_ROUTING_INTERFACE_QUERY) = %u.%u.%u.%u", unsigned(s), ip & 0xff, (ip >> 8) & 0xff,
                (ip >> 16) & 0xff, ip >> 24);
        return 0;
    }
    if (dwIoControlCode == 0x4004747fu && lpvOutBuffer && cbOutBuffer >= 76)
    {
        unsigned char* p = crt::ptr<unsigned char>(lpvOutBuffer);
        memset(p, 0, 76);
        const unsigned flags = 1 | 2 | 0x10;                    // IFF_UP | IFF_BROADCAST | IFF_MULTICAST
        const unsigned mask = 0x00ffffffu, bcast = (ip & mask) | ~mask;
        memcpy(p, &flags, 4);
        p[4] = 2; memcpy(p + 8, &ip, 4);
        p[28] = 2; memcpy(p + 32, &bcast, 4);
        p[52] = 2; memcpy(p + 56, &mask, 4);
        if (lpcbBytesReturned)
            crt::ptr<x86::reg32>(lpcbBytesReturned)[0] = 76;
        logCall("WSAIoctl(%x, SIO_GET_INTERFACE_LIST)", unsigned(s));
        return 0;
    }
    logCall("WSAIoctl(%x, 0x%08x): unsupported", unsigned(s), unsigned(dwIoControlCode));
    return fail(app, cpu, WSAEINVAL);
}

SOCKET socket(WinApplication* app, x86::CPU& cpu, int af, int type, int protocol)
{
    pf::LwLockGuard lock(lockObject());
    if (!s_netReady)
    {
        setLastError(app, cpu, WSANOTINITIALISED);
        return INVALID_SOCKET;
    }
    int slot = 0;
    while (slot < MaxSockets && s_sockets[slot] >= 0)
        ++slot;
    if (slot == MaxSockets)
    {
        setLastError(app, cpu, WSAEMFILE);
        return INVALID_SOCKET;
    }
    const int id = sceNetSocket("nfsc", af, type, protocol);
    if (id < 0)
    {
        logCall("socket(%d, %d, %d) failed 0x%08x", af, type, protocol, unsigned(id));
        setLastError(app, cpu, wsaError(id));
        return INVALID_SOCKET;
    }
    s_sockets[slot] = id;
    logCall("socket(%d, %d, %d) = %x", af, type, protocol, unsigned(SocketBase + slot));
    return SocketBase + slot;
}

static void abortOverlapped(SOCKET s);

int closesocket(WinApplication* app, x86::CPU& cpu, SOCKET s)
{
    abortOverlapped(s);
    pf::LwLockGuard lock(lockObject());
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    sceNetSocketClose(id);
    s_sockets[s - SocketBase] = -1;
    logCall("closesocket(%x)", unsigned(s));
    return 0;
}

int shutdown(WinApplication* app, x86::CPU& cpu, SOCKET s, int how)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    const int r = sceNetShutdown(id, how);
    return r < 0 ? fail(app, cpu, wsaError(r)) : 0;
}

int bind(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, int namelen)
{
    const int id = sceId(s);
    SceNetSockaddrIn a;
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    if (!toSce(name, namelen, a))
        return fail(app, cpu, WSAEINVAL);
    const int r = sceNetBind(id, reinterpret_cast<SceNetSockaddr*>(&a), sizeof(a));
    char text[32];
    formatAddr(a, text, sizeof(text));
    logCall("bind(%x, %s) = 0x%08x", unsigned(s), text, unsigned(r));
    return r < 0 ? fail(app, cpu, wsaError(r)) : 0;
}

int connect(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, int namelen)
{
    const int id = sceId(s);
    SceNetSockaddrIn a;
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    if (!toSce(name, namelen, a))
        return fail(app, cpu, WSAEINVAL);
    const int r = sceNetConnect(id, reinterpret_cast<SceNetSockaddr*>(&a), sizeof(a));
    char text[32];
    formatAddr(a, text, sizeof(text));
    logCall("connect(%x, %s) = 0x%08x", unsigned(s), text, unsigned(r));
    // A non-blocking connect under way: BSD says EINPROGRESS (36), Windows WSAEWOULDBLOCK (10035).
    if (r < 0 && (r & 0xff) == 36)
        return fail(app, cpu, 10035);
    return r < 0 ? fail(app, cpu, wsaError(r)) : 0;
}

int listen(WinApplication* app, x86::CPU& cpu, SOCKET s, int backlog)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    const int r = sceNetListen(id, backlog);
    return r < 0 ? fail(app, cpu, wsaError(r)) : 0;
}

SOCKET accept(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 addr, x86::reg32 addrlen)
{
    const int id = sceId(s);
    if (id < 0)
    {
        setLastError(app, cpu, WSAEBADF);
        return INVALID_SOCKET;
    }
    SceNetSockaddrIn a;
    unsigned int len = sizeof(a);
    const int r = sceNetAccept(id, reinterpret_cast<SceNetSockaddr*>(&a), &len);
    if (r < 0)
    {
        setLastError(app, cpu, wsaError(r));
        return INVALID_SOCKET;
    }
    pf::LwLockGuard lock(lockObject());
    int slot = 0;
    while (slot < MaxSockets && s_sockets[slot] >= 0)
        ++slot;
    if (slot == MaxSockets)
    {
        sceNetSocketClose(r);
        setLastError(app, cpu, WSAEMFILE);
        return INVALID_SOCKET;
    }
    s_sockets[slot] = r;
    fromSce(a, addr, addrlen);
    return SocketBase + slot;
}

int ioctlsocket(WinApplication* app, x86::CPU& cpu, SOCKET s, LONG cmd, x86::reg32 argp)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    const unsigned c = unsigned(cmd);
    if (c == 0x8004667eu)  // FIONBIO
    {
        const int on = argp && crt::ptr<x86::reg32>(argp)[0] ? 1 : 0;
        const int r = sceNetSetsockopt(id, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &on, sizeof(on));
        return r < 0 ? fail(app, cpu, wsaError(r)) : 0;
    }
    if (c == 0x4004667fu)  // FIONREAD: bytes waiting, by a non-blocking peek
    {
        static char peek[16384];
        const int r = sceNetRecv(id, peek, sizeof(peek), SCE_NET_MSG_PEEK | SCE_NET_MSG_DONTWAIT);
        if (argp)
            crt::ptr<x86::reg32>(argp)[0] = r > 0 ? x86::reg32(r) : 0;
        return 0;
    }
    logCall("ioctlsocket(%x, 0x%08x): unsupported", unsigned(s), c);
    return fail(app, cpu, WSAEINVAL);
}

int setsockopt(WinApplication* app, x86::CPU& cpu, SOCKET s, int level, int optname, x86::reg32 optval,
               int optlen)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    const int r = sceNetSetsockopt(id, level, optname, optval ? crt::ptr(optval) : nullptr, unsigned(optlen));
    if (r < 0)
    {
        // Options the Vita does not know are accepted as Windows would; the game only tunes buffers and timeouts.
        logCall("setsockopt(%x, 0x%x, 0x%x) = 0x%08x (ignored)", unsigned(s), level, optname, unsigned(r));
    }
    return 0;
}

int getsockopt(WinApplication* app, x86::CPU& cpu, SOCKET s, int level, int optname, x86::reg32 optval,
               x86::reg32 optlen)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    unsigned int len = optlen ? crt::ptr<x86::reg32>(optlen)[0] : 0;
    const int r = sceNetGetsockopt(id, level, optname, optval ? crt::ptr(optval) : nullptr, &len);
    if (r < 0)
        return fail(app, cpu, wsaError(r));
    if (level == 0xffff && optname == 0x1007 && optval)  // SO_ERROR: an sceNet code -> WSA
    {
        x86::reg32& e = crt::ptr<x86::reg32>(optval)[0];
        if (e)
            e = 10000 + (e & 0xff);
    }
    if (optlen)
        crt::ptr<x86::reg32>(optlen)[0] = len;
    return 0;
}

int send(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    const int r = sceNetSend(id, crt::ptr(buf), unsigned(len), flags);
    if (s_dataBudget > 0 && s_dataBudget--)
        logCall("send(%x, %d) = %d (0x%08x)", unsigned(s), len, r, unsigned(r));
    return r < 0 ? fail(app, cpu, wsaError(r)) : r;
}

int sendto(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags, x86::reg32 to,
           int tolen)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    SceNetSockaddrIn a;
    int r;
    if (to && toSce(to, tolen, a))
        r = sceNetSendto(id, crt::ptr(buf), unsigned(len), flags, reinterpret_cast<SceNetSockaddr*>(&a), sizeof(a));
    else
        r = sceNetSend(id, crt::ptr(buf), unsigned(len), flags);
    if (s_dataBudget > 0 && s_dataBudget--)
    {
        char text[32] = "-";
        if (to && toSce(to, tolen, a))
            formatAddr(a, text, sizeof(text));
        logCall("sendto(%x, %d, %s) = %d (0x%08x)", unsigned(s), len, text, r, unsigned(r));
    }
    return r < 0 ? fail(app, cpu, wsaError(r)) : r;
}

int recv(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    const int r = sceNetRecv(id, crt::ptr(buf), unsigned(len), flags);
    if (!(r < 0 && (r & 0xff) == 35) && s_dataBudget > 0 && s_dataBudget--)
        logCall("recv(%x, %d) = %d (0x%08x)", unsigned(s), len, r, unsigned(r));
    return r < 0 ? fail(app, cpu, wsaError(r)) : r;
}

int recvfrom(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags, x86::reg32 from,
             x86::reg32 fromlen)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    SceNetSockaddrIn a;
    unsigned int alen = sizeof(a);
    memset(&a, 0, sizeof(a));
    const int r = sceNetRecvfrom(id, crt::ptr(buf), unsigned(len), flags, reinterpret_cast<SceNetSockaddr*>(&a),
                                 &alen);
    if (!(r < 0 && (r & 0xff) == 35) && s_dataBudget > 0 && s_dataBudget--)
    {
        char text[32];
        formatAddr(a, text, sizeof(text));
        logCall("recvfrom(%x, %d) = %d from %s", unsigned(s), len, r, text);
    }
    if (r < 0)
        return fail(app, cpu, wsaError(r));
    fromSce(a, from, fromlen);
    return r;
}

// fd_set: u32 fd_count, SOCKET fd_array[64]. select on one sceNet epoll made for the call.
int select(WinApplication* app, x86::CPU& cpu, int nfds, x86::reg32 readfds, x86::reg32 writefds,
           x86::reg32 exceptfds, x86::reg32 timeout)
{
    RC_USE(nfds);
    struct Want { SOCKET s; int id; unsigned events; unsigned got; };
    std::vector<Want> want;
    auto collect = [&](x86::reg32 set, unsigned ev) {
        if (!set)
            return;
        const x86::reg32* p = crt::ptr<x86::reg32>(set);
        const unsigned n = p[0] > 64 ? 64 : p[0];
        for (unsigned i = 0; i < n; ++i)
        {
            const SOCKET s = p[1 + i];
            bool found = false;
            for (Want& w : want)
                if (w.s == s)
                {
                    w.events |= ev;
                    found = true;
                }
            if (!found)
                want.push_back({s, sceId(s), ev, 0});
        }
    };
    collect(readfds, SCE_NET_EPOLLIN);
    collect(writefds, SCE_NET_EPOLLOUT);
    collect(exceptfds, SCE_NET_EPOLLERR);
    for (const Want& w : want)
        if (w.id < 0)
            return fail(app, cpu, WSAEBADF);

    int timeoutUs = -1;
    if (timeout)
    {
        const x86::reg32* t = crt::ptr<x86::reg32>(timeout);
        timeoutUs = int(t[0] * 1000000u + t[1]);
    }
    int ready = 0;
    if (!want.empty())
    {
        const int eid = sceNetEpollCreate("nfsc_select", 0);
        if (eid < 0)
            return fail(app, cpu, wsaError(eid));
        for (size_t i = 0; i < want.size(); ++i)
        {
            SceNetEpollEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.events = want[i].events | SCE_NET_EPOLLERR | SCE_NET_EPOLLHUP;
            ev.data.u32 = unsigned(i);
            sceNetEpollControl(eid, SCE_NET_EPOLL_CTL_ADD, want[i].id, &ev);
        }
        SceNetEpollEvent events[64];
        const int n = sceNetEpollWait(eid, events, 64, timeoutUs < 0 ? 0x7fffffff : timeoutUs);
        sceNetEpollDestroy(eid);
        if (n < 0 && (n & 0xff) != 0x3c)  // ETIMEDOUT -> none ready
            return fail(app, cpu, wsaError(n));
        for (int i = 0; i < n; ++i)
            if (events[i].data.u32 < want.size())
                want[events[i].data.u32].got |= events[i].events;
    }
    else if (timeoutUs > 0)
        sceKernelDelayThread(unsigned(timeoutUs));

    auto rewrite = [&](x86::reg32 set, unsigned ev) {
        if (!set)
            return;
        x86::reg32* p = crt::ptr<x86::reg32>(set);
        const unsigned n = p[0] > 64 ? 64 : p[0];
        unsigned out = 0;
        for (unsigned i = 0; i < n; ++i)
        {
            const SOCKET s = p[1 + i];
            for (const Want& w : want)
            {
                unsigned got = w.got;
                // A failed non-blocking connect: Windows reports it in exceptfds; readable/writable otherwise.
                if (ev != SCE_NET_EPOLLERR && (got & (SCE_NET_EPOLLHUP)))
                    got |= ev;
                if (w.s == s && (got & ev))
                {
                    p[1 + out++] = s;
                    break;
                }
            }
        }
        p[0] = out;
        ready += int(out);
    };
    rewrite(readfds, SCE_NET_EPOLLIN);
    rewrite(writefds, SCE_NET_EPOLLOUT);
    rewrite(exceptfds, SCE_NET_EPOLLERR);
    return ready;
}

int getpeername(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, x86::reg32 namelen)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    SceNetSockaddrIn a;
    unsigned int len = sizeof(a);
    const int r = sceNetGetpeername(id, reinterpret_cast<SceNetSockaddr*>(&a), &len);
    if (r < 0)
        return fail(app, cpu, wsaError(r));
    fromSce(a, name, namelen);
    return 0;
}

int getsockname(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, x86::reg32 namelen)
{
    const int id = sceId(s);
    if (id < 0)
        return fail(app, cpu, WSAEBADF);
    SceNetSockaddrIn a;
    unsigned int len = sizeof(a);
    const int r = sceNetGetsockname(id, reinterpret_cast<SceNetSockaddr*>(&a), &len);
    if (r < 0)
        return fail(app, cpu, wsaError(r));
    if (a.sin_addr.s_addr == 0)
    {
        // An unbound address: report the Vita's own IP, as the game sends it to the server.
        a.sin_addr.s_addr = localIp();
    }
    fromSce(a, name, namelen);
    return 0;
}

// hostent (32-bit): h_name, h_aliases, short h_addrtype, short h_length, h_addr_list; one static per process.
x86::reg32 gethostbyname(WinApplication* app, x86::CPU& cpu, LPCSTR name)
{
    if (!name)
    {
        setLastError(app, cpu, WSAHOST_NOT_FOUND);
        return 0;
    }
    if (!s_netReady)
    {
        setLastError(app, cpu, WSANOTINITIALISED);
        return 0;
    }
    std::string host = name;
    {
        pf::LwLockGuard lock(lockObject());
        for (const auto& r : s_redirects)
            if (host.size() >= r.first.size() &&
                strcasecmp(host.c_str() + host.size() - r.first.size(), r.first.c_str()) == 0)
            {
                logCall("gethostbyname: %s -> %s", host.c_str(), r.second.c_str());
                host = r.second;
                break;
            }
    }
    SceNetInAddr addr;
    addr.s_addr = 0;
    unsigned a0, a1, a2, a3;
    char tail;
    if (sscanf(host.c_str(), "%u.%u.%u.%u%c", &a0, &a1, &a2, &a3, &tail) == 4)
        addr.s_addr = a0 | a1 << 8 | a2 << 16 | a3 << 24;
    else
    {
        const int rid = sceNetResolverCreate("nfsc_resolver", nullptr, 0);
        int r = rid;
        if (rid >= 0)
        {
            r = sceNetResolverStartNtoa(rid, host.c_str(), &addr, 5 * 1000 * 1000, 3, 0);
            sceNetResolverDestroy(rid);
        }
        if (r >= 0 && addr.s_addr == 0)
            r = -1;
        if (r < 0)
        {
            logCall("gethostbyname(%s) failed 0x%08x", host.c_str(), unsigned(r));
            setLastError(app, cpu, WSAHOST_NOT_FOUND);
            return 0;
        }
    }
    const unsigned char* ip = reinterpret_cast<const unsigned char*>(&addr.s_addr);
    logCall("gethostbyname(%s) = %u.%u.%u.%u", name, ip[0], ip[1], ip[2], ip[3]);

    // Layout: hostent 0x00, aliases 0x10 (null), addr_list 0x14 (2 entries), address 0x1c, name 0x20 (256).
    const x86::reg32 block = crt::staticBlock("gethostbyname", 0x120);
    x86::reg32* h = crt::ptr<x86::reg32>(block);
    memset(h, 0, 0x120);
    strncpy(crt::ptr(block + 0x20), name, 255);
    h[0] = block + 0x20;
    h[1] = block + 0x10;
    h[2] = 2 | (4u << 16);
    h[3] = block + 0x14;
    h[5] = block + 0x1c;
    h[7] = addr.s_addr;
    return block;
}

ULONG htonl(WinApplication* app, x86::CPU& cpu, ULONG hostlong)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap32(hostlong);
}

ULONG ntohl(WinApplication* app, x86::CPU& cpu, ULONG netlong)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap32(netlong);
}

WORD htons(WinApplication* app, x86::CPU& cpu, WORD hostshort)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap16(hostshort);
}

WORD ntohs(WinApplication* app, x86::CPU& cpu, WORD netshort)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap16(netshort);
}

// Overlapped receives (WSARecv / WSARecvFrom with an OVERLAPPED): the game's receive thread starts one, waits on its
// event with WSAWaitForMultipleEvents and collects it with WSAGetOverlappedResult. A receive that finds data at once
// completes at once (its event set, as Windows does); otherwise it is kept pending and polled with non-blocking
// receives whenever the game waits or asks for a result. OVERLAPPED: Internal (status, 0x103 while pending),
// InternalHigh (bytes), Offset, OffsetHigh, hEvent (+0x10). WSABUF: len, buf.

namespace
{

// The WSABUF array is copied at the call, as Windows does: the game passes one on its stack (NFSC.exe 0097636f).
struct Pending
{
    SOCKET      s;
    x86::reg32  count, from, fromlen, flags, overlapped;
    x86::reg32  bufs[2 * 8];    // len, buf pairs
};

std::vector<Pending> s_pending;   // guarded by lockObject()
const x86::reg32 StatusPending = 0x103;
const int WSA_IO_PENDING = 997, WSA_IO_INCOMPLETE = 996, WSA_OPERATION_ABORTED = 995;

}

static void completeOverlapped(const Pending& op, x86::reg32 status, x86::reg32 bytes)
{
    x86::reg32* ov = crt::ptr<x86::reg32>(op.overlapped);
    ov[0] = status;
    ov[1] = bytes;
    if (ov[4])
        Event::setHandle(ov[4]);
}

// One non-blocking receive into the op's buffers: bytes (>= 0), or the sceNet error (EAGAIN: nothing yet).
static int receiveInto(const Pending& op)
{
    const int id = sceId(op.s);
    if (id < 0)
        return int(0x80410109);  // EBADF
    const x86::reg32* bufs = op.bufs;
    if (op.count == 1)
    {
        SceNetSockaddrIn a;
        unsigned int alen = sizeof(a);
        memset(&a, 0, sizeof(a));
        const int r = sceNetRecvfrom(id, crt::ptr(bufs[1]), bufs[0], SCE_NET_MSG_DONTWAIT,
                                     reinterpret_cast<SceNetSockaddr*>(&a), &alen);
        if (r >= 0)
            fromSce(a, op.from, op.fromlen);
        return r;
    }
    static std::vector<char> tmp;
    size_t total = 0;
    for (x86::reg32 i = 0; i < op.count; ++i)
        total += bufs[2 * i];
    tmp.resize(total ? total : 1);
    SceNetSockaddrIn a;
    unsigned int alen = sizeof(a);
    memset(&a, 0, sizeof(a));
    const int r = sceNetRecvfrom(id, tmp.data(), unsigned(total), SCE_NET_MSG_DONTWAIT,
                                 reinterpret_cast<SceNetSockaddr*>(&a), &alen);
    if (r < 0)
        return r;
    fromSce(a, op.from, op.fromlen);
    size_t at = 0;
    for (x86::reg32 i = 0; i < op.count && at < size_t(r); ++i)
    {
        const size_t n = std::min<size_t>(bufs[2 * i], size_t(r) - at);
        memcpy(crt::ptr(bufs[2 * i + 1]), tmp.data() + at, n);
        at += n;
    }
    return r;
}

// Completes every pending receive that has data (or failed). Caller holds lockObject().
static void pollOverlapped()
{
    for (size_t i = 0; i < s_pending.size();)
    {
        const int r = receiveInto(s_pending[i]);
        if (r < 0 && (r & 0xff) == 35)
        {
            ++i;
            continue;
        }
        if (r >= 0 && s_dataBudget > 0 && s_dataBudget--)
            logCall("overlapped receive on %x: %d bytes", unsigned(s_pending[i].s), r);
        completeOverlapped(s_pending[i], r >= 0 ? 0 : x86::reg32(wsaError(r)), r >= 0 ? x86::reg32(r) : 0);
        s_pending.erase(s_pending.begin() + long(i));
    }
}

static void abortOverlapped(SOCKET s)
{
    pf::LwLockGuard lock(lockObject());
    for (size_t i = 0; i < s_pending.size();)
        if (s_pending[i].s == s)
        {
            completeOverlapped(s_pending[i], WSA_OPERATION_ABORTED, 0);
            s_pending.erase(s_pending.begin() + long(i));
        }
        else
            ++i;
}

static int receiveOverlapped(WinApplication* app, x86::CPU& cpu, const char* api, x86::reg32 s, x86::reg32 lpBuffers,
                             DWORD dwBufferCount, x86::reg32 lpNumberOfBytesRecvd, x86::reg32 lpFlags,
                             x86::reg32 lpFrom, x86::reg32 lpFromlen, x86::reg32 lpOverlapped,
                             x86::reg32 lpCompletionRoutine)
{
    if (sceId(s) < 0)
        return fail(app, cpu, WSAEBADF);
    if (!lpBuffers || !dwBufferCount || dwBufferCount > 8 || lpCompletionRoutine)
    {
        logCall("%s(%x): unsupported form (buffers %u, completion routine %x)", api, unsigned(s),
                unsigned(dwBufferCount), unsigned(lpCompletionRoutine));
        return fail(app, cpu, WSAEINVAL);
    }
    Pending op{s, dwBufferCount, lpFrom, lpFromlen, lpFlags, lpOverlapped, {}};
    memcpy(op.bufs, crt::ptr<x86::reg32>(lpBuffers), 8 * dwBufferCount);
    pf::LwLockGuard lock(lockObject());
    const int r = receiveInto(op);
    const bool wouldBlock = r < 0 && (r & 0xff) == 35;
    if (lpFlags)
        crt::ptr<x86::reg32>(lpFlags)[0] = 0;
    if (r >= 0 || !wouldBlock || !lpOverlapped)
    {
        if (r < 0)
            return fail(app, cpu, wsaError(r));
        if (lpNumberOfBytesRecvd)
            crt::ptr<x86::reg32>(lpNumberOfBytesRecvd)[0] = x86::reg32(r);
        if (lpOverlapped)
            completeOverlapped(op, 0, x86::reg32(r));
        return 0;
    }
    crt::ptr<x86::reg32>(lpOverlapped)[0] = StatusPending;
    s_pending.push_back(op);
    static int s_logged = 0;
    if (s_logged++ < 3)
        logCall("%s(%x): pending (overlapped %08x, event %x)", api, unsigned(s), unsigned(lpOverlapped),
                unsigned(crt::ptr<x86::reg32>(lpOverlapped)[4]));
    return fail(app, cpu, WSA_IO_PENDING);
}

int WSARecv(WinApplication* app, x86::CPU& cpu, x86::reg32 s, x86::reg32 lpBuffers, DWORD dwBufferCount,
            x86::reg32 lpNumberOfBytesRecvd, x86::reg32 lpFlags, x86::reg32 lpOverlapped,
            x86::reg32 lpCompletionRoutine)
{
    return receiveOverlapped(app, cpu, "WSARecv", s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags, 0, 0,
                             lpOverlapped, lpCompletionRoutine);
}

int WSARecvFrom(WinApplication* app, x86::CPU& cpu, x86::reg32 s, x86::reg32 lpBuffers, DWORD dwBufferCount,
                x86::reg32 lpNumberOfBytesRecvd, x86::reg32 lpFlags, x86::reg32 lpFrom, x86::reg32 lpFromlen,
                x86::reg32 lpOverlapped, x86::reg32 lpCompletionRoutine)
{
    return receiveOverlapped(app, cpu, "WSARecvFrom", s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags,
                             lpFrom, lpFromlen, lpOverlapped, lpCompletionRoutine);
}

BOOL WSAGetOverlappedResult(WinApplication* app, x86::CPU& cpu, x86::reg32 s, x86::reg32 lpOverlapped,
                            x86::reg32 lpcbTransfer, BOOL fWait, x86::reg32 lpdwFlags)
{
    RC_USE(s);
    if (!lpOverlapped)
    {
        setLastError(app, cpu, WSAEINVAL);
        return 0;
    }
    x86::reg32* ov = crt::ptr<x86::reg32>(lpOverlapped);
    for (;;)
    {
        {
            pf::LwLockGuard lock(lockObject());
            pollOverlapped();
        }
        if (ov[0] != StatusPending || !fWait)
            break;
        sceKernelDelayThread(1000);
    }
    if (ov[0] == StatusPending)
    {
        setLastError(app, cpu, WSA_IO_INCOMPLETE);
        return 0;
    }
    if (lpdwFlags)
        crt::ptr<x86::reg32>(lpdwFlags)[0] = 0;
    if (lpcbTransfer)
        crt::ptr<x86::reg32>(lpcbTransfer)[0] = ov[1];
    if (ov[0] != 0)
    {
        setLastError(app, cpu, ov[0]);
        return 0;
    }
    return 1;
}

// While receives are pending, waits in 2 ms slices and polls them in between, so their events get set.
DWORD WSAWaitForMultipleEvents(WinApplication* app, x86::CPU& cpu, DWORD cEvents, const HANDLE* lphEvents,
                               BOOL fWaitAll, DWORD dwTimeout, BOOL fAlertable)
{
    const DWORD WaitTimeout = 0x102;
    // Handles that are no waitable object (a socket entry whose event is gone) are left out, as a wait on them would
    // fail at once and the game's receive thread would spin; indices are mapped back.
    {
        static int s_entries = 0;
        if (s_entries++ < 6)
            logCall("WSAWaitForMultipleEvents(%u: %x %x %x, timeout %d) from %08x", unsigned(cEvents),
                    unsigned(lphEvents[0]), cEvents > 1 ? unsigned(lphEvents[1]) : 0u,
                    cEvents > 2 ? unsigned(lphEvents[2]) : 0u, int(dwTimeout), unsigned(callerAddress(app, cpu)));
    }
    HANDLE valid[64];
    DWORD index[64], n = 0;
    for (DWORD i = 0; i < cEvents && i < 64; ++i)
    {
        if (Event::exists(lphEvents[i]))
        {
            valid[n] = lphEvents[i];
            index[n++] = i;
        }
        else
        {
            static int s_logged = 0;
            if (s_logged++ < 3)
                logCall("WSAWaitForMultipleEvents: handle %x (%u of %u) is no event, left out (caller %08x)",
                        unsigned(lphEvents[i]), unsigned(i), unsigned(cEvents), unsigned(callerAddress(app, cpu)));
        }
    }
    if (n == 0)
        return 0xffffffffu;
    if (n != cEvents)
    {
        const DWORD r = WSAWaitForMultipleEvents(app, cpu, n, valid, fWaitAll, dwTimeout, fAlertable);
        return r < n ? index[r] : r;
    }
    const uint64_t start = sceKernelGetProcessTimeWide();
    for (;;)
    {
        bool pending;
        {
            pf::LwLockGuard lock(lockObject());
            pollOverlapped();
            pending = !s_pending.empty();
        }
        const uint64_t elapsedMs = (sceKernelGetProcessTimeWide() - start) / 1000;
        const DWORD left = dwTimeout == 0xffffffffu ? dwTimeout
                         : elapsedMs >= dwTimeout ? 0 : DWORD(dwTimeout - elapsedMs);
        const DWORD slice = pending ? std::min<DWORD>(left, 2) : left;
        const DWORD r = kernel32::WaitForMultipleObjectsEx(app, cpu, cEvents, lphEvents, fWaitAll, slice, fAlertable);
        if (r != WaitTimeout || left == 0 || (!pending && slice == left))
            return r;
    }
}

}}
