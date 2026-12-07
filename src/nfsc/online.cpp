// Online play on the Warehouse community server (warehouse.games), which stands in for EA's retired Carbon servers.
// On the PC its client plugin (wh_nfs_c_client.asi, src/fesl_connection.rs) detours the getter 008df480
// (LEA EAX, [ECX + 0x4c]: the FESL title parameters of the connection manager, whose instance is [00bcb344]) and
// writes into the parameters it returns: +0x08 = 13505, +0x0c = 18215, the u16 at +0x438 = 0x412, the host
// "nfs-c-pc.warehouse.games" at +0x58 and zeroes +0x70..+0x97 (which also ends the host). The game's own SSL code
// (DirtySock ProtoSSL) talks to that server as it is. Here the same writes happen at every Present while the
// instance exists (the FESL login comes long after the first frame), and a lookup of any *.fesl.ea.com host goes to
// Warehouse as well (ws2_32 addHostRedirect). Accounts are made on warehouse.games/profile (in-game name and
// password, separate from the website's); the game's login screen takes them.
// Setting online (on | off, default on).

#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <winapi/ws2_32.h>
#include <x86.h>

#include <cstring>

namespace nfsc
{

using x86::reg32;

namespace
{

const reg32 ConnectionManager = 0x00bcb344;
const char Host[] = "nfs-c-pc.warehouse.games";

}

void onlinePresent(win32::WinApplication* app)
{
    static const bool s_online = pf::Config::getBool("online", true);
    static bool s_redirected = false;
    static reg32 s_patched = 0;
    if (!s_online)
        return;
    if (!s_redirected)
    {
        s_redirected = true;
        win32::ws2_32::addHostRedirect(".fesl.ea.com", Host);
        pf::logInfo("online: Warehouse server (%s)", Host);
    }
    const reg32 manager = rc::ld32(ConnectionManager);
    if (!manager || !win32::MemMap::isGuestRange(manager + 0x4c, 0x440))
        return;
    const reg32 p = manager + 0x4c;
    char* host = &app->getMemory<char>(p + 0x58);
    if (rc::ld32(p + 0x08) == 13505 && rc::ld32(p + 0x0c) == 18215 && strcmp(host, Host) == 0)
        return;
    if (s_patched != manager)
        pf::logInfo("online: FESL parameters at %08x: %u %u \"%.24s\" %04x -> Warehouse", unsigned(p),
                    unsigned(rc::ld32(p + 0x08)), unsigned(rc::ld32(p + 0x0c)), host,
                    unsigned(rc::ld32(p + 0x438) & 0xffff));
    s_patched = manager;
    rc::st32(p + 0x08, 13505);
    rc::st32(p + 0x0c, 18215);
    rc::st16(p + 0x438, 0x412);
    memset(&app->getMemory<char>(p + 0x70), 0, 0x28);
    memcpy(host, Host, sizeof(Host) - 1);
}

}
