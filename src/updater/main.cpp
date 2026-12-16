// NFSCVita updater (title NFSCUPDT0): installs the update the launcher downloaded and unpacked into
// ux0:temp/nfscvita_update with the system's package installer, then starts the game again. It is a separate app
// because an app cannot replace its own files while it runs (VitaShell updates itself the same way).

#include "promote.h"
#include "screen.h"
#include <platform/log.h>
#include <psp2/appmgr.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <string>

extern "C" { int _newlib_heap_size_user = 16 * 1024 * 1024; }

using namespace nfsc;

int main()
{
    const char* const Package = "ux0:temp/nfscvita_update";
    pf::logInit("ux0:data/NFSCVITA/updater.log");
    Screen screen;
    SceIoStat st;
    bool ok = false;
    std::string detail;
    if (sceIoGetstat((std::string(Package) + "/eboot.bin").c_str(), &st) < 0)
    {
        detail = "No downloaded update was found.";
        pf::logError("updater: %s/eboot.bin missing", Package);
    }
    else
    {
        showMessage(screen, { "Installing the NFSCVita update...", "Please wait, this takes up to a minute." });
        const int r = promote::installFolder(Package, detail);
        ok = r >= 0;
        pf::logInfo("updater: install %s (%s)", ok ? "done" : "FAILED", detail.c_str());
        if (!ok)
            detail = "The install failed: " + detail;
    }
    if (ok)
    {
        showMessage(screen, { "Update installed.", "Starting the game..." });
        sceKernelDelayThread(1500000);
    }
    else
    {
        uint32_t previous = ~0u;
        for (;;)
        {
            showMessage(screen, { "The update could not be installed.", detail, "Press any button to start the game." });
            const uint32_t held = readInput().buttons;
            if (held & ~previous)
                break;
            previous = held;
        }
    }
    const int r = sceAppMgrLaunchAppByUri(0xfffff, "psgm:play?titleid=NFSCVITA0");
    pf::logInfo("updater: launch NFSCVITA0 0x%08x", unsigned(r));
    pf::logShutdown();
    sceKernelExitProcess(0);
    return 0;
}
