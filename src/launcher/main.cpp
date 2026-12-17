// The launcher, the VPK's eboot.bin: the start-up screen and settings manager, drawn by the CPU, then the game
// (app0:game.bin) as a fresh process through sceAppMgrLoadExec. From NFSUG2_VITA (MIT), without its Mods tab.
// Started from the LiveArea's Settings button (target psla:-config, as in gtasa_vita) it opens the manager at once;
// Start boots the game directly unless show_configurator_on_boot is on.

#include "cfgui.h"
#include "save.h"
#include "screen.h"
#include "promote.h"
#include "unzip.h"
#include "update.h"
#include <platform/cfgfile.h>
#include <platform/log.h>
#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>
#include <psp2/touch.h>
#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <strings.h>
#include <vector>
#include <string>

// The update check holds the VPK (16 MB) and one unpacked file (game.bin, ~40 MB) at once.
extern "C" { int _newlib_heap_size_user = 96 * 1024 * 1024; }

namespace
{

using namespace nfsc;

const char* const GameFolder = "ux0:data/NFSCVITA";
const char* const Game = "app0:game.bin";

// Shown when the game cannot be started; any button closes the launcher.
[[noreturn]] void fail(Screen& screen, const std::string& line)
{
    pf::logError("launcher: %s", line.c_str());
    if (screen.open())
    {
        uint32_t previous = ~0u;
        for (;;)
        {
            cfgui::Canvas canvas = screen.canvas();
            cfgui::drawMessage(canvas, screen.font(), { "The game could not be started.", line,
                                                         "Reinstall the VPK. Press any button to close." });
            screen.present();
            const uint32_t held = readInput().buttons;
            if (held & ~previous)
                break;
            previous = held;
        }
    }
    pf::logShutdown();
    sceKernelExitProcess(0);
    for (;;)
    {
    }
}

// The required kernel plugins (README "Requirements"), looked up by file name in the *KERNEL section of taiHEN's
// config (ux0:tai/config.txt wins over ur0:tai/config.txt, as in taiHEN). A config that cannot be read skips the check.
std::vector<std::string> missingPlugins()
{
    static const struct { const char* file; const char* name; } Required[] = {
        { "capunlocker.skprx", "CapUnlocker" }, { "psvshell.skprx", "PSVshell" }, { "dmr.skprx", "DMR" },
        // PSVshell variants AutoPlugin 2 installs (RaanGi's mod, GrapheneCt's PSVshellPlus) count as PSVshell.
        { "psvshell_mod.skprx", "PSVshell" }, { "psvshellplus_kernel.skprx", "PSVshell" } };
    std::string text;
    if (pf::cfgfile::readText("ux0:tai/config.txt", &text) != pf::cfgfile::FileState::Readable &&
        pf::cfgfile::readText("ur0:tai/config.txt", &text) != pf::cfgfile::FileState::Readable)
    {
        pf::logInfo("launcher: no readable tai config.txt, plugin check skipped");
        return {};
    }
    const int Count = int(sizeof(Required) / sizeof(Required[0]));
    std::vector<std::string> present;
    bool kernel = false;
    size_t start = 0;
    while (start < text.size())
    {
        size_t end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#')
            continue;
        line = line.substr(first);
        if (line[0] == '*')
        {
            kernel = strcasecmp(line.c_str(), "*KERNEL") == 0;
            continue;
        }
        if (!kernel)
            continue;
        for (char& c : line)
            c = char(tolower(static_cast<unsigned char>(c)));
        const size_t slash = line.find_last_of("/:");
        const std::string file = slash == std::string::npos ? line : line.substr(slash + 1);
        for (int i = 0; i < Count; ++i)
            if (file == Required[i].file)
                present.push_back(Required[i].name);
    }
    std::vector<std::string> missing;
    for (int i = 0; i < Count; ++i)
    {
        const std::string name = Required[i].name;
        bool have = false, listed = false;
        for (const std::string& p : present)
            have = have || p == name;
        for (const std::string& m : missing)
            listed = listed || m == name;
        if (!have && !listed)
            missing.push_back(name);
    }
    return missing;
}

// Shown before the game when a required plugin is not in the tai config: Cross starts anyway, Circle closes.
void warnPlugins(Screen& screen, const std::vector<std::string>& missing)
{
    std::string names;
    for (const std::string& name : missing)
        names += (names.empty() ? "" : ", ") + name;
    pf::logError("launcher: required plugins not in tai config.txt *KERNEL: %s", names.c_str());
    if (!screen.open())
        return;
    uint32_t previous = ~0u;
    for (;;)
    {
        cfgui::Canvas canvas = screen.canvas();
        cfgui::drawMessage(canvas, screen.font(), { "Required plugins missing: " + names,
            "Install them under *KERNEL in ur0:tai/config.txt and reboot",
            "(see the README's Requirements on GitHub).",
            "Without them the game is slower or may run out of memory.",
            "Cross: start anyway    Circle: close" });
        screen.present();
        const uint32_t held = readInput().buttons;
        const uint32_t pressed = held & ~previous;
        previous = held;
        if (pressed & cfgui::BtnCross)
            return;
        if (pressed & cfgui::BtnCircle)
        {
            pf::logShutdown();
            sceKernelExitProcess(0);
        }
    }
}

// True when ux0:app/NFSCUPDT0/eboot.bin is the same file as app0:updater/eboot.bin.
bool updaterCurrent()
{
    auto read = [](const char* path, std::string& out) {
        out.clear();
        const SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (fd < 0)
            return false;
        char buffer[16384];
        int n;
        while ((n = sceIoRead(fd, buffer, sizeof(buffer))) > 0)
            out.append(buffer, n);
        sceIoClose(fd);
        return true;
    };
    std::string mine, theirs;
    return read("app0:updater/eboot.bin", mine) && read("ux0:app/NFSCUPDT0/eboot.bin", theirs) && mine == theirs;
}

// Update check (setting update_check, default on): the newest GitHub release; if it is newer than this build, ask,
// download, install over the app's files and restart. Any network problem just starts the game.
// update_force=on offers the newest release even when it is not newer, =install also installs it unasked (tests).
void checkUpdate(Screen& screen, const std::string& cfgText)
{
    std::string value;
    bool enabled = true, force = false;
    if (pf::cfgfile::find(cfgText, "update_check", &value) && !pf::cfgfile::parseBool(value.c_str(), &enabled))
        enabled = true;
    // update_force=install also skips the question (unattended tests).
    bool unattended = false;
    if (pf::cfgfile::find(cfgText, "update_force", &value))
    {
        unattended = value == "install";
        if (unattended)
            force = true;
        else if (!pf::cfgfile::parseBool(value.c_str(), &force))
            force = false;
    }
    if (!enabled)
    {
        pf::logInfo("update: off (update_check=off)");
        return;
    }
    if (!updater::netStart())
        return;
    updater::Release release;
    if (!updater::latestRelease(release))
        return;
    const int newer = updater::compareVersions(release.tag, NFSU_VERSION);
    pf::logInfo("update: this build %s, newest %s%s", NFSU_VERSION, release.tag.c_str(), force ? " (update_force)" : "");
    if (newer <= 0 && !force)
        return;
    if (!screen.open())
        return;
    auto show = [&](const std::vector<std::string>& lines) {
        cfgui::Canvas canvas = screen.canvas();
        cfgui::drawMessage(canvas, screen.font(), lines);
        screen.present();
    };
    uint32_t previous = ~0u;
    for (; !unattended;)
    {
        show({ "Update available: " + release.tag, "You have v" + std::string(NFSU_VERSION) + ".",
               "Download (about 16 MB) and install it now?", "Cross: update    Circle: play now" });
        const uint32_t held = readInput().buttons;
        const uint32_t pressed = held & ~previous;
        previous = held;
        if (pressed & cfgui::BtnCircle)
        {
            pf::logInfo("update: declined");
            return;
        }
        if (pressed & cfgui::BtnCross)
            break;
    }
    std::vector<uint8_t> vpk;
    uint64_t shown = 0;
    show({ "Downloading " + release.tag + "...", "" });
    const bool got = updater::download(release.vpkUrl, vpk, [&](uint64_t done, uint64_t total) {
            if (done - shown < 256 * 1024)
                return;
            shown = done;
            char line[64];
            if (total)
                snprintf(line, sizeof(line), "%.1f of %.1f MB", done / 1048576.0, total / 1048576.0);
            else
                snprintf(line, sizeof(line), "%.1f MB", done / 1048576.0);
            show({ "Downloading " + release.tag + "...", line });
        }, true);
    pf::logInfo("update: download %s, %u bytes", got ? "done" : "FAILED", unsigned(vpk.size()));
    std::string error;
    bool ok = false;
    if (!got)
        error = "The download failed (see launcher.log).";
    else
        ok = updater::unpack(vpk, release.vpkSha256, error,
                             [&](const std::string& line) { show({ "Preparing " + release.tag, line }); });
    vpk.clear();
    vpk.shrink_to_fit();
    // The updater app (app0:updater, title NFSCUPDT0) installs the unpacked folder: this app cannot replace itself.
    // It is (re)installed whenever its eboot differs from the one in this VPK.
    if (ok && !updaterCurrent())
    {
        show({ "Preparing " + release.tag, "Installing the updater..." });
        const std::string folder = "ux0:temp/nfscupdt_pkg";
        updater::removeTree(folder);
        sceIoMkdir("ux0:temp", 0777);
        ok = updater::copyFile("app0:updater/eboot.bin", folder + "/eboot.bin") &&
             updater::copyFile("app0:updater/param.sfo", folder + "/sce_sys/param.sfo") &&
             updater::copyFile("app0:updater/icon0.png", folder + "/sce_sys/icon0.png");
        std::string detail;
        const int r = ok ? promote::installFolder(folder, detail) : -1;
        if (r < 0)
        {
            ok = false;
            error = "The updater could not be installed (" + (detail.empty() ? std::string("copy") : detail) + ").";
            updater::removeTree(folder);
            updater::removeTree(updater::PackageFolder);
        }
    }
    if (!ok)
        pf::logInfo("update: failed: %s", error.c_str());
    previous = ~0u;
    for (;;)
    {
        if (ok)
            show({ release.tag + " is downloaded.", "Press any button: the updater installs it and starts the game." });
        else
            show({ "The update did not work.", error, "Press any button to play the current version." });
        const uint32_t held = readInput().buttons;
        if (unattended || (held & ~previous))
            break;
        previous = held;
    }
    if (ok)
    {
        pf::logInfo("update: starting the updater");
        const int r = sceAppMgrLaunchAppByUri(0xfffff, "psgm:play?titleid=NFSCUPDT0");
        pf::logInfo("update: launch updater 0x%08x", unsigned(r));
        pf::logShutdown();
        sceKernelExitProcess(0);
    }
}

std::string cfgUnreadable(const std::string& cfgPath)
{
    return cfgPath + " is unable to be read, using default settings";
}

// Launched from the LiveArea's Settings button: a LiveArea app event (type 5) whose parameter holds "-config".
// The app parameter (psgm:play?...&param=config) is checked too.
bool settingsRequested()
{
    SceAppUtilInitParam init;
    SceAppUtilBootParam boot;
    memset(&init, 0, sizeof(init));
    memset(&boot, 0, sizeof(boot));
    sceAppUtilInit(&init, &boot);
    SceAppUtilAppEventParam event;
    memset(&event, 0, sizeof(event));
    if (sceAppUtilReceiveAppEvent(&event) >= 0 && event.type == 0x05)
    {
        char buffer[2048];
        memset(buffer, 0, sizeof(buffer));
        sceAppUtilAppEventParseLiveArea(&event, buffer);
        pf::logInfo("launcher: LiveArea parameter \"%s\"", buffer);
        if (strstr(buffer, "-config"))
        {
            sceAppUtilShutdown();
            return true;
        }
    }
    sceAppUtilShutdown();
    char param[1024];
    memset(param, 0, sizeof(param));
    if (sceAppMgrGetAppParam(param) < 0)
        return false;
    pf::logInfo("launcher: app parameter \"%s\"", param);
    return strstr(param, "param=config") != nullptr;
}

void configure(Screen& screen, const std::string& configPath, const std::string& text, pf::cfgfile::FileState state,
               bool splash)
{
    if (!screen.open())
    {
        pf::logError("launcher: no memory for the screen, starting the game");
        return;
    }
    cfgui::Configurator ui(text, std::vector<cfgui::ModView>(), NFSU_VERSION);
    ui.setConfigFile(configPath, state, cfgUnreadable(configPath));
    ui.begin(sceKernelGetProcessTimeWide(), splash);
    cfgui::Outcome outcome;
    bool opened = false;
    for (;;)
    {
        outcome = ui.update(readInput(), sceKernelGetProcessTimeWide());
        if (outcome != cfgui::Outcome::Running)
            break;
        opened = opened || ui.screen() == cfgui::Screen::Manager;
        cfgui::Canvas canvas = screen.canvas();
        ui.draw(canvas, screen.font());
        screen.present();
    }
    if (outcome == cfgui::Outcome::SaveAndBoot)
        launcher::save(ui, configPath, state, GameFolder);
    else
        pf::logInfo("launcher: %s", opened ? "closed without saving" : "skipped");
}

}

int main()
{
    const std::string configPath = std::string(GameFolder) + "/nfscvita.cfg";
    mkdir("ux0:data", 0777);
    mkdir(GameFolder, 0777);
    pf::logInit((std::string(GameFolder) + "/launcher.log").c_str());
    std::string text;
    const pf::cfgfile::FileState state = pf::cfgfile::readText(configPath.c_str(), &text);
    if (state != pf::cfgfile::FileState::Readable)
        text = "# NFSCVita settings (see the README); the start-up screen edits this file.\n";
    if (state == pf::cfgfile::FileState::Unreadable)
        pf::logError("launcher: %s", cfgUnreadable(configPath).c_str());
    std::string value;
    bool enabled = false;
    if (pf::cfgfile::find(text, "show_configurator_on_boot", &value) && !pf::cfgfile::parseBool(value.c_str(), &enabled))
        enabled = false;
    Screen screen;
    struct stat info;
    if (stat(Game, &info) != 0)
        fail(screen, std::string(Game) + " is missing.");
    const bool requested = settingsRequested();
    if (enabled || requested)
        configure(screen, configPath, text, state, !requested);
    else
        pf::logInfo("launcher: start-up screen off (show_configurator_on_boot=off)");
    {
        // plugin_check=off skips the required-plugin warning.
        bool check = true;
        std::string text2;
        if (pf::cfgfile::readText(configPath.c_str(), &text2) == pf::cfgfile::FileState::Readable &&
            pf::cfgfile::find(text2, "plugin_check", &value) && !pf::cfgfile::parseBool(value.c_str(), &check))
            check = true;
        if (check)
        {
            const std::vector<std::string> missing = missingPlugins();
            if (!missing.empty())
                warnPlugins(screen, missing);
            else
                pf::logInfo("launcher: required plugins found in the tai config");
        }
    }
    {
        std::string text3;
        if (pf::cfgfile::readText(configPath.c_str(), &text3) != pf::cfgfile::FileState::Readable)
            text3.clear();
        checkUpdate(screen, text3);
    }
    pf::logInfo("launcher: starting %s at %llu us", Game, (unsigned long long)sceKernelGetProcessTimeWide());
    const int result = sceAppMgrLoadExec(Game, nullptr, nullptr);
    while (result >= 0)
    {
        // Vita3K returns and switches to the game a moment later; the Vita does not return at all.
        sceKernelDelayThread(100000);
    }
    char line[64];
    snprintf(line, sizeof(line), "sceAppMgrLoadExec returned 0x%08x.", unsigned(result));
    fail(screen, line);
}
