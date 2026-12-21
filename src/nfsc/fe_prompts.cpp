// Console button prompts in the menus, after the macOS port's mods/core/nfsc/fe_pad.h (refs/nfs-carbon-mac, MIT),
// itself after XtendedInput (xan1242, MIT). Carbon's menus (FEng packages) carry both prompt sets: objects flagged
// 0x40 are the console's, 0x1008 the PC's. Three natives (generate.py NATIVE_OVERRIDES):
// - 00583d70 (stdcall, the object, RET 4) runs as each menu object loads and hides every console object; here it
//   hides whichever set is not shown and marks UserParam (+0x28) bit 0x01000000 "was meant to be visible".
// - 005b0920 (cFEng render object, thiscall, RET 4) never draws a console object (TEST 0x40 / JNZ at 005b092d,
//   NOP'd by generate.py PATCHES); here the set not shown is skipped instead (the PC's when console prompts are on,
//   the console's otherwise, as the game).
// - cFEng::Service 00600c90 (thiscall, RET 8): before it, every object of every menu (list [this + 0xe0], next +4;
//   objects from +0x4c, next +4; a group's (type 5) children from +0x64) is set for the shown set, as the menus'
//   scripts show and hide prompts while they run.
// Console prompt images name the PS2's buttons (CROSS, TRIANGLE...), which the PC data does not have: they are
// pointed at the PS4 icons of GLOBAL/XtendedInputButtons.tpk (XtendedInput 1.22's Carbon pack, art by Aero_, which
// the player copies; not in the VPK), loaded once at the first menu with 006b32c0 / 006b5910 / 006b68d0. Without
// the file the PC prompts stay.
//
// Not every PC-flagged object is a prompt: the online lobby's chat box (FeOnlineGameRoom.fng group 0xd2ef647d, flags
// 0x40000008: chat icon, three message lines the game fills at 005b5a48, background) is PC-only because the consoles
// had no text chat. It keeps the game's own visibility.
//
// FEObject: +0x10 name hash, +0x18 type (1 image, 5 group), +0x1c flags (bit 0 hidden; 0x2400000 dirty), +0x24 image
// texture hash, +0x28 UserParam.
//
// Setting button_prompts (console | pc; console when the icon file is there).

#include <lib/file.h>
#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <cstring>
#include <initializer_list>
#include <string>
#include <sys/stat.h>

namespace nfsc
{

void sub_583d70_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5b0920_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_600c90_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5cdbf0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5c3880_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_59a100_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 FlagPc = 0x1008, FlagConsole = 0x40, WasVisible = 0x01000000, SkipObject = 0x8f095fd5;
const reg32 ChatBox = 0xd2ef647d;
const reg32 CreateResource = 0x006b32c0, BeginLoading = 0x006b5910, ServiceLoading = 0x006b68d0;
const reg32 PackPathSlot = 0x00c2b800;   // zero padding after .rsrc (generate.py slots end at 0x00c2b45c)
const char PackPath[] = "GLOBAL\\XtendedInputButtons.tpk";
const reg32 FormatSlot = 0x00c2b830, QuickListSlot = 0x00c2b840;
const char QuickListName[] = "FeWorldMapQuickList.fng";

// The career map keeps its prompts in two plain groups, not flagged objects (XtendedInput's world map handling, as
// the Mac port): the console group while the map is the screen in control, neither while its quick list has focus
// (WorldMap::SetQuickListInFocus 005cdbf0 / UnfocusQuickList 005c3880, natives here); in the front end the map's
// console "Free Roam" labels read "Back".
const reg32 WorldMap = 0x00a977f0;            // WorldMap *, package name at +0xc
const reg32 GroupConsole = 0x17b1f254, GroupPc = 0xa2601d59;
const reg32 FreeRoamLabels[] = { 0x0ef36117, 0xe2dacdbc };
const reg32 GameFlow = 0x00a99bbc;            // 3 = in the front end
const reg32 FindObject = 0x005a0250;          // cdecl (const char *package, hash) -> object
const reg32 StringPrintf = 0x005910e0;        // cdecl (object, fmt, ...)
const reg32 LocalizedString = 0x00578830;     // cdecl (hash) -> char *
const reg32 LangBack = 0x8cd567b8;
const reg32 FeInstance = 0x00a97a78, InControl = 0x00572350;   // thiscall (cFEng *, const char *package)
bool s_quickList = false;

// The PS2 names the console images use and the PS4 icons of the pack for them. Each prompt has its own Vita input
// (pad.cpp, the user's layout of 2026-12-04): CROSS accept (Cross), TRIANGLE back (Circle), SQUARE / CIRCLE FE
// buttons 4 / 5 (Square / Triangle), L1 / R1 the menu triggers (L / R), SELECT FE button 0 (Select: the pack's
// SHARE icon, the PS4's Select), L2 / R2 FE button 1 (the rear panel's upper corners), L3 / R3 FE button 3 (its
// lower corners), START (Start).
const char* const Icons[][2] =
{
    { "CROSS", "PS4_CROSS" }, { "TRIANGLE", "PS4_CIRCLE" }, { "SQUARE", "PS4_SQUARE" }, { "CIRCLE", "PS4_TRIANGLE" },
    { "L1", "PS4_L1" }, { "R1", "PS4_R1" }, { "SELECT", "PS4_SHARE" }, { "R2", "PS4_R2" }, { "L2", "PS4_L2" },
    { "R3", "PS4_R3" }, { "L3", "PS4_L3" }, { "START", "PS4_START" },
    { "RIGHT_ANALOG", "PS4_RANALOG" }, { "RIGHT_ANALOG_UP", "PS4_RANALOG_UP" },
    { "RIGHT_ANALOG_UP_SWEDISH", "PS4_RANALOG_UP" }, { "RIGHT_ANALOG_UP_FRENCH", "PS4_RANALOG_UP" },
    { "RIGHT_ANALOG_DOWN", "PS4_RANALOG_DOWN" }, { "RIGHT_ANALOG_DOWN_SWEDISH", "PS4_RANALOG_DOWN" },
    { "RIGHT_ANALOG_DOWN_FRENCH", "PS4_RANALOG_DOWN" }, { "LEFT_ANALOG", "PS4_LANALOG" },
    { "LEFT_ANALOG_UP", "PS4_LANALOG_UP" }, { "LEFT_ANALOG_UP_SWEDISH", "PS4_LANALOG_UP" },
    { "LEFT_ANALOG_UP_FRENCH", "PS4_LANALOG_UP" }, { "LEFT_ANALOG_DOWN", "PS4_LANALOG_DOWN" },
    { "LEFT_ANALOG_DOWN_SWEDISH", "PS4_LANALOG_DOWN" }, { "LEFT_ANALOG_DOWN_FRENCH", "PS4_LANALOG_DOWN" },
    { "DPAD", "PS4_DPAD" }, { "DPAD_UPDOWN", "PS4_DPAD_Y" }, { "DPAD_LEFTRIGHT", "PS4_DPAD_X" },
    { "DPAD_UP", "PS4_DPAD_UP" }, { "DPAD_DOWN", "PS4_DPAD_DOWN" }, { "DPAD_LEFT", "PS4_DPAD_LEFT" },
    { "DPAD_RIGHT", "PS4_DPAD_RIGHT" },
};
const unsigned IconCount = sizeof(Icons) / sizeof(Icons[0]);
reg32 s_iconHash[IconCount][2];

int s_mode = -1;            // 1 console prompts, 0 the game's (PC)
bool s_packLoaded = false;

reg32 hashOf(const char* s)
{
    reg32 h = 0xffffffffu;
    while (*s)
        h = h * 33u + uint8_t(*s++);
    return h;
}

bool console()
{
    if (s_mode < 0)
    {
        const std::string want = pf::Config::getString("button_prompts", "console");
        struct stat st;
        const std::string host = win32::File::hostPath(PackPath);
        const bool pack = stat(host.c_str(), &st) == 0 && st.st_size > 0;
        s_mode = want != "pc" && pack ? 1 : 0;
        for (unsigned i = 0; i < IconCount; ++i)
            for (unsigned k = 0; k < 2; ++k)
                s_iconHash[i][k] = hashOf(Icons[i][k]);
        if (want == "pc")
            pf::logInfo("button prompts: the game's PC prompts (button_prompts=pc)");
        else if (!pack)
            pf::logInfo("button prompts: no %s (XtendedInput's Carbon pack, see the README): PC prompts", host.c_str());
        else
            pf::logInfo("button prompts: console prompts with the PS4 icons of %s", host.c_str());
    }
    return s_mode == 1;
}

// Flags of a prompt object of either set, 0 for any other object.
reg32 promptFlags(reg32 obj)
{
    const reg32 flags = rc::ld32(obj + 0x1c);
    return (flags & (FlagPc | FlagConsole)) && rc::ld32(obj + 0x10) != ChatBox ? flags : 0;
}

bool excluded(reg32 obj)
{
    return (promptFlags(obj) & (console() ? FlagPc : FlagConsole)) != 0;
}

void setHidden(reg32 object, bool hidden)
{
    const reg32 flags = rc::ld32(object + 0x1c);
    const reg32 want = (hidden ? (flags | 1u) : (flags & ~1u)) | 0x2400000u;
    if ((flags & 1u) != (want & 1u))
        rc::st32(object + 0x1c, want);
}

// A console prompt image shows the PS4 icon.
void icon(reg32 object)
{
    const reg32 tex = rc::ld32(object + 0x24);
    for (unsigned i = 0; i < IconCount; ++i)
        if (tex == s_iconHash[i][0])
        {
            rc::st32(object + 0x24, s_iconHash[i][1]);
            rc::st32(object + 0x1c, rc::ld32(object + 0x1c) | 0x400000u);
            return;
        }
}

// One object: the set not shown hidden (remembering it was meant to show), the shown set visible again if it was
// meant to be.
void object(reg32 obj)
{
    if (!obj || rc::ld32(obj + 0x10) == SkipObject)
        return;
    const reg32 flags = promptFlags(obj), user = rc::ld32(obj + 0x28);
    if (flags)
    {
        if (excluded(obj))
        {
            if (!(flags & 1u))
            {
                rc::st32(obj + 0x28, user | WasVisible);
                setHidden(obj, true);
            }
        }
        else if (user & WasVisible)
        {
            rc::st32(obj + 0x28, user & ~WasVisible);
            setHidden(obj, false);
        }
    }
    if (rc::ld32(obj + 0x18) == 1 && s_packLoaded)
        icon(obj);
}

void tree(reg32 obj, unsigned depth, unsigned& budget)
{
    for (; obj && budget && win32::MemMap::isGuestRange(obj, 0x68); obj = rc::ld32(obj + 4), --budget)
    {
        object(obj);
        if (rc::ld32(obj + 0x18) == 5 && depth < 16)
            tree(rc::ld32(obj + 0x64), depth + 1, budget);
    }
}

// Calls a guest function below the current stack (thiscall: ecx; args pushed right to left), keeping the registers
// the caller of the native expects.
reg32 guestCall(win32::WinApplication* app, x86::CPU& cpu, reg32 fn, reg32 ecx, std::initializer_list<reg32> args)
{
    const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx0 = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                ebp = cpu.ebp, esp = cpu.esp;
    cpu.esp = (cpu.esp - 0x100) & ~0xfu;
    for (auto it = args.end(); it != args.begin();)
    {
        cpu.esp -= 4;
        rc::st32(cpu.esp, *--it);
    }
    cpu.esp -= 4;
    rc::st32(cpu.esp, fn);
    cpu.ecx = ecx;
    app->dynamic_call(fn, cpu);
    const reg32 result = cpu.eax;
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx0, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    return result;
}

void putString(reg32 at, const char* text)
{
    do
        rc::st8(at++, x86::reg8(*text));
    while (*text++);
}

void loadPack(win32::WinApplication* app, x86::CPU& cpu)
{
    s_packLoaded = true;
    putString(PackPathSlot, PackPath);
    const reg32 file = guestCall(app, cpu, CreateResource, 0, {PackPathSlot, 0, 0, 0, 0});
    if (!file)
    {
        pf::logError("button prompts: %s could not be opened: PC prompts", PackPath);
        s_mode = 0;
        s_packLoaded = false;
        return;
    }
    putString(FormatSlot, "%s");
    putString(QuickListSlot, QuickListName);
    guestCall(app, cpu, BeginLoading, file, {0, 0});
    guestCall(app, cpu, ServiceLoading, 0, {});
    pf::logInfo("button prompts: %s loaded (resource %08x)", PackPath, unsigned(file));
}

// The port has no network play (ws2_32 stubs): the game's "Cannot connect to EA Nation" texts (English_Global.bin
// hashes below; the main menu shows the '!' one after the profile loads) are rewritten in place to say so. Only a text
// that still names EA Nation and is long enough is rewritten, so every language keeps working; the language data stays
// loaded, so a text is checked again only every 256 front-end frames.
void onlineTexts(win32::WinApplication* app, x86::CPU& cpu)
{
    static const reg32 Hashes[] = { 0x8d824d60, 0xefe3756a, 0x820bc02e };
    static const char Text[] = "Online play: coming soon.";
    static unsigned s_frame = 0, s_logged = 0;
    static const bool s_online = pf::Config::getBool("online", true);
    if (s_online)                   // online.cpp: the Warehouse server; a failure keeps the game's own text
        return;
    if (s_frame++ % 256)
        return;
    for (reg32 hash : Hashes)
    {
        const reg32 text = guestCall(app, cpu, LocalizedString, 0, {hash});
        if (!text || !win32::MemMap::isGuestRange(text, 64))
            continue;
        char* p = &app->getMemory<char>(text);
        const size_t length = strnlen(p, 64);
        if (length < sizeof(Text) - 1 || length >= 64 || !strstr(p, "EA Nation"))
            continue;
        if (s_logged++ < 3)
            pf::logInfo("fe: online text %08x \"%s\" now reads \"%s\"", unsigned(hash), p, Text);
        memcpy(p, Text, sizeof(Text));
    }
}

void worldMap(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 map = rc::ld32(WorldMap), pkg = map ? rc::ld32(map + 0xc) : 0, fe = rc::ld32(FeInstance);
    if (!pkg || !fe)
        return;
    const bool mapOn = guestCall(app, cpu, InControl, fe, {pkg}) & 0xff;
    const bool listOn = guestCall(app, cpu, InControl, fe, {QuickListSlot}) & 0xff;
    if (!mapOn && !listOn)
        return;
    const reg32 groupConsole = guestCall(app, cpu, FindObject, 0, {pkg, GroupConsole});
    const reg32 groupPc = guestCall(app, cpu, FindObject, 0, {pkg, GroupPc});
    if (groupConsole)
        setHidden(groupConsole, s_quickList);
    if (groupPc)
        setHidden(groupPc, true);
    if (rc::ld32(GameFlow) != 3)
        return;
    const reg32 text = guestCall(app, cpu, LocalizedString, 0, {LangBack});
    if (!text)
        return;
    for (reg32 label : FreeRoamLabels)
        if (const reg32 obj = guestCall(app, cpu, FindObject, 0, {pkg, label}))
            guestCall(app, cpu, StringPrintf, 0, {obj, FormatSlot, text});
}

}

namespace native
{

// 005cdbf0 / 005c3880: the career map's quick list takes / gives up focus.
void sub_5cdbf0(win32::WinApplication* app, x86::CPU& cpu)
{
    s_quickList = true;
    sub_5cdbf0_guest(app, cpu);
}

void sub_5c3880(win32::WinApplication* app, x86::CPU& cpu)
{
    s_quickList = false;
    sub_5c3880_guest(app, cpu);
}

// 00583d70: a menu object as its package loads.
void sub_583d70(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!console())
        return sub_583d70_guest(app, cpu);
    const reg32 obj = rc::ld32(cpu.esp + 4);
    if (obj)
    {
        const reg32 flags = promptFlags(obj);
        if (flags & FlagConsole)   // the game's own clearing of IsButton
            rc::st32(obj + 0x1c, flags & ~0x10000000u);
        if (flags && !(flags & 1u))
            rc::st32(obj + 0x28, rc::ld32(obj + 0x28) | WasVisible);
        object(obj);
    }
    cpu.eax = (cpu.eax & 0xffffff00u) | 1u;
    cpu.esp += 8;
}

// 005b0920: draws one object; the set not shown is not drawn.
void sub_5b0920(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 obj = rc::ld32(cpu.esp + 4);
    if (obj && excluded(obj))
    {
        cpu.esp += 8;
        return;
    }
    sub_5b0920_guest(app, cpu);
}

// 00600c90: cFEng::Service, once a frame while menus run.
void sub_600c90(win32::WinApplication* app, x86::CPU& cpu)
{
    if (console())
    {
        if (!s_packLoaded)
            loadPack(app, cpu);
        unsigned budget = 20000, n = 0;
        for (reg32 pkg = rc::ld32(cpu.ecx + 0xe0); pkg && n < 64 && win32::MemMap::isGuestRange(pkg, 0x50);
             pkg = rc::ld32(pkg + 4), ++n)
            tree(rc::ld32(pkg + 0x4c), 0, budget);
        if (s_packLoaded)
            worldMap(app, cpu);
    }
    onlineTexts(app, cpu);
    sub_600c90_guest(app, cpu);
}

// 0059a100 (thiscall, ret 4: message): the PC text field's message filter, run by every menu screen's handler
// (005a19d0) while the front-end manager 0xa604b8 has an edit: PAD_ACCEPT (0x406415e3) or an object accept
// (0x0c407210) commits the field (manager vtable +0x18 = 005a00b0) and the message counts as handled. With the console
// keyboard (Keyboard.fng, open flag 0xbbab5c) on top of the PC field, Cross committed the empty field to the dialog
// underneath before the keyboard saw the key. While it is open, accepts do not commit: the keyboard screen (vtable
// 0x9fb080) gets them as unhandled, so its own handler types the key; other screens swallow them.
void sub_59a100(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 message = rc::ld32(cpu.esp + 4);
    if (rc::ld8(0x00bbab5c) && (message == 0x406415e3 || message == 0x0c407210))
    {
        const bool keyboard = rc::ld32(cpu.ecx) == 0x009fb080;
        static unsigned s_logged = 0, s_held = 0;
        if (keyboard ? s_logged < 16 : s_held < 64)
        {
            ++(keyboard ? s_logged : s_held);
            pf::logInfo("fe: console keyboard: accept %08x on screen %08x (vtable %08x) %s", unsigned(message),
                        unsigned(cpu.ecx), unsigned(rc::ld32(cpu.ecx)), keyboard ? "passed on" : "held back");
        }
        cpu.eax = (cpu.eax & ~0xffu) | (keyboard ? 0u : 1u);
        cpu.esp += 8;
        return;
    }
    sub_59a100_guest(app, cpu);
}

}

}
